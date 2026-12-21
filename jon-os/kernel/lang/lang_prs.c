/***********************************************************************************//*
/
/ JON-STR 03-13-2026
/  - Statement parser -- TempleOS PrsStmt equivalent
/  - Dispatches on token kind: blocks, declarations, expression stmts
/  - Control flow stubs (P11), return stub (P10)
/
*//************************************************************************************/

#include "lang/lang.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "stdlib/stdio.h"
#include "task/task.h"
#include "mm/code_heap.h"
#include "arch/asm.h"
#include "dbg/debugger.h"
#include "dbg.h"

/* ==================================================================== */
/* Helpers                                                              */
/* ==================================================================== */

static bool _is_type_token(compiler_ctx_t *cc)
{
    tok_kind_t t = cc->token;
    if (t >= TOK_KW_VOID && t <= TOK_KW_BOOL)
    {
        return true;
    }
    /* Also check if ident is a registered type */
    if (t == TOK_IDENT)
    {
        hash_entry_t *he = (hash_entry_t *)_ns_find(cc, cc->cur_str_buf,
                                                     HTT_CLASS | HTT_INTERNAL_TYPE);
        if (he)
        {
            return true;
        }

        /* Check for qualified type: ns::Type */
        char *save_pos = cc->pos;
        u32 save_line = cc->line_num;
        tok_kind_t save_tok = cc->token;
        token_val_t save_val = cc->token_val;
        hash_entry_t *save_he = cc->hash_entry;
        char save_buf[CUR_STR_BUF_SIZE];
        memcpy(save_buf, cc->cur_str_buf, sizeof(cc->cur_str_buf));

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
                    /* Restore and return true */
                    cc->no_pmt--;
                    cc->pos = save_pos;
                    cc->line_num = save_line;
                    cc->token = save_tok;
                    cc->token_val = save_val;
                    cc->hash_entry = save_he;
                    memcpy(cc->cur_str_buf, save_buf, sizeof(cc->cur_str_buf));
                    return true;
                }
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
    }
    return false;
}

static void _expect_semi(compiler_ctx_t *cc)
{
    if (cc->token == TOK_SEMICOLON)
    {
        cc->last_end_line = cc->line_num;
        lex_after_stmt(cc);
    }
    else
    {
        lang_error(cc, "expected ';'");
    }
}

/* ==================================================================== */
/* Forward decls                                                       */
/* ==================================================================== */

static void _prs_block(compiler_ctx_t *cc);
static void _prs_local_var_decl(compiler_ctx_t *cc);
static void _prs_local_var_decl_static(compiler_ctx_t *cc);
static void _prs_stmt_impl(compiler_ctx_t *cc, u32 cmp_flags);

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

