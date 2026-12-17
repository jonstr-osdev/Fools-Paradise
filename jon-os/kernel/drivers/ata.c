/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - ATA PIO driver -- 28-bit LBA, primary bus, drive 0
/  - Blocking read/write via port I/O (no DMA, no IRQ)
/  - Sufficient for a floppy-sized disk image on QEMU IDE
/
*//*************************************************************************************/

#include "ata.h"
#include "../fs/fpfs.h"
#include "../arch/io.h"
#include "../arch/pit.h"
#include "../dbg.h"
#include "../stdlib/stdio.h"
#include "../video/console.h"

/* ---- storage abstraction ---- */

static const storage_ops_t ata_pio_ops = {
    .read_sectors  = ata_read_sectors,
    .write_sectors = ata_write_sectors,
    .sector_count  = ata_pio_sector_count,
};

typedef struct {
    const storage_ops_t *ops;
    char name[STORAGE_DEVICE_NAME_MAX];
    uint8_t kind;
    uint8_t removable;
} storage_device_t;

static storage_device_t storage_devices[STORAGE_MAX_DEVICES] = {
    { &ata_pio_ops, "ATA PIO", STORAGE_KIND_ATA_PIO, 0 }
};
static int storage_device_count = 1;
static int active_device = 0;
static int boot_device = STORAGE_DEVICE_NONE;
static const storage_ops_t *active_ops = &ata_pio_ops;
static int storage_read_only = 1;

const storage_ops_t *storage_get_ops(void)
{
    return active_ops;
}

void storage_set_ops(const storage_ops_t *ops)
{
    active_ops = ops;
    active_device = STORAGE_DEVICE_NONE;
    if (ops)
    {
        for (int i = 0; i < storage_device_count; i++)
        {
            if (storage_devices[i].ops == ops)
            {
                active_device = i;
                break;
            }
        }
        if (active_device == STORAGE_DEVICE_NONE)
        {
            active_device = storage_register_device(ops, "Storage", STORAGE_KIND_OTHER, 0);
        }
    }
    storage_set_write_window(0, 0);
    storage_set_read_only(1);
}

uint64_t storage_get_sector_count(void)
{
    if (!active_ops || !active_ops->sector_count)
    {
        return 0;
    }
    return active_ops->sector_count();
}

int storage_register_device(const storage_ops_t *ops, const char *name,
                            uint8_t kind, int removable)
{
    if (!ops || !ops->read_sectors || !ops->sector_count)
    {
        return STORAGE_DEVICE_NONE;
    }

    for (int i = 0; i < storage_device_count; i++)
    {
        if (storage_devices[i].ops == ops)
        {
            if (name && *name)
            {
                strncpy(storage_devices[i].name, name, STORAGE_DEVICE_NAME_MAX - 1);
                storage_devices[i].name[STORAGE_DEVICE_NAME_MAX - 1] = '\0';
            }
            storage_devices[i].kind = kind;
            storage_devices[i].removable = removable != 0;
            return i;
        }
    }

    if (storage_device_count >= STORAGE_MAX_DEVICES)
    {
        return STORAGE_DEVICE_NONE;
    }

    int index = storage_device_count++;
    storage_devices[index].ops = ops;
    storage_devices[index].kind = kind;
    storage_devices[index].removable = removable != 0;
    strncpy(storage_devices[index].name, (name && *name) ? name : "Storage",
            STORAGE_DEVICE_NAME_MAX - 1);
    storage_devices[index].name[STORAGE_DEVICE_NAME_MAX - 1] = '\0';
    return index;
}

int storage_get_device_count(void)
{
    return storage_device_count;
}

int storage_get_active_device(void)
{
    return active_device;
}

int storage_get_boot_device(void)
{
    return boot_device;
}

int storage_get_device_info(int index, char *name, uint32_t name_cap,
                            uint8_t *kind, int *removable, int *ready,
                            uint64_t *sector_count)
{
    if (index < 0 || index >= storage_device_count)
    {
        return -1;
    }

    storage_device_t *dev = &storage_devices[index];
    uint64_t sectors = dev->ops->sector_count ? dev->ops->sector_count() : 0;
    if (name && name_cap > 0)
    {
        strncpy(name, dev->name, name_cap - 1);
        name[name_cap - 1] = '\0';
    }
    if (kind)
    {
        *kind = dev->kind;
    }
    if (removable)
    {
        *removable = dev->removable;
    }
    if (ready)
    {
        *ready = sectors > 0;
    }
    if (sector_count)
    {
        *sector_count = sectors;
    }
    return 0;
}

int storage_find_device_by_geometry(uint64_t sectors, uint32_t sector_size)
{
    if (sectors == 0 || sector_size != 512)
    {
        return STORAGE_DEVICE_NONE;
    }

    int match = STORAGE_DEVICE_NONE;
    for (int i = 0; i < storage_device_count; i++)
    {
        const storage_ops_t *ops = storage_devices[i].ops;
        if (ops && ops->sector_count && ops->sector_count() == sectors)
        {
            if (match != STORAGE_DEVICE_NONE)
            {
                return STORAGE_DEVICE_NONE; /* ambiguous; do not guess */
            }
            match = i;
        }
    }
    return match;
}

int storage_select_device(int index)
{
    if (index < 0 || index >= storage_device_count)
    {
        return -1;
    }
    active_device = index;
    active_ops = storage_devices[index].ops;
    storage_set_write_window(0, 0);
    storage_set_read_only(1);
    return 0;
}

