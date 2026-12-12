/*************************************************************************************//*
/
/ JON-STR 06-2025
/  - AHCI (Advanced Host Controller Interface) driver
/  - Discovers AHCI controller via PCI, initializes HBA, provides DMA read/write
/  - Registers as storage_ops_t on success, displacing ATA PIO
/
*//*************************************************************************************/

#include "ahci.h"
#include "ata.h"
#include "pci.h"
#include "../stdlib/stdlib.h"
#include "../stdlib/string.h"
#include "../dbg.h"
#include "../arch/io.h"
#include "../arch/pit.h"

/* ---- polling timeout ---- */
#define AHCI_TIMEOUT_MS     5000

/* ---- internal port state ---- */
typedef struct {
    volatile uint8_t   *port_base;      /* ABAR + 0x100 + port*0x80         */
    ahci_cmd_header_t  *cmd_list;       /* 1KB-aligned command list (32 entries) */
    uint8_t            *fis_buf;        /* 256B-aligned received FIS buffer */
    ahci_cmd_table_t   *cmd_table;      /* command table for slot 0         */
    int                 port_num;       /* which port (0-31)                */
    bool                active;         /* port initialized and device present */
} ahci_port_state_t;

/* ---- module state ---- */
static struct {
    volatile uint8_t   *abar;           /* AHCI MMIO base                   */
    ahci_port_state_t   port;           /* we only track the first SATA disk */
    bool                initialized;
} ahci;

/* ---- MMIO helpers ---- */
static inline uint32_t hba_read32(uint32_t offset)
{
    return *(volatile uint32_t *)(ahci.abar + offset);
}

static inline void hba_write32(uint32_t offset, uint32_t val)
{
    *(volatile uint32_t *)(ahci.abar + offset) = val;
}

static inline uint32_t port_read32(volatile uint8_t *port_base, uint32_t offset)
{
    return *(volatile uint32_t *)(port_base + offset);
}

static inline void port_write32(volatile uint8_t *port_base, uint32_t offset, uint32_t val)
{
    *(volatile uint32_t *)(port_base + offset) = val;
}

/* ---- stop command engine for a port ---- */
static void port_stop_cmd(volatile uint8_t *port_base)
{
    uint32_t cmd = port_read32(port_base, AHCI_PxCMD);

    /* clear ST */
    cmd &= ~AHCI_PxCMD_ST;
    port_write32(port_base, AHCI_PxCMD, cmd);

    /* wait for CR to clear */
    {
        unsigned long start = pit_get_uptime_ms();
        while (!pit_deadline_reached(start, AHCI_TIMEOUT_MS))
        {
            if (!(port_read32(port_base, AHCI_PxCMD) & AHCI_PxCMD_CR))
            {
                break;
            }
        }
    }

    /* clear FRE */
    cmd = port_read32(port_base, AHCI_PxCMD);
    cmd &= ~AHCI_PxCMD_FRE;
    port_write32(port_base, AHCI_PxCMD, cmd);

    /* wait for FR to clear */
    {
        unsigned long start = pit_get_uptime_ms();
        while (!pit_deadline_reached(start, AHCI_TIMEOUT_MS))
        {
            if (!(port_read32(port_base, AHCI_PxCMD) & AHCI_PxCMD_FR))
            {
                break;
            }
        }
    }
}

/* ---- start command engine for a port ---- */
static void port_start_cmd(volatile uint8_t *port_base)
{
    /* wait until CR is clear before setting ST */
    {
        unsigned long start = pit_get_uptime_ms();
        while (!pit_deadline_reached(start, AHCI_TIMEOUT_MS))
        {
            if (!(port_read32(port_base, AHCI_PxCMD) & AHCI_PxCMD_CR))
            {
                break;
            }
        }
    }

    uint32_t cmd = port_read32(port_base, AHCI_PxCMD);
    cmd |= AHCI_PxCMD_FRE;
    port_write32(port_base, AHCI_PxCMD, cmd);

    cmd |= AHCI_PxCMD_ST;
    port_write32(port_base, AHCI_PxCMD, cmd);
}