static void _free_member_list(member_lst_t *lst)
{
    while (lst)
    {
        member_lst_t *nx = lst->next;
        if (lst->str)
        {
            free(lst->str);
        }
        free(lst);
        lst = nx;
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

static void _emit_implicit_numeric_cast(compiler_ctx_t *cc,
                                        hash_class_t *dst_type)
{
    hash_class_t *rhs = cc->last_expr_class;
    if (rhs && dst_type && !type_eq(rhs, dst_type)
        && (type_is_integer(rhs) || type_is_float(rhs))
        && (type_is_integer(dst_type) || type_is_float(dst_type)))
    {
        ic_add(cc, IC_TYPECAST, (i64)rhs->raw_type, dst_type);
    }
}

static bool _fast_lit_peek_safe(compiler_ctx_t *cc)
{
    char *p = cc->pos;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
    {
        p++;
    }
    if (*p == '#')
    {
        return false;
    }
    if (*p == '\0' && (cc->include_stk != (0) || cc->pmt_fn != (0)))
    {
        return false;
    }
    return true;
}

static i64 _canon_scalar_for_type(hash_class_t *dst_type, i64 val)
{
    if (!dst_type || dst_type->ptr_stars_cnt > 0)
    {
        return val;
    }
    switch (dst_type->raw_type)
    {
        case RT_U8:   return (i64)(u64)(u8)val;
        case RT_I8:   return (i64)(i8)val;
        case RT_U16:  return (i64)(u64)(u16)val;
        case RT_I16:  return (i64)(i16)val;
        case RT_U32:  return (i64)(u64)(u32)val;
        case RT_I32:  return (i64)(i32)val;
        case RT_BOOL: return val ? 1 : 0;
        default:      return val;
    }
}

static bool _try_fast_literal(compiler_ctx_t *cc, hash_class_t *dst_type,
                              i64 *out_val)
{
    if (dst_type && ((dst_type->member_lst && dst_type->ptr_stars_cnt == 0)
                     || dst_type->raw_type == RT_BOOL
                     || (dst_type->ptr_stars_cnt == 0 && dst_type->raw_type == RT_F32)))
    {
        return false;
    }

    bool dst_f64 = (dst_type && dst_type->ptr_stars_cnt == 0
                    && dst_type->raw_type == RT_F64);

    tok_kind_t t = cc->token;
    if (t == TOK_FLOAT32_LIT)
    {
        return false;
    }
    if (t != TOK_INT_LIT && t != TOK_CHAR_LIT && t != TOK_FLOAT_LIT
        && t != TOK_MINUS)
    {
        return false;
    }
    if (!dst_f64 && t == TOK_FLOAT_LIT)
    {
        return false;
    }
    if (dst_f64 && (t == TOK_INT_LIT || t == TOK_CHAR_LIT))
    {
        return false;
    }
    if (!_fast_lit_peek_safe(cc))
    {
        return false;
    }

    char         *save_pos  = cc->pos;
    u32           save_line = cc->line_num;
    tok_kind_t    save_tok  = cc->token;
    token_val_t   save_val  = cc->token_val;
    hash_entry_t *save_he   = cc->hash_entry;
    u32           save_doc  = cc->doc_buf_len;
    char save_buf[CUR_STR_BUF_SIZE];
    memcpy(save_buf, cc->cur_str_buf, sizeof(cc->cur_str_buf));

    i64 val = 0;
    bool ok = false;

    cc->no_pmt++;
    if (t == TOK_MINUS)
    {
        lex(cc);
        if (_fast_lit_peek_safe(cc))
        {
            if (!dst_f64 && (cc->token == TOK_INT_LIT || cc->token == TOK_CHAR_LIT))
            {
                val = (i64)(0ULL - (u64)cc->token_val.int_val);
                lex(cc);
                ok = (cc->token == TOK_COMMA || cc->token == TOK_RBRACE
                      || cc->token == TOK_SEMICOLON);
            }
            else if (dst_f64 && cc->token == TOK_FLOAT_LIT)
            {
                val = (i64)((u64)cc->token_val.int_val ^ (1ULL << 63));
                lex(cc);
                ok = (cc->token == TOK_COMMA || cc->token == TOK_RBRACE
                      || cc->token == TOK_SEMICOLON);
            }
        }
    }
    else
    {
        val = cc->token_val.int_val;
        lex(cc);
        ok = (cc->token == TOK_COMMA || cc->token == TOK_RBRACE
              || cc->token == TOK_SEMICOLON);
    }
    cc->no_pmt--;

    if (ok)
    {
        *out_val = dst_f64 ? val : _canon_scalar_for_type(dst_type, val);
        return true;
    }

    cc->pos = save_pos;
    cc->line_num = save_line;
    cc->token = save_tok;
    cc->token_val = save_val;
    cc->hash_entry = save_he;
    cc->doc_buf_len = save_doc;
    memcpy(cc->cur_str_buf, save_buf, sizeof(cc->cur_str_buf));
    cc->cur_str = cc->cur_str_buf;
    return false;
}

static bool _prs_const_expr_run(compiler_ctx_t *cc, hash_class_t *dst_type,
                                void *struct_dst, i64 *out_val)
{
    if (!struct_dst && _try_fast_literal(cc, dst_type, out_val))
    {
        return true;
    }

    ic_push(cc);
    ic_init(cc);
    member_lst_t *saved_locals = cc->local_vars;
    i64 saved_frame_min = cc->frame_min_offset;
    cc->frame_min_offset = 0;

    ic_add(cc, IC_ENTER, 0, (0));
    ic_node_t *enter_node = cc->ic_head.prev;

    if (struct_dst)
    {
        ic_add(cc, IC_IMM_I64, (i64)(uintptr_t)struct_dst, (0));
        ic_add(cc, IC_DUP, 0, (0));
    }

    bool saved_no_inline = cc->no_inline;
    cc->no_inline = true;
    prs_expression(cc, 1);
    cc->no_inline = saved_no_inline;

    if (struct_dst)
    {
        ic_add(cc, IC_ASSIGN, 0, dst_type);
    }
    else
    {
        if (dst_type && !(dst_type->member_lst && dst_type->ptr_stars_cnt == 0))
        {
            _emit_implicit_numeric_cast(cc, dst_type);
        }
        hash_class_t *ret_cls = cc->last_expr_class;
        /* An array expression may carry its element class here. Preserve
         * the full address for pointer initializers, even for i16 samples. */
        if (dst_type && (dst_type->ptr_stars_cnt || type_is_integer(dst_type) ||
                         type_is_float(dst_type) || type_is_bool(dst_type)))
        {
            ret_cls = dst_type;
        }
        ic_add(cc, IC_RETURN_VAL2, 0, ret_cls);
    }

    ic_add(cc, IC_LEAVE, 0, (0));

    i64 frame_size = (-cc->frame_min_offset + 15) & ~15;
    enter_node->ic_data = frame_size;

    bool has_err = (cc->error_cnt > 0);
    for (ic_node_t *n = cc->ic_head.next; !has_err && n != &cc->ic_head;
         n = n->next)
    {
        if (n->ic_code == IC_LOAD_LOCAL)
        {
            dbg_serial("EXPR_TO_BIN: rejected IC_LOAD_LOCAL (local var in const expr)\r\n");
            lang_error(cc, "expression must be a compile-time constant"
                       " (cannot use local variable)");
            has_err = true;
        }
    }

    void *code = (0);
    i64 code_sz = 0;
    if (!has_err)
    {
        bool saved_nsr = cc->no_stmt_record;
        u32 saved_flags = cc->flags;
        cc->no_stmt_record = true;
        cc->flags &= ~CCF_DEBUG;
        code = coc_compile(cc, &code_sz, (0), (0));
        cc->flags = saved_flags;
        cc->no_stmt_record = saved_nsr;
    }

    while (cc->local_vars && cc->local_vars != saved_locals)
    {
        member_lst_t *nx = cc->local_vars->next;
        if (cc->local_vars->str)
        {
            free(cc->local_vars->str);
        }
        free(cc->local_vars);
        cc->local_vars = nx;
    }
    cc->frame_min_offset = saved_frame_min;
    ic_pop(cc);

    if (code && code_sz > 0)
    {
        typedef i64 (*eval_fn)(void);
        i64 res = ((eval_fn)code)();
        if (out_val)
        {
            *out_val = res;
        }
        _free_jit_code(cc, code);
        return true;
    }
    _free_jit_code(cc, code);
    return false;
}

static void _glbl_store_val(u8 *dst, hash_class_t *cls, i64 elem_sz, i64 val)
{
    if (!dst)
    {
        return;
    }
    if (cls && cls->member_lst && cls->ptr_stars_cnt == 0)
    {
        if (val)
        {
            memcpy(dst, (void *)(uintptr_t)val, (size_t)elem_sz);
        }
        return;
    }
    i64 sz = elem_sz > 0 ? elem_sz : (cls ? cls->size : 8);
    switch (sz)
    {
        case 1:  *(u8  *)dst = (u8)val;  break;
        case 2:  *(u16 *)dst = (u16)val; break;
        case 4:  *(u32 *)dst = (u32)val; break;
        default: *(i64 *)dst = val;      break;
    }
}

void prs_retire_scoped_locals(compiler_ctx_t *cc, member_lst_t *saved_locals,
                              u32 end_line)
{
    if (!cc)
    {
        return;
    }

    bool keep_dbg = (cc->flags & CCF_DEBUG)
                 && (!(cc->flags & CCF_HOTPATCH) || cc->cur_fun != (0));

    member_lst_t *slice_head = (0);
    member_lst_t *slice_tail = (0);

    while (cc->local_vars && cc->local_vars != saved_locals)
    {
        member_lst_t *node = cc->local_vars;
        cc->local_vars = node->next;

        if (keep_dbg)
        {
            if (node->scope_end_line == 0)
            {
                node->scope_end_line = end_line;
            }
            node->next = (0);
            if (!slice_head)
            {
                slice_head = node;
                slice_tail = node;
            }
            else
            {
                slice_tail->next = node;
                slice_tail = node;
            }
        }
        else
        {
            if (node->str)
            {
                free(node->str);
            }
            free(node);
        }
    }

    if (slice_head)
    {
        slice_tail->next = cc->dbg_locals;
        cc->dbg_locals = slice_head;
    }
}

debug_info_t *prs_build_debug_info(member_lst_t *locals, u32 first_line,
                                   u32 last_line)
{
    u32 var_count = 0;
    member_lst_t *lv = locals;
    while (lv)
    {
        var_count++;
        lv = lv->next;
    }

    if (var_count == 0)
    {
        return (0);
    }

    debug_info_t *di = (debug_info_t *)malloc(sizeof(debug_info_t));
    if (!di)
    {
        return (0);
    }

    di->vars = (debug_var_t *)calloc(var_count, sizeof(debug_var_t));
    if (!di->vars)
    {
        free(di);
        return (0);
    }
    di->var_count  = var_count;
    di->first_line = first_line;
    di->last_line  = last_line;

    u32 idx = var_count;
    lv = locals;
    while (lv && idx > 0)
    {
        idx--;
        debug_var_t *dv = &di->vars[idx];
        if (lv->str)
        {
            size_t nlen = strlen(lv->str) + 1;
            dv->name = (char *)malloc(nlen);
            if (dv->name)
            {
                memcpy(dv->name, lv->str, nlen);
            }
        }
        dv->var_class      = lv->member_class;
        dv->rbp_offset     = lv->offset;
        dv->size           = lv->size;
        dv->flags          = lv->flags;
        dv->static_data    = lv->static_data;
        dv->dim            = lv->dim;
        dv->decl_line      = lv->decl_line;
        dv->scope_end_line = lv->scope_end_line;
        lv = lv->next;
    }

    /* Stable sort by decl_line so nested-scope locals appear in source order */
    for (u32 i = 1; i < var_count; i++)
    {
        debug_var_t tmp = di->vars[i];
        u32 j = i;
        while (j > 0 && di->vars[j - 1].decl_line > tmp.decl_line)
        {
            di->vars[j] = di->vars[j - 1];
            j--;
        }
        di->vars[j] = tmp;
    }

    return di;
}

/* ==================================================================== */
/* Namespace key mangling                                              */
/* ==================================================================== */

static const char *_ns_mangle(compiler_ctx_t *cc, const char *name,
                              char *buf, u32 bufsz)
{
    if (cc->current_namespace[0] != '\0')
    {
        snprintf(buf, bufsz, "%s::%s", cc->current_namespace, name);
        return buf;
    }
    return name;
}

/* ==================================================================== */
/* Namespace-aware symbol lookup                                       */
/*   1. Try bare name                                                  */
/*   2. If inside namespace block, try current_namespace::name         */
/*   3. If 'using' directive active, try using_namespace::name         */
/* ==================================================================== */

void *_ns_find(compiler_ctx_t *cc, const char *name, u64 type_mask)
{
    char buf[256];
    void *result;

    /* Try current namespace FIRST so global names never shadow locals in ns */
    if (cc->current_namespace[0] != '\0')
    {
        snprintf(buf, sizeof(buf), "%s::%s", cc->current_namespace, name);
        result = hash_find(buf, cc->global_syms, type_mask);
        if (result)
        {
            return result;
        }
    }

    result = hash_find(name, cc->global_syms, type_mask);
    if (result)
    {
        return result;
    }

    /* Try 'using' namespace */
    if (cc->using_namespace[0] != '\0')
    {
        snprintf(buf, sizeof(buf), "%s::%s", cc->using_namespace, name);
        result = hash_find(buf, cc->global_syms, type_mask);
        if (result)
        {
            return result;
        }
    }

    return (0);
}

/* ==================================================================== */
/* Control flow helpers                                                */
/* ==================================================================== */

/* Pre-allocate a label node (to be placed later) */
static ic_node_t *_new_label(void)
{
    ic_node_t *n = (ic_node_t *)calloc(1, sizeof(ic_node_t));
    if (n)
    {
        n->ic_code = IC_LABEL;
    }
    return n;
}

/* Insert a pre-allocated label at current IC chain position */
static void _place_label(compiler_ctx_t *cc, ic_node_t *lbl)
{
    lbl->prev = cc->ic_head.prev;
    lbl->next = &cc->ic_head;
    cc->ic_head.prev->next = lbl;
    cc->ic_head.prev = lbl;
}

/* Emit a jump linked to a target label node (via ic_class for fixup) */
static void _jmp_to(compiler_ctx_t *cc, u16 opcode, ic_node_t *target)
{
    ic_add(cc, opcode, 0, (0));
    cc->ic_head.prev->ic_class = (hash_class_t *)(void *)target;
}

/* Silent variant -- emits jump with ic_line=0 so codegen won't create a
 * stmt_map entry.  Used for structural jumps (if/while/for/switch) that
 * aren't user-written statements. */
static void _jmp_to_silent(compiler_ctx_t *cc, u16 opcode, ic_node_t *target)
{
    u32 saved = cc->line_num;
    cc->line_num = 0;
    ic_add(cc, opcode, 0, (0));
    cc->line_num = saved;
    cc->ic_head.prev->ic_class = (hash_class_t *)(void *)target;
}

/* ==================================================================== */
/* Control flow                                                        */
/* ==================================================================== */

/* Entry: 'if' keyword already consumed */
static void _prs_if(compiler_ctx_t *cc)
{
    /* Parse condition */
    if (cc->token != TOK_LPAREN)
    {
        lang_error(cc, "expected '(' after 'if'");
        return;
    }
    lex(cc);
    prs_expression(cc, 1);
    if (cc->token == TOK_RPAREN)
    {
        lex(cc);
    }
    else
    {
        lang_error(cc, "expected ')'");
    }

    ic_node_t *lb_else = _new_label();
    _jmp_to_silent(cc, IC_JZ, lb_else);

    /* Then body */
    prs_stmt(cc);

    if (cc->token == TOK_KW_ELSE)
    {
        lex(cc);
        ic_node_t *lb_end = _new_label();
        _jmp_to_silent(cc, IC_JMP, lb_end);
        _place_label(cc, lb_else);
        prs_stmt(cc);
        _place_label(cc, lb_end);
    }
    else
    {
        _place_label(cc, lb_else);
    }
}

/* Entry: 'while' keyword already consumed */
static void _prs_while(compiler_ctx_t *cc)
{
    /* Parse condition */
    if (cc->token != TOK_LPAREN)
    {
        lang_error(cc, "expected '(' after 'while'");
        return;
    }
    lex(cc);

    /* Top label (loop back target) */
    ic_add(cc, IC_LABEL, 0, (0));
    ic_node_t *lb_top = cc->ic_head.prev;

    prs_expression(cc, 1);
    if (cc->token == TOK_RPAREN)
    {
        lex(cc);
    }
    else
    {
        lang_error(cc, "expected ')'");
    }

    ic_node_t *lb_end = _new_label();
    _jmp_to_silent(cc, IC_JZ, lb_end);

    /* Save/set break+continue targets */
    ic_node_t *old_break = cc->lb_break;
    ic_node_t *old_cont = cc->lb_continue;
    cc->lb_break = lb_end;
    cc->lb_continue = lb_top;

    /* Body */
    prs_stmt(cc);

    cc->lb_break = old_break;
    cc->lb_continue = old_cont;

    /* Back-edge */
    _jmp_to_silent(cc, IC_JMP, lb_top);
    _place_label(cc, lb_end);
}

/* Entry: 'for' keyword already consumed */
static void _prs_for(compiler_ctx_t *cc)
{
    if (cc->token != TOK_LPAREN)
    {
        lang_error(cc, "expected '(' after 'for'");
        return;
    }
    lex(cc);

    member_lst_t *for_saved_locals = cc->local_vars;

    /* Init -- TempleOS model: PrsStmt with CMPF_PRS_SEMICOLON handles
     * empty ';', type decls, and comma-separated expression-stmts */
    _prs_stmt_impl(cc, CMPF_PRS_SEMICOLON);

    /* Capture condition IC into a detached list so we can place it at the
     * loop bottom: single taken branch and single back-edge per iteration. */
    ic_node_t cond_first = { 0 };
    ic_node_t *c_head = (0);
    ic_node_t *c_tail = (0);
    bool has_cond = false;
    if (cc->token != TOK_SEMICOLON)
    {
        has_cond = true;
        ic_push(cc);
        prs_expression(cc, 1);
        if (cc->ic_head.next != &cc->ic_head)
        {
            c_head = cc->ic_head.next;
            c_tail = cc->ic_head.prev;
            cc->ic_head.next = &cc->ic_head;
            cc->ic_head.prev = &cc->ic_head;
        }
        ic_pop(cc);
    }
    (void)cond_first;
    _expect_semi(cc);

    /* Capture increment IC into a detached list so it lands after body. */
    ic_node_t *i_head = (0);
    ic_node_t *i_tail = (0);
    if (cc->token != TOK_RPAREN)
    {
        ic_push(cc);
        _prs_stmt_impl(cc, 0);  /* no semicolon -- stops at ')' */
        if (cc->ic_head.next != &cc->ic_head)
        {
            i_head = cc->ic_head.next;
            i_tail = cc->ic_head.prev;
            cc->ic_head.next = &cc->ic_head;
            cc->ic_head.prev = &cc->ic_head;
        }
        ic_pop(cc);
    }

    if (cc->token == TOK_RPAREN)
    {
        lex(cc);
    }
    else
    {
        lang_error(cc, "expected ')'");
    }

    ic_node_t *lb_cond = _new_label();
    ic_node_t *lb_incr = _new_label();
    ic_node_t *lb_end  = _new_label();

    /* On entry: jump forward to condition test (no back-edge break check). */
    if (has_cond)
    {
        _jmp_to_silent(cc, IC_JMP, lb_cond);
    }

    /* Body label */
    ic_add(cc, IC_LABEL, 0, (0));
    ic_node_t *lb_body = cc->ic_head.prev;

    /* Save/set break+continue */
    ic_node_t *old_break = cc->lb_break;
    ic_node_t *old_cont = cc->lb_continue;
    cc->lb_break = lb_end;
    cc->lb_continue = lb_incr;

    prs_stmt(cc);

    cc->lb_break = old_break;
    cc->lb_continue = old_cont;

    /* Increment label (continue target) */
    _place_label(cc, lb_incr);
    if (i_head)
    {
        i_head->prev = cc->ic_head.prev;
        i_tail->next = &cc->ic_head;
        cc->ic_head.prev->next = i_head;
        cc->ic_head.prev = i_tail;
    }

    /* Condition label at bottom -> single back-edge to body */
    _place_label(cc, lb_cond);
    if (has_cond)
    {
        if (c_head)
        {
            c_head->prev = cc->ic_head.prev;
            c_tail->next = &cc->ic_head;
            cc->ic_head.prev->next = c_head;
            cc->ic_head.prev = c_tail;
        }
        _jmp_to_silent(cc, IC_JNZ, lb_body);
    }
    else
    {
        _jmp_to_silent(cc, IC_JMP, lb_body);
    }

    _place_label(cc, lb_end);

    prs_retire_scoped_locals(cc, for_saved_locals, cc->last_end_line);
    cc->local_vars = for_saved_locals;
}

/* Entry: 'do' keyword already consumed */
static void _prs_do_while(compiler_ctx_t *cc)
{
    /* Top label */
    ic_add(cc, IC_LABEL, 0, (0));
    ic_node_t *lb_top = cc->ic_head.prev;

    ic_node_t *lb_end = _new_label();
    ic_node_t *lb_cont = _new_label();

    /* Save/set break+continue */
    ic_node_t *old_break = cc->lb_break;
    ic_node_t *old_cont = cc->lb_continue;
    cc->lb_break = lb_end;
    cc->lb_continue = lb_cont;

    /* Body -- suppress early PMT prompt release until trailing 'while' is read */
    u8 old_in_do = cc->in_do_body;
    cc->in_do_body = (cc->brace_depth == 0) ? 1 : 0;
    prs_stmt(cc);
    cc->in_do_body = old_in_do;

    cc->lb_break = old_break;
    cc->lb_continue = old_cont;

    /* Continue goes to condition */
    _place_label(cc, lb_cont);

    /* 'while' (condition) ; */
    if (cc->token != TOK_KW_WHILE)
    {
        lang_error(cc, "expected 'while' after do body");
    }
    else
    {
        lex(cc);
    }
    if (cc->token != TOK_LPAREN)
    {
        lang_error(cc, "expected '('");
    }
    else
    {
        lex(cc);
    }
    prs_expression(cc, 1);
    if (cc->token == TOK_RPAREN)
    {
        lex(cc);
    }
    else
    {
        lang_error(cc, "expected ')'");
    }

    _jmp_to_silent(cc, IC_JNZ, lb_top);
    _place_label(cc, lb_end);
    _expect_semi(cc);
}

typedef struct {
    i64        val;
    i64        val_end;
    ic_node_t *label;
    bool       is_range;
} sw_case_t;

typedef struct {
    sw_case_t *cases;
    u32        case_count;
    u32        case_cap;
    ic_node_t *default_label;
} sw_ctx_t;

static void _prs_case_label(compiler_ctx_t *cc)
{
    lex(cc);

    /* Evaluate case value at compile-time */
    i64 csz = 0;
    void *ccode = lex_expression_to_bin(cc, &csz);
    i64 k_start = 0;
    if (ccode)
    {
        if (csz > 0)
        {
            typedef i64 (*cfn_t)(void);
            k_start = ((cfn_t)ccode)();
        }
        _free_jit_code(cc, ccode);
    }

    i64 k_end = k_start;
    bool is_range = false;

    /* Check for range: case lo .. hi: */
    if (cc->token == TOK_DOTDOT)
    {
        lex(cc);
        i64 csz2 = 0;
        void *ccode2 = lex_expression_to_bin(cc, &csz2);
        if (ccode2)
        {
            if (csz2 > 0)
            {
                typedef i64 (*cfn_t)(void);
                k_end = ((cfn_t)ccode2)();
            }
            _free_jit_code(cc, ccode2);
        }
        is_range = true;
        if (k_start > k_end)
        {
            i64 tmp = k_start;
            k_start = k_end;
            k_end = tmp;
        }
    }

    if (cc->token == TOK_COLON)
    {
        lex(cc);
    }
    else
    {
        lang_error(cc, "expected ':' after case");
    }

    sw_ctx_t *sw = (sw_ctx_t *)cc->active_switch;
    if (!sw)
    {
        lang_error(cc, "'case' outside switch");
        return;
    }

    /* Place body label at this position */
    ic_node_t *body_label = _new_label();
    _place_label(cc, body_label);

    /* Grow array if needed */
    if (sw->cases && sw->case_count >= sw->case_cap)
    {
        u32 new_cap = sw->case_cap * 2;
        sw_case_t *bigger = (sw_case_t *)malloc(sizeof(sw_case_t) * new_cap);
        if (bigger)
        {
            memcpy(bigger, sw->cases, sizeof(sw_case_t) * sw->case_count);
            free(sw->cases);
            sw->cases = bigger;
            sw->case_cap = new_cap;
        }
    }

    if (sw->cases && sw->case_count < sw->case_cap)
    {
        sw->cases[sw->case_count].val      = k_start;
        sw->cases[sw->case_count].val_end  = k_end;
        sw->cases[sw->case_count].label    = body_label;
        sw->cases[sw->case_count].is_range = is_range;
        sw->case_count++;
    }
}

static void _prs_default_label(compiler_ctx_t *cc)
{
    lex(cc);

    if (cc->token == TOK_COLON)
    {
        lex(cc);
    }
    else
    {
        lang_error(cc, "expected ':' after default");
    }

    sw_ctx_t *sw = (sw_ctx_t *)cc->active_switch;
    if (!sw)
    {
        lang_error(cc, "'default' outside switch");
        return;
    }

    ic_node_t *def_label = _new_label();
    _place_label(cc, def_label);
    sw->default_label = def_label;
}

/* Entry: 'switch' keyword already consumed.
 *
 * "Bodies first, dispatch after" layout:
 *
 *   DUP                      push switch value to stack
 *   JMP dispatch             skip past all case bodies
 *   body_0:                  case 0 label + body
 *   body_1:                  case 1 label + body (fallthrough is natural)
 *   ...
 *   JMP end                  catch-all: prevent fallthrough into dispatch
 *   dispatch:                dispatch section
 *     POP + SWITCH_TABLE     (dense: computed jump table)
 *     - OR -
 *     linear chain of DUP/IMM/EQ/JZ + JMP body  (sparse/range/few cases)
 *   end:
 */
static void _prs_switch(compiler_ctx_t *cc)
{
    /* Parse (expr) */
    if (cc->token != TOK_LPAREN)
    {
        lang_error(cc, "expected '(' after 'switch'");
        return;
    }
    lex(cc);
    prs_expression(cc, 1);
    if (cc->token == TOK_RPAREN)
    {
        lex(cc);
    }
    else
    {
        lang_error(cc, "expected ')'");
    }

    /* Push switch value to stack */
    ic_add(cc, IC_DUP, 0, (0));

    ic_node_t *lb_dispatch = _new_label();
    ic_node_t *lb_end      = _new_label();
    ic_node_t *old_break   = cc->lb_break;
    cc->lb_break = lb_end;

    /* Jump past bodies to dispatch section */
    _jmp_to_silent(cc, IC_JMP, lb_dispatch);

    if (cc->token != TOK_LBRACE)
    {
        lang_error(cc, "expected '{'");
        cc->lb_break = old_break;
        return;
    }
    cc->brace_depth++;
    lex(cc);

    /* ---- Collect case entries while parsing bodies ---- */
    sw_ctx_t sw;
    sw.case_cap      = 64;
    sw.case_count    = 0;
    sw.cases         = (sw_case_t *)malloc(sizeof(sw_case_t) * sw.case_cap);
    if (!sw.cases)
    {
        sw.case_cap = 0;
    }
    sw.default_label = (0);

    void *old_switch = cc->active_switch;
    cc->active_switch = &sw;

    while (cc->token != TOK_RBRACE && cc->token != TOK_EOF)
    {
        prs_stmt(cc);
    }

    cc->active_switch = old_switch;

    sw_case_t *cases         = sw.cases;
    u32        case_count    = sw.case_count;
    ic_node_t *default_label = sw.default_label;

    cc->brace_depth--;
    if (cc->token == TOK_RBRACE)
    {
        lex_after_stmt(cc);
    }

    /* Catch-all: prevent fallthrough from last body into dispatch */
    _jmp_to_silent(cc, IC_JMP, lb_end);

    /* ---- Dispatch section ---- */
    _place_label(cc, lb_dispatch);

    ic_node_t *no_match_target = default_label ? default_label : lb_end;

    /*
     * Decide whether to use a computed jump table.
     * Requirements: >=4 cases, no ranges, density >= 50%, table <= 1024,
     * and min_val fits in i32 (for sub encoding).
     */
    bool use_table = false;
    i64 tbl_min = 0, tbl_max = 0;

    if (case_count >= 4)
    {
        bool has_range = false;
        tbl_min = cases[0].val;
        tbl_max = cases[0].val;

        for (u32 i = 0; i < case_count; i++)
        {
            if (cases[i].is_range)
            {
                has_range = true;
                break;
            }
            if (cases[i].val < tbl_min)
            {
                tbl_min = cases[i].val;
            }
            if (cases[i].val > tbl_max)
            {
                tbl_max = cases[i].val;
            }
        }

        if (!has_range)
        {
            i64 range = tbl_max - tbl_min + 1;
            if (range > 0 && range <= 1024 &&
                tbl_min >= -2147483648LL && tbl_min <= 2147483647LL &&
                range <= 2147483647LL)
            {
                /* Density check: at least 50% of table slots occupied */
                if ((i64)case_count * 2 >= range)
                {
                    use_table = true;
                }
            }
        }
    }

    if (use_table)
    {
        /* Pop switch value from stack into RAX */
        ic_add(cc, IC_POP, 0, (0));

        /* Build switch_table_t */
        u32 tbl_size = (u32)(tbl_max - tbl_min + 1);
        switch_table_t *tbl = (switch_table_t *)malloc(sizeof(switch_table_t));
        if (tbl)
        {
            tbl->min_val        = tbl_min;
            tbl->table_size     = tbl_size;
            tbl->default_label  = no_match_target;
            tbl->table_code_off = 0;
            tbl->default_patch  = 0;
            tbl->labels = (ic_node_t **)malloc(sizeof(ic_node_t *) * tbl_size);

            if (tbl->labels)
            {
                /* Initialize all entries to default/end */
                for (u32 i = 0; i < tbl_size; i++)
                {
                    tbl->labels[i] = no_match_target;
                }
                /* Fill in case entries */
                for (u32 i = 0; i < case_count; i++)
                {
                    u32 idx = (u32)(cases[i].val - tbl_min);
                    tbl->labels[idx] = cases[i].label;
                }
                /* Emit IC_SWITCH_TABLE with table descriptor */
                ic_add(cc, IC_SWITCH_TABLE, (i64)(uintptr_t)tbl, (0));
            }
            else
            {
                free(tbl);
                use_table = false;
            }
        }
        else
        {
            use_table = false;
        }
    }

    if (!use_table)
    {
        /*
         * Linear chain dispatch (sparse, ranges, or few cases).
         * Entry: stack = [V], RAX = V.
         */
        for (u32 i = 0; i < case_count; i++)
        {
            ic_node_t *next_case = _new_label();

            if (cases[i].is_range)
            {
                /* Range: check val >= lo && val <= hi */
                ic_add(cc, IC_DUP, 0, (0));
                ic_add(cc, IC_IMM_I64, cases[i].val, (0));
                ic_add(cc, IC_GE, 0, (0));
                _jmp_to_silent(cc, IC_JZ, next_case);

                /* V >= lo: restore V, check V <= hi */
                ic_add(cc, IC_POP, 0, (0));
                ic_add(cc, IC_DUP, 0, (0));
                ic_add(cc, IC_DUP, 0, (0));
                ic_add(cc, IC_IMM_I64, cases[i].val_end, (0));
                ic_add(cc, IC_LE, 0, (0));
                _jmp_to_silent(cc, IC_JZ, next_case);

                /* Match: pop value, jump to body */
                ic_add(cc, IC_POP, 0, (0));
                _jmp_to_silent(cc, IC_JMP, cases[i].label);
            }
            else
            {
                /* Single value */
                ic_add(cc, IC_DUP, 0, (0));
                ic_add(cc, IC_IMM_I64, cases[i].val, (0));
                ic_add(cc, IC_EQ, 0, (0));
                _jmp_to_silent(cc, IC_JZ, next_case);

                /* Match: pop value, jump to body */
                ic_add(cc, IC_POP, 0, (0));
                _jmp_to_silent(cc, IC_JMP, cases[i].label);
            }

            _place_label(cc, next_case);

            /* Restore V in RAX for next comparison */
            ic_add(cc, IC_POP, 0, (0));
            ic_add(cc, IC_DUP, 0, (0));
        }

        /* No match: pop value, jump to default or end */
        ic_add(cc, IC_POP, 0, (0));
        _jmp_to_silent(cc, IC_JMP, no_match_target);
    }

    _place_label(cc, lb_end);
    cc->lb_break = old_break;

    free(cases);
}

static void _prs_return(compiler_ctx_t *cc)
{
    hash_class_t *ret_class = (0);

    if (cc->cur_fun)
    {
        ret_class = cc->cur_fun->return_class;
    }

    if (cc->token != TOK_SEMICOLON)
    {
        prs_expression(cc, 1);  /* PREC_ASSIGN */
        if (cc->sret_buf_offset != 0 && ret_class && ret_class->member_lst
            && ret_class->ptr_stars_cnt == 0)
        {
            ic_add(cc, IC_SRET_COPY, (i64)cc->sret_buf_offset, ret_class);
        }
        else
        {
            if (ret_class && (type_is_float(ret_class)
                              || type_is_float(cc->last_expr_class)))
            {
                _emit_implicit_numeric_cast(cc, ret_class);
            }
            ic_add(cc, IC_RETURN_VAL, 0, ret_class ? ret_class : cc->last_expr_class);
        }
    }
    ic_add(cc, IC_LEAVE, 0, (0));
    ic_add(cc, IC_RET, 0, (0));
    _expect_semi(cc);
}

static void _prs_break(compiler_ctx_t *cc)
{
    lex(cc);
    if (!cc->lb_break)
    {
        lang_error(cc, "'break' outside loop/switch");
    }
    else
    {
        /* In switch, pop the switch value before jumping to end */
        _jmp_to(cc, IC_JMP, cc->lb_break);
    }
    _expect_semi(cc);
}

static void _prs_continue(compiler_ctx_t *cc)
{
    lex(cc);
    if (!cc->lb_continue)
    {
        lang_error(cc, "'continue' outside loop");
    }
    else
    {
        _jmp_to(cc, IC_JMP, cc->lb_continue);
    }
    _expect_semi(cc);
}

static code_misc_t *_find_or_create_label(compiler_ctx_t *cc, const char *name)
{
    code_misc_t *lbl = cc->goto_labels;
    while (lbl)
    {
        if (strcmp(lbl->str, name) == 0)
        {
            return lbl;
        }
        lbl = lbl->next;
    }
    /* Create new forward-reference label */
    code_misc_t *cm = (code_misc_t *)calloc(1, sizeof(code_misc_t));
    if (!cm)
    {
        return (0);
    }
    size_t nlen = strlen(name) + 1;
    cm->str = (char *)malloc(nlen);
    if (cm->str)
    {
        memcpy(cm->str, name, nlen);
    }
    cm->type = CMT_GOTO_LABEL;
    /* Pre-allocate the IC_LABEL node (placed when label is defined) */
    ic_node_t *lbl_node = _new_label();
    cm->addr = (i64)(uintptr_t)lbl_node;
    cm->val = 0;  /* 0 = not yet defined */
    cm->next = cc->goto_labels;
    cc->goto_labels = cm;
    return cm;
}

static void _prs_goto(compiler_ctx_t *cc)
{
    if (cc->token != TOK_IDENT)
    {
        lang_error(cc, "expected label name after 'goto'");
        _expect_semi(cc);
        return;
    }
    code_misc_t *cm = _find_or_create_label(cc, cc->cur_str_buf);
    lex(cc);
    if (cm)
    {
        ic_node_t *lbl_node = (ic_node_t *)(uintptr_t)cm->addr;
        _jmp_to(cc, IC_JMP, lbl_node);
    }
    _expect_semi(cc);
}

/* ==================================================================== */
/* Block: { stmts }                                                    */
/* ==================================================================== */

static void _prs_block(compiler_ctx_t *cc)
{
    if (cc->token != TOK_LBRACE)
    {
        lang_error(cc, "expected '{'");
        return;
    }
    cc->brace_depth++;
    lex(cc);

    member_lst_t *saved_locals = cc->local_vars;

    while (cc->token != TOK_RBRACE && cc->token != TOK_EOF)
    {
        prs_stmt(cc);
    }

    u32 end_ln = (cc->token == TOK_RBRACE) ? cc->line_num : cc->last_end_line;
    prs_retire_scoped_locals(cc, saved_locals, end_ln);
    cc->local_vars = saved_locals;

    cc->brace_depth--;
    if (cc->token == TOK_RBRACE)
    {
        cc->last_end_line = cc->line_num;
        lex_after_stmt(cc);
    }
    else
    {
        lang_error(cc, "expected '}'");
    }
}

/* ==================================================================== */
/* Local variable declaration                                          */
/* ==================================================================== */

static hash_class_t *_parse_type_spec(compiler_ctx_t *cc)
{
    hash_class_t *cls = (0);

    if (cc->token >= TOK_KW_VOID && cc->token <= TOK_KW_BOOL)
    {
        cls = type_from_name(cc->cur_str_buf);
        lex(cc);
    }
    else if (cc->token == TOK_IDENT)
    {
        hash_entry_t *he = (hash_entry_t *)_ns_find(cc, cc->cur_str_buf,
                                                     HTT_CLASS | HTT_INTERNAL_TYPE);
        if (he)
        {
            cls = (hash_class_t *)he;
            lex(cc);
        }
        else
        {
            /* Check for qualified type: ns::Type */
            char ns_name[CUR_STR_BUF_SIZE];
            memcpy(ns_name, cc->cur_str_buf, sizeof(cc->cur_str_buf));

            char *save_pos = cc->pos;
            u32 save_line = cc->line_num;
            tok_kind_t save_tok = cc->token;
            token_val_t save_val = cc->token_val;
            hash_entry_t *save_he = cc->hash_entry;
            char save_buf[CUR_STR_BUF_SIZE];
            memcpy(save_buf, cc->cur_str_buf, sizeof(cc->cur_str_buf));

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
                        cls = (hash_class_t *)he;
                        cc->no_pmt--;
                        lex(cc);  /* consume second IDENT */
                    }
                    else
                    {
                        cc->no_pmt--;
                        /* Not a qualified type -- restore */
                        cc->pos = save_pos;
                        cc->line_num = save_line;
                        cc->token = save_tok;
                        cc->token_val = save_val;
                        cc->hash_entry = save_he;
                        memcpy(cc->cur_str_buf, save_buf, sizeof(cc->cur_str_buf));
                    }
                }
                else
                {
                    cc->no_pmt--;
                    cc->pos = save_pos;
                    cc->line_num = save_line;
                    cc->token = save_tok;
                    cc->token_val = save_val;
                    cc->hash_entry = save_he;
                    memcpy(cc->cur_str_buf, save_buf, sizeof(cc->cur_str_buf));
                }
            }
            else
            {
                cc->no_pmt--;
                cc->pos = save_pos;
                cc->line_num = save_line;
                cc->token = save_tok;
                cc->token_val = save_val;
                cc->hash_entry = save_he;
                memcpy(cc->cur_str_buf, save_buf, sizeof(cc->cur_str_buf));
            }
        }
    }

    /* Pointer stars */
    while (cc->token == TOK_STAR)
    {
        cls = type_ptr_to(cls);
        lex(cc);
    }

    return cls;
}

