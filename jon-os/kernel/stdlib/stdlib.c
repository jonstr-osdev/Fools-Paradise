/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - Heap allocator -- K&R-style free list backed by page allocator (Layer 2)
/  - Two-layer design:
/       Layer 1 (pmm.c)  -- bitmap page allocator, manages 4KB pages
/       Layer 2 (this)    -- free-list sub-allocator, carves pages into blocks
/  - Circular free list sorted by address, first-fit search
/  - Coalesces adjacent free blocks in free()
/  - Per-task heaps: each task owns a heap_t, malloc/free route to current task
/
*//*************************************************************************************/

#include "stdlib.h"
#include "string.h"
#include "mm/pmm.h"
#include "mm/heap.h"
#include "dbg.h"
#include "arch/asm.h"
#include <stdbool.h>

#include "task/task.h"

#define HDR_SIZE        sizeof(heap_header_t)    /* 16 */
#define START_PAGES     4
#define REFILL_STEPS    7  /* 16 KiB through 2 MiB, four small refills per step */
_Static_assert(sizeof(heap_runs_t) == PAGE_SIZE, "heap tracking batch must fit one PMM page");
#define HEAP_HASH_LIMIT 32                       /* max cached blocks per size slot */

static inline uint64_t _heap_lock(heap_t *h)
{
    uint64_t flags = cpu_save_cli();
    while (__atomic_test_and_set(&h->lock, __ATOMIC_ACQUIRE))
    {
        __asm__ volatile("pause");
    }
    return flags;
}

static inline void _heap_unlock(heap_t *h, uint64_t flags)
{
    __atomic_clear(&h->lock, __ATOMIC_RELEASE);
    cpu_restore_flags(flags);
}

/* ---- kernel boot heap (used before task system is up) ---- */
static heap_t _kernel_heap;


/* ---- get the active heap for the calling context ---- */

static heap_t *current_heap(void)
{
    task_t *t = task_current();
    if (t)
    {
        return t->alloc_override ? t->alloc_override : task_get_heap(t);
    }
    return &_kernel_heap;
}

heap_t *kernel_heap_ptr(void)
{
    return &_kernel_heap;
}


/* ---- per-heap: request pages from the page allocator ---- */

static void _heap_free_unlocked(heap_t *h, void *ptr);
static void _heap_free_to_ring_unlocked(heap_t *h, heap_header_t *bp);
static bool _heap_flush_hash_unlocked(heap_t *h);

static heap_header_t *heap_morecore(heap_t *h, uint64_t nunits)
{
    uint64_t bytes = nunits * HDR_SIZE;
    uint64_t needed = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    /* Large one-off buffers do not inflate the next small allocation.
     * Always return a single physical run, even under fragmentation. */
    uint64_t target = START_PAGES << (h->small_refills / 4);
    uint64_t pages = needed > target ? needed : target;
    void *mem = pmm_alloc_pages(pages);
    while (!mem && pages > needed)
    {
        pages /= 2;
        if (pages < needed) pages = needed;
        mem = pmm_alloc_pages(pages);
    }
    if (!mem)
    {
        return (0);
    }

    heap_runs_t *batch = h->owned.next ? h->owned.next : &h->owned;
    if (batch->count == HEAP_RUNS_PER_BATCH)
    {
        batch = pmm_alloc();
        if (!batch)
        {
            pmm_free_bulk(mem, pages);
            return (0);
        }
        batch->count = 0;
        batch->next = h->owned.next;
        h->owned.next = batch;
    }
    batch->runs[batch->count++] = (heap_region_t){mem, pages};
    if (needed <= START_PAGES && h->small_refills < REFILL_STEPS * 4)
        h->small_refills++;

    /* build one big free block from the allocated pages */
    heap_header_t *hp = (heap_header_t *)mem;
    hp->size = (pages * PAGE_SIZE) / HDR_SIZE;

    /* insert into the free list via _heap_free_unlocked -- caller holds h->lock */
    _heap_free_unlocked(h, (void *)(hp + 1));

    return h->freep;
}


/* ---- per-heap init ---- */

void heap_init(heap_t *h)
{
    h->base.next     = &h->base;
    h->base.size     = 0;
    h->freep         = &h->base;
    h->owned.count = 0;
    h->owned.next = (0);
    h->small_refills = 0;
    memset(h->heap_hash, 0, sizeof(h->heap_hash));
}


