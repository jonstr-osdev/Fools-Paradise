/*************************************************************************************//*
/
/ JON-STR 03-21-2026
/  - MTRR (Memory Type Range Registers) configuration
/  - Sets write-combining for VBE framebuffer to improve blit throughput
/
*//*************************************************************************************/

#include "arch/mtrr.h"
#include "arch/asm.h"
#include "dbg.h"

#define IA32_MTRRCAP        0xFE
#define IA32_MTRR_DEF_TYPE  0x2FF
#define IA32_MTRR_PHYS_BASE0 0x200
#define IA32_MTRR_PHYS_MASK0 0x201

#define MTRR_TYPE_UC  0
#define MTRR_TYPE_WC  1
#define MTRR_TYPE_WB  6

#define MTRR_DEF_TYPE_ENABLE (1ULL << 11)
#define MTRR_MASK_VALID      (1ULL << 11)

#define CR0_CD (1ULL << 30)
#define CR0_NW (1ULL << 29)

/* 36-bit physical address mask fallback (covers 64 GB) */
#define PHYS_ADDR_MASK_DFT 0xFFFFFFFFFULL

static uint8_t  _vcnt;
static uint8_t  _wc_supported;
static uint64_t _phys_addr_mask = PHYS_ADDR_MASK_DFT;

static uint64_t next_power_of_2(uint64_t v)
{
    if (v <= 1)
    {
        return 1;
    }
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    v |= v >> 32;
    v++;
    return v;
}

void mtrr_init(void)
{
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1));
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

    dbg_serial("MTRR:INIT vcnt=");
    dbg_hex32(_vcnt);
    dbg_serial("\r\n");

    uint64_t def_type = cpu_rdmsr(IA32_MTRR_DEF_TYPE);
    dbg_serial("MTRR:DEF_TYPE=");
    dbg_hex64(def_type);
    dbg_serial("\r\n");

    for (uint8_t i = 0; i < _vcnt; i++)
    {
        uint64_t base = cpu_rdmsr(IA32_MTRR_PHYS_BASE0 + i * 2);
        uint64_t mask = cpu_rdmsr(IA32_MTRR_PHYS_MASK0 + i * 2);

        if (mask & MTRR_MASK_VALID)
        {
            dbg_serial("MTRR[");
            dbg_hex32(i);
            dbg_serial("] base=");
            dbg_hex64(base);
            dbg_serial(" mask=");
            dbg_hex64(mask);
            dbg_serial("\r\n");
        }
    }
}

void mtrr_set_wc(uint64_t phys_base, uint64_t size)
{
    if (_vcnt == 0 || !_wc_supported || phys_base == 0 || size == 0)
    {
        dbg_serial("MTRR:WC skip (unsupported, base=0, or size=0)\r\n");
        return;
    }

    if (phys_base + size < phys_base)
    {
        return;
    }

    uint64_t cur = phys_base & ~0xFFFULL;
    uint64_t end = (phys_base + size + 0xFFFULL) & ~0xFFFULL;
    if (cur == 0 || end <= cur)
    {
        return;
    }

    uint64_t base_vals[16];
    uint64_t mask_vals[16];
    int      slots[16];
    int      prog_count = 0;
    uint8_t  scan_slot  = 0;

    while (cur < end && prog_count < 16)
    {
        uint64_t rem      = end - cur;
        uint64_t cur_aln  = cur & (0ULL - cur);
        uint64_t rem_pow2 = next_power_of_2(rem);
        uint64_t blk_size = (rem_pow2 <= cur_aln) ? rem_pow2 : cur_aln;

        int8_t slot = -1;
        while (scan_slot < _vcnt)
        {
            uint64_t mask = cpu_rdmsr(IA32_MTRR_PHYS_MASK0 + scan_slot * 2);
            if (!(mask & MTRR_MASK_VALID))
            {
                slot = (int8_t)scan_slot;
                scan_slot++;
                break;
            }
            scan_slot++;
        }

        if (slot < 0)
        {
            break;
        }

        base_vals[prog_count] = (cur & _phys_addr_mask & ~0xFFFULL) | MTRR_TYPE_WC;
        mask_vals[prog_count] = (~(blk_size - 1) & _phys_addr_mask & ~0xFFFULL) | MTRR_MASK_VALID;
        slots[prog_count]     = slot;
        prog_count++;

        dbg_serial("MTRR:WC base=");
        dbg_hex64(cur);
        dbg_serial(" size=");
        dbg_hex64(blk_size);
        dbg_serial("\r\n");

        cur += blk_size;
    }

    if (prog_count == 0)
    {
        dbg_serial("MTRR:WC no free slot\r\n");
        return;
    }

    /* Intel SDM Vol 3A, 12.11.7.1 -- MTRR programming procedure */
    uint64_t flags = cpu_save_cli();

    /* step 1: set CR0.CD, clear CR0.NW */
    uint64_t cr0 = cpu_read_cr0();
    cpu_write_cr0((cr0 | CR0_CD) & ~CR0_NW);

    /* step 2: flush caches */
    cpu_wbinvd();

    /* step 3: disable MTRRs */
    uint64_t def_type = cpu_rdmsr(IA32_MTRR_DEF_TYPE);
    cpu_wrmsr(IA32_MTRR_DEF_TYPE, def_type & ~MTRR_DEF_TYPE_ENABLE);

    /* step 4: program the MTRR pair */
    for (int i = 0; i < prog_count; i++)
    {
        cpu_wrmsr(IA32_MTRR_PHYS_BASE0 + (uint32_t)slots[i] * 2, base_vals[i]);
        cpu_wrmsr(IA32_MTRR_PHYS_MASK0 + (uint32_t)slots[i] * 2, mask_vals[i]);
    }

    /* step 5: flush caches again */
    cpu_wbinvd();

    /* step 6: re-enable MTRRs */
    cpu_wrmsr(IA32_MTRR_DEF_TYPE, def_type | MTRR_DEF_TYPE_ENABLE);

    /* step 7: restore CR0 */
    cpu_write_cr0(cr0);

    cpu_restore_flags(flags);

    for (int i = 0; i < prog_count; i++)
    {
        dbg_serial("MTRR:WC slot=");
        dbg_hex32((uint32_t)slots[i]);
        dbg_serial(" base_msr=");
        dbg_hex64(base_vals[i]);
        dbg_serial(" mask_msr=");
        dbg_hex64(mask_vals[i]);
        dbg_serial("\r\n");
    }
}
