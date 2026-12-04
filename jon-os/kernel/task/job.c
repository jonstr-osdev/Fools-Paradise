/*************************************************************************************//*
/
/ JON-STR 2026
/  - Kernel job dispatch implementation
/  - Per-CPU MPSC ring buffer (multiple submitters, single consumer)
/  - Spinlock protects enqueue; dequeue is lock-free (single consumer)
/
*//*************************************************************************************/

#include "task/job.h"
#include "arch/smp.h"
#include "arch/asm.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "task/task.h"
#include "dbg.h"


/* ---- spinlock helpers ---- */

static inline void _spin_lock(volatile uint8_t *lock)
{
    while (__atomic_test_and_set(lock, __ATOMIC_ACQUIRE))
    {
        __asm__ volatile("pause");
    }
}

static inline void _spin_unlock(volatile uint8_t *lock)
{
    __atomic_clear(lock, __ATOMIC_RELEASE);
}


/* ---- public API ---- */

job_t *job_submit(uint8_t cpu_index, job_fn_t fn, void *arg)
{
    cpu_t *target = smp_get_cpu(cpu_index);

    if (!target || !target->started)
    {
        return (0);
    }

    job_t *job = (job_t *)malloc(sizeof(job_t));

    if (!job)
    {
        return (0);
    }

    job->fn = fn;
    job->arg = arg;
    job->result = 0;
    job->state = JOB_PENDING;
    job->cpu_index = cpu_index;

    /* enqueue into target CPU's ring */
    job_ring_t *ring = &target->jobs;

    _spin_lock(&ring->lock);

    uint32_t next_head = (ring->head + 1) % JOB_RING_SIZE;

    if (next_head == ring->tail)
    {
        /* ring full */
        _spin_unlock(&ring->lock);
        free(job);
        return (0);
    }

    ring->slots[ring->head] = job;
    __asm__ volatile("" ::: "memory");  /* compiler barrier before head update */
    ring->head = next_head;

    _spin_unlock(&ring->lock);

    smp_reschedule(cpu_index);

    return job;
}


uint64_t job_wait(job_t *job)
{
    if (!job)
    {
        return 0;
    }

    while (job->state != JOB_DONE)
    {
        task_yield();
    }

    return job->result;
}


int job_poll(uint8_t cpu_index)
{
    cpu_t *cpu = smp_get_cpu(cpu_index);

    if (!cpu)
    {
        return 0;
    }

    job_ring_t *ring = &cpu->jobs;

    if (ring->tail == ring->head)
    {
        return 0;
    }

    job_t *job = ring->slots[ring->tail];
    __asm__ volatile("" ::: "memory");  /* compiler barrier: read slot before advancing tail */
    ring->tail = (ring->tail + 1) % JOB_RING_SIZE;

    job->state = JOB_RUNNING;
    __asm__ volatile("" ::: "memory");

    job->result = job->fn(job->arg);

    __asm__ volatile("" ::: "memory");
    job->state = JOB_DONE;

    return 1;
}
