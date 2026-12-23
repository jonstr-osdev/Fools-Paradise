/*************************************************************************************//*
/
/ JON-STR 12-03-2026
/  - Three-tier free-list allocator for JIT code
/
*//*************************************************************************************/

/* code_heap.c -- Three-tier free-list allocator for JIT code
 *
 * Block layout (when allocated):
 *   [offset 0]  free_blk_t header: { size (total block), next (unused) }
 *   [offset 16] user data (returned pointer)
 *
 * When free, same layout but entire block is on a bin or free list.
 */

#include "mm/code_heap.h"
#include "mm/heap.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "panic.h"
#include "dbg.h"
#include "arch/asm.h"

/* Round up to alignment boundary */
#define ALIGN_UP(x, a) (((x) + ((a) - 1)) & ~((uint32_t)(a) - 1))

/* ---- internal: set up code_heap_t around an already-allocated page ----
 * buf points to raw memory of `size` bytes.  We embed page_node_t at the
 * start; usable space begins after the aligned header.
 */
static int _init_common(code_heap_t *h, void *buf, uint32_t size)
{
    uint32_t hdr_size = ALIGN_UP((uint32_t)sizeof(page_node_t), CODE_HEAP_ALIGNMENT);
    if (size <= hdr_size)
    {
        return -1;
    }

    memset(h, 0, sizeof(code_heap_t));
    h->alignment = CODE_HEAP_ALIGNMENT;

    /* embed page_node_t at the start of the backing buffer */
    page_node_t *pn = (page_node_t *)buf;
    pn->base   = (uint8_t *)buf;
    pn->size   = size;
    pn->usable = size - hdr_size;
    pn->next   = (0);

    h->pages       = pn;
    h->total_bytes = pn->usable;
    h->used_bytes  = 0;

    /* Place one large free block covering the entire usable area */
    uint8_t *usable_start = (uint8_t *)buf + hdr_size;
    free_blk_t *blk = (free_blk_t *)usable_start;
    blk->size = pn->usable;
    blk->next = (0);
    h->free_list = blk;

    return 0;
}

int code_heap_init(code_heap_t *h, uint32_t size)
{
    void *buf = malloc(size);
    if (!buf)
    {
        return -1;
    }
    memset(buf, 0, size);
    if (_init_common(h, buf, size) != 0)
    {
        free(buf);
        return -1;
    }
    return 0;
}

int code_heap_init_buf(code_heap_t *h, void *buf, uint32_t size)
{
    if (!buf)
    {
        return -1;
    }
    memset(buf, 0, size);
    return _init_common(h, buf, size);
}

int code_heap_init_in_heap(code_heap_t *h, void *backing_heap, uint32_t size)
{
    if (!h || !backing_heap || size == 0)
    {
        return -1;
    }
    void *buf = heap_alloc((heap_t *)backing_heap, size);
    if (!buf)
    {
        return -1;
    }
    memset(buf, 0, size);
    if (_init_common(h, buf, size) != 0)
    {
        heap_free((heap_t *)backing_heap, buf);
        return -1;
    }
    h->backing_heap = backing_heap;
    return 0;
}

/* ---- hash bin helpers ---- */

static inline uint32_t _bin_index(uint32_t block_size)
{
    return (block_size >> 4) & (CODE_HEAP_HASH_BINS - 1);
}

/* ---- add a new backing page to the heap ---- */

static int _add_page(code_heap_t *h, uint32_t min_size)
{
    uint32_t pgsz = CODE_HEAP_DEFAULT_SIZE;
    if (pgsz < min_size)
    {
        pgsz = ALIGN_UP(min_size, CODE_HEAP_ALIGNMENT);
    }

    void *buf = h->backing_heap
              ? heap_alloc((heap_t *)h->backing_heap, pgsz)
              : malloc(pgsz);
    if (!buf)
    {
        return -1;
    }
    memset(buf, 0, pgsz);

    uint32_t hdr_size = ALIGN_UP((uint32_t)sizeof(page_node_t), CODE_HEAP_ALIGNMENT);

    page_node_t *pn = (page_node_t *)buf;
    pn->base   = (uint8_t *)buf;
    pn->size   = pgsz;
    pn->usable = pgsz - hdr_size;
    pn->next   = h->pages;
    h->pages   = pn;
    h->total_bytes += pn->usable;

    /* entire usable area becomes one free block on free_list */
    free_blk_t *blk = (free_blk_t *)((uint8_t *)buf + hdr_size);
    blk->size = pn->usable;
    blk->next = h->free_list;
    h->free_list = blk;

    return 0;
}

