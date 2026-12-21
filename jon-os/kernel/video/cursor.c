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
#include "arch/asm.h"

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
        if (canvas->w >= 6 && canvas->h >= 6)
        {
            canvas_rect(canvas, 0, 0, canvas->w, canvas->h, COLOR_RGB(0xFF, 0xFF, 0xFF));
        }
    }
}

void cursor_update(void)
{
    if (!_cur_canvas || !_cur_canvas->visible)
    {
        return;
    }
    uint16_t nx = (uint16_t)mouse_get_x();
    uint16_t ny = (uint16_t)mouse_get_y();
    uint64_t flags = cpu_save_cli();
    bool changed = (nx != _cursor_new_x || ny != _cursor_new_y);
    if (changed)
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
    }
    cpu_restore_flags(flags);
    if (changed)
    {
        compositor_wake();
    }
}

void cursor_set_visible(bool visible)
{
    if (!_cur_canvas)
    {
        return;
    }

    uint64_t flags = cpu_save_cli();
    if (_cur_canvas->visible == visible)
    {
        cpu_restore_flags(flags);
        return;
    }

    uint16_t old_x = _cur_canvas->x;
    uint16_t old_y = _cur_canvas->y;
    uint16_t old_w = _cur_canvas->w;
    uint16_t old_h = _cur_canvas->h;

    _cur_canvas->visible = visible;
    if (visible)
    {
        uint16_t nx = (uint16_t)mouse_get_x();
        uint16_t ny = (uint16_t)mouse_get_y();
        _cursor_old_x = old_x;
        _cursor_old_y = old_y;
        _cursor_old_w = old_w;
        _cursor_old_h = old_h;
        _cursor_new_x = nx;
        _cursor_new_y = ny;
        _cursor_dirty = true;
    }
    else
    {
        _cursor_dirty = false;
    }
    cpu_restore_flags(flags);

    compositor_mark_dirty(old_x, old_y, old_w, old_h);
    if (visible)
    {
        compositor_mark_dirty((uint16_t)mouse_get_x(), (uint16_t)mouse_get_y(), old_w, old_h);
    }
    compositor_wake();
}

bool cursor_is_visible(void)
{
    return _cur_canvas ? _cur_canvas->visible : false;
}

bool cursor_consume_dirty(uint16_t *old_x, uint16_t *old_y,
                          uint16_t *old_w, uint16_t *old_h,
                          uint16_t *new_x, uint16_t *new_y)
{
    uint64_t flags = cpu_save_cli();
    if (!_cursor_dirty)
    {
        cpu_restore_flags(flags);
        return false;
    }
    *old_x = _cursor_old_x;
    *old_y = _cursor_old_y;
    *old_w = _cursor_old_w;
    *old_h = _cursor_old_h;
    *new_x = _cursor_new_x;
    *new_y = _cursor_new_y;
    _cursor_dirty = false;
    cpu_restore_flags(flags);
    return true;
}
