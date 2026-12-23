/* code_heap.h -- Three-tier free-list allocator for JIT code (TempleOS CHeapCtrl model)
 *
 * Per-task executable code heap. Supports individual alloc + free.
 * Three tiers: hash bins (exact-fit), free list (first-fit), page backing.
 * All allocations 16-byte aligned. Identity-mapped, Ring 0, executable.
 */
#ifndef CODE_HEAP_H
#define CODE_HEAP_H

#include <stdbool.h>
#include <stdint.h>

#define CODE_HEAP_DEFAULT_SIZE  (1 * 1024 * 1024)  /* 1 MiB initial page */
#define CODE_HEAP_ALIGNMENT     16
#define CODE_HEAP_HASH_BINS     64
#define CODE_HEAP_HDR_SIZE      16                 /* block header (== sizeof(free_blk_t)) */
#define CODE_HEAP_MIN_BLOCK     32                 /* header + min 16 user bytes */

/* In-band free block header (stored at the start of each free region) */
typedef struct free_blk {
    uint32_t         size;      /* block size including this header  */
    struct free_blk *next;      /* next in hash bin or free list     */
} free_blk_t;

_Static_assert(sizeof(free_blk_t) <= 16,
               "free_blk_t must fit in minimum 16-byte allocation");

/* Tracking node for backing pages (embedded in-band at page start) */
typedef struct page_node {
    uint8_t          *base;     /* start of this page allocation     */
    uint32_t          size;     /* total size of this page           */
    uint32_t          usable;   /* usable bytes after in-band header */
    struct page_node *next;     /* next page in chain                */
} page_node_t;

typedef struct code_heap {
    free_blk_t  *heap_hash[CODE_HEAP_HASH_BINS]; /* per-size hash bins        */
    free_blk_t  *free_list;     /* first-fit free list                        */
    page_node_t *pages;         /* linked list of backing pages               */
    uint32_t     total_bytes;   /* sum of all page usable sizes               */
    uint32_t     used_bytes;    /* currently allocated bytes                   */
    uint32_t     alignment;     /* minimum alignment (16)                     */
    void        *backing_heap;  /* optional heap_t * for growth pages         */
} code_heap_t;

/* Init heap with internally malloc'd backing page. Returns 0 on success, -1 on OOM. */
int   code_heap_init(code_heap_t *h, uint32_t size);

/* Init heap with caller-provided backing buffer (for child task creation). */
int   code_heap_init_buf(code_heap_t *h, void *buf, uint32_t size);

/* Init heap backed by an explicit heap_t arena (for unloadable jit_module_t). */
int   code_heap_init_in_heap(code_heap_t *h, void *backing_heap, uint32_t size);

/* Three-tier alloc: hash bin → free list → new page.  Returns 16-byte aligned
 * pointer with in-band header.  Panics on OOM. */
void *code_alloc(code_heap_t *h, uint32_t size);

/* Return block to allocator.  Hash bin for exact-size reuse, else free list.
 * NULL is a safe no-op. */
void  code_free(code_heap_t *h, void *ptr);

/* Return true if addr falls within any backing page of h. */
bool  code_heap_contains(const code_heap_t *h, uint64_t addr);

#endif /* CODE_HEAP_H */
