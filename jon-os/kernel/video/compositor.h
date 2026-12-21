#ifndef COMPOSITOR_H
#define COMPOSITOR_H

#include <stdint.h>
#include "video/canvas.h"

/* call once from kmain after con_init -- takes ownership of hw framebuffer */
void compositor_init(uint8_t *fb, uint16_t pitch, uint16_t width, uint16_t height);

/* register a canvas so the compositor knows about it */
void compositor_add(canvas_t *c);

/* remove a canvas from the compositor list */
void compositor_remove(canvas_t *c);

/* composite the current dirty screen region to the hw framebuffer */
void compositor_run(void);

/* synchronous flush -- composites immediately (use for canvas teardown) */
void compositor_flush(void);
void compositor_present_now(void);

/* force full repaint of all canvases on next run */
void compositor_invalidate_all(void);

/* mark a screen-space rectangle dirty (union into bounding box) */
void compositor_mark_dirty(uint16_t x, uint16_t y, uint16_t w, uint16_t h);

/* get the console canvas (z=0, full screen minus topbar) */
canvas_t *compositor_get_console(void);

/* get the cursor canvas (z=100, tiny overlay) */
canvas_t *compositor_get_cursor(void);

/* compositor task entry -- loop: blit + yield */
void compositor_entry(void);

/* wake compositor task (call when a canvas becomes dirty) */
void compositor_wake(void);

/* create a canvas and auto-register it with the compositor */
canvas_t *canvas_new(uint16_t x, uint16_t y, uint16_t w, uint16_t h, int16_t z);

/* deregister and destroy a canvas */
void canvas_free(canvas_t *c);

/* create the system canvases (console + cursor) */
void compositor_create_system_canvases(void);

/* single-pass SSE2 scaled blit directly to hardware VRAM (bypasses backbuf) */
void fb_blit_scaled_direct(uint32_t dx, uint32_t dy, const uint32_t *src,
                           uint32_t src_w, uint32_t src_h, uint32_t scale);

/* instrumentation -- cumulative counters */
uint64_t compositor_stat_runs(void);

#endif /* COMPOSITOR_H */
