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
#include "sys/plug.h"
#include "sys/hook.h"
#include "lang/lang.h"
#include "fs/fpfs.h"
#include "arch/asm.h"
#include "arch/mtrr.h"
#include "arch/acpi.h"
#include "arch/smp.h"
#include "drivers/ahci.h"
#include "drivers/ata.h"
#include "drivers/hda.h"
#include "drivers/bga.h"
#include "drivers/serial.h"
#include "drivers/xhci.h"
#include "drivers/usb.h"

#define PIT_INIT_HZ             500
#define TOPBAR_ROWS             1       /* rows reserved for status bar */
#define SECS_PER_HOUR           3600
#define SECS_PER_MINUTE         60

static vbe_info_t *vbe_boot_info = NULL;

static void select_bios_boot_storage(const boot_info_t *info)
{
    if (!info || !info->boot_drive_valid)
    {
        return; /* Multiboot and older boot paths keep the existing backend default. */
    }

    const uint8_t *params = info->drive_params;
    uint16_t bytes_per_sector = (uint16_t)params[24] | ((uint16_t)params[25] << 8);
    uint64_t sectors = 0;
    for (int i = 7; i >= 0; i--)
    {
        sectors = (sectors << 8) | params[16 + i];
    }

    int index = (params[0] >= 26 && sectors != 0)
        ? storage_find_device_by_geometry(sectors, bytes_per_sector)
        : STORAGE_DEVICE_NONE;
    if (index == STORAGE_DEVICE_NONE || storage_select_device(index) != 0)
    {
        dbg_serial("STORAGE: BIOS media geometry sectors=");
        dbg_hex32((uint32_t)(sectors >> 32));
        dbg_hex32((uint32_t)sectors);
        dbg_serial(" bytes-per-sector=");
        dbg_hex32(bytes_per_sector);
        dbg_serial(" inventory:");
        for (int i = 0; i < storage_get_device_count(); i++)
        {
            uint64_t found_sectors = 0;
            (void)storage_get_device_info(i, (0), 0, (0), (0), (0), &found_sectors);
            dbg_serial(" [");
            dbg_hex32((uint32_t)i);
            dbg_serial(" ");
            dbg_hex32((uint32_t)(found_sectors >> 32));
            dbg_hex32((uint32_t)found_sectors);
            dbg_serial("]");
        }
        dbg_serial("\r\n");
        dbg_serial("STORAGE: BIOS boot drive could not be matched uniquely; disabling default disk\r\n");
        storage_set_ops((0));
        return;
    }

    storage_mark_boot_device(index);
    dbg_serial("STORAGE: selected BIOS boot drive backend index ");
    dbg_hex32((uint32_t)index);
    dbg_serial("\r\n");
}

uint32_t get_framebuffer(void)
{
    return vbe_boot_info->fb_addr;
}

/* ---- kernel entry ---- */

void kmain(boot_info_t *boot_info)
{
    serial_init();
    dbg_serial("KMAIN:ALIVE\r\n");

    cpu_simd_init_bsp();
    cpu_pstate_init_bsp();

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
    con_puts("Boot: init input/USB...\n");
    input_detect_and_init();

    /* AHCI -- if found, replaces ATA PIO as storage backend */
    con_puts("Boot: init AHCI/storage...\n");
    ahci_init();

    /* If BIOS booted from a uniquely identifiable disk, make it the FPFS default. */
    select_bios_boot_storage(boot_info);

    /* Intel HD Audio */
    hda_init();

    /* Bochs VGA DISPI -- display invalidation + double-buffering */
    bga_init(vbe_boot_info->width, vbe_boot_info->height, vbe_boot_info->pitch);

    /* MTRR / PAT: mark full active framebuffer (both pages if double-buffered) WC
       BEFORE smp_init() so every AP inherits identical PAT=WC mappings. */
    mtrr_init();
    {
        uint64_t fb_size = (uint64_t)vbe_boot_info->pitch * vbe_boot_info->height;
        uint64_t wc_size = bga_double_buffered() ? (fb_size * 2ULL) : fb_size;
        mtrr_set_wc((uint64_t)vbe_boot_info->fb_addr, wc_size);
    }

    /* language subsystem */
    lang_init();

    /* unified 1024-slot plugin registry & kernel hook bus */
    hook_init();
    plug_init();

    /* filesystem */
    fpfs_init();

    /* multitasking */
    task_init();

    /* SMP: set up per-CPU state, start APs */
    smp_init();

    /* APIC timer: 2 ms periodic for sub-frame sleeper wakeups (10 ms sub-divided
       for preemptive scheduling, console tick, and CPU accounting). */
    if (apic_available())
    {
        apic_timer_start(2, 1);
    }

    /* spawn Fool -- the only process kmain owns */
    task_create("Fool", fool_entry);

    if (xhci_is_alive())
    {
        task_create("USBHotplug", usb_hotplug_entry);
    }

    dbg_serial("KMAIN:IDLE\r\n");

    /* kernel task 0: idle loop -- just yield and halt */
    for (;;)
    {
        task_yield();
        cpu_hlt();
    }
}
