/*************************************************************************************//*
/
/ JON-STR 2026
/  - SMP (Symmetric Multi-Processing) subsystem
/  - Per-CPU state accessed via GS-base (DR-6)
/  - AP startup via INIT-SIPI-SIPI
/  - Per-CPU scheduler rings (DR-5)
/  - IPI reschedule
/
*//*************************************************************************************/

#ifndef SMP_H
#define SMP_H

#include <stdint.h>
#include "arch/acpi.h"
#include "arch/vectors.h"
#include "task/job.h"

/* forward decls */
typedef struct task task_t;

/* ---- per-CPU state (accessed via GS-base) ---- */

typedef struct cpu {
    struct cpu  *self;              /* GS:[0] = pointer to self (fast access) */
    uint8_t      apic_id;          /* Local APIC ID */
    uint8_t      cpu_index;        /* 0-based index into cpu array (BSP = 0) */
    volatile uint8_t started;      /* 1 after AP reaches C code */
    uint8_t      _pad0;
    task_t      *current;          /* currently running task on this CPU */
    task_t      *idle_task;        /* this CPU's idle task */
    uint64_t     ticks;            /* per-CPU tick counter */
    job_ring_t   jobs;             /* per-CPU job ring buffer */
} cpu_t;

/* ---- public API ---- */

/* initialize SMP subsystem: set up BSP per-CPU state, start APs.
   must be called after acpi_init(), task_init(), apic_init(). */
void smp_init(void);

/* non-zero once BSP GS-base is configured and smp_current() is valid */
extern volatile uint8_t g_smp_ready;

/* get the per-CPU struct for the calling CPU (via GS-base) */
static inline cpu_t *smp_this_cpu(void)
{
    cpu_t *c;
    __asm__ volatile("mov %0, qword ptr gs:[0]" : "=r"(c));
    return c;
}

/* get current task for calling CPU */
static inline task_t *smp_current(void)
{
    task_t *t;
    __asm__ volatile("mov %0, qword ptr gs:[%c1]"
                     : "=r"(t)
                     : "i"(__builtin_offsetof(cpu_t, current)));
    return t;
}

/* set current task for calling CPU */
static inline void smp_set_current(task_t *t)
{
    __asm__ volatile("mov qword ptr gs:[%c1], %0"
                     :
                     : "r"(t), "i"(__builtin_offsetof(cpu_t, current))
                     : "memory");
}

/* get cpu_t by index */
cpu_t *smp_get_cpu(uint8_t index);

/* send IPI to a specific CPU (by APIC ID) */
void smp_send_ipi(uint8_t target_apic_id, uint8_t vector);

/* send reschedule IPI to a target CPU */
void smp_reschedule(uint8_t cpu_index);

#endif /* SMP_H */
