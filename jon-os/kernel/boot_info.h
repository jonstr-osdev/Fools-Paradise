/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Boot info block -- matches layout written by boot16.asm at 0x70000
/  - See constants.asm for the definitive memory map
/
*//*************************************************************************************/

#ifndef BOOT_INFO_H
#define BOOT_INFO_H

#include <stdint.h>
#include "drivers/vbe_info.h"

/* E820 memory map entry (ACPI 3.0, 24 bytes) */
typedef struct {
    uint64_t  base;
    uint64_t  length;
    uint32_t  type;             /* 1=usable, 2=reserved, 3=ACPI reclaim, ... */
    uint32_t  ext_attr;         /* ACPI 3.0 extended attributes */
} __attribute__((packed)) e820_entry_t;

/*
 * Full boot info block -- identity-mapped at BOOT_INFO_BASE (0x70000).
 *
 *   offset   field
 *   ------   -----
 *   0x0000   E820 entries  (up to 170 x 24 bytes = 4080 bytes)
 *   0x1000   E820 count    (u32)
 *   0x1004   (padding)
 *   0x1010   VBE mode info (vbe_info_t, 13 bytes)
 *   0x101D   BIOS boot drive number (u8) and valid flag (u8)
 *   0x2000   drive params  (30 bytes, raw INT 13h AH=48h result)
 */
typedef struct {
    e820_entry_t   e820[170];               /* 0x0000 -- 170 * 24 = 4080 */
    uint8_t        _pad0[16];               /* fill to 0x1000 */
    uint32_t       e820_count;              /* 0x1000 */
    uint8_t        _pad1[12];               /* fill to 0x1010 */
    vbe_info_t     vbe;                     /* 0x1010 -- 13 bytes (see vbe_info.h) */
    uint8_t        boot_drive;              /* 0x101D -- BIOS DL when valid */
    uint8_t        boot_drive_valid;        /* 0x101E -- zero for Multiboot */
    uint8_t        _pad2[0x2000 - 0x101F];  /* fill to 0x2000 */
    uint8_t        drive_params[30];        /* 0x2000 */
} __attribute__((packed)) boot_info_t;
_Static_assert(__builtin_offsetof(boot_info_t, e820_count) == 0x1000, "e820_count must be at 0x1000");
_Static_assert(__builtin_offsetof(boot_info_t, vbe) == 0x1010, "vbe must be at 0x1010");
_Static_assert(__builtin_offsetof(boot_info_t, boot_drive) == 0x101D, "boot_drive must be at 0x101D");
_Static_assert(__builtin_offsetof(boot_info_t, boot_drive_valid) == 0x101E, "boot_drive_valid must be at 0x101E");
_Static_assert(__builtin_offsetof(boot_info_t, drive_params) == 0x2000, "drive_params must be at 0x2000");

#endif /* BOOT_INFO_H */
