/*************************************************************************************//*
/
/ JON-STR 03-13-2026
/  - Compiler core -- compiler_entry, exec_cmd_line, lex_stmt_to_bin, lang_init
/  - TempleOS model: ExePutS → CmpCtrlNew → ExeCmdLine → CmpCtrlDel
/
*//*************************************************************************************/

#include "lang/lang.h"
#include "sys/hook.h"
#include "include/export.h"
#include "arch/pit.h"
#include "drivers/keyboard.h"
#include "task/task.h"
#include "mm/code_heap.h"
#include "fs/fpfs.h"
#include "video/color.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "stdlib/stdio.h"
#include "dbg.h"

/* Root hash table -- types + keywords, allocated from kernel boot heap.
   Per-task tables chain to this via parent pointer. */
static hash_table_t *_root_ht = (0);
static hash_table_t *_base_ht = (0);

/* JIT abort -- setjmp/longjmp target for Ctrl+Shift+C in non-debug paths */
jmp_buf_t    g_jit_abort_buf;
volatile int g_jit_abort_active = 0;
void        *g_jit_abort_task   = (0);

/* ==================================================================== */
/* Live Compiler Progress Snapshot + 16-Entry MRU Total-Bytes Cache     */
/* ==================================================================== */

#define LANG_PROG_MRU_CAP       16u
#define LANG_PROG_EMIT_US       16000ULL  /* ~60 Hz progress hook throttle */
#define LANG_PROG_YIELD_US      20000ULL  /* cooperative UI yield cadence  */

typedef struct {
    char     root_file[64];
    uint64_t total_bytes;
    uint32_t stamp;
} lang_prog_mru_t;

static lang_progress_t _g_prog;
static lang_progress_t _g_last_done;
static yield_lock_t    _g_prog_lock = { 0 };
static lang_prog_mru_t _g_prog_mru[LANG_PROG_MRU_CAP];
static uint32_t        _g_prog_mru_tick = 1u;

