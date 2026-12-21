/*************************************************************************************//*
/
/ JON-STR 06-25-2026
/  - PCI bus scanner -- brute-force enumeration, BAR decode, bus master
/
*//*************************************************************************************/

#include "pci.h"
#include "../arch/asm.h"
#include "../arch/io.h"
#include "../mm/pmm.h"
#include "../dbg.h"

/* ---- state ---- */

static pci_device_t pci_devices[MAX_PCI_DEVICES];
static u32          pci_device_count = 0;

/* ---- raw config space access ---- */

u32 pci_read32(u8 bus, u8 dev, u8 func, u8 offset)
{
    u32 addr = (1u << 31) | ((u32)bus << 16) | ((u32)dev << 11)
             | ((u32)func << 8) | (offset & 0xFC);
    outd(PCI_CONFIG_ADDRESS, addr);
    return ind(PCI_CONFIG_DATA);
}

void pci_write32(u8 bus, u8 dev, u8 func, u8 offset, u32 val)
{
    u32 addr = (1u << 31) | ((u32)bus << 16) | ((u32)dev << 11)
             | ((u32)func << 8) | (offset & 0xFC);
    outd(PCI_CONFIG_ADDRESS, addr);
    outd(PCI_CONFIG_DATA, val);
}

u16 pci_read16(u8 bus, u8 dev, u8 func, u8 offset)
{
    u32 val = pci_read32(bus, dev, func, offset);
    return (u16)(val >> ((offset & 2) * 8));
}

u8 pci_read8(u8 bus, u8 dev, u8 func, u8 offset)
{
    u32 val = pci_read32(bus, dev, func, offset);
    return (u8)(val >> ((offset & 3) * 8));
}

void pci_write16(u8 bus, u8 dev, u8 func, u8 offset, u16 val)
{
    u32 old = pci_read32(bus, dev, func, offset);
    int shift = (offset & 2) * 8;
    old &= ~(0xFFFFu << shift);
    old |= ((u32)val << shift);
    pci_write32(bus, dev, func, offset, old);
}

/* ---- user (MOSL) facing raw hardware writes, gated by unsafe_raw_io ---- */

static int raw_io_on = 0;

void raw_io_enable(int on)
{
    raw_io_on = on ? 1 : 0;
    dbg_printf("RAWIO: raw hardware writes %s\r\n", raw_io_on ? "ENABLED" : "disabled");
}

static int raw_io_allowed(const char *what)
{
    if (!raw_io_on)
    {
        dbg_printf("RAWIO: %s blocked (call unsafe_raw_io(1) first)\r\n", what);
    }
    return raw_io_on;
}

void pci_write32_user(u8 bus, u8 dev, u8 func, u8 offset, u32 val)
{
    if (raw_io_allowed("pci_write32"))
    {
        pci_write32(bus, dev, func, offset, val);
    }
}

void pci_write16_user(u8 bus, u8 dev, u8 func, u8 offset, u16 val)
{
    if (raw_io_allowed("pci_write16"))
    {
        pci_write16(bus, dev, func, offset, val);
    }
}

/* ---- bus scanner ---- */

static void pci_scan_func(u8 bus, u8 dev, u8 func)
{
    u16 vendor = pci_read16(bus, dev, func, PCI_VENDOR_ID);
    if (vendor == 0xFFFF)
    {
        return;
    }

    if (pci_device_count >= MAX_PCI_DEVICES)
    {
        dbg_printf("PCI: device table full, stopping scan\r\n");
        return;
    }

    pci_device_t *d = &pci_devices[pci_device_count];
    d->bus         = bus;
    d->dev         = dev;
    d->func        = func;
    d->vendor_id   = vendor;
    d->device_id   = pci_read16(bus, dev, func, PCI_DEVICE_ID);

    u32 class_rev  = pci_read32(bus, dev, func, PCI_CLASS_REVISION);
    d->class_code  = (u8)(class_rev >> 24);
    d->subclass    = (u8)(class_rev >> 16);
    d->prog_if     = (u8)(class_rev >> 8);
    d->header_type = pci_read8(bus, dev, func, PCI_HEADER_TYPE);
    d->irq_line    = pci_read8(bus, dev, func, PCI_INTERRUPT_LINE);

    for (int i = 0; i < 6; i++)
    {
        d->bar[i] = pci_read32(bus, dev, func, PCI_BAR0 + i * 4);
    }

    dbg_printf("PCI: %x:%x.%x VID=%x DID=%x class=%x/%x/%x IRQ=%d\r\n",
               bus, dev, func, d->vendor_id, d->device_id,
               d->class_code, d->subclass, d->prog_if, d->irq_line);

    pci_device_count++;
}

