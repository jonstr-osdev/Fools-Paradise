/***********************************************************************************//*
/
/ JON-STR 03-13-2026
/  - Pratt-style expression parser -- emits IC nodes directly (no AST)
/  - TempleOS PrsExpression2 equivalent
/  - Handles literals, identifiers, unary/binary/postfix ops, assignment, casts
/
*//************************************************************************************/

#include "lang/lang.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "stdlib/stdio.h"
#include "dbg.h"

/* ==================================================================== */
/* Precedence levels (matching TempleOS PrsExpression2)                  */
/* ==================================================================== */

#define PREC_NONE       0
#define PREC_ASSIGN     1
#define PREC_TERNARY    2
#define PREC_OR         3
#define PREC_AND        4
#define PREC_BIT_OR     5
#define PREC_BIT_XOR    6
#define PREC_BIT_AND    7
#define PREC_EQUAL      8
#define PREC_COMPARE    9
#define PREC_SHIFT      10
#define PREC_ADD        11
#define PREC_MUL        12
#define PREC_UNARY      13
#define PREC_POSTFIX    14

/* ==================================================================== */
/* Token → precedence mapping                                           */
/* ==================================================================== */

static i32 _infix_prec(tok_kind_t tok)
{
    switch (tok)
    {
    case TOK_ASSIGN:
    case TOK_PLUS_ASSIGN:
    case TOK_MINUS_ASSIGN:
    case TOK_STAR_ASSIGN:
    case TOK_SLASH_ASSIGN:
    case TOK_PERCENT_ASSIGN:
    case TOK_AMP_ASSIGN:
    case TOK_PIPE_ASSIGN:
    case TOK_CARET_ASSIGN:
    case TOK_SHL_ASSIGN:
    case TOK_SHR_ASSIGN:
        return PREC_ASSIGN;

    case TOK_QUESTION:
        return PREC_TERNARY;

    case TOK_OR:
        return PREC_OR;

    case TOK_AND:
        return PREC_AND;

    case TOK_PIPE:
        return PREC_BIT_OR;

    case TOK_CARET:
        return PREC_BIT_XOR;

    case TOK_AMP:
        return PREC_BIT_AND;

    case TOK_EQ:
    case TOK_NE:
        return PREC_EQUAL;

    case TOK_LT:
    case TOK_GT:
    case TOK_LE:
    case TOK_GE:
        return PREC_COMPARE;

    case TOK_SHL:
    case TOK_SHR:
        return PREC_SHIFT;

    case TOK_PLUS:
    case TOK_MINUS:
        return PREC_ADD;

    case TOK_STAR:
    case TOK_SLASH:
    case TOK_PERCENT:
        return PREC_MUL;

    case TOK_LPAREN:
    case TOK_LBRACKET:
    case TOK_DOT:
    case TOK_ARROW:
    case TOK_PLUSPLUS:
    case TOK_MINUSMINUS:
        return PREC_POSTFIX;

    default:
        return PREC_NONE;
    }
}

/* ==================================================================== */
/* Token → IC opcode mapping for binary operators                      */
/* ==================================================================== */

static u16 _binary_ic(tok_kind_t tok)
{
    switch (tok)
    {
    case TOK_PLUS:    return IC_ADD;
    case TOK_MINUS:   return IC_SUB;
    case TOK_STAR:    return IC_MUL;
    case TOK_SLASH:   return IC_DIV;
    case TOK_PERCENT: return IC_MOD;
    case TOK_SHL:     return IC_SHL;
    case TOK_SHR:     return IC_SHR;
    case TOK_AMP:     return IC_AND;
    case TOK_PIPE:    return IC_OR;
    case TOK_CARET:   return IC_XOR;
    case TOK_EQ:      return IC_EQ;
    case TOK_NE:      return IC_NE;
    case TOK_LT:      return IC_LT;
    case TOK_GT:      return IC_GT;
    case TOK_LE:      return IC_LE;
    case TOK_GE:      return IC_GE;
    default:          return IC_NOP1;
    }
}

/* ==================================================================== */
/* Assignment token → IC opcode mapping                                */
/* ==================================================================== */

static u16 _assign_ic(tok_kind_t tok)
{
    switch (tok)
    {
    case TOK_ASSIGN:         return IC_ASSIGN;
    case TOK_PLUS_ASSIGN:    return IC_ADD_EQU;
    case TOK_MINUS_ASSIGN:   return IC_SUB_EQU;
    case TOK_STAR_ASSIGN:    return IC_MUL_EQU;
    case TOK_SLASH_ASSIGN:   return IC_DIV_EQU;
    case TOK_PERCENT_ASSIGN: return IC_MOD_EQU;
    case TOK_AMP_ASSIGN:     return IC_AND_EQU;
    case TOK_PIPE_ASSIGN:    return IC_OR_EQU;
    case TOK_CARET_ASSIGN:   return IC_XOR_EQU;
    case TOK_SHL_ASSIGN:     return IC_SHL_EQU;
    case TOK_SHR_ASSIGN:     return IC_SHR_EQU;
    default:                 return IC_NOP1;
    }
}

static u16 _compound_bin_ic(tok_kind_t tok)
{
    switch (tok)
    {
    case TOK_PLUS_ASSIGN:    return IC_ADD;
    case TOK_MINUS_ASSIGN:   return IC_SUB;
    case TOK_STAR_ASSIGN:    return IC_MUL;
    case TOK_SLASH_ASSIGN:   return IC_DIV;
    case TOK_PERCENT_ASSIGN: return IC_MOD;
    case TOK_AMP_ASSIGN:     return IC_AND;
    case TOK_PIPE_ASSIGN:    return IC_OR;
    case TOK_CARET_ASSIGN:   return IC_XOR;
    case TOK_SHL_ASSIGN:     return IC_SHL;
    case TOK_SHR_ASSIGN:     return IC_SHR;
    default:                 return IC_NOP1;
    }
}

static bool _is_assign_op(tok_kind_t tok)
{
    return tok >= TOK_ASSIGN && tok <= TOK_SHR_ASSIGN;
}

static bool _needs_lvalue(compiler_ctx_t *cc)
{
    if (cc->lock_cnt > 0)
    {
        return cc->want_lvalue;
    }

    return _is_assign_op(cc->token) || cc->token == TOK_PLUSPLUS ||
           cc->token == TOK_MINUSMINUS || cc->want_lvalue;
}

static bool _is_type_keyword(tok_kind_t tok)
{
    return tok >= TOK_KW_VOID && tok <= TOK_KW_BOOL;
}

static bool _is_cmp_token(tok_kind_t tok)
{
    return tok == TOK_LT || tok == TOK_GT || tok == TOK_LE || tok == TOK_GE;
}

static bool _is_eq_token(tok_kind_t tok)
{
    return tok == TOK_EQ || tok == TOK_NE;
}

static bool _is_arith_token(tok_kind_t tok)
{
    return tok == TOK_PLUS || tok == TOK_MINUS || tok == TOK_STAR ||
           tok == TOK_SLASH || tok == TOK_PERCENT;
}

static bool _is_bit_token(tok_kind_t tok)
{
    return tok == TOK_AMP || tok == TOK_PIPE || tok == TOK_CARET;
}

static bool _is_numeric_class(hash_class_t *cls)
{
    return type_is_integer(cls) || type_is_float(cls);
}

static void _ic_insert_before(ic_node_t *pos, u16 ic_code, i64 ic_data,
                              hash_class_t *ic_class, u32 ic_line)
{
    ic_node_t *node = (ic_node_t *)calloc(1, sizeof(ic_node_t));

    if (!node)
    {
        return;
    }

    node->ic_code = ic_code;
    node->ic_data = ic_data;
    node->ic_class = ic_class;
    node->ic_line = ic_line;

    node->prev = pos->prev;
    node->next = pos;
    pos->prev->next = node;
    pos->prev = node;
}

/* Clone IC nodes from (start_excl->next) up to (cc->ic_head.prev) inclusive.
   Returns cloned chain as circular doubly-linked list via sentinel. */
static void _clone_ic_range(compiler_ctx_t *cc, ic_node_t *start_excl,
                            ic_node_t *sentinel)
{
    sentinel->next = sentinel;
    sentinel->prev = sentinel;
    for (ic_node_t *n = start_excl->next; n != &cc->ic_head; n = n->next)
    {
        ic_node_t *c = (ic_node_t *)calloc(1, sizeof(ic_node_t));
        if (!c)
        {
            break;
        }
        c->ic_code = n->ic_code;
        c->ic_data = n->ic_data;
        c->ic_class = n->ic_class;
        c->ic_flags = n->ic_flags;
        c->prev = sentinel->prev;
        c->next = sentinel;
        sentinel->prev->next = c;
        sentinel->prev = c;
    }
}

/* Splice a circular clone list (sentinel) into the IC chain at current end. */
static void _splice_clones(compiler_ctx_t *cc, ic_node_t *sentinel)
{
    if (sentinel->next == sentinel)
    {
        return;
    }
    ic_node_t *first = sentinel->next;
    ic_node_t *last = sentinel->prev;
    first->prev = cc->ic_head.prev;
    last->next = &cc->ic_head;
    cc->ic_head.prev->next = first;
    cc->ic_head.prev = last;
}

/* ==================================================================== */
/* Forward decl                                                        */
/* ==================================================================== */

static void _prs_unary_term(compiler_ctx_t *cc);
static void _prs_postfix(compiler_ctx_t *cc);
static void _prs_primary_and_prefix(compiler_ctx_t *cc);

/* ==================================================================== */
/* prs_expression -- Pratt-style with IC emission                       */
/* ==================================================================== */

