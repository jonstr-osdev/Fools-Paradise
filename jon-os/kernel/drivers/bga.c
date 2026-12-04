/*************************************************************************************//*
/
/ JON-STR 03-25-2026
/  - Bochs VGA (BGA) DISPI register driver
/  - Display invalidation (WHPX fix), double-buffering, resolution switching
/  - Owns I/O ports 0x01CE (index) and 0x01CF (data)
/
*//*************************************************************************************/

#include "drivers/bga.h"
#include "arch/io.h"
#include "drivers/pci.h"
#include "dbg.h"

/* DISPI I/O ports */
#define VBE_DISPI_IOPORT_INDEX      0x01CE
#define VBE_DISPI_IOPORT_DATA       0x01CF

/* DISPI register indices */
#define VBE_DISPI_INDEX_ID          0x00
#define VBE_DISPI_INDEX_XRES        0x01
#define VBE_DISPI_INDEX_YRES        0x02
#define VBE_DISPI_INDEX_BPP         0x03
#define VBE_DISPI_INDEX_ENABLE      0x04
#define VBE_DISPI_INDEX_BANK        0x05
#define VBE_DISPI_INDEX_VIRT_WIDTH  0x06
#define VBE_DISPI_INDEX_VIRT_HEIGHT 0x07
#define VBE_DISPI_INDEX_X_OFFSET    0x08
#define VBE_DISPI_INDEX_Y_OFFSET    0x09
#define VBE_DISPI_INDEX_VIDEO_MEMORY_64K 0x0A

/* DISPI ID values -- 0xB0C5..0xB0CF means BGA is present */
#define VBE_DISPI_ID_MIN            0xB0C5
#define VBE_DISPI_ID_MAX            0xB0CF

/* PCI identity of the Bochs/QEMU std VGA that owns the DISPI ports */
#define BGA_PCI_VENDOR              0x1234
#define BGA_PCI_DEVICE              0x1111

/* VBE_DISPI_INDEX_ENABLE flags */
#define VBE_DISPI_ENABLED           0x01
#define VBE_DISPI_LFB_ENABLED       0x40
#define VBE_DISPI_NOCLEARMEM        0x80

/* driver state */
static bool     _bga_present;
static bool     _bga_double_buf;
static uint16_t _bga_width;
static uint16_t _bga_height;
static uint16_t _bga_pitch;
static int      _bga_cur_page;      /* currently displayed page (0 or 1) */
static uint32_t _bga_vram_bytes;

static uint16_t bga_read(uint16_t index)
{
    outw(VBE_DISPI_IOPORT_INDEX, index);
    return inw(VBE_DISPI_IOPORT_DATA);
}

static void bga_write(uint16_t index, uint16_t value)
{
    outw(VBE_DISPI_IOPORT_INDEX, index);
    outw(VBE_DISPI_IOPORT_DATA, value);
}

void bga_init(uint16_t width, uint16_t height, uint16_t pitch)
{
    _bga_present    = false;
    _bga_double_buf = false;
    _bga_cur_page   = 0;

    /* detect BGA by PCI identity first, then by reading ID register */
    pci_device_t *vga = pci_find_device(0x03, 0x00, 0x00);
    if (!vga || vga->vendor_id != BGA_PCI_VENDOR || vga->device_id != BGA_PCI_DEVICE)
    {
        dbg_serial("BGA:NOT_FOUND pci\r\n");
        return;
    }

    uint16_t id = bga_read(VBE_DISPI_INDEX_ID);
    if (id < VBE_DISPI_ID_MIN || id > VBE_DISPI_ID_MAX)
    {
        dbg_serial("BGA:NOT_FOUND id=");
        dbg_hex32(id);
        dbg_serial("\r\n");
        return;
    }

    /* read VRAM size */
    uint16_t vram_64k = bga_read(VBE_DISPI_INDEX_VIDEO_MEMORY_64K);
    _bga_vram_bytes = (uint32_t)vram_64k * 65536;

    _bga_width  = width;
    _bga_height = height;
    _bga_pitch  = pitch;

    /* check if VRAM fits two full pages for double-buffering */
    uint32_t one_page = (uint32_t)pitch * height;
    if (_bga_vram_bytes >= one_page * 2)
    {
        /* configure virtual height for double-buffering */
        bga_write(VBE_DISPI_INDEX_VIRT_HEIGHT, height * 2);
        bga_write(VBE_DISPI_INDEX_Y_OFFSET, 0);
        _bga_double_buf = true;
    }

    _bga_present = true;

    /* readback: confirm VIRT_WIDTH matches expected pitch */
    uint16_t vw = bga_read(VBE_DISPI_INDEX_VIRT_WIDTH);
    uint16_t en = bga_read(VBE_DISPI_INDEX_ENABLE);

    dbg_serial("BGA:OK id=");
    dbg_hex32(id);
    dbg_serial(" vram=");
    dbg_hex32(_bga_vram_bytes);
    dbg_serial(" dblbuf=");
    dbg_serial(_bga_double_buf ? "yes" : "no");
    dbg_serial(" vw=");
    dbg_hex32(vw);
    dbg_serial(" pitch=");
    dbg_hex32(pitch);
    dbg_serial(" en=");
    dbg_hex32(en);
    dbg_serial("\r\n");
}

