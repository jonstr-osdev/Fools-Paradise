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

static void canvas_mark_dirty(canvas_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (!c || w == 0 || h == 0)
    {
        return;
    }
    if (x >= c->w || y >= c->h)
    {
        return;
    }
    if (x + w > c->w)
    {
        w = c->w - x;
    }
    if (y + h > c->h)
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
        return;
    }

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

void canvas_fill_rect(canvas_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t argb)
{
    if (x >= c->w || y >= c->h)
    {
        return;
    }
    if (x + w > c->w)
    {
        w = c->w - x;
    }
    if (y + h > c->h)
    {
        h = c->h - y;
    }
    for (uint32_t row = y; row < y + h; row++)
    {
        uint32_t *dst = &c->buf[row * c->stride + x];
        for (uint32_t col = 0; col < w; col++)
        {
            dst[col] = argb;
        }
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
            for (uint32_t i = 0; i < count; i++)
            {
                c->buf[i] = argb;
            }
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
                for (uint16_t col = 0; col < c->w; col++)
                {
                    dst[col] = argb;
                }
            }
        }
    }
    canvas_mark_dirty(c, 0, 0, c->w, c->h);
}

void canvas_blit_scaled(canvas_t *c, uint32_t dx, uint32_t dy,
                        uint32_t *src, uint32_t src_w, uint32_t src_h,
                        uint32_t scale)
{
    if (!c || !src || scale == 0)
    {
        return;
    }

    uint32_t dst_w = src_w * scale;
    uint32_t dst_h = src_h * scale;

    /* clip to canvas bounds */
    if (dx >= c->w || dy >= c->h)
    {
        return;
    }
    if (dx + dst_w > c->w)
    {
        dst_w = c->w - dx;
    }
    if (dy + dst_h > c->h)
    {
        dst_h = c->h - dy;
    }

    uint32_t cw = c->stride;

    for (uint32_t sy = 0; sy < src_h; sy++)
    {
        uint32_t base_dy = dy + sy * scale;
        if (base_dy >= c->h)
        {
            break;
        }

        /* expand one source row into the first destination row */
        uint32_t *dst_row = &c->buf[base_dy * cw + dx];
        uint32_t *src_row = &src[sy * src_w];
        uint32_t cols = (dst_w < src_w * scale) ? dst_w : src_w * scale;

        if (scale == 1)
        {
            memcpy(dst_row, src_row, cols * sizeof(uint32_t));
        }
        else if (scale == 4 && cols == src_w * 4)
        {
            uint64_t *dst64 = (uint64_t *)dst_row;
            for (uint32_t sx = 0; sx < src_w; sx++)
            {
                uint64_t px64 = (uint64_t)src_row[sx];
                uint64_t pair = (px64 << 32) | px64;
                dst64[sx * 2]     = pair;
                dst64[sx * 2 + 1] = pair;
            }
        }
        else
        {
            uint32_t col = 0;
            for (uint32_t sx = 0; sx < src_w && col < cols; sx++)
            {
                uint32_t pixel = src_row[sx];
                for (uint32_t k = 0; k < scale && col < cols; k++)
                {
                    dst_row[col++] = pixel;
                }
            }
        }

        /* duplicate expanded row for remaining scale lines */
        uint32_t row_bytes = cols * sizeof(uint32_t);
        for (uint32_t k = 1; k < scale; k++)
        {
            uint32_t ry = base_dy + k;
            if (ry >= c->h)
            {
                break;
            }
            memcpy(&c->buf[ry * cw + dx], dst_row, row_bytes);
        }
    }

    canvas_mark_dirty(c, (uint16_t)dx, (uint16_t)dy, (uint16_t)dst_w, (uint16_t)dst_h);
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

    font_blit_glyph_scaled(cvs->buf, cvs->w, cvs->h, cvs->stride, px, py, ch, fg, bg);

    canvas_mark_dirty(cvs, px, py, FONT_CELL_W, FONT_CELL_H);
}

void canvas_text_px(canvas_t *cvs, uint32_t px, uint32_t py,
                    const char *str, uint32_t fg, uint32_t bg)
{
    if (!cvs || !str)
    {
        return;
    }

    for (uint32_t i = 0; str[i]; i++)
    {
        canvas_glyph_px(cvs, px + i * FONT_CELL_W, py,
                        (uint8_t)str[i], fg, bg);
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
    if (!cvs || !str)
    {
        return;
    }
    for (uint32_t i = 0; str[i]; i++)
    {
        canvas_glyph_native(cvs, px + i * FONT_GLYPH_WIDTH, py,
                            (uint8_t)str[i], fg, bg);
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
    if (!c || y >= c->h)
    {
        return;
    }
    if (x + w > c->w)
    {
        w = c->w - x;
    }
    for (uint32_t i = 0; i < w; i++)
    {
        c->buf[y * c->stride + x + i] = color;
    }
    canvas_mark_dirty(c, x, y, w, 1);
}

void canvas_vline(canvas_t *c, uint32_t x, uint32_t y, uint32_t h, uint32_t color)
{
    if (!c || x >= c->w)
    {
        return;
    }
    if (y + h > c->h)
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

    return sv;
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
