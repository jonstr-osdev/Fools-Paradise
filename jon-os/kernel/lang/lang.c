/*************************************************************************************//*
/
/ JON-STR 03-13-2026
/  - Compiler core -- compiler_entry, exec_cmd_line, lex_stmt_to_bin, lang_init
/  - TempleOS model: ExePutS → CmpCtrlNew → ExeCmdLine → CmpCtrlDel
/
*//*************************************************************************************/

#include "lang/lang.h"
#include "drivers/keyboard.h"
#include "task/task.h"
#include "mm/code_heap.h"
#include "fs/fpfs.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "stdlib/stdio.h"
#include "dbg.h"

/* Root hash table -- types + keywords, allocated from kernel boot heap.
   Per-task tables chain to this via parent pointer. */
static hash_table_t *_root_ht = (0);

/* JIT abort -- setjmp/longjmp target for Ctrl+Shift+C in non-debug paths */
jmp_buf_t    g_jit_abort_buf;
volatile int g_jit_abort_active = 0;
void        *g_jit_abort_task   = (0);

/* ==================================================================== */
/* lang_init -- called once at boot from kmain                          */
/* ==================================================================== */

void lang_init(void)
{
    if (_root_ht)
    {
        return;
    }
    _root_ht = hash_table_new(256, (0));
    type_init(_root_ht);
    keyword_init(_root_ht);
}

hash_table_t *lang_get_root_ht(void)
{
    return _root_ht;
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
        cc->filename    = frame->filename;
        cc->line_num    = frame->line_num;
        cc->own_src     = frame->own_src;
        cc->include_stk = frame->next;
        free(frame);
    }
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
            if (cc->pre_exec)
            {
                cc->pre_exec(cc, cc->pre_exec_data);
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

    i32 rc = (aborted || cc->total_error_cnt > 0 || cc->error_cnt > 0) ? -1 : 0;
    compiler_ctx_del(cc);
    return rc;
}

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