/* ---- find a free command slot ---- */
static int port_find_slot(volatile uint8_t *port_base)
{
    uint32_t slots = port_read32(port_base, AHCI_PxCI);
    for (int i = 0; i < 32; i++)
    {
        if (!(slots & (1u << i)))
        {
            return i;
        }
    }
    return -1;
}

/* ---- issue a DMA read/write command ---- */
static int ahci_issue_command(uint8_t command, uint64_t lba, uint16_t count,
                              void *buf, bool write)
{
    if (!ahci.port.active || count == 0 || !buf ||
        lba >= (1ULL << 48) || lba + count > (1ULL << 48))
    {
        return -1;
    }

    volatile uint8_t *pb = ahci.port.port_base;

    /* wait for port not busy */
    {
        unsigned long start = pit_get_uptime_ms();
        for (;;)
        {
            uint32_t tfd = port_read32(pb, AHCI_PxTFD);
            if (!(tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ)))
            {
                break;
            }
            if (pit_deadline_reached(start, AHCI_TIMEOUT_MS))
            {
                dbg_printf("AHCI: port busy timeout\r\n");
                return -1;
            }
        }
    }

    int slot = port_find_slot(pb);
    if (slot < 0)
    {
        dbg_printf("AHCI: no free command slot\r\n");
        return -1;
    }

    /* ---- set up command header ---- */
    ahci_cmd_header_t *hdr = &ahci.port.cmd_list[slot];
    memset(hdr, 0, sizeof(*hdr));
    hdr->flags = (sizeof(ahci_fis_h2d_t) / 4) & 0x1F;  /* CFL in dwords */
    if (write)
    {
        hdr->flags |= (1u << 6);   /* W bit -- direction: H2D */
    }
    hdr->prdtl = 1;
    hdr->ctba  = (uint64_t)(uintptr_t)ahci.port.cmd_table;

    /* ---- set up command table ---- */
    ahci_cmd_table_t *tbl = ahci.port.cmd_table;
    memset(tbl, 0, sizeof(*tbl));

    /* PRDT entry: points to caller's buffer */
    uint32_t byte_count = (uint32_t)count * 512;
    tbl->prdt[0].dba = (uint64_t)(uintptr_t)buf;
    tbl->prdt[0].dbc = (byte_count - 1) | 0;   /* bit 31 = 0, no interrupt */

    /* ---- set up H2D FIS ---- */
    ahci_fis_h2d_t *fis = (ahci_fis_h2d_t *)tbl->cfis;
    fis->fis_type = FIS_TYPE_REG_H2D;
    fis->pmport_c = 0x80;   /* C bit = 1 (command, not control) */
    fis->command  = command;
    if (command != ATA_CMD_IDENTIFY)
    {
        fis->device   = (1 << 6);  /* LBA mode */
        fis->lba0     = (uint8_t)(lba & 0xFF);
        fis->lba1     = (uint8_t)((lba >> 8) & 0xFF);
        fis->lba2     = (uint8_t)((lba >> 16) & 0xFF);
        fis->lba3     = (uint8_t)((lba >> 24) & 0xFF);
        fis->lba4     = (uint8_t)((lba >> 32) & 0xFF);
        fis->lba5     = (uint8_t)((lba >> 40) & 0xFF);
        fis->count    = count;
    }

    /* ---- issue command ---- */
    port_write32(pb, AHCI_PxCI, 1u << slot);

    /* ---- poll for completion ---- */
    {
        unsigned long start = pit_get_uptime_ms();
        while (!pit_deadline_reached(start, AHCI_TIMEOUT_MS))
        {
            uint32_t ci = port_read32(pb, AHCI_PxCI);
            if (!(ci & (1u << slot)))
            {
                /* check for errors */
                uint32_t tfd = port_read32(pb, AHCI_PxTFD);
                if (tfd & AHCI_TFD_ERR)
                {
                    dbg_printf("AHCI: command error, TFD=0x%x\r\n", tfd);
                    return -1;
                }
                return 0;
            }

            /* check for fatal error */
            uint32_t is = port_read32(pb, AHCI_PxIS);
            if (is & (1u << 30))    /* TFES -- Task File Error Status */
            {
                dbg_printf("AHCI: task file error, IS=0x%x TFD=0x%x\r\n",
                           is, port_read32(pb, AHCI_PxTFD));
                return -1;
            }
        }
    }

    dbg_printf("AHCI: command timeout\r\n");
    return -1;
}