/* ==================================================================== */
/* _prs_struct_brace_init -- parse { .field = expr, ... } or { e, e }   */
/*   Handles nested struct fields recursively. Expects '{' already      */
/*   consumed. Consumes the closing '}'.                                 */
/* ==================================================================== */

static void _prs_struct_brace_init(compiler_ctx_t *cc, i64 base_offset,
                                    hash_class_t *type, u8 *glbl_base);

static void _prs_struct_field_init(compiler_ctx_t *cc, i64 base_offset,
                                   member_lst_t *m, u8 *glbl_base)
{
    if (cc->token == TOK_LBRACE && m->member_class
        && m->member_class->member_lst
        && m->member_class->ptr_stars_cnt == 0
        && m->dim.cnt == 0)
    {
        lex(cc);
        _prs_struct_brace_init(cc, base_offset + m->offset,
                               m->member_class, glbl_base);
    }
    else if (glbl_base)
    {
        if (m->member_class && m->member_class->member_lst
            && m->member_class->ptr_stars_cnt == 0 && m->dim.cnt == 0)
        {
            _prs_const_expr_run(cc, m->member_class,
                                glbl_base + base_offset + m->offset, (0));
        }
        else
        {
            i64 val = 0;
            hash_class_t *dst_cls = (m->dim.cnt == 0) ? m->member_class : (0);
            if (_prs_const_expr_run(cc, dst_cls, (0), &val))
            {
                _glbl_store_val(glbl_base + base_offset + m->offset,
                                dst_cls, m->size, val);
            }
        }
    }
    else
    {
        prs_expression(cc, 1);
        if (m->dim.cnt == 0)
        {
            _emit_implicit_numeric_cast(cc, m->member_class);
        }
        ic_add(cc, IC_STORE_LOCAL,
               (i64)(base_offset + m->offset), m->member_class);
    }
}

static void _prs_struct_brace_init(compiler_ctx_t *cc, i64 base_offset,
                                    hash_class_t *type, u8 *glbl_base)
{
    if (cc->token == TOK_DOT)
    {
        while (cc->token == TOK_DOT && cc->token != TOK_RBRACE
               && cc->token != TOK_EOF)
        {
            lex(cc);
            if (cc->token != TOK_IDENT)
            {
                lang_error(cc, "expected field name after '.'");
                break;
            }
            member_lst_t *m = type->member_lst;
            bool found = false;
            while (m)
            {
                if (strcmp(m->str, cc->cur_str_buf) == 0)
                {
                    found = true;
                    break;
                }
                m = m->next;
            }
            if (!found)
            {
                lang_error(cc, "no member '%s' in struct '%s'",
                           cc->cur_str_buf, type->str);
                break;
            }
            lex(cc);
            if (cc->token != TOK_ASSIGN)
            {
                lang_error(cc, "expected '=' after '.%s'", m->str);
                break;
            }
            lex(cc);

            _prs_struct_field_init(cc, base_offset, m, glbl_base);
            if (cc->token == TOK_COMMA)
            {
                lex(cc);
            }
        }
    }
    else if (cc->token != TOK_RBRACE)
    {
        member_lst_t *m = type->member_lst;
        while (m && cc->token != TOK_RBRACE && cc->token != TOK_EOF)
        {
            _prs_struct_field_init(cc, base_offset, m, glbl_base);
            m = m->next;
            if (cc->token == TOK_COMMA)
            {
                lex(cc);
            }
            else
            {
                break;
            }
        }
    }

    if (cc->token == TOK_RBRACE)
    {
        lex(cc);
    }
    else
    {
        lang_error(cc, "expected '}' in struct initializer");
    }
}

static void _prs_local_var_decl(compiler_ctx_t *cc)
{
    hash_class_t *var_type = _parse_type_spec(cc);
    if (!var_type)
    {
        lang_error(cc, "unknown type");
        return;
    }

    /* Function pointer: type (*name)(params) */
    if (cc->token == TOK_LPAREN)
    {
        lex(cc);  /* consume '(' */
        if (cc->token != TOK_STAR)
        {
            lang_error(cc, "expected '*' in function pointer declaration");
            return;
        }
        lex(cc);  /* consume '*' */
        if (cc->token != TOK_IDENT)
        {
            lang_error(cc, "expected function pointer name");
            return;
        }
        /* Create the local -- pointer-sized (8 bytes) */
        member_lst_t *local = (member_lst_t *)calloc(1, sizeof(member_lst_t));
        if (!local)
        {
            return;
        }
        size_t nlen = strlen(cc->cur_str_buf) + 1;
        local->str = (char *)malloc(nlen);
        if (local->str)
        {
            memcpy(local->str, cc->cur_str_buf, nlen);
        }
        local->member_class = type_ptr_to(var_type);
        local->size = 8;
        local->decl_line = cc->line_num;
        lex(cc);  /* consume name */
        if (cc->token != TOK_RPAREN)
        {
            lang_error(cc, "expected ')' after function pointer name");
        }
        else
        {
            lex(cc);  /* consume ')' */
        }
        /* Skip parameter type list: (type, type, ...) */
        if (cc->token == TOK_LPAREN)
        {
            lex(cc);
            while (cc->token != TOK_RPAREN && cc->token != TOK_EOF)
            {
                lex(cc);
            }
            if (cc->token == TOK_RPAREN)
            {
                lex(cc);
            }
        }
        /* Compute stack offset */
        i64 offset = -8;
        if (cc->frame_min_offset < 0)
        {
            offset = cc->frame_min_offset - 8;
        }
        else if (cc->local_vars)
        {
            member_lst_t *p = cc->local_vars;
            i64 min_off = 0;
            while (p)
            {
                if (p->offset < min_off)
                {
                    min_off = p->offset;
                }
                p = p->next;
            }
            offset = min_off - 8;
        }
        local->offset = offset;
        if (offset < cc->frame_min_offset)
        {
            cc->frame_min_offset = offset;
        }
        local->next = cc->local_vars;
        cc->local_vars = local;
        /* Optional initializer */
        if (cc->token == TOK_ASSIGN)
        {
            lex(cc);
            prs_expression(cc, 1);
            ic_add(cc, IC_STORE_LOCAL, (i64)local->offset, local->member_class);
        }
        else
        {
            ic_add(cc, IC_NOP1, 0, (0));
        }
        _expect_semi(cc);
        return;
    }

    for (;;)
    {
        if (cc->token != TOK_IDENT)
        {
            lang_error(cc, "expected variable name");
            break;
        }

        /* Create member_lst entry for the local */
        member_lst_t *local = (member_lst_t *)calloc(1, sizeof(member_lst_t));
        if (!local)
        {
            break;
        }

        /* Copy name */
        size_t nlen = strlen(cc->cur_str_buf) + 1;
        local->str = (char *)malloc(nlen);
        if (local->str)
        {
            memcpy(local->str, cc->cur_str_buf, nlen);
        }
        local->member_class = var_type;
        local->decl_line = cc->line_num;

        lex(cc);

        /* Check for array declaration: ident[size] */
        if (cc->token == TOK_LBRACKET)
        {
            lex(cc);
            /* Check for empty brackets: T arr[] = {...} */
            if (cc->token == TOK_RBRACKET)
            {
                /* Empty bracket -- size inferred from initializer */
                lex(cc);
                local->dim.cnt = 1;
                local->dim.sizes[0] = 0;  /* will be set by initializer */
            }
            else
            {
                i64 code_sz = 0;
                void *code = lex_expression_to_bin(cc, &code_sz);
                i64 count = 0;
                if (code)
                {
                    typedef i64 (*eval_fn)(void);
                    count = ((eval_fn)code)();
                    _free_jit_code(cc, code);
                }
                if (count < 1)
                {
                    lang_error(cc, "array size must be >= 1");
                    count = 1;
                }
                if (cc->token != TOK_RBRACKET)
                {
                    lang_error(cc, "expected ']'");
                }
                else
                {
                    lex(cc);
                }
                local->dim.cnt = 1;
                local->dim.sizes[0] = (u32)count;

                /* Multi-dimensional: parse additional [N] dimensions */
                while (cc->token == TOK_LBRACKET && local->dim.cnt < 8)
                {
                    lex(cc);
                    i64 csz = 0;
                    void *cd = lex_expression_to_bin(cc, &csz);
                    i64 dcnt = 0;
                    if (cd)
                    {
                        typedef i64 (*eval_fn)(void);
                        dcnt = ((eval_fn)cd)();
                        _free_jit_code(cc, cd);
                    }
                    if (dcnt < 1)
                    {
                        lang_error(cc, "array dimension must be >= 1");
                        dcnt = 1;
                    }
                    if (cc->token != TOK_RBRACKET)
                    {
                        lang_error(cc, "expected ']'");
                    }
                    else
                    {
                        lex(cc);
                    }
                    local->dim.sizes[local->dim.cnt] = (u32)dcnt;
                    local->dim.cnt++;
                }
            }
        }

        /* Compute allocation size */
        i64 var_size;
        if (local->dim.cnt > 0)
        {
            i64 total_elems = 1;
            for (u32 d = 0; d < local->dim.cnt; d++)
            {
                if (local->dim.sizes[d] > 0)
                {
                    total_elems *= (i64)local->dim.sizes[d];
                }
            }
            var_size = var_type->size * total_elems;
            var_size = (var_size + 7) & ~7;  /* 8-byte align */
        }
        else
        {
            var_size = var_type->size;
            if (var_size < 8)
            {
                var_size = 8;
            }
            var_size = (var_size + 7) & ~7;  /* 8-byte align */
        }
        local->size = var_size;

        /* Compute negative offset from RBP */
        /* Use frame_min_offset to avoid reuse after scope restore */
        i64 offset = -var_size;
        if (cc->frame_min_offset < 0)
        {
            offset = cc->frame_min_offset - var_size;
        }
        else if (cc->local_vars)
        {
            /* Find lowest offset, go below it */
            member_lst_t *p = cc->local_vars;
            i64 min_off = 0;
            while (p)
            {
                if (p->offset < min_off)
                {
                    min_off = p->offset;
                }
                p = p->next;
            }
            offset = min_off - var_size;
        }
        local->offset = offset;
        if (offset < cc->frame_min_offset)
        {
            cc->frame_min_offset = offset;
        }

        /* Link into locals list */
        local->next = cc->local_vars;
        cc->local_vars = local;

        /* Optional initializer */
        bool have_brace_init = false;
        if (cc->token == TOK_LBRACE && var_type->member_lst
            && var_type->ptr_stars_cnt == 0 && local->dim.cnt == 0)
        {
            /* Struct brace init WITHOUT '=': StructType name { ... }; */
            have_brace_init = true;
        }
        if (cc->token == TOK_ASSIGN || have_brace_init)
        {
            if (!have_brace_init)
            {
                lex(cc);  /* consume '=' */
            }

            /* Struct brace init: = { .field = expr, ... } or = { expr, expr, ... }
             * Also handles bare: StructType name { ... }; */
            if (cc->token == TOK_LBRACE && var_type->member_lst
                && var_type->ptr_stars_cnt == 0 && local->dim.cnt == 0)
            {
                lex(cc);  /* consume '{' */

                /* Auto-zero the struct first */
                for (i64 off = 0; off < var_size; off += 8)
                {
                    ic_add(cc, IC_IMM_I64, 0, (0));
                    ic_add(cc, IC_STORE_LOCAL, (i64)(local->offset + off), (0));
                }

                _prs_struct_brace_init(cc, local->offset, var_type, (0));
            }
            else if (local->dim.cnt > 0 && cc->token == TOK_LBRACE)
            {
                /* Array initializer: = {expr, expr, ...} */
                lex(cc);  /* consume '{' */
                i64 elem_count = 0;

                /* First pass: parse expressions into temp storage to count them.
                 * Since we may need to recompute size for empty brackets,
                 * collect values by emitting stores at known offsets. */

                /* For empty bracket arrays, we don't know the final offset yet.
                 * Parse elements first to count, then fixup. */
                bool need_fixup = (local->dim.sizes[0] == 0);
                i64 esz = var_type->size;
                if (esz < 1)
                {
                    esz = 8;
                }

                while (cc->token != TOK_RBRACE && cc->token != TOK_EOF)
                {
                    prs_expression(cc, 1);  /* PREC_ASSIGN */
                    i64 store_off = local->offset + elem_count * esz;
                    ic_add(cc, IC_STORE_LOCAL, store_off, var_type);
                    elem_count++;
                    if (cc->token == TOK_COMMA)
                    {
                        lex(cc);
                    }
                    else
                    {
                        break;
                    }
                }
                if (cc->token == TOK_RBRACE)
                {
                    lex(cc);
                }

                /* Fixup empty bracket array: now we know the count */
                if (need_fixup && elem_count > 0)
                {
                    local->dim.sizes[0] = (u32)elem_count;
                    i64 new_size = esz * elem_count;
                    new_size = (new_size + 7) & ~7;
                    local->size = new_size;

                    /* Recompute offset -- we initially had var_size=0 */
                    i64 new_off = -new_size;
                    if (cc->frame_min_offset < offset)
                    {
                        new_off = offset - new_size + var_size;
                    }
                    else
                    {
                        /* Recompute from locals */
                        member_lst_t *p = cc->local_vars;
                        i64 min_off = (cc->frame_min_offset < 0) ? cc->frame_min_offset : 0;
                        while (p)
                        {
                            if (p != local && p->offset < min_off)
                            {
                                min_off = p->offset;
                            }
                            p = p->next;
                        }
                        new_off = min_off - new_size;
                    }
                    local->offset = new_off;
                    if (new_off < cc->frame_min_offset)
                    {
                        cc->frame_min_offset = new_off;
                    }

                    /* Fixup the IC_STORE_LOCAL offsets we already emitted.
                     * Walk backwards and adjust the elem_count store nodes. */
                    ic_node_t *node = cc->ic_head.prev;
                    i64 fix_idx = elem_count - 1;
                    while (node != &cc->ic_head && fix_idx >= 0)
                    {
                        if (node->ic_code == IC_STORE_LOCAL)
                        {
                            node->ic_data = new_off + fix_idx * esz;
                            fix_idx--;
                        }
                        node = node->prev;
                    }
                }
            }
            else if (local->dim.cnt > 0 && cc->token == TOK_STR_LIT)
            {
                /* String literal array init: u8 s[] = "buf" or u8 s[N] = "buf" */
                if (var_type->size != 1 || var_type->ptr_stars_cnt > 0)
                {
                    lang_error(cc, "string initializer only valid for u8/i8 arrays");
                }
                else
                {
                    size_t slen = strlen(cc->cur_str_buf) + 1;  /* includes NUL */
                    bool unsized = (local->dim.sizes[0] == 0);

                    if (unsized)
                    {
                        /* Infer array size from string length */
                        local->dim.sizes[0] = (u32)slen;
                        i64 new_size = ((i64)slen + 7) & ~7;
                        local->size = new_size;

                        /* Recompute offset since size changed from 0 */
                        member_lst_t *p = cc->local_vars;
                        i64 min_off = (cc->frame_min_offset < 0) ? cc->frame_min_offset : 0;
                        while (p)
                        {
                            if (p != local && p->offset < min_off)
                            {
                                min_off = p->offset;
                            }
                            p = p->next;
                        }
                        i64 new_off = min_off - new_size;
                        local->offset = new_off;
                        if (new_off < cc->frame_min_offset)
                        {
                            cc->frame_min_offset = new_off;
                        }
                    }
                    else if ((i64)slen > (i64)local->dim.sizes[0])
                    {
                        lang_error(cc, "string literal too long for array");
                    }

                    /* Zero-fill sized arrays with 8-byte stores for efficiency */
                    i64 arr_bytes = (i64)local->dim.sizes[0];
                    if (!unsized && arr_bytes > (i64)slen)
                    {
                        i64 aligned_sz = (arr_bytes + 7) & ~7;
                        for (i64 off = 0; off < aligned_sz; off += 8)
                        {
                            ic_add(cc, IC_IMM_I64, 0, (0));
                            ic_add(cc, IC_STORE_LOCAL, local->offset + off, (0));
                        }
                    }

                    /* Copy string bytes including NUL terminator */
                    for (size_t i = 0; i < slen; i++)
                    {
                        ic_add(cc, IC_IMM_I64, (i64)(u8)cc->cur_str_buf[i], (0));
                        ic_add(cc, IC_STORE_LOCAL, local->offset + (i64)i, var_type);
                    }

                    lex(cc);  /* consume string literal */
                }
            }
            else if (local->dim.cnt > 0)
            {
                lang_error(cc, "array initializer requires '{' list");
            }
            else
            {
                prs_expression(cc, 1);  /* PREC_ASSIGN */

                /* Implicit numeric conversion: e.g. f64 val assigned to i64 var */
                _emit_implicit_numeric_cast(cc, var_type);

                ic_add(cc, IC_STORE_LOCAL, (i64)local->offset, var_type);
            }
        }
        else if (var_type->member_lst && var_type->ptr_stars_cnt == 0
                 && local->dim.cnt == 0)
        {
            /* Auto-zero struct locals (no initializer) */
            for (i64 off = 0; off < var_size; off += 8)
            {
                ic_add(cc, IC_IMM_I64, 0, (0));
                ic_add(cc, IC_STORE_LOCAL, (i64)(local->offset + off), (0));
            }
        }
        else
        {
            ic_add(cc, IC_NOP1, 0, (0));
        }

        if (cc->token != TOK_COMMA)
        {
            break;
        }
        lex(cc);
    }

    _expect_semi(cc);
}

