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
#include "sym/sym.h"
#include "task/task.h"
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
        /* In PMT mode, if rest of buffer is whitespace + NUL, don't
           call lex() -- that would trigger the next PMT prompt before
           the exec loop can run the compiled code.  Let exec_cmd_line
           handle the advance after execution. */
        if (cc->pmt_fn)
        {
            char *p = cc->pos;
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            {
                p++;
            }
            if (*p == '\0')
            {
                return;
            }
        }
        lex(cc);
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
    void *result = hash_find(name, cc->global_syms, type_mask);
    if (result)
    {
        return result;
    }

    char buf[256];

    /* Try current namespace (inside namespace block) */
    if (cc->current_namespace[0] != '\0')
    {
        snprintf(buf, sizeof(buf), "%s::%s", cc->current_namespace, name);
        result = hash_find(buf, cc->global_syms, type_mask);
        if (result)
        {
            return result;
        }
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

    /* Init -- TempleOS model: PrsStmt with CMPF_PRS_SEMICOLON handles
     * empty ';', type decls, and comma-separated expression-stmts */
    _prs_stmt_impl(cc, CMPF_PRS_SEMICOLON);

    /* Condition label */
    ic_add(cc, IC_LABEL, 0, (0));
    ic_node_t *lb_cond = cc->ic_head.prev;

    ic_node_t *lb_end = _new_label();

    /* Condition */
    if (cc->token != TOK_SEMICOLON)
    {
        prs_expression(cc, 1);
        _jmp_to_silent(cc, IC_JZ, lb_end);
    }
    _expect_semi(cc);

    /* TempleOS layout: JMP over increment to body, increment parsed now */
    ic_node_t *lb_body = _new_label();
    _jmp_to_silent(cc, IC_JMP, lb_body);

    /* Increment label (continue target) */
    ic_add(cc, IC_LABEL, 0, (0));
    ic_node_t *lb_incr = cc->ic_head.prev;

    if (cc->token != TOK_RPAREN)
    {
        _prs_stmt_impl(cc, 0);  /* no semicolon -- stops at ')' */
    }

    /* Jump back to condition */
    _jmp_to_silent(cc, IC_JMP, lb_cond);

    if (cc->token == TOK_RPAREN)
    {
        lex(cc);
    }
    else
    {
        lang_error(cc, "expected ')'");
    }

    /* Body label */
    _place_label(cc, lb_body);

    /* Save/set break+continue */
    ic_node_t *old_break = cc->lb_break;
    ic_node_t *old_cont = cc->lb_continue;
    cc->lb_break = lb_end;
    cc->lb_continue = lb_incr;

    prs_stmt(cc);

    cc->lb_break = old_break;
    cc->lb_continue = old_cont;

    /* After body → increment */
    _jmp_to_silent(cc, IC_JMP, lb_incr);
    _place_label(cc, lb_end);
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

    /* Body */
    prs_stmt(cc);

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
    lex(cc);

    /* ---- Collect case entries while parsing bodies ---- */

    typedef struct {
        i64        val;
        i64        val_end;
        ic_node_t *label;
        bool       is_range;
    } sw_case_t;

    u32 case_cap = 64;
    u32 case_count = 0;
    sw_case_t *cases = (sw_case_t *)malloc(sizeof(sw_case_t) * case_cap);
    ic_node_t *default_label = (0);

    while (cc->token != TOK_RBRACE && cc->token != TOK_EOF)
    {
        if (cc->token == TOK_KW_CASE)
        {
            lex(cc);

            /* Evaluate case value at compile-time */
            i64 csz = 0;
            void *ccode = lex_expression_to_bin(cc, &csz);
            i64 k_start = 0;
            if (ccode && csz > 0)
            {
                typedef i64 (*cfn_t)(void);
                k_start = ((cfn_t)ccode)();
            }

            i64 k_end = k_start;
            bool is_range = false;

            /* Check for range: case lo .. hi: */
            if (cc->token == TOK_DOTDOT)
            {
                lex(cc);
                i64 csz2 = 0;
                void *ccode2 = lex_expression_to_bin(cc, &csz2);
                if (ccode2 && csz2 > 0)
                {
                    typedef i64 (*cfn_t)(void);
                    k_end = ((cfn_t)ccode2)();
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

            /* Place body label at this position */
            ic_node_t *body_label = _new_label();
            _place_label(cc, body_label);

            /* Grow array if needed */
            if (case_count >= case_cap)
            {
                u32 new_cap = case_cap * 2;
                sw_case_t *bigger = (sw_case_t *)malloc(sizeof(sw_case_t) * new_cap);
                if (bigger)
                {
                    memcpy(bigger, cases, sizeof(sw_case_t) * case_count);
                    free(cases);
                    cases = bigger;
                    case_cap = new_cap;
                }
            }

            if (case_count < case_cap)
            {
                cases[case_count].val      = k_start;
                cases[case_count].val_end  = k_end;
                cases[case_count].label    = body_label;
                cases[case_count].is_range = is_range;
                case_count++;
            }
        }
        else if (cc->token == TOK_KW_DEFAULT)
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

            ic_node_t *def_label = _new_label();
            _place_label(cc, def_label);
            default_label = def_label;
        }
        else
        {
            prs_stmt(cc);
        }
    }

    if (cc->token == TOK_RBRACE)
    {
        lex(cc);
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
    lex(cc);

    member_lst_t *saved_locals = cc->local_vars;

    while (cc->token != TOK_RBRACE && cc->token != TOK_EOF)
    {
        prs_stmt(cc);
    }

    cc->local_vars = saved_locals;

    if (cc->token == TOK_RBRACE)
    {
        lex(cc);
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
                        lex(cc);  /* consume second IDENT */
                    }
                    else
                    {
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
                                    hash_class_t *type)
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

            if (cc->token == TOK_LBRACE && m->member_class
                && m->member_class->member_lst
                && m->member_class->ptr_stars_cnt == 0)
            {
                lex(cc);
                _prs_struct_brace_init(cc, base_offset + m->offset,
                                       m->member_class);
            }
            else
            {
                prs_expression(cc, 1);
                ic_add(cc, IC_STORE_LOCAL,
                       (i64)(base_offset + m->offset), m->member_class);
            }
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
            if (cc->token == TOK_LBRACE && m->member_class
                && m->member_class->member_lst
                && m->member_class->ptr_stars_cnt == 0)
            {
                lex(cc);
                _prs_struct_brace_init(cc, base_offset + m->offset,
                                       m->member_class);
            }
            else
            {
                prs_expression(cc, 1);
                ic_add(cc, IC_STORE_LOCAL,
                       (i64)(base_offset + m->offset), m->member_class);
            }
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

                _prs_struct_brace_init(cc, local->offset, var_type);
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
                        i64 min_off = 0;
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
                        i64 min_off = 0;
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
                hash_class_t *rhs = cc->last_expr_class;
                if (rhs && var_type && !type_eq(rhs, var_type)
                    && (type_is_integer(rhs) || type_is_float(rhs))
                    && (type_is_integer(var_type) || type_is_float(var_type)))
                {
                    ic_add(cc, IC_TYPECAST, (i64)rhs->raw_type, var_type);
                }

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

    u32 arg_count = 1;  /* arg 0 = format string */
    ic_add(cc, IC_PUSH_ARG, 0, type_ptr_to(type_from_name("u8")));

    /* Comma-separated arguments */
    while (cc->token == TOK_COMMA)
    {
        lex(cc);  /* consume ',' */
        prs_expression(cc, 1);  /* PREC_ASSIGN */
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
        lex(cc);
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
            if (*cc->pos == '{') { depth++; }
            else if (*cc->pos == '}') { depth--; }
            if (depth > 0) { cc->pos++; }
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
        lex(cc);  /* load next token */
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

    /* Type keyword → local variable or function decl */
    if (_is_type_token(cc))
    {
        _prs_local_var_decl(cc);
        return;
    }

    /* Label detection: IDENT ':' → define a goto label */
    if (cc->token == TOK_IDENT)
    {
        char *save_pos = cc->pos;
        u32 save_line = cc->line_num;
        tok_kind_t save_tok = cc->token;
        token_val_t save_val = cc->token_val;
        hash_entry_t *save_he = cc->hash_entry;
        char save_buf[CUR_STR_BUF_SIZE];
        memcpy(save_buf, cc->cur_str_buf, sizeof(cc->cur_str_buf));

        lex(cc);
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
/* prs_fun -- parse function definition (TempleOS PrsFun model)         */
/* ==================================================================== */

void prs_fun(compiler_ctx_t *cc)
{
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

    /* Check for existing forward declaration */
    hash_fun_t *hf = (hash_fun_t *)hash_find(reg_name, cc->global_syms, HTT_FUN);
    bool is_fwd_fill = (hf && (hf->flags & Cf_EXTERN));

    /* Save outer IC context */
    ic_push(cc);
    ic_init(cc);

    /* Save outer local vars and start fresh */
    member_lst_t *outer_locals = cc->local_vars;
    cc->local_vars = (0);
    i64 outer_frame_min = cc->frame_min_offset;
    cc->frame_min_offset = 0;
    hash_fun_t *outer_fun = cc->cur_fun;
    code_misc_t *outer_goto_labels = cc->goto_labels;
    cc->goto_labels = (0);

    /* Allocate or reuse hash_fun_t */
    if (!is_fwd_fill)
    {
        hf = (hash_fun_t *)calloc(1, sizeof(hash_fun_t));
        if (!hf)
        {
            ic_pop(cc);
            cc->local_vars = outer_locals;
            cc->frame_min_offset = outer_frame_min;
            cc->cur_fun = outer_fun;
            cc->goto_labels = outer_goto_labels;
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
    cc->cur_fun = hf;

    /* TempleOS model: register in hash table BEFORE parsing body.
     * exe_addr is NULL → prs_fun_call emits IC_CALL_INDIRECT2 through
     * &hf->exe_addr, which resolves after coc_compile fills it in.
     * This enables self-recursion without forward declarations. */
    if (!is_fwd_fill)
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

    /* Free old param list if forward fill */
    if (is_fwd_fill && hf->member_lst)
    {
        member_lst_t *p = hf->member_lst;
        while (p)
        {
            member_lst_t *nx = p->next;
            if (p->str)
            {
                free(p->str);
            }
            free(p);
            p = nx;
        }
        hf->member_lst = (0);
        hf->arg_cnt = 0;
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
            loc->next = cc->local_vars;
            cc->local_vars = loc;
        }

        /* Default argument */
        if (cc->token == TOK_ASSIGN)
        {
            lex(cc);
            i64 code_sz = 0;
            void *dft_code = lex_expression_to_bin(cc, &code_sz);
            if (dft_code && code_sz > 0)
            {
                typedef i64 (*dft_fn)(void);
                param->dft_val = ((dft_fn)dft_code)();
                param->flags |= MLF_DFT_AVAILABLE;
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
    bool is_extern_decl = false;
    if (cc->extern_prefix)
    {
        if (cc->token != TOK_SEMICOLON)
        {
            lang_error(cc, "extern function must end with ';' (no body)");
        }
        else
        {
            lex(cc);
        }
        hf->flags |= Cf_EXTERN | Ff_C_IMPORT;
        is_extern_decl = true;

        /* Resolve address from task's symbol table */
        task_t *tsk = task_current();
        if (tsk && tsk->sym)
        {
            symbol_t *sym = sym_lookup(tsk->sym, name);
            if (sym)
            {
                hf->exe_addr = (void *)sym->addr;
            }
        }
    }
    else if (cc->token == TOK_LBRACE)
    {
        lex(cc);  /* consume '{' */
        while (cc->token != TOK_RBRACE && cc->token != TOK_EOF)
        {
            prs_stmt(cc);
        }
        if (cc->token == TOK_RBRACE)
        {
            close_brace_line = cc->line_num;  /* capture '}' line before consuming */
            lex(cc);  /* consume '}' */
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
        lex(cc);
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
        if (close_brace_line)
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
     *   - body IC count <= 16 */
    if (!is_extern_decl && !has_variadic && cc->sret_buf_offset == 0
        && !cc->goto_labels)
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
            if (body_cnt > 16 || body_cnt == 0)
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
                    }
                }

                hf->flags |= Ff_INLINEABLE;
                hf->inline_body = buf;
                hf->inline_body_cnt = (u16)body_cnt;
                hf->inline_frame = frame_size;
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

    /* Compile IC -> machine code (skip for extern declarations) */
    if (!is_extern_decl)
    {
        i64 code_size = 0;
        void *exe = (0);
        if (cc->error_cnt == 0)
        {
            exe = coc_compile(cc, &code_size, (0), (0));
        }
        hf->exe_addr = exe;
        hf->code_size = (u32)code_size;
        if (close_brace_line)
        {
            hf->flags &= ~Cf_EXTERN;  /* now resolved */
        }
    }

    /* Attach saved doc comment (snapshotted at function entry) */
    if (saved_doc_len > 0)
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
        u32 var_count = 0;
        member_lst_t *lv2 = cc->local_vars;
        while (lv2)
        {
            var_count++;
            lv2 = lv2->next;
        }

        if (var_count > 0)
        {
            debug_info_t *di = (debug_info_t *)malloc(sizeof(debug_info_t));
            if (di)
            {
                di->vars = (debug_var_t *)malloc(sizeof(debug_var_t) * var_count);
                di->var_count = var_count;
                di->first_line = enter_node->ic_line;
                di->last_line = cc->line_num;

                if (di->vars)
                {
                    u32 idx = 0;
                    lv2 = cc->local_vars;
                    while (lv2)
                    {
                        debug_var_t *dv = &di->vars[idx];
                        if (lv2->str)
                        {
                            size_t nlen = strlen(lv2->str) + 1;
                            dv->name = (char *)malloc(nlen);
                            if (dv->name)
                            {
                                memcpy(dv->name, lv2->str, nlen);
                            }
                        }
                        else
                        {
                            dv->name = (0);
                        }
                        dv->var_class  = lv2->member_class;
                        dv->rbp_offset = lv2->offset;
                        dv->size       = lv2->size;
                        dv->flags      = lv2->flags;
                        idx++;
                        lv2 = lv2->next;
                    }
                }
                hf->dbg = di;
            }
        }
    }

    /* Preserve label offsets from IC list for disasm */
    if (!is_extern_decl && hf->exe_addr)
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

    /* Free local vars for this function */
    member_lst_t *tmp = cc->local_vars;
    while (tmp)
    {
        member_lst_t *nx = tmp->next;
        if (tmp->str)
        {
            free(tmp->str);
        }
        free(tmp);
        tmp = nx;
    }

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
    cc->local_vars = outer_locals;
    cc->frame_min_offset = outer_frame_min;
    cc->cur_fun = outer_fun;
    cc->sret_buf_offset = 0;
    ic_pop(cc);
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
    if (hf && (hf->flags & Ff_INLINEABLE) && hf->inline_body
        && hf->inline_body_cnt > 0 && !cc->no_inline)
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
                prs_expression(cc, 1);
            }

            /* Struct by-value: copy to caller-owned temp */
            if (cc->last_expr_class && cc->last_expr_class->member_lst
                && cc->last_expr_class->ptr_stars_cnt == 0)
            {
                i64 struct_sz = (cc->last_expr_class->size + 7) & ~7;
                cc->frame_min_offset -= struct_sz;
                i32 tmp_off = (i32)cc->frame_min_offset;
                ic_add(cc, IC_STORE_LOCAL, (i64)tmp_off, cc->last_expr_class);
                ic_add(cc, IC_LEA_LOCAL, (i64)tmp_off, cc->last_expr_class);
            }

            /* Store arg to remapped callee param slot instead of IC_PUSH_ARG.
             * Always 8-byte store (class=null): matches IC_LOAD_ARG semantics
             * which stores the raw register value (pointer for structs). */
            if (iparam)
            {
                ic_add(cc, IC_STORE_LOCAL, (i64)iparam->offset + delta, (0));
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
            ic_add(cc, IC_IMM_I64, iparam->dft_val, (0));
            ic_add(cc, IC_STORE_LOCAL, (i64)iparam->offset + delta, (0));
            iparam = iparam->next;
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

        /* Determine if we need an end_label (any LEAVE/RET in body) */
        bool needs_end = false;
        for (u16 i = 0; i < bcnt; i++)
        {
            u16 c = hf->inline_body[i].ic_code;
            if (c == IC_LEAVE || c == IC_RET)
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

            case IC_LEAVE:
                /* Skip -- no frame to undo in inlined code */
                break;

            case IC_RET:
                /* Replace with JMP to end of inlined region */
                if (end_label)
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
            prs_expression(cc, 1);  /* PREC_ASSIGN */
        }

        /* Struct by-value: copy to caller-owned temp so callee can't
           mutate the original.  RAX = source address after expression. */
        if (cc->last_expr_class && cc->last_expr_class->member_lst
            && cc->last_expr_class->ptr_stars_cnt == 0)
        {
            i64 struct_sz = (cc->last_expr_class->size + 7) & ~7;
            cc->frame_min_offset -= struct_sz;
            i32 tmp_off = (i32)cc->frame_min_offset;
            ic_add(cc, IC_STORE_LOCAL, (i64)tmp_off, cc->last_expr_class);
            ic_add(cc, IC_LEA_LOCAL, (i64)tmp_off, cc->last_expr_class);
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

    if (cc->token == TOK_RPAREN)
    {
        lex(cc);
    }

    /* Emit call IC -- use INDIRECT2 for forward refs */
    if (hf && hf->exe_addr && (!(hf->flags & Cf_EXTERN) || (hf->flags & Ff_C_IMPORT)))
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
        if (cc->token == TOK_ASSIGN)
        {
            lex(cc);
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
                    if (gv->data_addr)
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
                    i64 code_size = 0;
                    void *code = lex_expression_to_bin(cc, &code_size);
                    i64 val = 0;
                    if (code && code_size > 0)
                    {
                        typedef i64 (*init_fn)(void);
                        val = ((init_fn)code)();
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
                        i64 off = i * esz;
                        switch (esz)
                        {
                            case 1:  *(u8  *)(base + off) = (u8)tmp_vals[i];  break;
                            case 2:  *(u16 *)(base + off) = (u16)tmp_vals[i]; break;
                            case 4:  *(u32 *)(base + off) = (u32)tmp_vals[i]; break;
                            default: *(i64 *)(base + off) = tmp_vals[i];      break;
                        }
                    }
                }

                if (tmp_vals)
                {
                    free(tmp_vals);
                }
            }
            else
            {
                i64 code_size = 0;
                void *init_code = lex_expression_to_bin(cc, &code_size);
                if (init_code && code_size > 0)
                {
                    typedef i64 (*init_fn)(void);
                    i64 val = ((init_fn)init_code)();
                    if (gv->data_addr)
                    {
                        if (var_type->member_lst && var_type->ptr_stars_cnt == 0
                            && data_size > 8)
                        {
                            /* Struct init: RAX is pointer to sret buffer */
                            memcpy(gv->data_addr, (void *)(uintptr_t)val,
                                   (size_t)data_size);
                        }
                        else
                        {
                            *((i64 *)gv->data_addr) = val;
                        }
                    }
                }
            }
        }

        hash_add((void *)gv, cc->global_syms);
        dbg_printf("GLBL_REG: '%s' type=0x%llx addr=%p\n",
                   gv->str, (unsigned long long)gv->type, gv->data_addr);

        if (cc->token != TOK_COMMA)
        {
            break;
        }
        lex(cc);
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
        void *code = lex_stmt_to_bin(cc, &code_size);
        if (code && code_size > 0 && cc->error_cnt == 0)
        {
            typedef i64 (*jit_fn)(void);
            ((jit_fn)code)();
        }
    }

    if (cc->token == TOK_RBRACE)
    {
        lex(cc);  /* consume '}' */
    }
    else
    {
        lang_error(cc, "expected '}' to close namespace block");
    }

    cc->current_namespace[0] = '\0';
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

    /* Check for existing forward decl */
    hash_class_t *cls = (hash_class_t *)hash_find(cls_name, cc->global_syms, HTT_CLASS);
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
        lex(cc);

        /* Free existing members if re-defining */
        member_lst_t *old = cls->member_lst;
        while (old)
        {
            member_lst_t *nx = old->next;
            if (old->str)
            {
                free(old->str);
            }
            free(old);
            old = nx;
        }
        cls->member_lst = (0);

        member_lst_t *tail = (0);
        i64 offset = 0;
        u32 count = 0;

        while (cc->token != TOK_RBRACE && cc->token != TOK_EOF)
        {
            hash_class_t *m_type = _parse_type_spec(cc);
            if (!m_type)
            {
                lang_error(cc, "expected member type");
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
            }
            else
            {
                m->offset = offset;
                offset += m->size;
            }

            _expect_semi(cc);

            m->next = (0);
            if (!cls->member_lst)
            {
                cls->member_lst = m;
            }
            else
            {
                tail->next = m;
            }
            tail = m;
            count++;
        }

        if (cc->token == TOK_RBRACE)
        {
            lex(cc);
        }

        cls->member_cnt = count;

        if (is_union)
        {
            i64 max_sz = 0;
            member_lst_t *p = cls->member_lst;
            while (p)
            {
                if (p->size > max_sz)
                {
                    max_sz = p->size;
                }
                p = p->next;
            }
            cls->size = max_sz;
        }
        else
        {
            cls->size = offset;
        }

        cls->flags &= ~Cf_EXTERN;
    }
    else if (cc->token == TOK_SEMICOLON)
    {
        cls->flags |= Cf_EXTERN;
    }

    /* TempleOS model: consume trailing ';' if present, but don't require it */
    if (cc->token == TOK_SEMICOLON)
    {
        lex(cc);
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

    if (cc->token == TOK_RBRACE)
    {
        lex(cc);
    }

    /* Semicolon after enum brace is optional */
    if (cc->token == TOK_SEMICOLON)
    {
        lex(cc);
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