static int ahci_rw_sectors(uint64_t lba, uint16_t count, void *buf, bool write)
{
    if (count == 0)
    {
        return -1;
    }
    return ahci_issue_command(write ? ATA_CMD_WRITE_DMA_EXT : ATA_CMD_READ_DMA_EXT,
                              lba, count, buf, write);
}

static uint64_t ahci_sector_count(void)
{
    static uint64_t cached_count = 0;
    uint16_t identify_words[256] __attribute__((aligned(2)));

    if (cached_count)
    {
        return cached_count;
    }
    memset(identify_words, 0, sizeof(identify_words));
    if (ahci_issue_command(ATA_CMD_IDENTIFY, 0, 1, identify_words, false) != 0)
    {
        return 0;
    }
    cached_count = ata_identify_sector_count(identify_words);
    return cached_count;
}

/* ---- storage_ops_t conforming wrappers ---- */
static int ahci_read_sectors(uint32_t lba, uint8_t count, void *buf)
{
    if (count == 0)
    {
        return -1;
    }
    return ahci_rw_sectors((uint64_t)lba, (uint16_t)count, buf, false);
}

static int ahci_write_sectors(uint32_t lba, uint8_t count, const void *buf)
{
    if (count == 0)
    {
        return -1;
    }
    return ahci_rw_sectors((uint64_t)lba, (uint16_t)count, (void *)buf, true);
}

static const storage_ops_t ahci_ops = {
    .read_sectors  = ahci_read_sectors,
    .write_sectors = ahci_write_sectors,
    .sector_count  = ahci_sector_count,
};

/* ---- port initialization ---- */
static bool port_init(volatile uint8_t *port_base, int port_num)
{
    /* check device detection */
    uint32_t ssts = port_read32(port_base, AHCI_PxSSTS);
    if ((ssts & AHCI_SSTS_DET_MASK) != AHCI_SSTS_DET_OK)
    {
        return false;
    }

    /* check signature -- we only want SATA disks */
    uint32_t sig = port_read32(port_base, AHCI_PxSIG);
    if (sig != AHCI_SIG_SATA)
    {
        dbg_printf("AHCI: port %d sig=0x%x (not SATA disk), skipping\r\n", port_num, sig);
        return false;
    }

    dbg_printf("AHCI: port %d -- SATA disk detected\r\n", port_num);

    /* stop command engine before reconfiguring */
    port_stop_cmd(port_base);

    /* allocate command list (1KB, 1024-byte aligned)
       calloc gives us zeroed memory; since identity-mapped, virt == phys */
    ahci_cmd_header_t *cmd_list = (ahci_cmd_header_t *)calloc(1, 1024);
    if (!cmd_list)
    {
        dbg_printf("AHCI: failed to allocate command list\r\n");
        return false;
    }

    /* allocate received FIS buffer (256 bytes, 256-byte aligned) */
    uint8_t *fis_buf = (uint8_t *)calloc(1, 256);
    if (!fis_buf)
    {
        dbg_printf("AHCI: failed to allocate FIS buffer\r\n");
        free(cmd_list);
        return false;
    }

    /* allocate command table (128 bytes CFIS+ACMD+reserved + 16 bytes PRDT = 144,
       but round to 256 for alignment) */
    ahci_cmd_table_t *cmd_table = (ahci_cmd_table_t *)calloc(1, 256);
    if (!cmd_table)
    {
        dbg_printf("AHCI: failed to allocate command table\r\n");
        free(fis_buf);
        free(cmd_list);
        return false;
    }

    /* set port CLB and FB */
    port_write32(port_base, AHCI_PxCLB,  (uint32_t)((uintptr_t)cmd_list & 0xFFFFFFFF));
    port_write32(port_base, AHCI_PxCLBU, (uint32_t)((uintptr_t)cmd_list >> 32));
    port_write32(port_base, AHCI_PxFB,   (uint32_t)((uintptr_t)fis_buf & 0xFFFFFFFF));
    port_write32(port_base, AHCI_PxFBU,  (uint32_t)((uintptr_t)fis_buf >> 32));

    /* clear pending interrupts + errors */
    port_write32(port_base, AHCI_PxSERR, 0xFFFFFFFF);
    port_write32(port_base, AHCI_PxIS,   0xFFFFFFFF);

    /* start command engine */
    port_start_cmd(port_base);

    /* store port state */
    ahci.port.port_base = port_base;
    ahci.port.cmd_list  = cmd_list;
    ahci.port.fis_buf   = fis_buf;
    ahci.port.cmd_table = cmd_table;
    ahci.port.port_num  = port_num;
    ahci.port.active    = true;

    dbg_printf("AHCI: port %d initialized (CLB=%p FB=%p CT=%p)\r\n",
               port_num, (void *)cmd_list, (void *)fis_buf, (void *)cmd_table);
    return true;
}

