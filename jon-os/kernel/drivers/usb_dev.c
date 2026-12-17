/*************************************************************************************//*
/
/ JON-STR 03-16-2026
/  - USB device enumeration
/  - Port scanning, slot enable, address device, descriptor parsing, configuration
/
*//*************************************************************************************/

#include "usb.h"
#include "usb_hid.h"
#include "usb_msc.h"
#include "xhci.h"
#include "input.h"
#include "../arch/pit.h"
#include "../task/task.h"
#include "../dbg.h"
#include "../stdlib/string.h"
#include "../mm/pmm.h"

static usb_device_t usb_devices[MAX_USB_DEVICES];

static void usb_class_transfer_callback(u8 slot_id, u8 ep_dci, u32 cc, u16 remainder)
{
    usb_hid_process_transfer_event(slot_id, ep_dci, cc, remainder);
    usb_msc_process_transfer_event(slot_id, ep_dci, cc, remainder);
}

/* ---- DMA buffer for descriptor reads (reusable, one enumeration at a time) ---- */
static u8 __attribute__((aligned(4096))) desc_buf[512];

bool usb_control_transfer(u8 slot_id, usb_setup_packet_t *setup,
                          void *data, u16 len)
{
    return xhci_control_transfer(slot_id, setup, data, len);
}

static bool usb_get_descriptor(u8 slot_id, u8 desc_type, u8 desc_index,
                               void *buf, u16 len)
{
    usb_setup_packet_t setup;
    setup.bmRequestType = 0x80;     /* device-to-host, standard, device */
    setup.bRequest      = USB_REQ_GET_DESCRIPTOR;
    setup.wValue        = ((u16)desc_type << 8) | desc_index;
    setup.wIndex        = 0;
    setup.wLength       = len;

    return usb_control_transfer(slot_id, &setup, buf, len);
}

static bool usb_set_configuration(u8 slot_id, u8 config_value)
{
    usb_setup_packet_t setup;
    setup.bmRequestType = 0x00;     /* host-to-device, standard, device */
    setup.bRequest      = USB_REQ_SET_CONFIGURATION;
    setup.wValue        = config_value;
    setup.wIndex        = 0;
    setup.wLength       = 0;

    return usb_control_transfer(slot_id, &setup, (0), 0);
}

/* ---- Descriptor parsing ---- */

static void usb_parse_config_descriptor(usb_device_t *dev, u8 *buf, u16 total_len)
{
    usb_config_descriptor_t *cfg = (usb_config_descriptor_t *)buf;
    dev->num_interfaces = cfg->bNumInterfaces;
    dev->config_value   = cfg->bConfigurationValue;

    if (dev->num_interfaces > MAX_USB_INTERFACES)
    {
        dev->num_interfaces = MAX_USB_INTERFACES;
    }

    dbg_printf("USB: config desc: num_interfaces=%d config_value=%d\r\n",
               cfg->bNumInterfaces, cfg->bConfigurationValue);

    /* walk descriptor chain by bLength/bDescriptorType */
    u16 offset = 0;
    u8 cur_iface = 0xFF;
    u8 cur_ep = 0;

    while (offset + 2 <= total_len)
    {
        u8 blen  = buf[offset];
        u8 btype = buf[offset + 1];

        if (blen == 0)
        {
            break;
        }
        if (offset + blen > total_len)
        {
            break;
        }

        if (btype == USB_DESC_INTERFACE && blen >= 9)
        {
            usb_interface_descriptor_t *intf =
                (usb_interface_descriptor_t *)&buf[offset];

            if (intf->bInterfaceNumber < MAX_USB_INTERFACES)
            {
                cur_iface = intf->bInterfaceNumber;
                cur_ep = 0;

                usb_iface_info_t *ii = &dev->interfaces[cur_iface];
                ii->number       = intf->bInterfaceNumber;
                ii->iclass       = intf->bInterfaceClass;
                ii->subclass     = intf->bInterfaceSubClass;
                ii->protocol     = intf->bInterfaceProtocol;
                ii->num_endpoints = intf->bNumEndpoints;

                dbg_printf("USB: interface %d: class=%x subclass=%x protocol=%x eps=%d\r\n",
                           ii->number, ii->iclass, ii->subclass, ii->protocol,
                           ii->num_endpoints);
            }
        }
        else if (btype == USB_DESC_ENDPOINT && blen >= 7 && cur_iface < MAX_USB_INTERFACES)
        {
            usb_endpoint_descriptor_t *ep =
                (usb_endpoint_descriptor_t *)&buf[offset];

            if (cur_ep < MAX_USB_ENDPOINTS)
            {
                usb_ep_info_t *ei = &dev->interfaces[cur_iface].endpoints[cur_ep];
                ei->address    = ep->bEndpointAddress;
                ei->type       = ep->bmAttributes & 0x03;
                ei->max_packet = ep->wMaxPacketSize & 0x07FF;
                ei->interval   = ep->bInterval;
                cur_ep++;

                dbg_printf("USB: endpoint 0x%x: type=%d interval=%d maxpkt=%d\r\n",
                           ei->address, ei->type, ei->interval, ei->max_packet);
            }
        }

        offset += blen;
    }
}