void pci_init(void)
{
    dbg_printf("PCI: scanning buses...\r\n");
    pci_device_count = 0;

    for (u32 bus = 0; bus < 256; bus++)
    {
        for (u32 dev = 0; dev < 32; dev++)
        {
            u16 vendor = pci_read16((u8)bus, (u8)dev, 0, PCI_VENDOR_ID);
            if (vendor == 0xFFFF)
            {
                continue;
            }

            pci_scan_func((u8)bus, (u8)dev, 0);

            /* check multi-function bit */
            u8 hdr = pci_read8((u8)bus, (u8)dev, 0, PCI_HEADER_TYPE);
            if (hdr & 0x80)
            {
                for (u8 func = 1; func < 8; func++)
                {
                    pci_scan_func((u8)bus, (u8)dev, func);
                }
            }
        }
    }

    dbg_printf("PCI: found %d devices\r\n", pci_device_count);
}

/* ---- high-level API ---- */

pci_device_t *pci_find_device(u8 class_code, u8 subclass, u8 prog_if)
{
    for (u32 i = 0; i < pci_device_count; i++)
    {
        pci_device_t *d = &pci_devices[i];
        if (d->class_code == class_code && d->subclass == subclass && d->prog_if == prog_if)
        {
            return d;
        }
    }
    return (0);
}

pci_device_t *pci_find_vid_did(u16 vendor_id, u16 device_id)
{
    for (u32 i = 0; i < pci_device_count; i++)
    {
        pci_device_t *d = &pci_devices[i];
        if (d->vendor_id == vendor_id && d->device_id == device_id)
        {
            return d;
        }
    }
    return (0);
}

u32 pci_get_device_count(void)
{
    return pci_device_count;
}

pci_device_t *pci_get_device(u32 index)
{
    if (index >= pci_device_count)
    {
        return (0);
    }
    return &pci_devices[index];
}

u64 pci_read_bar(const pci_device_t *dev, int bar_index)
{
    if (!dev || bar_index < 0 || bar_index > 5)
    {
        return 0;
    }

    u32 bar_lo = dev->bar[bar_index];

    /* I/O BAR -- bit 0 set */
    if (bar_lo & 1)
    {
        return bar_lo & ~0x3u;
    }

    /* MMIO BAR -- check type bits */
    u32 type = (bar_lo >> 1) & 0x3;
    u64 addr = bar_lo & ~0xFu;

    if (type == 0x2 && bar_index < 5)
    {
        /* 64-bit BAR: combine with next BAR */
        u32 bar_hi = dev->bar[bar_index + 1];
        addr |= ((u64)bar_hi << 32);
    }

    return addr;
}