/* ---- public API ---- */

int ahci_init(void)
{
    memset(&ahci, 0, sizeof(ahci));

    /* find AHCI controller via PCI: class 01h, subclass 06h, prog_if 01h */
    dbg_printf("AHCI: searching for controller...\r\n");
    pci_device_t *dev = pci_find_device(0x01, 0x06, 0x01);
    if (!dev)
    {
        dbg_printf("AHCI: no controller found, using ATA PIO\r\n");
        return -1;
    }
    dbg_printf("AHCI: found at PCI %x:%x.%x (vendor=%x device=%x)\r\n",
               dev->bus, dev->dev, dev->func, dev->vendor_id, dev->device_id);

    /* read ABAR (BAR5) */
    uint64_t abar = pci_read_bar(dev, 5);
    if (abar == 0)
    {
        dbg_printf("AHCI: BAR5 (ABAR) is zero\r\n");
        return -1;
    }

    /* validate within identity-mapped range (32 GB) */
    if (abar >= 0x800000000ULL)
    {
        dbg_printf("AHCI: ABAR 0x%llx outside 32 GB identity map\r\n", abar);
        return -1;
    }
    ahci.abar = (volatile uint8_t *)(uintptr_t)abar;
    dbg_printf("AHCI: ABAR=0x%llx\r\n", abar);

    /* enable bus mastering + memory space */
    pci_enable_bus_master(dev);

    /* enable AHCI mode (set GHC.AE) */
    uint32_t ghc = hba_read32(AHCI_GHC);
    ghc |= AHCI_GHC_AE;
    hba_write32(AHCI_GHC, ghc);

    /* read version */
    uint32_t vs = hba_read32(AHCI_VS);
    dbg_printf("AHCI: version %d.%d\r\n", (vs >> 16) & 0xFFFF, vs & 0xFFFF);

    /* read CAP for max ports */
    uint32_t cap = hba_read32(AHCI_CAP);
    int max_ports = ((cap & 0x1F) + 1);    /* bits 4:0 = NP (0-based) */
    dbg_printf("AHCI: max ports=%d\r\n", max_ports);

    /* read PI (Ports Implemented) */
    uint32_t pi = hba_read32(AHCI_PI);
    dbg_printf("AHCI: PI=0x%x\r\n", pi);

    /* scan ports for a SATA device */
    for (int p = 0; p < 32; p++)
    {
        if (!(pi & (1u << p)))
        {
            continue;
        }

        volatile uint8_t *port_base = ahci.abar + 0x100 + (p * 0x80);
        if (port_init(port_base, p))
        {
            /* Register this backend and preserve the current AHCI default. */
            storage_register_device(&ahci_ops, "AHCI", STORAGE_KIND_AHCI, 0);
            storage_set_ops(&ahci_ops);
            ahci.initialized = true;
            dbg_printf("AHCI: storage backend active (port %d)\r\n", p);
            return 0;
        }
    }

    dbg_printf("AHCI: no SATA devices found on any port\r\n");
    return -1;
}

