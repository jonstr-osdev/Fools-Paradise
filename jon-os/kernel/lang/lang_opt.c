/*************************************************************************************//*
/
/ JON-STR 2026
/  - IC peephole optimizer
/  - Runs on the doubly-linked IC list before x86_64 codegen
/  - Patterns: constant fold, identity ops, push-pop cancel, strength reduce,
/    double unary cancel
/
*//*************************************************************************************/

#include "lang/lang.h"
#include "stdlib/stdlib.h"

/* ---- node removal ---- */

static void _remove(ic_node_t *n)
{
    n->prev->next = n->next;
    n->next->prev = n->prev;
    free(n);
}

/* ---- helpers ---- */

static int _is_unsigned(u8 rt)
{
    return rt == RT_U8 || rt == RT_U16 || rt == RT_U32 || rt == RT_U64;
}

static int _is_arith_binop(u16 op)
{
    switch (op)
    {
        case IC_ADD: case IC_SUB: case IC_MUL: case IC_DIV: case IC_MOD:
        case IC_SHL: case IC_SHR: case IC_AND: case IC_OR: case IC_XOR:
            return 1;
        default:
            return 0;
    }
}

static int _is_f64(ic_node_t *n)
{
    return n->ic_class
        && (n->ic_class->raw_type == RT_F64 || n->ic_class->raw_type == RT_F32);
}

static int _log2_exact(i64 val)
{
    if (val <= 0)
    {
        return -1;
    }
    u64 uv = (u64)val;
    if (uv & (uv - 1))
    {
        return -1;
    }
    int e = 0;
    while (uv >>= 1)
    {
        e++;
    }
    return e;
}

/* ==================================================================== */
/*  Pass 1: Constant fold binary arithmetic                              */
/*  IC_IMM_I64(a) -> IC_DUP -> IC_IMM_I64(b) -> binop                   */
/*  =>  IC_IMM_I64(result)                                               */
/* ==================================================================== */

static int _pass_const_fold(ic_node_t *head)
{
    int changed = 0;
    ic_node_t *n = head->next;

    while (n != head)
    {
        if (n->ic_code != IC_IMM_I64)
        {
            n = n->next;
            continue;
        }

        ic_node_t *d  = n->next;
        ic_node_t *i2 = (d != head) ? d->next : (0);
        ic_node_t *op = (i2 && i2 != head) ? i2->next : (0);

        if (!d || d == head || d->ic_code != IC_DUP ||
            !i2 || i2 == head || i2->ic_code != IC_IMM_I64 ||
            !op || op == head || !_is_arith_binop(op->ic_code) || _is_f64(op))
        {
            n = n->next;
            continue;
        }

        i64 a = n->ic_data;
        i64 b = i2->ic_data;
        i64 result = 0;
        int ok = 1;

        switch (op->ic_code)
        {
            case IC_ADD: result = a + b; break;
            case IC_SUB: result = a - b; break;
            case IC_MUL: result = a * b; break;
            case IC_DIV:
                if (b == 0) { ok = 0; }
                else if (op->ic_class && _is_unsigned(op->ic_class->raw_type))
                {
                    result = (i64)((u64)a / (u64)b);
                }
                else if (b == -1 && a == INT64_MIN) { ok = 0; }
                else { result = a / b; }
                break;
            case IC_MOD:
                if (b == 0) { ok = 0; }
                else if (op->ic_class && _is_unsigned(op->ic_class->raw_type))
                {
                    result = (i64)((u64)a % (u64)b);
                }
                else if (b == -1 && a == INT64_MIN) { ok = 0; }
                else { result = a % b; }
                break;
            case IC_AND: result = a & b; break;
            case IC_OR:  result = a | b; break;
            case IC_XOR: result = a ^ b; break;
            case IC_SHL:
                if (b < 0 || b > 63) { ok = 0; }
                else { result = a << b; }
                break;
            case IC_SHR:
                if (b < 0 || b > 63) { ok = 0; }
                else if (op->ic_class && _is_unsigned(op->ic_class->raw_type))
                {
                    result = (i64)((u64)a >> b);
                }
                else { result = a >> b; }
                break;
            default: ok = 0; break;
        }

        if (!ok)
        {
            n = n->next;
            continue;
        }

        n->ic_data = result;
        _remove(d);
        _remove(i2);
        _remove(op);
        changed = 1;
        /* re-examine n for cascading folds */
    }

    return changed;
}

/* ==================================================================== */
/*  Pass 2: Identity operations                                          */
/*  add 0, sub 0, shl 0, shr 0, or 0, xor 0 -> remove DUP+IMM+OP       */
/*  mul 1 -> remove DUP+IMM+OP                                          */
/*  mul 0, and 0 -> keep IMM(0), remove DUP+OP                          */
/* ==================================================================== */

