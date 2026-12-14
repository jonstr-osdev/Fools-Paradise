#ifndef KSETJMP_H
#define KSETJMP_H

#include <stdint.h>

typedef struct {
    uint64_t rbx;
    uint64_t rbp;
    uint64_t r12;
    uint64_t r13;
    uint64_t r14;
    uint64_t r15;
    uint64_t rsp;
    uint64_t rip;
} jmp_buf_t;

/* returns 0 on direct call, non-zero when returned via k_longjmp */
int  k_setjmp(jmp_buf_t *buf) __attribute__((returns_twice));

/* jumps back to k_setjmp site; val must be non-zero */
void k_longjmp(jmp_buf_t *buf, int val) __attribute__((noreturn));

#endif