/* ---- Build Configure Endpoint Input Context for non-EP0 endpoints ---- */

static bool usb_configure_endpoints(u8 slot_id, usb_device_t *dev)
{
    u32 cs  = xhci_context_size();
    u32 cdw = cs / sizeof(u32);

    void *input_ctx = pmm_alloc_pages(1);
    if (!input_ctx)
    {
        dbg_printf("USB: configure EP input ctx alloc failed\r\n");
        return false;
    }
    memset(input_ctx, 0, 4096);

    volatile u32 *ctx = (volatile u32 *)input_ctx;
    u32 add_flags = (1u << 0);    /* always add Slot Context */
    u8 max_dci = 1;               /* at minimum, EP0 is DCI 1 */

    /* iterate interfaces we support (HID boot + MSC BOT) and set up endpoints */
    for (u8 i = 0; i < dev->num_interfaces; i++)
    {
        usb_iface_info_t *ii = &dev->interfaces[i];
        bool is_msc = (ii->iclass == 0x08 && ii->subclass == 0x06 && ii->protocol == 0x50);
        bool is_hid = (ii->iclass == 0x03 && ii->subclass == 0x01);
        if (!is_msc && !is_hid)
        {
            continue;
        }
        for (u8 e = 0; e < ii->num_endpoints && e < MAX_USB_ENDPOINTS; e++)
        {
            usb_ep_info_t *ep = &ii->endpoints[e];
            u8 ep_num = ep->address & 0x0F;
            bool ep_in = (ep->address & 0x80) != 0;

            /* DCI = ep_num * 2 + (ep_in ? 1 : 0) */
            u8 dci = ep_num * 2 + (ep_in ? 1 : 0);
            if (dci < 2 || dci > 31)
            {
                continue;
            }

            add_flags |= (1u << dci);
            if (dci > max_dci)
            {
                max_dci = dci;
            }

            /* allocate transfer ring for this endpoint */
            volatile xhci_trb_t *ring_trbs = (volatile xhci_trb_t *)pmm_alloc_pages(1);
            if (!ring_trbs)
            {
                dbg_printf("USB: EP ring alloc failed dci=%d\r\n", dci);
                continue;
            }
            memset((void *)ring_trbs, 0, 4096);

            xhci_ring_t *ring = (xhci_ring_t *)pmm_alloc_pages(1);
            if (!ring)
            {
                dbg_printf("USB: EP ring struct alloc failed dci=%d\r\n", dci);
                continue;
            }
            memset(ring, 0, 4096);
            ring->trbs    = ring_trbs;
            ring->size    = CMD_RING_SIZE;
            ring->enqueue = 0;
            ring->dequeue = 0;
            ring->cycle   = 1;

            /* EP Context offset: (dci + 1) * cdw in Input Context */
            u32 ep_off = (dci + 1) * cdw;

            /* EP type encoding for xHCI:
               Control bidi = 4
               Isoch OUT = 1, Isoch IN = 5
               Bulk OUT = 2, Bulk IN = 6
               Interrupt OUT = 3, Interrupt IN = 7 */
            u8 xhci_ep_type = 0;
            switch (ep->type)
            {
            case USB_EP_TYPE_CONTROL:   xhci_ep_type = 4; break;
            case USB_EP_TYPE_ISOCH:     xhci_ep_type = ep_in ? 5 : 1; break;
            case USB_EP_TYPE_BULK:      xhci_ep_type = ep_in ? 6 : 2; break;
            case USB_EP_TYPE_INTERRUPT: xhci_ep_type = ep_in ? 7 : 3; break;
            }

            /* EP Context DW0: Interval (bits 23:16) per xHCI 6.2.3.6 */
            if (ep->type == USB_EP_TYPE_INTERRUPT)
            {
                u8 xhci_ival = 0;
                if (dev->speed == USB_SPEED_LOW || dev->speed == USB_SPEED_FULL)
                {
                    u32 frames = (ep->interval ? (u32)ep->interval : 1u) * 8u;
                    u8 exp = 3;
                    while (exp < 10 && (1u << (exp + 1)) <= frames)
                    {
                        exp++;
                    }
                    xhci_ival = exp;
                }
                else
                {
                    xhci_ival = (ep->interval > 0) ? (u8)(ep->interval - 1) : 0;
                    if (xhci_ival > 15)
                    {
                        xhci_ival = 15;
                    }
                }
                ctx[ep_off + 0] = ((u32)xhci_ival << 16);
            }

            /* EP Context DW1: CErr=3, EP Type, Max Packet Size */
            ctx[ep_off + 1] = ((u32)ep->max_packet << 16) |
                              ((u32)xhci_ep_type << 3) |
                              (3u << 1);   /* CErr=3 */

            /* EP Context DW2/3: TR Dequeue Pointer | DCS=1 */
            u64 tr_ptr = (u64)ring_trbs;
            ctx[ep_off + 2] = ((u32)(tr_ptr & ~0xFULL)) | 1u;
            ctx[ep_off + 3] = (u32)(tr_ptr >> 32);

            /* EP Context DW4: Max ESIT Payload Lo (31:16) | Average TRB Length (15:0) */
            if (ep->type == USB_EP_TYPE_INTERRUPT)
            {
                ctx[ep_off + 4] = (((u32)ep->max_packet & 0xFFFFu) << 16) |
                                  ((u32)ep->max_packet & 0xFFFFu);
            }
            else
            {
                ctx[ep_off + 4] = ep->max_packet ? ep->max_packet : 512u;
            }

            dbg_printf("USB: configured EP dci=%d type=%d maxpkt=%d ring=%p\r\n",
                       dci, xhci_ep_type, ep->max_packet, (void *)ring_trbs);

            xhci_install_transfer_ring(slot_id, dci, ring);
        }
    }

    /* Slot Context (offset 1 * cdw): update Context Entries to max_dci */
    ctx[cdw + 0] = ((u32)max_dci << 27) | ((u32)dev->speed << 20);
    ctx[cdw + 1] = ((u32)(dev->port + 1) << 16);

    /* Input Control Context: set Add flags */
    ctx[1] = add_flags;

    bool ok = xhci_configure_endpoint(slot_id, input_ctx);
    pmm_free(input_ctx);
    if (ok)
    {
        dbg_printf("USB: device slot %d fully configured\r\n", slot_id);
    }
    return ok;
}

