/*************************************************************************************//*
/
/ JON-STR 12-11-2026
/  - USB mass storage over xHCI Bulk-Only Transport
/  - SCSI direct-access devices, 512-byte sectors
/
*//*************************************************************************************/

#include "usb_msc.h"
#include "usb_msc_bot.h"
#include "ata.h"
#include "../fs/fpfs.h"
#include "xhci.h"
#include "../arch/asm.h"
#include "../arch/pit.h"
#include "../dbg.h"
#include "../mm/pmm.h"
#include "../stdlib/string.h"
#include "../task/task.h"

#define MSC_CLASS              0x08
#define MSC_SUBCLASS_SCSI      0x06
#define MSC_PROTOCOL_BOT       0x50
#define MSC_REQ_RESET          0xFF
#define MSC_REQ_GET_MAX_LUN    0xFE
#define MSC_CBW_SIGNATURE      0x43425355U
#define MSC_TIMEOUT_MS         5000U
#define MSC_MAX_XFER_SECTORS   64U    /* 32 KB: fits strictly inside one 64 KB boundary */
#define MSC_DMA_PAGE           1U
#define MSC_DATA_DMA_PAGES     16U    /* 64 KB allocation guarantees a 32 KB-aligned half */
#define MSC_BULK_IN            0x80

typedef struct __attribute__((packed)) {
    u32 signature;
    u32 tag;
    u32 transfer_length;
    u8  flags;
    u8  lun;
    u8  command_length;
    u8  command[16];
} msc_cbw_t;

typedef struct {
    u8 slot_id;
    u8 interface_num;
    u8 bulk_in_dci;
    u8 bulk_out_dci;
    u8 bulk_in_addr;
    u8 bulk_out_addr;
    u8 lun;
    bool sync_unsupported;
    volatile u8 active;
    volatile u8 ready;
    volatile u8 transfer_done;
    volatile u8 transfer_cc;
    volatile u16 transfer_remainder;
    u32 next_tag;
    u64 sectors;
    void *control_dma;
    void *data_dma_raw;
    void *data_dma;
} usb_msc_state_t;

static usb_msc_state_t msc;
static volatile u8 msc_io_busy = 0;
static volatile u32 msc_generation;
static volatile u8 msc_disconnect_pending = 0;

static void msc_free_dma_unlocked(void)
{
    if (msc.data_dma_raw)
    {
        pmm_free_bulk(msc.data_dma_raw, MSC_DATA_DMA_PAGES);
        msc.data_dma_raw = (0);
        msc.data_dma = (0);
    }
    if (msc.control_dma)
    {
        pmm_free(msc.control_dma);
        msc.control_dma = (0);
    }
    memset(&msc, 0, sizeof(msc));
}

static bool msc_io_lock(void)
{
    u32 generation = msc_generation;
    for (;;)
    {
        uint64_t flags = cpu_save_cli();
        if (!msc.ready || generation != msc_generation)
        {
            cpu_restore_flags(flags);
            return false;
        }
        if (!msc_io_busy)
        {
            msc_io_busy = 1;
            cpu_restore_flags(flags);
            return true;
        }
        cpu_restore_flags(flags);
        if (!task_yield())
        {
            __asm__ volatile("pause");
        }
    }
}

static void msc_io_unlock(void)
{
    uint64_t flags = cpu_save_cli();
    if (msc_disconnect_pending)
    {
        /* Do not let a new probe replace the DMA pointers during teardown. */
        cpu_restore_flags(flags);
        msc_free_dma_unlocked();
        flags = cpu_save_cli();
        msc_disconnect_pending = 0;
    }
    msc_io_busy = 0;
    cpu_restore_flags(flags);
}

static u32 msc_be32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

static void msc_put_be32(u8 *p, u32 value)
{
    p[0] = (u8)(value >> 24);
    p[1] = (u8)(value >> 16);
    p[2] = (u8)(value >> 8);
    p[3] = (u8)value;
}

static void msc_put_be16(u8 *p, u16 value)
{
    p[0] = (u8)(value >> 8);
    p[1] = (u8)value;
}