/* ---- per-heap malloc ---- */

void *heap_alloc(heap_t *h, size_t nbytes)
{
    uint64_t _flags = _heap_lock(h);

    if (nbytes == 0 || nbytes > ((size_t)-1) - PAGE_SIZE - (HDR_SIZE * 2))
    {
        _heap_unlock(h, _flags);
        return (0);
    }

    uint64_t nunits = (nbytes + HDR_SIZE - 1) / HDR_SIZE + 1;

    /* lazy init */
    if (!h->freep)
    {
        heap_init(h);
    }

    /* heap_hash fast path -- O(1) for previously-freed sizes */
    if (nunits > 0 && nunits < HEAP_HASH_SLOTS && h->heap_hash[nunits])
    {
        heap_header_t *bp = h->heap_hash[nunits];
        h->heap_hash[nunits] = bp->next;
        _heap_unlock(h, _flags);
        return (void *)(bp + 1);
    }

    heap_header_t *prevp = h->freep;
    heap_header_t *p;
    bool flushed_hash = false;

    for (p = prevp->next; ; prevp = p, p = p->next)
    {
        if (p->size >= nunits)
        {
            if (p->size == nunits)
            {
                prevp->next = p->next;
            }
            else
            {
                p->size -= nunits;
                p += p->size;
                p->size = nunits;
            }

            h->freep = prevp;
            _heap_unlock(h, _flags);
            return (void *)(p + 1);
        }

        if (p == h->freep)
        {
            /* Before growing the heap, drain cached small blocks into the
               coalescing free list so adjacent blocks can merge into nunits. */
            if (!flushed_hash && _heap_flush_hash_unlocked(h))
            {
                flushed_hash = true;
                prevp = h->freep;
                p = prevp;
                continue;
            }
            p = heap_morecore(h, nunits);
            if (!p)
            {
                _heap_unlock(h, _flags);
                return (0);
            }
        }
    }
}


/* ---- per-heap free ---- */

static void _heap_free_to_ring_unlocked(heap_t *h, heap_header_t *bp)
{
    heap_header_t *p;

    for (p = h->freep; !(bp > p && bp < p->next); p = p->next)
    {
        if (bp >= p && bp < p + p->size)
        {
            return;
        }
        if (p >= p->next && (bp > p || bp < p->next))
        {
            break;
        }
    }

    if (bp == p || bp == p->next || (bp >= p && bp < p + p->size))
    {
        return;
    }

    /* coalesce with upper neighbor */
    if (bp + bp->size == p->next)
    {
        bp->size += p->next->size;
        bp->next  = p->next->next;
    }
    else
    {
        bp->next = p->next;
    }

    /* coalesce with lower neighbor */
    if (p + p->size == bp)
    {
        p->size += bp->size;
        p->next  = bp->next;
    }
    else
    {
        p->next = bp;
    }

    h->freep = p;
}

static bool _heap_flush_hash_unlocked(heap_t *h)
{
    bool moved = false;
    for (int i = 0; i < HEAP_HASH_SLOTS; i++)
    {
        heap_header_t *cur = h->heap_hash[i];
        h->heap_hash[i] = (0);
        while (cur)
        {
            heap_header_t *nx = cur->next;
            _heap_free_to_ring_unlocked(h, cur);
            moved = true;
            cur = nx;
        }
    }
    return moved;
}

static void _heap_free_unlocked(heap_t *h, void *ptr)
{
    if (!ptr || !h->freep)
    {
        return;
    }

    heap_header_t *bp = (heap_header_t *)ptr - 1;

    /* heap_hash fast path -- bounded O(1) cache for small blocks;
       overflow routes to the coalescing free list so memory stays reclaimable. */
    if (bp->size > 0 && bp->size < HEAP_HASH_SLOTS)
    {
        int depth = 0;
        for (heap_header_t *cur = h->heap_hash[bp->size]; cur; cur = cur->next)
        {
            if (cur == bp)
            {
                return;
            }
            depth++;
        }
        if (depth < HEAP_HASH_LIMIT)
        {
            bp->next = h->heap_hash[bp->size];
            h->heap_hash[bp->size] = bp;
            return;
        }
    }

    _heap_free_to_ring_unlocked(h, bp);
}

void heap_free(heap_t *h, void *ptr)
{
    uint64_t _flags = _heap_lock(h);
    _heap_free_unlocked(h, ptr);
    _heap_unlock(h, _flags);
}


