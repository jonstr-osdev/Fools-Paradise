/*************************************************************************************//*
/
/ JON-STR 03-10-2026
/  - Compositor -- owns the hardware framebuffer
/  - Blits canvas buffers to screen in z-order (painter's algorithm)
/  - Creates system canvases: console, topbar, cursor
/
*//*************************************************************************************/

#include "video/compositor.h"
#include "video/canvas.h"
#include "video/cursor.h"
#include "video/console.h"
#include "video/wm.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "stdlib/memcpy_sse2.h"
#include "task/task.h"
#include "arch/asm.h"
#include "arch/pit.h"
#include "drivers/bga.h"
#include "drivers/xhci.h"
#include "panic.h"
#include "dbg.h"

static uint8_t  *_hw_fb;
static uint16_t  _hw_pitch;
static uint16_t  _hw_width;
static uint16_t  _hw_height;

/* single persistent back buffer -- dirty-rect compositing */
static uint8_t  *_backbuf;
static uint32_t  _fb_size;

/* screen-space dirty region array -- falls back to union when full */
#define COMP_MAX_DIRTY  32

typedef struct {
    uint16_t x, y, w, h;
} comp_rect_t;

static comp_rect_t _dirty_rects[COMP_MAX_DIRTY];
static uint32_t    _dirty_count;

/* instrumentation */
static uint64_t _comp_runs;
static uint64_t _comp_rects;

/* z-sorted linked list of canvases (ascending z via next_comp) */
static canvas_t *_layer_head = (0);

/* system canvases */
static canvas_t *_con_canvas;
static canvas_t *_cur_canvas;
static bool      _cur_drawn_once;

/* WHPX page-flip invalidation: both VRAM pages mirror the same content.
   Alternating Y_OFFSET forces QEMU update_basic_params() -> full_update=1. */
static uint8_t  *_hw_fb_p1;        /* page 1 VRAM base, null if no dblbuf */
static int       _flip_page;       /* which page to display next (0 or 1) */
static bool      _dblbuf_inited;   /* one-time init flag */
static bool      _whpx_detected;

static bool _detect_whpx(void)
{
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1));
    if (!(ecx & (1u << 31)))
    {
        return false;
    }
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0x40000000));
    /* "Microsoft Hv" */
    return (ebx == 0x7263694Du && ecx == 0x666F736Fu && edx == 0x76482074u);
}

static inline void _vram_copy(void *dst, const void *src, size_t n)
{
    if (n >= 64)
    {
        memcpy_sse2_nofence(dst, src, n);
    }
    else
    {
        memcpy(dst, src, n);
    }
}

static canvas_t *compositor_find_base_layer(uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    canvas_t *base = _layer_head;
    uint32_t x2 = (uint32_t)x + w;
    uint32_t y2 = (uint32_t)y + h;

    for (canvas_t *c = _layer_head; c; c = c->next_comp)
    {
        if (!c->visible || c->transparent)
        {
            continue;
        }
        if (c->x > x || c->y > y)
        {
            continue;
        }
        if ((uint32_t)c->x + c->w < x2 || (uint32_t)c->y + c->h < y2)
        {
            continue;
        }

        base = c;
    }

    return base;
}

void compositor_init(uint8_t *fb, uint16_t pitch, uint16_t width, uint16_t height)
{
    _hw_fb     = fb;
    _hw_pitch  = pitch;
    _hw_width  = width;
    _hw_height = height;
    _layer_head = (0);

    _fb_size = (uint32_t)pitch * height;
    _backbuf = calloc(_fb_size, 1);
    if (_fb_size && !_backbuf)
    {
        panic("compositor_init: out of memory");
    }

    /* first frame: paint everything */
    _dirty_rects[0].x = 0;
    _dirty_rects[0].y = 0;
    _dirty_rects[0].w = width;
    _dirty_rects[0].h = height;
    _dirty_count = 1;

    dbg_serial("COMP:INIT buf=");
    dbg_hex64((uint64_t)_backbuf);
    dbg_serial(" size=");
    dbg_hex32(_fb_size);
    dbg_serial("\r\n");
}