/* ---- code_alloc: three-tier allocation ---- */

void *code_alloc(code_heap_t *h, uint32_t size)
{
    uint64_t _flags = cpu_save_cli();

    if (size == 0)
    {
        panic("code_alloc: zero-size allocation");
    }

    uint32_t total = ALIGN_UP(CODE_HEAP_HDR_SIZE + size, CODE_HEAP_ALIGNMENT);
    if (total < CODE_HEAP_MIN_BLOCK)
    {
        total = CODE_HEAP_MIN_BLOCK;
    }

    /* Tier 1: hash bin exact-fit */
    uint32_t bin = _bin_index(total);
    free_blk_t **bp = &h->heap_hash[bin];
    free_blk_t *blk = *bp;
    while (blk)
    {
        if (blk->size == total)
        {
            *bp = blk->next;
            h->used_bytes += total;
            cpu_restore_flags(_flags);
            return (uint8_t *)blk + CODE_HEAP_HDR_SIZE;
        }
        bp = &blk->next;
        blk = blk->next;
    }

    /* Tier 2: free list first-fit with split */
    free_blk_t **prev = &h->free_list;
    free_blk_t *cur = h->free_list;
    while (cur)
    {
        if (cur->size >= total)
        {
            uint32_t remain = cur->size - total;
            if (remain >= CODE_HEAP_MIN_BLOCK)
            {
                /* split */
                free_blk_t *rest = (free_blk_t *)((uint8_t *)cur + total);
                rest->size = remain;
                rest->next = cur->next;
                *prev = rest;
            }
            else
            {
                /* use entire block (no usable remainder) */
                total = cur->size;
                *prev = cur->next;
            }
            cur->size = total;
            cur->next = (0);
            h->used_bytes += total;
            cpu_restore_flags(_flags);
            return (uint8_t *)cur + CODE_HEAP_HDR_SIZE;
        }
        prev = &cur->next;
        cur = cur->next;
    }

    /* Tier 3: allocate new backing page */
    uint32_t page_needed = ALIGN_UP((uint32_t)sizeof(page_node_t), CODE_HEAP_ALIGNMENT) + total;
    if (_add_page(h, page_needed) != 0)
    {
        panic("code_alloc: out of memory");
    }

    /* Retry from free list -- _add_page put one big block there */
    cpu_restore_flags(_flags);
    return code_alloc(h, size);
}

/* ---- code_free: return block to allocator ---- */

void code_free(code_heap_t *h, void *ptr)
{
    uint64_t _flags = cpu_save_cli();

    if (!ptr)
    {
        cpu_restore_flags(_flags);
        return;
    }

    free_blk_t *blk = (free_blk_t *)((uint8_t *)ptr - CODE_HEAP_HDR_SIZE);
    uint32_t total = blk->size;

    h->used_bytes -= total;

    /* Return to hash bin for exact-size reuse */
    uint32_t bin = _bin_index(total);
    blk->next = h->heap_hash[bin];
    h->heap_hash[bin] = blk;
    cpu_restore_flags(_flags);
}

/* ---- code_heap_contains: check if addr falls inside any backing page ---- */

bool code_heap_contains(const code_heap_t *h, uint64_t addr)
{
    uint64_t _flags = cpu_save_cli();

    for (const page_node_t *p = h ? h->pages : (0); p; p = p->next)
    {
        if (p->base && addr >= (uint64_t)p->base && addr < (uint64_t)p->base + (uint64_t)p->size)
        {
            cpu_restore_flags(_flags);
            return true;
        }
    }

    cpu_restore_flags(_flags);
    return false;
}

