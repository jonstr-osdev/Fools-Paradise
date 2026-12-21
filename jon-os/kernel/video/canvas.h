#ifndef CANVAS_H
#define CANVAS_H

#include <stdint.h>
#include <stdbool.h>
#include "video/color.h"
#include "video/font_scale.h"
#include "mm/heap.h"

#define CANVAS_TRANSPARENT 0xFF000000  /* pixel value = skip during blit */

typedef struct canvas {
    uint32_t *buf;          /* draw buffer -- app writes here */
    uint32_t *back_buf;     /* presented buffer -- compositor reads here */
    heap_t   *owner_heap;   /* heap that owns buf/back_buf/this struct */
    uint16_t  x, y;         /* position on screen (pixels)   */
    uint16_t  w, h;         /* dimensions (pixels)           */
    uint16_t  stride;       /* row stride in pixels (>= w)   */
    int16_t   z;            /* z-order (higher = on top)     */
    bool      has_dirty;    /* local dirty region is valid   */
    uint16_t  dirty_x;
    uint16_t  dirty_y;
    uint16_t  dirty_w;
    uint16_t  dirty_h;
    bool      visible;      /* compositor skips if false     */
    bool      transparent;  /* if true, skip CANVAS_TRANSPARENT pixels */
    struct canvas *next_comp;   /* compositor z-sorted linked list */
    struct canvas *next_owned;  /* per-task ownership chain */
    struct canvas *parent;      /* parent canvas for subviews (NULL if root) */
} canvas_t;

/* lifecycle */
canvas_t *canvas_create(uint16_t x, uint16_t y, uint16_t w, uint16_t h, int16_t z);
void      canvas_destroy(canvas_t *c);

/* subview -- lightweight view into a parent canvas's pixel buffer */
canvas_t *canvas_subview(canvas_t *parent, uint16_t x, uint16_t y, uint16_t w, uint16_t h);
void      canvas_subview_destroy(canvas_t *c);
bool      canvas_subview_clipped(canvas_t *out, canvas_t *parent,
                                 int32_t x, int32_t y, int32_t w, int32_t h,
                                 int32_t vp_x, int32_t vp_y, int32_t vp_w, int32_t vp_h,
                                 int32_t *src_off_x, int32_t *src_off_y);

/* drawing -- all write to canvas buf, never to hw framebuffer */
void canvas_pixel(canvas_t *c, uint32_t x, uint32_t y, uint32_t argb);
void canvas_fill_rect(canvas_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t argb);
void canvas_clear(canvas_t *c, uint32_t argb);

/* blit a source pixel buffer to canvas with integer nearest-neighbor scaling */
void canvas_blit_scaled(canvas_t *c, uint32_t dx, uint32_t dy,
                        uint32_t *src, uint32_t src_w, uint32_t src_h,
                        uint32_t scale);
void canvas_blit_scaled_clipped(canvas_t *c, int32_t dx, int32_t dy,
                                const uint32_t *src, uint32_t src_w, uint32_t src_h,
                                uint32_t scale,
                                int32_t vp_x, int32_t vp_y, int32_t vp_w, int32_t vp_h);

/* read a pixel back from the canvas */
uint32_t canvas_read_pixel(canvas_t *c, uint32_t x, uint32_t y);

void canvas_glyph(canvas_t *cvs, uint32_t cx, uint32_t cy_abs, uint8_t ch, uint32_t fg, uint32_t bg);
void canvas_glyph_px(canvas_t *cvs, uint32_t px, uint32_t py, uint8_t ch, uint32_t fg, uint32_t bg);
void canvas_text_px(canvas_t *cvs, uint32_t px, uint32_t py, const char *str, uint32_t fg, uint32_t bg);

/* resize pixel buffer (contents undefined after resize) */
void canvas_resize(canvas_t *c, uint16_t new_w, uint16_t new_h);

/* accessors */
uint16_t canvas_get_w(canvas_t *c);
uint16_t canvas_get_h(canvas_t *c);

/* explicit native glyph / text (pixel coordinates, no scaling) */
void canvas_glyph_native(canvas_t *c, uint32_t px, uint32_t py, uint8_t ch, uint32_t fg, uint32_t bg);
void canvas_text_native(canvas_t *c, uint32_t px, uint32_t py, const char *str, uint32_t fg, uint32_t bg);

/* legacy compatibility wrappers */
void canvas_glyph_1x(canvas_t *c, uint32_t px, uint32_t py, uint8_t ch, uint32_t fg, uint32_t bg);
void canvas_text_1x(canvas_t *c, uint32_t px, uint32_t py, const char *str, uint32_t fg, uint32_t bg);

/* line / outline rect primitives */
void canvas_hline(canvas_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t color);
void canvas_vline(canvas_t *c, uint32_t x, uint32_t y, uint32_t h, uint32_t color);
void canvas_rect(canvas_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color);

/* present canvas to compositor (publishes accumulated dirty region, wakes compositor) */
void canvas_mark_dirty(canvas_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
void canvas_present(canvas_t *c);
void canvas_present_rect(canvas_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h);

#endif /* CANVAS_H */
