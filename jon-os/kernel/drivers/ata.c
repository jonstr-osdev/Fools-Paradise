/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - ATA PIO driver -- 28-bit LBA, primary bus, drive 0
/  - Blocking read/write via port I/O (no DMA, no IRQ)
/  - Sufficient for a floppy-sized disk image on QEMU IDE
/
*//*************************************************************************************/

#include "ata.h"
#include "../arch/io.h"
#include "../arch/pit.h"
#include "../dbg.h"

/* ---- storage abstraction ---- */

static const storage_ops_t ata_pio_ops = {
    .read_sectors  = ata_read_sectors,
    .write_sectors = ata_write_sectors,
};

static const storage_ops_t *active_ops = &ata_pio_ops;

const storage_ops_t *storage_get_ops(void)
{
    return active_ops;
}

void storage_set_ops(const storage_ops_t *ops)
{
    active_ops = ops;
}

/* ATA primary bus ports */
#define ATA_DATA        0x1F0
#define ATA_ERROR       0x1F1
#define ATA_SEC_COUNT   0x1F2
#define ATA_LBA_LO      0x1F3
#define ATA_LBA_MID     0x1F4
#define ATA_LBA_HI      0x1F5
#define ATA_DRIVE_HEAD  0x1F6
#define ATA_STATUS      0x1F7
#define ATA_CMD         0x1F7

/* ATA status bits */
#define ATA_SR_BSY      0x80
#define ATA_SR_DRDY     0x40
#define ATA_SR_DRQ      0x08
#define ATA_SR_ERR      0x01

/* ATA commands */
#define ATA_CMD_READ    0x20
#define ATA_CMD_WRITE   0x30
#define ATA_CMD_FLUSH   0xE7

/* timeout (wall-clock milliseconds) */
#define ATA_TIMEOUT_MS  500

static int ata_wait_bsy(void)
{
    unsigned long start = pit_get_uptime_ms();
    while (!pit_deadline_reached(start, ATA_TIMEOUT_MS))
    {
        uint8_t s = inb(ATA_STATUS);
        if (!(s & ATA_SR_BSY))
        {
            return 0;
        }
    }
    return -1;
}

static int ata_wait_drq(void)
{
    unsigned long start = pit_get_uptime_ms();
    while (!pit_deadline_reached(start, ATA_TIMEOUT_MS))
    {
        uint8_t s = inb(ATA_STATUS);
        if (s & ATA_SR_ERR)
        {
            return -1;
        }

        if (s & ATA_SR_DRQ)
        {
            return 0;
        }
    }
    return -1;
}

static void ata_select(uint32_t lba, uint8_t count)
{
    outb(ATA_DRIVE_HEAD, 0xE0 | ((lba >> 24) & 0x0F));   /* drive 0, LBA mode */
    outb(ATA_SEC_COUNT, count);
    outb(ATA_LBA_LO,  (uint8_t)(lba));
    outb(ATA_LBA_MID, (uint8_t)(lba >> 8));
    outb(ATA_LBA_HI,  (uint8_t)(lba >> 16));
}

/* read 'count' sectors starting at LBA into buf. returns 0=ok, -1=err */
int ata_read_sectors(uint32_t lba, uint8_t count, void *buf)
{
    if (ata_wait_bsy()) 
    {
        return -1;
    }

    ata_select(lba, count);
    outb(ATA_CMD, ATA_CMD_READ);

    uint16_t *p = (uint16_t *)buf;
    for (int s = 0; s < count; s++) 
    {
        if (ata_wait_bsy()) 
        {
            return -1;
        }

        if (ata_wait_drq()) 
        {
            return -1;
        }

        uint64_t cnt = 256;
        __asm__ volatile("rep insw" : "+D"(p), "+c"(cnt) : "d"((uint16_t)ATA_DATA) : "memory");
    }

    return 0;
}

/* write 'count' sectors starting at LBA from buf. returns 0=ok, -1=err */
int ata_write_sectors(uint32_t lba, uint8_t count, const void *buf)
{
    if (ata_wait_bsy()) 
    {
        return -1;
    }

    ata_select(lba, count);
    outb(ATA_CMD, ATA_CMD_WRITE);

    const uint16_t *p = (const uint16_t *) buf;
    for (int s = 0; s < count; s++) 
    {
        if (ata_wait_bsy()) 
        {
            return -1;
        }

        if (ata_wait_drq()) 
        {
            return -1;
        }

        uint64_t cnt = 256;
        __asm__ volatile("rep outsw" : "+S"(p), "+c"(cnt) : "d"((uint16_t)ATA_DATA) : "memory");
    }

    /* flush write cache */
    outb(ATA_CMD, ATA_CMD_FLUSH);
    
    if (ata_wait_bsy()) 
    {
        return -1;
    }

    return 0;
}
