/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - Physical Memory Manager -- pool-hash page allocator (Layer 1)
/  - TempleOS-style: exact-match hash for small counts, order hash for large
/  - O(1) amortized alloc and free
/
*//*************************************************************************************/

#ifndef PMM_H
#define PMM_H

#include <stdbool.h>
#include <stdint.h>
#include "boot_info.h"

#define PAGE_SIZE           4096
#define E820_TYPE_USABLE    1
#define PMM_EXACT_BUCKETS   64          /* exact-match hash for counts 1..63 */
#define PMM_ORDER_BUCKETS   24          /* order hash for counts 64..2^24 */
#define PMM_MAX_PHYS_BYTES  (32ULL * 1024 * 1024 * 1024)  /* 32 GB ceiling */
#define PMM_FIRST_MB        0x100000    /* protect entire first 1 MB */

/* a contiguous run of free pages -- embedded in the first 24 bytes of the run */
typedef struct page_block
{
    struct page_block *next;            /* next block in same hash bucket */
    uint64_t           base;            /* physical base address */
    uint64_t           count;           /* number of contiguous pages */
} page_block_t;

void      pmm_init(uint64_t kernel_end, e820_entry_t *e820, uint32_t e820_count);
void     *pmm_alloc(void);
void     *pmm_alloc_pages(uint64_t count);
void     *pmm_alloc_pages_zero(uint64_t count);
void     *pmm_alloc_pages_low32(uint64_t count);
void      pmm_free(void *page);
void      pmm_free_bulk(void *base, uint64_t count);
uint64_t  pmm_free_pages(void);
uint64_t  pmm_total_pages(void);
bool      pmm_is_ram_range(uint64_t phys_addr, uint64_t byte_len);

#endif /* PMM_H */
