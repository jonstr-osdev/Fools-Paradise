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

static inline uint64_t cpu_read_cr4(void)
{
    uint64_t val;
    __asm__ volatile("mov %0, cr4" : "=r"(val));
    return val;
}

static inline void cpu_write_cr4(uint64_t val)
{
    __asm__ volatile("mov cr4, %0" :: "r"(val) : "memory");
}

static inline void cpu_cpuid(uint32_t leaf, uint32_t subleaf,
                             uint32_t *eax, uint32_t *ebx,
                             uint32_t *ecx, uint32_t *edx)
{
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid"
                     : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                     : "a"(leaf), "c"(subleaf));
    if (eax)
    {
        *eax = a;
    }
    if (ebx)
    {
        *ebx = b;
    }
    if (ecx)
    {
        *ecx = c;
    }
    if (edx)
    {
        *edx = d;
    }
}

static inline uint64_t cpu_xgetbv(uint32_t xcr)
{
    uint32_t lo, hi;
    __asm__ volatile(".byte 0x0F, 0x01, 0xD0" : "=a"(lo), "=d"(hi) : "c"(xcr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void cpu_xsetbv(uint32_t xcr, uint64_t val)
{
    uint32_t lo = (uint32_t)val;
    uint32_t hi = (uint32_t)(val >> 32);
    __asm__ volatile(".byte 0x0F, 0x01, 0xD1" :: "c"(xcr), "a"(lo), "d"(hi) : "memory");
}

/* ---- spinlock helpers ---- */

typedef struct
{
    volatile uint8_t locked;
} spinlock_t;

static inline void spinlock_acquire_raw(volatile uint8_t *lock)
{
    while (__atomic_test_and_set(lock, __ATOMIC_ACQUIRE))
    {
        __asm__ volatile("pause");
    }
}

static inline void spinlock_release_raw(volatile uint8_t *lock)
{
    __atomic_clear(lock, __ATOMIC_RELEASE);
}

#define SPINLOCK_LOCK(lock_ptr, flags_var)          \
    do                                              \
    {                                               \
        (flags_var) = cpu_save_cli();               \
        spinlock_acquire_raw(lock_ptr);             \
    } while (0)

#define SPINLOCK_UNLOCK(lock_ptr, flags_val)        \
    do                                              \
    {                                               \
        spinlock_release_raw(lock_ptr);             \
        cpu_restore_flags(flags_val);               \
    } while (0)

/* ---- alignment helpers ---- */

#define PAGE_ALIGN_UP(addr) (((addr) + 0xFFFULL) & ~0xFFFULL)

/* ---- NULL ---- */

#ifndef NULL
#define NULL ((void *)0)
#endif

#endif /* ASM_H */
