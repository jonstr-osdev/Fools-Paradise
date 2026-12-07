/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - Physical Memory Manager -- pool-hash page allocator (Layer 1)
/  - TempleOS-style: two hash tables for O(1) page alloc/free
/      free_pag_hash[count]  -- exact-match for small counts (< PMM_EXACT_BUCKETS)
/      free_pag_hash2[order] -- power-of-2 order for large counts
/  - page_block_t embedded in first 24 bytes of free page runs (zero overhead)
/  - Replaces the bitmap allocator
/
*//*************************************************************************************/

#include "mm/pmm.h"
#include "arch/asm.h"
#include "dbg.h"
#include "stdlib/string.h"


/* ---- pool-hash state ---- */

static volatile uint8_t _pmm_lock = 0;

static inline uint64_t _pmm_lock_acquire(void)
{
    uint64_t flags = cpu_save_cli();
    while (__atomic_test_and_set(&_pmm_lock, __ATOMIC_ACQUIRE))
    {
        __asm__ volatile("pause");
    }
    return flags;
}

static inline void _pmm_lock_release(uint64_t flags)
{
    __atomic_clear(&_pmm_lock, __ATOMIC_RELEASE);
    cpu_restore_flags(flags);
}

static page_block_t *free_pag_hash[PMM_EXACT_BUCKETS];   /* exact: bucket[k] has blocks with count==k */
static page_block_t *free_pag_hash2[PMM_ORDER_BUCKETS];  /* order: bucket[o] has blocks with bsr(count)==o */
static uint64_t      _total_pages;
static uint64_t      _free_count;
static e820_entry_t  _usable_ram[170];
static uint32_t      _usable_ram_count;


/* ---- helpers ---- */

static inline uint64_t highest_set_bit(uint64_t v)
{
    return 63 - __builtin_clzll(v);
}

static inline void insert_block(page_block_t *blk)
{
    uint64_t count = blk->count;

    if (count < PMM_EXACT_BUCKETS)
    {
        blk->next = free_pag_hash[count];
        free_pag_hash[count] = blk;
    }
    else
    {
        uint64_t order = highest_set_bit(count);
        blk->next = free_pag_hash2[order];
        free_pag_hash2[order] = blk;
    }
}


/* ---- free pages (bulk) ---- */

void pmm_free_bulk(void *base, uint64_t count)
{
    if (count == 0 || ((uint64_t)base % PAGE_SIZE) != 0)
    {
        return;
    }

    uint64_t _flags = _pmm_lock_acquire();
    page_block_t *blk = (page_block_t *)base;
    blk->base  = (uint64_t)base;
    blk->count = count;

    insert_block(blk);
    _free_count += count;
    _pmm_lock_release(_flags);
}


/* ---- free single page ---- */

void pmm_free(void *page)
{
    pmm_free_bulk(page, 1);
}


/* ---- init from E820 ---- */

/* simple insertion sort for sanitized E820 entries by base address */
static void sort_e820(e820_entry_t *entries, uint32_t count)
{
    for (uint32_t i = 1; i < count; i++)
    {
        e820_entry_t key = entries[i];
        uint32_t j = i;
        while (j > 0 && entries[j - 1].base > key.base)
        {
            entries[j] = entries[j - 1];
            j--;
        }
        entries[j] = key;
    }
}

