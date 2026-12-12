/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - ATA PIO driver -- 28-bit LBA, primary bus only
/  - Provides sector-level read/write for the kernel
/
*//*************************************************************************************/

#ifndef ATA_H
#define ATA_H

#include <stdint.h>

#define STORAGE_MAX_DEVICES       8
#define STORAGE_DEVICE_NAME_MAX  24
#define STORAGE_DEVICE_NONE      (-1)

enum {
    STORAGE_KIND_ATA_PIO = 1,
    STORAGE_KIND_AHCI,
    STORAGE_KIND_USB_MSC,
    STORAGE_KIND_OTHER
};

/* ---- storage abstraction layer ---- */
typedef struct {
    int (*read_sectors)(uint32_t lba, uint8_t count, void *buf);
    int (*write_sectors)(uint32_t lba, uint8_t count, const void *buf);
    uint64_t (*sector_count)(void);
} storage_ops_t;

const storage_ops_t *storage_get_ops(void);
void                 storage_set_ops(const storage_ops_t *ops);
uint64_t             storage_get_sector_count(void);
uint64_t             ata_identify_sector_count(const uint16_t identify_words[256]);
int                  storage_register_device(const storage_ops_t *ops, const char *name,
                                              uint8_t kind, int removable);
int                  storage_get_device_count(void);
int                  storage_get_active_device(void);
int                  storage_get_boot_device(void);
int                  storage_get_device_info(int index, char *name, uint32_t name_cap,
                                              uint8_t *kind, int *removable,
                                              int *ready, uint64_t *sector_count);
int                  storage_find_device_by_geometry(uint64_t sector_count,
                                                     uint32_t sector_size);
int                  storage_select_device(int index);
void                 storage_mark_boot_device(int index);

/* ---- storage write fence ----
 * Every write to the active backend goes through storage_write_sectors(),
 * which refuses anything outside the armed window. The filesystem arms the
 * window (its own partition) once it has validated its superblock; until
 * then, and after a failed mount, writes are refused (fail closed).
 * (0, 0) disarms. A count of 0 means 256 sectors; the wrapper splits that
 * request so backend drivers never receive the ambiguous zero count. */
int  storage_read_sectors(uint32_t lba, uint8_t count, void *buf);
void storage_set_write_window(uint32_t first_lba, uint32_t sector_count);
void storage_set_read_only(int read_only);
int  storage_is_read_only(void);
int  storage_write_sectors(uint32_t lba, uint8_t count, const void *buf);

/* ---- ATA PIO driver ---- */
int  ata_read_sectors(uint32_t lba, uint8_t count, void *buf);
int  ata_write_sectors(uint32_t lba, uint8_t count, const void *buf);
uint64_t ata_pio_sector_count(void);

#endif /* ATA_H */