/* ==================================================================== */
/* Static local variable declaration                                   */
/* ==================================================================== */

static void _prs_local_var_decl_static(compiler_ctx_t *cc)
{
    hash_class_t *var_type = _parse_type_spec(cc);
    if (!var_type)
    {
        lang_error(cc, "unknown type");
        return;
    }

    if (cc->token != TOK_IDENT)
    {
        lang_error(cc, "expected variable name");
        return;
    }

    member_lst_t *local = (member_lst_t *)calloc(1, sizeof(member_lst_t));
    if (!local)
    {
        return;
    }

    size_t nlen = strlen(cc->cur_str_buf) + 1;
    local->str = (char *)malloc(nlen);
    if (local->str)
    {
        memcpy(local->str, cc->cur_str_buf, nlen);
    }
    local->member_class = var_type;
    local->flags |= MLF_STATIC;

    i64 data_size = var_type->size;
    if (data_size < 8)
    {
        data_size = 8;
    }
    local->size = data_size;

    /* Allocate persistent storage (survives across calls) */
    local->static_data = calloc(1, (size_t)data_size);
    local->decl_line = cc->line_num;

    lex(cc);

    /* Optional initializer -- evaluated once at definition time */
    if (cc->token == TOK_ASSIGN)
    {
        lex(cc);
        i64 code_sz = 0;
        void *init_code = lex_expression_to_bin(cc, &code_sz);
        if (init_code && code_sz > 0 && local->static_data)
        {
            typedef i64 (*init_fn)(void);
            i64 val = ((init_fn)init_code)();
            *((i64 *)local->static_data) = val;
        }
    }

    /* No stack offset -- uses static_data address directly.
       Set a dummy offset so frame size calculation doesn't break. */
    local->offset = 0;

    /* Link into locals list */
    local->next = cc->local_vars;
    cc->local_vars = local;

    _expect_semi(cc);
}

/* ==================================================================== */
/* _prs_terry_string -- TempleOS "fmt",args; → printf(fmt,args)         */
/* ==================================================================== */

static u16 _call_opcode_for(hash_fun_t *hf)
{
    if (hf && (hf->flags & Ff_C_IMPORT) && hf->exe_addr)
    {
        return IC_CALL_C;
    }

    return IC_CALL;
}

/* Walk literal formats using the same conversions as mosl_format_core. */
static void check_format_arg(compiler_ctx_t *cc, const char **cursor)
{
    const char *p = *cursor;
    if (!p) { return; }
    while (*p)
    {
        if (*p++ != '%') { continue; }
        if (*p == '%') { ++p; continue; }
        while (*p == '-' || *p == '0') { ++p; }
        while (*p >= '0' && *p <= '9') { ++p; }
        if (*p == 'l') { ++p; if (*p == 'l') { ++p; } }
        if (!*p) { break; }
        /* Unknown conversions are printed verbatim without taking an argument. */
        switch (*p)
        {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'p':
        case 's': case 'c': case 'f': case 'F': break;
        default: ++p; continue;
        }
        if (*p == 'c' && cc->last_expr_class && cc->last_expr_class->ptr_stars_cnt)
        {
            lang_warn(cc, "%%c expects a character, got a pointer. Use *p for one byte or %%s for a string");
        }
        *cursor = p + 1;
        return;
    }
    *cursor = (0);
}

static void _prs_terry_string(compiler_ctx_t *cc)
{
    /* Duplicate the string so it persists past lexer advance */
    size_t len = strlen(cc->cur_str_buf) + 1;
    char *s = (char *)malloc(len);
    if (s)
    {
        memcpy(s, cc->cur_str_buf, len);
    }
    ic_add(cc, IC_STR_CONST, (i64)(uintptr_t)s, (0));
    lex(cc);  /* consume string literal */

    const char *format_cursor = s;
    u32 arg_count = 1;  /* arg 0 = format string */
    ic_add(cc, IC_PUSH_ARG, 0, type_ptr_to(type_from_name("u8")));

    /* Comma-separated arguments */
    while (cc->token == TOK_COMMA)
    {
        lex(cc);  /* consume ',' */
        prs_expression(cc, 1);  /* PREC_ASSIGN */
        if (cc->last_expr_class && cc->last_expr_class->ptr_stars_cnt == 0
            && cc->last_expr_class->raw_type == RT_F32)
        {
            hash_class_t *f64_cls = type_from_name("f64");
            ic_add(cc, IC_TYPECAST, (i64)RT_F32, f64_cls);
            cc->last_expr_class = f64_cls;
        }
        check_format_arg(cc, &format_cursor);
        ic_add(cc, IC_PUSH_ARG, (i64)arg_count, cc->last_expr_class);
        arg_count++;
    }

    /* Look up printf in global symbol table */
    hash_fun_t *hf = (hash_fun_t *)hash_find("printf", cc->global_syms, HTT_FUN);
    if (hf)
    {
        // dbg_printf("TERRY: printf found exe_addr=%p argc=%d\r\n", hf->exe_addr, arg_count);
        if (hf->exe_addr)
        {
            ic_add(cc, _call_opcode_for(hf), (i64)(u64)hf->exe_addr,
                   hf->return_class);
        }
        else
        {
            ic_add(cc, IC_CALL_INDIRECT2, (i64)(u64)&hf->exe_addr, (0));
        }
        cc->ic_head.prev->ic_flags = arg_count;
    }
    else
    {
        dbg_serial("TERRY: printf NOT FOUND\r\n");
        lang_error(cc, "terry string: printf not registered");
    }

    cc->last_call_void = true;

    ic_add(cc, IC_END_EXP, 0, (0));
    cc->ic_head.prev->ic_flags |= ICF_RES_NOT_USED;
}

/* ==================================================================== */
/* _prs_stmt_impl -- TempleOS PrsStmt model with cmp_flags              */
/*   CMPF_PRS_SEMICOLON -- expect ';' after expression-statements       */
/*   Comma acts as statement separator (no comma operator)             */
/* ==================================================================== */

static void _prs_stmt_impl(compiler_ctx_t *cc, u32 cmp_flags)
{
    switch (cc->token)
    {
    case TOK_LBRACE:
        _prs_block(cc);
        return;

    case TOK_SEMICOLON:
        cc->last_end_line = cc->line_num;
        lex_after_stmt(cc);
        return;

    case TOK_KW_IF:
        lex(cc);
        _prs_if(cc);
        return;

    case TOK_KW_WHILE:
        lex(cc);
        _prs_while(cc);
        return;

    case TOK_KW_FOR:
        lex(cc);
        _prs_for(cc);
        return;

    case TOK_KW_DO:
        lex(cc);
        _prs_do_while(cc);
        return;

    case TOK_KW_SWITCH:
        lex(cc);
        _prs_switch(cc);
        return;

    case TOK_KW_CASE:
    case TOK_KW_DEFAULT:
        while (cc->token == TOK_KW_CASE || cc->token == TOK_KW_DEFAULT)
        {
            if (cc->token == TOK_KW_CASE)
            {
                _prs_case_label(cc);
            }
            else
            {
                _prs_default_label(cc);
            }
        }
        if (cc->token != TOK_RBRACE && cc->token != TOK_EOF)
        {
            _prs_stmt_impl(cc, cmp_flags);
        }
        return;

    case TOK_KW_RETURN:
        lex(cc);
        _prs_return(cc);
        return;

    case TOK_KW_BREAK:
        _prs_break(cc);
        return;

    case TOK_KW_CONTINUE:
        _prs_continue(cc);
        return;

    case TOK_KW_GOTO:
        lex(cc);
        _prs_goto(cc);
        return;

    case TOK_KW_STRUCT:
    case TOK_KW_UNION:
        prs_class(cc);
        return;

    case TOK_KW_ENUM:
        prs_enum(cc);
        return;

    case TOK_KW_TYPEDEF:
    {
        lex(cc);  /* consume 'typedef' */
        hash_class_t *base = _parse_type_spec(cc);
        if (!base)
        {
            lang_error(cc, "unknown type in typedef");
            return;
        }
        if (cc->token != TOK_IDENT)
        {
            lang_error(cc, "expected alias name in typedef");
            return;
        }
        /* Create type alias */
        hash_class_t *alias = (hash_class_t *)calloc(1, sizeof(hash_class_t));
        if (alias)
        {
            char td_mangled[256];
            const char *td_name = _ns_mangle(cc, cc->cur_str_buf, td_mangled,
                                             sizeof(td_mangled));
            size_t nlen = strlen(td_name) + 1;
            alias->str = (char *)malloc(nlen);
            if (alias->str)
            {
                memcpy(alias->str, td_name, nlen);
            }
            alias->type = HTT_CLASS;
            alias->size = base->size;
            alias->raw_type = base->raw_type;
            alias->member_lst = base->member_lst;
            alias->member_cnt = base->member_cnt;
            alias->base_class = base->base_class;
            alias->ptr_stars_cnt = base->ptr_stars_cnt;
            alias->src_line = cc->line_num;
            alias->src_file = cc->filename;
            hash_add((void *)alias, cc->global_syms);
        }
        lex(cc);  /* consume alias name */
        _expect_semi(cc);
        return;
    }

    case TOK_KW_UNSAFE:
    {
        lex(cc);
        cc->flags |= CCF_UNSAFE;
        _prs_block(cc);
        cc->flags &= ~CCF_UNSAFE;
        return;
    }

    case TOK_KW_ASM:
    {
        lex(cc);  /* consume 'asm' */
        if (cc->token != TOK_LBRACE)
        {
            lang_error(cc, "expected '{' after 'asm'");
            return;
        }
        /* cc->pos points right after '{' -- extract raw text until matching '}' */
        char *start = cc->pos;
        int depth = 1;
        while (*cc->pos && depth > 0)
        {
            if (*cc->pos == '{')
            {
                depth++;
            }
            else if (*cc->pos == '}')
            {
                depth--;
            }
            if (depth > 0)
            {
                cc->pos++;
            }
        }
        int text_len = (int)(cc->pos - start);
        /* Assemble */
        u8 *blob = (0);
        int blob_len = lang_asm_assemble(cc, start, text_len, &blob);
        if (blob_len > 0 && blob)
        {
            ic_add(cc, IC_ASM, (i64)(uintptr_t)blob, (0));
            cc->ic_head.prev->ic_flags = (u32)blob_len;
        }
        /* Skip past closing '}' */
        if (*cc->pos == '}')
        {
            cc->pos++;
        }
        lex_after_stmt(cc);  /* load next token */
        return;
    }

    case TOK_EOF:
        return;

    case TOK_STR_LIT:
        _prs_terry_string(cc);
        if (cmp_flags & CMPF_PRS_SEMICOLON)
        {
            _expect_semi(cc);
        }
        return;

    case TOK_KW_EXTERN:
        if (!cc->cur_fun)
        {
            lex(cc);
            cc->extern_prefix = true;
            if (prs_is_func_def(cc))
            {
                prs_fun(cc);
                cc->extern_prefix = false;
                return;
            }
            cc->extern_prefix = false;
            lang_error(cc, "expected function declaration after 'extern'");
            return;
        }
        break;

    case TOK_KW_INLINE:
        if (!cc->cur_fun)
        {
            lex(cc);
            cc->inline_prefix = true;
            if (prs_is_func_def(cc))
            {
                prs_fun(cc);
                cc->inline_prefix = false;
                return;
            }
            cc->inline_prefix = false;
            lang_error(cc, "expected function definition after 'inline'");
            return;
        }
        break;

    case TOK_KW_NAMESPACE:
        if (!cc->cur_fun)
        {
            member_lst_t *outer_locals = cc->local_vars;
            member_lst_t *outer_dbg = cc->dbg_locals;
            i64 outer_fmin = cc->frame_min_offset;
            u32 outer_errs = cc->error_cnt;
            u32 total_before = cc->total_error_cnt;
            ic_push(cc);
            ic_init(cc);
            cc->local_vars = (0);
            cc->dbg_locals = (0);
            cc->frame_min_offset = 0;
            cc->error_cnt = 0;
            prs_namespace(cc);
            ic_pop(cc);
            cc->local_vars = outer_locals;
            cc->dbg_locals = outer_dbg;
            cc->frame_min_offset = outer_fmin;
            u32 loop_errs = cc->total_error_cnt - total_before;
            cc->error_cnt = outer_errs + (loop_errs > cc->error_cnt ? loop_errs : cc->error_cnt);
            return;
        }
        break;

    case TOK_KW_USING:
        if (!cc->cur_fun)
        {
            lex(cc);
            if (cc->token != TOK_IDENT)
            {
                lang_error(cc, "expected namespace name after 'using'");
            }
            else
            {
                strncpy(cc->using_namespace, cc->cur_str_buf,
                        sizeof(cc->using_namespace) - 1);
                cc->using_namespace[sizeof(cc->using_namespace) - 1] = '\0';
                lex_after_stmt(cc);
                if (cc->token == TOK_SEMICOLON)
                {
                    lex_after_stmt(cc);
                }
            }
            return;
        }
        break;

    case TOK_KW_CONST:
        lex(cc);  /* consume 'const', fall through to type handling */
        break;

    default:
        break;
    }

    /* 'static' keyword before a type → static local variable */
    if (cc->token == TOK_KW_STATIC)
    {
        lex(cc);
        if (_is_type_token(cc))
        {
            _prs_local_var_decl_static(cc);
            return;
        }
        lang_error(cc, "expected type after 'static'");
        return;
    }

    /* Top-level { ... } block: allow function definitions directly while
     * keeping ordinary variable declarations locally scoped to the block. */
    if (!cc->cur_fun && prs_is_func_def(cc))
    {
        prs_fun(cc);
        return;
    }

    /* Type keyword → local variable or function decl */
    if (_is_type_token(cc))
    {
        _prs_local_var_decl(cc);
        return;
    }

    /* Label detection: IDENT ':' → define a goto label */
    if (cc->token == TOK_IDENT)
    {
        char *peek = cc->pos;
        while (*peek == ' ' || *peek == '\t')
        {
            peek++;
        }
        if (peek[0] == ':' && peek[1] != ':')
        {
            char *save_pos = cc->pos;
            u32 save_line = cc->line_num;
            tok_kind_t save_tok = cc->token;
            token_val_t save_val = cc->token_val;
            hash_entry_t *save_he = cc->hash_entry;
            char save_buf[CUR_STR_BUF_SIZE];
            memcpy(save_buf, cc->cur_str_buf, sizeof(cc->cur_str_buf));

            cc->no_pmt++;
            lex(cc);
            cc->no_pmt--;
            if (cc->token == TOK_COLON)
            {
                lex(cc);  /* consume ':' */
                code_misc_t *cm = _find_or_create_label(cc, save_buf);
                if (cm)
                {
                    if (cm->val)
                    {
                        lang_error(cc, "duplicate label");
                    }
                    cm->val = 1;
                    _place_label(cc, (ic_node_t *)(uintptr_t)cm->addr);
                }
                return;
            }

            /* Not a label -- restore lexer state */
            cc->pos = save_pos;
            cc->line_num = save_line;
            cc->token = save_tok;
            cc->token_val = save_val;
            cc->hash_entry = save_he;
            memcpy(cc->cur_str_buf, save_buf, sizeof(cc->cur_str_buf));
        }
    }

    /* Expression-statement -- comma-separated list (TempleOS PrsStmt model).
     * Comma is a statement separator, not an operator. Each sub-expression
     * compiles and executes independently with result discarded. */
    for (;;)
    {
        prs_expression(cc, 1);  /* PREC_ASSIGN */
        ic_add(cc, IC_END_EXP, 0, (0));
        cc->ic_head.prev->ic_flags |= ICF_RES_NOT_USED;
        if (cc->token != TOK_COMMA)
        {
            break;
        }
        lex(cc);
    }
    if (cmp_flags & CMPF_PRS_SEMICOLON)
    {
        _expect_semi(cc);
    }
}