void compositor_add(canvas_t *c)
{
    if (!c)
    {
        return;
    }

    uint64_t flags = cpu_save_cli();
    c->next_comp = (0);

    /* insert sorted by z (ascending) into linked list */
    if (!_layer_head || c->z < _layer_head->z)
    {
        c->next_comp = _layer_head;
        _layer_head  = c;
        cpu_restore_flags(flags);
        return;
    }

    canvas_t *prev = _layer_head;
    while (prev->next_comp && prev->next_comp->z <= c->z)
    {
        prev = prev->next_comp;
    }
    c->next_comp    = prev->next_comp;
    prev->next_comp = c;
    cpu_restore_flags(flags);
}

void compositor_remove(canvas_t *c)
{
    if (!c)
    {
        return;
    }

    uint64_t flags = cpu_save_cli();
    if (_layer_head == c)
    {
        _layer_head = c->next_comp;
        c->next_comp = (0);
        cpu_restore_flags(flags);
        return;
    }

    canvas_t *prev = _layer_head;
    while (prev && prev->next_comp != c)
    {
        prev = prev->next_comp;
    }
    if (prev)
    {
        prev->next_comp = c->next_comp;
        c->next_comp = (0);
    }
    cpu_restore_flags(flags);
}

static void _stamp_client_border(const canvas_t *c, uint32_t border_fg,
                                 bool stamp_top,
                                 uint16_t ix1, uint16_t iy1,
                                 uint16_t ix2, uint16_t iy2)
{
    if (!c || c->w == 0 || c->h == 0)
    {
        return;
    }

    uint16_t lx = c->x;
    uint16_t rx = (uint16_t)(c->x + c->w - 1);
    uint16_t ty = c->y;
    uint16_t by = (uint16_t)(c->y + c->h - 1);

    if (stamp_top && ty >= iy1 && ty < iy2)
    {
        uint32_t *dst = (uint32_t *)(_backbuf + ty * _hw_pitch);
        for (uint16_t col = ix1; col < ix2; col++)
        {
            dst[col] = border_fg;
        }
    }

    if (lx >= ix1 && lx < ix2)
    {
        for (uint16_t row = iy1; row < iy2; row++)
        {
            uint32_t *dst = (uint32_t *)(_backbuf + row * _hw_pitch);
            dst[lx] = border_fg;
        }
    }

    if (rx != lx && rx >= ix1 && rx < ix2)
    {
        for (uint16_t row = iy1; row < iy2; row++)
        {
            uint32_t *dst = (uint32_t *)(_backbuf + row * _hw_pitch);
            dst[rx] = border_fg;
        }
    }

    if (by >= iy1 && by < iy2)
    {
        uint32_t *dst = (uint32_t *)(_backbuf + by * _hw_pitch);
        for (uint16_t col = ix1; col < ix2; col++)
        {
            dst[col] = border_fg;
        }
    }
}

