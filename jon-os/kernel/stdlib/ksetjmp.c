/*************************************************************************************//*
/
/ JON-STR 12-03-2026
/  - k_setjmp / k_longjmp -- callee-saved register context save and restore
/
*//*************************************************************************************/

#include "stdlib/ksetjmp.h"

/*
 * k_setjmp -- save callee-saved registers, rsp, return address.
 * Returns 0 on direct call; k_longjmp returns here with non-zero val.
 *
 * x86_64 SysV ABI callee-saved: rbx, rbp, r12-r15.
 * We also save rsp (adjusted past our return address) and rip (return addr).
 * No SSE state -- kernel is compiled with -mno-sse.
 */
__attribute__((naked)) int k_setjmp(jmp_buf_t *buf)
{
    __asm__ volatile(
        "mov qword ptr [rdi], rbx\n"
        "mov qword ptr [rdi + 8], rbp\n"
        "mov qword ptr [rdi + 16], r12\n"
        "mov qword ptr [rdi + 24], r13\n"
        "mov qword ptr [rdi + 32], r14\n"
        "mov qword ptr [rdi + 40], r15\n"
        "lea rax, [rsp + 8]\n"         /* rsp value AFTER we return */
        "mov qword ptr [rdi + 48], rax\n"
        "mov rax, qword ptr [rsp]\n"   /* return address */
        "mov qword ptr [rdi + 56], rax\n"
        "xor eax, eax\n"               /* return 0 */
        "ret\n"
        ::: "memory"
    );
}

/*
 * k_longjmp -- restore state saved by k_setjmp, resume there with val.
 * If val == 0, it becomes 1 (setjmp must never appear to return 0 twice).
 */
__attribute__((naked)) void k_longjmp(jmp_buf_t *buf, int val)
{
    __asm__ volatile(
        "mov eax, esi\n"               /* val -> return value */
        "test eax, eax\n"
        "jnz 1f\n"
        "inc eax\n"                    /* val==0 -> 1 */
        "1:\n"
        "mov rbx, qword ptr [rdi]\n"
        "mov rbp, qword ptr [rdi + 8]\n"
        "mov r12, qword ptr [rdi + 16]\n"
        "mov r13, qword ptr [rdi + 24]\n"
        "mov r14, qword ptr [rdi + 32]\n"
        "mov r15, qword ptr [rdi + 40]\n"
        "mov rsp, qword ptr [rdi + 48]\n" /* restore stack pointer */
        "jmp qword ptr [rdi + 56]\n"      /* jump to saved return address */
        ::: "memory"
    );
}
