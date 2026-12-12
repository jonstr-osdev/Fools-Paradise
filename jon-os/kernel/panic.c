/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Kernel panic -- visible crash screen + serial dump + halt
/
*//*************************************************************************************/

#include "panic.h"
#include "video/console.h"
#include "video/compositor.h"
#include "video/color.h"
#include "arch/asm.h"
#include "arch/io.h"
#include "dbg.h"
#include "fs/fpfs.h"

static volatile int _panicking = 0;

void panic(const char *msg)
{
    cpu_cli();

    if (_panicking)
    {
        for (;;)
        {
            cpu_hlt();
        }
    }
    _panicking = 1;

    uint64_t rsp_val, rbp_val, cr2_val;
    void *rip_val = __builtin_return_address(0);
    __asm__ volatile("mov %0, rsp" : "=r"(rsp_val));
    __asm__ volatile("mov %0, rbp" : "=r"(rbp_val));
    __asm__ volatile("mov %0, cr2" : "=r"(cr2_val));

    con_set_fg(COL_WHITE);
    con_set_bg(COL_RED);
    con_puts("\n\n *** KERNEL PANIC ***\n ");
    con_puts(msg);
    con_puts("\n\n System halted.\n");
    con_set_bg(COL_BLACK);

    dbg_printf("===PANIC:BEGIN===\r\n");
    dbg_printf("PANIC: %s\r\n", msg);
    dbg_printf("  RIP="); dbg_hex64((uint64_t)rip_val);
    dbg_printf("  RSP="); dbg_hex64(rsp_val);
    dbg_printf("  RBP="); dbg_hex64(rbp_val);
    dbg_printf("  CR2="); dbg_hex64(cr2_val);
    dbg_serial("\r\n");
    dbg_printf("===PANIC:END===\r\n");

    if (!fpfs_is_read_only())
    {
        fpfs_dirent_t ent;
        const fpfs_super_t *sb = fpfs_get_super();
        if (sb && fpfs_resolve_path("/logs/klog.log", sb->root_dir_lba,
                                    sb->root_dir_secs, &ent) == 0 &&
            !(ent.flags & FPFS_FLAG_DIR) && ent.size > 0)
        {
            static uint8_t panic_buf[4096];
            uint32_t cap = (ent.size < sizeof(panic_buf)) ? ent.size : (uint32_t)sizeof(panic_buf);
            uint32_t got = dbg_ring_tail(panic_buf, cap);
            if (got > 0)
            {
                (void)fpfs_write_at(&ent, 0, panic_buf, got);
            }
        }
    }

    con_render();
    compositor_present_now();

    for (;;)
    {
        cpu_hlt();
    }
}

void isa_debug_exit(uint64_t code)
{
    outd(0xF4, (uint32_t)(code & 0xFF));
}