static void _composite_rect(uint16_t dx, uint16_t dy, uint16_t dw, uint16_t dh)
{
    /* clip to screen */
    if (dx >= _hw_width || dy >= _hw_height)
    {
        return;
    }
    if (dx + dw > _hw_width)
    {
        dw = _hw_width - dx;
    }
    if (dy + dh > _hw_height)
    {
        dh = _hw_height - dy;
    }

    /* if an opaque canvas fully covers the dirty rect, skip the clear */
    canvas_t *base = compositor_find_base_layer(dx, dy, dw, dh);

    bool skip_clear = (base && !base->transparent && base->visible &&
                       base->x <= dx && base->y <= dy &&
                       (uint32_t)base->x + base->w >= (uint32_t)dx + dw &&
                       (uint32_t)base->y + base->h >= (uint32_t)dy + dh);

    /* direct-blit fast path: if base fully covers dirty rect and no visible
       canvas above base intersects the dirty rect, skip the backbuf entirely */
    if (skip_clear)
    {
        bool direct_blit = true;
        for (canvas_t *c = base->next_comp; c; c = c->next_comp)
        {
            if (!c->visible)
            {
                continue;
            }
            if (c->x < dx + dw && c->x + c->w > dx &&
                c->y < dy + dh && c->y + c->h > dy)
            {
                direct_blit = false;
                break;
            }
        }
        if (direct_blit)
        {
            uint16_t src_x = dx - base->x;
            uint16_t src_y = dy - base->y;
            uint32_t row_bytes = (uint32_t)dw * sizeof(uint32_t);
            uint32_t base_border = 0;
            bool base_border_top = false;
            bool has_border = wm_get_client_border(base, &base_border, &base_border_top);

            if (!has_border)
            {
                if (dx == 0 && base->x == 0 && base->stride == _hw_width &&
                    row_bytes == (uint32_t)_hw_pitch)
                {
                    uint32_t *src = &base->buf[src_y * base->stride];
                    size_t total_bytes = (size_t)dh * _hw_pitch;
                    _vram_copy(_hw_fb + dy * _hw_pitch, src, total_bytes);
                    memcpy(_backbuf + dy * _hw_pitch, src, total_bytes);
                    if (_hw_fb_p1)
                    {
                        _vram_copy(_hw_fb_p1 + dy * _hw_pitch, src, total_bytes);
                    }
                }
                else
                {
                    for (uint16_t row = 0; row < dh; row++)
                    {
                        uint32_t *src = &base->buf[(src_y + row) * base->stride + src_x];
                        uint8_t  *dst_hw = _hw_fb   + (dy + row) * _hw_pitch + dx * sizeof(uint32_t);
                        uint8_t  *dst_bb = _backbuf + (dy + row) * _hw_pitch + dx * sizeof(uint32_t);
                        _vram_copy(dst_hw, src, row_bytes);
                        memcpy(dst_bb, src, row_bytes);
                        if (_hw_fb_p1)
                        {
                            uint8_t *dst_p1 = _hw_fb_p1 + (dy + row) * _hw_pitch + dx * sizeof(uint32_t);
                            _vram_copy(dst_p1, src, row_bytes);
                        }
                    }
                }
            }
            else
            {
                for (uint16_t row = 0; row < dh; row++)
                {
                    uint32_t *src = &base->buf[(src_y + row) * base->stride + src_x];
                    uint8_t  *dst_bb = _backbuf + (dy + row) * _hw_pitch + dx * sizeof(uint32_t);
                    memcpy(dst_bb, src, row_bytes);
                }
                _stamp_client_border(base, base_border, base_border_top,
                                     dx, dy, (uint16_t)(dx + dw), (uint16_t)(dy + dh));
                for (uint16_t row = 0; row < dh; row++)
                {
                    uint8_t *src_bb = _backbuf + (dy + row) * _hw_pitch + dx * sizeof(uint32_t);
                    uint8_t *dst_hw = _hw_fb   + (dy + row) * _hw_pitch + dx * sizeof(uint32_t);
                    _vram_copy(dst_hw, src_bb, row_bytes);
                    if (_hw_fb_p1)
                    {
                        uint8_t *dst_p1 = _hw_fb_p1 + (dy + row) * _hw_pitch + dx * sizeof(uint32_t);
                        _vram_copy(dst_p1, src_bb, row_bytes);
                    }
                }
            }
            return;
        }
    }

    if (!skip_clear)
    {
        /* clear dirty region in back buffer */
        for (uint16_t row = 0; row < dh; row++)
        {
            uint32_t *dst = (uint32_t *)(_backbuf + (dy + row) * _hw_pitch) + dx;
            memset(dst, 0, dw * sizeof(uint32_t));
        }
    }

    /* painter's algorithm: blit visible canvases intersecting dirty rect */
    uint16_t dx2 = dx + dw;
    uint16_t dy2 = dy + dh;

    for (canvas_t *c = base; c; c = c->next_comp)
    {
        if (!c->visible)
        {
            continue;
        }

        /* intersection of canvas rect with dirty rect */
        uint16_t cx2 = c->x + c->w;
        uint16_t cy2 = c->y + c->h;
        uint16_t ix1 = c->x > dx  ? c->x : dx;
        uint16_t iy1 = c->y > dy  ? c->y : dy;
        uint16_t ix2 = cx2  < dx2 ? cx2  : dx2;
        uint16_t iy2 = cy2  < dy2 ? cy2  : dy2;

        if (ix1 >= ix2 || iy1 >= iy2)
        {
            continue;
        }

        uint16_t iw    = ix2 - ix1;
        uint16_t ih    = iy2 - iy1;
        uint16_t src_x = ix1 - c->x;
        uint16_t src_y = iy1 - c->y;

        if (c->transparent)
        {
            for (uint16_t row = 0; row < ih; row++)
            {
                uint32_t *src = &c->buf[(src_y + row) * c->stride + src_x];
                uint32_t *dst = (uint32_t *)(_backbuf + (iy1 + row) * _hw_pitch) + ix1;
                for (uint16_t col = 0; col < iw; col++)
                {
                    if (src[col] != CANVAS_TRANSPARENT)
                    {
                        dst[col] = src[col];
                    }
                }
            }
        }
        else
        {
            for (uint16_t row = 0; row < ih; row++)
            {
                uint32_t *src = &c->buf[(src_y + row) * c->stride + src_x];
                uint32_t *dst = (uint32_t *)(_backbuf + (iy1 + row) * _hw_pitch) + ix1;
                memcpy(dst, src, iw * sizeof(uint32_t));
            }
        }

        uint32_t border_fg = 0;
        bool border_top = false;
        if (wm_get_client_border(c, &border_fg, &border_top))
        {
            _stamp_client_border(c, border_fg, border_top, ix1, iy1, ix2, iy2);
        }
    }

    /* present: copy dirty region to hardware framebuffer (both VRAM pages) */
    if (dx == 0 && dw * sizeof(uint32_t) == (uint32_t)_hw_pitch)
    {
        /* contiguous rows -- single blit */
        uint8_t *src = _backbuf + dy * _hw_pitch;
        uint8_t *dst = _hw_fb   + dy * _hw_pitch;
        _vram_copy(dst, src, (uint32_t)dh * _hw_pitch);
        if (_hw_fb_p1)
        {
            uint8_t *dst_p1 = _hw_fb_p1 + dy * _hw_pitch;
            _vram_copy(dst_p1, src, (uint32_t)dh * _hw_pitch);
        }
    }
    else
    {
        uint32_t row_bytes = (uint32_t)dw * sizeof(uint32_t);
        for (uint16_t row = 0; row < dh; row++)
        {
            uint8_t *src = _backbuf + (dy + row) * _hw_pitch + dx * sizeof(uint32_t);
            uint8_t *dst = _hw_fb   + (dy + row) * _hw_pitch + dx * sizeof(uint32_t);
            _vram_copy(dst, src, row_bytes);
            if (_hw_fb_p1)
            {
                uint8_t *dst_p1 = _hw_fb_p1 + (dy + row) * _hw_pitch + dx * sizeof(uint32_t);
                _vram_copy(dst_p1, src, row_bytes);
            }
        }
    }
}

