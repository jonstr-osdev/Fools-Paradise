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

static void _free_member_list(member_lst_t *lst)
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

static void _free_debug_info(debug_info_t *di)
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

static void _free_jit_code(compiler_ctx_t *cc, void *code)
{
    if (!code)
    {
        return;
    }
    if (cc->code_heap)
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

void compiler_ctx_del(compiler_ctx_t *cc)
{
    if (!cc)
    {
        return;
    }

    /* Free active owned include source and include stack entries */
    if (cc->own_src && cc->src)
    {
        free(cc->src);
        cc->src = (0);
    }
    include_stk_t *stk = cc->include_stk;
    while (stk)
    {
        include_stk_t *next = stk->next;
        if (stk->own_src && stk->src)
        {
            free(stk->src);
        }
        free(stk);
        stk = next;
    }

    /* Free IC stack */
    ic_ctx_stk_t *ics = cc->ic_stk;
    while (ics)
    {
        ic_ctx_stk_t *next = ics->next;
        free(ics);
        ics = next;
    }

    /* Free IC nodes still on list */
    ic_init(cc);

    /* Free local var list and any unconsumed debug metadata */
    _free_member_list(cc->local_vars);
    cc->local_vars = (0);
    _free_member_list(cc->dbg_locals);
    cc->dbg_locals = (0);
    _free_debug_info(cc->top_level_dbg);
    cc->top_level_dbg = (0);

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

    /* Free PMT buffer if allocated */
    if (cc->pmt_buf)
    {
        free(cc->pmt_buf);
    }

    free(cc);
}

/* ==================================================================== */
/* _is_func_def -- peek ahead to detect TYPE IDENT '('                  */
/* ==================================================================== */

bool prs_is_func_def(compiler_ctx_t *cc)
{
    /* Current token must be a type keyword or a known type ident */
    tok_kind_t t = cc->token;
    if (t < TOK_KW_VOID || t > TOK_KW_BOOL)
    {
        if (t == TOK_IDENT)
        {
            hash_entry_t *he = (hash_entry_t *)_ns_find(cc, cc->cur_str_buf,
                                                         HTT_CLASS | HTT_INTERNAL_TYPE);
            if (!he)
            {
                /* Peek for qualified type ns::Type */
                char *save_pos2 = cc->pos;
                u32 save_line2 = cc->line_num;
                tok_kind_t save_tok2 = cc->token;
                token_val_t save_val2 = cc->token_val;
                hash_entry_t *save_he2 = cc->hash_entry;
                char save_buf2[CUR_STR_BUF_SIZE];
                memcpy(save_buf2, cc->cur_str_buf, sizeof(cc->cur_str_buf));

                char ns_name[CUR_STR_BUF_SIZE];
                memcpy(ns_name, cc->cur_str_buf, sizeof(cc->cur_str_buf));
                cc->no_pmt++;
                lex(cc);
                bool found_qual = false;
                if (cc->token == TOK_SCOPE)
                {
                    lex(cc);
                    if (cc->token == TOK_IDENT)
                    {
                        char mangled[CUR_STR_BUF_SIZE];
                        snprintf(mangled, sizeof(mangled), "%s::%s", ns_name, cc->cur_str_buf);
                        he = (hash_entry_t *)hash_find(mangled, cc->global_syms,
                                                       HTT_CLASS | HTT_INTERNAL_TYPE);
                        if (he)
                        {
                            found_qual = true;
                        }
                    }
                }
                cc->no_pmt--;

                /* Restore regardless */
                cc->pos = save_pos2;
                cc->line_num = save_line2;
                cc->token = save_tok2;
                cc->token_val = save_val2;
                cc->hash_entry = save_he2;
                memcpy(cc->cur_str_buf, save_buf2, sizeof(cc->cur_str_buf));

                if (!found_qual)
                {
                    return false;
                }
            }
        }
        else
        {
            return false;
        }
    }

    /* Save lexer state -- peek ahead */
    char *save_pos = cc->pos;
    u32 save_line = cc->line_num;
    tok_kind_t save_tok = cc->token;
    token_val_t save_val = cc->token_val;
    hash_entry_t *save_he = cc->hash_entry;
    char save_buf[CUR_STR_BUF_SIZE];
    memcpy(save_buf, cc->cur_str_buf, sizeof(cc->cur_str_buf));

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

    /* Must be IDENT */
    bool is_func = false;
    if (cc->token == TOK_IDENT)
    {
        lex(cc);
        /* Must be '(' for function def */
        if (cc->token == TOK_LPAREN)
        {
            is_func = true;
        }
    }
    cc->no_pmt--;

    /* Restore lexer state */
    cc->pos = save_pos;
    cc->line_num = save_line;
    cc->token = save_tok;
    cc->token_val = save_val;
    cc->hash_entry = save_he;
    memcpy(cc->cur_str_buf, save_buf, sizeof(cc->cur_str_buf));

    return is_func;
}

/* ==================================================================== */
/* lex_stmt_to_bin -- compile ONE top-level statement                   */
/* ==================================================================== */

void *lex_stmt_to_bin(compiler_ctx_t *cc, i64 *out_size)
{
    cc->last_was_expr = false;
    cc->last_call_void = false;

    if (cc->flags & CCF_HOTPATCH)
    {
        if (cc->token == TOK_KW_INLINE)
        {
            lex(cc);
            cc->inline_prefix = true;
            if (prs_is_func_def(cc))
            {
                prs_fun(cc);
                cc->inline_prefix = false;
                if (out_size)
                {
                    *out_size = 0;
                }
                return (0);
            }
            cc->inline_prefix = false;
            lang_error(cc, "expected function definition after 'inline'");
            if (out_size)
            {
                *out_size = 0;
            }
            return (0);
        }
        if (prs_is_func_def(cc))
        {
            prs_fun(cc);
            if (out_size)
            {
                *out_size = 0;
            }
            return (0);
        }
        if (cc->token == TOK_KW_NAMESPACE)
        {
            prs_namespace(cc);
            if (out_size)
            {
                *out_size = 0;
            }
            return (0);
        }
        lang_error(cc, "Ctrl+Enter hot-patch only accepts function definitions");
        lex(cc);
        if (out_size)
        {
            *out_size = 0;
        }
        return (0);
    }

    /* extern declaration: extern TYPE NAME(params); */
    if (cc->token == TOK_KW_EXTERN)
    {
        lex(cc);  /* consume 'extern' */
        cc->extern_prefix = true;
        if (prs_is_func_def(cc))
        {
            prs_fun(cc);
            cc->extern_prefix = false;
            if (out_size)
            {
                *out_size = 0;
            }
            return (0);
        }
        cc->extern_prefix = false;
        lang_error(cc, "expected function declaration after 'extern'");
        if (out_size)
        {
            *out_size = 0;
        }
        return (0);
    }

    /* inline function definition: inline TYPE NAME(params) { ... } */
    if (cc->token == TOK_KW_INLINE)
    {
        lex(cc);  /* consume 'inline' */
        cc->inline_prefix = true;
        if (prs_is_func_def(cc))
        {
            prs_fun(cc);
            cc->inline_prefix = false;
            if (out_size)
            {
                *out_size = 0;
            }
            return (0);
        }
        cc->inline_prefix = false;
        lang_error(cc, "expected function definition after 'inline'");
        if (out_size)
        {
            *out_size = 0;
        }
        return (0);
    }

    /* Detect function definition: TYPE [*...] IDENT '(' */
    if (prs_is_func_def(cc))
    {
        prs_fun(cc);
        if (out_size)
        {
            *out_size = 0;
        }
        return (0);
    }

    /* Detect global var or struct/enum at top level */
    if (cc->token == TOK_KW_NAMESPACE)
    {
        prs_namespace(cc);
        if (out_size)
        {
            *out_size = 0;
        }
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
        if (out_size)
        {
            *out_size = 0;
        }
        return (0);
    }

    if (cc->token == TOK_KW_STRUCT || cc->token == TOK_KW_UNION)
    {
        prs_class(cc);
        if (out_size)
        {
            *out_size = 0;
        }
        return (0);
    }
    if (cc->token == TOK_KW_ENUM)
    {
        prs_enum(cc);
        if (out_size)
        {
            *out_size = 0;
        }
        return (0);
    }

    /* Top-level typedef: dispatches through prs_stmt */
    if (cc->token == TOK_KW_TYPEDEF)
    {
        ic_init(cc);
        prs_stmt(cc);
        if (out_size)
        {
            *out_size = 0;
        }
        return (0);
    }

    /* Top-level 'const' qualifier -- consume, then proceed to var/func detection */
    if (cc->token == TOK_KW_CONST)
    {
        lex(cc);
    }

    /* Global variable declaration: TYPE [*...] IDENT (not followed by '(') */
    {
        bool is_type = false;
        if (cc->token >= TOK_KW_VOID && cc->token <= TOK_KW_BOOL)
        {
            is_type = true;
        }
        else if (cc->token == TOK_IDENT)
        {
            hash_entry_t *he = (hash_entry_t *)_ns_find(cc, cc->cur_str_buf,
                                                         HTT_CLASS | HTT_INTERNAL_TYPE);
            if (he)
            {
                is_type = true;
            }
            else
            {
                /* Check for qualified type: ns::Type */
                char *s_pos = cc->pos;
                u32 s_line = cc->line_num;
                tok_kind_t s_tok = cc->token;
                token_val_t s_val = cc->token_val;
                hash_entry_t *s_he = cc->hash_entry;
                char s_buf[CUR_STR_BUF_SIZE];
                memcpy(s_buf, cc->cur_str_buf, sizeof(cc->cur_str_buf));

                char ns_name[CUR_STR_BUF_SIZE];
                memcpy(ns_name, cc->cur_str_buf, sizeof(cc->cur_str_buf));
                cc->no_pmt++;
                lex(cc);
                if (cc->token == TOK_SCOPE)
                {
                    lex(cc);
                    if (cc->token == TOK_IDENT)
                    {
                        char mangled[CUR_STR_BUF_SIZE];
                        snprintf(mangled, sizeof(mangled), "%s::%s", ns_name, cc->cur_str_buf);
                        he = (hash_entry_t *)hash_find(mangled, cc->global_syms,
                                                       HTT_CLASS | HTT_INTERNAL_TYPE);
                        if (he)
                        {
                            is_type = true;
                        }
                    }
                }
                cc->no_pmt--;

                /* Restore lexer state -- prs_glbl_var_lst will re-parse */
                cc->pos = s_pos;
                cc->line_num = s_line;
                cc->token = s_tok;
                cc->token_val = s_val;
                cc->hash_entry = s_he;
                memcpy(cc->cur_str_buf, s_buf, sizeof(cc->cur_str_buf));
            }
        }
        if (is_type)
        {
            prs_glbl_var_lst(cc);
            if (out_size)
            {
                *out_size = 0;
            }
            return (0);
        }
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
        _free_debug_info(cc->top_level_dbg);
        cc->top_level_dbg = prs_build_debug_info(cc->dbg_locals, 1, end_ln);
        _free_member_list(cc->dbg_locals);
        cc->dbg_locals = (0);
    }

    /* Free locals -- scoped to this statement */
    _free_member_list(cc->local_vars);
    cc->local_vars = (0);

    if (cc->error_cnt > 0)
    {
        if (out_size)
        {
            *out_size = 0;
        }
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
                _free_jit_code(cc, code);
                continue;
            }

            /* Fire pre-exec hook (e.g. plant breakpoints before first execution) */
            if (cc->pre_exec)
            {
                cc->pre_exec(cc, cc->pre_exec_data);
            }

            /* Execute the compiled top-level statement */
            typedef i64 (*jit_fn)(void);
            jit_fn fn = (jit_fn)code;
            dbg_printf("EXEC: fn=%p size=%lld\r\n", code, code_size);

            void *self = (void *)task_current();
            bool own_abort = (!g_jit_abort_active || g_jit_abort_task == self);
            int saved_active = g_jit_abort_active;
            void *saved_task = g_jit_abort_task;
            jmp_buf_t saved_buf;
            volatile bool aborted = false;
            i64 result = 0;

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
                result = fn();
                dbg_serial("EXEC: done\r\n");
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
                _free_jit_code(cc, code);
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
        exec_cmd_line(cc);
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
