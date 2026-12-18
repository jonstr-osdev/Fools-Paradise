/*************************************************************************************//*
/
/ JON-STR 03-11-2026
/  - Per-task heap -- K&R free-list allocator, one per task
/  - Tracks morecore'd page regions for bulk free on task death
/
*//*************************************************************************************/

#ifndef HEAP_H
#define HEAP_H

#include <stdint.h>
#include <stddef.h>

#define HEAP_RUNS_PER_BATCH 255
#define HEAP_HASH_SLOTS     128         /* size-indexed hash: covers up to 128*16=2048 bytes */

/* K&R free-list block header (16 bytes, 16-byte aligned) */
typedef struct heap_header
{
    struct heap_header *next;           /* next free block (circular list) */
    uint64_t            size;           /* block size in header-sized units, incl. header */
} heap_header_t;

/* page region acquired from pmm via morecore */
typedef struct
{
    void    *addr;
    uint64_t pages;
} heap_region_t;

/* First batch lives in the task. Overflow batches each occupy one PMM
 * page, independent of the allocator they describe. */
typedef struct heap_runs {
    struct heap_runs *next;
    uint64_t count;
    heap_region_t runs[HEAP_RUNS_PER_BATCH];
} heap_runs_t;

/* per-task heap state */
typedef struct
{
    heap_header_t  base;                /* zero-size sentinel, always in free list */
    heap_header_t *freep;               /* roaming pointer (NULL = not yet initialized) */
    heap_runs_t    owned;
    uint32_t       small_refills;
    heap_header_t *heap_hash[HEAP_HASH_SLOTS]; /* size-indexed free-block cache */
    volatile uint8_t lock;              /* cross-CPU spinlock */
} heap_t;

/* ---- per-heap operations ---- */
void    heap_init(heap_t *h);
void   *heap_alloc(heap_t *h, size_t nbytes);
void   *heap_calloc(heap_t *h, size_t count, size_t size);
void   *heap_realloc(heap_t *h, void *ptr, size_t size);
void    heap_free(heap_t *h, void *ptr);
void    heap_destroy(heap_t *h);        /* bulk-free all regions back to pmm */
void    heap_get_stats(heap_t *h, uint64_t *out_free_bytes, uint64_t *out_free_blocks);
int     heap_validate(heap_t *h, const char *tag);

#endif /* HEAP_H */