static bool msc_wait_endpoint(u8 dci)
{
    unsigned long deadline = pit_get_ticks() +
        (MSC_TIMEOUT_MS * pit_get_hz()) / 1000;

    while (!msc.transfer_done)
    {
        if (!msc.active)
        {
            return false;
        }
        if (pit_get_ticks() >= deadline)
        {
            dbg_printf("USB MSC: transfer timeout slot=%d dci=%d\r\n",
                       msc.slot_id, dci);
            return false;
        }
        xhci_poll();
        if (!msc.transfer_done)
        {
            if (!task_yield())
            {
                __asm__ volatile("pause");
            }
        }
    }

    return msc.transfer_cc == CC_SUCCESS ||
           msc.transfer_cc == CC_SHORT_PACKET;
}

static void msc_clear_halt(u8 dci, u8 ep_addr)
{
    (void)xhci_reset_endpoint(msc.slot_id, dci);
    usb_setup_packet_t setup;
    setup.bmRequestType = 0x02; /* Host-to-device, standard, endpoint */
    setup.bRequest      = USB_REQ_CLEAR_FEATURE;
    setup.wValue        = 0;    /* ENDPOINT_HALT */
    setup.wIndex        = ep_addr;
    setup.wLength       = 0;
    (void)usb_control_transfer(msc.slot_id, &setup, (0), 0);
}

static bool msc_transfer(u8 dci, void *buffer, u16 length)
{
    if (!msc.active || !buffer || length == 0)
    {
        return false;
    }

    msc.transfer_done = 0;
    msc.transfer_cc = 0;
    msc.transfer_remainder = 0;
    xhci_enqueue_transfer(msc.slot_id, dci, buffer, length);
    return msc_wait_endpoint(dci);
}

static u8 msc_last_csw_status = 0;

static bool msc_command(const u8 *cdb, u8 cdb_length, u32 data_length,
                        bool data_in, void *data)
{
    msc_last_csw_status = 0xFF;
    if (!msc.active || !cdb || cdb_length == 0 || cdb_length > 16 ||
        (data_length > 0 && !data))
    {
        return false;
    }

    msc_cbw_t *cbw = (msc_cbw_t *)msc.control_dma;
    msc_csw_t *csw = (msc_csw_t *)((u8 *)msc.control_dma + 64);
    memset(msc.control_dma, 0, 128);

    u32 tag = ++msc.next_tag;
    if (tag == 0)
    {
        tag = ++msc.next_tag;
    }
    cbw->signature = MSC_CBW_SIGNATURE;
    cbw->tag = tag;
    cbw->transfer_length = data_length;
    cbw->flags = data_in ? MSC_BULK_IN : 0;
    cbw->lun = msc.lun;
    cbw->command_length = cdb_length;
    memcpy(cbw->command, cdb, cdb_length);

    if (!msc_transfer(msc.bulk_out_dci, cbw, sizeof(*cbw)) ||
        msc.transfer_cc != CC_SUCCESS || msc.transfer_remainder != 0)
    {
        if (msc.transfer_cc == CC_STALL)
        {
            msc_clear_halt(msc.bulk_out_dci, msc.bulk_out_addr);
        }
        dbg_printf("USB MSC: CBW transfer failed cc=%d\r\n", msc.transfer_cc);
        return false;
    }

    if (data_length > 0 && !msc_transfer(data_in ? msc.bulk_in_dci : msc.bulk_out_dci,
                                         data, (u16)data_length))
    {
        if (msc.transfer_cc == CC_STALL)
        {
            msc_clear_halt(data_in ? msc.bulk_in_dci : msc.bulk_out_dci,
                           data_in ? msc.bulk_in_addr : msc.bulk_out_addr);
            memset(csw, 0, sizeof(*csw));
            if (msc_transfer(msc.bulk_in_dci, csw, sizeof(*csw)) &&
                msc_valid_csw(csw, tag, msc.transfer_cc == CC_SUCCESS, msc.transfer_remainder))
            {
                msc_last_csw_status = csw->status;
            }
            return false;
        }
        dbg_printf("USB MSC: data transfer failed cc=%d residue=%d\r\n",
                   msc.transfer_cc, msc.transfer_remainder);
        return false;
    }

    /* Receive the status even after a short data phase to keep BOT in sync. */
    u32 missing = data_length ? msc.transfer_remainder : 0;
    memset(csw, 0, sizeof(*csw));
    if (!msc_transfer(msc.bulk_in_dci, csw, sizeof(*csw)))
    {
        if (msc.transfer_cc == CC_STALL)
        {
            msc_clear_halt(msc.bulk_in_dci, msc.bulk_in_addr);
            memset(csw, 0, sizeof(*csw));
            if (!msc_transfer(msc.bulk_in_dci, csw, sizeof(*csw)))
            {
                dbg_printf("USB MSC: CSW retry after stall failed\r\n");
                return false;
            }
        }
        else
        {
            dbg_printf("USB MSC: CSW transfer failed\r\n");
            return false;
        }
    }

    if (!msc_valid_csw(csw, tag, msc.transfer_cc == CC_SUCCESS, msc.transfer_remainder))
    {
        dbg_printf("USB MSC: invalid CSW for tag=%d cc=%d missing=%d\r\n",
                   tag, msc.transfer_cc, msc.transfer_remainder);
        return false;
    }
    if (csw->status != 0 ||
        !msc_data_complete(cdb[0], data_in, data_length, missing, csw->residue, data))
    {
        msc_last_csw_status = csw->status;
        dbg_printf("USB MSC: command=0x%x failed sig=0x%x tag=%d/%d status=%d residue=%d\r\n",
                   cdb[0], csw->signature, csw->tag, tag, csw->status, csw->residue);
        return false;
    }

    msc_last_csw_status = 0;
    return true;
}

