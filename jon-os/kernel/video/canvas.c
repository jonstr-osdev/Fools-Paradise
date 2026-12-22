/*************************************************************************************//*
/
/ JON-STR 03-10-2026
/  - Canvas -- software pixel buffer with z-ordering
/  - Drawing goes to canvas buf, compositor blits to hw framebuffer
/
*//*************************************************************************************/

#include "video/canvas.h"
#include "video/compositor.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"
#include "task/task.h"

_Static_assert(__builtin_offsetof(canvas_t, next_comp) == 48, "canvas_t next_comp");
_Static_assert(sizeof(canvas_t) == 72, "canvas_t ABI");

void canvas_mark_dirty(canvas_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (!c || w == 0 || h == 0)
    {
        return;
    }
    if (x >= c->w || y >= c->h)
    {
        return;
    }
    if (w > c->w - x)
    {
        w = c->w - x;
    }
    if (h > c->h - y)
    {
        h = c->h - y;
    }

    if (!c->has_dirty)
    {
        c->dirty_x = (uint16_t)x;
        c->dirty_y = (uint16_t)y;
        c->dirty_w = (uint16_t)w;
        c->dirty_h = (uint16_t)h;
        c->has_dirty = true;
    }
    else
    {
        uint32_t x2 = (uint32_t)c->dirty_x + c->dirty_w;
        uint32_t y2 = (uint32_t)c->dirty_y + c->dirty_h;
        uint32_t nx2 = x + w;
        uint32_t ny2 = y + h;

        if (x < c->dirty_x)
        {
            c->dirty_x = (uint16_t)x;
        }
        if (y < c->dirty_y)
        {
            c->dirty_y = (uint16_t)y;
        }
        if (nx2 > x2)
        {
            x2 = nx2;
        }
        if (ny2 > y2)
        {
            y2 = ny2;
        }

        c->dirty_w = (uint16_t)(x2 - c->dirty_x);
        c->dirty_h = (uint16_t)(y2 - c->dirty_y);
    }

    if (c->parent)
    {
        canvas_mark_dirty(c->parent, (uint32_t)c->x + x, (uint32_t)c->y + y, w, h);
    }
}

static void canvas_publish_dirty(canvas_t *c)
{
    uint16_t dirty_x;
    uint16_t dirty_y;
    uint16_t dirty_w;
    uint16_t dirty_h;

    if (!c)
    {
        return;
    }

    if (c->has_dirty)
    {
        dirty_x = c->dirty_x;
        dirty_y = c->dirty_y;
        dirty_w = c->dirty_w;
        dirty_h = c->dirty_h;
    }
    else
    {
        dirty_x = 0;
        dirty_y = 0;
        dirty_w = c->w;
        dirty_h = c->h;
    }

    c->has_dirty = false;
    c->dirty_x = 0;
    c->dirty_y = 0;
    c->dirty_w = 0;
    c->dirty_h = 0;

    compositor_mark_dirty((uint16_t)(c->x + dirty_x),
                          (uint16_t)(c->y + dirty_y),
                          dirty_w,
                          dirty_h);
}

canvas_t *canvas_create(uint16_t x, uint16_t y, uint16_t w, uint16_t h, int16_t z)
{
    canvas_t *c = (canvas_t *)malloc(sizeof(canvas_t));
    if (!c)
    {
        return (0);
    }

    uint32_t *buf = calloc((uint32_t)w * h, sizeof(uint32_t));
    if (!buf)
    {
        free(c);
        return (0);
    }

    memset(c, 0, sizeof(canvas_t));
    c->buf         = buf;
    c->back_buf    = (0);
    c->x           = x;
    c->y           = y;
    c->w           = w;
    c->h           = h;
    c->stride      = w;
    c->z           = z;
    c->has_dirty   = false;
    c->visible     = true;
    c->transparent = false;
    c->next_comp   = (0);
    c->next_owned  = (0);
    c->parent      = (0);

    /* remember which heap owns this canvas's buffers */
    task_t *owner = task_current();
    c->owner_heap  = owner ? task_get_heap(owner) : kernel_heap_ptr();

    return c;
}