/* ==================================================================== */
/* prs_stmt -- public wrapper, always expects semicolons                 */
/* ==================================================================== */

void prs_stmt(compiler_ctx_t *cc)
{
    _prs_stmt_impl(cc, CMPF_PRS_SEMICOLON);
}

/* ==================================================================== */
/* _hotpatch_sig_abi_eq -- validate ABI compatibility on hot-patch      */
/* ==================================================================== */

static bool _type_abi_eq(const hash_class_t *a, const hash_class_t *b)
{
    if (a == b)
    {
        return true;
    }
    if (!a || !b)
    {
        return false;
    }
    if (a->raw_type != b->raw_type)
    {
        return false;
    }
    if (a->ptr_stars_cnt != b->ptr_stars_cnt)
    {
        return false;
    }
    if (a->size != b->size)
    {
        return false;
    }
    if ((a->member_lst != (0)) != (b->member_lst != (0)))
    {
        return false;
    }
    return true;
}

static bool _hotpatch_sig_abi_eq(const hash_fun_t *a, const hash_fun_t *b)
{
    if (!a || !b)
    {
        return false;
    }
    if (a->arg_cnt != b->arg_cnt)
    {
        return false;
    }
    if ((a->flags & Ff_DOT_DOT_DOT) != (b->flags & Ff_DOT_DOT_DOT))
    {
        return false;
    }
    if (!_type_abi_eq(a->return_class, b->return_class))
    {
        return false;
    }
    const member_lst_t *pa = a->member_lst;
    const member_lst_t *pb = b->member_lst;
    while (pa && pb)
    {
        if (!_type_abi_eq(pa->member_class, pb->member_class))
        {
            return false;
        }
        pa = pa->next;
        pb = pb->next;
    }
    return pa == pb;
}

/* ==================================================================== */
/* prs_fun -- parse function definition (TempleOS PrsFun model)         */
/* ==================================================================== */