bool bga_double_buffered(void)
{
    return _bga_double_buf;
}

void bga_invalidate(void)
{
    if (!_bga_present)
    {
        return;
    }
    /* Re-write VBE_DISPI_INDEX_ENABLE with its current value. In QEMU's VBE
     * implementation, any write to the ENABLE register calls
     * vga_update_memory_access() which sets full_update = 1. This forces
     * vga_draw_graphic() to redraw all scanlines regardless of dirty-page
     * status, bypassing WHPX's broken EPT dirty tracking entirely. */
    uint16_t cur = bga_read(VBE_DISPI_INDEX_ENABLE);
    bga_write(VBE_DISPI_INDEX_ENABLE, cur);
}

static int _bga_flip_count;

void bga_flip(int page)
{
    if (!_bga_present)
    {
        return;
    }
    if (page < 0 || page > 1)
    {
        return;
    }
    _bga_cur_page = page;
    uint16_t yoff = (uint16_t)(page * _bga_height);
    bga_write(VBE_DISPI_INDEX_Y_OFFSET, yoff);

    if (_bga_flip_count < 5)
    {
        dbg_serial("BGA:FLIP p=");
        dbg_hex32(page);
        dbg_serial(" yoff=");
        dbg_hex32(yoff);
        uint16_t rb = bga_read(VBE_DISPI_INDEX_Y_OFFSET);
        dbg_serial(" rb=");
        dbg_hex32(rb);
        dbg_serial("\r\n");
        _bga_flip_count++;
    }
}

uint16_t bga_set_mode(uint16_t w, uint16_t h, uint16_t bpp)
{
    if (!_bga_present)
    {
        return 0;
    }

    /* check VRAM capacity for requested mode */
    uint32_t row_bytes = (uint32_t)w * (bpp / 8);
    uint32_t one_page  = row_bytes * h;
    if (one_page > _bga_vram_bytes)
    {
        return 0;
    }

    /* disable VBE before reprogramming */
    bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_NOCLEARMEM);

    bga_write(VBE_DISPI_INDEX_XRES, w);
    bga_write(VBE_DISPI_INDEX_YRES, h);
    bga_write(VBE_DISPI_INDEX_BPP, bpp);

    /* configure virtual height for double-buffering if VRAM allows */
    _bga_double_buf = (_bga_vram_bytes >= one_page * 2);
    bga_write(VBE_DISPI_INDEX_VIRT_HEIGHT, _bga_double_buf ? h * 2 : h);

    /* re-enable with LFB + no clear */
    bga_write(VBE_DISPI_INDEX_ENABLE,
              VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED | VBE_DISPI_NOCLEARMEM);

    bga_write(VBE_DISPI_INDEX_Y_OFFSET, 0);
    _bga_cur_page = 0;

    _bga_width  = w;
    _bga_height = h;

    /* read back the virtual width the device settled on -- pitch = virt_width * bytes_per_pixel */
    uint16_t virt_w = bga_read(VBE_DISPI_INDEX_VIRT_WIDTH);
    _bga_pitch = virt_w * (bpp / 8);

    dbg_serial("BGA:MODE ");
    dbg_hex32(w);
    dbg_serial("x");
    dbg_hex32(h);
    dbg_serial("x");
    dbg_hex32(bpp);
    dbg_serial(" pitch=");
    dbg_hex32(_bga_pitch);
    dbg_serial(" dblbuf=");
    dbg_serial(_bga_double_buf ? "yes" : "no");
    dbg_serial("\r\n");

    return _bga_pitch;
}