void prs_expression(compiler_ctx_t *cc, i64 min_prec)
{
    _prs_unary_term(cc);

    for (;;)
    {
        tok_kind_t op = cc->token;
        i32 prec = _infix_prec(op);
        if (prec < (i32)min_prec || prec == PREC_NONE)
        {
            break;
        }

        /* Assignment -- right-associative */
        if (_is_assign_op(op))
        {
            u16 ic = _assign_ic(op);
            i64 assign_sz = cc->cur_deref_size;
            hash_class_t *lhs_class = cc->last_expr_class;
            cc->cur_deref_size = 0;

            /* Fast path: scalar local assignment / compound assignment.
               Avoids IC_LEA_LOCAL + IC_DUP + IC_ASSIGN so non-address-taken
               locals stay eligible for register pinning and direct stores. */
            ic_node_t *lhs_node = cc->ic_head.prev;
            bool is_scalar_local = (lhs_node != &cc->ic_head
                                    && lhs_node->ic_code == IC_LEA_LOCAL
                                    && lhs_node->ic_class == lhs_class
                                    && !(lhs_class && lhs_class->member_lst
                                         && lhs_class->ptr_stars_cnt == 0));

            if (is_scalar_local && op == TOK_ASSIGN)
            {
                i64 local_off = lhs_node->ic_data;
                hash_class_t *local_cls = lhs_node->ic_class;
                lhs_node->prev->next = &cc->ic_head;
                cc->ic_head.prev = lhs_node->prev;
                free(lhs_node);

                lex(cc);
                prs_expression(cc, PREC_ASSIGN);

                hash_class_t *rhs_class = cc->last_expr_class;
                if (rhs_class && lhs_class && !type_eq(rhs_class, lhs_class)
                    && _is_numeric_class(rhs_class) && _is_numeric_class(lhs_class))
                {
                    ic_add(cc, IC_TYPECAST, (i64)rhs_class->raw_type, lhs_class);
                }

                ic_add(cc, IC_STORE_LOCAL, local_off, local_cls);
                cc->last_expr_class = lhs_class;
                continue;
            }
            if (is_scalar_local && op != TOK_ASSIGN)
            {
                i64 local_off = lhs_node->ic_data;
                hash_class_t *local_cls = lhs_node->ic_class;
                lhs_node->ic_code = IC_LOAD_LOCAL;

                lex(cc);
                ic_add(cc, IC_DUP, 0, (0));
                prs_expression(cc, PREC_ASSIGN);

                hash_class_t *rhs_class = cc->last_expr_class;
                if (rhs_class && lhs_class && !type_eq(rhs_class, lhs_class)
                    && _is_numeric_class(rhs_class) && _is_numeric_class(lhs_class))
                {
                    ic_add(cc, IC_TYPECAST, (i64)rhs_class->raw_type, lhs_class);
                }

                ic_add(cc, _compound_bin_ic(op), 0, lhs_class);

                /* Preserve narrow compound wrap/sign-extension semantics */
                if (lhs_class && lhs_class->ptr_stars_cnt == 0
                    && lhs_class->raw_type != RT_F64
                    && lhs_class->raw_type != RT_F32
                    && lhs_class->size > 0 && lhs_class->size < 8)
                {
                    ic_add(cc, IC_TYPECAST, (i64)RT_I64, lhs_class);
                }

                ic_add(cc, IC_STORE_LOCAL, local_off, local_cls);
                cc->last_expr_class = lhs_class;
                continue;
            }

            lex(cc);
            ic_add(cc, IC_DUP, 0, (0));
            prs_expression(cc, PREC_ASSIGN);

            /* Implicit numeric conversion on assignment */
            hash_class_t *rhs_class = cc->last_expr_class;
            if (rhs_class && lhs_class && !type_eq(rhs_class, lhs_class)
                && _is_numeric_class(rhs_class) && _is_numeric_class(lhs_class))
            {
                ic_add(cc, IC_TYPECAST, (i64)rhs_class->raw_type, lhs_class);
            }

            ic_add(cc, ic, assign_sz, lhs_class);
            continue;
        }

        /* Ternary ?: */
        if (op == TOK_QUESTION)
        {
            lex(cc);
            /* emit JZ to else branch */
            ic_add(cc, IC_JZ, 0, (0));
            ic_node_t *jz = cc->ic_head.prev;

            prs_expression(cc, PREC_ASSIGN);
            hash_class_t *true_class = cc->last_expr_class;

            if (cc->token != TOK_COLON)
            {
                lang_error(cc, "expected ':' in ternary expression");
            }
            else
            {
                lex(cc);
            }

            /* emit JMP past else */
            ic_add(cc, IC_JMP, 0, (0));
            ic_node_t *jmp_end = cc->ic_head.prev;

            /* label for else */
            ic_add(cc, IC_LABEL, 0, (0));
            jz->ic_class = (hash_class_t *)(void *)cc->ic_head.prev;

            prs_expression(cc, PREC_ASSIGN);
            hash_class_t *false_class = cc->last_expr_class;

            /* Type promotion: unify true/false branch types
               (same pattern as binary ops via type_common) */
            if (true_class && false_class
                && !type_eq(true_class, false_class)
                && _is_numeric_class(true_class) && _is_numeric_class(false_class))
            {
                hash_class_t *common = type_common(true_class, false_class);
                if (common)
                {
                    if (!type_eq(true_class, common))
                    {
                        /* Insert typecast BEFORE the JMP at end of true branch */
                        _ic_insert_before(jmp_end, IC_TYPECAST,
                                          (i64)true_class->raw_type, common,
                                          jmp_end->ic_line);
                    }
                    if (!type_eq(false_class, common))
                    {
                        /* Append typecast after false branch (current position) */
                        ic_add(cc, IC_TYPECAST, (i64)false_class->raw_type, common);
                    }
                    cc->last_expr_class = common;
                }
            }

            /* label for end */
            ic_add(cc, IC_LABEL, 0, (0));
            jmp_end->ic_class = (hash_class_t *)(void *)cc->ic_head.prev;
            continue;
        }

        /* Short-circuit || */
        if (op == TOK_OR)
        {
            lex(cc);
            ic_add(cc, IC_DUP, 0, (0));
            ic_add(cc, IC_JNZ, 0, (0));
            ic_node_t *skip = cc->ic_head.prev;
            ic_add(cc, IC_POP, 0, (0));
            prs_expression(cc, PREC_OR + 1);
            ic_add(cc, IC_JMP, 0, (0));
            ic_node_t *jmp_done = cc->ic_head.prev;
            ic_add(cc, IC_LABEL, 0, (0));
            skip->ic_class = (hash_class_t *)(void *)cc->ic_head.prev;
            ic_add(cc, IC_POP, 0, (0));
            ic_add(cc, IC_LABEL, 0, (0));
            jmp_done->ic_class = (hash_class_t *)(void *)cc->ic_head.prev;
            continue;
        }

        /* Short-circuit && */
        if (op == TOK_AND)
        {
            lex(cc);
            ic_add(cc, IC_DUP, 0, (0));
            ic_add(cc, IC_JZ, 0, (0));
            ic_node_t *skip = cc->ic_head.prev;
            ic_add(cc, IC_POP, 0, (0));
            prs_expression(cc, PREC_AND + 1);
            ic_add(cc, IC_JMP, 0, (0));
            ic_node_t *jmp_done = cc->ic_head.prev;
            ic_add(cc, IC_LABEL, 0, (0));
            skip->ic_class = (hash_class_t *)(void *)cc->ic_head.prev;
            ic_add(cc, IC_POP, 0, (0));
            ic_add(cc, IC_LABEL, 0, (0));
            jmp_done->ic_class = (hash_class_t *)(void *)cc->ic_head.prev;
            continue;
        }

        /* Standard binary operator */
        hash_class_t *lhs_class = cc->last_expr_class;
        hash_class_t *rhs_class;
        hash_class_t *op_class;
        hash_class_t *result_class;
        lex(cc);
        u16 ic = _binary_ic(op);
        /* Left operand is already emitted. Push it, parse RHS at higher prec. */
        ic_add(cc, IC_DUP, 0, (0));
        ic_node_t *dup_node = cc->ic_head.prev;
        prs_expression(cc, (i64)(prec + 1));
        rhs_class = cc->last_expr_class;
        op_class = lhs_class;
        result_class = (op == TOK_SHL || op == TOK_SHR) ? lhs_class : rhs_class;

        if ((_is_arith_token(op) || _is_bit_token(op) || _is_cmp_token(op) || _is_eq_token(op)) &&
            _is_numeric_class(lhs_class) && _is_numeric_class(rhs_class))
        {
            hash_class_t *common = type_common(lhs_class, rhs_class);

            if (common)
            {
                if (!type_eq(lhs_class, common))
                {
                    i64 lhs_rt = lhs_class ? (i64)lhs_class->raw_type : 0;
                    _ic_insert_before(dup_node, IC_TYPECAST, lhs_rt, common,
                                      dup_node->ic_line);
                    lhs_class = common;
                }

                if (!type_eq(rhs_class, common))
                {
                    i64 rhs_rt = rhs_class ? (i64)rhs_class->raw_type : 0;
                    ic_add(cc, IC_TYPECAST, rhs_rt, common);
                    rhs_class = common;
                }

                op_class = common;
                result_class = common;
            }
        }

        /* Pointer arithmetic: scale RHS by element size for ptr +/- int.
           For ptr - ptr, divide result by element size instead. */
        bool ptr_ptr_sub = false;
        if ((op == TOK_PLUS || op == TOK_MINUS) && lhs_class
            && lhs_class->ptr_stars_cnt > 0)
        {
            if (op == TOK_MINUS && rhs_class && rhs_class->ptr_stars_cnt > 0)
            {
                ptr_ptr_sub = true;
            }
            else
            {
                i64 elem_sz = lhs_class->base_class ? lhs_class->base_class->size : 8;
                if (elem_sz > 1)
                {
                    ic_add(cc, IC_DUP, 0, (0));
                    ic_add(cc, IC_IMM_I64, elem_sz, (0));
                    ic_add(cc, IC_MUL, 0, (0));
                }
            }
        }

        if ((op == TOK_PLUS || op == TOK_MINUS) && lhs_class
            && lhs_class->ptr_stars_cnt > 0 && !ptr_ptr_sub)
        {
            result_class = lhs_class;
            op_class = lhs_class;
        }

        /* Chained comparison: a < b < c → (a < b) && (b < c) */
        if (_is_cmp_token(op) && _is_cmp_token(cc->token))
        {
            /* Allocate end label for short-circuit convergence */
            ic_node_t *lb_end = (ic_node_t *)calloc(1, sizeof(ic_node_t));
            lb_end->ic_code = IC_LABEL;

            /* Clone RHS IC nodes (the nodes that compute b) */
            ic_node_t clone_s;
            _clone_ic_range(cc, dup_node, &clone_s);

            /* Emit first comparison */
            ic_add(cc, ic, 0, lhs_class);

            /* Short-circuit &&: if false, skip to end */
            ic_add(cc, IC_DUP, 0, (0));
            ic_add(cc, IC_JZ, 0, (0));
            cc->ic_head.prev->ic_class = (hash_class_t *)(void *)lb_end;
            ic_add(cc, IC_POP, 0, (0));

            /* Re-emit b (splice cloned nodes) */
            _splice_clones(cc, &clone_s);

            /* Process remaining chained comparisons */
            while (_is_cmp_token(cc->token))
            {
                tok_kind_t op2 = cc->token;
                u16 ic2 = _binary_ic(op2);
                hash_class_t *mid_class = cc->last_expr_class;
                lex(cc);

                ic_add(cc, IC_DUP, 0, (0));
                ic_node_t *dup2 = cc->ic_head.prev;
                prs_expression(cc, (i64)(PREC_COMPARE + 1));

                if (_is_cmp_token(cc->token))
                {
                    /* Still more chaining */
                    ic_node_t clone2;
                    _clone_ic_range(cc, dup2, &clone2);

                    ic_add(cc, ic2, 0, mid_class);
                    ic_add(cc, IC_DUP, 0, (0));
                    ic_add(cc, IC_JZ, 0, (0));
                    cc->ic_head.prev->ic_class = (hash_class_t *)(void *)lb_end;
                    ic_add(cc, IC_POP, 0, (0));

                    _splice_clones(cc, &clone2);
                }
                else
                {
                    /* Last comparison in chain */
                    ic_add(cc, ic2, 0, mid_class);
                }
            }

            /* Normal path: skip the short-circuit cleanup POP */
            ic_add(cc, IC_JMP, 0, (0));
            ic_node_t *jmp_done = cc->ic_head.prev;

            /* Place lb_end -- short-circuit paths land here with DUP'd copy */
            lb_end->prev = cc->ic_head.prev;
            lb_end->next = &cc->ic_head;
            cc->ic_head.prev->next = lb_end;
            cc->ic_head.prev = lb_end;

            /* Pop the DUP'd short-circuit result into RAX */
            ic_add(cc, IC_POP, 0, (0));

            /* Done label: normal path skips here */
            ic_add(cc, IC_LABEL, 0, (0));
            jmp_done->ic_class = (hash_class_t *)(void *)cc->ic_head.prev;
            continue;
        }

        ic_add(cc, ic, 0, op_class);

        if (ptr_ptr_sub)
        {
            i64 elem_sz = lhs_class->base_class ? lhs_class->base_class->size : 8;
            if (elem_sz > 1)
            {
                ic_add(cc, IC_DUP, 0, (0));
                ic_add(cc, IC_IMM_I64, elem_sz, (0));
                ic_add(cc, IC_DIV, 0, (0));
            }
            result_class = type_from_name("i64");
        }

        if (_is_cmp_token(op) || _is_eq_token(op))
        {
            cc->last_expr_class = type_from_name("bool");
        }
        else
        {
            cc->last_expr_class = result_class;
        }
    }
}