static int _pass_identity(ic_node_t *head)
{
    int changed = 0;
    ic_node_t *n = head->next;

    while (n != head)
    {
        if (n->ic_code != IC_DUP)
        {
            n = n->next;
            continue;
        }

        ic_node_t *imm = n->next;
        ic_node_t *op  = (imm && imm != head) ? imm->next : (0);

        if (!imm || imm == head || imm->ic_code != IC_IMM_I64 ||
            !op || op == head || _is_f64(op))
        {
            n = n->next;
            continue;
        }

        i64 val = imm->ic_data;
        int remove_all = 0;
        int zero_fold  = 0;

        if (val == 0 && (op->ic_code == IC_ADD || op->ic_code == IC_SUB ||
                         op->ic_code == IC_SHL || op->ic_code == IC_SHR ||
                         op->ic_code == IC_OR  || op->ic_code == IC_XOR))
        {
            remove_all = 1;
        }
        else if (val == 1 && op->ic_code == IC_MUL)
        {
            remove_all = 1;
        }
        else if (val == 0 && (op->ic_code == IC_MUL || op->ic_code == IC_AND))
        {
            zero_fold = 1;
        }

        if (remove_all)
        {
            ic_node_t *after = op->next;
            _remove(n);
            _remove(imm);
            _remove(op);
            changed = 1;
            n = after;
            continue;
        }

        if (zero_fold)
        {
            ic_node_t *after = op->next;
            _remove(n);
            _remove(op);
            changed = 1;
            n = after;
            continue;
        }

        n = n->next;
    }

    return changed;
}

/* ==================================================================== */
/*  Pass 3: Push-pop cancellation                                        */
/*  IC_DUP -> IC_POP  =>  remove both                                   */
/* ==================================================================== */

static int _pass_dup_pop(ic_node_t *head)
{
    int changed = 0;
    ic_node_t *n = head->next;

    while (n != head)
    {
        if (n->ic_code == IC_DUP && n->next != head && n->next->ic_code == IC_POP)
        {
            ic_node_t *after = n->next->next;
            _remove(n->next);
            _remove(n);
            changed = 1;
            n = after;
            continue;
        }
        n = n->next;
    }

    return changed;
}

/* ==================================================================== */
/*  Pass 4: Strength reduction (power-of-2 multiply -> shift)            */
/*  IC_DUP -> IC_IMM_I64(2^k) -> IC_MUL  =>  ...IC_IMM_I64(k) IC_SHL   */
/* ==================================================================== */

static int _pass_strength_reduce(ic_node_t *head)
{
    int changed = 0;
    ic_node_t *n = head->next;

    while (n != head)
    {
        if (n->ic_code != IC_DUP)
        {
            n = n->next;
            continue;
        }

        ic_node_t *imm = n->next;
        ic_node_t *op  = (imm && imm != head) ? imm->next : (0);

        if (!imm || imm == head || imm->ic_code != IC_IMM_I64 ||
            !op || op == head || op->ic_code != IC_MUL || _is_f64(op))
        {
            n = n->next;
            continue;
        }

        int shift = _log2_exact(imm->ic_data);
        if (shift > 0)
        {
            imm->ic_data = (i64)shift;
            op->ic_code = IC_SHL;
            changed = 1;
        }

        n = n->next;
    }

    return changed;
}

/* ==================================================================== */
/*  Pass 5: Double unary cancellation                                    */
/*  IC_NEG -> IC_NEG  =>  remove both                                   */
/*  IC_NOT -> IC_NOT  =>  remove both                                   */
/* ==================================================================== */

static int _pass_double_unary(ic_node_t *head)
{
    int changed = 0;
    ic_node_t *n = head->next;

    while (n != head)
    {
        if ((n->ic_code == IC_NEG || n->ic_code == IC_NOT) &&
            n->next != head && n->next->ic_code == n->ic_code)
        {
            ic_node_t *after = n->next->next;
            _remove(n->next);
            _remove(n);
            changed = 1;
            n = after;
            continue;
        }
        n = n->next;
    }

    return changed;
}

/* ==================================================================== */
/*  Pass 6: Chained IC_MEMBER collapse & zero-offset elimination        */
/*  IC_MEMBER(o1) -> IC_MEMBER(o2)  =>  IC_MEMBER(o1 + o2)              */
/*  IC_LEA_LOCAL(o1) -> IC_MEMBER(o2)  =>  IC_LEA_LOCAL(o1 + o2)        */
/*  IC_MEMBER(0)  =>  remove                                            */
/* ==================================================================== */

static int _pass_member_fold(ic_node_t *head)
{
    int changed = 0;
    ic_node_t *n = head->next;

    while (n != head)
    {
        if (n->ic_code == IC_MEMBER && n->ic_data == 0)
        {
            ic_node_t *after = n->next;
            _remove(n);
            changed = 1;
            n = after;
            continue;
        }
        if (n->ic_code == IC_MEMBER && n->next != head && n->next->ic_code == IC_MEMBER)
        {
            ic_node_t *m2 = n->next;
            n->ic_data += m2->ic_data;
            n->ic_class = m2->ic_class;
            _remove(m2);
            changed = 1;
            continue;
        }
        if (n->ic_code == IC_LEA_LOCAL && n->next != head && n->next->ic_code == IC_MEMBER)
        {
            ic_node_t *m = n->next;
            n->ic_data += m->ic_data;
            n->ic_class = m->ic_class;
            _remove(m);
            changed = 1;
            continue;
        }
        n = n->next;
    }

    return changed;
}

/* ==================================================================== */
/*  ic_peephole -- run all passes to fixpoint                            */
/* ==================================================================== */

void ic_peephole(compiler_ctx_t *cc)
{
    int changed;
    do
    {
        changed = 0;
        changed |= _pass_const_fold(&cc->ic_head);
        changed |= _pass_identity(&cc->ic_head);
        changed |= _pass_dup_pop(&cc->ic_head);
        changed |= _pass_strength_reduce(&cc->ic_head);
        changed |= _pass_double_unary(&cc->ic_head);
        changed |= _pass_member_fold(&cc->ic_head);
    } while (changed);
}