static void _ensure_dblbuf_init(void)
{
    if (!_dblbuf_inited)
    {
        _dblbuf_inited = true;
        _whpx_detected = _detect_whpx();
        if (_whpx_detected && bga_double_buffered())
        {
            _hw_fb_p1 = _hw_fb + _fb_size;
            dbg_serial("COMP:DBLBUF fb0=");
            dbg_hex64((uint64_t)_hw_fb);
            dbg_serial(" fb1=");
            dbg_hex64((uint64_t)_hw_fb_p1);
            dbg_serial(" size=");
            dbg_hex32(_fb_size);
            dbg_serial("\r\n");
        }
        else
        {
            dbg_serial("COMP:DBLBUF off\r\n");
        }
    }
}

static void _compositor_present(void)
{
    /* one-time: detect WHPX + BGA double-buffering for page-flip invalidation */
    _ensure_dblbuf_init();

    /* consume cursor movement from ISR -- restore old 4x4 rect only;
       cursor itself is stamped post-composite as a hardware-like overlay */
    uint16_t cur_ox, cur_oy, cur_ow, cur_oh, cur_nx, cur_ny;
    bool cur_moved = cursor_consume_dirty(&cur_ox, &cur_oy, &cur_ow, &cur_oh,
                                          &cur_nx, &cur_ny);
    if (cur_moved)
    {
        if (_cur_drawn_once)
        {
            compositor_mark_dirty(cur_ox, cur_oy, cur_ow, cur_oh);
        }
        if (_cur_canvas)
        {
            _cur_canvas->x = cur_nx;
            _cur_canvas->y = cur_ny;
        }
    }

    if (_dirty_count == 0 && !(cur_moved && !_cur_drawn_once))
    {
        return;
    }

    /* snapshot and reset dirty array under cli to avoid ISR race */
    comp_rect_t snapshot[COMP_MAX_DIRTY];
    uint32_t count;

    uint64_t flags = cpu_save_cli();
    count = _dirty_count;
    if (count > 0)
    {
        memcpy(snapshot, _dirty_rects, count * sizeof(comp_rect_t));
        _dirty_count = 0;
    }
    cpu_restore_flags(flags);

    _comp_runs++;
    _comp_rects += count;

    for (uint32_t i = 0; i < count; i++)
    {
        _composite_rect(snapshot[i].x, snapshot[i].y,
                        snapshot[i].w, snapshot[i].h);
    }

    /* caret overlay: draw caret block directly into hw_fb (both pages).
       The canvas and backbuf stay caret-free for clean compositing.
       Show console caret whenever Fool owns focus (not behind a modal or occluding window). */
    uint32_t cpx, cpy, cw, ch, ccolor;
    window_t *fw = wm_get_focused();
    task_t *focused_task = event_get_focused();
    task_t *fool_task = task_find(1);
    bool fool_owns_focus = (!focused_task || focused_task == fool_task);
    if (fool_owns_focus && !(fw && (fw->flags & WF_MODAL)) &&
        con_get_caret_rect(&cpx, &cpy, &cw, &ch, &ccolor) &&
        !wm_hit_test((int32_t)cpx, (int32_t)cpy) &&
        !wm_hit_test((int32_t)(cpx + cw - 1), (int32_t)(cpy + ch - 1)))
    {
        for (uint32_t row = 0; row < ch && (cpy + row) < _hw_height; row++)
        {
            uint32_t *dst = (uint32_t *)(_hw_fb + (cpy + row) * _hw_pitch);
            for (uint32_t col = 0; col < cw && (cpx + col) < _hw_width; col++)
            {
                dst[cpx + col] = ccolor;
            }
            if (_hw_fb_p1)
            {
                uint32_t *dst_p1 = (uint32_t *)(_hw_fb_p1 + (cpy + row) * _hw_pitch);
                for (uint32_t col = 0; col < cw && (cpx + col) < _hw_width; col++)
                {
                    dst_p1[cpx + col] = ccolor;
                }
            }
        }
    }

    /* cursor overlay: stamp 4x4 cursor directly into hw_fb (both pages)
       so cursor motion never blocks direct_blit or forces window recompositing */
    if (_cur_canvas && _cur_canvas->visible)
    {
        bool draw_cursor = cur_moved || !_cur_drawn_once;
        if (!draw_cursor)
        {
            uint16_t cx1 = _cur_canvas->x;
            uint16_t cy1 = _cur_canvas->y;
            uint16_t cx2 = (uint16_t)(cx1 + _cur_canvas->w);
            uint16_t cy2 = (uint16_t)(cy1 + _cur_canvas->h);
            for (uint32_t i = 0; i < count; i++)
            {
                uint16_t sx1 = snapshot[i].x;
                uint16_t sy1 = snapshot[i].y;
                uint16_t sx2 = (uint16_t)(sx1 + snapshot[i].w);
                uint16_t sy2 = (uint16_t)(sy1 + snapshot[i].h);
                if (cx1 < sx2 && cx2 > sx1 && cy1 < sy2 && cy2 > sy1)
                {
                    draw_cursor = true;
                    break;
                }
            }
        }
        if (draw_cursor)
        {
            uint16_t cx = _cur_canvas->x;
            uint16_t cy = _cur_canvas->y;
            for (uint16_t row = 0; row < _cur_canvas->h && (cy + row) < _hw_height; row++)
            {
                uint32_t *src_row = &_cur_canvas->buf[row * _cur_canvas->stride];
                uint32_t *dst = (uint32_t *)(_hw_fb + (cy + row) * _hw_pitch);
                uint32_t *dst_p1 = _hw_fb_p1
                    ? (uint32_t *)(_hw_fb_p1 + (cy + row) * _hw_pitch)
                    : (0);
                for (uint16_t col = 0; col < _cur_canvas->w && (cx + col) < _hw_width; col++)
                {
                    uint32_t px = src_row[col];
                    if (!_cur_canvas->transparent || px != CANVAS_TRANSPARENT)
                    {
                        dst[cx + col] = px;
                        if (dst_p1)
                        {
                            dst_p1[cx + col] = px;
                        }
                    }
                }
            }
            _cur_drawn_once = true;
        }
    }

    /* flush write-combining buffers so VRAM writes are globally visible.
       The framebuffer is mapped WC via MTRR. sfence drains the WC buffers
       without flushing the entire cache hierarchy (wbinvd causes a costly
       VMEXIT under WHPX that stalls interrupt delivery). Under TCG this
       is harmless since TCG has no real WC buffers. */
    cpu_sfence();

    /* WHPX display invalidation: flip Y_OFFSET between page 0 and page 1.
       Both pages have identical content (mirrored in _composite_rect and caret
       overlay above). The Y_OFFSET change makes QEMU's update_basic_params()
       detect a start_addr difference, setting full_update=1 and forcing a
       complete scanline redraw. Under TCG this is harmless. */
    if (_hw_fb_p1)
    {
        _flip_page ^= 1;
        bga_flip(_flip_page);
    }
}

