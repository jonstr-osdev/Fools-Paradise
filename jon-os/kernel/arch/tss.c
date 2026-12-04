/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - TSS setup: populate struct, patch GDT descriptor, load via LTR
/  - GDT already has a 16-byte TSS descriptor at offset 0x28 (boot/gdt.asm)
/    with base = 0 -- we patch in the real address at runtime
/
*//*************************************************************************************/

#include "arch/tss.h"
#include "arch/gdt.h"
#include "stdlib/string.h"
#include "dbg.h"

static tss64_t tss;


void tss_init(void)
{
    memset(&tss, 0, sizeof(tss));

    /* IOPB offset = sizeof(TSS) means "no I/O permission bitmap" */
    tss.iopb_offset = sizeof(tss64_t);

    /* ---- patch GDT TSS descriptor with our TSS address ---- */

    /* read GDTR to find the live GDT base */
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) gdtr;

    __asm__ volatile("sgdt %0" : "=m"(gdtr));

    uint8_t *desc = (uint8_t *)(gdtr.base + GDT64_TSS_SEG);
    uint64_t addr = (uint64_t)&tss;

    /* 16-byte TSS descriptor layout:
     *   [0-1]  limit low        (already 0x0067)
     *   [2-3]  base [15:0]
     *   [4]    base [23:16]
     *   [5]    access byte      (already 0x89)
     *   [6]    flags+limit high (already 0x00)
     *   [7]    base [31:24]
     *   [8-11] base [63:32]
     *   [12-15] reserved
     */
    desc[2]  = (uint8_t)(addr);
    desc[3]  = (uint8_t)(addr >> 8);
    desc[4]  = (uint8_t)(addr >> 16);
    desc[7]  = (uint8_t)(addr >> 24);
    desc[8]  = (uint8_t)(addr >> 32);
    desc[9]  = (uint8_t)(addr >> 40);
    desc[10] = (uint8_t)(addr >> 48);
    desc[11] = (uint8_t)(addr >> 56);

    /* load TSS register */
    __asm__ volatile("ltr %w0" : : "r"((uint16_t)GDT64_TSS_SEG));

    dbg_serial("TSS:OK base=");
    dbg_hex64(addr);
    dbg_serial("\r\n");
}


void tss_set_rsp0(uint64_t rsp0)
{
    tss.rsp0 = rsp0;
}