/* Decaying a 1D array yields a pointer to its element type. */
static void _decay_struct_array(compiler_ctx_t *cc, hash_class_t *elem_cls)
{
    cc->cur_arr_dim.cnt = 0;
    if (elem_cls && elem_cls->ptr_stars_cnt == 0)
    {
        cc->last_expr_class = type_ptr_to(elem_cls);
    }
}

/* ==================================================================== */
/* _prs_postfix -- postfix operators: [] . -> () ++ --                  */
/*   Called after every primary term in _prs_unary_term so that         */
/*   postfix binds tighter than all prefix operators.                  */
/* ==================================================================== */

static void _prs_postfix(compiler_ctx_t *cc)
{
    for (;;)
    {
        switch (cc->token)
        {
        case TOK_PLUSPLUS:
        {
            i64 pp_sz = 0;
            ic_node_t *last = cc->ic_head.prev;
            if (last != &cc->ic_head
                && (last->ic_code == IC_LOAD_LOCAL || last->ic_code == IC_LEA_LOCAL)
                && last->ic_class == cc->last_expr_class
                && !(last->ic_class && last->ic_class->member_lst
                     && last->ic_class->ptr_stars_cnt == 0))
            {
                last->ic_code = IC_LOCAL__PP;
                cc->cur_deref_size = 0;
                lex(cc);
                continue;
            }
            /* Peephole: IC_DEREF → undo it, capture element size for
               size-aware inc (e.g. (*p)++ on u8* must inc byte) */
            if (last != &cc->ic_head && last->ic_code == IC_DEREF)
            {
                pp_sz = last->ic_data;
                last->prev->next = &cc->ic_head;
                cc->ic_head.prev = last->prev;
                free(last);
            }
            /* Peephole: IC_LOAD_LOCAL → IC_LEA_LOCAL so the increment
               operates on the variable's stack slot, not its value.
               Without this, *s++ corrupts memory instead of advancing
               the pointer s. */
            else if (last != &cc->ic_head && last->ic_code == IC_LOAD_LOCAL)
            {
                last->ic_code = IC_LEA_LOCAL;
                if (last->ic_class && last->ic_class->size > 0 && last->ic_class->size < 8)
                {
                    pp_sz = last->ic_class->size;
                }
            }
            else if (last != &cc->ic_head && last->ic_code == IC_LOAD_GLOBAL)
            {
                last->ic_code = IC_LEA_GLOBAL;
                if (last->ic_class && last->ic_class->size > 0 && last->ic_class->size < 8)
                {
                    pp_sz = last->ic_class->size;
                }
            }
            /* _needs_lvalue already emitted IC_LEA_LOCAL/IC_LEA_GLOBAL
               for variables when ++ was lookahead.  Capture narrow size
               directly from the IC node so we don't rely on cur_deref_size
               which may have been clobbered by intervening sub-expressions. */
            else if (last != &cc->ic_head && last->ic_code == IC_LEA_LOCAL
                     && last->ic_class && !last->ic_class->member_lst
                     && last->ic_class->size > 0 && last->ic_class->size < 8)
            {
                pp_sz = last->ic_class->size;
            }
            else if (last != &cc->ic_head && last->ic_code == IC_LEA_GLOBAL
                     && last->ic_class && !last->ic_class->member_lst
                     && last->ic_class->size > 0 && last->ic_class->size < 8)
            {
                pp_sz = last->ic_class->size;
            }
            /* Capture narrow scalar width (e.g. struct member m->u32_field++) */
            if (pp_sz == 0 && cc->last_expr_class
                && cc->last_expr_class->ptr_stars_cnt == 0
                && !cc->last_expr_class->member_lst
                && cc->last_expr_class->size > 0 && cc->last_expr_class->size < 8)
            {
                pp_sz = cc->last_expr_class->size;
            }
            /* Pointer type with stride > 1: encode as negative ic_data
               so codegen emits ADD qword instead of INC. */
            if (pp_sz == 0 && cc->last_expr_class
                && cc->last_expr_class->ptr_stars_cnt > 0
                && cc->last_expr_class->base_class
                && cc->last_expr_class->base_class->size > 1)
            {
                pp_sz = -(cc->last_expr_class->base_class->size);
            }
            lex(cc);
            ic_add(cc, IC__PP, pp_sz, cc->last_expr_class);
            continue;
        }

        case TOK_MINUSMINUS:
        {
            i64 mm_sz = 0;
            ic_node_t *last = cc->ic_head.prev;
            if (last != &cc->ic_head
                && (last->ic_code == IC_LOAD_LOCAL || last->ic_code == IC_LEA_LOCAL)
                && last->ic_class == cc->last_expr_class
                && !(last->ic_class && last->ic_class->member_lst
                     && last->ic_class->ptr_stars_cnt == 0))
            {
                last->ic_code = IC_LOCAL__MM;
                cc->cur_deref_size = 0;
                lex(cc);
                continue;
            }
            if (last != &cc->ic_head && last->ic_code == IC_DEREF)
            {
                mm_sz = last->ic_data;
                last->prev->next = &cc->ic_head;
                cc->ic_head.prev = last->prev;
                free(last);
            }
            else if (last != &cc->ic_head && last->ic_code == IC_LOAD_LOCAL)
            {
                last->ic_code = IC_LEA_LOCAL;
                if (last->ic_class && last->ic_class->size > 0 && last->ic_class->size < 8)
                {
                    mm_sz = last->ic_class->size;
                }
            }
            else if (last != &cc->ic_head && last->ic_code == IC_LOAD_GLOBAL)
            {
                last->ic_code = IC_LEA_GLOBAL;
                if (last->ic_class && last->ic_class->size > 0 && last->ic_class->size < 8)
                {
                    mm_sz = last->ic_class->size;
                }
            }
            else if (last != &cc->ic_head && last->ic_code == IC_LEA_LOCAL
                     && last->ic_class && !last->ic_class->member_lst
                     && last->ic_class->size > 0 && last->ic_class->size < 8)
            {
                mm_sz = last->ic_class->size;
            }
            else if (last != &cc->ic_head && last->ic_code == IC_LEA_GLOBAL
                     && last->ic_class && !last->ic_class->member_lst
                     && last->ic_class->size > 0 && last->ic_class->size < 8)
            {
                mm_sz = last->ic_class->size;
            }
            if (mm_sz == 0 && cc->last_expr_class
                && cc->last_expr_class->ptr_stars_cnt == 0
                && !cc->last_expr_class->member_lst
                && cc->last_expr_class->size > 0 && cc->last_expr_class->size < 8)
            {
                mm_sz = cc->last_expr_class->size;
            }
            if (mm_sz == 0 && cc->last_expr_class
                && cc->last_expr_class->ptr_stars_cnt > 0
                && cc->last_expr_class->base_class
                && cc->last_expr_class->base_class->size > 1)
            {
                mm_sz = -(cc->last_expr_class->base_class->size);
            }
            lex(cc);
            ic_add(cc, IC__MM, mm_sz, cc->last_expr_class);
            continue;
        }

        case TOK_LBRACKET:
        {
            /* Save array/pointer class BEFORE parsing index -- the index
               expression (e.g. a variable) will clobber last_expr_class */
            hash_class_t *arr_class = cc->last_expr_class;

            /* Check for multi-dim array indexing (or 1D pointer array) */
            bool is_multidim = (cc->cur_arr_dim.cnt >= 1
                                && cc->cur_arr_dim_idx < cc->cur_arr_dim.cnt);

            /* Determine element size from arr_class */
            i64 elem_sz = 8;
            if (is_multidim)
            {
                /* Compute stride: product of remaining dimensions * base elem size */
                i64 stride = cc->cur_arr_elem_sz;
                for (u32 d = cc->cur_arr_dim_idx + 1; d < cc->cur_arr_dim.cnt; d++)
                {
                    stride *= (i64)cc->cur_arr_dim.sizes[d];
                }
                elem_sz = stride;
            }
            else if (arr_class)
            {
                if (arr_class->ptr_stars_cnt > 0 && arr_class->base_class)
                {
                    elem_sz = arr_class->base_class->size;
                }
                else
                {
                    elem_sz = arr_class->size;
                }
            }
            if (elem_sz < 1)
            {
                elem_sz = 8;
            }

            lex(cc);
            ic_add(cc, IC_DUP, 0, (0));    /* push base address */
            {
                bool old_nbc = cc->no_bare_call;
                array_dim_t saved_dim = cc->cur_arr_dim;
                u32 saved_idx = cc->cur_arr_dim_idx;
                i64 saved_esz = cc->cur_arr_elem_sz;
                cc->no_bare_call = false;
                cc->cur_arr_dim.cnt = 0;
                cc->cur_arr_dim_idx = 0;
                prs_expression(cc, PREC_ASSIGN);
                cc->no_bare_call = old_nbc;
                cc->cur_arr_dim = saved_dim;
                cc->cur_arr_dim_idx = saved_idx;
                cc->cur_arr_elem_sz = saved_esz;
            }
            if (cc->token != TOK_RBRACKET)
            {
                lang_error(cc, "expected ']'");
            }
            else
            {
                lex(cc);
            }

            /* Scale index by element size: DUP index, load size, MUL, ADD */
            if (elem_sz != 1)
            {
                ic_add(cc, IC_DUP, 0, (0));
                ic_add(cc, IC_IMM_I64, elem_sz, (0));
                ic_add(cc, IC_MUL, 0, (0));
            }
            ic_add(cc, IC_ADD, 0, (0));

            /* Multi-dim: advance dimension index, decide whether to deref */
            if (is_multidim)
            {
                cc->cur_arr_dim_idx++;
                bool is_last = (cc->cur_arr_dim_idx >= cc->cur_arr_dim.cnt);
                if (is_last)
                {
                    cc->cur_arr_dim.cnt = 0;

                    /* Restore last_expr_class to the element type.
                       arr_class was saved before the index clobbered it. */
                    cc->last_expr_class = arr_class;

                    if (_needs_lvalue(cc))
                    {
                        cc->cur_deref_size = cc->cur_arr_elem_sz;
                    }
                    else
                    {
                        ic_add(cc, IC_DEREF, cc->cur_arr_elem_sz, cc->last_expr_class);
                        cc->cur_deref_size = 0;
                    }
                }
                else
                {
                    /* Non-last dimension: restore last_expr_class so the next
                       [] captures the correct element type, not the index
                       expression's type (e.g. i64 from a literal). */
                    cc->last_expr_class = arr_class;
                }
                continue;
            }

            /* Update last_expr_class to element type using SAVED class */
            if (arr_class && arr_class->ptr_stars_cnt > 0
                && arr_class->base_class)
            {
                cc->last_expr_class = arr_class->base_class;
            }
            else
            {
                cc->last_expr_class = arr_class;
            }

            /* Struct element -- leave as address for . access */
            if (cc->last_expr_class && cc->last_expr_class->member_lst
                && cc->last_expr_class->ptr_stars_cnt == 0)
            {
                /* address ready for member access */
            }
            else if (_needs_lvalue(cc))
            {
                cc->cur_deref_size = elem_sz;
            }
            else
            {
                ic_add(cc, IC_DEREF, elem_sz, cc->last_expr_class);
                cc->cur_deref_size = 0;
            }
            continue;
        }

        case TOK_DOT:
        {
            lex(cc);
            if (cc->token != TOK_IDENT)
            {
                lang_error(cc, "expected field name after '.'");
                continue;
            }
            /* C-style: DOT on a pointer is an error -- use -> instead */
            if (cc->last_expr_class && cc->last_expr_class->ptr_stars_cnt > 0)
            {
                lang_error(cc, "use '->' to access members through a pointer, not '.'");
                lex(cc);
                continue;
            }
            i64 fld_off = 0;
            hash_class_t *fld_cls = (0);
            i64 fld_sz = 8;
            member_lst_t *fld_m = (0);
            if (cc->last_expr_class && cc->last_expr_class->member_lst)
            {
                member_lst_t *m = cc->last_expr_class->member_lst;
                while (m)
                {
                    if (strcmp(m->str, cc->cur_str_buf) == 0)
                    {
                        fld_off = m->offset;
                        fld_cls = m->member_class;
                        fld_sz  = m->member_class ? m->member_class->size : 8;
                        fld_m   = m;
                        break;
                    }
                    m = m->next;
                }
                if (!fld_m)
                {
                    lang_error(cc, "no member '%s' in struct '%s'",
                               cc->cur_str_buf, cc->last_expr_class->str);
                }
            }
            ic_add(cc, IC_MEMBER, fld_off, fld_cls);
            lex(cc);
            cc->last_expr_class = fld_cls;
            if (fld_m && fld_m->dim.cnt > 0)
            {
                /* array field -- decay to pointer (leave address) */
                if (fld_m->dim.cnt > 1)
                {
                    cc->cur_arr_dim = fld_m->dim;
                    cc->cur_arr_dim_idx = 0;
                    cc->cur_arr_elem_sz = fld_cls ? fld_cls->size : 8;
                }
                else
                {
                    _decay_struct_array(cc, fld_cls);
                }
            }
            else if (fld_cls && fld_cls->member_lst && fld_cls->ptr_stars_cnt == 0)
            {
                /* nested struct -- leave as address */
            }
            else if (_needs_lvalue(cc))
            {
                cc->cur_deref_size = fld_sz;
            }
            else
            {
                ic_add(cc, IC_DEREF, fld_sz, fld_cls);
                cc->cur_deref_size = 0;
            }
            continue;
        }

        case TOK_ARROW:
        {
            lex(cc);
            if (cc->token != TOK_IDENT)
            {
                lang_error(cc, "expected field name after '->' ");
                continue;
            }
            /* Resolve struct class from pointer type */
            hash_class_t *sc = cc->last_expr_class;
            if (sc && sc->ptr_stars_cnt > 0 && sc->base_class)
            {
                sc = sc->base_class;
            }
            i64 fld_off = 0;
            hash_class_t *fld_cls = (0);
            i64 fld_sz = 8;
            member_lst_t *fld_m = (0);
            if (sc && sc->member_lst)
            {
                member_lst_t *m = sc->member_lst;
                while (m)
                {
                    if (strcmp(m->str, cc->cur_str_buf) == 0)
                    {
                        fld_off = m->offset;
                        fld_cls = m->member_class;
                        fld_sz  = m->member_class ? m->member_class->size : 8;
                        fld_m   = m;
                        break;
                    }
                    m = m->next;
                }
                if (!fld_m)
                {
                    lang_error(cc, "no member '%s' in struct '%s'",
                               cc->cur_str_buf, sc->str);
                }
            }
            ic_add(cc, IC_MEMBER, fld_off, fld_cls);
            lex(cc);
            cc->last_expr_class = fld_cls;
            if (fld_m && fld_m->dim.cnt > 0)
            {
                /* array field -- decay to pointer (leave address) */
                if (fld_m->dim.cnt > 1)
                {
                    cc->cur_arr_dim = fld_m->dim;
                    cc->cur_arr_dim_idx = 0;
                    cc->cur_arr_elem_sz = fld_cls ? fld_cls->size : 8;
                }
                else
                {
                    _decay_struct_array(cc, fld_cls);
                }
            }
            else if (fld_cls && fld_cls->member_lst && fld_cls->ptr_stars_cnt == 0)
            {
                /* nested struct via ptr -- leave as address */
            }
            else if (_needs_lvalue(cc))
            {
                cc->cur_deref_size = fld_sz;
            }
            else
            {
                ic_add(cc, IC_DEREF, fld_sz, fld_cls);
                cc->cur_deref_size = 0;
            }
            continue;
        }

        case TOK_LPAREN:
        {
            /* If hash_entry is a known function, use normal call path */
            hash_entry_t *he = cc->hash_entry;
            if (he && (he->type & HTT_FUN))
            {
                prs_fun_call(cc);
                continue;
            }
            /* Otherwise: indirect call through value in RAX (function pointer).
               If previous IC is IC_DEREF, remove it -- (*fp)(args) should
               call through fp's value, not deref the code address. */
            {
                ic_node_t *tail = cc->ic_head.prev;
                if (tail != &cc->ic_head && tail->ic_code == IC_DEREF)
                {
                    tail->prev->next = &cc->ic_head;
                    cc->ic_head.prev = tail->prev;
                }
            }
            ic_add(cc, IC_PUSH_ARG, 0, (0));  /* save fn addr */
            lex(cc);
            u32 argc = 0;
            while (cc->token != TOK_RPAREN && cc->token != TOK_EOF)
            {
                bool old_nbc = cc->no_bare_call;
                cc->no_bare_call = false;
                prs_expression(cc, 1);  /* PREC_ASSIGN */
                cc->no_bare_call = old_nbc;
                ic_add(cc, IC_PUSH_ARG, (i64)argc + 1, (0));
                argc++;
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
            if (cc->token == TOK_RPAREN)
            {
                lex(cc);
            }
            ic_add(cc, IC_CALL_INDIRECT, 0, (0));
            cc->ic_head.prev->ic_flags = argc;
            cc->last_expr_class = (0);
            continue;
        }

        default:
            return;
        }
    }
}

/* ==================================================================== */
/* prs_unary_term -- prefix + primary + postfix                         */
/*   Wraps _prs_primary_and_prefix with _prs_postfix so that postfix   */
/*   operators ([] . -> () ++ --) bind tighter than prefix (& ! - ~).  */
/* ==================================================================== */

static void _prs_unary_term(compiler_ctx_t *cc)
{
    _prs_primary_and_prefix(cc);
    _prs_postfix(cc);
}

/* ==================================================================== */
/* _prs_compound_literal -- (type){ .field = expr, ... }                */
/*   Allocates an anonymous stack local, parses brace init into it,     */
/*   and produces IC_LEA_LOCAL so the result is the struct address.      */
/* ==================================================================== */

static void _prs_compound_literal(compiler_ctx_t *cc, hash_class_t *type)
{
    static i64 clit_seq = 0;

    member_lst_t *local = (member_lst_t *)calloc(1, sizeof(member_lst_t));
    if (!local)
    {
        return;
    }

    char name[32];
    snprintf(name, sizeof(name), "__clit_%lld", (long long)clit_seq++);
    size_t nlen = strlen(name) + 1;
    local->str = (char *)malloc(nlen);
    if (local->str)
    {
        memcpy(local->str, name, nlen);
    }
    local->member_class = type;

    i64 var_size = type->size;
    if (var_size < 8)
    {
        var_size = 8;
    }
    var_size = (var_size + 7) & ~7;
    local->size = var_size;

    /* Compute stack offset -- must avoid both named locals and
       any space reserved via frame_min_offset (inline frames, etc.) */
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
    if (cc->frame_min_offset < min_off)
    {
        min_off = cc->frame_min_offset;
    }
    i64 offset = min_off - var_size;
    local->offset = offset;
    if (offset < cc->frame_min_offset)
    {
        cc->frame_min_offset = offset;
    }

    local->next = cc->local_vars;
    cc->local_vars = local;

    /* Auto-zero */
    for (i64 off = 0; off < var_size; off += 8)
    {
        ic_add(cc, IC_IMM_I64, 0, (0));
        ic_add(cc, IC_STORE_LOCAL, (i64)(local->offset + off), (0));
    }

    /* Consume '{' */
    lex(cc);

    if (cc->token == TOK_DOT)
    {
        /* Designated: { .field = expr, ... } */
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
            prs_expression(cc, 1);
            ic_add(cc, IC_STORE_LOCAL,
                   (i64)(local->offset + m->offset), m->member_class);
            if (cc->token == TOK_COMMA)
            {
                lex(cc);
            }
        }
    }
    else if (cc->token != TOK_RBRACE)
    {
        /* Positional: { expr, expr, ... } */
        member_lst_t *m = type->member_lst;
        while (m && cc->token != TOK_RBRACE && cc->token != TOK_EOF)
        {
            prs_expression(cc, 1);
            ic_add(cc, IC_STORE_LOCAL,
                   (i64)(local->offset + m->offset), m->member_class);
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
        lang_error(cc, "expected '}' in compound literal");
    }

    ic_add(cc, IC_LEA_LOCAL, (i64)local->offset, type);
    cc->last_expr_class = type;
}

/* ==================================================================== */
/* _parse_blob_intrinsic -- __blob("DE AD BE EF" ...) hex decoder       */
/* ==================================================================== */

static void _blob_skip_ws(compiler_ctx_t *cc)
{
    for (;;)
    {
        char c = *cc->pos;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
        {
            if (c == '\n')
            {
                cc->line_num++;
            }
            cc->pos++;
            continue;
        }
        if (c == '/' && cc->pos[1] == '/')
        {
            cc->pos += 2;
            while (*cc->pos && *cc->pos != '\n')
            {
                cc->pos++;
            }
            continue;
        }
        if (c == '/' && cc->pos[1] == '*')
        {
            cc->pos += 2;
            while (*cc->pos)
            {
                if (cc->pos[0] == '*' && cc->pos[1] == '/')
                {
                    cc->pos += 2;
                    break;
                }
                if (*cc->pos == '\n')
                {
                    cc->line_num++;
                }
                cc->pos++;
            }
            continue;
        }
        break;
    }
}

static int _blob_hex_val(char c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }
    return -1;
}