void compositor_run(void)
{
    if (!_backbuf)
    {
        return;
    }

    /* poll xHCI event ring + update cursor under WHPX where PIT/IRQ delivery is unreliable */
    if (_whpx_detected)
    {
        xhci_poll();
        cursor_update();
    }

    _compositor_present();
}

void compositor_present_now(void)
{
    if (!_backbuf)
    {
        return;
    }

    _compositor_present();
}

void compositor_flush(void)
{
    compositor_run();
}

void fb_blit_scaled_direct(uint32_t dx, uint32_t dy, const uint32_t *src,
                           uint32_t src_w, uint32_t src_h, uint32_t scale)
{
    if (!_hw_fb || !src || src_w == 0 || src_h == 0 || scale == 0)
    {
        return;
    }
    if (dx >= _hw_width || dy >= _hw_height)
    {
        return;
    }

    _ensure_dblbuf_init();

    uint32_t max_src_w = ((uint32_t)_hw_width - dx) / scale;
    uint32_t max_src_h = ((uint32_t)_hw_height - dy) / scale;
    uint32_t vis_w = (src_w < max_src_w) ? src_w : max_src_w;
    uint32_t vis_h = (src_h < max_src_h) ? src_h : max_src_h;
    if (vis_w == 0 || vis_h == 0)
    {
        return;
    }

    size_t off = (size_t)dy * _hw_pitch + (size_t)dx * 4;
    blit_scaled_sse2_nofence(_hw_fb + off, _hw_pitch, src, src_w, vis_w, vis_h, scale);
    if (_hw_fb_p1)
    {
        blit_scaled_sse2_nofence(_hw_fb_p1 + off, _hw_pitch, src, src_w, vis_w, vis_h, scale);
    }

    cpu_sfence();

    if (_hw_fb_p1)
    {
        _flip_page ^= 1;
        bga_flip(_flip_page);
    }
}

