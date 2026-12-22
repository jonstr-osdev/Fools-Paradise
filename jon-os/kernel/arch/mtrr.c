/*************************************************************************************//*
/
/ JON-STR 03-21-2026
/  - MTRR / PAT write-combining setup for the linear framebuffer
/  - Prefers PAT=WC (overrides BIOS UC MTRRs without consuming variable MTRR slots)
/
*//*************************************************************************************/

#include "arch/mtrr.h"
#include "arch/asm.h"
#include "include/export.h"
#include "mm/pmm.h"
#include "stdlib/string.h"
#include "dbg.h"

#define IA32_MTRRCAP        0xFE
#define IA32_MTRR_DEF_TYPE  0x2FF
#define IA32_MTRR_PHYS_BASE0 0x200
#define IA32_MTRR_PHYS_MASK0 0x201
#define IA32_PAT_MSR        0x277

#define MTRR_TYPE_WC         1
#define MTRR_DEF_TYPE_ENABLE (1ULL << 11)
#define MTRR_MASK_VALID      (1ULL << 11)
#define CR0_CD               (1ULL << 30)
#define CR0_NW               (1ULL << 29)

#define PT_PRESENT           (1ULL << 0)
#define PT_RW                (1ULL << 1)
#define PT_USER              (1ULL << 2)
#define PT_PWT               (1ULL << 3)
#define PT_PCD               (1ULL << 4)
#define PT_PAT_4K            (1ULL << 7)
#define PT_PS                (1ULL << 7)
#define PT_PAT_LARGE         (1ULL << 12)
#define PT_NX                (1ULL << 63)
#define PT_ADDR_MASK         0x000FFFFFFFFFF000ULL
#define PHYS_ADDR_MASK_DFT   0xFFFFFFFFFULL

static uint8_t  _vcnt;
static uint8_t  _wc_supported;
static uint64_t _phys_addr_mask = PHYS_ADDR_MASK_DFT;
static uint8_t  _pat_supported;
static uint8_t  _pat_wc_active;
static uint64_t _pat_msr_wc;
static int      _mtrr_prog_count;
static int      _mtrr_prog_slots[16];
static uint64_t _mtrr_prog_base[16];
static uint64_t _mtrr_prog_mask[16];

/* Largest power of 2 <= v (never overshoots the requested physical range). */
static uint64_t prev_power_of_2(uint64_t v)
{
    if (v <= 1)
    {
        return v;
    }
    uint64_t p = 1ULL << 63;
    while (p > v)
    {
        p >>= 1;
    }
    return p;
}

static uint64_t *_pt_alloc_zero(void)
{
    uint64_t *pt = (uint64_t *)pmm_alloc_pages(1);
    if (pt)
    {
        memset(pt, 0, PAGE_SIZE);
    }
    return pt;
}

void mtrr_init(void)
{
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1));
    _pat_supported = (uint8_t)((edx >> 16) & 1U);
    if (!(edx & (1U << 12)))
    {
        _vcnt = 0;
        _wc_supported = 0;
        dbg_serial("MTRR:NOT PRESENT\r\n");
        return;
    }

    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0x80000000U));
    if (eax >= 0x80000008U)
    {
        __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0x80000008U));
        uint8_t phys_bits = (uint8_t)(eax & 0xFF);
        if (phys_bits >= 32 && phys_bits <= 52)
        {
            _phys_addr_mask = (phys_bits == 52) ? 0xFFFFFFFFFFFFFULL : ((1ULL << phys_bits) - 1ULL);
        }
    }

    uint64_t cap = cpu_rdmsr(IA32_MTRRCAP);
    _vcnt = (uint8_t)(cap & 0xFF);
    _wc_supported = (uint8_t)((cap >> 10) & 1U);
    dbg_printf("MTRR:INIT vcnt=%u wc=%u pat=%u\r\n",
               _vcnt, _wc_supported, _pat_supported);
}

