/*************************************************************************************//*
/
/ JON-STR 2026
/  - Kernel job dispatch -- explicit multicore work distribution
/  - Submit a function to execute on any CPU, wait for completion
/  - Per-CPU job ring buffer, polled by AP idle loops
/  - TempleOS-style: explicit, no magic migration, no work stealing
/
*//*************************************************************************************/

#ifndef JOB_H
#define JOB_H

#include <stdint.h>

/* job function signature: takes an opaque arg, returns an opaque result */
typedef uint64_t (*job_fn_t)(void *arg);

/* job states */
#define JOB_PENDING     0
#define JOB_RUNNING     1
#define JOB_DONE        2

/* max jobs per CPU ring */
#define JOB_RING_SIZE   32

/* job descriptor -- allocated from submitter's heap */
typedef struct job {
    job_fn_t        fn;             /* function to execute */
    void           *arg;            /* argument to pass */
    volatile uint64_t result;       /* return value from fn */
    volatile uint8_t  state;        /* JOB_PENDING -> JOB_RUNNING -> JOB_DONE */
    uint8_t         cpu_index;      /* which CPU this job runs on */
} job_t;

/* per-CPU job ring -- embedded in cpu_t */
typedef struct {
    job_t  *slots[JOB_RING_SIZE];   /* ring buffer of job pointers */
    volatile uint32_t head;         /* producer index (submitters write) */
    volatile uint32_t tail;         /* consumer index (AP reads) */
    volatile uint8_t  lock;         /* simple spinlock for MPSC enqueue */
} job_ring_t;


/* submit a job to run on a specific CPU.
   returns a job_t pointer owned by the caller.
   the job is allocated from the calling task's heap.
   cpu_index must be a valid online CPU (0 = BSP, 1+ = APs). */
job_t *job_submit(uint8_t cpu_index, job_fn_t fn, void *arg);

/* wait for a job to complete.
   yield-spins until job->state == JOB_DONE.
   returns the job result and frees the job_t. */
uint64_t job_wait(job_t *job);

/* non-blocking check: returns 1 if job has finished, 0 otherwise. */
int job_is_done(job_t *job);

/* poll and execute one job from this CPU's ring.
   called from AP idle loop. returns 1 if a job was executed, 0 if ring empty. */
int job_poll(uint8_t cpu_index);

#endif /* JOB_H */