void canvas_destroy(canvas_t *c)
{
    if (!c)
    {
        return;
    }
    heap_t *h = c->owner_heap;
    heap_free(h, c->buf);
    c->buf = (0);
    if (c->back_buf)
    {
        heap_free(h, c->back_buf);
        c->back_buf = (0);
    }
    heap_free(h, c);
}

void canvas_resize(canvas_t *c, uint16_t new_w, uint16_t new_h)
{
    if (!c || (c->w == new_w && c->h == new_h))
    {
        return;
    }
    heap_t *h = c->owner_heap;
    uint32_t *new_buf = heap_calloc(h, (uint32_t)new_w * new_h, sizeof(uint32_t));
    if (!new_buf)
    {
        return;
    }
    heap_free(h, c->buf);
    c->buf   = new_buf;
    if (c->back_buf)
    {
        heap_free(h, c->back_buf);
        c->back_buf = (0);
    }
    c->w      = new_w;
    c->h      = new_h;
    c->stride = new_w;
    canvas_mark_dirty(c, 0, 0, new_w, new_h);
}

void canvas_pixel(canvas_t *c, uint32_t x, uint32_t y, uint32_t argb)
{
    if (!c)
    {
        return;
    }
    if (x < c->w && y < c->h)
    {
        c->buf[y * c->stride + x] = argb;
        canvas_mark_dirty(c, x, y, 1, 1);
    }
}

static inline void _fill_u32(uint32_t *dst, uint32_t count, uint32_t argb)
{
    uint32_t i = 0;
    if (count > 0 && ((uintptr_t)dst & 7))
    {
        dst[0] = argb;
        i = 1;
    }
    uint64_t pair = ((uint64_t)argb << 32) | (uint64_t)argb;
    for (; i + 2 <= count; i += 2)
    {
        *(uint64_t *)(dst + i) = pair;
    }
    if (i < count)
    {
        dst[i] = argb;
    }
}

void canvas_fill_rect(canvas_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t argb)
{
    if (!c || w == 0 || h == 0)
    {
        return;
    }
    if (x >= c->w || y >= c->h)
    {
        return;
    }
    if (w > c->w - x)
    {
        w = c->w - x;
    }
    if (h > c->h - y)
    {
        h = c->h - y;
    }
    for (uint32_t row = y; row < y + h; row++)
    {
        _fill_u32(&c->buf[row * c->stride + x], w, argb);
    }
    canvas_mark_dirty(c, x, y, w, h);
}

void canvas_clear(canvas_t *c, uint32_t argb)
{
    if (!c)
    {
        return;
    }
    if (c->stride == c->w)
    {
        /* contiguous buffer -- fast path (normal canvases) */
        uint32_t count = (uint32_t)c->w * c->h;
        if (argb == 0)
        {
            memset(c->buf, 0, count * sizeof(uint32_t));
        }
        else
        {
            _fill_u32(c->buf, count, argb);
        }
    }
    else
    {
        /* subview -- row-by-row */
        for (uint16_t row = 0; row < c->h; row++)
        {
            uint32_t *dst = &c->buf[row * c->stride];
            if (argb == 0)
            {
                memset(dst, 0, c->w * sizeof(uint32_t));
            }
            else
            {
                _fill_u32(dst, c->w, argb);
            }
        }
    }
    canvas_mark_dirty(c, 0, 0, c->w, c->h);
}