static uint32_t _pat_update_range_locked(uint64_t *pml4, uint64_t r_start, uint64_t r_end,
                                         uint64_t set_large, uint64_t set_4k, bool *oom)
{
    uint32_t updated = 0;
    uint64_t clear_large = PT_PWT | PT_PCD | PT_PAT_LARGE;
    uint64_t clear_4k    = PT_PWT | PT_PCD | PT_PAT_4K;

    for (uint64_t gb_base = (r_start & ~0x3FFFFFFFULL); gb_base < r_end; gb_base += 0x40000000ULL)
    {
        uint64_t pml4e = pml4[(gb_base >> 39) & 0x1FFULL];
        if (!(pml4e & PT_PRESENT))
        {
            continue;
        }
        uint64_t *pdpt = (uint64_t *)(uintptr_t)(pml4e & PT_ADDR_MASK);
        uint64_t pdpt_idx = (gb_base >> 30) & 0x1FFULL;
        if (!(pdpt[pdpt_idx] & PT_PRESENT))
        {
            continue;
        }
        uint64_t pdpte = pdpt[pdpt_idx];
        if (pdpte & PT_PS)
        {
            uint64_t *new_pd = _pt_alloc_zero();
            if (!new_pd)
            {
                *oom = true;
                return 0;
            }
            uint64_t perm = pdpte & (PT_PRESENT | PT_RW | PT_USER | PT_PWT | PT_PCD | PT_NX | PT_PAT_LARGE);
            for (uint64_t i = 0; i < 512; i++)
            {
                new_pd[i] = (gb_base + (i << 21)) | perm | PT_PS;
            }
            pdpt[pdpt_idx] = (uint64_t)(uintptr_t)new_pd | (pdpte & (PT_PRESENT | PT_RW | PT_USER));
        }

        uint64_t *pd = (uint64_t *)(uintptr_t)(pdpt[pdpt_idx] & PT_ADDR_MASK);
        uint64_t ov_start = (r_start > gb_base) ? r_start : gb_base;
        uint64_t gb_end = gb_base + 0x40000000ULL;
        uint64_t ov_end = (r_end < gb_end) ? r_end : gb_end;
        uint64_t mb_lo = (ov_start - gb_base) >> 21;
        uint64_t mb_hi = ((ov_end - 1ULL) - gb_base) >> 21;

        for (uint64_t m = mb_lo; m <= mb_hi; m++)
        {
            uint64_t pde = pd[m];
            if (!(pde & PT_PRESENT))
            {
                continue;
            }
            uint64_t mb_base = gb_base + (m << 21);
            uint64_t mb_end = mb_base + 0x200000ULL;
            if ((pde & PT_PS) && mb_base >= r_start && mb_end <= r_end)
            {
                pd[m] = (pde & ~clear_large) | set_large;
                updated++;
                continue;
            }
            if (pde & PT_PS)
            {
                uint64_t *new_pt = _pt_alloc_zero();
                if (!new_pt)
                {
                    *oom = true;
                    return 0;
                }
                uint64_t perm = pde & (PT_PRESENT | PT_RW | PT_USER | PT_PWT | PT_PCD | PT_NX);
                uint64_t old_pat = (pde & PT_PAT_LARGE) ? PT_PAT_4K : 0;
                for (uint64_t k = 0; k < 512; k++)
                {
                    uint64_t pg = mb_base + (k << 12);
                    if (pg >= r_start && pg < r_end)
                    {
                        new_pt[k] = pg | (perm & ~(PT_PWT | PT_PCD)) | set_4k;
                        updated++;
                    }
                    else
                    {
                        new_pt[k] = pg | perm | old_pat;
                    }
                }
                pd[m] = (uint64_t)(uintptr_t)new_pt | (pde & (PT_PRESENT | PT_RW | PT_USER));
                continue;
            }

            uint64_t *pt = (uint64_t *)(uintptr_t)(pde & PT_ADDR_MASK);
            uint64_t pg_lo = (ov_start > mb_base) ? ((ov_start - mb_base) >> 12) : 0;
            uint64_t pg_hi = (ov_end < mb_end) ? (((ov_end - 1ULL) - mb_base) >> 12) : 511;
            for (uint64_t k = pg_lo; k <= pg_hi; k++)
            {
                if (pt[k] & PT_PRESENT)
                {
                    pt[k] = (pt[k] & ~clear_4k) | set_4k;
                    updated++;
                }
            }
        }
    }

    return updated;
}

static bool _pat_set_fb_wc(uint64_t fb_start, uint64_t fb_end)
{
    if (!_pat_supported || fb_start >= fb_end || fb_end > PMM_MAX_PHYS_BYTES)
    {
        return false;
    }

    uint64_t cr3;
    __asm__ volatile("mov %0, cr3" : "=r"(cr3));
    uint64_t *pml4 = (uint64_t *)(uintptr_t)(cr3 & ~0xFFFULL);
    /* Program PAT entry 4 (PAT=1, PCD=0, PWT=0) to WC (0x01). */
    uint64_t pat_wc = (cpu_rdmsr(IA32_PAT_MSR) & ~(0xFFULL << 32)) | (0x01ULL << 32);
    uint64_t flags = cpu_save_cli();
    bool oom = false;
    uint32_t updated = _pat_update_range_locked(pml4, fb_start, fb_end,
                                                PT_PAT_LARGE, PT_PAT_4K, &oom);
    if (oom || updated == 0)
    {
        cpu_restore_flags(flags);
        return false;
    }

    cpu_wbinvd();
    cpu_wrmsr(IA32_PAT_MSR, pat_wc);
    __asm__ volatile("mov cr3, %0" :: "r"(cr3) : "memory");
    cpu_wbinvd();
    _pat_msr_wc = pat_wc;
    _pat_wc_active = 1;
    cpu_restore_flags(flags);

    dbg_serial("PAT:WC fb=");
    dbg_hex64(fb_start);
    dbg_serial("..");
    dbg_hex64(fb_end);
    dbg_serial("\r\n");
    return true;
}