static bool msc_scsi_inquiry(void)
{
    u8 cdb[6] = { 0x12, 0, 0, 0, 36, 0 };
    u8 *inquiry = (u8 *)msc.control_dma + 256;
    memset(inquiry, 0, 36);
    return msc_command(cdb, sizeof(cdb), 36, true, inquiry);
}

static bool msc_request_sense(void)
{
    u8 cdb[6] = { 0x03, 0, 0, 0, 18, 0 };
    u8 *sense = (u8 *)msc.control_dma + 320;
    memset(sense, 0, 18);
    return msc_command(cdb, sizeof(cdb), 18, true, sense);
}

static bool msc_test_unit_ready(void)
{
    u8 cdb[6] = { 0 };
    for (int attempt = 0; attempt < 5; attempt++)
    {
        if (msc_command(cdb, sizeof(cdb), 0, false, (0)))
        {
            return true;
        }
        /* Only retry on SCSI Check Condition (CSW status 1), not USB timeouts */
        if (msc_last_csw_status != 1)
        {
            return false;
        }
        (void)msc_request_sense();
        unsigned long until = pit_get_ticks() + (50U * pit_get_hz()) / 1000U;
        while (pit_get_ticks() < until)
        {
            if (!task_yield())
            {
                __asm__ volatile("pause");
            }
        }
    }
    return false;
}

static bool msc_read_capacity(void)
{
    u8 cdb[10] = { 0x25 };
    u8 *response = (u8 *)msc.control_dma + 384;
    memset(response, 0, 8);
    if (!msc_command(cdb, sizeof(cdb), 8, true, response))
    {
        return false;
    }

    u32 last_lba = msc_be32(&response[0]);
    u32 block_size = msc_be32(&response[4]);
    if (block_size != 512 || last_lba == 0xFFFFFFFFU)
    {
        dbg_printf("USB MSC: unsupported geometry sectors=%d block=%d\r\n",
                   last_lba, block_size);
        return false;
    }
    msc.sectors = (u64)last_lba + 1;
    return true;
}

static bool msc_sync_cache(void)
{
    u8 cdb[10] = { 0x35 };
    if (msc.sync_unsupported || msc_command(cdb, sizeof(cdb), 0, false, (0)))
    {
        return true;
    }
    if (msc_last_csw_status != 1 || !msc_request_sense())
    {
        return false;
    }
    const u8 *sense = (const u8 *)msc.control_dma + 320;
    u8 format = sense[0] & 0x7F;
    bool fixed = format == 0x70 && sense[7] >= 6;
    if (!fixed && format != 0x72)
    {
        return false;
    }
    u8 key = sense[fixed ? 2 : 1] & 15;
    u8 asc = sense[fixed ? 12 : 2];
    u8 ascq = sense[fixed ? 13 : 3];
    dbg_printf("USB MSC: sync sense key=%d asc=0x%x ascq=0x%x\r\n", key, asc, ascq);
    /* Only INVALID COMMAND OPERATION CODE is permanent for this attachment. */
    if (key == 5 && asc == 0x20 && ascq == 0)
    {
        msc.sync_unsupported = true;
        return true;
    }
    return false;
}