/* ---- per-heap calloc ---- */

void *heap_calloc(heap_t *h, size_t count, size_t size)
{
    if (count != 0 && size > (size_t)-1 / count)
    {
        return (0);
    }

    size_t total = count * size;
    void  *ptr   = heap_alloc(h, total);

    if (ptr)
    {
        memset(ptr, 0, total);
    }

    return ptr;
}


/* ---- per-heap realloc ---- */

void *heap_realloc(heap_t *h, void *ptr, size_t size)
{
    if (!ptr)
    {
        return heap_alloc(h, size);
    }

    if (size == 0)
    {
        heap_free(h, ptr);
        return (0);
    }

    heap_header_t *hp  = (heap_header_t *)ptr - 1;
    size_t old_size    = (hp->size - 1) * HDR_SIZE;

    if (size <= old_size)
    {
        return ptr;
    }

    void *new_ptr = heap_alloc(h, size);
    if (!new_ptr)
    {
        return (0);
    }

    memcpy(new_ptr, ptr, old_size);
    heap_free(h, ptr);

    return new_ptr;
}


/* ---- per-heap destroy: return ALL regions to pmm ---- */

void heap_destroy(heap_t *h)
{
    uint64_t _flags = _heap_lock(h);
    for (heap_runs_t *batch = &h->owned; batch; )
    {
        heap_runs_t *next = batch->next;
        for (uint64_t i = 0; i < batch->count; ++i)
            pmm_free_bulk(batch->runs[i].addr, batch->runs[i].pages);
        if (batch != &h->owned) pmm_free(batch);
        batch = next;
    }

    heap_init(h);
    h->freep = (0);
    _heap_unlock(h, _flags);
}


/* ---- per-heap stats ---- */

void heap_get_stats(heap_t *h, uint64_t *out_free_bytes, uint64_t *out_free_blocks)
{
    *out_free_bytes  = 0;
    *out_free_blocks = 0;

    uint64_t _flags = _heap_lock(h);
    if (!h->freep)
    {
        _heap_unlock(h, _flags);
        return;
    }

    heap_header_t *p = h->base.next;

    do
    {
        if (p != &h->base && p->size > 0)
        {
            *out_free_bytes += p->size * HDR_SIZE;
            (*out_free_blocks)++;
        }
        p = p->next;
    } while (p != h->base.next);

    for (int i = 0; i < HEAP_HASH_SLOTS; i++)
    {
        for (heap_header_t *hp = h->heap_hash[i]; hp; hp = hp->next)
        {
            *out_free_bytes += hp->size * HDR_SIZE;
            (*out_free_blocks)++;
        }
    }
    _heap_unlock(h, _flags);
}


/* ---- per-heap validate: check free list integrity ---- */

static bool _ptr_in_regions(heap_t *h, const void *ptr)
{
    for (heap_runs_t *batch = &h->owned; batch; batch = batch->next)
    {
        for (uint64_t i = 0; i < batch->count; ++i)
        {
            uintptr_t lo = (uintptr_t)batch->runs[i].addr;
            uintptr_t hi = lo + batch->runs[i].pages * PAGE_SIZE;
            if ((uintptr_t)ptr >= lo && (uintptr_t)ptr < hi) return true;
        }
    }
    return false;
}