static void _parse_blob_intrinsic(compiler_ctx_t *cc)
{
    hash_class_t *u8_ptr = type_ptr_to(type_from_name("u8"));

    _blob_skip_ws(cc);
    if (*cc->pos != '(')
    {
        lang_error(cc, "expected '(' after __blob");
        lex(cc);
        cc->last_expr_class = u8_ptr;
        ic_add(cc, IC_IMM_I64, 0, (0));
        return;
    }
    cc->pos++;

    _blob_skip_ws(cc);
    if (*cc->pos != '"')
    {
        lang_error(cc, "expected string literal in __blob");
        if (*cc->pos == ')')
        {
            cc->pos++;
        }
        lex(cc);
        cc->last_expr_class = u8_ptr;
        ic_add(cc, IC_IMM_I64, 0, (0));
        return;
    }

    u32 cap = 64;
    u32 len = 0;
    u8 *buf = (u8 *)malloc(cap);
    if (!buf)
    {
        lang_error(cc, "out of memory in __blob");
        lex(cc);
        cc->last_expr_class = u8_ptr;
        ic_add(cc, IC_IMM_I64, 0, (0));
        return;
    }

    bool have_hi = false;
    u8 hi_nib = 0;
    bool err = false;

    while (*cc->pos == '"')
    {
        cc->pos++;
        while (*cc->pos && *cc->pos != '"')
        {
            char c = *cc->pos++;
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            {
                if (c == '\n')
                {
                    cc->line_num++;
                }
                continue;
            }
            int v = _blob_hex_val(c);
            if (v < 0)
            {
                lang_error(cc, "invalid hex character '%c' in __blob", c);
                err = true;
                while (*cc->pos && *cc->pos != '"')
                {
                    if (*cc->pos == '\n')
                    {
                        cc->line_num++;
                    }
                    cc->pos++;
                }
                break;
            }
            if (!have_hi)
            {
                hi_nib = (u8)v;
                have_hi = true;
            }
            else
            {
                u8 byte = (u8)((hi_nib << 4) | (u8)v);
                have_hi = false;
                if (len >= cap)
                {
                    u32 new_cap = cap * 2;
                    u8 *new_buf = (u8 *)realloc(buf, new_cap);
                    if (!new_buf)
                    {
                        lang_error(cc, "out of memory in __blob");
                        err = true;
                        break;
                    }
                    buf = new_buf;
                    cap = new_cap;
                }
                buf[len++] = byte;
            }
        }
        if (err)
        {
            if (*cc->pos == '"')
            {
                cc->pos++;
            }
            break;
        }
        if (*cc->pos != '"')
        {
            lang_error(cc, "unclosed string literal in __blob");
            err = true;
            break;
        }
        cc->pos++;
        _blob_skip_ws(cc);
    }

    if (!err && have_hi)
    {
        lang_error(cc, "odd number of hex digits in __blob");
        err = true;
    }

    _blob_skip_ws(cc);
    if (*cc->pos != ')')
    {
        if (!err)
        {
            lang_error(cc, "expected ')' after __blob");
            err = true;
        }
    }
    else
    {
        cc->pos++;
    }

    lex(cc);
    cc->last_expr_class = u8_ptr;
    if (err)
    {
        free(buf);
        ic_add(cc, IC_IMM_I64, 0, (0));
        return;
    }
    ic_add(cc, IC_IMM_I64, (i64)(u64)buf, (0));
}

