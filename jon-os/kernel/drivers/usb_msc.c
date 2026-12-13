/*************************************************************************************//*
/
/ JON-STR 12-11-2026
/  - USB mass storage over xHCI Bulk-Only Transport
/  - SCSI direct-access devices, 512-byte sectors
/
*//*************************************************************************************/

#include "usb_msc.h"
#include "ata.h"
#include "xhci.h"
#include "../arch/pit.h"
#include "../dbg.h"
#include "../mm/pmm.h"
#include "../stdlib/string.h"

#define MSC_CLASS              0x08
#define MSC_SUBCLASS_SCSI      0x06
#define MSC_PROTOCOL_BOT       0x50
#define MSC_REQ_RESET          0xFF
#define MSC_REQ_GET_MAX_LUN    0xFE
#define MSC_CBW_SIGNATURE      0x43425355U
#define MSC_CSW_SIGNATURE      0x53425355U
#define MSC_TIMEOUT_MS         5000U
#define MSC_MAX_XFER_SECTORS   127U
#define MSC_DMA_PAGE           1U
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

typedef struct __attribute__((packed)) {
    u32 signature;
    u32 tag;
    u32 residue;
    u8  status;
} msc_csw_t;

typedef struct {
    u8 slot_id;
    u8 interface_num;
    u8 bulk_in_dci;
    u8 bulk_out_dci;
    u8 lun;
    u8 active;
    volatile u8 transfer_done;
    volatile u8 transfer_cc;
    volatile u16 transfer_remainder;
    u32 next_tag;
    u64 sectors;
    void *control_dma;
} usb_msc_state_t;

static usb_msc_state_t msc;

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
        if (pit_get_ticks() >= deadline)
        {
            dbg_printf("USB MSC: transfer timeout slot=%d dci=%d\r\n",
                       msc.slot_id, dci);
            return false;
        }
        xhci_poll();
    }

    return msc.transfer_cc == CC_SUCCESS ||
           msc.transfer_cc == CC_SHORT_PACKET;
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

    if (!msc_transfer(msc.bulk_out_dci, cbw, sizeof(*cbw)))
    {
        dbg_printf("USB MSC: CBW transfer failed\r\n");
        return false;
    }

    if (data_length > 0 && !msc_transfer(data_in ? msc.bulk_in_dci : msc.bulk_out_dci,
                                         data, (u16)data_length))
    {
        dbg_printf("USB MSC: data transfer failed cc=%d residue=%d\r\n",
                   msc.transfer_cc, msc.transfer_remainder);
        return false;
    }

    memset(csw, 0, sizeof(*csw));
    if (!msc_transfer(msc.bulk_in_dci, csw, sizeof(*csw)))
    {
        dbg_printf("USB MSC: CSW transfer failed\r\n");
        return false;
    }

    if (csw->signature != MSC_CSW_SIGNATURE || csw->tag != tag ||
        csw->status != 0 || csw->residue != 0)
    {
        msc_last_csw_status = csw->status;
        dbg_printf("USB MSC: invalid CSW sig=0x%x tag=%d/%d status=%d residue=%d\r\n",
                   csw->signature, csw->tag, tag, csw->status, csw->residue);
        return false;
    }

    msc_last_csw_status = 0;
    return true;
}

static bool msc_scsi_inquiry(void)
{
    u8 cdb[6] = { 0x12, 0, 0, 0, 36, 0 };
    u8 inquiry[36];
    memset(inquiry, 0, sizeof(inquiry));
    return msc_command(cdb, sizeof(cdb), sizeof(inquiry), true, inquiry);
}

static bool msc_request_sense(void)
{
    u8 cdb[6] = { 0x03, 0, 0, 0, 18, 0 };
    u8 sense[18];
    memset(sense, 0, sizeof(sense));
    return msc_command(cdb, sizeof(cdb), sizeof(sense), true, sense);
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
            __asm__ volatile("pause");
        }
    }
    return false;
}

static bool msc_read_capacity(void)
{
    u8 cdb[10] = { 0x25 };
    u8 response[8];
    memset(response, 0, sizeof(response));
    if (!msc_command(cdb, sizeof(cdb), sizeof(response), true, response))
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

static int msc_read_sectors(u32 lba, u8 count, void *buffer)
{
    u32 remaining = count ? count : 256U;
    if (!msc.active || !buffer || (u64)lba + remaining > msc.sectors)
    {
        return -1;
    }

    u32 current_lba = lba;
    u8 *dst = (u8 *)buffer;
    while (remaining > 0)
    {
        u16 chunk = (u16)(remaining > MSC_MAX_XFER_SECTORS ?
                          MSC_MAX_XFER_SECTORS : remaining);
        u32 bytes = (u32)chunk * 512;
        u32 pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
        void *dma = pmm_alloc_pages(pages);
        if (!dma)
        {
            return -1;
        }

        u8 cdb[10] = { 0x28 };
        msc_put_be32(&cdb[2], current_lba);
        msc_put_be16(&cdb[7], chunk);
        bool ok = msc_command(cdb, sizeof(cdb), bytes, true, dma);
        if (ok)
        {
            memcpy(dst, dma, bytes);
        }
        pmm_free_bulk(dma, pages);
        if (!ok)
        {
            return -1;
        }
        current_lba += chunk;
        dst += bytes;
        remaining -= chunk;
    }
    return 0;
}

static int msc_write_sectors(u32 lba, u8 count, const void *buffer)
{
    u32 remaining = count ? count : 256U;
    if (!msc.active || !buffer || (u64)lba + remaining > msc.sectors)
    {
        return -1;
    }

    u32 current_lba = lba;
    const u8 *src = (const u8 *)buffer;
    while (remaining > 0)
    {
        u16 chunk = (u16)(remaining > MSC_MAX_XFER_SECTORS ?
                          MSC_MAX_XFER_SECTORS : remaining);
        u32 bytes = (u32)chunk * 512;
        u32 pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
        void *dma = pmm_alloc_pages(pages);
        if (!dma)
        {
            return -1;
        }
        memcpy(dma, src, bytes);

        u8 cdb[10] = { 0x2A };
        msc_put_be32(&cdb[2], current_lba);
        msc_put_be16(&cdb[7], chunk);
        bool ok = msc_command(cdb, sizeof(cdb), bytes, false, dma);
        pmm_free_bulk(dma, pages);
        if (!ok)
        {
            return -1;
        }
        current_lba += chunk;
        src += bytes;
        remaining -= chunk;
    }
    return 0;
}

static u64 msc_sector_count(void)
{
    return msc.active ? msc.sectors : 0;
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

    if (msc.active)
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
        }
        else
        {
            msc.bulk_out_dci = dci;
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
    msc.lun = *max_lun_buf;

    if (!msc_scsi_inquiry() || !msc_test_unit_ready() || !msc_read_capacity())
    {
        dbg_printf("USB MSC: probe failed slot=%d\r\n", slot_id);
        msc.active = 0;
        pmm_free(msc.control_dma);
        msc.control_dma = (0);
        return false;
    }

    if (storage_register_device(&msc_ops, "USB MSC", STORAGE_KIND_USB_MSC, 1) < 0)
    {
        dbg_printf("USB MSC: storage device list is full\r\n");
        msc.active = 0;
        pmm_free(msc.control_dma);
        msc.control_dma = (0);
        return false;
    }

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
    if (!msc.active || msc.slot_id != slot_id)
    {
        return;
    }
    msc.active = 0;
    if (msc.control_dma)
    {
        pmm_free(msc.control_dma);
        msc.control_dma = (0);
    }
    memset(&msc, 0, sizeof(msc));
}