void usb_init(void)
{
    memset(usb_devices, 0, sizeof(usb_devices));
    memset(desc_buf, 0, sizeof(desc_buf));

    xhci_port_scan();

    u8 n = xhci_port_count();
    for (u8 p = 0; p < n; p++)
    {
        u32 portsc = xhci_port_status(p);
        if ((portsc & XHCI_PORTSC_CCS) && (portsc & XHCI_PORTSC_PED))
        {
            usb_enumerate_port(p);
        }
    }
}

bool usb_enumerate_port(u8 port)
{
    u8 speed = xhci_port_speed(port);

    i32 slot_id = xhci_enable_slot();
    if (slot_id < 0)
    {
        dbg_printf("USB: failed to enable slot for port %d\r\n", port);
        return false;
    }

    if (!xhci_address_device((u8)slot_id, port, speed))
    {
        dbg_printf("USB: failed to address device on port %d\r\n", port);
        return false;
    }

    if (slot_id < 1 || slot_id > MAX_USB_DEVICES)
    {
        xhci_release_slot((u8)slot_id);
        return false;
    }

    usb_device_t *dev = &usb_devices[slot_id - 1];
    memset(dev, 0, sizeof(*dev));
    dev->slot_id = (u8)slot_id;
    dev->port = port;
    dev->speed = speed;
    dev->max_packet_size = (speed == USB_SPEED_LOW) ? 8 :
                           (speed >= USB_SPEED_SUPER ? 512 : 64);

    /* ---- T-R1-04: Read device descriptor ---- */
    if (!usb_get_descriptor((u8)slot_id, USB_DESC_DEVICE, 0, desc_buf, 18))
    {
        dbg_printf("USB: GET_DESCRIPTOR(device) failed slot=%d\r\n", slot_id);
        goto fail_slot;
    }

    usb_device_descriptor_t *dd = (usb_device_descriptor_t *)desc_buf;
    dev->vid          = dd->idVendor;
    dev->pid          = dd->idProduct;
    dev->device_class = dd->bDeviceClass;

    dbg_printf("USB: device desc: VID=0x%x PID=0x%x class=%x maxpkt0=%d\r\n",
               dev->vid, dev->pid, dev->device_class, dd->bMaxPacketSize0);

    /* update EP0 max packet size if different (USB 3.x encodes exponent 2^N) */
    u16 desc_ep0 = dd->bMaxPacketSize0;
    if (speed >= USB_SPEED_SUPER && desc_ep0 <= 16)
    {
        desc_ep0 = (u16)(1u << desc_ep0);
    }
    if (desc_ep0 != 0 && desc_ep0 != dev->max_packet_size)
    {
        dev->max_packet_size = desc_ep0;
        if (speed == USB_SPEED_FULL)
        {
            (void)xhci_evaluate_ep0((u8)slot_id, desc_ep0);
        }
    }

    /* ---- Read config descriptor (first 9 bytes for wTotalLength) ---- */
    if (!usb_get_descriptor((u8)slot_id, USB_DESC_CONFIG, 0, desc_buf, 9))
    {
        dbg_printf("USB: GET_DESCRIPTOR(config) failed slot=%d\r\n", slot_id);
        goto fail_slot;
    }

    usb_config_descriptor_t *cfg = (usb_config_descriptor_t *)desc_buf;
    u16 total_len = cfg->wTotalLength;
    if (total_len > sizeof(desc_buf))
    {
        total_len = sizeof(desc_buf);
    }

    /* full config descriptor tree */
    if (total_len > 9)
    {
        if (!usb_get_descriptor((u8)slot_id, USB_DESC_CONFIG, 0, desc_buf, total_len))
        {
            dbg_printf("USB: GET_DESCRIPTOR(config full) failed slot=%d\r\n", slot_id);
            goto fail_slot;
        }
    }

    /* parse interface and endpoint descriptors */
    usb_parse_config_descriptor(dev, desc_buf, total_len);

    bool has_supported = false;
    for (u8 i = 0; i < dev->num_interfaces; i++)
    {
        usb_iface_info_t *ii = &dev->interfaces[i];
        if ((ii->iclass == 0x08 && ii->subclass == 0x06 && ii->protocol == 0x50) ||
            (ii->iclass == 0x03 && ii->subclass == 0x01))
        {
            has_supported = true;
            break;
        }
    }
    if (!has_supported)
    {
        dbg_printf("USB: skipping unsupported device slot=%d\r\n", slot_id);
        goto fail_slot;
    }

    /* ---- SET_CONFIGURATION ---- */
    if (!usb_set_configuration((u8)slot_id, dev->config_value))
    {
        dbg_printf("USB: SET_CONFIGURATION(%d) failed slot=%d\r\n",
                   dev->config_value, slot_id);
        goto fail_slot;
    }
    dbg_printf("USB: SET_CONFIGURATION(%d) ok\r\n", dev->config_value);

    /* ---- Configure non-EP0 endpoints ---- */
    if (!usb_configure_endpoints((u8)slot_id, dev))
    {
        dbg_printf("USB: configure endpoints failed slot=%d\r\n", slot_id);
        goto fail_slot;
    }

    dev->configured = 1;

    /* One per-slot dispatcher lets HID and mass storage share xHCI events. */
    xhci_set_transfer_callback((u8)slot_id, usb_class_transfer_callback);

    /* ---- HID boot device detection (mouse + keyboard) ---- */
    bool claimed = false;
    for (u8 i = 0; i < dev->num_interfaces; i++)
    {
        usb_iface_info_t *ii = &dev->interfaces[i];
        if (ii->iclass == 0x08 && ii->subclass == 0x06 && ii->protocol == 0x50)
        {
            if (usb_msc_init((u8)slot_id, ii))
            {
                claimed = true;
            }
            continue;
        }
        if (ii->iclass != 0x03 || ii->subclass != 0x01)
        {
            continue;
        }

        /* find interrupt IN endpoint for this interface */
        usb_ep_info_t *intr_ep = (0);
        for (u8 e = 0; e < ii->num_endpoints && e < MAX_USB_ENDPOINTS; e++)
        {
            if (ii->endpoints[e].type == USB_EP_TYPE_INTERRUPT &&
                (ii->endpoints[e].address & 0x80))
            {
                intr_ep = &ii->endpoints[e];
                break;
            }
        }

        if (!intr_ep)
        {
            continue;
        }

        if (ii->protocol == 0x02)
        {
            dbg_printf("USB HID: found boot mouse at slot=%d intf=%d ep=0x%x\r\n",
                       slot_id, i, intr_ep->address);
            if (usb_hid_init_mouse((u8)slot_id, i, intr_ep->address,
                                   intr_ep->max_packet, intr_ep->interval))
            {
                claimed = true;
            }
        }
        else if (ii->protocol == 0x01)
        {
            dbg_printf("USB HID: found boot keyboard at slot=%d intf=%d ep=0x%x\r\n",
                       slot_id, i, intr_ep->address);
            if (usb_hid_init_keyboard((u8)slot_id, i, intr_ep->address,
                                      intr_ep->max_packet, intr_ep->interval))
            {
                claimed = true;
            }
        }
    }

    if (!claimed)
    {
        goto fail_slot;
    }

    return true;

fail_slot:
    memset(dev, 0, sizeof(*dev));
    xhci_release_slot((u8)slot_id);
    return false;
}

