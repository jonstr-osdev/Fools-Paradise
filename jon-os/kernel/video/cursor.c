/*************************************************************************************//*
/
/ JON-STR 03-10-2026
/  - Hardware mouse cursor -- 4x4 red square
/  - Renders into a small transparent canvas overlay
/  - Compositor blits on top of all other canvases (z=100)
/
*//*************************************************************************************/

#include "video/cursor.h"
#include "video/canvas.h"
#include "video/compositor.h"
#include "video/color.h"
#include "drivers/mouse.h"

#define CURSOR_COLOR  COLOR_RGB(0xFF, 0x00, 0x00)  /* -- bright red */

static canvas_t *_cur_canvas;

static volatile bool     _cursor_dirty;
static volatile uint16_t _cursor_old_x;
static volatile uint16_t _cursor_old_y;
static volatile uint16_t _cursor_old_w;
static volatile uint16_t _cursor_old_h;
static volatile uint16_t _cursor_new_x;
static volatile uint16_t _cursor_new_y;


void cursor_init(canvas_t *canvas)
{
    _cur_canvas   = canvas;
    _cursor_dirty = false;
    if (canvas)
    {
        canvas_clear(canvas, CURSOR_COLOR);
    }
}

void cursor_update(void)
{
    if (!_cur_canvas)
    {
        return;
    }
    uint16_t nx = (uint16_t)mouse_get_x();
    uint16_t ny = (uint16_t)mouse_get_y();
    if (nx != _cursor_new_x || ny != _cursor_new_y)
    {
        if (!_cursor_dirty)
        {
            _cursor_old_x = _cur_canvas->x;
            _cursor_old_y = _cur_canvas->y;
            _cursor_old_w = _cur_canvas->w;
            _cursor_old_h = _cur_canvas->h;
        }
        _cursor_new_x = nx;
        _cursor_new_y = ny;
        _cursor_dirty = true;
        compositor_wake();
    }
}

bool cursor_consume_dirty(uint16_t *old_x, uint16_t *old_y,
                          uint16_t *old_w, uint16_t *old_h,
                          uint16_t *new_x, uint16_t *new_y)
{
    if (!_cursor_dirty)
    {
        return false;
    }
    *old_x = _cursor_old_x;
    *old_y = _cursor_old_y;
    *old_w = _cursor_old_w;
    *old_h = _cursor_old_h;
    *new_x = _cursor_new_x;
    *new_y = _cursor_new_y;
    _cursor_dirty = false;
    return true;
}