void storage_mark_boot_device(int index)
{
    if (index < 0 || index >= storage_device_count)
    {
        return;
    }
    boot_device = index;
}

void storage_set_read_only(int read_only)
{
    storage_read_only = read_only != 0;
}

int storage_is_read_only(void)
{
    return storage_read_only;
}

int storage_read_sectors(uint32_t lba, uint8_t count, void *buf)
{
    uint16_t remaining = count ? count : 256;
    uint64_t end = (uint64_t)lba + remaining;

    if (!buf || !active_ops || !active_ops->read_sectors || end > 0x100000000ULL)
    {
        return -1;
    }

    uint8_t *dst = (uint8_t *)buf;
    while (remaining > 0)
    {
        uint8_t chunk = (remaining > 255) ? 255 : (uint8_t)remaining;
        int rc = active_ops->read_sectors(lba, chunk, dst);
        if (rc)
        {
            return rc;
        }
        lba += chunk;
        dst += (uint32_t)chunk * 512;
        remaining -= chunk;
    }
    return 0;
}

/* ---- write fence (see ata.h) ---- */

static uint32_t wr_first = 0;
static uint32_t wr_count = 0;

void storage_set_write_window(uint32_t first_lba, uint32_t sector_count)
{
    wr_first = first_lba;
    wr_count = sector_count;
}

int storage_write_sectors(uint32_t lba, uint8_t count, const void *buf)
{
    uint16_t remaining = count ? count : 256;
    uint64_t start = lba;
    uint64_t lo    = wr_first;
    uint64_t hi    = (uint64_t)wr_first + wr_count;
    uint64_t end   = start + remaining;

    if ((storage_read_only && !fpfs_save_active()) || wr_count == 0 || start < lo || end > hi || end > 0x100000000ULL ||
        !buf || !active_ops || !active_ops->write_sectors)
    {
        dbg_printf("STORAGE: write blocked lba=%u count=%u window=%u+%u\r\n",
                   lba, (uint32_t)remaining, wr_first, wr_count);
        cprintf(COL_RED, "STORAGE: write blocked lba=%u count=%u (%s)\n",
                lba, (uint32_t)remaining,
                storage_read_only ? "read-only" : "outside write window");
        return -1;
    }

    const uint8_t *src = (const uint8_t *)buf;
    while (remaining > 0)
    {
        uint8_t chunk = (remaining > 255) ? 255 : (uint8_t)remaining;
        int rc = active_ops->write_sectors(lba, chunk, src);
        if (rc)
        {
            return rc;
        }
        lba += chunk;
        src += (uint32_t)chunk * 512;
        remaining -= chunk;
    }
    return 0;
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
#define ATA_CMD_IDENTIFY 0xEC

/* timeout (wall-clock milliseconds) */
#define ATA_TIMEOUT_MS  500

static int ata_wait_bsy(void)
{
    unsigned long start = pit_get_uptime_ms();
    while (!pit_deadline_reached(start, ATA_TIMEOUT_MS))
    {
        uint8_t s = inb(ATA_STATUS);
        if (s == 0xFF)
        {
            return -1;  /* floating bus -- no IDE controller present */
        }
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
        if (s == 0xFF || (s & ATA_SR_ERR))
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

uint64_t ata_identify_sector_count(const uint16_t identify_words[256])
{
    if (!identify_words || !(identify_words[49] & (1u << 9)))
    {
        return 0;
    }

    uint64_t lba28 = (uint32_t)identify_words[60] |
                     ((uint32_t)identify_words[61] << 16);
    uint64_t lba48 = (uint64_t)identify_words[100] |
                     ((uint64_t)identify_words[101] << 16) |
                     ((uint64_t)identify_words[102] << 32) |
                     ((uint64_t)identify_words[103] << 48);

    if ((identify_words[83] & (1u << 10)) && lba48)
    {
        return lba48;
    }
    return lba28;
}

uint64_t ata_pio_sector_count(void)
{
    static uint64_t cached_count = 0;
    static bool probed = false;
    uint16_t identify_words[256];

    if (probed)
    {
        return cached_count;
    }
    probed = true;

    if (inb(ATA_STATUS) == 0xFF || ata_wait_bsy())
    {
        return 0;
    }

    outb(ATA_DRIVE_HEAD, 0xA0); /* primary master, IDENTIFY uses legacy addressing */
    outb(ATA_SEC_COUNT, 0);
    outb(ATA_LBA_LO, 0);
    outb(ATA_LBA_MID, 0);
    outb(ATA_LBA_HI, 0);
    outb(ATA_CMD, ATA_CMD_IDENTIFY);

    uint8_t status = inb(ATA_STATUS);
    if (!status || status == 0xFF)
    {
        return 0;
    }
    (void)inb(ATA_STATUS);
    (void)inb(ATA_STATUS);
    (void)inb(ATA_STATUS);
    (void)inb(ATA_STATUS);

    if (ata_wait_drq())
    {
        return 0;
    }

    uint16_t *p = identify_words;
    uint64_t words = 256;
    __asm__ volatile("rep insw" : "+D"(p), "+c"(words) : "d"((uint16_t)ATA_DATA) : "memory");
    cached_count = ata_identify_sector_count(identify_words);
    return cached_count;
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
    if (count == 0 || lba >= 0x10000000U ||
        (uint64_t)lba + count > 0x10000000ULL)
    {
        return -1;
    }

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
    if (count == 0 || lba >= 0x10000000U ||
        (uint64_t)lba + count > 0x10000000ULL)
    {
        return -1;
    }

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