static void _canvas_blit_scaled_core(canvas_t *c, int32_t dx, int32_t dy,
                                     const uint32_t *src, uint32_t src_w, uint32_t src_h,
                                     uint32_t scale,
                                     int32_t vp_x, int32_t vp_y, int32_t vp_w, int32_t vp_h,
                                     bool check_trans)
{
    if (!c || !c->buf || !src || src_w == 0 || src_h == 0 || scale == 0 || vp_w <= 0 || vp_h <= 0)
    {
        return;
    }

    int64_t out_x0 = (int64_t)dx;
    int64_t out_y0 = (int64_t)dy;
    int64_t out_x1 = out_x0 + (int64_t)src_w * (int64_t)scale;
    int64_t out_y1 = out_y0 + (int64_t)src_h * (int64_t)scale;

    int64_t clip_x0 = (vp_x > 0) ? (int64_t)vp_x : 0;
    int64_t clip_y0 = (vp_y > 0) ? (int64_t)vp_y : 0;
    int64_t clip_x1 = (int64_t)vp_x + (int64_t)vp_w;
    int64_t clip_y1 = (int64_t)vp_y + (int64_t)vp_h;

    if (clip_x1 > (int64_t)c->w)
    {
        clip_x1 = (int64_t)c->w;
    }
    if (clip_y1 > (int64_t)c->h)
    {
        clip_y1 = (int64_t)c->h;
    }

    if (out_x0 < clip_x0)
    {
        out_x0 = clip_x0;
    }
    if (out_y0 < clip_y0)
    {
        out_y0 = clip_y0;
    }
    if (out_x1 > clip_x1)
    {
        out_x1 = clip_x1;
    }
    if (out_y1 > clip_y1)
    {
        out_y1 = clip_y1;
    }

    if (out_x1 <= out_x0 || out_y1 <= out_y0)
    {
        return;
    }

    uint32_t stride = c->stride;
    uint32_t cols = (uint32_t)(out_x1 - out_x0);
    uint32_t rows = (uint32_t)(out_y1 - out_y0);
    int64_t rel_x0 = out_x0 - (int64_t)dx;
    int64_t rel_y0 = out_y0 - (int64_t)dy;
    uint32_t sy = (uint32_t)(rel_y0 / (int64_t)scale);
    uint32_t sub_y = (uint32_t)(rel_y0 % (int64_t)scale);
    uint32_t start_sx = (uint32_t)(rel_x0 / (int64_t)scale);
    uint32_t start_sub_x = (uint32_t)(rel_x0 % (int64_t)scale);

    if (!check_trans)
    {
        uint32_t row_bytes = cols * sizeof(uint32_t);
        int64_t py = out_y0;

        while (py < out_y1)
        {
            const uint32_t *src_row = &src[sy * src_w + start_sx];
            uint32_t *dst_row = &c->buf[(uint32_t)py * stride + (uint32_t)out_x0];

            if (scale == 1)
            {
                memcpy(dst_row, src_row, row_bytes);
            }
            else if (scale == 4 && start_sub_x == 0 && (cols & 3u) == 0)
            {
                uint32_t pair_src_w = cols / 4;
                uint64_t *dst64 = (uint64_t *)dst_row;
                for (uint32_t sx = 0; sx < pair_src_w; sx++)
                {
                    uint64_t px64 = (uint64_t)src_row[sx];
                    uint64_t pair = (px64 << 32) | px64;
                    dst64[sx * 2]     = pair;
                    dst64[sx * 2 + 1] = pair;
                }
            }
            else
            {
                uint32_t sx = 0;
                uint32_t sub_x = start_sub_x;
                for (uint32_t col = 0; col < cols; col++)
                {
                    dst_row[col] = src_row[sx];
                    sub_x++;
                    if (sub_x == scale)
                    {
                        sub_x = 0;
                        sx++;
                    }
                }
            }

            /* duplicate expanded row for remaining lines of this source row */
            uint32_t dup_lines = scale - sub_y;
            for (uint32_t k = 1; k < dup_lines && (py + (int64_t)k) < out_y1; k++)
            {
                memcpy(&c->buf[(uint32_t)(py + (int64_t)k) * stride + (uint32_t)out_x0],
                       dst_row, row_bytes);
            }

            py += (int64_t)dup_lines;
            sub_y = 0;
            sy++;
        }
    }
    else
    {
        for (int64_t py = out_y0; py < out_y1; py++)
        {
            const uint32_t *src_row = &src[sy * src_w];
            uint32_t *dst_row = &c->buf[(uint32_t)py * stride];
            uint32_t sx = start_sx;
            uint32_t sub_x = start_sub_x;

            for (int64_t px = out_x0; px < out_x1; px++)
            {
                uint32_t pixel = src_row[sx];
                if (pixel != CANVAS_TRANSPARENT)
                {
                    dst_row[(uint32_t)px] = pixel;
                }
                sub_x++;
                if (sub_x == scale)
                {
                    sub_x = 0;
                    sx++;
                }
            }

            sub_y++;
            if (sub_y == scale)
            {
                sub_y = 0;
                sy++;
            }
        }
    }

    canvas_mark_dirty(c, (uint32_t)out_x0, (uint32_t)out_y0, cols, rows);
}