/* Parse a scalar, struct, or ns::Type name plus trailing pointer stars. */
static bool _try_parse_type_expr(compiler_ctx_t *cc, hash_class_t **out_type)
{
    hash_class_t *t = (0);
    if (_is_type_keyword(cc->token))
    {
        t = type_from_name(cc->cur_str_buf);
        lex(cc);
    }
    else if (cc->token == TOK_IDENT)
    {
        hash_entry_t *he = (hash_entry_t *)_ns_find(cc, cc->cur_str_buf,
                                                     HTT_CLASS | HTT_INTERNAL_TYPE);
        if (he)
        {
            t = (hash_class_t *)he;
            lex(cc);
        }
        else
        {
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
                    snprintf(mangled, sizeof(mangled), "%s::%s",
                             ns_name, cc->cur_str_buf);
                    he = (hash_entry_t *)hash_find(mangled, cc->global_syms,
                                                   HTT_CLASS | HTT_INTERNAL_TYPE);
                    if (he)
                    {
                        t = (hash_class_t *)he;
                        lex(cc);
                    }
                }
            }
            cc->no_pmt--;
            if (!t)
            {
                cc->pos = save_pos;
                cc->line_num = save_line;
                cc->token = save_tok;
                cc->token_val = save_val;
                cc->hash_entry = save_he;
                memcpy(cc->cur_str_buf, save_buf, sizeof(cc->cur_str_buf));
                return false;
            }
        }
    }
    else
    {
        return false;
    }

    while (cc->token == TOK_STAR)
    {
        t = t ? type_ptr_to(t) : (0);
        lex(cc);
    }
    *out_type = t;
    return true;
}