void prs_fun(compiler_ctx_t *cc)
{
    bool in_include = (cc->include_stk != (0));
    bool is_inline_kw = cc->inline_prefix;
    cc->inline_prefix = false;

    /* Snapshot doc_buf now, before lex() calls inside this function
       read ahead and overwrite it with the NEXT declaration's doc. */
    char saved_doc[512];
    u32  saved_doc_len = cc->doc_buf_len;
    if (saved_doc_len > 0)
    {
        if (saved_doc_len > sizeof(saved_doc) - 1)
        {
            saved_doc_len = sizeof(saved_doc) - 1;
        }
        memcpy(saved_doc, cc->doc_buf, saved_doc_len);
        saved_doc[saved_doc_len] = '\0';
        cc->doc_buf_len = 0;
    }

    /* Parse return type */
    hash_class_t *ret_type = _parse_type_spec(cc);
    if (!ret_type)
    {
        lang_error(cc, "expected return type");
        return;
    }

    /* Parse function name */
    if (cc->token != TOK_IDENT)
    {
        lang_error(cc, "expected function name");
        return;
    }

    char name[CUR_STR_BUF_SIZE];
    memcpy(name, cc->cur_str_buf, sizeof(cc->cur_str_buf));
    lex(cc);

    /* Mangle name if inside namespace */
    char mangled_buf[CUR_STR_BUF_SIZE];
    const char *reg_name = _ns_mangle(cc, name, mangled_buf, sizeof(mangled_buf));

    /* Check for existing forward declaration or live redefinition (task-local only) */
    hash_fun_t *existing_hf = (hash_fun_t *)hash_find_local(reg_name, cc->global_syms, HTT_FUN);
    bool is_fwd_fill = (existing_hf && (existing_hf->flags & Cf_EXTERN) && !(existing_hf->flags & Ff_C_IMPORT));
    bool is_live_redef = (existing_hf
                          && !(existing_hf->flags & Cf_EXTERN)
                          && !(existing_hf->flags & Ff_C_IMPORT)
                          && existing_hf->exe_addr != (0)
                          && (cc->flags & CCF_LIVE)
                          && !cc->extern_prefix);

    /* Save outer IC context */
    ic_push(cc);
    ic_init(cc);

    /* Save outer local vars and start fresh */
    member_lst_t *outer_locals = cc->local_vars;
    cc->local_vars = (0);
    member_lst_t *outer_dbg_locals = cc->dbg_locals;
    cc->dbg_locals = (0);
    i64 outer_frame_min = cc->frame_min_offset;
    cc->frame_min_offset = 0;
    hash_fun_t *outer_fun = cc->cur_fun;
    code_misc_t *outer_goto_labels = cc->goto_labels;
    cc->goto_labels = (0);
    void *outer_switch = cc->active_switch;
    cc->active_switch = (0);

    /* Allocate, reuse forward decl, or stage transactionally for live redef */
    hash_fun_t stage_hf;
    hash_fun_t *hf = (0);
    if (is_live_redef || is_fwd_fill)
    {
        memset(&stage_hf, 0, sizeof(stage_hf));
        stage_hf.type = HTT_FUN;
        stage_hf.seq = existing_hf->seq;
        stage_hf.str = existing_hf->str;
        stage_hf.src_line = cc->line_num;
        stage_hf.src_file = cc->filename;
        hf = &stage_hf;
    }
    else
    {
        hf = (hash_fun_t *)calloc(1, sizeof(hash_fun_t));
        if (!hf)
        {
            ic_pop(cc);
            cc->local_vars = outer_locals;
            cc->dbg_locals = outer_dbg_locals;
            cc->frame_min_offset = outer_frame_min;
            cc->cur_fun = outer_fun;
            cc->goto_labels = outer_goto_labels;
            cc->active_switch = outer_switch;
            return;
        }
        size_t nlen = strlen(reg_name) + 1;
        hf->str = (char *)malloc(nlen);
        if (hf->str)
        {
            memcpy(hf->str, reg_name, nlen);
        }
        hf->type = HTT_FUN;
        hf->src_line = cc->line_num;
        hf->src_file = cc->filename;
    }

    hf->return_class = ret_type;
    if (is_inline_kw)
    {
        hf->flags |= Ff_FORCE_INLINE;
    }
    cc->cur_fun = hf;

    /* TempleOS model: register in hash table BEFORE parsing body.
     * exe_addr is NULL -> prs_fun_call emits IC_CALL_INDIRECT2 through
     * &hf->exe_addr, which resolves after coc_compile fills it in.
     * For live redefinitions, stage_hf stays off global_syms so recursive
     * calls resolve existing_hf and go through &existing_hf->exe_addr. */
    if (!is_fwd_fill && !is_live_redef)
    {
        hf->flags |= Cf_EXTERN;
        hash_add((void *)hf, cc->global_syms);
    }

    /* Emit IC_ENTER placeholder (frame_size patched later) */
    ic_add(cc, IC_ENTER, 0, (0));
    ic_node_t *enter_node = cc->ic_head.prev;

    /* Parse parameter list */
    if (cc->token != TOK_LPAREN)
    {
        lang_error(cc, "expected '(' after function name");
    }
    else
    {
        lex(cc);
    }

    member_lst_t *param_tail = (0);
    i64 local_offset = 0;
    u32 arg_idx = 0;
    bool has_variadic = false;

    /* Sret prologue: if function returns a struct by value, reserve save slot
       for the hidden pointer (RDI) and shift user params by one register slot */
    cc->sret_buf_offset = 0;
    if (ret_type && ret_type->member_lst && ret_type->ptr_stars_cnt == 0)
    {
        local_offset -= 8;
        cc->sret_buf_offset = (i32)local_offset;
        ic_add(cc, IC_LOAD_ARG, (i64)0 | ((i64)local_offset << 32), ret_type);
        arg_idx = 1;
    }

    while (cc->token != TOK_RPAREN && cc->token != TOK_EOF)
    {
        /* Check for variadic '...' */
        if (cc->token == TOK_ELLIPSIS)
        {
            has_variadic = true;
            lex(cc);
            break;
        }

        /* Parse parameter type */
        hash_class_t *param_type = _parse_type_spec(cc);
        if (!param_type)
        {
            lang_error(cc, "expected parameter type");
            break;
        }
        if (param_type->raw_type == RT_VOID && param_type->ptr_stars_cnt == 0)
        {
            lang_error(cc, "'void' is not a valid parameter type (did you mean 'void *'?)");
            break;
        }

        /* Parse parameter name */
        if (cc->token != TOK_IDENT)
        {
            lang_error(cc, "expected parameter name");
            break;
        }

        member_lst_t *param = (member_lst_t *)calloc(1, sizeof(member_lst_t));
        if (!param)
        {
            break;
        }

        size_t plen = strlen(cc->cur_str_buf) + 1;
        param->str = (char *)malloc(plen);
        if (param->str)
        {
            memcpy(param->str, cc->cur_str_buf, plen);
        }
        param->member_class = param_type;
        if (param_type->member_lst && param_type->ptr_stars_cnt == 0
            && param_type->size > 8)
        {
            param->size = (param_type->size + 7) & ~7;  /* 16 for <=16 byte struct */
        }
        else
        {
            param->size = 8;
        }
        param->decl_line = cc->line_num;

        lex(cc);

        /* Compute local offset */
        local_offset -= param->size;
        param->offset = local_offset;

        /* Also add as local variable */
        member_lst_t *loc = (member_lst_t *)calloc(1, sizeof(member_lst_t));
        if (loc)
        {
            if (param->str)
            {
                size_t llen = strlen(param->str) + 1;
                loc->str = (char *)malloc(llen);
                if (loc->str)
                {
                    memcpy(loc->str, param->str, llen);
                }
            }
            loc->member_class = param_type;
            loc->size = param->size;
            loc->offset = param->offset;
            loc->flags |= MLF_PARAM;
            loc->decl_line = param->decl_line;
            loc->next = cc->local_vars;
            cc->local_vars = loc;
        }

        /* Default argument */
        if (cc->token == TOK_ASSIGN)
        {
            lex(cc);
            i64 code_sz = 0;
            void *dft_code = lex_expression_to_bin(cc, &code_sz);
            if (dft_code)
            {
                if (code_sz > 0)
                {
                    typedef i64 (*dft_fn)(void);
                    param->dft_val = ((dft_fn)dft_code)();
                    param->flags |= MLF_DFT_AVAILABLE;
                }
                _free_jit_code(cc, dft_code);
            }
        }

        /* Emit IC_LOAD_ARG to spill register to stack slot */
        ic_add(cc, IC_LOAD_ARG, (i64)arg_idx | ((i64)param->offset << 32), param_type);

        /* Link param into function's member_lst */
        param->next = (0);
        if (!hf->member_lst)
        {
            hf->member_lst = param;
        }
        else
        {
            param_tail->next = param;
        }
        param_tail = param;
        arg_idx++;

        if (cc->token == TOK_COMMA)
        {
            lex(cc);
        }
        else if (cc->token != TOK_RPAREN)
        {
            lang_error(cc, "expected ',' or ')' in parameter list");
            break;
        }
    }

    if (cc->token == TOK_RPAREN)
    {
        lex(cc);
    }

    hf->arg_cnt = arg_idx;
    if (has_variadic)
    {
        hf->flags |= Ff_DOT_DOT_DOT;
    }

    /* Optional `: type` return type annotation (overrides prefix return type) */
    if (cc->token == TOK_COLON)
    {
        lex(cc);
        hash_class_t *anno_ret = _parse_type_spec(cc);
        if (anno_ret)
        {
            hf->return_class = anno_ret;
        }
    }

    /* Variadic: allocate register save area + __va_pos counter.
     * TempleOS model: all args are i64-sized, save area is 48 bytes
     * (6 SysV arg registers × 8 bytes each). va_arg walks the area
     * starting at the first variadic arg (index == declared arg_cnt). */
    if (has_variadic)
    {
        /* 48-byte save area + 8-byte position counter = 56 bytes */
        local_offset -= 48;
        hf->va_save_off = (i32)local_offset;
        local_offset -= 8;
        hf->va_pos_off = (i32)local_offset;
        if (local_offset < cc->frame_min_offset)
        {
            cc->frame_min_offset = local_offset;
        }
        /* Emit IC_VA_START: saves all 6 arg regs, inits __va_pos = arg_cnt */
        ic_add(cc, IC_VA_START,
               (i64)(u32)hf->va_save_off | ((i64)(u32)hf->va_pos_off << 32),
               (0));
        cc->ic_head.prev->ic_flags = arg_idx;  /* declared arg count */
    }

    /* Seed frame_min_offset so body locals are allocated below param slots */
    if (local_offset < cc->frame_min_offset)
    {
        cc->frame_min_offset = local_offset;
    }

    /* Parse function body -- inline instead of calling _prs_block so that
       body locals remain in cc->local_vars for debug_info creation.
       _prs_block saves/restores cc->local_vars which discards body locals. */
    u32 close_brace_line = 0;
    bool has_body = false;
    bool is_extern_decl = false;
    if (cc->extern_prefix)
    {
        if (cc->token != TOK_SEMICOLON)
        {
            lang_error(cc, "extern function must end with ';' (no body)");
        }
        else
        {
            lex_after_stmt(cc);
        }
        hf->flags |= Cf_EXTERN;
        is_extern_decl = true;

        /* Resolve address from kernel exports (or parent task JIT table) */
        u64 addr = hash_lookup_export_addr(name);
        if (addr)
        {
            hf->flags |= Ff_C_IMPORT;
            hf->exe_addr = (void *)addr;
        }
        else if (cc->global_syms && cc->global_syms->parent)
        {
            hash_fun_t *prev = (hash_fun_t *)hash_find(name,
                                cc->global_syms->parent, HTT_FUN);
            if (prev && prev->exe_addr)
            {
                if (prev->flags & Ff_C_IMPORT)
                {
                    hf->flags |= Ff_C_IMPORT;
                }
                hf->exe_addr = prev->exe_addr;
            }
        }
    }
    else if (cc->token == TOK_LBRACE)
    {
        cc->brace_depth++;
        lex(cc);  /* consume '{' */
        while (cc->token != TOK_RBRACE && cc->token != TOK_EOF)
        {
            prs_stmt(cc);
        }
        cc->brace_depth--;
        if (cc->token == TOK_RBRACE)
        {
            has_body = true;
            close_brace_line = in_include ? 0 : cc->line_num;  /* capture '}' line before consuming */
            cc->last_end_line = cc->line_num;
            lex_after_stmt(cc);  /* consume '}' */
        }
        else
        {
            lang_error(cc, "expected '}' for function body");
        }
    }
    else if (cc->token == TOK_SEMICOLON)
    {
        /* Forward declaration */
        hf->flags |= Cf_EXTERN;
        lex_after_stmt(cc);
    }
    else
    {
        lang_error(cc, "expected '{' for function body");
    }

    /* Emit implicit leave+ret (if body doesn't return) --
       use the '}' line so stmt_map entry maps to the closing brace */
    if (!is_extern_decl)
    {
        u32 saved_line = cc->line_num;
        if (in_include)
        {
            cc->line_num = 0;
        }
        else if (close_brace_line)
        {
            cc->line_num = close_brace_line;
        }
        ic_add(cc, IC_LEAVE, 0, (0));
        ic_add(cc, IC_RET, 0, (0));
        cc->line_num = saved_line;
    }

    /* Compute final frame size from locals */
    i64 frame_size = -local_offset;
    if (-cc->frame_min_offset > frame_size)
    {
        frame_size = -cc->frame_min_offset;
    }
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
    frame_size = (frame_size + 15) & ~15;  /* 16-byte align */
    enter_node->ic_data = frame_size;
    hf->size = frame_size;

    /* ==== Inline eligibility check ====
     * Save a deep copy of the IC body so prs_fun_call can splice it
     * at call sites instead of emitting IC_CALL.  Restrictions:
     *   - not extern, variadic, sret, or goto
     *   - leaf (no IC_CALL variants, IC_ASM, IC_SWITCH_TABLE)
     *   - body IC count <= 64 (or <= 192 with explicit 'inline' keyword)
     *   - allowed under CCF_LIVE only with 'inline' and not CCF_DEBUG */
    bool allow_inline = !(cc->flags & CCF_LIVE)
                        || (is_inline_kw && !(cc->flags & CCF_DEBUG));
    u32 max_inline_nodes = is_inline_kw ? 192u : 64u;
    if (has_body && !cc->error_cnt && allow_inline && !is_extern_decl && !has_variadic
        && cc->sret_buf_offset == 0 && !cc->goto_labels)
    {
        /* Find body start: skip ENTER and all LOAD_ARG nodes */
        ic_node_t *body_start = cc->ic_head.next;
        if (body_start->ic_code == IC_ENTER)
        {
            body_start = body_start->next;
        }
        while (body_start != &cc->ic_head && body_start->ic_code == IC_LOAD_ARG)
        {
            body_start = body_start->next;
        }

        /* Find trailing LEAVE + RET */
        ic_node_t *body_end = cc->ic_head.prev;  /* RET */
        if (body_end != &cc->ic_head && body_end->ic_code == IC_RET)
        {
            body_end = body_end->prev;  /* LEAVE */
        }

        bool can_inline = true;
        if (body_end == &cc->ic_head || body_end->ic_code != IC_LEAVE)
        {
            can_inline = false;
        }

        /* Count body nodes and check constraints */
        u32 body_cnt = 0;
        if (can_inline)
        {
            for (ic_node_t *n = body_start; n != body_end; n = n->next)
            {
                body_cnt++;
                u16 c = n->ic_code;
                if (c == IC_CALL || c == IC_CALL_C || c == IC_CALL_INDIRECT
                    || c == IC_CALL_INDIRECT2 || c == IC_CALL_EXTERN)
                {
                    can_inline = false;
                    break;
                }
                if (c == IC_ASM || c == IC_SWITCH_TABLE || c == IC_SRET_COPY)
                {
                    can_inline = false;
                    break;
                }
            }
            if (body_cnt > max_inline_nodes || body_cnt == 0)
            {
                can_inline = false;
            }
        }

        if (can_inline)
        {
            /* Build array of original node pointers (for jump-target remapping) */
            ic_node_t **orig = (ic_node_t **)malloc(sizeof(ic_node_t *) * body_cnt);
            ic_node_t *buf = (ic_node_t *)malloc(sizeof(ic_node_t) * body_cnt);
            if (orig && buf)
            {
                u32 idx = 0;
                for (ic_node_t *n = body_start; n != body_end; n = n->next)
                {
                    orig[idx] = n;
                    buf[idx] = *n;          /* shallow copy */
                    buf[idx].prev = (0);
                    buf[idx].next = (0);
                    idx++;
                }

                /* Remap jump targets: convert ic_class pointer to array index */
                bool jmp_ok = true;
                for (u32 i = 0; i < body_cnt; i++)
                {
                    u16 c = buf[i].ic_code;
                    if (c == IC_JZ || c == IC_JNZ || c == IC_JMP)
                    {
                        ic_node_t *target = (ic_node_t *)(void *)buf[i].ic_class;
                        buf[i].ic_data = -1;  /* sentinel: target not found */
                        for (u32 j = 0; j < body_cnt; j++)
                        {
                            if (orig[j] == target)
                            {
                                buf[i].ic_data = (i64)j;
                                break;
                            }
                        }
                        buf[i].ic_class = (0);  /* clear dangling pointer */
                        if (buf[i].ic_data < 0)
                        {
                            jmp_ok = false;
                            break;
                        }
                    }
                }

                if (jmp_ok)
                {
                    hf->flags |= Ff_INLINEABLE;
                    hf->inline_body = buf;
                    hf->inline_body_cnt = (u16)body_cnt;
                    hf->inline_frame = frame_size;
                }
                else
                {
                    free(buf);
                }
            }
            else
            {
                if (buf)
                {
                    free(buf);
                }
            }
            if (orig)
            {
                free(orig);
            }
        }
    }

    /* Existing callers were compiled against the forward declaration. */
    if (is_fwd_fill && !cc->error_cnt && !_hotpatch_sig_abi_eq(hf, existing_hf))
    {
        lang_error(cc, "definition does not match forward declaration of '%s'", reg_name);
    }

    /* Under CCF_HOTPATCH, verify body presence & ABI compatibility before codegen */
    if (is_live_redef && (cc->flags & CCF_HOTPATCH) && cc->error_cnt == 0)
    {
        if (!has_body)
        {
            lang_error(cc, "hot-patch requires function body");
        }
        else if (!_hotpatch_sig_abi_eq(&stage_hf, existing_hf))
        {
            lang_error(cc, "hot-patch signature/ABI mismatch for '%s'", reg_name);
        }
    }

    /* Declarations own an address slot, never a temporary executable. */
    i64 code_size = 0;
    void *exe = (0);
    if (!is_extern_decl && has_body)
    {
        if (cc->error_cnt == 0)
        {
            bool saved_nsr = cc->no_stmt_record;
            if (in_include)
            {
                cc->no_stmt_record = true;
            }
            exe = coc_compile(cc, &code_size, (0), (0));
            cc->no_stmt_record = saved_nsr;
        }
        hf->exe_addr = exe;
        hf->code_size = (u32)code_size;
        if (has_body && exe != (0) && cc->error_cnt == 0)
        {
            hf->flags &= ~Cf_EXTERN;  /* now resolved */
        }
    }

    /* Attach saved doc comment (snapshotted at function entry) */
    if (saved_doc_len > 0 && (!is_live_redef || (cc->error_cnt == 0 && exe != (0))))
    {
        if (hf->doc)
        {
            free(hf->doc);
        }
        hf->doc = (char *)malloc(saved_doc_len + 1);
        if (hf->doc)
        {
            memcpy(hf->doc, saved_doc, saved_doc_len);
            hf->doc[saved_doc_len] = '\0';
        }
    }

    /* WP-1: preserve debug metadata before freeing locals */
    if (cc->flags & CCF_DEBUG)
    {
        u32 end_ln = close_brace_line ? close_brace_line : cc->last_end_line;
        prs_retire_scoped_locals(cc, (0), 0);
        _free_debug_info(hf->dbg);
        hf->dbg = prs_build_debug_info(cc->dbg_locals, enter_node->ic_line, end_ln);
        _free_member_list(cc->dbg_locals);
        cc->dbg_locals = (0);
    }

    /* Preserve label offsets from IC list for disasm */
    if (!is_extern_decl && hf->exe_addr && (!is_live_redef || cc->error_cnt == 0))
    {
        u32 lbl_cnt = 0;
        ic_node_t *ln = cc->ic_head.next;
        while (ln != &cc->ic_head)
        {
            if (ln->ic_code == IC_LABEL)
            {
                lbl_cnt++;
            }
            ln = ln->next;
        }
        if (lbl_cnt > 0)
        {
            hf->label_offsets = (u32 *)malloc(sizeof(u32) * lbl_cnt);
            if (hf->label_offsets)
            {
                hf->label_count = lbl_cnt;
                u32 li = 0;
                ln = cc->ic_head.next;
                while (ln != &cc->ic_head)
                {
                    if (ln->ic_code == IC_LABEL)
                    {
                        hf->label_offsets[li++] = (u32)ln->ic_data;
                    }
                    ln = ln->next;
                }
            }
        }
    }

    /* Transactional commit or rollback for live function redefinition */
    if (is_live_redef)
    {
        if (cc->error_cnt > 0 || !exe)
        {
            _free_member_list(stage_hf.member_lst);
            stage_hf.member_lst = (0);
            _free_debug_info(stage_hf.dbg);
            stage_hf.dbg = (0);
            if (stage_hf.doc)
            {
                free(stage_hf.doc);
                stage_hf.doc = (0);
            }
            if (stage_hf.label_offsets)
            {
                free(stage_hf.label_offsets);
                stage_hf.label_offsets = (0);
            }
            if (stage_hf.inline_body)
            {
                free(stage_hf.inline_body);
                stage_hf.inline_body = (0);
            }
            if (exe)
            {
                _free_jit_code(cc, exe);
                exe = (0);
            }
        }
        else
        {
            task_t *target = cc->target_task
                           ? (task_t *)cc->target_task
                           : task_current();
            retired_code_node_t *rc = (retired_code_node_t *)malloc(
                sizeof(retired_code_node_t));
            if (!rc || !target)
            {
                if (rc)
                {
                    free(rc);
                }
                lang_error(cc, "out of memory retiring old function code");
                _free_member_list(stage_hf.member_lst);
                stage_hf.member_lst = (0);
                _free_debug_info(stage_hf.dbg);
                stage_hf.dbg = (0);
                if (stage_hf.doc)
                {
                    free(stage_hf.doc);
                    stage_hf.doc = (0);
                }
                if (stage_hf.label_offsets)
                {
                    free(stage_hf.label_offsets);
                    stage_hf.label_offsets = (0);
                }
                if (stage_hf.inline_body)
                {
                    free(stage_hf.inline_body);
                    stage_hf.inline_body = (0);
                }
                _free_jit_code(cc, exe);
                exe = (0);
            }
            else
            {
                void         *old_addr    = existing_hf->exe_addr;
                u32           old_size    = existing_hf->code_size;
                member_lst_t *old_members = existing_hf->member_lst;
                char         *old_doc     = (0);
                u32          *old_labels  = existing_hf->label_offsets;
                ic_node_t    *old_inline  = existing_hf->inline_body;

                rc->code_ptr  = old_addr;
                rc->code_size = old_size;
                rc->func_seq  = existing_hf->seq;
                rc->dbg       = existing_hf->dbg;

                u64 irq_flags = cpu_save_cli();

                rc->next = target->retired_code;
                target->retired_code = rc;

                existing_hf->exe_addr        = stage_hf.exe_addr;
                existing_hf->code_size       = stage_hf.code_size;
                existing_hf->src_line        = stage_hf.src_line;
                existing_hf->src_file        = stage_hf.src_file;
                existing_hf->member_lst      = stage_hf.member_lst;
                existing_hf->arg_cnt         = stage_hf.arg_cnt;
                existing_hf->dbg             = stage_hf.dbg;
                existing_hf->flags           = stage_hf.flags;
                existing_hf->return_class    = stage_hf.return_class;
                existing_hf->size            = stage_hf.size;
                existing_hf->va_save_off     = stage_hf.va_save_off;
                existing_hf->va_pos_off      = stage_hf.va_pos_off;
                existing_hf->label_offsets   = stage_hf.label_offsets;
                existing_hf->label_count     = stage_hf.label_count;
                existing_hf->inline_body     = stage_hf.inline_body;
                existing_hf->inline_body_cnt = stage_hf.inline_body_cnt;
                existing_hf->inline_frame    = stage_hf.inline_frame;
                if (stage_hf.doc)
                {
                    old_doc = existing_hf->doc;
                    existing_hf->doc = stage_hf.doc;
                }

                if (old_size >= 12
                    && (!g_dbg_session
                        || g_dbg_session->stop_reason == DBG_STOP_NONE
                        || g_dbg_session->stopped_addr < (u64)old_addr
                        || g_dbg_session->stopped_addr >= (u64)old_addr + 12))
                {
                    volatile u8 *p = (volatile u8 *)old_addr;
                    u64 target_addr = (u64)(uintptr_t)exe;
                    p[0] = 0x48;
                    p[1] = 0xB8;
                    for (u32 bi = 0; bi < 8; bi++)
                    {
                        p[2 + bi] = (u8)((target_addr >> (bi * 8)) & 0xFF);
                    }
                    p[10] = 0xFF;
                    p[11] = 0xE0;
                }

                cc->hotpatched_fun      = existing_hf;
                cc->hotpatched_old_addr = (u64)(uintptr_t)old_addr;
                cc->hotpatched_old_size = old_size;

                cpu_restore_flags(irq_flags);

                _free_member_list(old_members);
                if (old_doc)
                {
                    free(old_doc);
                }
                if (old_labels)
                {
                    free(old_labels);
                }
                if (old_inline)
                {
                    free(old_inline);
                }
            }
        }
    }

    /* Recursive calls keep the original address slot. Publish a staged
     * definition only once its signature, code and diagnostics are complete. */
    if (has_body && !exe && !cc->error_cnt && !is_live_redef)
    {
        lang_error(cc, "could not compile function '%s'", reg_name);
    }
    bool failed = cc->error_cnt || (has_body && !exe);
    if (is_fwd_fill && !failed)
    {
        hash_fun_t old = *existing_hf;
        hf->next = old.next;
        hf->use_cnt = old.use_cnt;
        if (!hf->doc)
        {
            hf->doc = old.doc;
            old.doc = (0);
        }
        *existing_hf = *hf;
        _free_member_list(old.member_lst);
        _free_debug_info(old.dbg);
        free(old.doc);
        free(old.label_offsets);
        free(old.inline_body);
        free(old.reloc_offsets);
    }
    else if (!is_live_redef && failed)
    {
        if (!is_fwd_fill)
        {
            if (cc->hash_entry == (hash_entry_t *)hf)
            {
                cc->hash_entry = (0);
            }
            hash_unlink_entry((hash_entry_t *)hf, cc->global_syms);
            free(hf->str);
        }
        _free_member_list(hf->member_lst);
        _free_debug_info(hf->dbg);
        free(hf->doc);
        free(hf->label_offsets);
        free(hf->inline_body);
        free(hf->reloc_offsets);
        if (exe)
        {
            _free_jit_code(cc, exe);
        }
        if (!is_fwd_fill)
        {
            free(hf);
        }
    }

    /* Free local vars for this function */
    _free_member_list(cc->local_vars);

    /* Free goto labels for this function */
    code_misc_t *gl = cc->goto_labels;
    while (gl)
    {
        code_misc_t *nx = gl->next;
        if (gl->str)
        {
            free(gl->str);
        }
        free(gl);
        gl = nx;
    }

    /* Restore outer context */
    cc->goto_labels = outer_goto_labels;
    cc->active_switch = outer_switch;
    cc->local_vars = outer_locals;
    cc->dbg_locals = outer_dbg_locals;
    cc->frame_min_offset = outer_frame_min;
    cc->cur_fun = outer_fun;
    cc->sret_buf_offset = 0;
    ic_pop(cc);
}

/* Copy by-value struct arguments into a caller temp, skipping array decays. */
static void _prs_copy_struct_arg(compiler_ctx_t *cc)
{
    bool is_arr_decay = (cc->cur_arr_dim.cnt >= 1
                         && cc->cur_arr_dim_idx < cc->cur_arr_dim.cnt);
    cc->cur_arr_dim.cnt = 0;
    if (is_arr_decay)
    {
        return;
    }
    if (cc->last_expr_class && cc->last_expr_class->member_lst
        && cc->last_expr_class->ptr_stars_cnt == 0)
    {
        i64 struct_sz = (cc->last_expr_class->size + 7) & ~7;
        cc->frame_min_offset -= struct_sz;
        i32 tmp_off = (i32)cc->frame_min_offset;
        ic_add(cc, IC_STORE_LOCAL, (i64)tmp_off, cc->last_expr_class);
        ic_add(cc, IC_LEA_LOCAL, (i64)tmp_off, cc->last_expr_class);
    }
}

/* ==================================================================== */
/* prs_fun_call -- parse call arguments, emit IC_PUSH_ARG + IC_CALL     */
/* ==================================================================== */