void canvas_blit_scaled(canvas_t *c, uint32_t dx, uint32_t dy,
                        uint32_t *src, uint32_t src_w, uint32_t src_h,
                        uint32_t scale)
{
    if (!c || dx >= c->w || dy >= c->h)
    {
        return;
    }

    _canvas_blit_scaled_core(c, (int32_t)dx, (int32_t)dy, src, src_w, src_h, scale,
                             0, 0, (int32_t)c->w, (int32_t)c->h, false);
}

void canvas_blit_scaled_clipped(canvas_t *c, int32_t dx, int32_t dy,
                                const uint32_t *src, uint32_t src_w, uint32_t src_h,
                                uint32_t scale,
                                int32_t vp_x, int32_t vp_y, int32_t vp_w, int32_t vp_h)
{
    if (!c)
    {
        return;
    }

    _canvas_blit_scaled_core(c, dx, dy, src, src_w, src_h, scale,
                             vp_x, vp_y, vp_w, vp_h, c->transparent);
}

void canvas_glyph(canvas_t *cvs, uint32_t cx, uint32_t cy_abs, uint8_t ch, uint32_t fg, uint32_t bg)
{
    uint32_t px = cx * FONT_CELL_W;
    uint32_t py = cy_abs * FONT_CELL_H;

    canvas_glyph_px(cvs, px, py, ch, fg, bg);
}

void canvas_glyph_px(canvas_t *cvs, uint32_t px, uint32_t py,
                     uint8_t ch, uint32_t fg, uint32_t bg)
{
    if (!cvs)
    {
        return;
    }

    if (px >= cvs->w || py >= cvs->h)
    {
        return;
    }

    if (font_scale_num() == font_scale_den())
    {
        font_blit_glyph_native(cvs->buf, cvs->w, cvs->h, cvs->stride, px, py, ch, fg, bg);
    }
    else
    {
        font_blit_glyph_scaled(cvs->buf, cvs->w, cvs->h, cvs->stride, px, py, ch, fg, bg);
    }

    canvas_mark_dirty(cvs, px, py, FONT_CELL_W, FONT_CELL_H);
}

void canvas_text_px(canvas_t *cvs, uint32_t px, uint32_t py,
                    const char *str, uint32_t fg, uint32_t bg)
{
    if (!cvs || !str || px >= cvs->w || py >= cvs->h)
    {
        return;
    }

    uint32_t cell_w = FONT_CELL_W;
    uint32_t cell_h = FONT_CELL_H;
    bool native     = (font_scale_num() == font_scale_den());
    uint32_t cur_x  = px;
    uint32_t drawn  = 0;

    for (uint32_t i = 0; str[i]; i++)
    {
        if (cur_x >= cvs->w)
        {
            break;
        }
        if (native)
        {
            font_blit_glyph_native(cvs->buf, cvs->w, cvs->h, cvs->stride, cur_x, py,
                                   (uint8_t)str[i], fg, bg);
        }
        else
        {
            font_blit_glyph_scaled(cvs->buf, cvs->w, cvs->h, cvs->stride, cur_x, py,
                                   (uint8_t)str[i], fg, bg);
        }
        cur_x += cell_w;
        drawn++;
    }

    if (drawn > 0)
    {
        canvas_mark_dirty(cvs, px, py, drawn * cell_w, cell_h);
    }
}