/* ==================================================================== */
/* _prs_primary_and_prefix -- primary terms + prefix operators          */
/* ==================================================================== */

static void _prs_primary_and_prefix(compiler_ctx_t *cc)
{
    tok_kind_t tok = cc->token;

    switch (tok)
    {
    /* Integer literal */
    case TOK_INT_LIT:
        ic_add(cc, IC_IMM_I64, cc->token_val.int_val, (0));
        cc->last_expr_class = type_from_name("i64");
        lex(cc);
        return;

    /* Float literal (f64) */
    case TOK_FLOAT_LIT:
    {
        /* bitcast f64 → i64 for ic_data transmission */
        union { f64 f; i64 i; } u;
        u.f = cc->token_val.float_val;
        ic_add(cc, IC_IMM_F64, u.i, (0));
        cc->last_expr_class = type_from_name("f64");
        lex(cc);
        return;
    }

    /* Float literal (f32) */
    case TOK_FLOAT32_LIT:
        ic_add(cc, IC_IMM_F32, cc->token_val.int_val, (0));
        cc->last_expr_class = type_from_name("f32");
        lex(cc);
        return;

    /* String literal */
    case TOK_STR_LIT:
    {
        /* Duplicate the string so it persists past lexer advance */
        size_t len = strlen(cc->cur_str_buf) + 1;
        char *s = (char *)malloc(len);
        if (s)
        {
            memcpy(s, cc->cur_str_buf, len);
        }
        ic_add(cc, IC_STR_CONST, (i64)(uintptr_t)s, (0));
        cc->last_expr_class = type_ptr_to(type_from_name("u8"));
        lex(cc);
        return;
    }

    /* Char literal */
    case TOK_CHAR_LIT:
        ic_add(cc, IC_IMM_I64, cc->token_val.int_val, (0));
        cc->last_expr_class = type_from_name("u8");
        lex(cc);
        return;

    /* Boolean literals */
    case TOK_KW_TRUE:
        ic_add(cc, IC_IMM_I64, 1, (0));
        cc->last_expr_class = type_from_name("bool");
        lex(cc);
        return;

    case TOK_KW_FALSE:
        ic_add(cc, IC_IMM_I64, 0, (0));
        cc->last_expr_class = type_from_name("bool");
        lex(cc);
        return;

    /* Null */
    case TOK_KW_NULLPTR:
    case TOK_KW_NULL:
        ic_add(cc, IC_IMM_I64, 0, (0));
        cc->last_expr_class = type_ptr_to(type_from_name("void"));
        lex(cc);
        return;

    /* __blob("DE AD BE EF" ...) raw byte buffer intrinsic */
    case TOK_KW_BLOB:
        _parse_blob_intrinsic(cc);
        return;

    /* va_start -- produce pointer to first variadic arg in save area */
    case TOK_KW_VA_START:
    {
        lex(cc);  /* consume 'va_start' */
        if (!cc->cur_fun || !(cc->cur_fun->flags & Ff_DOT_DOT_DOT))
        {
            lang_error(cc, "va_start used outside variadic function");
            ic_add(cc, IC_IMM_I64, 0, (0));
            return;
        }
        /* Pack: low 32 = va_save_off, high 32 = arg_cnt */
        i64 packed = (i64)(u32)cc->cur_fun->va_save_off
                   | ((i64)(u32)cc->cur_fun->arg_cnt << 32);
        ic_add(cc, IC_VA_LIST_PTR, packed, (0));
        return;
    }

    /* va_arg(type) -- variadic argument access */
    case TOK_KW_VA_ARG:
    {
        lex(cc);  /* consume 'va_arg' */
        if (cc->token != TOK_LPAREN)
        {
            lang_error(cc, "expected '(' after va_arg");
            return;
        }
        lex(cc);  /* consume '(' */
        /* Resolve the type so last_expr_class is set correctly.
           All args are 8 bytes in the save area (TempleOS model),
           but the TYPE matters for implicit typecast-on-assign:
           without it, f64 v = va_arg(f64) would insert a spurious
           cvtsi2sd that destroys the raw f64 bit pattern. */
        hash_class_t *va_type = (0);
        if (!_try_parse_type_expr(cc, &va_type) || !va_type)
        {
            va_type = type_from_name("i64");
        }
        if (cc->token != TOK_RPAREN)
        {
            lang_error(cc, "expected ')' after va_arg type");
        }
        else
        {
            lex(cc);
        }
        if (!cc->cur_fun || !(cc->cur_fun->flags & Ff_DOT_DOT_DOT))
        {
            lang_error(cc, "va_arg used outside variadic function");
            ic_add(cc, IC_IMM_I64, 0, (0));
            return;
        }
        /* Pack offsets: low 32 = va_pos_off, high 32 = va_save_off */
        i64 packed = (i64)(u32)cc->cur_fun->va_pos_off
                   | ((i64)(u32)cc->cur_fun->va_save_off << 32);
        ic_add(cc, IC_VA_ARG, packed, va_type);
        cc->last_expr_class = va_type;
        return;
    }

    /* Identifier -- variable, function, constant */
    case TOK_IDENT:
    {
        cc->cur_arr_dim.cnt = 0;
        cc->cur_arr_dim_idx = 0;
        /* Check local variables FIRST -- they shadow globals */
        if (cc->local_vars)
        {
            member_lst_t *local = cc->local_vars;
            while (local)
            {
                if (strcmp(local->str, cc->cur_str_buf) == 0)
                {
                    lex(cc);
                    cc->last_expr_class = local->member_class;

                    /* Static local: use absolute address, not stack offset */
                    if ((local->flags & MLF_STATIC) && local->static_data)
                    {
                        if (_needs_lvalue(cc))
                        {
                            ic_add(cc, IC_IMM_I64, (i64)(uintptr_t)local->static_data,
                                   local->member_class);
                        }
                        else
                        {
                            ic_add(cc, IC_IMM_I64, (i64)(uintptr_t)local->static_data,
                                   local->member_class);
                            ic_add(cc, IC_DEREF, local->size, local->member_class);
                        }
                        return;
                    }

                    if (local->dim.cnt > 0)
                    {
                        /* Array -- always decay to pointer (LEA) */
                        ic_add(cc, IC_LEA_LOCAL, local->offset, local->member_class);
                        if (local->dim.cnt > 1)
                        {
                            cc->cur_arr_dim = local->dim;
                            cc->cur_arr_dim_idx = 0;
                            cc->cur_arr_elem_sz = local->member_class->size;
                        }
                        else if (local->member_class
                                 && local->member_class->ptr_stars_cnt > 0)
                        {
                            /* 1D array of pointers: route through multidim
                               machinery so subscript uses 8-byte pointer stride
                               instead of sizeof(*T) */
                            cc->cur_arr_dim.cnt = 1;
                            cc->cur_arr_dim.sizes[0] = local->dim.sizes[0];
                            cc->cur_arr_dim_idx = 0;
                            cc->cur_arr_elem_sz = local->member_class->size;
                        }
                        else
                        {
                            _decay_struct_array(cc, local->member_class);
                        }
                    }
                    else if (local->member_class && local->member_class->member_lst
                             && local->member_class->ptr_stars_cnt == 0)
                    {
                        if (local->flags & MLF_PARAM)
                        {
                            /* Struct param: slot holds pointer from caller (HolyC implicit ref) */
                            ic_add(cc, IC_LOAD_LOCAL, local->offset, local->member_class);
                        }
                        else
                        {
                            /* Local struct: data lives on stack, emit address */
                            ic_add(cc, IC_LEA_LOCAL, local->offset, local->member_class);
                        }
                    }
                    else if (_needs_lvalue(cc))
                    {
                        ic_add(cc, IC_LEA_LOCAL, local->offset, local->member_class);
                        if (!local->member_class || local->member_class->ptr_stars_cnt == 0)
                        {
                            cc->cur_deref_size = local->member_class
                                ? local->member_class->size : local->size;
                        }
                    }
                    else
                    {
                        ic_add(cc, IC_LOAD_LOCAL, local->offset, local->member_class);
                    }
                    return;
                }
                local = local->next;
            }
        }

        hash_entry_t *he = cc->hash_entry;
        if (!he)
        {
            /* Try lookup -- with namespace fallback */
            he = (hash_entry_t *)_ns_find(cc, cc->cur_str_buf, 0xFFFFFFFF);
        }

        if (!he)
        {
            /* Not found as bare name -- check for qualified name (ns::sym) */
            char ns_save[CUR_STR_BUF_SIZE];
            memcpy(ns_save, cc->cur_str_buf, sizeof(cc->cur_str_buf));
            char *peek = cc->pos;
            while (*peek == ' ' || *peek == '\t')
            {
                peek++;
            }
            if (!(peek[0] == ':' && peek[1] == ':'))
            {
                dbg_printf("UNDEF: '%s' ns='%s' using='%s' he_lex=%p line=%u\n",
                           ns_save, cc->current_namespace, cc->using_namespace,
                           cc->hash_entry, cc->line_num);
                lang_error(cc, "undefined symbol '%s'", ns_save);
                lex(cc);
                ic_add(cc, IC_IMM_I64, 0, (0));
                return;
            }
            lex(cc);
            if (cc->token == TOK_SCOPE)
            {
                lex(cc);  /* consume :: */
                if (cc->token != TOK_IDENT)
                {
                    lang_error(cc, "expected identifier after '::'");
                    ic_add(cc, IC_IMM_I64, 0, (0));
                    return;
                }
                char mangled[CUR_STR_BUF_SIZE];
                snprintf(mangled, sizeof(mangled), "%s::%s", ns_save, cc->cur_str_buf);
                he = (hash_entry_t *)hash_find(mangled, cc->global_syms, 0xFFFFFFFF);
                if (!he)
                {
                    lang_error(cc, "undefined symbol '%s'", mangled);
                    lex(cc);
                    ic_add(cc, IC_IMM_I64, 0, (0));
                    return;
                }
                lex(cc);  /* advance past second IDENT */
            }
            else
            {
                dbg_printf("UNDEF: '%s' ns='%s' using='%s' he_lex=%p line=%u\n",
                           ns_save, cc->current_namespace, cc->using_namespace,
                           cc->hash_entry, cc->line_num);
                lang_error(cc, "undefined symbol '%s'", ns_save);
                ic_add(cc, IC_IMM_I64, 0, (0));
                return;
            }
        }
        else
        {
            lex(cc);
        }

        /* Function */
        if (he->type & HTT_FUN)
        {
            hash_fun_t *fn = (hash_fun_t *)he;
            if (cc->token != TOK_LPAREN)
            {
                /* Bare call: check if ALL params have defaults */
                bool all_dft = true;
                member_lst_t *p = fn->member_lst;
                while (p)
                {
                    if (!(p->flags & MLF_DFT_AVAILABLE))
                    {
                        all_dft = false;
                        break;
                    }
                    p = p->next;
                }
                if (all_dft && !cc->no_bare_call && !(fn->flags & Ff_NO_SIG))
                {
                    /* Emit default args + call */
                    u32 argc = 0;
                    p = fn->member_lst;
                    while (p)
                    {
                        ic_add(cc, IC_IMM_I64, p->dft_val, (0));
                        ic_add(cc, IC_PUSH_ARG, (i64)argc, (0));
                        argc++;
                        p = p->next;
                    }
                    if (((cc->flags & CCF_LIVE) || (fn->flags & Cf_EXTERN)) && !(fn->flags & Ff_C_IMPORT))
                    {
                        ic_add(cc, IC_CALL_INDIRECT2, (i64)(u64)&fn->exe_addr,
                               fn->return_class);
                    }
                    else if (fn->exe_addr)
                    {
                        ic_add(cc,
                               (fn->flags & Ff_C_IMPORT) ? IC_CALL_C : IC_CALL,
                               (i64)(u64)fn->exe_addr,
                               fn->return_class);
                    }
                    else
                    {
                        ic_add(cc, IC_CALL_INDIRECT2, (i64)(u64)&fn->exe_addr,
                               fn->return_class);
                    }
                    cc->ic_head.prev->ic_flags = argc;
                    cc->last_call_void = (fn->return_class && fn->return_class->size == 0);
                    cc->last_expr_class = fn->return_class;
                }
                else
                {
                    /* Not all defaults available, or address-of '&fn' -- function pointer */
                    if ((fn->flags & Cf_EXTERN) && !(fn->flags & Ff_C_IMPORT))
                    {
                        /* Read the current entry point when this expression executes. */
                        ic_add(cc, IC_LEA_GLOBAL, (i64)(uintptr_t)&fn->exe_addr, (0));
                    }
                    else
                    {
                        ic_add(cc, IC_IMM_I64, (i64)(uintptr_t)fn->exe_addr, (0));
                    }
                    cc->last_expr_class = type_ptr_to(type_from_name("void"));
                }
            }
            else
            {
                cc->hash_entry = he;
            }
            return;
        }

        /* Global variable */
        if (he->type & HTT_GLBL_VAR)
        {
            hash_glbl_var_t *gv = (hash_glbl_var_t *)he;
            cc->last_expr_class = gv->var_class;
            if (gv->dim_cnt > 0)
            {
                /* Array -- always decay to pointer (LEA) */
                ic_add(cc, IC_LEA_GLOBAL, (i64)(uintptr_t)&gv->data_addr, gv->var_class);
                _decay_struct_array(cc, gv->var_class);
            }
            else if (gv->var_class && gv->var_class->member_lst
                     && gv->var_class->ptr_stars_cnt == 0)
            {
                /* Global struct: emit address so .member access works */
                ic_add(cc, IC_LEA_GLOBAL, (i64)(uintptr_t)&gv->data_addr, gv->var_class);
            }
            else if (_needs_lvalue(cc))
            {
                ic_add(cc, IC_LEA_GLOBAL, (i64)(uintptr_t)&gv->data_addr, gv->var_class);
                if (!gv->var_class || gv->var_class->ptr_stars_cnt == 0)
                {
                    cc->cur_deref_size = gv->var_class ? gv->var_class->size : 8;
                }
            }
            else if ((he->type & HTT_CONST_VAL) && gv->data_addr)
            {
                ic_add(cc, IC_IMM_I64, *((i64 *)gv->data_addr), gv->var_class);
            }
            else
            {
                ic_add(cc, IC_LOAD_GLOBAL, (i64)(uintptr_t)&gv->data_addr, gv->var_class);
            }
            return;
        }

        /* Define string constant */
        if (he->type & HTT_DEFINE_STR)
        {
            ic_add(cc, IC_STR_CONST, (i64)(uintptr_t)he->str, (0));
            cc->last_expr_class = type_ptr_to(type_from_name("u8"));
            return;
        }

        /* Class/type name -- could be a cast: (i32)expr handled in TOK_LPAREN */
        if (he->type & (HTT_CLASS | HTT_INTERNAL_TYPE))
        {
            /* Type as value = sizeof */
            hash_class_t *cls = (hash_class_t *)he;
            ic_add(cc, IC_IMM_I64, cls->size, (0));
            cc->last_expr_class = type_from_name("i64");
            return;
        }

        /* Fallthrough -- unknown symbol kind */
        ic_add(cc, IC_IMM_I64, 0, (0));
        return;
    }

    /* Parenthesized expression or cast */
    case TOK_LPAREN:
    {
        lex(cc);

        /* Check for cast / compound literal: (type)expr, (ns::Type *)expr */
        hash_class_t *cast_type = (0);
        if (_try_parse_type_expr(cc, &cast_type))
        {
            if (cc->token != TOK_RPAREN)
            {
                lang_error(cc, "expected ')' after cast type");
            }
            else
            {
                lex(cc);
            }
            /* Compound literal: (type){ ... } */
            if (cc->token == TOK_LBRACE && cast_type && cast_type->member_lst
                && cast_type->ptr_stars_cnt == 0)
            {
                _prs_compound_literal(cc, cast_type);
                return;
            }
            _prs_unary_term(cc);
            {
                i64 src_rt = 0;
                if (cc->last_expr_class)
                {
                    src_rt = (cc->last_expr_class->ptr_stars_cnt > 0)
                             ? (i64)RT_U64
                             : (i64)cc->last_expr_class->raw_type;
                }
                ic_add(cc, IC_TYPECAST, src_rt, cast_type);
            }
            cc->last_expr_class = cast_type;
            return;
        }

        /* Regular parenthesized expression */
        prs_expression(cc, PREC_ASSIGN);
        if (cc->token != TOK_RPAREN)
        {
            lang_error(cc, "expected ')'");
        }
        else
        {
            lex(cc);
        }
        return;
    }

    /* Unary minus */
    case TOK_MINUS:
        lex(cc);
        _prs_unary_term(cc);
        ic_add(cc, IC_NEG, 0, cc->last_expr_class);
        return;

    /* Bitwise NOT */
    case TOK_TILDE:
        lex(cc);
        _prs_unary_term(cc);
        ic_add(cc, IC_NOT, 0, (0));
        return;

    /* Logical NOT */
    case TOK_BANG:
        lex(cc);
        _prs_unary_term(cc);
        ic_add(cc, IC_LNOT, 0, (0));
        cc->last_expr_class = type_from_name("bool");
        return;

    /* Address-of -- parse inner expr as rvalue, then rewrite last IC
       to produce the address instead of the value. */
    case TOK_AMP:
    {
        bool old_nbc = cc->no_bare_call;
        lex(cc);
        cc->no_bare_call = true;
        _prs_unary_term(cc);
        cc->no_bare_call = old_nbc;

        ic_node_t *last = cc->ic_head.prev;
        if (last != &cc->ic_head)
        {
            if (last->ic_code == IC_DEREF)
            {
                /* Remove the deref -- leave computed address on stack */
                last->prev->next = &cc->ic_head;
                cc->ic_head.prev = last->prev;
                free(last);
            }
            else if (last->ic_code == IC_LOAD_LOCAL)
            {
                last->ic_code = IC_LEA_LOCAL;
            }
            else if (last->ic_code == IC_LOAD_GLOBAL)
            {
                last->ic_code = IC_LEA_GLOBAL;
            }
            else
            {
                ic_add(cc, IC_ADDR, 0, (0));
            }
        }

        if (cc->last_expr_class)
        {
            cc->last_expr_class = type_ptr_to(cc->last_expr_class);
        }
        cc->cur_deref_size = 0;
        return;
    }

    /* Dereference */
    case TOK_STAR:
    {
        i64 deref_sz = 8;
        bool old_lv = cc->want_lvalue;
        bool old_nbc = cc->no_bare_call;
        u32 old_lock = cc->lock_cnt;

        lex(cc);

        /* Parse the pointer operand as a normal value. The dereference itself
           determines whether the overall expression is an lvalue. Nested ops
           like p++ can still request lvalue explicitly via want_lvalue. */
        cc->want_lvalue = false;
        cc->no_bare_call = false;
        cc->lock_cnt++;
        _prs_unary_term(cc);
        cc->lock_cnt = old_lock;
        cc->no_bare_call = old_nbc;
        cc->want_lvalue = old_lv;

        if (cc->last_expr_class && cc->last_expr_class->ptr_stars_cnt > 0
            && cc->last_expr_class->base_class)
        {
            cc->last_expr_class = cc->last_expr_class->base_class;
            if (cc->last_expr_class->size > 0)
            {
                deref_sz = cc->last_expr_class->size;
            }
        }

        if (_needs_lvalue(cc))
        {
            cc->cur_deref_size = deref_sz;
        }
        else if (cc->last_expr_class && cc->last_expr_class->member_lst
                 && cc->last_expr_class->ptr_stars_cnt == 0)
        {
            /* Struct values flow as pointers in RAX (IC_ASSIGN / IC_SRET_COPY /
               member access all consume the struct address directly). */
            cc->cur_deref_size = 0;
        }
        else
        {
            ic_add(cc, IC_DEREF, deref_sz, cc->last_expr_class);
            cc->cur_deref_size = 0;
        }
        return;
    }

    /* Pre-increment */
    case TOK_PLUSPLUS:
    {
        lex(cc);
        bool old_lv = cc->want_lvalue;
        cc->want_lvalue = true;
        _prs_unary_term(cc);
        cc->want_lvalue = old_lv;
        ic_node_t *last = cc->ic_head.prev;
        if (last != &cc->ic_head && last->ic_code == IC_LEA_LOCAL
            && last->ic_class == cc->last_expr_class
            && !(last->ic_class && last->ic_class->member_lst
                 && last->ic_class->ptr_stars_cnt == 0))
        {
            last->ic_code = IC_LOCAL_PP_;
            cc->cur_deref_size = 0;
            return;
        }
        i64 pp_sz = cc->cur_deref_size;
        cc->cur_deref_size = 0;
        if (pp_sz == 0 && cc->last_expr_class
            && cc->last_expr_class->ptr_stars_cnt == 0
            && !cc->last_expr_class->member_lst
            && cc->last_expr_class->size > 0 && cc->last_expr_class->size < 8)
        {
            pp_sz = cc->last_expr_class->size;
        }
        if (pp_sz == 0 && cc->last_expr_class
            && cc->last_expr_class->ptr_stars_cnt > 0
            && cc->last_expr_class->base_class
            && cc->last_expr_class->base_class->size > 1)
        {
            pp_sz = -(cc->last_expr_class->base_class->size);
        }
        ic_add(cc, IC_PP_, pp_sz, cc->last_expr_class);
        return;
    }

    /* Pre-decrement */
    case TOK_MINUSMINUS:
    {
        lex(cc);
        bool old_lv = cc->want_lvalue;
        cc->want_lvalue = true;
        _prs_unary_term(cc);
        cc->want_lvalue = old_lv;
        ic_node_t *last = cc->ic_head.prev;
        if (last != &cc->ic_head && last->ic_code == IC_LEA_LOCAL
            && last->ic_class == cc->last_expr_class
            && !(last->ic_class && last->ic_class->member_lst
                 && last->ic_class->ptr_stars_cnt == 0))
        {
            last->ic_code = IC_LOCAL_MM_;
            cc->cur_deref_size = 0;
            return;
        }
        i64 mm_sz = cc->cur_deref_size;
        cc->cur_deref_size = 0;
        if (mm_sz == 0 && cc->last_expr_class
            && cc->last_expr_class->ptr_stars_cnt == 0
            && !cc->last_expr_class->member_lst
            && cc->last_expr_class->size > 0 && cc->last_expr_class->size < 8)
        {
            mm_sz = cc->last_expr_class->size;
        }
        if (mm_sz == 0 && cc->last_expr_class
            && cc->last_expr_class->ptr_stars_cnt > 0
            && cc->last_expr_class->base_class
            && cc->last_expr_class->base_class->size > 1)
        {
            mm_sz = -(cc->last_expr_class->base_class->size);
        }
        ic_add(cc, IC_MM_, mm_sz, cc->last_expr_class);
        return;
    }

    /* sizeof */
    case TOK_KW_SIZEOF:
    {
        lex(cc);
        bool has_paren = false;
        if (cc->token == TOK_LPAREN)
        {
            has_paren = true;
            lex(cc);
        }

        /* Check if it's a type (including ns::Type) */
        hash_class_t *sz_type = (0);
        if (_try_parse_type_expr(cc, &sz_type))
        {
            ic_add(cc, IC_IMM_I64, sz_type ? sz_type->size : 8, (0));
        }
        else if (cc->token == TOK_IDENT)
        {
            /* sizeof(variable) -- look up local/global, return its size */
            i64 sz = 8;
            member_lst_t *local = (0);
            if (cc->local_vars)
            {
                local = cc->local_vars;
                while (local)
                {
                    if (strcmp(local->str, cc->cur_str_buf) == 0)
                    {
                        break;
                    }
                    local = local->next;
                }
            }
            if (local)
            {
                sz = local->size;
                lex(cc);
            }
            else
            {
                hash_entry_t *var_he = (hash_entry_t *)_ns_find(cc, cc->cur_str_buf, 0xFFFFFFFF);
                if (var_he && (var_he->type & HTT_GLBL_VAR))
                {
                    hash_glbl_var_t *gv = (hash_glbl_var_t *)var_he;
                    sz = gv->var_class ? gv->var_class->size : 8;
                    if (gv->dim_cnt > 0)
                    {
                        sz *= gv->dim_cnt;
                    }
                    lex(cc);
                }
                else
                {
                    _prs_unary_term(cc);
                    sz = cc->last_expr_class ? cc->last_expr_class->size : 8;
                }
            }
            ic_add(cc, IC_IMM_I64, sz, (0));
        }
        else
        {
            /* sizeof expression (non-identifier) */
            _prs_unary_term(cc);
            i64 sz = cc->last_expr_class ? cc->last_expr_class->size : 8;
            ic_add(cc, IC_IMM_I64, sz, (0));
        }

        if (has_paren)
        {
            if (cc->token != TOK_RPAREN)
            {
                lang_error(cc, "expected ')' after sizeof");
            }
            else
            {
                lex(cc);
            }
        }
        cc->last_expr_class = type_from_name("i64");
        return;
    }

    default:
        lang_error(cc, "unexpected token in expression");
        lex(cc);
        ic_add(cc, IC_IMM_I64, 0, (0));
        return;
    }
}