void pmm_init(uint64_t kernel_end, e820_entry_t *e820, uint32_t e820_count)
{
    memset(free_pag_hash,  0, sizeof(free_pag_hash));
    memset(free_pag_hash2, 0, sizeof(free_pag_hash2));
    _total_pages      = 0;
    _free_count       = 0;
    _usable_ram_count = 0;

    /* sanitize: filter non-usable and zero-length, clamp to 32GB ceiling */
    e820_entry_t clean[170];
    uint32_t clean_count = 0;

    for (uint32_t i = 0; i < e820_count && i < 170; i++)
    {
        if (e820[i].type != E820_TYPE_USABLE)
        {
            continue;
        }
        if (e820[i].length == 0)
        {
            continue;
        }

        uint64_t base = e820[i].base;
        uint64_t end  = base + e820[i].length;

        /* clamp to 32GB ceiling */
        if (base >= PMM_MAX_PHYS_BYTES)
        {
            continue;
        }
        if (end > PMM_MAX_PHYS_BYTES)
        {
            end = PMM_MAX_PHYS_BYTES;
        }

        clean[clean_count].base   = base;
        clean[clean_count].length = end - base;
        clean[clean_count].type   = E820_TYPE_USABLE;
        clean_count++;
    }

    /* sort by base address for overlap detection */
    sort_e820(clean, clean_count);

    /* merge overlapping regions */
    e820_entry_t merged[170];
    uint32_t merged_count = 0;

    for (uint32_t i = 0; i < clean_count; i++)
    {
        uint64_t base = clean[i].base;
        uint64_t end  = base + clean[i].length;

        if (merged_count > 0)
        {
            uint64_t prev_end = merged[merged_count - 1].base + merged[merged_count - 1].length;
            if (base <= prev_end)
            {
                /* overlapping or adjacent -- extend previous */
                if (end > prev_end)
                {
                    merged[merged_count - 1].length = end - merged[merged_count - 1].base;
                }
                continue;
            }
        }

        merged[merged_count] = clean[i];
        merged_count++;
    }

    uint32_t copy_count = merged_count;
    if (copy_count > 170)
    {
        copy_count = 170;
    }
    for (uint32_t i = 0; i < copy_count; i++)
    {
        _usable_ram[i] = merged[i];
    }
    _usable_ram_count = copy_count;

    /* find top of memory */
    uint64_t top = 0;
    for (uint32_t i = 0; i < merged_count; i++)
    {
        uint64_t end = merged[i].base + merged[i].length;
        if (end > top)
        {
            top = end;
        }
    }

    _total_pages = top / PAGE_SIZE;

    /* protect kernel + anything below kernel_end, and always protect first 1MB */
    uint64_t protected_end = PAGE_ALIGN_UP(kernel_end);
    if (protected_end < PMM_FIRST_MB)
    {
        protected_end = PMM_FIRST_MB;
    }

    /* insert free regions from sanitized E820 */
    for (uint32_t i = 0; i < merged_count; i++)
    {
        uint64_t base = PAGE_ALIGN_UP(merged[i].base);
        uint64_t end  = (merged[i].base + merged[i].length) & ~((uint64_t)PAGE_SIZE - 1);

        if (base < protected_end)
        {
            base = protected_end;
        }

        if (end <= base)
        {
            continue;
        }

        uint64_t count = (end - base) / PAGE_SIZE;
        pmm_free_bulk((void *)base, count);
    }

    dbg_serial("PMM:OK pool-hash top=");
    dbg_hex32((uint32_t)(top >> 20));
    dbg_serial("MB e820=");
    dbg_hex32(e820_count);
    dbg_serial(" clean=");
    dbg_hex32(merged_count);
    dbg_serial(" free=");
    dbg_hex32((uint32_t)_free_count);
    dbg_serial(" pages (");
    dbg_hex32((uint32_t)(_free_count * PAGE_SIZE / 1024));
    dbg_serial(" KB)\r\n");
}


/* ---- allocate one page ---- */

void *pmm_alloc(void)
{
    return pmm_alloc_pages(1);
}


/* ---- allocate N contiguous pages ---- */

static page_block_t *_pmm_take_low32_from_bucket(page_block_t **head, uint64_t need_bytes)
{
    page_block_t **pp = head;

    while (*pp)
    {
        page_block_t *blk = *pp;
        if (blk->base <= 0x100000000ULL && need_bytes <= 0x100000000ULL - blk->base)
        {
            *pp = blk->next;
            return blk;
        }
        pp = &blk->next;
    }

    return (0);
}

static void _pmm_split_remainder(page_block_t *blk, uint64_t count)
{
    if (blk->count > count)
    {
        uint64_t rem_base  = blk->base + count * PAGE_SIZE;
        uint64_t rem_count = blk->count - count;

        page_block_t *rem = (page_block_t *)rem_base;
        rem->base  = rem_base;
        rem->count = rem_count;
        insert_block(rem);
    }
}