static int msc_read_sectors(u32 lba, u8 count, void *buffer)
{
    u32 remaining = count ? count : 256U;
    if (!buffer || !msc_io_lock())
    {
        return -1;
    }
    if (!msc.data_dma || (u64)lba + remaining > msc.sectors)
    {
        msc_io_unlock();
        return -1;
    }

    int rc = 0;
    u32 current_lba = lba;
    u8 *dst = (u8 *)buffer;
    while (remaining > 0)
    {
        u16 chunk = (u16)(remaining > MSC_MAX_XFER_SECTORS ?
                          MSC_MAX_XFER_SECTORS : remaining);
        u32 bytes = (u32)chunk * 512;

        u8 cdb[10] = { 0x28 };
        msc_put_be32(&cdb[2], current_lba);
        msc_put_be16(&cdb[7], chunk);
        if (!msc_command(cdb, sizeof(cdb), bytes, true, msc.data_dma))
        {
            rc = -1;
            break;
        }
        memcpy(dst, msc.data_dma, bytes);
        current_lba += chunk;
        dst += bytes;
        remaining -= chunk;
    }
    msc_io_unlock();
    return rc;
}

static int msc_write_sectors(u32 lba, u8 count, const void *buffer)
{
    u32 remaining = count ? count : 256U;
    if (!buffer || !msc_io_lock())
    {
        return -1;
    }
    if (!msc.data_dma || (u64)lba + remaining > msc.sectors)
    {
        msc_io_unlock();
        return -1;
    }

    int rc = 0;
    u32 current_lba = lba;
    const u8 *src = (const u8 *)buffer;
    while (remaining > 0)
    {
        u16 chunk = (u16)(remaining > MSC_MAX_XFER_SECTORS ?
                          MSC_MAX_XFER_SECTORS : remaining);
        u32 bytes = (u32)chunk * 512;
        memcpy(msc.data_dma, src, bytes);

        u8 cdb[10] = { 0x2A };
        msc_put_be32(&cdb[2], current_lba);
        msc_put_be16(&cdb[7], chunk);
        if (!msc_command(cdb, sizeof(cdb), bytes, false, msc.data_dma))
        {
            rc = -1;
            break;
        }
        current_lba += chunk;
        src += bytes;
        remaining -= chunk;
    }
    if (rc == 0 && !msc_sync_cache())
    {
        rc = -1;
    }
    msc_io_unlock();
    return rc;
}

static u64 msc_sector_count(void)
{
    return msc.ready ? msc.sectors : 0;
}

static const storage_ops_t msc_ops = {
    .read_sectors = msc_read_sectors,
    .write_sectors = msc_write_sectors,
    .sector_count = msc_sector_count,
};