bool mtrr_set_uc(uint64_t phys_base, uint64_t size)
{
    if (phys_base == 0 || size == 0 || phys_base + size < phys_base)
    {
        return false;
    }
    uint64_t r_start = phys_base & ~0xFFFULL;
    uint64_t r_end   = (phys_base + size + 0xFFFULL) & ~0xFFFULL;
    if (r_start == 0 || r_end <= r_start || r_end > PMM_MAX_PHYS_BYTES)
    {
        return false;
    }

    uint64_t cr3;
    __asm__ volatile("mov %0, cr3" : "=r"(cr3));
    uint64_t *pml4 = (uint64_t *)(uintptr_t)(cr3 & ~0xFFFULL);
    uint64_t flags = cpu_save_cli();
    bool oom = false;
    /* Architectural UC: PAT=0, PCD=1, PWT=1 (PAT index 3). */
    uint32_t updated = _pat_update_range_locked(pml4, r_start, r_end,
                                                PT_PCD | PT_PWT, PT_PCD | PT_PWT, &oom);
    if (oom || updated == 0)
    {
        cpu_restore_flags(flags);
        return false;
    }

    cpu_wbinvd();
    __asm__ volatile("mov cr3, %0" :: "r"(cr3) : "memory");
    cpu_restore_flags(flags);
    return true;
}
MOSL_EXPORT_SIG(mtrr_set_uc, "bool mtrr_set_uc(u64 phys_base, u64 size)");

static void _mtrr_program_slots(void)
{
    if (_mtrr_prog_count <= 0)
    {
        return;
    }

    uint64_t flags = cpu_save_cli();
    uint64_t cr0 = cpu_read_cr0();
    cpu_write_cr0((cr0 | CR0_CD) & ~CR0_NW);
    cpu_wbinvd();

    uint64_t def_type = cpu_rdmsr(IA32_MTRR_DEF_TYPE);
    cpu_wrmsr(IA32_MTRR_DEF_TYPE, def_type & ~MTRR_DEF_TYPE_ENABLE);
    for (int i = 0; i < _mtrr_prog_count; i++)
    {
        cpu_wrmsr(IA32_MTRR_PHYS_BASE0 + (uint32_t)_mtrr_prog_slots[i] * 2, _mtrr_prog_base[i]);
        cpu_wrmsr(IA32_MTRR_PHYS_MASK0 + (uint32_t)_mtrr_prog_slots[i] * 2, _mtrr_prog_mask[i]);
    }
    cpu_wbinvd();
    cpu_wrmsr(IA32_MTRR_DEF_TYPE, def_type | MTRR_DEF_TYPE_ENABLE);
    cpu_write_cr0(cr0);
    cpu_restore_flags(flags);
}

void mtrr_sync_ap(void)
{
    _mtrr_program_slots();
    if (_pat_wc_active)
    {
        uint64_t cr3;
        __asm__ volatile("mov %0, cr3" : "=r"(cr3));
        cpu_wbinvd();
        cpu_wrmsr(IA32_PAT_MSR, _pat_msr_wc);
        __asm__ volatile("mov cr3, %0" :: "r"(cr3) : "memory");
        cpu_wbinvd();
    }
}

void mtrr_set_wc(uint64_t phys_base, uint64_t size)
{
    if (phys_base == 0 || size == 0 || phys_base + size < phys_base)
    {
        return;
    }

    uint64_t cur = phys_base & ~0xFFFULL;
    uint64_t end = (phys_base + size + 0xFFFULL) & ~0xFFFULL;
    if (cur == 0 || end <= cur)
    {
        return;
    }

    if (_pat_set_fb_wc(cur, end) || _vcnt == 0 || !_wc_supported)
    {
        return;
    }

    /* Pre-PAT fallback: cover [cur, end) with non-overshooting power-of-two blocks. */
    int prog_count = 0;
    uint8_t scan = 0;
    while (cur < end && prog_count < 16)
    {
        uint64_t rem = end - cur;
        uint64_t cur_aln = cur & (0ULL - cur);
        uint64_t rem_pow2 = prev_power_of_2(rem);
        uint64_t blk = (rem_pow2 <= cur_aln) ? rem_pow2 : cur_aln;

        int slot = -1;
        while (scan < _vcnt)
        {
            if (!(cpu_rdmsr(IA32_MTRR_PHYS_MASK0 + scan * 2) & MTRR_MASK_VALID))
            {
                slot = scan++;
                break;
            }
            scan++;
        }
        if (slot < 0)
        {
            break;
        }
        _mtrr_prog_base[prog_count] = (cur & _phys_addr_mask & ~0xFFFULL) | MTRR_TYPE_WC;
        _mtrr_prog_mask[prog_count] = (~(blk - 1) & _phys_addr_mask & ~0xFFFULL) | MTRR_MASK_VALID;
        _mtrr_prog_slots[prog_count++] = slot;
        cur += blk;
    }
    _mtrr_prog_count = prog_count;
    _mtrr_program_slots();
}
