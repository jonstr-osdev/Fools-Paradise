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

/* ---- storage abstraction layer ---- */
typedef struct {
    int (*read_sectors)(uint32_t lba, uint8_t count, void *buf);
    int (*write_sectors)(uint32_t lba, uint8_t count, const void *buf);
} storage_ops_t;

const storage_ops_t *storage_get_ops(void);
void                 storage_set_ops(const storage_ops_t *ops);

/* ---- ATA PIO driver ---- */
int  ata_read_sectors(uint32_t lba, uint8_t count, void *buf);
int  ata_write_sectors(uint32_t lba, uint8_t count, const void *buf);

#endif /* ATA_H */