void compositor_mark_dirty(uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    if (w == 0 || h == 0)
    {
        return;
    }
    if (x >= _hw_width || y >= _hw_height)
    {
        return;
    }
    if (x + w > _hw_width)
    {
        w = _hw_width - x;
    }
    if (y + h > _hw_height)
    {
        h = _hw_height - y;
    }

    uint64_t flags = cpu_save_cli();
    uint32_t x1 = x;
    uint32_t y1 = y;
    uint32_t x2 = (uint32_t)x + w;
    uint32_t y2 = (uint32_t)y + h;

    bool merged = true;
    while (merged)
    {
        merged = false;
        for (uint32_t i = 0; i < _dirty_count; i++)
        {
            uint32_t rx1 = _dirty_rects[i].x;
            uint32_t ry1 = _dirty_rects[i].y;
            uint32_t rx2 = rx1 + _dirty_rects[i].w;
            uint32_t ry2 = ry1 + _dirty_rects[i].h;

            if (x1 >= rx1 && y1 >= ry1 && x2 <= rx2 && y2 <= ry2)
            {
                cpu_restore_flags(flags);
                return;
            }

            uint32_t ux1 = (x1 < rx1) ? x1 : rx1;
            uint32_t uy1 = (y1 < ry1) ? y1 : ry1;
            uint32_t ux2 = (x2 > rx2) ? x2 : rx2;
            uint32_t uy2 = (y2 > ry2) ? y2 : ry2;

            uint64_t u_area = (uint64_t)(ux2 - ux1) * (uint64_t)(uy2 - uy1);
            uint64_t sum_area = (uint64_t)(x2 - x1) * (uint64_t)(y2 - y1) +
                                (uint64_t)(rx2 - rx1) * (uint64_t)(ry2 - ry1);
            if (u_area <= sum_area)
            {
                x1 = ux1;
                y1 = uy1;
                x2 = ux2;
                y2 = uy2;
                _dirty_count--;
                _dirty_rects[i] = _dirty_rects[_dirty_count];
                merged = true;
                break;
            }
        }
    }

    if (_dirty_count < COMP_MAX_DIRTY)
    {
        _dirty_rects[_dirty_count].x = (uint16_t)x1;
        _dirty_rects[_dirty_count].y = (uint16_t)y1;
        _dirty_rects[_dirty_count].w = (uint16_t)(x2 - x1);
        _dirty_rects[_dirty_count].h = (uint16_t)(y2 - y1);
        _dirty_count++;
        cpu_restore_flags(flags);
        return;
    }

    /* overflow: union all slots + merged rect into slot 0 */
    for (uint32_t i = 0; i < COMP_MAX_DIRTY; i++)
    {
        uint32_t rx1 = _dirty_rects[i].x;
        uint32_t ry1 = _dirty_rects[i].y;
        uint32_t rx2 = rx1 + _dirty_rects[i].w;
        uint32_t ry2 = ry1 + _dirty_rects[i].h;

        if (rx1 < x1)
        {
            x1 = rx1;
        }
        if (ry1 < y1)
        {
            y1 = ry1;
        }
        if (rx2 > x2)
        {
            x2 = rx2;
        }
        if (ry2 > y2)
        {
            y2 = ry2;
        }
    }

    _dirty_rects[0].x = (uint16_t)x1;
    _dirty_rects[0].y = (uint16_t)y1;
    _dirty_rects[0].w = (uint16_t)(x2 - x1);
    _dirty_rects[0].h = (uint16_t)(y2 - y1);
    _dirty_count = 1;
    cpu_restore_flags(flags);
}