u64 pci_bar_size(const pci_device_t *dev, int bar_index)
{
    if (!dev || bar_index < 0 || bar_index > 5)
    {
        return 0;
    }

    uint64_t flags = cpu_save_cli();
    u16 orig_cmd = pci_read16(dev->bus, dev->dev, dev->func, PCI_COMMAND);
    pci_write16(dev->bus, dev->dev, dev->func, PCI_COMMAND,
                (u16)(orig_cmd & ~(PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE)));

    u8 reg = PCI_BAR0 + (u8)(bar_index * 4);
    u32 orig_lo = pci_read32(dev->bus, dev->dev, dev->func, reg);

    /* write all 1s to probe decoded address bits */
    pci_write32(dev->bus, dev->dev, dev->func, reg, 0xFFFFFFFFu);
    u32 read_lo = pci_read32(dev->bus, dev->dev, dev->func, reg);
    pci_write32(dev->bus, dev->dev, dev->func, reg, orig_lo);

    u64 size = 0;

    if (orig_lo & 1u)
    {
        /* I/O BAR (16-bit or 32-bit) */
        u32 mask = read_lo & ~0x3u;
        if (mask != 0)
        {
            if ((mask & 0xFFFF0000u) == 0)
            {
                mask |= 0xFFFF0000u;
            }
            size = (u64)(u32)(~mask + 1u);
        }
    }
    else
    {
        u32 type = (orig_lo >> 1) & 0x3u;
        u32 mask_lo = read_lo & ~0xFu;

        if (type == 0x2u && bar_index < 5)
        {
            /* 64-bit MMIO BAR: probe upper 32-bit half too */
            u8 reg_hi = (u8)(reg + 4);
            u32 orig_hi = pci_read32(dev->bus, dev->dev, dev->func, reg_hi);
            pci_write32(dev->bus, dev->dev, dev->func, reg_hi, 0xFFFFFFFFu);
            u32 read_hi = pci_read32(dev->bus, dev->dev, dev->func, reg_hi);
            pci_write32(dev->bus, dev->dev, dev->func, reg_hi, orig_hi);

            u64 mask = ((u64)read_hi << 32) | (u64)mask_lo;
            if (mask != 0)
            {
                size = (~mask) + 1ULL;
            }
        }
        else if (mask_lo != 0)
        {
            /* 32-bit MMIO BAR */
            size = (u64)(u32)(~mask_lo + 1u);
        }
    }

    pci_write16(dev->bus, dev->dev, dev->func, PCI_COMMAND, orig_cmd);
    cpu_restore_flags(flags);
    return size;
}

void pci_enable_bus_master(const pci_device_t *dev)
{
    if (!dev)
    {
        return;
    }
    u16 cmd = pci_read16(dev->bus, dev->dev, dev->func, PCI_COMMAND);
    cmd |= PCI_CMD_BUS_MASTER | PCI_CMD_MEM_SPACE;
    pci_write16(dev->bus, dev->dev, dev->func, PCI_COMMAND, cmd);
}

void *pci_map_mmio_device(const pci_device_t *dev, uint8_t bar, uint64_t *out_size)
{
    if (out_size)
    {
        *out_size = 0;
    }
    if (!dev || bar > 5 || (dev->bar[bar] & 1u))
    {
        return (0);
    }

    uint64_t bar_addr = pci_read_bar(dev, (int)bar);
    if (bar_addr == 0 || bar_addr >= PMM_MAX_PHYS_BYTES)
    {
        return (0);
    }

    if (out_size)
    {
        uint64_t size = pci_bar_size(dev, (int)bar);
        if (size > 0 && size > PMM_MAX_PHYS_BYTES - bar_addr)
        {
            return (0);
        }
        *out_size = size;
    }

    pci_enable_bus_master(dev);
    return (void *)(uintptr_t)bar_addr;
}

/* ---- port I/O wrappers for MOSL drivers ---- */

u8 io_in8(u16 port)
{
    return inb(port);
}

u16 io_in16(u16 port)
{
    return inw(port);
}

u32 io_in32(u16 port)
{
    return ind(port);
}

void io_out8(u16 port, u8 val)
{
    if (!raw_io_allowed("io_out8"))
    {
        return;
    }
    outb(port, val);
}

void io_out16(u16 port, u16 val)
{
    if (!raw_io_allowed("io_out16"))
    {
        return;
    }
    outw(port, val);
}

void io_out32(u16 port, u32 val)
{
    if (!raw_io_allowed("io_out32"))
    {
        return;
    }
    outd(port, val);
}