int heap_validate(heap_t *h, const char *tag)
{
    if (!h || !h->freep)
    {
        return 0;
    }

    int errors = 0;
    int max_iter = 100000;
    int count = 0;

    /* Walk the circular free list starting from base.next */
    heap_header_t *p = h->base.next;
    do
    {
        if (++count > max_iter)
        {
            dbg_serial("HEAP_VALIDATE[");
            dbg_serial(tag);
            dbg_serial("]: RUNAWAY -- cycle or corruption after 100000 nodes\r\n");
            return errors + 1;
        }

        /* The sentinel base is always valid (size=0) */
        if (p == &h->base)
        {
            p = p->next;
            continue;
        }

        /* Check that p itself is within a known region */
        if (!_ptr_in_regions(h, p))
        {
            dbg_serial("HEAP_VALIDATE[");
            dbg_serial(tag);
            dbg_serial("]: BAD FREE NODE addr=");
            dbg_hex64((uint64_t)(uintptr_t)p);
            dbg_serial(" not in any heap region\r\n");
            errors++;
            break;
        }

        /* Check that size is non-zero and doesn't exceed region */
        if (p->size == 0)
        {
            dbg_serial("HEAP_VALIDATE[");
            dbg_serial(tag);
            dbg_serial("]: ZERO SIZE node at ");
            dbg_hex64((uint64_t)(uintptr_t)p);
            dbg_serial("\r\n");
            errors++;
        }

        uintptr_t block_end = (uintptr_t)p + p->size * HDR_SIZE;
        if (!_ptr_in_regions(h, (void *)(block_end - 1)))
        {
            dbg_serial("HEAP_VALIDATE[");
            dbg_serial(tag);
            dbg_serial("]: OVERSIZE node at ");
            dbg_hex64((uint64_t)(uintptr_t)p);
            dbg_serial(" size=");
            dbg_hex64(p->size);
            dbg_serial(" end=");
            dbg_hex64(block_end);
            dbg_serial("\r\n");
            errors++;
        }

        /* Check that next pointer is valid */
        if (p->next != &h->base && !_ptr_in_regions(h, p->next))
        {
            dbg_serial("HEAP_VALIDATE[");
            dbg_serial(tag);
            dbg_serial("]: BAD NEXT at node ");
            dbg_hex64((uint64_t)(uintptr_t)p);
            dbg_serial(" next=");
            dbg_hex64((uint64_t)(uintptr_t)p->next);
            dbg_serial("\r\n");
            errors++;
            break;
        }

        p = p->next;
    } while (p != h->base.next);

    /* Validate heap_hash entries: each cached block must be in a region */
    for (int i = 0; i < HEAP_HASH_SLOTS; i++)
    {
        heap_header_t *hp = h->heap_hash[i];
        int chain = 0;
        while (hp)
        {
            if (++chain > max_iter)
            {
                dbg_serial("HEAP_VALIDATE[");
                dbg_serial(tag);
                dbg_serial("]: HASH RUNAWAY slot=");
                dbg_hex64((uint64_t)i);
                dbg_serial("\r\n");
                errors++;
                break;
            }
            if (!_ptr_in_regions(h, hp))
            {
                dbg_serial("HEAP_VALIDATE[");
                dbg_serial(tag);
                dbg_serial("]: BAD HASH entry slot=");
                dbg_hex64((uint64_t)i);
                dbg_serial(" addr=");
                dbg_hex64((uint64_t)(uintptr_t)hp);
                dbg_serial("\r\n");
                errors++;
                break;
            }
            hp = hp->next;
        }
    }

    if (errors > 0)
    {
        dbg_serial("HEAP_VALIDATE[");
        dbg_serial(tag);
        dbg_serial("]: ");
        dbg_hex64((uint64_t)errors);
        dbg_serial(" error(s)\r\n");
    }
    else
    {
        dbg_serial("HEAP_VALIDATE[");
        dbg_serial(tag);
        dbg_serial("]: OK (");
        dbg_hex64((uint64_t)count);
        dbg_serial(" nodes)\r\n");
    }

    return errors;
}


/* ---- global wrappers: route to current task's heap ---- */

void *malloc(size_t nbytes)
{
    return heap_alloc(current_heap(), nbytes);
}

void free(void *ptr)
{
    heap_free(current_heap(), ptr);
}

void *calloc(size_t count, size_t size)
{
    return heap_calloc(current_heap(), count, size);
}

void *realloc(void *ptr, size_t size)
{
    return heap_realloc(current_heap(), ptr, size);
}

void heap_stats(uint64_t *out_free_bytes, uint64_t *out_free_blocks)
{
    heap_get_stats(current_heap(), out_free_bytes, out_free_blocks);
}


/* ---- PRNG -- xorshift32 ---- */

static uint32_t prng_state = 1;

void srand(uint32_t seed)
{
    prng_state = seed ? seed : 1;
}

uint32_t rand(void)
{
    prng_state ^= prng_state << 13;
    prng_state ^= prng_state >> 17;
    prng_state ^= prng_state << 5;
    return prng_state;
}


/* ---- mem_init (called once from kmain) ---- */

extern char _kernel_end[];              /* linker script symbol */

void mem_init(boot_info_t *boot_info)
{
    pmm_init((uint64_t)_kernel_end, boot_info->e820, boot_info->e820_count);
    /* heap free list is initialized lazily by first malloc() call */
}
