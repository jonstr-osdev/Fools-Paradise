/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - CPU instruction wrappers + common macros
/  - Inline asm helpers so every file doesn't roll its own
/
*//*************************************************************************************/

#ifndef ASM_H
#define ASM_H

#include <stdint.h>

/* ---- CPU instructions ---- */

static inline void cpu_cli(void) { __asm__ volatile("cli" ::: "memory"); }
static inline void cpu_sti(void) { __asm__ volatile("sti" ::: "memory"); }
static inline void cpu_hlt(void) { __asm__ volatile("hlt"); }

static inline uint64_t cpu_save_cli(void)
{
    uint64_t f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory");
    return f;
}

static inline void cpu_restore_flags(uint64_t f)
{
    if (f & 0x200)
    {
        __asm__ volatile("sti" ::: "memory");
    }
    else
    {
        __asm__ volatile("" ::: "memory");
    }
}

static inline uint64_t cpu_rdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void cpu_wrmsr(uint32_t msr, uint64_t val)
{
    uint32_t lo = (uint32_t)val;
    uint32_t hi = (uint32_t)(val >> 32);
    __asm__ volatile("wrmsr" :: "c"(msr), "a"(lo), "d"(hi));
}

static inline void cpu_wbinvd(void)
{
    __asm__ volatile("wbinvd" ::: "memory");
}

static inline void cpu_sfence(void)
{
    __asm__ volatile("sfence" ::: "memory");
}

static inline uint64_t cpu_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t cpu_read_cr0(void)
{
    uint64_t val;
    __asm__ volatile("mov %0, cr0" : "=r"(val));
    return val;
}

static inline void cpu_write_cr0(uint64_t val)
{
    __asm__ volatile("mov cr0, %0" :: "r"(val) : "memory");
}

/* ---- alignment helpers ---- */

#define PAGE_ALIGN_UP(addr) (((addr) + 0xFFFULL) & ~0xFFFULL)

/* ---- NULL ---- */

#ifndef NULL
#define NULL ((void *)0)
#endif

#endif /* ASM_H */
