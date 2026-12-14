/*************************************************************************************//*
/
/ JON-STR 03-22-2026
/  - Test helpers for MOSL compiler negative testing
/  - Provides test_compile_fails() callable from MOSL via c::test_compile_fails()
/
*//*************************************************************************************/

#include "lang/lang.h"
#include "include/export.h"

i64 test_compile_fails(char *source)
{
    compiler_ctx_t *cc = compiler_ctx_new(source, 0, "error_test");
    if (!cc)
    {
        return -1;
    }

    cc->abort_on_error = false;

    /* Isolate: create child hash table so inner compilation doesn't
       pollute the caller's symbol table with stale declarations. */
    hash_table_t *parent_ht = cc->global_syms;
    hash_table_t *child_ht = hash_table_new(256, parent_ht);
    if (child_ht)
    {
        cc->global_syms = child_ht;
    }

    /* Custom JIT loop: compile without executing, count total errors. */
    lex(cc);
    cc->total_error_cnt += cc->error_cnt;
    cc->error_cnt = 0;

    while (cc->token != TOK_EOF)
    {
        if (cc->token == TOK_SEMICOLON)
        {
            lex(cc);
            cc->total_error_cnt += cc->error_cnt;
            cc->error_cnt = 0;
            continue;
        }

        cc->error_cnt = 0;
        i64 code_size = 0;
        lex_stmt_to_bin(cc, &code_size);
        cc->total_error_cnt += cc->error_cnt;
        cc->error_cnt = 0;
    }

    i64 total_errs = (i64)cc->total_error_cnt;

    /* Restore parent ht before del so we don't free parent entries */
    cc->global_syms = parent_ht;
    if (child_ht)
    {
        hash_table_del(child_ht);
    }

    compiler_ctx_del(cc);

    return total_errs;
}

MOSL_EXPORT_SIG(test_compile_fails, "(str source) -> i64");

/* ---- RSP alignment check ---- */

__attribute__((naked))
u64 test_get_rsp(void)
{
    __asm__ volatile(
        "lea rax, [rsp+8]\n\t"
        "ret"
    );
}

MOSL_EXPORT_SIG(test_get_rsp, "() -> u64");

/* ---- Stack sentinel ---- */

#define SENTINEL_MAGIC 0xDEADBEEFCAFEBABEULL

void test_sentinel_set(u64 *addr)
{
    *addr = SENTINEL_MAGIC;
}

i64 test_sentinel_check(u64 *addr)
{
    return (*addr == SENTINEL_MAGIC) ? 1 : 0;
}

MOSL_EXPORT_SIG(test_sentinel_set, "(u64* addr)");
MOSL_EXPORT_SIG(test_sentinel_check, "(u64* addr) -> i64");

/* ---- Heap validation callable from MOSL ---- */

#include "stdlib/stdlib.h"
#include "task/task.h"

i64 test_heap_check(const char *tag)
{
    return (i64)heap_validate(task_get_heap(task_current()), tag);
}

MOSL_EXPORT_SIG(test_heap_check, "(str tag) -> i64");

/* ---- Many-args C call tests (7, 8, 9, 10 integer args) ---- */

i64 test_sum7(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g)
{
    return a + b + c + d + e + f + g;
}

i64 test_sum8(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g, i64 h)
{
    return a + b + c + d + e + f + g + h;
}

i64 test_sum9(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g, i64 h, i64 i)
{
    return a + b + c + d + e + f + g + h + i;
}

i64 test_sum10(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g, i64 h, i64 i, i64 j)
{
    return a + b + c + d + e + f + g + h + i + j;
}

i64 test_identity7(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g)
{
    return g;
}

i64 test_identity8(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g, i64 h)
{
    return h;
}

void test_write_via_arg7(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 *out)
{
    *out = a + b + c + d + e + f;
}

MOSL_EXPORT_SIG(test_sum7, "(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g) -> i64");
MOSL_EXPORT_SIG(test_sum8, "(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g, i64 h) -> i64");
MOSL_EXPORT_SIG(test_sum9, "(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g, i64 h, i64 i) -> i64");
MOSL_EXPORT_SIG(test_sum10, "(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g, i64 h, i64 i, i64 j) -> i64");
MOSL_EXPORT_SIG(test_identity7, "(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g) -> i64");
MOSL_EXPORT_SIG(test_identity8, "(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g, i64 h) -> i64");
MOSL_EXPORT_SIG(test_write_via_arg7, "(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64* out)");
