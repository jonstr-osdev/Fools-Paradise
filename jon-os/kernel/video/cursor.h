/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - Hardware mouse cursor -- 4x4 red square
/  - Rendered directly to framebuffer, driven by PIT tick
/
*//*************************************************************************************/

#ifndef CURSOR_H
#define CURSOR_H

#include "video/canvas.h"

/* call once after compositor creates cursor canvas */
void cursor_init(canvas_t *canvas);

/* call from PIT handler -- repositions cursor canvas */
void cursor_update(void);

/* show or hide hardware cursor overlay (used by pointer-lock / FPS capture) */
void cursor_set_visible(bool visible);
bool cursor_is_visible(void);

/* consume cursor dirty state (returns old rect + new position, clears flag) */
bool cursor_consume_dirty(uint16_t *old_x, uint16_t *old_y,
                          uint16_t *old_w, uint16_t *old_h,
                          uint16_t *new_x, uint16_t *new_y);

#endif /* CURSOR_H */