void compositor_invalidate_all(void)
{
    compositor_mark_dirty(0, 0, _hw_width, _hw_height);
}

canvas_t *compositor_get_console(void)
{
    return _con_canvas;
}

canvas_t *compositor_get_cursor(void)
{
    return _cur_canvas;
}

static task_t *_comp_task;
static volatile int _wake_pending;

static void caret_timer_cb(void *ctx)
{
    (void)ctx;
    compositor_wake();
}

void compositor_entry(void)
{
    _comp_task = task_current();
    timer_add(caret_timer_cb, (0), 500, 0);  /* 500 ms periodic */
    dbg_serial("COMP:ALIVE\r\n");

    for (;;)
    {
        _wake_pending = 0;
        con_caret_tick();
        con_render();
        compositor_run();

        uint64_t wf = cpu_save_cli();
        if (!_wake_pending)
        {
            _comp_task->state = TASK_SLEEPING;
        }
        cpu_restore_flags(wf);
        task_yield();
    }
}

void compositor_wake(void)
{
    _wake_pending = 1;
    if (_comp_task)
    {
        task_wake(_comp_task);
    }
}

canvas_t *canvas_new(uint16_t x, uint16_t y, uint16_t w, uint16_t h, int16_t z)
{
    canvas_t *c = canvas_create(x, y, w, h, z);
    if (c)
    {
        compositor_add(c);

        /* prepend to calling task's ownership chain */
        task_t *self = task_current();
        c->next_owned     = self->canvas_list;
        self->canvas_list  = c;
    }
    return c;
}