void prs_fun_call(compiler_ctx_t *cc)
{
    /* The function entry was just identified by the expression parser.
     * cc->hash_entry points to the hash_fun_t, token is '('.
     * ic_data of the previous IC_IMM_I64 holds the exe_addr (or 0 for fwd ref). */

    hash_fun_t *hf = (hash_fun_t *)cc->hash_entry;

    if (cc->token != TOK_LPAREN)
    {
        lang_error(cc, "expected '(' for function call");
        return;
    }
    lex(cc);

    /* ==== Inline path: splice callee body IC instead of IC_CALL ==== */
    bool can_inline_here = !(cc->flags & CCF_LIVE)
                           || (!(cc->flags & CCF_DEBUG) && hf && (hf->flags & Ff_FORCE_INLINE));
    if (can_inline_here && hf && (hf->flags & Ff_INLINEABLE)
        && hf->inline_body && hf->inline_body_cnt > 0 && !cc->no_inline)
    {
        /* Remove the IC_IMM_I64 that loaded the function address */
        ic_node_t *addr_node = cc->ic_head.prev;
        if (addr_node != &cc->ic_head && addr_node->ic_code == IC_IMM_I64)
        {
            addr_node->prev->next = addr_node->next;
            addr_node->next->prev = addr_node->prev;
            free(addr_node);
        }

        /* Carve out space in caller's frame for the inlined function's locals */
        i64 delta = cc->frame_min_offset;
        cc->frame_min_offset -= hf->inline_frame;

        /* Parse arguments and store them to remapped callee param slots */
        member_lst_t *iparam = hf->member_lst;

        while (cc->token != TOK_RPAREN && cc->token != TOK_EOF)
        {
            /* Empty arg position: leading/mid comma -> use default */
            if (cc->token == TOK_COMMA)
            {
                if (iparam && (iparam->flags & MLF_DFT_AVAILABLE))
                {
                    ic_add(cc, IC_IMM_I64, iparam->dft_val, (0));
                }
                else
                {
                    ic_add(cc, IC_IMM_I64, 0, (0));
                }
                cc->last_expr_class = iparam ? iparam->member_class : (0);
            }
            else if (cc->token == TOK_IDENT && cc->cur_str_buf[0] == '_'
                     && cc->cur_str_buf[1] == '\0')
            {
                if (iparam && (iparam->flags & MLF_DFT_AVAILABLE))
                {
                    ic_add(cc, IC_IMM_I64, iparam->dft_val, (0));
                }
                else
                {
                    ic_add(cc, IC_IMM_I64, 0, (0));
                }
                cc->last_expr_class = iparam ? iparam->member_class : (0);
                lex(cc);
            }
            else
            {
                bool old_nbc = cc->no_bare_call;
                cc->no_bare_call = false;
                cc->cur_arr_dim.cnt = 0;
                cc->cur_arr_dim_idx = 0;
                prs_expression(cc, 1);
                cc->no_bare_call = old_nbc;
            }

            /* Struct by-value: copy to caller-owned temp */
            _prs_copy_struct_arg(cc);

            /* Implicit float conversion for typed scalar float/int params */
            if (iparam && iparam->member_class
                && (type_is_float(iparam->member_class)
                    || (cc->last_expr_class && type_is_float(cc->last_expr_class))))
            {
                _emit_implicit_numeric_cast(cc, iparam->member_class);
                cc->last_expr_class = iparam->member_class;
            }

            /* Store arg to remapped callee param slot instead of IC_PUSH_ARG.
             * Preserve scalar/f64 member_class so regalloc can pin inlined params;
             * keep class=null for struct by-value params (raw pointer). */
            if (iparam)
            {
                hash_class_t *pcls = (iparam->member_class
                                      && iparam->member_class->member_lst
                                      && iparam->member_class->ptr_stars_cnt == 0)
                                     ? (0) : iparam->member_class;
                ic_add(cc, IC_STORE_LOCAL, (i64)iparam->offset + delta, pcls);
            }

            if (iparam)
            {
                iparam = iparam->next;
            }

            if (cc->token == TOK_COMMA)
            {
                lex(cc);
            }
            else if (cc->token != TOK_RPAREN)
            {
                lang_error(cc, "expected ',' or ')' in argument list");
                break;
            }
        }

        /* Fill remaining defaulted params */
        while (iparam && (iparam->flags & MLF_DFT_AVAILABLE))
        {
            hash_class_t *pcls = (iparam->member_class
                                  && iparam->member_class->member_lst
                                  && iparam->member_class->ptr_stars_cnt == 0)
                                 ? (0) : iparam->member_class;
            ic_add(cc, IC_IMM_I64, iparam->dft_val, pcls);
            ic_add(cc, IC_STORE_LOCAL, (i64)iparam->offset + delta, pcls);
            iparam = iparam->next;
        }

        if (iparam && !(hf->flags & Ff_NO_SIG))
        {
            lang_error(cc, "too few arguments to '%s'", hf->str ? hf->str : "<fn>");
        }

        if (cc->token == TOK_RPAREN)
        {
            lex(cc);
        }

        /* Create fresh labels for any IC_LABEL nodes in the saved body */
        u16 bcnt = hf->inline_body_cnt;
        ic_node_t **new_labels = (ic_node_t **)calloc(bcnt, sizeof(ic_node_t *));
        if (new_labels)
        {
            for (u16 i = 0; i < bcnt; i++)
            {
                if (hf->inline_body[i].ic_code == IC_LABEL)
                {
                    new_labels[i] = _new_label();
                }
            }
        }

        /* Determine if we need an end_label (any non-trailing RET in body) */
        bool needs_end = false;
        for (u16 i = 0; i + 1 < bcnt; i++)
        {
            if (hf->inline_body[i].ic_code == IC_RET)
            {
                needs_end = true;
                break;
            }
        }
        ic_node_t *end_label = (0);
        if (needs_end)
        {
            end_label = _new_label();
        }

        /* Emit remapped body IC nodes */
        for (u16 i = 0; i < bcnt; i++)
        {
            ic_node_t *src = &hf->inline_body[i];
            switch (src->ic_code)
            {
            case IC_LOAD_LOCAL:
            case IC_STORE_LOCAL:
            case IC_LEA_LOCAL:
            case IC_LOCAL_PP_:
            case IC_LOCAL_MM_:
            case IC_LOCAL__PP:
            case IC_LOCAL__MM:
                ic_add(cc, src->ic_code, src->ic_data + delta, src->ic_class);
                cc->ic_head.prev->ic_flags = src->ic_flags;
                break;

            case IC_LABEL:
                if (new_labels && new_labels[i])
                {
                    _place_label(cc, new_labels[i]);
                }
                break;

            case IC_JZ:
            case IC_JNZ:
            case IC_JMP:
            {
                i64 tidx = src->ic_data;
                ic_node_t *tgt = (0);
                if (new_labels && tidx >= 0 && tidx < (i64)bcnt)
                {
                    tgt = new_labels[tidx];
                }
                if (tgt)
                {
                    _jmp_to(cc, src->ic_code, tgt);
                    cc->ic_head.prev->ic_flags = src->ic_flags;
                }
                break;
            }

            case IC_RETURN_VAL:
                if (!needs_end && i + 2 == bcnt
                    && hf->inline_body[bcnt - 2].ic_code == IC_LEAVE
                    && hf->inline_body[bcnt - 1].ic_code == IC_RET)
                {
                    hash_class_t *rc = src->ic_class;
                    if (!rc || rc->ptr_stars_cnt > 0
                        || rc->raw_type == RT_I64 || rc->raw_type == RT_U64
                        || rc->raw_type == RT_F32 || rc->raw_type == RT_F64
                        || rc->raw_type == RT_VOID)
                    {
                        /* Result already in vstack cur; no forced RAX move needed */
                        break;
                    }
                    if (!rc->member_lst
                        && (rc->raw_type == RT_U8 || rc->raw_type == RT_I8
                            || rc->raw_type == RT_U16 || rc->raw_type == RT_I16
                            || rc->raw_type == RT_U32 || rc->raw_type == RT_I32))
                    {
                        ic_add(cc, IC_TYPECAST, (i64)RT_I64, rc);
                        break;
                    }
                }
                ic_add(cc, src->ic_code, src->ic_data, src->ic_class);
                cc->ic_head.prev->ic_flags = src->ic_flags;
                break;

            case IC_LEAVE:
                /* Skip -- no frame to undo in inlined code */
                break;

            case IC_RET:
                /* Final trailing RET falls through; earlier RETs jump to end */
                if (i + 1 < bcnt && end_label)
                {
                    _jmp_to(cc, IC_JMP, end_label);
                }
                break;

            default:
                ic_add(cc, src->ic_code, src->ic_data, src->ic_class);
                cc->ic_head.prev->ic_flags = src->ic_flags;
                break;
            }
        }

        /* Place end label if needed */
        if (end_label)
        {
            _place_label(cc, end_label);
        }

        if (new_labels)
        {
            free(new_labels);
        }

        cc->last_call_void = (hf->return_class && hf->return_class->size == 0);
        cc->last_expr_class = hf->return_class;
        return;
    }

    const char *format_cursor = (0);
    u32 arg_count = 0;
    member_lst_t *param = hf ? hf->member_lst : (0);

    /* Sret caller-side: if callee returns a struct by value, inject hidden
       pointer as first argument (before user args) */
    if (hf && hf->return_class && hf->return_class->member_lst
        && hf->return_class->ptr_stars_cnt == 0)
    {
        i64 temp_sz = (hf->return_class->size + 7) & ~7;
        cc->frame_min_offset -= temp_sz;
        ic_add(cc, IC_LEA_LOCAL, (i64)(i32)cc->frame_min_offset, (0));
        ic_add(cc, IC_PUSH_ARG, 0, (0));
        arg_count = 1;
    }

    while (cc->token != TOK_RPAREN && cc->token != TOK_EOF)
    {
        /* Empty arg position: leading/mid comma → use default (TempleOS model) */
        if (cc->token == TOK_COMMA)
        {
            if (param && (param->flags & MLF_DFT_AVAILABLE))
            {
                ic_add(cc, IC_IMM_I64, param->dft_val, (0));
            }
            else
            {
                ic_add(cc, IC_IMM_I64, 0, (0));
            }
            cc->last_expr_class = param ? param->member_class : (0);
        }
        /* Default placeholder: '_' */
        else if (cc->token == TOK_IDENT && cc->cur_str_buf[0] == '_' && cc->cur_str_buf[1] == '\0')
        {
            if (param && (param->flags & MLF_DFT_AVAILABLE))
            {
                ic_add(cc, IC_IMM_I64, param->dft_val, (0));
            }
            else
            {
                ic_add(cc, IC_IMM_I64, 0, (0));
            }
            cc->last_expr_class = param ? param->member_class : (0);
            lex(cc);
        }
        else
        {
            bool old_nbc = cc->no_bare_call;
            cc->no_bare_call = false;
            cc->cur_arr_dim.cnt = 0;
            cc->cur_arr_dim_idx = 0;
            prs_expression(cc, 1);  /* PREC_ASSIGN */
            cc->no_bare_call = old_nbc;
        }

        if (!arg_count && hf && hf->str && !strcmp(hf->str, "printf")
            && cc->ic_head.prev->ic_code == IC_STR_CONST)
        {
            format_cursor = (const char *)(uintptr_t)cc->ic_head.prev->ic_data;
        }
        else { check_format_arg(cc, &format_cursor); }

        /* Struct by-value: copy to caller-owned temp so callee can't
           mutate the original.  RAX = source address after expression. */
        _prs_copy_struct_arg(cc);

        /* Implicit float conversion for typed params, and C varargs f32 -> f64 promotion */
        if (param && param->member_class
            && (type_is_float(param->member_class)
                || (cc->last_expr_class && type_is_float(cc->last_expr_class))))
        {
            _emit_implicit_numeric_cast(cc, param->member_class);
            cc->last_expr_class = param->member_class;
        }
        else if (!param && hf && (hf->flags & Ff_DOT_DOT_DOT)
                 && cc->last_expr_class && cc->last_expr_class->ptr_stars_cnt == 0
                 && cc->last_expr_class->raw_type == RT_F32)
        {
            hash_class_t *f64_cls = type_from_name("f64");
            ic_add(cc, IC_TYPECAST, (i64)RT_F32, f64_cls);
            cc->last_expr_class = f64_cls;
        }

        ic_add(cc, IC_PUSH_ARG, (i64)arg_count, cc->last_expr_class);
        arg_count++;

        if (param)
        {
            param = param->next;
        }

        if (cc->token == TOK_COMMA)
        {
            lex(cc);
        }
        else if (cc->token != TOK_RPAREN)
        {
            lang_error(cc, "expected ',' or ')' in argument list");
            break;
        }
    }

    /* Fill remaining defaulted params */
    while (param && (param->flags & MLF_DFT_AVAILABLE))
    {
        ic_add(cc, IC_IMM_I64, param->dft_val, (0));
        ic_add(cc, IC_PUSH_ARG, (i64)arg_count, param->member_class);
        arg_count++;
        param = param->next;
    }

    if (param && hf && !(hf->flags & Ff_NO_SIG))
    {
        lang_error(cc, "too few arguments to '%s'", hf->str ? hf->str : "<fn>");
    }

    if (cc->token == TOK_RPAREN)
    {
        lex(cc);
    }

    /* Emit call IC -- use INDIRECT2 for forward refs and live non-C calls */
    if (hf && (cc->flags & CCF_LIVE) && !(hf->flags & Ff_C_IMPORT))
    {
        ic_add(cc, IC_CALL_INDIRECT2, (i64)(u64)&hf->exe_addr,
               hf->return_class);
    }
    else if (hf && hf->exe_addr && (!(hf->flags & Cf_EXTERN) || (hf->flags & Ff_C_IMPORT)))
    {
        ic_add(cc, _call_opcode_for(hf), (i64)(u64)hf->exe_addr,
               hf->return_class);
    }
    else if (hf)
    {
        /* Forward ref: double indirection through &hf->exe_addr */
        ic_add(cc, IC_CALL_INDIRECT2, (i64)(u64)&hf->exe_addr,
               hf->return_class);
    }
    else
    {
        lang_error(cc, "unknown function");
    }

    ic_node_t *call_node = cc->ic_head.prev;
    call_node->ic_flags = arg_count;

    /* Track void calls for auto-print suppression */
    cc->last_call_void = (hf && hf->return_class && hf->return_class->size == 0);
    cc->last_expr_class = hf ? hf->return_class : (0);
}

void prs_glbl_var_lst(compiler_ctx_t *cc)
{
    hash_class_t *var_type = _parse_type_spec(cc);
    if (!var_type)
    {
        lang_error(cc, "unknown type in global declaration");
        return;
    }

    /* Earlier names in a comma list are visible to later initializers,
     * but not to inherited environments until the terminator is accepted. */
    hash_entry_t *pending = (0);
    hash_table_t stage = { .buckets = &pending, .parent = cc->global_syms };
    cc->global_syms = &stage;
    for (;;)
    {
        if (cc->token != TOK_IDENT)
        {
            lang_error(cc, "expected variable name");
            break;
        }

        hash_glbl_var_t *gv = (hash_glbl_var_t *)calloc(1, sizeof(hash_glbl_var_t));
        if (!gv)
        {
            lang_error(cc, "out of memory declaring global");
            break;
        }

        char gv_mangled[256];
        const char *gv_name = _ns_mangle(cc, cc->cur_str_buf, gv_mangled,
                                         sizeof(gv_mangled));

        size_t nlen = strlen(gv_name) + 1;
        gv->str = (char *)malloc(nlen);
        if (gv->str)
        {
            memcpy(gv->str, gv_name, nlen);
        }
        gv->type = HTT_GLBL_VAR;
        gv->src_line = cc->line_num;
        gv->src_file = cc->filename;
        gv->var_class = var_type;

        lex(cc);

        /* Optional array dimensions: ident[N] or ident[] */
        u32 arr_size = 0;
        bool is_array = false;
        if (cc->token == TOK_LBRACKET)
        {
            lex(cc);
            is_array = true;
            if (cc->token == TOK_RBRACKET)
            {
                lex(cc);
                arr_size = 0;  /* inferred from initializer */
            }
            else
            {
                i64 code_sz = 0;
                void *code = lex_expression_to_bin(cc, &code_sz);
                i64 count = 0;
                if (code)
                {
                    typedef i64 (*eval_fn)(void);
                    count = ((eval_fn)code)();
                    _free_jit_code(cc, code);
                }
                if (count < 1)
                {
                    lang_error(cc, "array size must be >= 1");
                    count = 1;
                }
                if (cc->token == TOK_RBRACKET)
                {
                    lex(cc);
                }
                arr_size = (u32)count;
            }
        }

        /* Allocate persistent data storage */
        i64 data_size;
        if (is_array && arr_size > 0)
        {
            data_size = var_type->size * (i64)arr_size;
        }
        else if (!is_array)
        {
            data_size = var_type->size;
        }
        else
        {
            data_size = 0;  /* unsized array -- deferred until initializer */
        }
        if (data_size > 0)
        {
            if (data_size < 8)
            {
                data_size = 8;
            }
            gv->data_addr = calloc(1, (size_t)data_size);
        }
        gv->dim_cnt = arr_size;

        /* Optional initializer */
        bool have_brace_init = (!is_array && cc->token == TOK_LBRACE
                                && var_type->member_lst
                                && var_type->ptr_stars_cnt == 0);
        if (cc->token == TOK_ASSIGN || have_brace_init)
        {
            if (!have_brace_init)
            {
                lex(cc);
            }
            if (is_array && cc->token == TOK_STR_LIT)
            {
                /* String literal array init for global */
                if (var_type->size != 1 || var_type->ptr_stars_cnt > 0)
                {
                    lang_error(cc, "string initializer only valid for u8/i8 arrays");
                }
                else
                {
                    size_t slen = strlen(cc->cur_str_buf) + 1;
                    if (arr_size == 0)
                    {
                        /* Unsized: infer from string length */
                        arr_size = (u32)slen;
                        gv->dim_cnt = arr_size;
                        data_size = (i64)slen;
                        if (data_size < 8)
                        {
                            data_size = 8;
                        }
                        gv->data_addr = calloc(1, (size_t)data_size);
                    }
                    else if ((i64)slen > (i64)arr_size)
                    {
                        lang_error(cc, "string literal too long for array");
                    }
                    if (gv->data_addr && slen <= arr_size)
                    {
                        memcpy(gv->data_addr, cc->cur_str_buf, slen);
                    }
                    lex(cc);  /* consume string literal */
                }
            }
            else if (is_array && cc->token == TOK_LBRACE)
            {
                /* Array brace initializer: = {expr, expr, ...} */
                lex(cc);  /* consume '{' */
                i64 esz = var_type->size;
                if (esz < 1)
                {
                    esz = 8;
                }

                i64 tmp_cap = 4096;
                i64 *tmp_vals = (i64 *)malloc((size_t)tmp_cap * sizeof(i64));
                i64 elem_count = 0;

                while (cc->token != TOK_RBRACE && cc->token != TOK_EOF)
                {
                    i64 val = 0;
                    _prs_const_expr_run(cc, var_type, (0), &val);
                    if (tmp_vals && elem_count >= tmp_cap)
                    {
                        i64 new_cap = tmp_cap * 2;
                        i64 *bigger = (i64 *)realloc(tmp_vals,
                                                     (size_t)new_cap * sizeof(i64));
                        if (bigger)
                        {
                            tmp_vals = bigger;
                            tmp_cap = new_cap;
                        }
                    }
                    if (tmp_vals && elem_count < tmp_cap)
                    {
                        tmp_vals[elem_count] = val;
                    }
                    elem_count++;
                    if (cc->token == TOK_COMMA)
                    {
                        lex(cc);
                    }
                    else
                    {
                        break;
                    }
                }
                if (cc->token == TOK_RBRACE)
                {
                    lex(cc);
                }

                /* Unsized array: allocate now that we know count */
                if (arr_size == 0 && elem_count > 0)
                {
                    arr_size = (u32)elem_count;
                    gv->dim_cnt = arr_size;
                    data_size = esz * elem_count;
                    if (data_size < 8)
                    {
                        data_size = 8;
                    }
                    gv->data_addr = calloc(1, (size_t)data_size);
                }
                else if (elem_count > (i64)arr_size)
                {
                    lang_error(cc, "too many initializers for array");
                }

                /* Store collected values into global data */
                if (gv->data_addr && tmp_vals)
                {
                    i64 store_cnt = elem_count;
                    if (store_cnt > (i64)arr_size)
                    {
                        store_cnt = (i64)arr_size;
                    }
                    u8 *base = (u8 *)gv->data_addr;
                    for (i64 i = 0; i < store_cnt; i++)
                    {
                        _glbl_store_val(base + i * esz, var_type, esz, tmp_vals[i]);
                    }
                }

                if (tmp_vals)
                {
                    free(tmp_vals);
                }
            }
            else if (!is_array && var_type->member_lst
                     && var_type->ptr_stars_cnt == 0 && cc->token == TOK_LBRACE)
            {
                lex(cc);  /* consume '{' */
                _prs_struct_brace_init(cc, 0, var_type, (u8 *)gv->data_addr);
            }
            else
            {
                if (!is_array && var_type->member_lst
                    && var_type->ptr_stars_cnt == 0)
                {
                    _prs_const_expr_run(cc, var_type, gv->data_addr, (0));
                }
                else
                {
                    i64 val = 0;
                    if (_prs_const_expr_run(cc, is_array ? (0) : var_type,
                                            (0), &val)
                        && gv->data_addr)
                    {
                        *((i64 *)gv->data_addr) = val;
                    }
                }
            }
        }

        if (cc->error_cnt || !gv->str || !gv->data_addr)
        {
            if (!cc->error_cnt)
            {
                lang_error(cc, "no storage for global '%s'", gv_name);
            }
            free(gv->data_addr);
            free(gv->str);
            free(gv);
            break;
        }
        hash_add(gv, &stage);
        if (cc->token != TOK_COMMA)
        {
            break;
        }
        lex(cc);
    }

    cc->global_syms = stage.parent;
    if (cc->error_cnt || cc->token != TOK_SEMICOLON)
    {
        if (!cc->error_cnt)
        {
            lang_error(cc, "expected ';'");
        }
        while (pending)
        {
            hash_glbl_var_t *gv = (hash_glbl_var_t *)pending;
            if (cc->hash_entry == pending) { cc->hash_entry = (0); }
            pending = pending->next;
            free(gv->data_addr);
            free(gv->str);
            free(gv);
        }
        return;
    }

    /* Restore declaration order before assigning permanent sequence numbers. */
    hash_entry_t *ordered = (0);
    while (pending)
    {
        hash_entry_t *next = pending->next;
        pending->next = ordered;
        ordered = pending;
        pending = next;
    }
    while (ordered)
    {
        hash_entry_t *next = ordered->next;
        hash_add(ordered, cc->global_syms);
        ordered = next;
    }
    _expect_semi(cc);
}