void canvas_glyph_native(canvas_t *cvs, uint32_t px, uint32_t py,
                         uint8_t ch, uint32_t fg, uint32_t bg)
{
    if (!cvs)
    {
        return;
    }

    font_blit_glyph_native(cvs->buf, cvs->w, cvs->h, cvs->stride, px, py, ch, fg, bg);
    canvas_mark_dirty(cvs, px, py, FONT_GLYPH_WIDTH, FONT_GLYPH_HEIGHT);
}

void canvas_text_native(canvas_t *cvs, uint32_t px, uint32_t py,
                        const char *str, uint32_t fg, uint32_t bg)
{
    if (!cvs || !str || px >= cvs->w || py >= cvs->h)
    {
        return;
    }

    uint32_t cur_x = px;
    uint32_t drawn = 0;
    for (uint32_t i = 0; str[i]; i++)
    {
        if (cur_x >= cvs->w)
        {
            break;
        }
        font_blit_glyph_native(cvs->buf, cvs->w, cvs->h, cvs->stride, cur_x, py,
                               (uint8_t)str[i], fg, bg);
        cur_x += FONT_GLYPH_WIDTH;
        drawn++;
    }

    if (drawn > 0)
    {
        canvas_mark_dirty(cvs, px, py, drawn * FONT_GLYPH_WIDTH, FONT_GLYPH_HEIGHT);
    }
}

void canvas_glyph_1x(canvas_t *cvs, uint32_t px, uint32_t py,
                     uint8_t ch, uint32_t fg, uint32_t bg)
{
    canvas_glyph_native(cvs, px, py, ch, fg, bg);
}

void canvas_text_1x(canvas_t *cvs, uint32_t px, uint32_t py,
                    const char *str, uint32_t fg, uint32_t bg)
{
    canvas_text_native(cvs, px, py, str, fg, bg);
}

void canvas_hline(canvas_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t color)
{
    canvas_fill_rect(c, x, y, w, 1, color);
}

void canvas_vline(canvas_t *c, uint32_t x, uint32_t y, uint32_t h, uint32_t color)
{
    if (!c || h == 0 || x >= c->w || y >= c->h)
    {
        return;
    }
    if (h > c->h - y)
    {
        h = c->h - y;
    }
    for (uint32_t i = 0; i < h; i++)
    {
        c->buf[(y + i) * c->stride + x] = color;
    }
    canvas_mark_dirty(c, x, y, 1, h);
}

void canvas_rect(canvas_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color)
{
    if (!c || w < 2 || h < 2)
    {
        return;
    }
    canvas_hline(c, x, y, w, color);
    canvas_hline(c, x, y + h - 1, w, color);
    canvas_vline(c, x, y, h, color);
    canvas_vline(c, x + w - 1, y, h, color);
}

uint32_t canvas_read_pixel(canvas_t *c, uint32_t x, uint32_t y)
{
    if (x < c->w && y < c->h)
    {
        return c->buf[y * c->stride + x];
    }
    return 0;
}

uint16_t canvas_get_w(canvas_t *c)
{
    return c->w;
}

uint16_t canvas_get_h(canvas_t *c)
{
    return c->h;
}

void canvas_present(canvas_t *c)
{
    if (!c)
    {
        return;
    }
    canvas_publish_dirty(c);
    compositor_wake();
}

void canvas_present_rect(canvas_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (!c)
    {
        return;
    }

    canvas_mark_dirty(c, x, y, w, h);
    canvas_present(c);
}

/* ---- subview (non-owning window into parent canvas) ---- */