void canvas_free(canvas_t *c)
{
    if (!c)
    {
        return;
    }

    dbg_serial("COMP:FREE ptr=");
    dbg_hex64((uint64_t)c);
    dbg_serial("\r\n");

    /* remove from calling task's ownership chain */
    task_t *self = task_current();
    if (self->canvas_list == c)
    {
        self->canvas_list = c->next_owned;
    }
    else
    {
        canvas_t *prev = self->canvas_list;
        while (prev && prev->next_owned != c)
        {
            prev = prev->next_owned;
        }
        if (prev)
        {
            prev->next_owned = c->next_owned;
        }
    }
    c->next_owned = (0);

    uint16_t old_x = c->x, old_y = c->y, old_w = c->w, old_h = c->h;
    compositor_remove(c);
    canvas_destroy(c);

    uint64_t flags = cpu_save_cli();
    compositor_mark_dirty(old_x, old_y, old_w, old_h);
    compositor_flush();
    cpu_restore_flags(flags);
}

void compositor_create_system_canvases(void)
{
    dbg_serial("COMP:CREATE w=");
    dbg_hex32(_hw_width);
    dbg_serial(" h=");
    dbg_hex32(_hw_height);
    dbg_serial("\r\n");

    /* console: full screen, z=0 */
    _con_canvas = canvas_create(0, 0, _hw_width, _hw_height, 0);

    dbg_serial("COMP:CON=");
    dbg_hex64((uint64_t)_con_canvas);
    if (_con_canvas)
    {
        dbg_serial(" buf=");
        dbg_hex64((uint64_t)_con_canvas->buf);
    }
    dbg_serial("\r\n");

    /* cursor: post-composite overlay (4x4 at 1x, scaled up with HiDPI font scale) */
    uint16_t cur_sz = (font_scale_num() > font_scale_den())
                    ? (uint16_t)(4u * font_scale_num() / font_scale_den())
                    : 4u;
    if (cur_sz > 12u)
    {
        cur_sz = 12u;
    }
    _cur_canvas = canvas_create(0, 0, cur_sz, cur_sz, 100);
    _cur_drawn_once = false;

    if (_con_canvas)
    {
        compositor_add(_con_canvas);
    }
}

uint64_t compositor_stat_runs(void)
{
    return _comp_runs;
}