static void _prog_copy_str(char *dst, u32 cap, const char *src)
{
    if (!dst || cap == 0u)
    {
        return;
    }
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    u32 i = 0u;
    while (i + 1u < cap && src[i] != '\0')
    {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static uint64_t _prog_mru_lookup(const char *root_file)
{
    if (!root_file || !root_file[0] || root_file[0] == '<')
    {
        return 0ULL;
    }
    uint64_t out = 0ULL;
    yield_lock_acquire(&_g_prog_lock);
    for (u32 i = 0u; i < LANG_PROG_MRU_CAP; i++)
    {
        if (_g_prog_mru[i].root_file[0] &&
            strcmp(_g_prog_mru[i].root_file, root_file) == 0)
        {
            _g_prog_mru[i].stamp = _g_prog_mru_tick++;
            out = _g_prog_mru[i].total_bytes;
            break;
        }
    }
    yield_lock_release(&_g_prog_lock);
    return out;
}

static void _prog_mru_store(const char *root_file, uint64_t total_bytes)
{
    if (!root_file || !root_file[0] || root_file[0] == '<' || total_bytes == 0ULL)
    {
        return;
    }
    yield_lock_acquire(&_g_prog_lock);
    u32 slot = 0u;
    uint32_t oldest = 0xFFFFFFFFu;
    bool found = false;
    for (u32 i = 0u; i < LANG_PROG_MRU_CAP; i++)
    {
        if (_g_prog_mru[i].root_file[0] &&
            strcmp(_g_prog_mru[i].root_file, root_file) == 0)
        {
            slot = i;
            found = true;
            break;
        }
        if (!_g_prog_mru[i].root_file[0])
        {
            slot = i;
            found = true;
            break;
        }
        if (_g_prog_mru[i].stamp < oldest)
        {
            oldest = _g_prog_mru[i].stamp;
            slot = i;
        }
    }
    (void)found;
    _prog_copy_str(_g_prog_mru[slot].root_file, sizeof(_g_prog_mru[slot].root_file), root_file);
    _g_prog_mru[slot].total_bytes = total_bytes;
    _g_prog_mru[slot].stamp = _g_prog_mru_tick++;
    yield_lock_release(&_g_prog_lock);
}

static uint64_t _prog_compute_bytes_done(const compiler_ctx_t *cc, u32 *out_cur_byte)
{
    u32 cur_byte = 0u;
    if (cc->src && cc->pos && cc->pos >= cc->src)
    {
        uint64_t diff = (uint64_t)(cc->pos - cc->src);
        cur_byte = (diff > (uint64_t)cc->src_len) ? cc->src_len : (u32)diff;
    }
    if (out_cur_byte)
    {
        *out_cur_byte = cur_byte;
    }

    uint64_t total = cc->prog_completed_bytes + (uint64_t)cur_byte;
    include_stk_t *stk = cc->include_stk;
    while (stk)
    {
        if (stk->src && stk->pos && stk->pos >= stk->src)
        {
            uint64_t d = (uint64_t)(stk->pos - stk->src);
            if (d > (uint64_t)stk->src_len)
            {
                d = (uint64_t)stk->src_len;
            }
            total += d;
        }
        stk = stk->next;
    }
    return total;
}

static void _prog_fill_snapshot(const compiler_ctx_t *cc, lang_progress_t *p,
                                u32 phase, const char *override_file,
                                u32 override_byte, u32 override_total,
                                u32 active, u32 rc)
{
    memset(p, 0, sizeof(*p));
    task_t *me = task_current();
    u32 cur_byte = 0u;
    uint64_t bytes_done = _prog_compute_bytes_done(cc, &cur_byte);
    u32 cur_total = cc->src_len;

    if (override_file)
    {
        cur_byte  = override_byte;
        cur_total = override_total;
    }

    u64 now_us = pit_timestamp_us();
    p->active          = active;
    p->task_id         = me ? me->id : 0u;
    p->phase           = phase;
    p->include_depth   = cc->include_depth;
    p->line_num        = cc->line_num;
    p->cur_byte        = cur_byte;
    p->cur_total       = cur_total;
    p->files_done      = cc->prog_files_done;
    p->funcs_done      = cc->prog_funcs_done;
    p->stmts_done      = cc->prog_stmts_done;
    p->code_bytes      = cc->prog_code_bytes;
    p->errors          = cc->total_error_cnt + cc->error_cnt;
    p->warnings        = cc->warning_cnt;
    p->rc              = rc;
    p->bytes_done      = bytes_done;
    p->est_total_bytes = cc->prog_est_total_bytes;
    p->elapsed_us      = (now_us >= cc->prog_start_us) ? (now_us - cc->prog_start_us) : 0ULL;

    if (phase == LANG_PHASE_DONE)
    {
        p->pct_permille = 1000u;
        p->pct_is_est   = (cc->prog_est_total_bytes > 0ULL) ? 1u : 0u;
    }
    else if (cc->prog_est_total_bytes > 0ULL)
    {
        uint64_t pm = (bytes_done * 1000ULL) / cc->prog_est_total_bytes;
        if (pm > 999ULL)
        {
            pm = 999ULL;
        }
        p->pct_permille = (u32)pm;
        p->pct_is_est   = 1u;
    }
    else if (cur_total > 0u)
    {
        uint64_t pm = ((uint64_t)cur_byte * 1000ULL) / (uint64_t)cur_total;
        if (pm > 1000ULL)
        {
            pm = 1000ULL;
        }
        p->pct_permille = (u32)pm;
        p->pct_is_est   = 0u;
    }

    _prog_copy_str(p->root_file, sizeof(p->root_file), cc->prog_root_file);
    _prog_copy_str(p->cur_file, sizeof(p->cur_file),
                   override_file ? override_file : (cc->filename ? cc->filename : "<input>"));
    _prog_copy_str(p->cur_sym, sizeof(p->cur_sym), cc->prog_cur_sym);
}

static void _prog_publish(const lang_progress_t *p)
{
    yield_lock_acquire(&_g_prog_lock);
    _g_prog = *p;
    yield_lock_release(&_g_prog_lock);
}

i32 lang_get_progress(lang_progress_t *out)
{
    if (!out)
    {
        return 0;
    }
    yield_lock_acquire(&_g_prog_lock);
    *out = _g_prog;
    i32 has_data = (_g_prog.active != 0u || _g_prog.phase != LANG_PHASE_IDLE) ? 1 : 0;
    yield_lock_release(&_g_prog_lock);
    return has_data;
}

i32 lang_get_last_progress(lang_progress_t *out)
{
    if (!out)
    {
        return 0;
    }
    yield_lock_acquire(&_g_prog_lock);
    *out = _g_last_done;
    i32 has_data = (_g_last_done.phase == LANG_PHASE_DONE) ? 1 : 0;
    yield_lock_release(&_g_prog_lock);
    return has_data;
}

void lang_prog_maybe_yield(compiler_ctx_t *cc)
{
    if (!cc || !cc->prog_active || cc->pmt_fn || cc->no_pmt > 0u ||
        cc->cur_fun != (0) || cc->ic_stk != (0))
    {
        return;
    }

    u64 now_us = pit_timestamp_us();
    if ((now_us - cc->prog_last_emit_us) >= LANG_PROG_EMIT_US)
    {
        cc->prog_last_emit_us = now_us;
        lang_progress_t snap;
        _prog_fill_snapshot(cc, &snap, LANG_PHASE_PARSE, (0), 0u, 0u, 1u, 0u);
        _prog_publish(&snap);
        if (hook_active(HOOK_LANG_PROGRESS))
        {
            hook_emit(HOOK_LANG_PROGRESS, &snap);
        }
    }

    if ((g_jit_resched || (now_us - cc->prog_last_yield_us) >= LANG_PROG_YIELD_US) &&
        task_has_ready_other())
    {
        cc->prog_last_yield_us = now_us;
        task_yield();
    }
}

void lang_prog_include_push(compiler_ctx_t *cc, u32 new_src_len)
{
    (void)new_src_len;
    if (!cc || !cc->prog_active || cc->no_pmt > 0u)
    {
        return;
    }
    u64 now_us = pit_timestamp_us();
    cc->prog_last_emit_us = now_us;

    lang_progress_t snap;
    _prog_fill_snapshot(cc, &snap, LANG_PHASE_INCLUDE, (0), 0u, 0u, 1u, 0u);
    _prog_publish(&snap);

    if (hook_active(HOOK_LANG_INCLUDE_PUSH))
    {
        hook_emit(HOOK_LANG_INCLUDE_PUSH, &snap);
    }
    if (hook_active(HOOK_LANG_PROGRESS))
    {
        hook_emit(HOOK_LANG_PROGRESS, &snap);
    }
    lang_prog_maybe_yield(cc);
}

void lang_prog_include_pop(compiler_ctx_t *cc, const char *popped_file, u32 finished_src_len)
{
    if (!cc || !cc->prog_active || cc->no_pmt > 0u)
    {
        return;
    }
    cc->prog_completed_bytes += (uint64_t)finished_src_len;
    cc->prog_files_done++;

    u64 now_us = pit_timestamp_us();
    cc->prog_last_emit_us = now_us;

    lang_progress_t snap;
    _prog_fill_snapshot(cc, &snap, LANG_PHASE_INCLUDE,
                        popped_file, finished_src_len, finished_src_len, 1u, 0u);
    _prog_publish(&snap);

    if (hook_active(HOOK_LANG_INCLUDE_POP))
    {
        hook_emit(HOOK_LANG_INCLUDE_POP, &snap);
    }
    if (hook_active(HOOK_LANG_PROGRESS))
    {
        hook_emit(HOOK_LANG_PROGRESS, &snap);
    }
    lang_prog_maybe_yield(cc);
}

void lang_prog_fun_done(compiler_ctx_t *cc, const char *sym, i64 code_size)
{
    if (!cc || !cc->prog_active || cc->no_pmt > 0u)
    {
        return;
    }
    cc->prog_funcs_done++;
    if (code_size > 0)
    {
        cc->prog_code_bytes += (u32)code_size;
    }
    if (sym)
    {
        _prog_copy_str(cc->prog_cur_sym, sizeof(cc->prog_cur_sym), sym);
    }

    u64 now_us = pit_timestamp_us();
    bool emit_fun  = hook_active(HOOK_LANG_FUN_DONE);
    bool emit_prog = (now_us - cc->prog_last_emit_us) >= LANG_PROG_EMIT_US;

    if (emit_fun || emit_prog)
    {
        lang_progress_t snap;
        _prog_fill_snapshot(cc, &snap, LANG_PHASE_CODEGEN, (0), 0u, 0u, 1u, 0u);
        _prog_publish(&snap);
        if (emit_fun)
        {
            hook_emit(HOOK_LANG_FUN_DONE, &snap);
        }
        if (emit_prog)
        {
            cc->prog_last_emit_us = now_us;
            if (hook_active(HOOK_LANG_PROGRESS))
            {
                hook_emit(HOOK_LANG_PROGRESS, &snap);
            }
        }
    }

    lang_prog_maybe_yield(cc);
}

void lang_prog_stmt_done(compiler_ctx_t *cc, i64 code_size)
{
    if (!cc || !cc->prog_active || cc->no_pmt > 0u)
    {
        return;
    }
    cc->prog_stmts_done++;
    if (code_size > 0)
    {
        cc->prog_code_bytes += (u32)code_size;
    }
    lang_prog_maybe_yield(cc);
}

static void _lang_prog_begin(compiler_ctx_t *cc, lang_progress_t *saved_prev)
{
    yield_lock_acquire(&_g_prog_lock);
    *saved_prev = _g_prog;
    yield_lock_release(&_g_prog_lock);

    u64 now_us = pit_timestamp_us();
    cc->prog_active          = true;
    cc->prog_files_done      = 0u;
    cc->prog_funcs_done      = 0u;
    cc->prog_stmts_done      = 0u;
    cc->prog_code_bytes      = 0u;
    cc->prog_completed_bytes = 0ULL;
    cc->prog_start_us        = now_us;
    cc->prog_last_emit_us    = now_us;
    cc->prog_last_yield_us   = now_us;
    cc->prog_cur_sym[0]      = '\0';
    _prog_copy_str(cc->prog_root_file, sizeof(cc->prog_root_file),
                   cc->filename ? cc->filename : "<input>");
    cc->prog_est_total_bytes = _prog_mru_lookup(cc->prog_root_file);

    lang_progress_t snap;
    _prog_fill_snapshot(cc, &snap, LANG_PHASE_BEGIN, (0), 0u, 0u, 1u, 0u);
    _prog_publish(&snap);

    if (hook_active(HOOK_LANG_BEGIN))
    {
        hook_emit(HOOK_LANG_BEGIN, &snap);
    }
    if (hook_active(HOOK_LANG_PROGRESS))
    {
        hook_emit(HOOK_LANG_PROGRESS, &snap);
    }
}

static void _lang_prog_end(compiler_ctx_t *cc, const lang_progress_t *saved_prev, bool had_err)
{
    if (!cc || !cc->prog_active)
    {
        return;
    }
    cc->prog_files_done++;

    lang_progress_t snap;
    _prog_fill_snapshot(cc, &snap, LANG_PHASE_DONE,
                        cc->prog_root_file, cc->src_len, cc->src_len,
                        0u, had_err ? 1u : 0u);
    if (!had_err && snap.bytes_done > 0ULL)
    {
        _prog_mru_store(cc->prog_root_file, snap.bytes_done);
    }

    cc->prog_active = false;
    yield_lock_acquire(&_g_prog_lock);
    _g_prog = snap;
    _g_last_done = snap;
    yield_lock_release(&_g_prog_lock);

    if (hook_active(HOOK_LANG_PROGRESS))
    {
        hook_emit(HOOK_LANG_PROGRESS, &snap);
    }
    if (hook_active(HOOK_LANG_END))
    {
        hook_emit(HOOK_LANG_END, &snap);
    }

    if (saved_prev && saved_prev->active)
    {
        _prog_publish(saved_prev);
    }
}

/* ==================================================================== */
/* lang_init -- called once at boot from kmain                          */
/* ==================================================================== */

void lang_init(void)
{
    if (_root_ht)
    {
        return;
    }
    _root_ht = hash_table_new(1024, (0));
    type_init(_root_ht);
    keyword_init(_root_ht);
}

hash_table_t *lang_get_root_ht(void)
{
    return _root_ht;
}

void lang_set_base_ht(hash_table_t *ht)
{
    _base_ht = ht;
}

hash_table_t *lang_get_base_ht(void)
{
    if (_base_ht)
    {
        return _base_ht;
    }
    task_t *fool = task_find(1u);
    if (fool && fool->ht)
    {
        return fool->ht;
    }
    return _root_ht;
}

hash_table_t *lang_get_task_ht(void)
{
    task_t *t = task_current();
    if (t && t->ht)
    {
        return t->ht;
    }
    return lang_get_base_ht();
}

/* ==================================================================== */
/* compiler_ctx_new_for_task / compiler_ctx_new / compiler_ctx_del      */
/* ==================================================================== */

void lang_free_member_list(member_lst_t *lst)
{
    while (lst)
    {
        member_lst_t *next = lst->next;
        if (lst->str)
        {
            free(lst->str);
        }
        if ((lst->flags & MLF_DFT_OWNED) && lst->dft_val)
        {
            free((void *)(uintptr_t)lst->dft_val);
        }
        free(lst);
        lst = next;
    }
}

void lang_free_debug_info(debug_info_t *di)
{
    if (!di)
    {
        return;
    }
    if (di->vars)
    {
        for (u32 i = 0; i < di->var_count; i++)
        {
            if (di->vars[i].name)
            {
                free(di->vars[i].name);
            }
        }
        free(di->vars);
    }
    free(di);
}

void lang_free_jit_code(compiler_ctx_t *cc, void *code)
{
    if (!code)
    {
        return;
    }
    if (cc && cc->code_heap)
    {
        code_free((code_heap_t *)cc->code_heap, code);
    }
    else
    {
        free(code);
    }
}

compiler_ctx_t *compiler_ctx_new_for_task(void *target_task, char *source,
                                          u32 flags, char *filename)
{
    compiler_ctx_t *cc = (compiler_ctx_t *)calloc(1, sizeof(compiler_ctx_t));
    if (!cc)
    {
        return (0);
    }

    if (source && (u8)source[0] == 0xEF && (u8)source[1] == 0xBB
        && (u8)source[2] == 0xBF)
    {
        source += 3;
    }

    cc->flags = flags;

    /* Use target task's hash table if available, else fall back to root */
    task_t *t = (task_t *)target_task;
    cc->target_task = t;
    cc->global_syms = (t && t->ht) ? t->ht : _root_ht;

    /* Init IC sentinel */
    cc->ic_head.next = &cc->ic_head;
    cc->ic_head.prev = &cc->ic_head;

    /* Push source onto include stack */
    cc->src = source;
    cc->pos = source;
    cc->src_len = source ? (u32)strlen(source) : 0u;
    cc->filename = filename ? filename : "<input>";
    cc->line_num = 1;

    /* Wire code heap from target task */
    cc->code_heap = t ? &t->code_heap : (0);

    return cc;
}

compiler_ctx_t *compiler_ctx_new(char *source, u32 flags, char *filename)
{
    return compiler_ctx_new_for_task(task_current(), source, flags, filename);
}

/* ==================================================================== */
/* Unloadable JIT Module Arena (jit_module_t)                           */
/* ==================================================================== */

#define JIT_MODULE_INIT_CODE_SIZE  (256u * 1024u)

struct jit_module {
    heap_t               heap;
    code_heap_t          code_heap;
    hash_table_t        *ht;
    retired_code_node_t *retired_code;
    struct jit_module   *next;
    struct jit_module   *prev;
    uint32_t             owner_task_id;
    uint32_t             flags;
    char                 name[64];
    char                 last_err[256];
};

static jit_module_t *_g_jit_mod_head = (0);
static yield_lock_t  _g_jit_mod_lock = { 0 };

compiler_ctx_t *compiler_ctx_new_for_module(jit_module_t *mod, char *source,
                                            u32 flags, char *filename)
{
    if (!mod || !mod->ht)
    {
        return (0);
    }

    compiler_ctx_t *cc = (compiler_ctx_t *)calloc(1, sizeof(compiler_ctx_t));
    if (!cc)
    {
        return (0);
    }

    if (source && (u8)source[0] == 0xEF && (u8)source[1] == 0xBB
        && (u8)source[2] == 0xBF)
    {
        source += 3;
    }

    cc->flags = flags;
    cc->target_task = task_current();
    cc->target_module = mod;
    cc->global_syms = mod->ht;

    cc->ic_head.next = &cc->ic_head;
    cc->ic_head.prev = &cc->ic_head;

    cc->src = source;
    cc->pos = source;
    cc->src_len = source ? (u32)strlen(source) : 0u;
    cc->filename = filename ? filename : (mod->name[0] ? mod->name : "<module>");
    cc->line_num = 1;
    cc->code_heap = &mod->code_heap;

    return cc;
}

static jit_module_t *_jit_module_create_impl(const char *name, hash_table_t *parent_ht,
                                             uint32_t owner_task_id)
{
    task_t *root = task_get_root();
    heap_t *kheap = root ? task_get_heap(root) : (0);
    if (!kheap)
    {
        return (0);
    }

    jit_module_t *mod = (jit_module_t *)heap_alloc(kheap, sizeof(jit_module_t));
    if (!mod)
    {
        return (0);
    }
    memset(mod, 0, sizeof(jit_module_t));

    if (name && name[0])
    {
        _prog_copy_str(mod->name, sizeof(mod->name), name);
    }
    else
    {
        _prog_copy_str(mod->name, sizeof(mod->name), "jit_mod");
    }
    mod->owner_task_id = owner_task_id;

    heap_init(&mod->heap);

    if (code_heap_init_in_heap(&mod->code_heap, &mod->heap, JIT_MODULE_INIT_CODE_SIZE) != 0)
    {
        heap_destroy(&mod->heap);
        heap_free(kheap, mod);
        return (0);
    }

    u64 nbuckets = 256ULL;
    hash_entry_t **bkts = (hash_entry_t **)heap_alloc(
        &mod->heap, (size_t)(nbuckets * sizeof(hash_entry_t *)));
    hash_table_t *ht = (hash_table_t *)heap_alloc(&mod->heap, sizeof(hash_table_t));
    if (!bkts || !ht)
    {
        heap_destroy(&mod->heap);
        heap_free(kheap, mod);
        return (0);
    }

    memset(bkts, 0, (size_t)(nbuckets * sizeof(hash_entry_t *)));
    memset(ht, 0, sizeof(hash_table_t));
    ht->buckets = bkts;
    ht->mask = nbuckets - 1ULL;
    ht->next_seq = 1u;
    ht->parent = parent_ht ? parent_ht : lang_get_base_ht();
    ht->owner_heap = &mod->heap;
    ht->flags = HTF_RESIZABLE;
    mod->ht = ht;

    yield_lock_acquire(&_g_jit_mod_lock);
    mod->next = _g_jit_mod_head;
    if (_g_jit_mod_head)
    {
        _g_jit_mod_head->prev = mod;
    }
    _g_jit_mod_head = mod;
    yield_lock_release(&_g_jit_mod_lock);

    return mod;
}

jit_module_t *jit_module_create(const char *name, hash_table_t *parent_ht)
{
    task_t *me = task_current();
    uint32_t owner = (me && me->id > 1u) ? me->id : 0u;
    return _jit_module_create_impl(name, parent_ht, owner);
}

jit_module_t *jit_module_create_kernel(const char *name, hash_table_t *parent_ht)
{
    return _jit_module_create_impl(name, parent_ht, 0u);
}

void jit_module_retire_code(jit_module_t *mod, void *retired_node)
{
    if (!mod || !retired_node)
    {
        return;
    }
    retired_code_node_t *rc = (retired_code_node_t *)retired_node;
    rc->next = mod->retired_code;
    mod->retired_code = rc;
}

static int32_t _jit_mod_diag_cb(uint32_t hook_id, void *payload, void *ctx)
{
    (void)hook_id;
    lang_diag_ev_t *ev = (lang_diag_ev_t *)payload;
    jit_module_t *mod = (jit_module_t *)ctx;
    if (!ev || !mod || ev->is_warn || mod->last_err[0] != '\0')
    {
        return HOOK_CONTINUE;
    }
    snprintf(mod->last_err, sizeof(mod->last_err), "%s:%u: %s",
             ev->filename ? ev->filename : "<mod>",
             ev->line_num,
             ev->message ? ev->message : "error");
    return HOOK_CONTINUE;
}

void *jit_module_find_fn(jit_module_t *mod, const char *name)
{
    if (!mod || !mod->ht || !name || !name[0])
    {
        return (0);
    }
    hash_fun_t *hf = (hash_fun_t *)hash_find_local(name, mod->ht, HTT_FUN);
    return hf ? hf->exe_addr : (0);
}

void *jit_module_find_var(jit_module_t *mod, const char *name)
{
    if (!mod || !mod->ht || !name || !name[0])
    {
        return (0);
    }
    hash_glbl_var_t *hv = (hash_glbl_var_t *)hash_find_local(name, mod->ht, HTT_GLBL_VAR);
    return hv ? hv->data_addr : (0);
}

hash_table_t *jit_module_get_ht(jit_module_t *mod)
{
    return mod ? mod->ht : (0);
}

const char *jit_module_last_error(jit_module_t *mod)
{
    return mod ? mod->last_err : "";
}

void jit_module_destroy(jit_module_t *mod)
{
    if (!mod)
    {
        return;
    }

    yield_lock_acquire(&_g_jit_mod_lock);
    if (mod->prev)
    {
        mod->prev->next = mod->next;
    }
    else if (_g_jit_mod_head == mod)
    {
        _g_jit_mod_head = mod->next;
    }
    if (mod->next)
    {
        mod->next->prev = mod->prev;
    }
    mod->next = (0);
    mod->prev = (0);
    yield_lock_release(&_g_jit_mod_lock);

    heap_destroy(&mod->heap);

    task_t *root = task_get_root();
    heap_t *kheap = root ? task_get_heap(root) : (0);
    if (kheap)
    {
        heap_free(kheap, mod);
    }
}

void jit_module_detach_for_task(uint32_t task_id)
{
    if (task_id <= 1u)
    {
        return;
    }

    for (;;)
    {
        jit_module_t *victim = (0);
        yield_lock_acquire(&_g_jit_mod_lock);
        for (jit_module_t *m = _g_jit_mod_head; m; m = m->next)
        {
            if (m->owner_task_id == task_id)
            {
                victim = m;
                break;
            }
        }
        yield_lock_release(&_g_jit_mod_lock);

        if (!victim)
        {
            break;
        }
        jit_module_destroy(victim);
    }
}

i64 jit_call0(void *fn)
{
    typedef i64 (*fn0_t)(void);
    return fn ? ((fn0_t)fn)() : 0;
}

i64 jit_call1(void *fn, u64 a0)
{
    typedef i64 (*fn1_t)(u64);
    return fn ? ((fn1_t)fn)(a0) : 0;
}

i64 jit_call2(void *fn, u64 a0, u64 a1)
{
    typedef i64 (*fn2_t)(u64, u64);
    return fn ? ((fn2_t)fn)(a0, a1) : 0;
}

i64 jit_call3(void *fn, u64 a0, u64 a1, u64 a2)
{
    typedef i64 (*fn3_t)(u64, u64, u64);
    return fn ? ((fn3_t)fn)(a0, a1, a2) : 0;
}

i64 jit_call4(void *fn, u64 a0, u64 a1, u64 a2, u64 a3)
{
    typedef i64 (*fn4_t)(u64, u64, u64, u64);
    return fn ? ((fn4_t)fn)(a0, a1, a2, a3) : 0;
}

void compiler_ctx_reset(compiler_ctx_t *cc)
{
    if (!cc)
    {
        return;
    }

    /* Free active owned include source and include stack, preserving root filename */
    const char *root_filename = cc->filename;
    if (cc->own_src && cc->src)
    {
        free(cc->src);
        cc->src = (0);
    }
    include_stk_t *stk = cc->include_stk;
    while (stk)
    {
        include_stk_t *next = stk->next;
        root_filename = stk->filename;
        if (stk->own_src && stk->src)
        {
            free(stk->src);
        }
        free(stk);
        stk = next;
    }
    cc->include_stk = (0);
    cc->own_src = false;

    /* Free IC stack and any saved IC nodes */
    ic_ctx_stk_t *ics = cc->ic_stk;
    while (ics)
    {
        ic_ctx_stk_t *next = ics->next;
        ic_node_t *n = ics->head.next;
        while (n && n != &ics->head)
        {
            ic_node_t *nn = n->next;
            free(n);
            n = nn;
        }
        free(ics);
        ics = next;
    }
    cc->ic_stk = (0);

    /* Free IC nodes and reinit sentinel */
    ic_init(cc);

    /* Free local var lists and any unconsumed debug metadata */
    lang_free_member_list(cc->local_vars);
    cc->local_vars = (0);
    lang_free_member_list(cc->dbg_locals);
    cc->dbg_locals = (0);
    lang_free_debug_info(cc->top_level_dbg);
    cc->top_level_dbg = (0);

    /* Free any leftover goto labels */
    code_misc_t *gl = cc->goto_labels;
    while (gl)
    {
        code_misc_t *next = gl->next;
        if (gl->str)
        {
            free(gl->str);
        }
        free(gl);
        gl = next;
    }
    cc->goto_labels = (0);

    /* Free PMT buffer */
    if (cc->pmt_buf)
    {
        free(cc->pmt_buf);
        cc->pmt_buf = (0);
    }

    /* Reset lexer state -- empty string triggers PMT on next lex() */
    cc->src            = "";
    cc->pos            = cc->src;
    cc->src_len        = 0u;
    cc->include_depth  = 0u;
    cc->filename       = (char *)(root_filename ? root_filename : "<input>");
    cc->line_num       = 1;
    cc->token          = TOK_SEMICOLON;
    cc->hash_entry     = (0);
    cc->cur_str        = cc->cur_str_buf;
    cc->cur_str_buf[0] = '\0';

    /* Clear compilation temporaries */
    cc->cur_fun          = (0);
    cc->frame_min_offset = 0;
    cc->sret_buf_offset  = 0;
    cc->lb_leave         = (0);
    cc->lb_break         = (0);
    cc->lb_continue      = (0);
    cc->active_switch    = (0);
    cc->lock_cnt         = 0;
    cc->want_lvalue      = false;
    cc->no_bare_call     = false;
    cc->in_do_body       = 0;
    cc->brace_depth      = 0;
    cc->no_pmt           = 0;
    cc->pmt_eof          = false;
    cc->pmt_cancelled    = false;
    cc->last_expr_class  = (0);
    cc->cur_deref_size   = 0;
    cc->cur_arr_dim.cnt  = 0;
    cc->cur_arr_dim_idx  = 0;
    cc->cur_arr_elem_sz  = 0;
    cc->doc_buf_len      = 0;
    cc->last_was_expr    = false;
    cc->last_call_void   = false;
    cc->no_stmt_record   = false;
    cc->no_inline        = false;
    cc->extern_prefix    = false;
    cc->inline_prefix    = false;
    cc->last_end_line    = 0;

    /* Clear diagnostics */
    cc->error_cnt   = 0;
    cc->warning_cnt = 0;

    /* Clear namespace state */
    cc->current_namespace[0] = '\0';
    cc->using_namespace[0]   = '\0';
}

void compiler_ctx_del(compiler_ctx_t *cc)
{
    if (!cc)
    {
        return;
    }

    compiler_ctx_reset(cc);

    /* Free un-adopted compiler debug maps */
    if (cc->stmt_map)
    {
        if (cc->stmt_map->entries)
        {
            free(cc->stmt_map->entries);
        }
        free(cc->stmt_map);
        cc->stmt_map = (0);
    }
    if (cc->probe_map)
    {
        if (cc->probe_map->probes)
        {
            free(cc->probe_map->probes);
        }
        free(cc->probe_map);
        cc->probe_map = (0);
    }

    free(cc);
}

/* ==================================================================== */
/* _peek_type_start / prs_is_func_def -- lookahead type & func checks   */
/* ==================================================================== */

static bool _peek_type_start(compiler_ctx_t *cc)
{
    tok_kind_t t = cc->token;
    if (t >= TOK_KW_VOID && t <= TOK_KW_BOOL)
    {
        return true;
    }
    if (t != TOK_IDENT)
    {
        return false;
    }

    if (_ns_find(cc, cc->cur_str_buf, HTT_CLASS | HTT_INTERNAL_TYPE))
    {
        return true;
    }

    /* Peek for qualified type: ns::Type */
    lex_mark_t m;
    lex_save(cc, &m);

    char ns_name[CUR_STR_BUF_SIZE];
    memcpy(ns_name, cc->cur_str_buf, sizeof(cc->cur_str_buf));
    bool found_qual = false;
    cc->no_pmt++;
    lex(cc);
    if (cc->token == TOK_SCOPE)
    {
        lex(cc);
        if (cc->token == TOK_IDENT)
        {
            char mangled[CUR_STR_BUF_SIZE];
            snprintf(mangled, sizeof(mangled), "%s::%s", ns_name, cc->cur_str_buf);
            if (hash_find(mangled, cc->global_syms, HTT_CLASS | HTT_INTERNAL_TYPE))
            {
                found_qual = true;
            }
        }
    }
    cc->no_pmt--;
    lex_restore(cc, &m);
    return found_qual;
}

bool prs_is_func_def(compiler_ctx_t *cc)
{
    if (!_peek_type_start(cc))
    {
        return false;
    }

    /* Save lexer state -- peek ahead for TYPE [*...] IDENT '(' */
    lex_mark_t m;
    lex_save(cc, &m);

    /* Advance: skip type keyword (and :: IDENT if qualified) */
    cc->no_pmt++;
    lex(cc);
    if (cc->token == TOK_SCOPE)
    {
        lex(cc);  /* :: */
        if (cc->token == TOK_IDENT)
        {
            lex(cc);  /* type name */
        }
    }

    /* Skip pointer stars */
    while (cc->token == TOK_STAR)
    {
        lex(cc);
    }

    /* Must be IDENT followed by '(' for function def */
    bool is_func = false;
    if (cc->token == TOK_IDENT)
    {
        lex(cc);
        if (cc->token == TOK_LPAREN)
        {
            is_func = true;
        }
    }
    cc->no_pmt--;
    lex_restore(cc, &m);
    return is_func;
}

/* ==================================================================== */
/* lex_stmt_to_bin -- compile ONE top-level statement                   */
/* ==================================================================== */

static void _prs_prefixed_fun(compiler_ctx_t *cc, bool is_extern)
{
    lex(cc);  /* consume 'extern' or 'inline' */
    if (is_extern)
    {
        cc->extern_prefix = true;
    }
    else
    {
        cc->inline_prefix = true;
    }

    if (prs_is_func_def(cc))
    {
        prs_fun(cc);
    }
    else
    {
        lang_error(cc, is_extern
                   ? "expected function declaration after 'extern'"
                   : "expected function definition after 'inline'");
    }

    if (is_extern)
    {
        cc->extern_prefix = false;
    }
    else
    {
        cc->inline_prefix = false;
    }
}

void *lex_stmt_to_bin(compiler_ctx_t *cc, i64 *out_size)
{
    if (out_size)
    {
        *out_size = 0;
    }
    cc->last_was_expr = false;
    cc->last_call_void = false;

    /* Constructs accepted in both normal and Ctrl+Enter hot-patch mode */
    if (cc->token == TOK_KW_INLINE)
    {
        _prs_prefixed_fun(cc, false);
        return (0);
    }
    if (prs_is_func_def(cc))
    {
        prs_fun(cc);
        return (0);
    }
    if (cc->token == TOK_KW_NAMESPACE)
    {
        prs_namespace(cc);
        return (0);
    }

    if (cc->flags & CCF_HOTPATCH)
    {
        lang_error(cc, "Ctrl+Enter hot-patch only accepts function definitions");
        lex(cc);
        return (0);
    }

    /* extern declaration: extern TYPE NAME(params); */
    if (cc->token == TOK_KW_EXTERN)
    {
        _prs_prefixed_fun(cc, true);
        return (0);
    }

    /* 'using' directive: using <namespace>; */
    if (cc->token == TOK_KW_USING)
    {
        lex(cc);  /* consume 'using' */
        if (cc->token != TOK_IDENT)
        {
            lang_error(cc, "expected namespace name after 'using'");
        }
        else
        {
            strncpy(cc->using_namespace, cc->cur_str_buf,
                    sizeof(cc->using_namespace) - 1);
            cc->using_namespace[sizeof(cc->using_namespace) - 1] = '\0';
            lex_after_stmt(cc);  /* consume namespace name / peek optional ';' */
            if (cc->token == TOK_SEMICOLON)
            {
                lex_after_stmt(cc);
            }
        }
        return (0);
    }

    if (cc->token == TOK_KW_STRUCT || cc->token == TOK_KW_UNION)
    {
        prs_class(cc);
        return (0);
    }
    if (cc->token == TOK_KW_ENUM)
    {
        prs_enum(cc);
        return (0);
    }

    /* Top-level typedef: dispatches through prs_stmt */
    if (cc->token == TOK_KW_TYPEDEF)
    {
        ic_init(cc);
        prs_stmt(cc);
        return (0);
    }

    /* Top-level 'const' qualifier -- consume, then proceed to var/func detection */
    if (cc->token == TOK_KW_CONST)
    {
        lex(cc);
    }

    /* Global variable declaration: TYPE [*...] IDENT (not followed by '(') */
    if (_peek_type_start(cc))
    {
        prs_glbl_var_lst(cc);
        return (0);
    }

    /* Top-level expression/statement -- discard any pending doc comment */
    cc->doc_buf_len = 0;

    switch (cc->token)
    {
    case TOK_KW_IF: case TOK_KW_WHILE: case TOK_KW_FOR: case TOK_KW_DO:
    case TOK_KW_SWITCH: case TOK_KW_RETURN: case TOK_KW_BREAK:
    case TOK_KW_CONTINUE: case TOK_KW_GOTO: case TOK_KW_UNSAFE:
    case TOK_KW_ASM: case TOK_KW_STATIC: case TOK_LBRACE:
    case TOK_SEMICOLON: case TOK_EOF:
        break;
    default:
        cc->last_was_expr = true;
        break;
    }

    ic_init(cc);
    cc->frame_min_offset = 0;
    ic_add(cc, IC_ENTER, 0, (0));
    ic_node_t *enter_node = cc->ic_head.prev;
    prs_stmt(cc);
    ic_add(cc, IC_LEAVE, 0, (0));

    /* Compute frame size from top-level locals (e.g. for-loop inits) */
    i64 frame_size = 0;
    member_lst_t *lv = cc->local_vars;
    while (lv)
    {
        i64 end = -(lv->offset);
        if (end > frame_size)
        {
            frame_size = end;
        }
        lv = lv->next;
    }
    /* Account for scoped locals freed by block restore (inner for-loop vars) */
    if (-cc->frame_min_offset > frame_size)
    {
        frame_size = -cc->frame_min_offset;
    }
    frame_size = (frame_size + 15) & ~15;
    enter_node->ic_data = frame_size;

    /* Build top-level debug info before freeing locals */
    if ((cc->flags & CCF_DEBUG) && !(cc->flags & CCF_HOTPATCH))
    {
        u32 end_ln = cc->last_end_line ? cc->last_end_line : cc->line_num;
        prs_retire_scoped_locals(cc, (0), end_ln);
        lang_free_debug_info(cc->top_level_dbg);
        cc->top_level_dbg = prs_build_debug_info(cc->dbg_locals, 1, end_ln);
        lang_free_member_list(cc->dbg_locals);
        cc->dbg_locals = (0);
    }

    /* Free locals -- scoped to this statement */
    lang_free_member_list(cc->local_vars);
    cc->local_vars = (0);

    if (cc->error_cnt > 0)
    {
        return (0);
    }

    void *code = coc_compile(cc, out_size, (0), (0));
    return code;
}

/* ==================================================================== */
/* exec_cmd_line -- the JIT loop: while (token != EOF) lex_stmt_to_bin  */
/* ==================================================================== */

/* Advance past a completed statement/block without triggering an early REPL
   prompt before exec_cmd_line compiles and executes the finished construct. */
void lex_after_stmt(compiler_ctx_t *cc)
{
    if (cc->pmt_fn && cc->brace_depth == 0 && !cc->in_do_body
        && cc->current_namespace[0] == '\0')
    {
        cc->no_pmt++;
        lex(cc);
        cc->no_pmt--;
        return;
    }
    lex(cc);
}

static void _pmt_drain_error(compiler_ctx_t *cc)
{
    while (cc->include_stk)
    {
        include_stk_t *frame = cc->include_stk;
        if (cc->own_src && cc->src)
        {
            free(cc->src);
        }
        cc->src         = frame->src;
        cc->pos         = frame->pos;
        cc->src_len     = frame->src_len;
        cc->filename    = frame->filename;
        cc->line_num    = frame->line_num;
        cc->own_src     = frame->own_src;
        cc->include_stk = frame->next;
        free(frame);
    }
    cc->include_depth = 0u;
    while (*cc->pos != '\0')
    {
        cc->pos++;
    }
    cc->error_cnt = 0;
    cc->pmt_cancelled = false;
    cc->brace_depth = 0;
    cc->in_do_body = 0;
    cc->active_switch = (0);
    cc->cur_arr_dim.cnt = 0;
    cc->doc_buf_len = 0;
    cc->current_namespace[0] = '\0';
    /* A bad statement does not revoke a previous using directive. */
    cc->last_expr_class = (0);
    lex(cc);
}

typedef i64 (*jit_guarded_fn)(void *arg);

static bool _run_with_jit_abort(jit_guarded_fn fn, void *arg, i64 *out_result)
{
    void *self = (void *)task_current();
    bool own_abort = (!g_jit_abort_active || g_jit_abort_task == self);
    int saved_active = g_jit_abort_active;
    void *saved_task = g_jit_abort_task;
    jmp_buf_t saved_buf;
    volatile bool aborted = false;

    if (own_abort)
    {
        if (saved_active)
        {
            saved_buf = g_jit_abort_buf;
        }
        g_jit_break = 0;
        g_jit_abort_task = self;
        g_jit_abort_active = 1;
    }
    if (!own_abort || k_setjmp(&g_jit_abort_buf) == 0)
    {
        i64 res = fn(arg);
        if (out_result)
        {
            *out_result = res;
        }
    }
    else
    {
        task_t *cur = task_current();
        if (cur)
        {
            cur->win_sink_batch_depth = 0;
        }
        hook_abort_task(cur ? cur->id : 0u);
        aborted = true;
        printf("\n*** JIT aborted (Ctrl+Shift+C) ***\n");
    }
    if (own_abort)
    {
        if (saved_active)
        {
            g_jit_abort_buf = saved_buf;
        }
        g_jit_abort_active = saved_active;
        g_jit_abort_task = saved_task;
    }

    return aborted;
}

static i64 _call_jit_thunk(void *code)
{
    typedef i64 (*jit_fn)(void);
    i64 res = ((jit_fn)code)();
    dbg_serial("EXEC: done\r\n");
    return res;
}

static i64 _call_exec_cmd_line(void *arg)
{
    exec_cmd_line((compiler_ctx_t *)arg);
    return 0;
}

void exec_cmd_line(compiler_ctx_t *cc)
{
    bool track_prog = (!cc->pmt_fn && !(cc->flags & CCF_HOTPATCH));
    lang_progress_t saved_prog;
    if (track_prog)
    {
        _lang_prog_begin(cc, &saved_prog);
    }

    lex(cc);

    for (;;)
    {
        if (cc->error_cnt > 0)
        {
            cc->total_error_cnt += cc->error_cnt;
            if (cc->abort_on_error)
            {
                break;
            }
            if (cc->pmt_fn)
            {
                _pmt_drain_error(cc);
                continue;
            }
            cc->error_cnt = 0;
        }
        if (cc->token == TOK_EOF)
        {
            if (!cc->pmt_fn || cc->pmt_eof || cc->abort_on_error)
            {
                break;
            }
            lex(cc);
            if (cc->token == TOK_EOF && cc->pmt_eof)
            {
                break;
            }
            continue;
        }
        /* Skip bare/trailing semicolons */
        if (cc->token == TOK_SEMICOLON)
        {
            lex(cc);
            continue;
        }

        cc->error_cnt = 0;
        cc->last_expr_class = (0);
        i64 code_size = 0;
        char *pos_before = cc->pos;
        void *code = lex_stmt_to_bin(cc, &code_size);
        cc->total_error_cnt += cc->error_cnt;

        if (code && code_size > 0 && cc->error_cnt == 0)
        {
            if (cc->flags & CCF_HOTPATCH)
            {
                lang_free_jit_code(cc, code);
                continue;
            }

            /* Fire pre-exec hook (e.g. plant breakpoints before first execution) */
            if (hook_active(HOOK_LANG_PRE_EXEC))
            {
                hook_emit(HOOK_LANG_PRE_EXEC, cc);
            }

            /* Execute the compiled top-level statement */
            dbg_printf("EXEC: fn=%p size=%lld\r\n", code, code_size);
            i64 result = 0;
            bool aborted = _run_with_jit_abort(_call_jit_thunk, code, &result);

            /* Auto-print expression results in REPL mode */
            if (!aborted && cc->last_was_expr && cc->pmt_fn && !cc->last_call_void)
            {
                hash_class_t *rc = cc->last_expr_class;
                if (rc && rc->ptr_stars_cnt == 0 && rc->raw_type == RT_F64)
                {
                    char fbuf[64];
                    fmt_f64_bits(fbuf, sizeof(fbuf), (uint64_t)result, 6);
                    printf("%s\n", fbuf);
                }
                else if (rc && rc->ptr_stars_cnt == 0 && rc->raw_type == RT_F32)
                {
                    union { f32 f; u32 u; } uf;
                    union { f64 d; u64 u; } ud;
                    uf.u = (u32)(u64)result;
                    ud.d = (f64)uf.f;
                    char fbuf[64];
                    fmt_f64_bits(fbuf, sizeof(fbuf), ud.u, 6);
                    printf("%s\n", fbuf);
                }
                else if (rc && rc->ptr_stars_cnt > 0)
                {
                    printf("0x%llx\n", (unsigned long long)(u64)result);
                }
                else if (rc && rc->ptr_stars_cnt == 0 && rc->raw_type == RT_BOOL)
                {
                    printf("%s\n", result ? "true" : "false");
                }
                else if (rc && rc->ptr_stars_cnt == 0 &&
                         (rc->raw_type == RT_U8 || rc->raw_type == RT_U16 ||
                          rc->raw_type == RT_U32 || rc->raw_type == RT_U64))
                {
                    printf("%llu\n", (unsigned long long)(u64)result);
                }
                else
                {
                    printf("%lld\n", (long long)result);
                }
            }

            /* Reclaim transient top-level statement code (persistent functions
               are compiled separately into sym->fn_ptr; keep when CCF_LIVE or stmt_map active) */
            if (!(cc->flags & CCF_LIVE) && !cc->stmt_map)
            {
                lang_free_jit_code(cc, code);
            }

            if (track_prog)
            {
                lang_prog_stmt_done(cc, code_size);
            }

            if (aborted && !cc->pmt_fn)
            {
                break;
            }
        }
        else if (cc->error_cnt > 0)
        {
            dbg_printf("EXEC: skip (errors=%d)\r\n", cc->error_cnt);
            if (cc->abort_on_error)
            {
                break;
            }
            /* In PMT mode, drain any open include stack + rest of line so
               errors (e.g. missing #include) re-prompt instead of exiting. */
            if (cc->pmt_fn)
            {
                _pmt_drain_error(cc);
            }
            else
            {
                cc->error_cnt = 0;
                if (cc->pos == pos_before)
                {
                    lex(cc);
                }
            }
        }
        else if (track_prog)
        {
            lang_prog_maybe_yield(cc);
        }
    }

    if (track_prog)
    {
        bool had_err = (cc->total_error_cnt > 0 || cc->error_cnt > 0);
        _lang_prog_end(cc, &saved_prog, had_err);
    }
}

/* ==================================================================== */
/* compiler_entry -- top-level entry point for callers (fool, commands)  */
/* ==================================================================== */

i32 compiler_entry(void *task, char *source, char *filename)
{
    (void)task;

    compiler_ctx_t *cc = compiler_ctx_new(source, 0, filename);
    if (!cc)
    {
        return -1;
    }

    cc->abort_on_error = true;
    bool aborted = _run_with_jit_abort(_call_exec_cmd_line, cc, (0));

    if (aborted && cc->prog_active)
    {
        _lang_prog_end(cc, (0), true);
    }

    i32 rc = (aborted || cc->total_error_cnt > 0 || cc->error_cnt > 0) ? -1 : 0;
    compiler_ctx_del(cc);
    return rc;
}

/* ==================================================================== */
/* lang_compile_file -- unified FPFS loader + optional verbose progress */
/* ==================================================================== */

typedef struct {
    char     last_file[64];
    uint64_t last_print_us;
} lang_cli_prog_state_t;

static int32_t _lang_cli_verbose_cb(uint32_t hook_id, void *payload, void *ctx)
{
    (void)hook_id;
    const lang_progress_t *p = (const lang_progress_t *)payload;
    lang_cli_prog_state_t *st = (lang_cli_prog_state_t *)ctx;
    if (!p || !st)
    {
        return HOOK_CONTINUE;
    }
    if (p->phase == LANG_PHASE_DONE)
    {
        return HOOK_CONTINUE;
    }

    bool file_changed = (strcmp(st->last_file, p->cur_file) != 0);
    if (!file_changed && (p->elapsed_us - st->last_print_us) < 120000ULL)
    {
        return HOOK_CONTINUE;
    }

    _prog_copy_str(st->last_file, sizeof(st->last_file), p->cur_file);
    st->last_print_us = p->elapsed_us;

    u32 pct = p->pct_permille / 10u;
    u32 kb  = (p->code_bytes + 1023u) / 1024u;
    u32 ms  = (u32)(p->elapsed_us / 1000ULL);
    cprintf(COL_CYAN, "  [%3u%%] %s (%u files, %u fns, %u KB, %u ms)\n",
            pct, p->cur_file, p->files_done, p->funcs_done, kb, ms);
    return HOOK_CONTINUE;
}

i32 lang_compile_file(const char *path, u32 cf_flags)
{
    bool show_banner = (cf_flags & LANG_CF_BANNER) != 0u;
    bool verbose     = (cf_flags & LANG_CF_VERBOSE) != 0u;

    if (!path || !path[0])
    {
        if (show_banner)
        {
            cprintf(COL_RED, "load: no path\n");
        }
        return -1;
    }

    fpfs_dirent_t ent;
    task_t *me = task_current();
    uint32_t cwd_lba  = me ? me->cwd_lba  : 0u;
    uint32_t cwd_secs = me ? me->cwd_secs : 0u;

    if (fpfs_resolve_path(path, cwd_lba, cwd_secs, &ent) < 0)
    {
        if (show_banner)
        {
            cprintf(COL_RED, "load: '%s' not found\n", path);
        }
        else
        {
            dbg_printf("LANG: '%s' not found\r\n", path);
        }
        return -1;
    }
    if ((ent.flags & FPFS_FLAG_DIR) || ent.size == 0u)
    {
        if (show_banner)
        {
            cprintf(COL_RED, "load: bad file or size %u\n", ent.size);
        }
        else
        {
            dbg_printf("LANG: bad file '%s' (size=%u)\r\n", path, ent.size);
        }
        return -1;
    }

    char *buf = (char *)malloc(ent.size + 1u);
    if (!buf)
    {
        if (show_banner)
        {
            cprintf(COL_RED, "load: OOM\n");
        }
        else
        {
            dbg_printf("LANG: OOM loading '%s'\r\n", path);
        }
        return -1;
    }

    if (fpfs_read(&ent, buf, ent.size) < 0)
    {
        free(buf);
        if (show_banner)
        {
            cprintf(COL_RED, "load: read error\n");
        }
        else
        {
            dbg_printf("LANG: read error '%s'\r\n", path);
        }
        return -1;
    }
    buf[ent.size] = '\0';

    dbg_printf("LOAD: compiling '%s' (%u bytes)\r\n", path, ent.size);

    lang_cli_prog_state_t cli_st;
    uint32_t verbose_handle = 0u;
    if (verbose)
    {
        memset(&cli_st, 0, sizeof(cli_st));
        verbose_handle = hook_on_tagged(HOOK_LANG_PROGRESS, _lang_cli_verbose_cb,
                                        &cli_st, HOOK_F_TASK_LOCAL, 0, "lang_cli_verbose");
    }

    i32 rc = compiler_entry(me, buf, (char *)path);

    if (verbose_handle != 0u)
    {
        hook_off(verbose_handle);
    }

    free(buf);

    if (rc < 0)
    {
        if (show_banner)
        {
            cprintf(COL_RED, "load: FAILED '%s'\n", path);
        }
        else
        {
            dbg_printf("COMPILE: FAILED '%s'\r\n", path);
        }
        return -1;
    }

    if (show_banner)
    {
        if (verbose)
        {
            lang_progress_t fin;
            if (lang_get_last_progress(&fin))
            {
                u32 kb = (fin.code_bytes + 1023u) / 1024u;
                u32 ms = (u32)(fin.elapsed_us / 1000ULL);
                cprintf(COL_GREEN, "load: OK '%s' (%u files, %u fns, %u KB JIT, %u ms)\n",
                        path, fin.files_done, fin.funcs_done, kb, ms);
            }
            else
            {
                cprintf(COL_GREEN, "load: OK '%s'\n", path);
            }
        }
        else
        {
            cprintf(COL_GREEN, "load: OK '%s'\n", path);
        }
    }
    else
    {
        dbg_printf("COMPILE: OK '%s'\r\n", path);
    }
    return 0;
}

i32 jit_module_compile_buf(jit_module_t *mod, const char *src,
                           const char *filename, u32 cc_flags)
{
    if (!mod || !src)
    {
        return -1;
    }

    task_t *me = task_current();
    if (!me)
    {
        return -1;
    }

    mod->last_err[0] = '\0';
    uint32_t diag_h = hook_on_tagged(HOOK_LANG_DIAG, _jit_mod_diag_cb, mod,
                                     HOOK_F_TASK_LOCAL, 0, "jit_mod_diag");

    heap_t *prev_override = me->alloc_override;
    me->alloc_override = &mod->heap;

    compiler_ctx_t *cc = compiler_ctx_new_for_module(
        mod, (char *)src, cc_flags,
        (char *)(filename ? filename : mod->name));
    if (!cc)
    {
        me->alloc_override = prev_override;
        if (diag_h)
        {
            hook_off(diag_h);
        }
        _prog_copy_str(mod->last_err, sizeof(mod->last_err), "out of memory");
        return -1;
    }

    cc->abort_on_error = true;
    bool aborted = _run_with_jit_abort(_call_exec_cmd_line, cc, (0));

    if (aborted && cc->prog_active)
    {
        _lang_prog_end(cc, (0), true);
    }

    i32 rc = (aborted || cc->total_error_cnt > 0 || cc->error_cnt > 0) ? -1 : 0;
    compiler_ctx_del(cc);

    me->alloc_override = prev_override;
    if (diag_h)
    {
        hook_off(diag_h);
    }
    return rc;
}

i32 jit_module_compile_file(jit_module_t *mod, const char *path, u32 cf_flags)
{
    if (!mod || !path || !path[0])
    {
        return -1;
    }

    fpfs_dirent_t ent;
    task_t *me = task_current();
    uint32_t cwd_lba = me ? me->cwd_lba : 0u;
    uint32_t cwd_secs = me ? me->cwd_secs : 0u;

    mod->last_err[0] = '\0';

    if (fpfs_resolve_path(path, cwd_lba, cwd_secs, &ent) < 0)
    {
        snprintf(mod->last_err, sizeof(mod->last_err), "file not found: %s", path);
        return -1;
    }
    if ((ent.flags & FPFS_FLAG_DIR) || ent.size == 0u)
    {
        snprintf(mod->last_err, sizeof(mod->last_err), "invalid file: %s", path);
        return -1;
    }

    char *buf = (char *)malloc(ent.size + 1u);
    if (!buf)
    {
        _prog_copy_str(mod->last_err, sizeof(mod->last_err), "out of memory");
        return -1;
    }
    if (fpfs_read(&ent, buf, ent.size) < 0)
    {
        free(buf);
        snprintf(mod->last_err, sizeof(mod->last_err), "read error: %s", path);
        return -1;
    }
    buf[ent.size] = '\0';

    bool verbose = (cf_flags & LANG_CF_VERBOSE) != 0u;
    lang_cli_prog_state_t cli_st;
    uint32_t verbose_handle = 0u;
    if (verbose)
    {
        memset(&cli_st, 0, sizeof(cli_st));
        verbose_handle = hook_on_tagged(HOOK_LANG_PROGRESS, _lang_cli_verbose_cb,
                                        &cli_st, HOOK_F_TASK_LOCAL, 0, "jit_mod_verbose");
    }

    i32 rc = jit_module_compile_buf(mod, buf, path, CCF_LIVE);

    if (verbose_handle != 0u)
    {
        hook_off(verbose_handle);
    }
    free(buf);
    return rc;
}

i32 jit_module_hotpatch(jit_module_t *mod, const char *slice,
                        const char *filename, u32 start_line)
{
    if (!mod || !slice || !slice[0])
    {
        return -1;
    }

    task_t *me = task_current();
    if (!me)
    {
        return -1;
    }

    mod->last_err[0] = '\0';
    uint32_t diag_h = hook_on_tagged(HOOK_LANG_DIAG, _jit_mod_diag_cb, mod,
                                     HOOK_F_TASK_LOCAL, 0, "jit_mod_hp_diag");

    heap_t *prev_override = me->alloc_override;
    me->alloc_override = &mod->heap;

    compiler_ctx_t *cc = compiler_ctx_new_for_module(
        mod, (char *)slice, CCF_LIVE | CCF_HOTPATCH,
        (char *)(filename ? filename : mod->name));
    if (!cc)
    {
        me->alloc_override = prev_override;
        if (diag_h)
        {
            hook_off(diag_h);
        }
        _prog_copy_str(mod->last_err, sizeof(mod->last_err), "out of memory");
        return -1;
    }

    cc->line_num = (start_line > 0u) ? start_line : 1u;
    cc->abort_on_error = true;
    exec_cmd_line(cc);

    bool had_err = (cc->total_error_cnt > 0 || cc->error_cnt > 0);
    bool ok = (!had_err && cc->hotpatched_fun != (0));
    if (!ok && !had_err && mod->last_err[0] == '\0')
    {
        _prog_copy_str(mod->last_err, sizeof(mod->last_err),
                       "function not found in active module");
    }

    compiler_ctx_del(cc);
    me->alloc_override = prev_override;
    if (diag_h)
    {
        hook_off(diag_h);
    }
    return ok ? 0 : -1;
}

MOSL_EXPORT_SIG(lang_compile_file,      "(str path, u32 flags = 0) -> i32");
MOSL_EXPORT_SIG(lang_get_progress,      "(ptr out) -> i32");
MOSL_EXPORT_SIG(lang_get_last_progress, "(ptr out) -> i32");
MOSL_EXPORT_SIG(lang_get_base_ht,       "() -> ptr");
MOSL_EXPORT_SIG(lang_get_task_ht,       "() -> ptr");
MOSL_EXPORT_SIG(jit_module_create,      "(str name, ptr parent_ht) -> ptr");
MOSL_EXPORT_SIG(jit_module_compile_file,"(ptr mod, str path, u32 cf_flags = 0) -> i32");
MOSL_EXPORT_SIG(jit_module_compile_buf, "(ptr mod, str src, str filename, u32 cc_flags = 0) -> i32");
MOSL_EXPORT_SIG(jit_module_hotpatch,    "(ptr mod, str slice, str filename, u32 start_line = 1) -> i32");
MOSL_EXPORT_SIG(jit_module_find_fn,     "(ptr mod, str name) -> ptr");
MOSL_EXPORT_SIG(jit_module_find_var,    "(ptr mod, str name) -> ptr");
MOSL_EXPORT_SIG(jit_module_get_ht,      "(ptr mod) -> ptr");
MOSL_EXPORT_SIG(jit_module_last_error,  "(ptr mod) -> str");
MOSL_EXPORT_SIG(jit_module_destroy,     "(ptr mod) -> U0");
MOSL_EXPORT_SIG(jit_call0,              "(ptr fn) -> i64");
MOSL_EXPORT_SIG(jit_call1,              "(ptr fn, u64 a0) -> i64");
MOSL_EXPORT_SIG(jit_call2,              "(ptr fn, u64 a0, u64 a1) -> i64");
MOSL_EXPORT_SIG(jit_call3,              "(ptr fn, u64 a0, u64 a1, u64 a2) -> i64");
MOSL_EXPORT_SIG(jit_call4,              "(ptr fn, u64 a0, u64 a1, u64 a2, u64 a3) -> i64");

/* ==================================================================== */
/* lang_forget -- remove a named symbol from current task's table       */
/* ==================================================================== */

void lang_forget(const char *name)
{
    if (!name || !*name)
    {
        return;
    }
    task_t *t = task_current();
    hash_table_t *ht = (t && t->ht) ? t->ht : _root_ht;
    if (!ht)
    {
        return;
    }
    hash_entry_t *e = (hash_entry_t *)hash_find_local(name, ht, 0xFFFFFFFF);
    if (!e)
    {
        hash_entry_t *pe = (hash_entry_t *)hash_find(name, ht, 0xFFFFFFFF);
        if (pe)
        {
            printf("forget: cannot remove builtin/inherited '%s'\n", name);
        }
        return;
    }
    if ((e->type & (HTT_KEYWORD | HTT_INTERNAL_TYPE)) ||
        ((e->type & HTT_FUN) && (((hash_fun_t *)e)->flags & Ff_C_IMPORT)))
    {
        printf("forget: cannot remove builtin '%s'\n", name);
        return;
    }
    hash_remove(name, ht);
}