canvas_t *canvas_subview(canvas_t *parent, uint16_t x, uint16_t y,
                         uint16_t w, uint16_t h)
{
    if (!parent || !parent->buf)
    {
        return (0);
    }
    if (x + w > parent->w || y + h > parent->h)
    {
        return (0);
    }

    canvas_t *sv = (canvas_t *)malloc(sizeof(canvas_t));
    if (!sv)
    {
        return (0);
    }

    memset(sv, 0, sizeof(canvas_t));
    sv->buf         = &parent->buf[(uint32_t)y * parent->stride + x];
    sv->back_buf    = (0);
    sv->owner_heap  = (0);     /* subview does NOT own its buffer */
    sv->x           = x;
    sv->y           = y;
    sv->w           = w;
    sv->h           = h;
    sv->stride      = parent->stride;
    sv->z           = 0;
    sv->has_dirty   = false;
    sv->visible     = false;   /* subviews never enter compositor */
    sv->transparent = false;
    sv->next_comp   = (0);
    sv->next_owned  = (0);
    sv->parent      = parent;

    return sv;
}

bool canvas_subview_clipped(canvas_t *out, canvas_t *parent,
                            int32_t x, int32_t y, int32_t w, int32_t h,
                            int32_t vp_x, int32_t vp_y, int32_t vp_w, int32_t vp_h,
                            int32_t *src_off_x, int32_t *src_off_y)
{
    if (out)
    {
        memset(out, 0, sizeof(canvas_t));
    }
    if (!out || !parent || !parent->buf || w <= 0 || h <= 0 || vp_w <= 0 || vp_h <= 0)
    {
        return false;
    }

    int64_t cx0 = (int64_t)x;
    int64_t cy0 = (int64_t)y;
    int64_t cx1 = cx0 + (int64_t)w;
    int64_t cy1 = cy0 + (int64_t)h;

    int64_t vx0 = (int64_t)vp_x;
    int64_t vy0 = (int64_t)vp_y;
    int64_t vx1 = vx0 + (int64_t)vp_w;
    int64_t vy1 = vy0 + (int64_t)vp_h;

    if (cx0 < 0)
    {
        cx0 = 0;
    }
    if (cy0 < 0)
    {
        cy0 = 0;
    }
    if (cx0 < vx0)
    {
        cx0 = vx0;
    }
    if (cy0 < vy0)
    {
        cy0 = vy0;
    }

    if (cx1 > (int64_t)parent->w)
    {
        cx1 = (int64_t)parent->w;
    }
    if (cy1 > (int64_t)parent->h)
    {
        cy1 = (int64_t)parent->h;
    }
    if (cx1 > vx1)
    {
        cx1 = vx1;
    }
    if (cy1 > vy1)
    {
        cy1 = vy1;
    }

    if (cx1 <= cx0 || cy1 <= cy0)
    {
        return false;
    }

    int32_t cx = (int32_t)cx0;
    int32_t cy = (int32_t)cy0;
    int32_t cw = (int32_t)(cx1 - cx0);
    int32_t ch = (int32_t)(cy1 - cy0);

    out->buf     = parent->buf + (uint32_t)cy * (uint32_t)parent->stride + (uint32_t)cx;
    out->x       = (uint16_t)cx;
    out->y       = (uint16_t)cy;
    out->w       = (uint16_t)cw;
    out->h       = (uint16_t)ch;
    out->stride  = parent->stride;
    out->parent  = parent;
    out->visible = true;

    if (src_off_x)
    {
        *src_off_x = (int32_t)(cx0 - (int64_t)x);
    }
    if (src_off_y)
    {
        *src_off_y = (int32_t)(cy0 - (int64_t)y);
    }

    return true;
}

void canvas_subview_destroy(canvas_t *sv)
{
    if (!sv)
    {
        return;
    }
    /* Do NOT free sv->buf -- it belongs to the parent canvas.
       Do NOT call canvas_destroy -- heap_free(NULL, ptr) would crash. */
    free(sv);
}
