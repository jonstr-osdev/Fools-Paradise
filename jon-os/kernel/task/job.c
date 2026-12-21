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

    task_t *kt = task_find(0);
    heap_t *kh = kt ? task_get_heap(kt) : (0);
    job_t *job = kh ? (job_t *)heap_alloc(kh, sizeof(job_t))
                    : (job_t *)malloc(sizeof(job_t));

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

    uint32_t tail = __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE);
    uint32_t next_head = (ring->head + 1) % JOB_RING_SIZE;

    if (next_head == tail)
    {
        /* ring full */
        _spin_unlock(&ring->lock);
        if (kh)
        {
            heap_free(kh, job);
        }
        else
        {
            free(job);
        }
        return (0);
    }

    ring->slots[ring->head] = job;
    __atomic_store_n(&ring->head, next_head, __ATOMIC_RELEASE);

    _spin_unlock(&ring->lock);

    smp_reschedule(cpu_index);

    return job;
}


int job_is_done(job_t *job)
{
    if (!job)
    {
        return 1;
    }
    return (__atomic_load_n(&job->state, __ATOMIC_ACQUIRE) == JOB_DONE) ? 1 : 0;
}

uint64_t job_wait(job_t *job)
{
    if (!job)
    {
        return 0;
    }

    while (__atomic_load_n(&job->state, __ATOMIC_ACQUIRE) != JOB_DONE)
    {
        cpu_t *self = g_smp_ready ? smp_this_cpu() : (0);
        if (self && self->cpu_index == job->cpu_index)
        {
            job_poll(self->cpu_index);
        }
        else
        {
            task_yield();
        }
    }

    uint64_t res = __atomic_load_n(&job->result, __ATOMIC_RELAXED);
    task_t *kt = task_find(0);
    if (kt)
    {
        heap_free(task_get_heap(kt), job);
    }
    else
    {
        free(job);
    }
    return res;
}


int job_poll(uint8_t cpu_index)
{
    cpu_t *cpu = smp_get_cpu(cpu_index);

    if (!cpu)
    {
        return 0;
    }

    job_ring_t *ring = &cpu->jobs;

    uint32_t tail = __atomic_load_n(&ring->tail, __ATOMIC_RELAXED);
    uint32_t head = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);

    if (tail == head)
    {
        return 0;
    }

    job_t *job = ring->slots[tail];
    __atomic_store_n(&ring->tail, (tail + 1) % JOB_RING_SIZE, __ATOMIC_RELEASE);

    __atomic_store_n(&job->state, JOB_RUNNING, __ATOMIC_RELEASE);

    uint64_t res = job->fn(job->arg);

    __atomic_store_n(&job->result, res, __ATOMIC_RELEASE);
    __atomic_store_n(&job->state, JOB_DONE, __ATOMIC_RELEASE);

    return 1;
}