void usb_disconnect_port(u8 port)
{
    for (;;)
    {
        i32 slot = xhci_find_slot_by_port(port);
        if (slot <= 0)
        {
            break;
        }

        u8 slot_id = (u8)slot;
        dbg_printf("USB: disconnecting port %d (slot %d)\r\n", port, slot_id);
        bool mouse_lost = usb_hid_disconnect_slot(slot_id);
        usb_msc_disconnect_slot(slot_id);
        if (slot_id <= MAX_USB_DEVICES)
        {
            memset(&usb_devices[slot_id - 1], 0, sizeof(usb_device_t));
        }
        xhci_release_slot(slot_id);
        if (mouse_lost)
        {
            input_notify_usb_disconnect();
        }
    }
}

void usb_hotplug_entry(void)
{
    if (!xhci_is_alive())
    {
        task_exit();
        return;
    }

    xhci_register_hotplug_task();

    for (;;)
    {
        /* Process any deferred HID endpoint stall resets from task context. */
        u8 rslot = 0, rdci = 0;
        while (xhci_take_ep_reset(&rslot, &rdci))
        {
            if (xhci_reset_endpoint(rslot, rdci))
            {
                usb_hid_reenqueue_ep(rslot, rdci);
            }
        }

        u32 mask = xhci_take_port_changes();
        if (mask == 0)
        {
            xhci_wait_port_change();
            continue;
        }

        u8 n = xhci_port_count();
        if (n > 32)
        {
            n = 32;
        }

        for (u8 p = 0; p < n; p++)
        {
            if (!(mask & (1u << p)))
            {
                continue;
            }

            u32 portsc = xhci_port_status(p);
            i32 slot = xhci_find_slot_by_port(p);

            if (!(portsc & XHCI_PORTSC_CCS))
            {
                if (slot > 0)
                {
                    usb_disconnect_port(p);
                }
                continue;
            }

            if (slot > 0)
            {
                if (portsc & XHCI_PORTSC_PED)
                {
                    continue;
                }
                usb_disconnect_port(p);
            }

            unsigned long settle = pit_get_ticks() + (20 * pit_get_hz() + 999) / 1000;
            while ((long)(pit_get_ticks() - settle) < 0)
            {
                if (!task_yield())
                {
                    __asm__ volatile("pause");
                }
            }

            if (!(xhci_port_status(p) & XHCI_PORTSC_CCS))
            {
                continue;
            }

            dbg_printf("USB: hotplug attach detected on port %d\r\n", p);
            if (xhci_port_reset(p) && usb_enumerate_port(p))
            {
                if (usb_hid_mouse_active())
                {
                    input_notify_usb_connect();
                }
            }
        }
    }
}

usb_device_t *usb_get_device(u8 slot_id)
{
    if (slot_id == 0 || slot_id > MAX_USB_DEVICES)
    {
        return (0);
    }
    return &usb_devices[slot_id - 1];
}