/* ==================================================================== */
/* prs_namespace -- parse namespace block, set current_namespace         */
/* ==================================================================== */

void prs_namespace(compiler_ctx_t *cc)
{
    lex(cc);  /* consume 'namespace' */

    if (cc->token != TOK_IDENT)
    {
        lang_error(cc, "expected identifier after 'namespace'");
        return;
    }

    if (cc->current_namespace[0] != '\0')
    {
        lang_error(cc, "nested namespaces not allowed (inside '%s')",
                   cc->current_namespace);
        return;
    }

    size_t len = strlen(cc->cur_str_buf);
    if (len >= sizeof(cc->current_namespace))
    {
        lang_error(cc, "namespace name too long");
        return;
    }
    memcpy(cc->current_namespace, cc->cur_str_buf, len + 1);
    lex(cc);  /* consume name */

    if (cc->token != TOK_LBRACE)
    {
        lang_error(cc, "expected '{' after namespace name");
        cc->current_namespace[0] = '\0';
        return;
    }
    cc->brace_depth++;
    lex(cc);  /* consume '{' */

    /* Parse declarations inside namespace body */
    while (cc->token != TOK_RBRACE && cc->token != TOK_EOF)
    {
        if (cc->token == TOK_SEMICOLON)
        {
            lex(cc);
            continue;
        }
        cc->error_cnt = 0;
        i64 code_size = 0;
        char *pos_before = cc->pos;
        void *code = lex_stmt_to_bin(cc, &code_size);
        cc->total_error_cnt += cc->error_cnt;
        if (code && code_size > 0 && cc->error_cnt == 0)
        {
            if (cc->flags & CCF_HOTPATCH)
            {
                _free_jit_code(cc, code);
            }
            else
            {
                if (cc->pre_exec)
                {
                    cc->pre_exec(cc, cc->pre_exec_data);
                }
                typedef i64 (*jit_fn)(void);
                ((jit_fn)code)();
                if (!(cc->flags & CCF_LIVE) && !cc->stmt_map)
                {
                    _free_jit_code(cc, code);
                }
            }
        }
        else if (cc->error_cnt > 0)
        {
            if (cc->abort_on_error)
            {
                break;
            }
            if (cc->pos == pos_before)
            {
                lex(cc);
            }
        }
    }

    cc->brace_depth--;
    cc->current_namespace[0] = '\0';
    if (cc->token == TOK_RBRACE)
    {
        lex_after_stmt(cc);  /* consume '}' */
    }
    else
    {
        lang_error(cc, "expected '}' to close namespace block");
    }
}

static void _prs_class_members(compiler_ctx_t *cc,
                               member_lst_t **out_head,
                               member_lst_t **out_tail,
                               i64 *out_size,
                               u32 *out_count,
                               bool is_union)
{
    member_lst_t *head = (0);
    member_lst_t *tail = (0);
    i64 offset = 0;
    i64 max_sz = 0;
    u32 count = 0;

    while (cc->token != TOK_RBRACE && cc->token != TOK_EOF)
    {
        hash_class_t *m_type = (0);

        if (cc->token == TOK_KW_STRUCT || cc->token == TOK_KW_UNION)
        {
            bool sub_union = (cc->token == TOK_KW_UNION);
            lex(cc);

            char sub_tag[CUR_STR_BUF_SIZE];
            sub_tag[0] = '\0';
            if (cc->token == TOK_IDENT)
            {
                memcpy(sub_tag, cc->cur_str_buf, sizeof(cc->cur_str_buf));
                lex(cc);
            }

            if (cc->token == TOK_LBRACE)
            {
                cc->brace_depth++;
                lex(cc);

                member_lst_t *sub_head = (0);
                member_lst_t *sub_tail = (0);
                i64 sub_size = 0;
                u32 sub_count = 0;
                _prs_class_members(cc, &sub_head, &sub_tail, &sub_size, &sub_count, sub_union);

                cc->brace_depth--;
                if (cc->token == TOK_RBRACE)
                {
                    lex(cc);
                }

                /* Anonymous inline struct/union: flatten members into enclosing scope */
                if (cc->token == TOK_SEMICOLON || cc->token == TOK_RBRACE)
                {
                    if (cc->token == TOK_SEMICOLON)
                    {
                        lex(cc);
                    }

                    i64 base_off = is_union ? 0 : offset;
                    member_lst_t *p = sub_head;
                    while (p)
                    {
                        p->offset += base_off;
                        p = p->next;
                    }

                    if (sub_head)
                    {
                        if (!head)
                        {
                            head = sub_head;
                        }
                        else
                        {
                            tail->next = sub_head;
                        }
                        tail = sub_tail;
                    }

                    if (is_union)
                    {
                        if (sub_size > max_sz)
                        {
                            max_sz = sub_size;
                        }
                    }
                    else
                    {
                        offset += sub_size;
                    }
                    count += sub_count;
                    continue;
                }

                /* Named inline struct/union member */
                static u32 _anon_cls_seq = 0;
                hash_class_t *sub_cls = (hash_class_t *)calloc(1, sizeof(hash_class_t));
                if (!sub_cls)
                {
                    _free_member_list(sub_head);
                    break;
                }

                char anon_name[CUR_STR_BUF_SIZE];
                if (sub_tag[0] != '\0')
                {
                    char mangled[CUR_STR_BUF_SIZE];
                    const char *mname = _ns_mangle(cc, sub_tag, mangled, sizeof(mangled));
                    snprintf(anon_name, sizeof(anon_name), "%s", mname);
                }
                else
                {
                    snprintf(anon_name, sizeof(anon_name), "__anon_%u", ++_anon_cls_seq);
                }

                size_t anlen = strlen(anon_name) + 1;
                sub_cls->str = (char *)malloc(anlen);
                if (sub_cls->str)
                {
                    memcpy(sub_cls->str, anon_name, anlen);
                }
                sub_cls->type = HTT_CLASS;
                sub_cls->raw_type = RT_STRUCT;
                sub_cls->member_lst = sub_head;
                sub_cls->member_cnt = sub_count;
                sub_cls->size = sub_size;
                sub_cls->src_line = cc->line_num;
                sub_cls->src_file = cc->filename;
                hash_add((void *)sub_cls, cc->global_syms);

                m_type = sub_cls;
                while (cc->token == TOK_STAR)
                {
                    m_type = type_ptr_to(m_type);
                    lex(cc);
                }
            }
            else if (sub_tag[0] != '\0')
            {
                hash_entry_t *he = (hash_entry_t *)_ns_find(cc, sub_tag, HTT_CLASS);
                if (!he)
                {
                    lang_error(cc, "unknown struct/union type '%s'", sub_tag);
                    break;
                }
                m_type = (hash_class_t *)he;
                while (cc->token == TOK_STAR)
                {
                    m_type = type_ptr_to(m_type);
                    lex(cc);
                }
            }
            else
            {
                lang_error(cc, "expected '{' or tag name after struct/union");
                break;
            }
        }
        else
        {
            m_type = _parse_type_spec(cc);
        }

        if (!m_type)
        {
            lang_error(cc, "expected member type");
            break;
        }
        if (m_type->raw_type == RT_VOID && m_type->ptr_stars_cnt == 0)
        {
            lang_error(cc, "'void' is not a valid member type (did you mean 'void *'?)");
            break;
        }

        if (cc->token != TOK_IDENT)
        {
            lang_error(cc, "expected member name");
            break;
        }

        member_lst_t *m = (member_lst_t *)calloc(1, sizeof(member_lst_t));
        if (!m)
        {
            break;
        }

        size_t mlen = strlen(cc->cur_str_buf) + 1;
        m->str = (char *)malloc(mlen);
        if (m->str)
        {
            memcpy(m->str, cc->cur_str_buf, mlen);
        }
        m->member_class = m_type;
        m->size = m_type->size;

        lex(cc);

        /* Check for array member: name[size] */
        if (cc->token == TOK_LBRACKET)
        {
            lex(cc);
            i64 code_sz = 0;
            void *code = lex_expression_to_bin(cc, &code_sz);
            i64 arr_count = 0;
            if (code)
            {
                typedef i64 (*eval_fn)(void);
                arr_count = ((eval_fn)code)();
                _free_jit_code(cc, code);
            }
            if (arr_count < 1)
            {
                lang_error(cc, "array size must be >= 1");
                arr_count = 1;
            }
            if (cc->token != TOK_RBRACKET)
            {
                lang_error(cc, "expected ']'");
            }
            else
            {
                lex(cc);
            }
            m->dim.cnt = 1;
            m->dim.sizes[0] = (u32)arr_count;

            /* Multi-dimensional: parse additional [N] */
            while (cc->token == TOK_LBRACKET && m->dim.cnt < 8)
            {
                lex(cc);
                i64 csz = 0;
                void *cd = lex_expression_to_bin(cc, &csz);
                i64 dcnt = 0;
                if (cd)
                {
                    typedef i64 (*eval_fn)(void);
                    dcnt = ((eval_fn)cd)();
                    _free_jit_code(cc, cd);
                }
                if (dcnt < 1)
                {
                    lang_error(cc, "array dimension must be >= 1");
                    dcnt = 1;
                }
                if (cc->token != TOK_RBRACKET)
                {
                    lang_error(cc, "expected ']'");
                }
                else
                {
                    lex(cc);
                }
                m->dim.sizes[m->dim.cnt] = (u32)dcnt;
                m->dim.cnt++;
            }

            /* Compute total size */
            i64 total_elems = 1;
            for (u32 d = 0; d < m->dim.cnt; d++)
            {
                total_elems *= (i64)m->dim.sizes[d];
            }
            m->size = m_type->size * total_elems;
        }

        if (is_union)
        {
            m->offset = 0;
            if (m->size > max_sz)
            {
                max_sz = m->size;
            }
        }
        else
        {
            m->offset = offset;
            offset += m->size;
        }

        _expect_semi(cc);

        m->next = (0);
        if (!head)
        {
            head = m;
        }
        else
        {
            tail->next = m;
        }
        tail = m;
        count++;
    }

    *out_head = head;
    *out_tail = tail;
    *out_size = is_union ? max_sz : offset;
    *out_count = count;
}

void prs_class(compiler_ctx_t *cc)
{
    bool is_union = (cc->token == TOK_KW_UNION);
    lex(cc);

    if (cc->token != TOK_IDENT)
    {
        lang_error(cc, "expected struct/union name");
        return;
    }

    char name[CUR_STR_BUF_SIZE];
    memcpy(name, cc->cur_str_buf, sizeof(cc->cur_str_buf));
    lex(cc);

    /* Mangle name if inside namespace */
    char cls_mangled[CUR_STR_BUF_SIZE];
    const char *cls_name = _ns_mangle(cc, name, cls_mangled, sizeof(cls_mangled));

    /* Check for existing forward decl (task-local only) */
    hash_class_t *cls = (hash_class_t *)hash_find_local(cls_name, cc->global_syms, HTT_CLASS);
    bool new_type = (!cls);

    if (!cls)
    {
        cls = (hash_class_t *)calloc(1, sizeof(hash_class_t));
        if (!cls)
        {
            return;
        }
        size_t nlen = strlen(cls_name) + 1;
        cls->str = (char *)malloc(nlen);
        if (cls->str)
        {
            memcpy(cls->str, cls_name, nlen);
        }
        cls->type = HTT_CLASS;
        cls->raw_type = RT_STRUCT;
        cls->src_line = cc->line_num;
        cls->src_file = cc->filename;
    }

    if (cc->token == TOK_LBRACE)
    {
        if (new_type)
        {
            hash_add((void *)cls, cc->global_syms);
            new_type = false;
        }
        cc->brace_depth++;
        lex(cc);

        /* Free existing members if re-defining */
        _free_member_list(cls->member_lst);
        cls->member_lst = (0);

        member_lst_t *tail = (0);
        i64 total_size = 0;
        u32 count = 0;
        _prs_class_members(cc, &cls->member_lst, &tail, &total_size, &count, is_union);

        cc->brace_depth--;
        if (cc->token == TOK_RBRACE)
        {
            lex_after_stmt(cc);
        }

        cls->member_cnt = count;
        cls->size = total_size;
        cls->flags &= ~Cf_EXTERN;
    }
    else if (cc->token == TOK_SEMICOLON)
    {
        cls->flags |= Cf_EXTERN;
    }

    /* TempleOS model: consume trailing ';' if present, but don't require it */
    if (cc->token == TOK_SEMICOLON)
    {
        lex_after_stmt(cc);
    }

    /* Attach accumulated doc comment */
    if (cc->doc_buf_len > 0)
    {
        if (cls->doc)
        {
            free(cls->doc);
        }
        cls->doc = (char *)malloc(cc->doc_buf_len + 1);
        if (cls->doc)
        {
            memcpy(cls->doc, cc->doc_buf, cc->doc_buf_len);
            cls->doc[cc->doc_buf_len] = '\0';
        }
        cc->doc_buf_len = 0;
    }

    if (new_type)
    {
        hash_add((void *)cls, cc->global_syms);
    }
}

void prs_enum(compiler_ctx_t *cc)
{
    lex(cc);

    /* Optional enum name */
    char name[CUR_STR_BUF_SIZE] = {0};
    if (cc->token == TOK_IDENT)
    {
        memcpy(name, cc->cur_str_buf, sizeof(cc->cur_str_buf));
        lex(cc);
    }

    if (cc->token != TOK_LBRACE)
    {
        lang_error(cc, "expected '{' in enum definition");
        return;
    }
    cc->brace_depth++;
    lex(cc);

    i64 val = 0;

    while (cc->token != TOK_RBRACE && cc->token != TOK_EOF)
    {
        if (cc->token != TOK_IDENT)
        {
            lang_error(cc, "expected enumerator name");
            break;
        }

        hash_glbl_var_t *gv = (hash_glbl_var_t *)calloc(1, sizeof(hash_glbl_var_t));
        if (!gv)
        {
            break;
        }

        char ev_mangled[256];
        const char *ev_name = _ns_mangle(cc, cc->cur_str_buf, ev_mangled,
                                         sizeof(ev_mangled));

        size_t nlen = strlen(ev_name) + 1;
        gv->str = (char *)malloc(nlen);
        if (gv->str)
        {
            memcpy(gv->str, ev_name, nlen);
        }
        gv->type = HTT_GLBL_VAR | HTT_CONST_VAL;
        gv->src_line = cc->line_num;
        gv->src_file = cc->filename;
        gv->var_class = type_from_name("i64");

        lex(cc);

        /* Optional explicit value */
        if (cc->token == TOK_ASSIGN)
        {
            lex(cc);
            i64 code_size = 0;
            void *init_code = lex_expression_to_bin(cc, &code_size);
            if (init_code && code_size > 0)
            {
                typedef i64 (*init_fn)(void);
                val = ((init_fn)init_code)();
            }
        }

        gv->data_addr = calloc(1, sizeof(i64));
        if (gv->data_addr)
        {
            *((i64 *)gv->data_addr) = val;
        }

        hash_add((void *)gv, cc->global_syms);
        val++;

        if (cc->token == TOK_COMMA)
        {
            lex(cc);
        }
        else if (cc->token != TOK_RBRACE)
        {
            break;
        }
    }

    cc->brace_depth--;
    if (cc->token == TOK_RBRACE)
    {
        lex_after_stmt(cc);
    }

    /* Semicolon after enum brace is optional */
    if (cc->token == TOK_SEMICOLON)
    {
        lex_after_stmt(cc);
    }

    /* Register named enum as a type alias for i64 */
    if (name[0])
    {
        char en_mangled[256];
        const char *en_name = _ns_mangle(cc, name, en_mangled, sizeof(en_mangled));

        hash_class_t *cls = (hash_class_t *)calloc(1, sizeof(hash_class_t));
        if (cls)
        {
            size_t nlen2 = strlen(en_name) + 1;
            cls->str = (char *)malloc(nlen2);
            if (cls->str)
            {
                memcpy(cls->str, en_name, nlen2);
            }
            cls->type = HTT_CLASS;
            cls->raw_type = RT_I64;
            cls->size = 8;
            cls->src_line = cc->line_num;
            cls->src_file = cc->filename;
            hash_add((void *)cls, cc->global_syms);
        }
    }
}