bool usb_msc_init(u8 slot_id, usb_iface_info_t *iface)
{
    if (!iface || iface->iclass != MSC_CLASS ||
        iface->subclass != MSC_SUBCLASS_SCSI ||
        iface->protocol != MSC_PROTOCOL_BOT)
    {
        return false;
    }

    if (msc.active || msc_io_busy || msc_disconnect_pending)
    {
        dbg_printf("USB MSC: multiple devices are not supported yet\r\n");
        return false;
    }

    memset(&msc, 0, sizeof(msc));
    msc.slot_id = slot_id;
    msc.interface_num = iface->number;
    msc.next_tag = 1;

    for (u8 i = 0; i < iface->num_endpoints && i < MAX_USB_ENDPOINTS; i++)
    {
        usb_ep_info_t *ep = &iface->endpoints[i];
        if (ep->type != USB_EP_TYPE_BULK)
        {
            continue;
        }
        u8 ep_num = ep->address & 0x0F;
        u8 dci = ep_num * 2 + ((ep->address & 0x80) ? 1 : 0);
        if (ep->address & 0x80)
        {
            msc.bulk_in_dci = dci;
            msc.bulk_in_addr = ep->address;
        }
        else
        {
            msc.bulk_out_dci = dci;
            msc.bulk_out_addr = ep->address;
        }
    }
    if (!msc.bulk_in_dci || !msc.bulk_out_dci)
    {
        dbg_printf("USB MSC: missing bulk endpoint slot=%d\r\n", slot_id);
        return false;
    }

    msc.control_dma = pmm_alloc_pages(MSC_DMA_PAGE);
    if (!msc.control_dma)
    {
        dbg_printf("USB MSC: DMA allocation failed\r\n");
        return false;
    }
    memset(msc.control_dma, 0, PAGE_SIZE);

    msc.data_dma_raw = pmm_alloc_pages(MSC_DATA_DMA_PAGES);
    if (!msc.data_dma_raw)
    {
        pmm_free(msc.control_dma);
        msc.control_dma = (0);
        dbg_printf("USB MSC: data DMA allocation failed\r\n");
        return false;
    }
    /* Pick a 32KB-aligned 32KB slice inside the 64KB block so a single TRB
     * can never cross an xHCI 64KB physical boundary. */
    msc.data_dma = (void *)(((u64)msc.data_dma_raw + 0x7FFFULL) & ~0x7FFFULL);
    msc.active = 1;

    usb_setup_packet_t setup;
    setup.bmRequestType = 0x21;
    setup.bRequest = MSC_REQ_RESET;
    setup.wValue = 0;
    setup.wIndex = iface->number;
    setup.wLength = 0;
    (void)usb_control_transfer(slot_id, &setup, (0), 0);

    u8 *max_lun_buf = (u8 *)msc.control_dma + 128;
    *max_lun_buf = 0;
    setup.bmRequestType = 0xA1;
    setup.bRequest = MSC_REQ_GET_MAX_LUN;
    setup.wLength = 1;
    if (!usb_control_transfer(slot_id, &setup, max_lun_buf, 1))
    {
        *max_lun_buf = 0; /* GET_MAX_LUN may stall; LUN zero is still usable. */
    }
    u8 max_lun = (*max_lun_buf <= 15) ? *max_lun_buf : 0;

    bool probed = false;
    for (u8 lun = 0; lun <= max_lun; lun++)
    {
        msc.lun = lun;
        if (msc_scsi_inquiry() && msc_test_unit_ready() && msc_read_capacity())
        {
            probed = true;
            break;
        }
    }
    if (!probed)
    {
        dbg_printf("USB MSC: probe failed slot=%d\r\n", slot_id);
        msc.active = 0;
        pmm_free_bulk(msc.data_dma_raw, MSC_DATA_DMA_PAGES);
        pmm_free(msc.control_dma);
        msc.data_dma_raw = (0);
        msc.data_dma = (0);
        msc.control_dma = (0);
        return false;
    }

    if (storage_register_device(&msc_ops, "USB MSC", STORAGE_KIND_USB_MSC, 1) < 0)
    {
        dbg_printf("USB MSC: storage device list is full\r\n");
        msc.active = 0;
        pmm_free_bulk(msc.data_dma_raw, MSC_DATA_DMA_PAGES);
        pmm_free(msc.control_dma);
        msc.data_dma_raw = (0);
        msc.data_dma = (0);
        msc.control_dma = (0);
        return false;
    }

    msc.ready = 1;
    dbg_printf("USB MSC: ready slot=%d sectors=%d block=512\r\n",
               slot_id, msc.sectors);
    return true;
}

void usb_msc_process_transfer_event(u8 slot_id, u8 ep_dci, u32 cc, u16 remainder)
{
    if (!msc.active || slot_id != msc.slot_id ||
        (ep_dci != msc.bulk_in_dci && ep_dci != msc.bulk_out_dci))
    {
        return;
    }
    msc.transfer_cc = (u8)cc;
    msc.transfer_remainder = remainder;
    msc.transfer_done = 1;
}

void usb_msc_disconnect_slot(u8 slot_id)
{
    uint64_t flags = cpu_save_cli();
    if (!msc.active || msc.slot_id != slot_id)
    {
        cpu_restore_flags(flags);
        return;
    }
    msc.active = 0;
    msc.ready = 0;
    msc_generation++;
    if (storage_get_ops() == &msc_ops)
    {
        fpfs_media_removed();
    }
    if (msc_io_busy)
    {
        msc_disconnect_pending = 1;
        cpu_restore_flags(flags);
        return;
    }
    msc_disconnect_pending = 1;
    cpu_restore_flags(flags);
    msc_free_dma_unlocked();
    msc_disconnect_pending = 0;
}