void *pmm_alloc_pages(uint64_t count)
{
    if (count == 0)
    {
        return (0);
    }

    uint64_t _flags = _pmm_lock_acquire();

    /* try exact bucket */
    if (count < PMM_EXACT_BUCKETS && free_pag_hash[count])
    {
        page_block_t *blk = free_pag_hash[count];
        free_pag_hash[count] = blk->next;
        _free_count -= count;
        _pmm_lock_release(_flags);
        return (void *)blk->base;
    }

    /* try order buckets -- find smallest order >= count */
    uint64_t order = highest_set_bit(count);
    if ((1ULL << order) < count)
    {
        order++;
    }

    for (uint64_t o = order; o < PMM_ORDER_BUCKETS; o++)
    {
        if (!free_pag_hash2[o])
        {
            continue;
        }

        page_block_t *blk = free_pag_hash2[o];
        free_pag_hash2[o] = blk->next;

        /* split remainder back into pool if block is larger than needed */
        _pmm_split_remainder(blk, count);

        _free_count -= count;
        _pmm_lock_release(_flags);
        return (void *)blk->base;
    }

    /* also scan exact buckets > count for a usable block */
    for (uint64_t b = count + 1; b < PMM_EXACT_BUCKETS; b++)
    {
        if (!free_pag_hash[b])
        {
            continue;
        }

        page_block_t *blk = free_pag_hash[b];
        free_pag_hash[b] = blk->next;

        /* split remainder */
        _pmm_split_remainder(blk, count);

        _free_count -= count;
        _pmm_lock_release(_flags);
        return (void *)blk->base;
    }

    _pmm_lock_release(_flags);
    return (0);
}


/* ---- allocate N contiguous pages below 4 GiB (32-bit DMA) ---- */

void *pmm_alloc_pages_low32(uint64_t count)
{
    if (count == 0 || count > (0x100000000ULL / PAGE_SIZE))
    {
        return (0);
    }

    uint64_t need_bytes = count * PAGE_SIZE;
    uint64_t _flags = _pmm_lock_acquire();
    page_block_t *blk = (0);

    /* try exact bucket */
    if (count < PMM_EXACT_BUCKETS)
    {
        blk = _pmm_take_low32_from_bucket(&free_pag_hash[count], need_bytes);
    }

    /* try order buckets >= count */
    if (!blk)
    {
        uint64_t order = highest_set_bit(count);
        if ((1ULL << order) < count)
        {
            order++;
        }

        for (uint64_t o = order; o < PMM_ORDER_BUCKETS; o++)
        {
            blk = _pmm_take_low32_from_bucket(&free_pag_hash2[o], need_bytes);
            if (blk)
            {
                break;
            }
        }
    }

    /* scan exact buckets > count */
    if (!blk)
    {
        for (uint64_t b = count + 1; b < PMM_EXACT_BUCKETS; b++)
        {
            blk = _pmm_take_low32_from_bucket(&free_pag_hash[b], need_bytes);
            if (blk)
            {
                break;
            }
        }
    }

    if (blk)
    {
        _pmm_split_remainder(blk, count);
        _free_count -= count;
        _pmm_lock_release(_flags);
        return (void *)blk->base;
    }

    _pmm_lock_release(_flags);
    return (0);
}


/* ---- count free pages (O(1)) ---- */

uint64_t pmm_free_pages(void)
{
    return __atomic_load_n(&_free_count, __ATOMIC_RELAXED);
}


/* ---- total pages tracked ---- */

uint64_t pmm_total_pages(void)
{
    return _total_pages;
}


/* ---- check if physical range lies within usable E820 RAM ---- */

bool pmm_is_ram_range(uint64_t phys_addr, uint64_t byte_len)
{
    if (byte_len == 0)
    {
        return false;
    }

    uint64_t end = phys_addr + byte_len;
    if (end < phys_addr)
    {
        return false;
    }

    for (uint32_t i = 0; i < _usable_ram_count; i++)
    {
        uint64_t rbase = _usable_ram[i].base;
        uint64_t rend  = rbase + _usable_ram[i].length;
        if (phys_addr >= rbase && end <= rend)
        {
            return true;
        }
    }

    return false;
}