/* ==================================================================== */
/* lex_expression_to_bin -- compile one expression to executable code    */
/* ==================================================================== */

void *lex_expression_to_bin(compiler_ctx_t *cc, i64 *out_size)
{
    ic_push(cc);
    ic_init(cc);
    bool saved_no_inline = cc->no_inline;
    cc->no_inline = true;
    prs_expression(cc, PREC_ASSIGN);
    cc->no_inline = saved_no_inline;
    ic_add(cc, IC_RETURN_VAL2, 0, cc->last_expr_class);
    ic_add(cc, IC_RET, 0, (0));

    if (cc->error_cnt > 0)
    {
        if (out_size)
        {
            *out_size = 0;
        }
        ic_pop(cc);
        return (0);
    }

    /* Reject local variable VALUE loads -- lex_expression_to_bin generates
       a standalone function with no stack frame, so IC_LOAD_LOCAL would
       read garbage from the wrong RBP.
       NOTE: IC_LEA_LOCAL is NOT rejected here because sret caller-side
       legitimately emits it for temp buffer allocation (the address is
       computed within the generated function's own frame). */
    for (ic_node_t *n = cc->ic_head.next; n != &cc->ic_head; n = n->next)
    {
        if (n->ic_code == IC_LOAD_LOCAL)
        {
            dbg_serial("EXPR_TO_BIN: rejected IC_LOAD_LOCAL (local var in const expr)\r\n");
            lang_error(cc, "expression must be a compile-time constant"
                       " (cannot use local variable)");
            if (out_size)
            {
                *out_size = 0;
            }
            ic_pop(cc);
            return (0);
        }
    }

    bool saved = cc->no_stmt_record;
    cc->no_stmt_record = true;
    void *code = coc_compile(cc, out_size, (0), (0));
    cc->no_stmt_record = saved;
    ic_pop(cc);
    return code;
}
