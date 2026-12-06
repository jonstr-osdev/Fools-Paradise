/*************************************************************************************//*
/
/ JON-STR 03-07-2026
/  - "64 bits of freedom"
/  - Kernel entry: hardware init, spawn Fool, become idle task
/
*//*************************************************************************************/


#include "video/console.h"
#include "arch/idt.h"
#include "arch/pit.h"
#include "arch/rtc.h"
#include "arch/apic.h"
#include "arch/tss.h"
#include "drivers/input.h"
#include "video/cursor.h"
#include "video/compositor.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "stdlib/stdio.h"
#include "dbg.h"
#include "boot_info.h"
#include "video/color.h"
#include "mm/pmm.h"
#include "task/task.h"
#include "proc/fool.h"
#include "lang/lang.h"
#include "fs/fpfs.h"
#include "arch/asm.h"
#include "arch/mtrr.h"
#include "arch/acpi.h"
#include "arch/smp.h"
#include "drivers/ahci.h"
#include "drivers/hda.h"
#include "drivers/bga.h"
#include "drivers/serial.h"

#define PIT_INIT_HZ             500
#define TOPBAR_ROWS             1       /* rows reserved for status bar */
#define SECS_PER_HOUR           3600
#define SECS_PER_MINUTE         60

static vbe_info_t *vbe_boot_info = NULL;

uint32_t get_framebuffer(void)
{
    return vbe_boot_info->fb_addr;
}

/* ---- kernel entry ---- */

void kmain(boot_info_t *boot_info)
{
    serial_init();
    dbg_serial("KMAIN:ALIVE\r\n");

    vbe_boot_info = &boot_info->vbe;

    dbg_serial("FB: ");
    dbg_hex32(vbe_boot_info->fb_addr);
    dbg_serial(" ");
    dbg_hex32(vbe_boot_info->width);
    dbg_serial("x");
    dbg_hex32(vbe_boot_info->height);
    dbg_serial(" pitch=");
    dbg_hex32(vbe_boot_info->pitch);
    dbg_serial("\r\n");

    /* framebuffer console */
    con_init((uint8_t *)(uint64_t) vbe_boot_info->fb_addr, vbe_boot_info->pitch, vbe_boot_info->width, vbe_boot_info->height);
    con_clear();
    con_set_reserved_top(TOPBAR_ROWS);                  /* row 0 = status bar */

    /* heap */
    mem_init(boot_info);

    /* compositor + canvases (needs heap for canvas buffers) */
    compositor_init((uint8_t *)(uint64_t) vbe_boot_info->fb_addr,
                    vbe_boot_info->pitch,
                    vbe_boot_info->width,
                    vbe_boot_info->height);
    compositor_create_system_canvases();
    con_set_canvas(compositor_get_console());

    /* MTRR: mark framebuffer write-combining for faster blits */
    mtrr_init();
    {
        uint64_t fb_size = (uint64_t)vbe_boot_info->pitch * vbe_boot_info->height;
        mtrr_set_wc((uint64_t)vbe_boot_info->fb_addr, fb_size);
    }

    /* interrupts + TSS */
    idt_init();
    tss_init();
    pit_init(PIT_INIT_HZ);                              /* -- 500 Hz tick (2 ms timer resolution) */
    cursor_init(compositor_get_cursor());

    /* enable interrupts */
    cpu_sti();

    /* APIC timer -- detect, enable, calibrate (needs interrupts enabled) */
    apic_init();

    /* ACPI tables -- scan for RSDP, parse MADT for CPU enumeration */
    acpi_init();

    /* seed PRNG from RTC seconds -- cheap entropy */
    {
        rtc_time_t rtc;
        rtc_read(&rtc);
        srand(rtc.hour * SECS_PER_HOUR + rtc.minute * SECS_PER_MINUTE + rtc.second);
    }

    /* input detection: keyboard always, USB mouse primary, PS/2 fallback */
    input_detect_and_init();

    /* AHCI -- if found, replaces ATA PIO as storage backend */
    ahci_init();

    /* Intel HD Audio */
    hda_init();

    /* Bochs VGA DISPI -- display invalidation + double-buffering */
    bga_init(vbe_boot_info->width, vbe_boot_info->height, vbe_boot_info->pitch);

    /* language subsystem */
    lang_init();

    /* filesystem */
    fpfs_init();

    /* multitasking */
    task_init();

    /* SMP: set up per-CPU state, start APs */
    smp_init();

    /* APIC timer: 10 ms periodic for preemptive scheduling + CPU accounting */
    if (apic_available())
    {
        apic_timer_start(10, 1);
    }

    /* spawn Fool -- the only process kmain owns */
    task_create("Fool", fool_entry);

    dbg_serial("KMAIN:IDLE\r\n");

    /* kernel task 0: idle loop -- just yield and halt */
    for (;;)
    {
        task_yield();
        cpu_hlt();
    }
}
