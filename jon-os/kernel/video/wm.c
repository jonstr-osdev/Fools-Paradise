/*************************************************************************************//*
/
/ JON-STR 03-26-2026
/  - Window Manager -- core functions + event loop + bootstrap
/  - Dedicated WM task (ADR-U11)
/  - IPC-based window creation (ADR-U10)
/  - Cascade positioning (ADR-B06b)
/
*//*************************************************************************************/

#include "video/wm.h"
#include "video/win_api.h"
#include "video/canvas.h"
#include "video/compositor.h"
#include "video/console.h"
#include "video/cursor.h"
#include "video/color.h"
#include "task/task.h"
#include "event/event.h"
#include "drivers/input.h"
#include "drivers/keyboard.h"
#include "stdlib/stdlib.h"
#include "stdlib/stdio.h"
#include "stdlib/string.h"
#include "arch/asm.h"
#include "dbg.h"

static wm_state_t _wm;
static uint64_t focus_clock;
static bool cycling;
static heap_t    *_wm_heap;
static uint32_t   _last_popup_dismissed_tid;

#define BTN_SIZE        FONT_CELL_H
#define BTN_PAD         WM_CHROME_VPAD
#define MIN_BAR_W       (TITLE_BAR_H * 5)
#define TITLE_TEXT_PAD  WM_CHROME_HPAD
#define TITLE_TEXT_GAP  (WM_CHROME_HPAD + WM_CHROME_VPAD)

static void _wm_release_capture(void)
{
    if (!_wm.mouse_capture)
    {
        return;
    }
    _wm.mouse_capture = (0);
    input_mouse_set_captured(false);
    cursor_set_visible(true);
}

static bool _wm_capture_valid(void)
{
    window_t *cap = _wm.mouse_capture;
    if (!cap)
    {
        return false;
    }
    if (cap != _wm.focus || !(cap->flags & WF_VISIBLE) ||
        (cap->flags & (WF_MINIMIZED | WF_CLOSE_REQUESTED)))
    {
        _wm_release_capture();
        return false;
    }
    return true;
}

void wm_set_mouse_capture(window_t *win, int enabled)
{
    if (!enabled)
    {
        if (!win || _wm.mouse_capture == win)
        {
            _wm_release_capture();
        }
        return;
    }

    if (!win || win != _wm.focus || !(win->flags & WF_VISIBLE) ||
        (win->flags & (WF_MINIMIZED | WF_CLOSE_REQUESTED)))
    {
        return;
    }

    _wm.drag.active = 0;
    _wm.resize.active = 0;

    int32_t cx = (int32_t)win->x + (int32_t)win->w / 2;
    int32_t cy = (int32_t)win->y + (int32_t)win->h / 2;
    if (win->canvas)
    {
        cx = (int32_t)win->canvas->x + (int32_t)win->canvas->w / 2;
        cy = (int32_t)win->canvas->y + (int32_t)win->canvas->h / 2;
    }
    _wm.mouse_x = cx;
    _wm.mouse_y = cy;
    _wm.mouse_capture = win;
    input_mouse_set_captured(true);
    input_mouse_set_pos(cx, cy);
    cursor_set_visible(false);
}

int wm_get_mouse_capture(window_t *win)
{
    if (!win)
    {
        return _wm.mouse_capture != (0) ? 1 : 0;
    }
    return (_wm.mouse_capture == win) ? 1 : 0;
}

/* ---- cascade position tracking ---- */

static void _advance_cascade(void)
{
    _wm.cascade_x += CASCADE_X;
    _wm.cascade_y += CASCADE_Y;

    /* wrap at 75% of screen */
    if (_wm.cascade_x > (_wm.screen_w * 3) / 4)
    {
        _wm.cascade_x = CASCADE_X;
    }
    if (_wm.cascade_y > (_wm.screen_h * 3) / 4)
    {
        _wm.cascade_y = CASCADE_Y;
    }
}

/* ---- z-order: windows get z from 10..59, system canvases are higher ---- */

static int _window_is_topmost(window_t *win)
{
    return win && (win->flags & WF_ALWAYS_ON_TOP);
}

static int _window_is_modal(window_t *win)
{
    return win && (win->flags & WF_MODAL);
}

static int _window_is_minimized(window_t *win)
{
    return win && (win->flags & WF_MINIMIZED);
}

static int _window_is_fullscreen(window_t *win)
{
    return win && (win->flags & WF_FULLSCREEN);
}

static int _window_is_normal(window_t *win)
{
    return win && ((win->flags & WF_MODE_MASK) == 0);
}

static int _window_is_borderless(const window_t *win)
{
    return win && ((win->style & WS_BORDERLESS) != 0);
}

static int _window_is_popup(const window_t *win)
{
    return win && ((win->style & WS_POPUP) != 0);
}

/* band enum: 0=ordinary, 1=modal, 2=topmost, 3=popup, 4=fullscreen */
#define BAND_ORDINARY   0
#define BAND_MODAL      1
#define BAND_TOPMOST    2
#define BAND_POPUP      3
#define BAND_FULLSCREEN 4

static int _window_band(window_t *win)
{
    if (_window_is_fullscreen(win))
    {
        return BAND_FULLSCREEN;
    }
    if (_window_is_popup(win))
    {
        return BAND_POPUP;
    }
    if (_window_is_topmost(win))
    {
        return BAND_TOPMOST;
    }
    if (_window_is_modal(win))
    {
        return BAND_MODAL;
    }
    return BAND_ORDINARY;
}

static void _apply_window_z(window_t *win, int16_t new_z);

static int16_t _next_z_in_band(int band, window_t *raising)
{
    int16_t base;
    int16_t span = WM_BAND_SPAN;

    if (band == BAND_FULLSCREEN)
    {
        base = WM_FULLSCREEN_Z_BASE;
        span = WM_FULLSCREEN_SPAN;
    }
    else if (band == BAND_POPUP)
    {
        base = WM_POPUP_Z_BASE;
        span = WM_POPUP_BAND_SPAN;
    }
    else if (band == BAND_TOPMOST)
    {
        base = WM_TOPMOST_Z_BASE;
    }
    else if (band == BAND_MODAL)
    {
        base = WM_MODAL_Z_BASE;
    }
    else
    {
        base = WM_ORDINARY_Z_BASE;
    }

    int16_t max_z = base - WM_Z_STEP;
    for (window_t *w = _wm.window_list; w; w = w->next)
    {
        if (w != raising && _window_band(w) == band && w->z_order > max_z)
        {
            max_z = w->z_order;
        }
    }
    if (max_z + WM_Z_STEP < base + span)
    {
        return max_z + WM_Z_STEP;
    }

    /* Reclaim gaps from closed windows and repeated raises. Move bottom
     * first so an old rank never collides with a not-yet-moved window. */
    int old = base - WM_Z_STEP;
    int16_t next = base;
    for (;;)
    {
        window_t *low = (0);
        for (window_t *w = _wm.window_list; w; w = w->next)
        {
            if (w != raising && _window_band(w) == band && w->z_order > old &&
                (!low || w->z_order < low->z_order))
            {
                low = w;
            }
        }
        if (!low)
        {
            return next;
        }
        old = low->z_order;
        if (old != next)
        {
            _apply_window_z(low, next);
        }
        next += WM_Z_STEP;
    }
}

static void _apply_window_z(window_t *win, int16_t new_z)
{
    if (!win)
    {
        return;
    }

    win->z_order = new_z;

    if (win->canvas)
    {
        win->canvas->z = new_z;
        compositor_remove(win->canvas);
        compositor_add(win->canvas);
        compositor_mark_dirty(win->canvas->x, win->canvas->y,
                              win->canvas->w, win->canvas->h);
    }

    if (win->deco)
    {
        win->deco->z = new_z + 1;
        compositor_remove(win->deco);
        compositor_add(win->deco);
        compositor_mark_dirty(win->deco->x, win->deco->y,
                              win->deco->w, win->deco->h);
    }
}

static void _raise_window_in_band(window_t *win)
{
    if (!win)
    {
        return;
    }

    _apply_window_z(win, _next_z_in_band(_window_band(win), win));
}

static int _button_count(window_t *win)
{
    int count = 0;

    if (win->flags & WF_CAN_CLOSE)
    {
        count++;
    }
    if (win->flags & WF_CAN_MAXIMIZE)
    {
        count++;
    }
    if (win->flags & WF_CAN_MINIMIZE)
    {
        count++;
    }

    return count;
}

static int32_t _button_x(window_t *win, uint16_t capability)
{
    int index = -1;

    if (capability == WF_CAN_CLOSE)
    {
        if (win->flags & WF_CAN_CLOSE)
        {
            index = 0;
        }
    }
    else if (capability == WF_CAN_MAXIMIZE)
    {
        if (win->flags & WF_CAN_MAXIMIZE)
        {
            index = ((win->flags & WF_CAN_CLOSE) != 0) ? 1 : 0;
        }
    }
    else if (capability == WF_CAN_MINIMIZE)
    {
        if (win->flags & WF_CAN_MINIMIZE)
        {
            index = 0;
            if (win->flags & WF_CAN_CLOSE)
            {
                index++;
            }
            if (win->flags & WF_CAN_MAXIMIZE)
            {
                index++;
            }
        }
    }

    if (index < 0)
    {
        return -1;
    }

    return (int32_t)win->w - BTN_PAD - BTN_SIZE - (index * (BTN_SIZE + BTN_PAD));
}

static uint16_t _control_cluster_px(window_t *win)
{
    int count = _button_count(win);

    if (count <= 0)
    {
        return 0;
    }

    return (uint16_t)(count * BTN_SIZE + (count - 1) * BTN_PAD);
}

static uint16_t _title_px(window_t *win)
{
    uint16_t title_px = 0;

    for (uint32_t i = 0; win->title[i]; i++)
    {
        title_px += FONT_CELL_W;
    }

    return title_px;
}

static uint16_t _compute_minimized_width(window_t *win)
{
    uint32_t bar_w = TITLE_TEXT_PAD + _title_px(win);
    uint16_t controls_px = _control_cluster_px(win);

    if (controls_px)
    {
        bar_w += TITLE_TEXT_GAP + controls_px;
    }

    bar_w += BTN_PAD;

    if (bar_w < MIN_BAR_W)
    {
        bar_w = MIN_BAR_W;
    }
    if (bar_w > _wm.screen_w)
    {
        bar_w = _wm.screen_w;
    }

    return (uint16_t)bar_w;
}

static uint16_t _client_h_for_live(window_t *win, uint16_t frame_h)
{
    if (_window_is_fullscreen(win) || _window_is_borderless(win))
    {
        return frame_h;
    }

    return (frame_h > TITLE_BAR_H) ? (frame_h - TITLE_BAR_H) : 1;
}

static bool _window_canvas_envelope(window_t *win, uint16_t *rx, uint16_t *ry,
                                    uint16_t *rw, uint16_t *rh)
{
    bool has = false;
    uint32_t x1 = 0, y1 = 0, x2 = 0, y2 = 0;

    if (win->deco && win->deco->visible)
    {
        x1 = win->deco->x;
        y1 = win->deco->y;
        x2 = x1 + win->deco->w;
        y2 = y1 + win->deco->h;
        has = true;
    }

    if (win->canvas && win->canvas->visible)
    {
        uint32_t cx1 = win->canvas->x;
        uint32_t cy1 = win->canvas->y;
        uint32_t cx2 = cx1 + win->canvas->w;
        uint32_t cy2 = cy1 + win->canvas->h;

        if (!has)
        {
            x1 = cx1;
            y1 = cy1;
            x2 = cx2;
            y2 = cy2;
            has = true;
        }
        else
        {
            if (cx1 < x1)
            {
                x1 = cx1;
            }
            if (cy1 < y1)
            {
                y1 = cy1;
            }
            if (cx2 > x2)
            {
                x2 = cx2;
            }
            if (cy2 > y2)
            {
                y2 = cy2;
            }
        }
    }

    if (!has)
    {
        return false;
    }

    *rx = (uint16_t)x1;
    *ry = (uint16_t)y1;
    *rw = (uint16_t)(x2 - x1);
    *rh = (uint16_t)(y2 - y1);
    return true;
}

static void _sync_window_canvases_ex(window_t *win, bool redraw_deco)
{
    if (!win)
    {
        return;
    }

    /* capture old screen envelope before updating positions */
    uint16_t old_x = 0, old_y = 0, old_w = 0, old_h = 0;
    bool had_old = _window_canvas_envelope(win, &old_x, &old_y, &old_w, &old_h);

    if (!(win->flags & WF_VISIBLE))
    {
        if (win->canvas)
        {
            win->canvas->visible = false;
        }
        if (win->deco)
        {
            win->deco->visible = false;
        }
        if (had_old)
        {
            compositor_mark_dirty(old_x, old_y, old_w, old_h);
        }
        compositor_wake();
        return;
    }

    if (win->canvas)
    {
        if (_window_is_minimized(win))
        {
            win->canvas->visible = false;
        }
        else
        {
            uint16_t client_h = _client_h_for_live(win, win->h);
            bool no_deco = (_window_is_fullscreen(win) || _window_is_borderless(win));

            win->canvas->visible = true;
            win->canvas->x = win->x;
            win->canvas->y = no_deco ? win->y : (win->y + TITLE_BAR_H);

            if (win->canvas->w != win->w || win->canvas->h != client_h)
            {
                canvas_resize(win->canvas, win->w, client_h);
            }
        }
    }

    if (win->deco)
    {
        bool no_deco = (_window_is_fullscreen(win) || _window_is_borderless(win));
        win->deco->visible = !no_deco;
        win->deco->x = win->x;
        win->deco->y = win->y;

        if (!no_deco)
        {
            if (win->deco->w != win->w || win->deco->h != TITLE_BAR_H)
            {
                canvas_resize(win->deco, win->w, TITLE_BAR_H);
                redraw_deco = true;
            }

            if (redraw_deco)
            {
                wm_render_decorations(win);
            }
        }
    }

    /* mark old + new envelopes dirty */
    if (had_old)
    {
        compositor_mark_dirty(old_x, old_y, old_w, old_h);
    }
    uint16_t new_x = 0, new_y = 0, new_w = 0, new_h = 0;
    if (_window_canvas_envelope(win, &new_x, &new_y, &new_w, &new_h))
    {
        compositor_mark_dirty(new_x, new_y, new_w, new_h);
    }
    compositor_wake();
}

static void _sync_window_canvases(window_t *win)
{
    _sync_window_canvases_ex(win, true);
}

static void _set_live_geometry(window_t *win, uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    if (!win)
    {
        return;
    }

    win->x = x;
    win->y = y;
    win->w = w;
    win->h = h;

    _sync_window_canvases(win);
}

/* ==================================================================== */
/*  wm_render_decorations (W-009)                                       */
/* ==================================================================== */

void wm_render_decorations(window_t *win)
{
    if (!win || !win->deco || !win->deco->visible)
    {
        return;
    }

    canvas_t *d = win->deco;
    int focused = (win->flags & WF_FOCUSED) != 0;

    uint32_t bar_bg    = focused ? 0x000000AA : 0x00555555;
    uint32_t text_fg   = focused ? 0x00FFFFFF : 0x00CCCCCC;
    uint32_t border_fg = focused ? 0x00666699 : 0x00444444;

    /* fill title bar background */
    canvas_fill_rect(d, 0, 0, d->w, TITLE_BAR_H, bar_bg);

    /* render title text using the active scaled font metrics */
    uint32_t text_y = WM_CHROME_VPAD;
    uint32_t text_x = TITLE_TEXT_PAD;
    uint32_t text_limit = d->w - BTN_PAD;
    uint16_t controls_px = _control_cluster_px(win);

    if (controls_px && text_limit > controls_px + TITLE_TEXT_GAP)
    {
        text_limit -= controls_px + TITLE_TEXT_GAP;
    }

    for (uint32_t i = 0; win->title[i]; i++)
    {
        if (text_x + FONT_CELL_W > text_limit)
        {
            break;
        }

        canvas_glyph_px(d, text_x, text_y, (uint8_t)win->title[i], text_fg, bar_bg);
        text_x += FONT_CELL_W;
    }

    uint32_t btn_y = (TITLE_BAR_H - BTN_SIZE) / 2;
    uint32_t btn_glyph_x = (BTN_SIZE > FONT_CELL_W)
                         ? (uint32_t)((BTN_SIZE - FONT_CELL_W) / 2)
                         : 0;
    uint32_t btn_glyph_y = btn_y + ((BTN_SIZE > FONT_CELL_H)
                         ? (uint32_t)((BTN_SIZE - FONT_CELL_H) / 2)
                         : 0);

    int32_t close_x = _button_x(win, WF_CAN_CLOSE);
    if (close_x >= 0)
    {
        canvas_fill_rect(d, (uint32_t)close_x, btn_y, BTN_SIZE, BTN_SIZE, 0x00CC0000);
        canvas_glyph_px(d, (uint32_t)close_x + btn_glyph_x, btn_glyph_y, 'X', 0x00FFFFFF, 0x00CC0000);
    }

    int32_t max_x = _button_x(win, WF_CAN_MAXIMIZE);
    if (max_x >= 0)
    {
        uint32_t max_bg = 0x00888888;

        canvas_fill_rect(d, (uint32_t)max_x, btn_y, BTN_SIZE, BTN_SIZE, max_bg);
        if (win->flags & WF_MAXIMIZED)
        {
            canvas_glyph_px(d, (uint32_t)max_x + btn_glyph_x, btn_glyph_y, 'r', 0x00FFFFFF, max_bg);
        }
        else
        {
            canvas_glyph_px(d, (uint32_t)max_x + btn_glyph_x, btn_glyph_y, '#', 0x00FFFFFF, max_bg);
        }
    }

    int32_t min_x = _button_x(win, WF_CAN_MINIMIZE);
    if (min_x >= 0)
    {
        uint32_t min_bg = 0x00666666;
        uint8_t glyph = _window_is_minimized(win) ? 'r' : '_';

        canvas_fill_rect(d, (uint32_t)min_x, btn_y, BTN_SIZE, BTN_SIZE, min_bg);
        canvas_glyph_px(d, (uint32_t)min_x + btn_glyph_x, btn_glyph_y, glyph, 0x00FFFFFF, min_bg);
    }

    /* 1px border around the title bar frame; client edges are stamped by compositor */
    uint32_t fw = d->w;
    uint32_t fh = d->h;
    canvas_fill_rect(d, 0, 0, fw, 1, border_fg);             /* top    */
    canvas_fill_rect(d, 0, 0, 1, fh, border_fg);             /* left   */
    canvas_fill_rect(d, fw - 1, 0, 1, fh, border_fg);        /* right  */
    if (_window_is_minimized(win))
    {
        canvas_fill_rect(d, 0, fh - 1, fw, 1, border_fg);    /* bottom */
    }

    canvas_present(d);

    if (win->canvas && win->canvas->visible &&
        !_window_is_fullscreen(win) && !_window_is_minimized(win))
    {
        uint16_t cx = win->canvas->x;
        uint16_t cy = win->canvas->y;
        uint16_t cw = win->canvas->w;
        uint16_t ch = win->canvas->h;
        if (cw > 0 && ch > 0)
        {
            compositor_mark_dirty(cx, cy, 1, ch);
            if (cw > 1)
            {
                compositor_mark_dirty((uint16_t)(cx + cw - 1), cy, 1, ch);
            }
            compositor_mark_dirty(cx, (uint16_t)(cy + ch - 1), cw, 1);
        }
    }
}

bool wm_get_client_border(const canvas_t *c, uint32_t *out_color, bool *out_top)
{
    if (!c)
    {
        return false;
    }
    for (window_t *w = _wm.window_list; w; w = w->next)
    {
        if (w->canvas == c)
        {
            if (!(w->flags & WF_VISIBLE) ||
                _window_is_fullscreen(w) ||
                _window_is_minimized(w) ||
                (w->style & WS_NO_BORDER))
            {
                return false;
            }
            if (out_color)
            {
                *out_color = (w->flags & WF_FOCUSED) ? 0x00666699 : 0x00444444;
            }
            if (out_top)
            {
                *out_top = _window_is_borderless(w) != 0;
            }
            return true;
        }
    }
    return false;
}

void wm_set_border(window_t *win, int enabled)
{
    if (!win)
    {
        return;
    }

    if (enabled)
    {
        win->style &= (uint16_t)~WS_NO_BORDER;
    }
    else
    {
        win->style |= WS_NO_BORDER;
    }

    if (win->canvas && win->canvas->visible)
    {
        compositor_mark_dirty(win->canvas->x, win->canvas->y,
                              win->canvas->w, win->canvas->h);
        compositor_wake();
    }
}

uint32_t wm_last_dismissed_tid(void)
{
    return _last_popup_dismissed_tid;
}

/* ==================================================================== */
/*  wm_init                                                             */
/* ==================================================================== */

void wm_init(uint16_t screen_w, uint16_t screen_h)
{
    memset(&_wm, 0, sizeof(_wm));
    _wm.next_id   = 1;
    _wm.screen_w  = screen_w;
    _wm.screen_h  = screen_h;
    _wm.cascade_x = CASCADE_X;
    _wm.cascade_y = CASCADE_Y + TITLE_BAR_H;
}

/* ==================================================================== */
/*  wm_create                                                    */
/* ==================================================================== */

window_t *wm_create(uint32_t owner_task_id, uint16_t w, uint16_t h)
{
    if (_wm.window_count >= WM_BAND_SPAN / WM_Z_STEP) { return (0); }
    /* h is client-area height; convert to full frame including title bar */
    h += TITLE_BAR_H;

    if (w < WIN_MIN_W)
    {
        w = WIN_MIN_W;
    }
    if (h < WIN_MIN_H)
    {
        h = WIN_MIN_H;
    }

    window_t *win = (window_t *)malloc(sizeof(window_t));
    if (!win)
    {
        return (0);
    }
    memset(win, 0, sizeof(window_t));

    win->id             = _wm.next_id++;
    win->x              = _wm.cascade_x;
    win->y              = _wm.cascade_y;
    win->w              = w;
    win->h              = h;
    win->min_w          = WIN_MIN_W;
    win->min_h          = WIN_MIN_H;
    win->normal_x       = win->x;
    win->normal_y       = win->y;
    win->normal_w       = win->w;
    win->normal_h       = win->h;
    win->owner_task_id  = owner_task_id;
    win->flags          = WF_VISIBLE | WF_CAN_CLOSE | WF_CAN_MINIMIZE |
                          WF_CAN_MAXIMIZE | WF_RESIZABLE | WF_DRAGGABLE |
                          WF_CAN_PIN_TOPMOST;
    strncpy(win->title, "Window", 31);

    /* canvas covers the client area (below title bar) */
    uint16_t client_h = (h > TITLE_BAR_H) ? (h - TITLE_BAR_H) : 1;
    int16_t z = _next_z_in_band(BAND_ORDINARY, (0));
    win->z_order = z;
    canvas_t *cvs = canvas_create(win->x, win->y + TITLE_BAR_H, w, client_h, z);
    if (!cvs)
    {
        free(win);
        return (0);
    }
    compositor_add(cvs);
    win->canvas = cvs;

    /* opaque decoration canvas covers the title bar at z+1 */
    canvas_t *deco = canvas_create(win->x, win->y, w, TITLE_BAR_H, z + 1);
    if (!deco)
    {
        compositor_remove(cvs);
        canvas_destroy(cvs);
        free(win);
        return (0);
    }
    deco->transparent = false;
    compositor_add(deco);
    win->deco = deco;

    /* set title from owning task name, append window id */
    task_t *owner = task_find(owner_task_id);
    if (owner)
    {
        strncpy(win->title, owner->name, 31);
    }
    {
        char tmp[32];
        snprintf(tmp, sizeof(tmp), "%s Id = %u", win->title, win->id);
        strncpy(win->title, tmp, 31);
        win->title[31] = '\0';
    }

    wm_render_decorations(win);

    /* prepend to window list */
    win->next          = _wm.window_list;
    _wm.window_list    = win;
    _wm.window_count++;

    _advance_cascade();

    dbg_serial("WM:CREATE id=");
    dbg_hex32(win->id);
    dbg_serial(" owner=");
    dbg_hex32(owner_task_id);
    dbg_serial("\r\n");

    return win;
}

/* ==================================================================== */
/*  wm_create_open -- configurable window / borderless / popup           */
/* ==================================================================== */

window_t *wm_create_open(uint32_t owner_task_id, uint16_t x, uint16_t y,
                         uint16_t w, uint16_t h, uint16_t style)
{
    if (_wm.window_count >= WM_BAND_SPAN / WM_Z_STEP)
    {
        return (0);
    }

    bool borderless = (style & WS_BORDERLESS) != 0;
    bool topmost    = (style & WS_TOPMOST) != 0;
    bool use_cascade = (x == WM_POS_CASCADE || y == WM_POS_CASCADE);

    uint16_t full_h = borderless ? h : (uint16_t)(h + TITLE_BAR_H);
    uint16_t min_w  = borderless ? 16 : WIN_MIN_W;
    uint16_t min_h  = borderless ? 16 : WIN_MIN_H;

    if (w < min_w)
    {
        w = min_w;
    }
    if (full_h < min_h)
    {
        full_h = min_h;
    }

    window_t *win = (window_t *)calloc(1, sizeof(window_t));
    if (!win)
    {
        return (0);
    }

    uint16_t wx;
    uint16_t wy;
    if (use_cascade)
    {
        wx = _wm.cascade_x;
        wy = _wm.cascade_y;
    }
    else
    {
        wx = x;
        wy = y;
    }

    if (w >= _wm.screen_w)
    {
        wx = 0;
    }
    else if ((uint32_t)wx + w > _wm.screen_w)
    {
        wx = (uint16_t)(_wm.screen_w - w);
    }

    if (wy < (uint16_t)FONT_CELL_H)
    {
        wy = (uint16_t)FONT_CELL_H;
    }
    if ((uint32_t)wy + full_h > _wm.screen_h)
    {
        if ((uint32_t)full_h + FONT_CELL_H <= _wm.screen_h)
        {
            wy = (uint16_t)(_wm.screen_h - full_h);
        }
        else
        {
            wy = (uint16_t)FONT_CELL_H;
        }
    }

    win->id            = _wm.next_id++;
    win->x             = wx;
    win->y             = wy;
    win->w             = w;
    win->h             = full_h;
    win->min_w         = min_w;
    win->min_h         = min_h;
    win->normal_x      = win->x;
    win->normal_y      = win->y;
    win->normal_w      = win->w;
    win->normal_h      = win->h;
    win->owner_task_id = owner_task_id;
    win->style         = style;

    if (borderless)
    {
        win->flags = WF_VISIBLE | WF_CAN_CLOSE;
        if (topmost)
        {
            win->flags |= WF_ALWAYS_ON_TOP | WF_CAN_PIN_TOPMOST;
        }
    }
    else
    {
        win->flags = WF_VISIBLE | WF_CAN_CLOSE | WF_CAN_MINIMIZE |
                     WF_CAN_MAXIMIZE | WF_RESIZABLE | WF_DRAGGABLE |
                     WF_CAN_PIN_TOPMOST;
        if (topmost)
        {
            win->flags |= WF_ALWAYS_ON_TOP;
        }
    }

    strncpy(win->title, "Window", 31);
    task_t *owner = task_find(owner_task_id);
    if (owner)
    {
        strncpy(win->title, owner->name, 31);
        win->title[31] = '\0';
    }

    uint16_t client_h = borderless ? full_h : ((full_h > TITLE_BAR_H) ? (uint16_t)(full_h - TITLE_BAR_H) : 1);
    uint16_t client_y = borderless ? win->y : (uint16_t)(win->y + TITLE_BAR_H);
    int16_t z = _next_z_in_band(_window_band(win), (0));
    win->z_order = z;

    canvas_t *cvs = canvas_create(win->x, client_y, w, client_h, z);
    if (!cvs)
    {
        free(win);
        return (0);
    }
    compositor_add(cvs);
    win->canvas = cvs;

    if (!borderless)
    {
        canvas_t *deco = canvas_create(win->x, win->y, w, TITLE_BAR_H, z + 1);
        if (!deco)
        {
            compositor_remove(cvs);
            canvas_destroy(cvs);
            free(win);
            return (0);
        }
        deco->transparent = false;
        compositor_add(deco);
        win->deco = deco;
        wm_render_decorations(win);
    }

    win->next       = _wm.window_list;
    _wm.window_list = win;
    _wm.window_count++;

    if (use_cascade && !borderless && !_window_is_popup(win))
    {
        _advance_cascade();
    }

    compositor_mark_dirty(win->x, win->y, win->w, win->h);
    compositor_wake();

    dbg_serial("WM:OPEN id=");
    dbg_hex32(win->id);
    dbg_serial(" owner=");
    dbg_hex32(owner_task_id);
    dbg_serial(" style=");
    dbg_hex32(style);
    dbg_serial("\r\n");

    return win;
}

/* ==================================================================== */
/*  wm_create_modal                                                      */
/* ==================================================================== */

window_t *wm_create_modal(uint32_t owner_task_id, uint16_t w, uint16_t h,
                           const char *title)
{
    if (_wm.window_count >= WM_BAND_SPAN / WM_Z_STEP) { return (0); }
    h += TITLE_BAR_H;

    if (w < WIN_MIN_W)
    {
        w = WIN_MIN_W;
    }
    if (h < WIN_MIN_H)
    {
        h = WIN_MIN_H;
    }

    window_t *win = (window_t *)calloc(1, sizeof(window_t));
    if (!win)
    {
        return (0);
    }

    win->id   = _wm.next_id++;
    win->w    = w;
    win->h    = h;
    win->min_w = w;
    win->min_h = h;
    win->owner_task_id = owner_task_id;
    win->modal_result = 0;
    win->modal_done   = 0;

    /* center on screen */
    win->x = (_wm.screen_w > w) ? (_wm.screen_w - w) / 2 : 0;
    win->y = (_wm.screen_h > h) ? (_wm.screen_h - h) / 2 : 0;

    /* save normal geometry */
    win->normal_x = win->x;
    win->normal_y = win->y;
    win->normal_w = win->w;
    win->normal_h = win->h;

    /* modal flags: visible, closable, draggable -- no resize/min/max/pin */
    win->flags = WF_MODAL | WF_VISIBLE | WF_CAN_CLOSE | WF_DRAGGABLE;

    if (title)
    {
        strncpy(win->title, title, 31);
        win->title[31] = '\0';
    }
    else
    {
        strncpy(win->title, "Dialog", 31);
    }

    /* canvas covers the client area (below title bar) */
    uint16_t client_h = (h > TITLE_BAR_H) ? (h - TITLE_BAR_H) : 1;
    int16_t z = _next_z_in_band(BAND_MODAL, (0));
    win->z_order = z;
    canvas_t *cvs = canvas_create(win->x, win->y + TITLE_BAR_H, w, client_h, z);
    if (!cvs)
    {
        free(win);
        return (0);
    }
    compositor_add(cvs);
    win->canvas = cvs;

    /* decoration canvas (title bar), z+1 so it renders above the client area */
    canvas_t *deco = canvas_create(win->x, win->y, w, TITLE_BAR_H, z + 1);
    if (!deco)
    {
        compositor_remove(cvs);
        canvas_destroy(cvs);
        free(win);
        return (0);
    }
    deco->transparent = false;
    compositor_add(deco);
    win->deco = deco;

    wm_render_decorations(win);

    /* prepend to window list */
    win->next       = _wm.window_list;
    _wm.window_list = win;
    _wm.window_count++;

    /* auto-focus the modal */
    wm_focus(win);

    dbg_serial("WM:CREATE_MODAL id=");
    dbg_hex32(win->id);
    dbg_serial(" owner=");
    dbg_hex32(owner_task_id);
    dbg_serial("\r\n");

    return win;
}

/* ==================================================================== */
/*  wm_destroy                                                   */
/* ==================================================================== */

/* Find highest-z visible window matching optional owner and debug-state filter. */
static window_t *_wm_find_top_visible(window_t *exclude, uint32_t owner_filter,
                                      bool skip_dbg_stopped)
{
    window_t *best = (0);
    int16_t best_z = -32768;

    for (window_t *w = _wm.window_list; w; w = w->next)
    {
        if (w == exclude || !(w->flags & WF_VISIBLE) || _window_is_minimized(w) || w->z_order <= best_z)
        {
            continue;
        }
        if (owner_filter != 0 && w->owner_task_id != owner_filter)
        {
            continue;
        }
        if (skip_dbg_stopped)
        {
            task_t *owner = task_find(w->owner_task_id);
            if (owner && owner->state == TASK_DEBUG_STOPPED)
            {
                continue;
            }
        }
        best = w;
        best_z = w->z_order;
    }
    return best;
}

/* Transfer focus when closing/destroying the focused window, returning modal
 * focus to its owner's window rather than a debug-stopped topmost child window. */
static void _wm_transfer_focus_on_close(window_t *closing)
{
    window_t *best = (0);

    if (closing && (closing->flags & WF_MODAL) && closing->owner_task_id != 0)
    {
        best = _wm_find_top_visible(closing, closing->owner_task_id, true);
    }
    if (!best)
    {
        best = _wm_find_top_visible(closing, 0, true);
    }
    if (!best)
    {
        best = _wm_find_top_visible(closing, 0, false);
    }

    if (best)
    {
        wm_focus(best);
        return;
    }

    /* No windows left -- return keyboard focus to Fool (task 1). */
    task_t *fool = task_find(1);
    if (fool)
    {
        keyboard_flush_state();
        event_set_focused(fool);
        task_wake(fool);
    }
}

void wm_destroy(window_t *win)
{
    if (!win)
    {
        return;
    }

    dbg_serial("WM:DESTROY id=");
    dbg_hex32(win->id);
    dbg_serial("\r\n");

    if (win->canvas)
    {
        compositor_remove(win->canvas);
        heap_free(_wm_heap, win->canvas->buf);
        if (win->canvas->back_buf)
        {
            heap_free(_wm_heap, win->canvas->back_buf);
        }
        heap_free(_wm_heap, win->canvas);
        win->canvas = (0);
    }

    if (win->deco)
    {
        compositor_remove(win->deco);
        heap_free(_wm_heap, win->deco->buf);
        if (win->deco->back_buf)
        {
            heap_free(_wm_heap, win->deco->back_buf);
        }
        heap_free(_wm_heap, win->deco);
        win->deco = (0);
    }

    /* clear owner task's primary window if it points to this window */
    {
        task_t *owner = task_find(win->owner_task_id);
        if (owner && owner->window == win)
        {
            owner->window = (0);
            task_emit_fn dft = task_default_sink(owner);
            if (owner->sink[TASK_CHAN_OUT].emit == win_sink_emit)
            {
                owner->sink[TASK_CHAN_OUT].emit = dft;
            }
            if (owner->sink[TASK_CHAN_ERR].emit == win_sink_emit)
            {
                owner->sink[TASK_CHAN_ERR].emit = dft;
            }
        }
    }

    /* unlink from window list */
    if (_wm.window_list == win)
    {
        _wm.window_list = win->next;
    }
    else
    {
        window_t *prev = _wm.window_list;
        while (prev && prev->next != win)
        {
            prev = prev->next;
        }
        if (prev)
        {
            prev->next = win->next;
        }
    }

    if (_wm.drag.target == win)
    {
        _wm.drag.active = 0;
        _wm.drag.target = (0);
    }
    if (_wm.resize.target == win)
    {
        _wm.resize.active = 0;
        _wm.resize.target = (0);
        _wm.resize.edge   = 0;
    }

    if (_wm.mouse_capture == win)
    {
        _wm_release_capture();
    }

    if (_wm.focus == win)
    {
        _wm.focus = (0);
        _wm_transfer_focus_on_close(win);
    }

    _wm.window_count--;

    compositor_mark_dirty(win->x, win->y, win->w, win->h);
    heap_free(_wm_heap, win);
    compositor_wake();
}

/* ==================================================================== */
/*  wm_destroy_for_task                                         */
/* ==================================================================== */

void wm_destroy_for_task(uint32_t task_id)
{
    window_t *w = _wm.window_list;
    while (w)
    {
        window_t *next = w->next;
        if (w->owner_task_id == task_id)
        {
            wm_destroy(w);
        }
        w = next;
    }
}

void wm_destroy_for_task_except(uint32_t task_id, window_t *keep)
{
    window_t *w = _wm.window_list;

    while (w)
    {
        window_t *next = w->next;

        if (w->owner_task_id == task_id && w != keep)
        {
            wm_destroy(w);
        }

        w = next;
    }
}

/* ==================================================================== */
/*  wm_move                                                      */
/* ==================================================================== */

void wm_move(window_t *win, uint16_t x, uint16_t y)
{
    if (!win || (win->x == x && win->y == y))
    {
        return;
    }
    win->x = x;
    win->y = y;

    if (_window_is_normal(win) || _window_is_minimized(win))
    {
        win->normal_x = x;
        win->normal_y = y;
    }

    _sync_window_canvases_ex(win, false);
}

/* ==================================================================== */
/*  wm_resize                                                    */
/* ==================================================================== */

void wm_resize(window_t *win, uint16_t w, uint16_t h)
{
    if (!win)
    {
        return;
    }

    /* h is client-area height; convert to full frame including title bar */
    if (!_window_is_borderless(win))
    {
        h += TITLE_BAR_H;
    }

    if (w < win->min_w)
    {
        w = win->min_w;
    }
    if (h < win->min_h)
    {
        h = win->min_h;
    }
    if (_window_is_minimized(win))
    {
        uint16_t client_h = (h > TITLE_BAR_H) ? (h - TITLE_BAR_H) : 1;

        win->normal_w = w;
        win->normal_h = h;

        if (win->canvas)
        {
            canvas_resize(win->canvas, w, client_h);
        }

        compositor_mark_dirty(win->x, win->y, win->w, win->h);
        compositor_wake();
        return;
    }

    win->w = w;
    win->h = h;

    if (_window_is_normal(win))
    {
        win->normal_w = w;
        win->normal_h = h;
    }

    _sync_window_canvases(win);
}

/* ==================================================================== */
/*  wm_focus                                                     */
/* ==================================================================== */

void wm_focus(window_t *win)
{
    if (!win || !(win->flags & WF_VISIBLE) || (win->flags & WF_CLOSE_REQUESTED))
    {
        return;
    }
    if (_window_is_minimized(win)) { wm_restore(win); }
    /* unfocus previous, re-render its decorations */
    window_t *old = _wm.focus;
    if (_wm.mouse_capture && _wm.mouse_capture != win)
    {
        _wm_release_capture();
    }
    if (old && old != win)
    {
        old->flags &= ~WF_FOCUSED;
        wm_render_decorations(old);
    }

    win->flags |= WF_FOCUSED;
    _wm.focus = win;
    win->focus_rank = ++focus_clock;
    cycling = false;

    _raise_window_in_band(win);
    dbg_printf("WM:FOCUS id=%u previous=%u band=%d z=%d\r\n",
               win->id, old ? old->id : 0, _window_band(win), (int)win->z_order);

    wm_render_decorations(win);

    /* route keyboard events to the focused window's owning task */
    task_t *owner = task_find(win->owner_task_id);
    if (owner)
    {
        event_set_focused(owner);
    }

    /* clear stuck modifier state -- break codes may have been lost
     * while host window lacked focus (Sticky Keys, Alt-Tab, etc.) */
    keyboard_flush_state();

    compositor_wake();
}

/* ==================================================================== */
/*  wm_get_focused                                                      */
/* ==================================================================== */

window_t *wm_get_focused(void)
{
    return _wm.focus;
}

/* ==================================================================== */
/*  wm_maximize_toggle (W-013)                                          */
/* ==================================================================== */

void wm_maximize_toggle(window_t *win)
{
    if (!win)
    {
        return;
    }

    if (!(win->flags & WF_CAN_MAXIMIZE) && !(win->flags & WF_MAXIMIZED))
    {
        return;
    }

    if (win->flags & WF_MAXIMIZED)
    {
        wm_restore(win);
    }
    else
    {
        if (win->flags & WF_FULLSCREEN)
        {
            return;
        }

        win->flags &= ~WF_MODE_MASK;
        win->flags |= WF_MAXIMIZED;
        _set_live_geometry(win, 0, FONT_CELL_H, _wm.screen_w, _wm.screen_h - FONT_CELL_H);
    }
}

void wm_restore(window_t *win)
{
    if (!win)
    {
        return;
    }

    uint16_t prior = _window_is_minimized(win) ? win->pre_minimize_mode : 0;
    bool was_fs = _window_is_fullscreen(win) != 0;
    win->pre_minimize_mode = 0;
    win->flags &= ~WF_MODE_MASK;
    if (prior == WF_MAXIMIZED)
    {
        wm_maximize_toggle(win);
        return;
    }
    if (prior == WF_FULLSCREEN)
    {
        wm_fullscreen(win);
        return;
    }
    if (was_fs)
    {
        _raise_window_in_band(win);
    }
    _set_live_geometry(win, win->normal_x, win->normal_y, win->normal_w, win->normal_h);
}

void wm_minimize(window_t *win)
{
    uint16_t bar_w;
    uint16_t live_x;
    uint16_t live_y;

    if (!win)
    {
        return;
    }

    if (_window_is_minimized(win))
    {
        return;
    }

    bar_w = _compute_minimized_width(win);
    live_x = win->x;
    live_y = win->y;

    if (bar_w >= _wm.screen_w)
    {
        live_x = 0;
    }
    else if (live_x + bar_w > _wm.screen_w)
    {
        live_x = _wm.screen_w - bar_w;
    }

    if (live_y + TITLE_BAR_H > _wm.screen_h)
    {
        live_y = (_wm.screen_h > TITLE_BAR_H) ? (_wm.screen_h - TITLE_BAR_H) : 0;
    }

    win->pre_minimize_mode = win->flags & WF_MODE_MASK;
    win->flags &= ~WF_MODE_MASK;
    win->flags |= WF_MINIMIZED;
    _set_live_geometry(win, live_x, live_y, bar_w, TITLE_BAR_H);
    if (_wm.mouse_capture == win)
    {
        _wm_release_capture();
    }
    if (win == _wm.focus)
    {
        win->flags &= ~WF_FOCUSED;
        wm_render_decorations(win);
        _wm.focus = (0);
        _wm_transfer_focus_on_close(win);
    }
}

void wm_fullscreen(window_t *win)
{
    if (!win)
    {
        return;
    }

    if (win->flags & WF_FULLSCREEN)
    {
        wm_restore(win);
        return;
    }

    win->flags &= ~WF_MODE_MASK;
    win->flags |= WF_FULLSCREEN;
    _raise_window_in_band(win);
    _set_live_geometry(win, 0, 0, _wm.screen_w, _wm.screen_h);
}

void wm_set_always_on_top(window_t *win, int enabled)
{
    if (!win)
    {
        return;
    }

    if (enabled)
    {
        if (!(win->flags & WF_CAN_PIN_TOPMOST))
        {
            return;
        }

        win->flags |= WF_ALWAYS_ON_TOP;
    }
    else
    {
        win->flags &= ~WF_ALWAYS_ON_TOP;
    }

    _raise_window_in_band(win);
    _sync_window_canvases(win);
}

void wm_set_title(window_t *win, const char *title)
{
    if (!win || !title)
    {
        return;
    }

    strncpy(win->title, title, sizeof(win->title) - 1);
    win->title[sizeof(win->title) - 1] = '\0';

    if (_window_is_minimized(win))
    {
        uint16_t bar_w = _compute_minimized_width(win);

        if (bar_w >= _wm.screen_w)
        {
            win->x = 0;
        }
        else if (win->x + bar_w > _wm.screen_w)
        {
            win->x = _wm.screen_w - bar_w;
        }

        win->w = bar_w;
    }

    _sync_window_canvases(win);
}

static bool _wm_is_debug_stopped(window_t *win)
{
    if (!win || win->owner_task_id == 0)
    {
        return false;
    }
    task_t *owner = task_find(win->owner_task_id);
    return owner && owner->state == TASK_DEBUG_STOPPED;
}

static bool _wm_is_focus_candidate(window_t *win, bool skip_dbg_stopped)
{
    if (!win || !(win->flags & WF_VISIBLE) || (win->flags & WF_CLOSE_REQUESTED) ||
        _window_is_popup(win))
    {
        return false;
    }
    if (skip_dbg_stopped && _wm_is_debug_stopped(win))
    {
        return false;
    }
    return true;
}

static void _dismiss_popup(window_t *p)
{
    if (!p || !(p->flags & WF_VISIBLE) || !_window_is_popup(p))
    {
        return;
    }

    _last_popup_dismissed_tid = p->owner_task_id;
    p->flags |= WF_CLOSE_REQUESTED;
    p->flags &= ~WF_VISIBLE;

    if (_wm.focus == p)
    {
        p->flags &= ~WF_FOCUSED;
        _wm.focus = (0);
        _wm_transfer_focus_on_close(p);
    }

    _sync_window_canvases(p);

    task_t *owner = p->owner_task_id ? task_find(p->owner_task_id) : (0);
    if (owner)
    {
        msg_post(owner, MSG_WM_WINDOW_DESTROYED, (int64_t)p->id, 0);
        task_wake(owner);
    }
    else
    {
        wm_destroy(p);
    }
}

static bool _fullscreen_covers(int32_t x, int32_t y)
{
    for (window_t *w = _wm.window_list; w; w = w->next)
    {
        if ((w->flags & WF_VISIBLE) && _window_is_fullscreen(w) &&
            x >= w->x && x < w->x + w->w &&
            y >= w->y && y < w->y + w->h)
        {
            return true;
        }
    }
    return false;
}

void wm_focus_next(void)
{
    if (!_wm.window_list)
    {
        return;
    }

    /* block Alt+Tab when a modal is focused */
    if (_wm.focus && (_wm.focus->flags & WF_MODAL))
    {
        return;
    }

    /* Alt+Tab always releases FPS pointer capture */
    _wm_release_capture();

    /* dismiss any active popup before cycling windows */
    if (_wm.focus && _window_is_popup(_wm.focus))
    {
        _dismiss_popup(_wm.focus);
    }

    /* skip debug-stopped windows whenever at least one non-stopped visible window exists */
    bool skip_dbg_stopped = false;
    for (window_t *w = _wm.window_list; w; w = w->next)
    {
        if (_wm_is_focus_candidate(w, true))
        {
            skip_dbg_stopped = true;
            break;
        }
    }

    window_t *cur = _wm.focus;
    window_t *next = (0);

    /* Freeze the MRU order during a cycle, otherwise bringing the next
     * window forward would make Alt+Tab bounce between just two windows. */
    if (!cycling)
    {
        for (window_t *w = _wm.window_list; w; w = w->next)
        {
            w->cycle_rank = w->focus_rank;
        }
    }
    for (window_t *w = _wm.window_list; w; w = w->next)
    {
        if (!_wm_is_focus_candidate(w, skip_dbg_stopped) ||
            (cur && w->cycle_rank >= cur->cycle_rank)) { continue; }
        if (!next || w->cycle_rank > next->cycle_rank) { next = w; }
    }
    if (next)
    {
        wm_focus(next);
        cycling = true;
    }
    else if (cur)
    {
        cur->flags &= ~WF_FOCUSED;
        wm_render_decorations(cur);
        _wm.focus = (0);
        cycling = false;
        keyboard_flush_state();
        task_t *fool = task_find(1);
        if (fool)
        {
            event_set_focused(fool);
            task_wake(fool);
        }
        compositor_wake();
    }
}

int wm_should_close(window_t *win)
{
    if (!win)
    {
        return 1;
    }

    return (win->flags & WF_CLOSE_REQUESTED) != 0;
}

/* ==================================================================== */
/*  wm_get_width / wm_get_height                                   */
/* ==================================================================== */

uint16_t wm_get_width(void)
{
    return _wm.screen_w;
}

uint16_t wm_get_height(void)
{
    return _wm.screen_h;
}

/* ==================================================================== */
/*  wm_find / wm_hit_test                                        */
/* ==================================================================== */

window_t *wm_find(uint32_t id)
{
    for (window_t *w = _wm.window_list; w; w = w->next)
    {
        if (w->id == id)
        {
            return w;
        }
    }
    return (0);
}

window_t *wm_hit_test(int32_t x, int32_t y)
{
    /* walk front-to-back (highest z first): find the topmost window that contains (x,y) */
    window_t *best = (0);
    int16_t best_z = -32768;

    for (window_t *w = _wm.window_list; w; w = w->next)
    {
        if (!(w->flags & WF_VISIBLE))
        {
            continue;
        }
        if (x >= w->x && x < w->x + w->w &&
            y >= w->y && y < w->y + w->h)
        {
            if (w->z_order > best_z)
            {
                best = w;
                best_z = w->z_order;
            }
        }
    }
    return best;
}

/* ==================================================================== */
/*  Hit test helpers (W-010, W-011, W-012, W-013)                       */
/* ==================================================================== */

/* returns true if (x,y) is within the window's title bar */
static int _in_title_bar(window_t *win, int32_t x, int32_t y)
{
    if (_window_is_fullscreen(win) || _window_is_borderless(win) ||
        !(win->flags & WF_VISIBLE))
    {
        return 0;
    }

    return (x >= win->x && x < win->x + win->w &&
            y >= win->y && y < win->y + TITLE_BAR_H);
}

/* returns true if (x,y) is on the close button */
static int _on_close_btn(window_t *win, int32_t x, int32_t y)
{
    if (!_in_title_bar(win, x, y))
    {
        return 0;
    }
    int32_t btn_x = win->x + _button_x(win, WF_CAN_CLOSE);
    uint32_t btn_y = win->y + (TITLE_BAR_H - BTN_SIZE) / 2;

    if (btn_x < win->x)
    {
        return 0;
    }

    return (x >= btn_x && x < btn_x + BTN_SIZE &&
            y >= (int32_t)btn_y && y < (int32_t)(btn_y + BTN_SIZE));
}

/* returns true if (x,y) is on the maximize/restore button */
static int _on_max_btn(window_t *win, int32_t x, int32_t y)
{
    if (!_in_title_bar(win, x, y))
    {
        return 0;
    }
    int32_t btn_x = win->x + _button_x(win, WF_CAN_MAXIMIZE);
    uint32_t btn_y = win->y + (TITLE_BAR_H - BTN_SIZE) / 2;

    if (btn_x < win->x)
    {
        return 0;
    }

    return (x >= btn_x && x < btn_x + BTN_SIZE &&
            y >= (int32_t)btn_y && y < (int32_t)(btn_y + BTN_SIZE));
}

static int _on_min_btn(window_t *win, int32_t x, int32_t y)
{
    int32_t btn_x;
    uint32_t btn_y;

    if (!_in_title_bar(win, x, y))
    {
        return 0;
    }

    btn_x = win->x + _button_x(win, WF_CAN_MINIMIZE);
    btn_y = win->y + (TITLE_BAR_H - BTN_SIZE) / 2;

    if (btn_x < win->x)
    {
        return 0;
    }

    return (x >= btn_x && x < btn_x + BTN_SIZE &&
            y >= (int32_t)btn_y && y < (int32_t)(btn_y + BTN_SIZE));
}

/* detect edge grab zone -- returns bitmask of EDGE_LEFT/RIGHT/TOP/BOTTOM */
static uint8_t _detect_edge(window_t *win, int32_t x, int32_t y)
{
    if ((win->flags & WF_MAXIMIZED) || (win->flags & WF_FULLSCREEN) ||
        (win->flags & WF_MINIMIZED) || !(win->flags & WF_RESIZABLE))
    {
        return 0;
    }
    uint8_t edges = 0;
    if (x >= win->x && x < win->x + EDGE_GRAB)
    {
        edges |= EDGE_LEFT;
    }
    if (x >= win->x + win->w - EDGE_GRAB && x < win->x + win->w)
    {
        edges |= EDGE_RIGHT;
    }
    if (y >= win->y && y < win->y + EDGE_GRAB)
    {
        edges |= EDGE_TOP;
    }
    if (y >= win->y + win->h - EDGE_GRAB && y < win->y + win->h)
    {
        edges |= EDGE_BOTTOM;
    }
    return edges;
}

/* ---- modal blocking helpers ---- */

static window_t *_find_modal_for_task(uint32_t task_id)
{
    for (window_t *w = _wm.window_list; w; w = w->next)
    {
        if ((w->flags & WF_MODAL) && (w->flags & WF_VISIBLE) &&
            w->owner_task_id == task_id)
        {
            return w;
        }
    }
    return (0);
}

/* ==================================================================== */
/*  wm_entry -- dedicated WM task event loop (W-007/W-010/W-011/W-012)  */
/* ==================================================================== */

void wm_entry(void)
{
    dbg_serial("WM:ALIVE\r\n");

    wm_init(con_get_screen_width(), con_get_screen_height());

    /* capture WM heap so wm_destroy can free to the correct heap */
    _wm_heap = task_get_heap(task_current());

    /* register ourselves as the WM task so mouse events route here */
    event_set_wm_task(task_current());

    for (;;)
    {
        event_t ev = event_poll(&task_current()->events);

        if (ev.type == EV_NONE)
        {
            task_sleep();
            continue;
        }

        switch (ev.type)
        {
        case EV_MOUSE_MOVE:
        {
            int32_t sum_dx = ev.mouse_move.dx;
            int32_t sum_dy = ev.mouse_move.dy;
            while (event_peek(&task_current()->events).type == EV_MOUSE_MOVE)
            {
                ev = event_poll(&task_current()->events);
                sum_dx += ev.mouse_move.dx;
                sum_dy += ev.mouse_move.dy;
            }
            ev.mouse_move.dx = sum_dx;
            ev.mouse_move.dy = sum_dy;

            if (_wm_capture_valid())
            {
                event_post_focused(&ev);
                break;
            }

            int32_t mx = ev.mouse_move.x;
            int32_t my = ev.mouse_move.y;
            _wm.mouse_x = mx;
            _wm.mouse_y = my;

            if (_wm.drag.active && _wm.drag.target)
            {
                int32_t new_x = mx - _wm.drag.offset_x;
                int32_t new_y = my - _wm.drag.offset_y;
                int32_t min_y = (int32_t)FONT_CELL_H;
                if (new_x < 0)
                {
                    new_x = 0;
                }
                if (new_y < min_y)
                {
                    new_y = min_y;
                }
                wm_move(_wm.drag.target, (uint16_t)new_x, (uint16_t)new_y);
            }
            else if (_wm.resize.active && _wm.resize.target)
            {
                window_t *rwin = _wm.resize.target;
                int32_t dx = mx - _wm.resize.start_x;
                int32_t dy = my - _wm.resize.start_y;
                int32_t nx = (int32_t)_wm.resize.orig_x;
                int32_t ny = (int32_t)_wm.resize.orig_y;
                int32_t nw = (int32_t)_wm.resize.orig_w;
                int32_t nh = (int32_t)_wm.resize.orig_h;

                if (_wm.resize.edge & EDGE_RIGHT)
                {
                    nw += dx;
                }
                if (_wm.resize.edge & EDGE_BOTTOM)
                {
                    nh += dy;
                }
                if (_wm.resize.edge & EDGE_LEFT)
                {
                    nx += dx;
                    nw -= dx;
                }
                if (_wm.resize.edge & EDGE_TOP)
                {
                    ny += dy;
                    nh -= dy;
                }

                if (nw < (int32_t)rwin->min_w)
                {
                    if (_wm.resize.edge & EDGE_LEFT)
                    {
                        nx = (int32_t)_wm.resize.orig_x + (int32_t)_wm.resize.orig_w - rwin->min_w;
                    }
                    nw = (int32_t)rwin->min_w;
                }
                if (nh < (int32_t)rwin->min_h)
                {
                    if (_wm.resize.edge & EDGE_TOP)
                    {
                        ny = (int32_t)_wm.resize.orig_y + (int32_t)_wm.resize.orig_h - rwin->min_h;
                    }
                    nh = (int32_t)rwin->min_h;
                }
                if (nx < 0)
                {
                    nx = 0;
                }
                if (ny < (int32_t)FONT_CELL_H)
                {
                    ny = (int32_t)FONT_CELL_H;
                }

                if ((uint16_t)nx != rwin->x || (uint16_t)ny != rwin->y)
                {
                    rwin->x = (uint16_t)nx;
                    rwin->y = (uint16_t)ny;
                    if (_window_is_normal(rwin) || _window_is_minimized(rwin))
                    {
                        rwin->normal_x = (uint16_t)nx;
                        rwin->normal_y = (uint16_t)ny;
                    }
                }
                /* nh is frame height from drag; wm_resize expects client height */
                wm_resize(rwin, (uint16_t)nw,
                          (uint16_t)(nh > TITLE_BAR_H ? nh - TITLE_BAR_H : 1));
            }

            /* forward mouse move to focused task so MOSL games can track it */
            event_post_focused(&ev);
            if ((_wm.drag.active || _wm.resize.active) &&
                event_peek(&task_current()->events).type != EV_NONE)
            {
                task_yield();
            }
            break;
        }

        case EV_MOUSE_BUTTON:
        {
            if (_wm_capture_valid())
            {
                event_t fwd = ev;
                fwd.mouse_button.x = (int16_t)_wm.mouse_x;
                fwd.mouse_button.y = (int16_t)_wm.mouse_y;
                fwd.mouse_button.modifiers = keyboard_get_modifiers();
                event_post_focused(&fwd);
                break;
            }

            int32_t mx = _wm.mouse_x;
            int32_t my = _wm.mouse_y;

            if (ev.mouse_button.pressed)
            {
                /* end any active drag/resize first */
                _wm.drag.active = 0;
                _wm.resize.active = 0;
                _last_popup_dismissed_tid = 0;

                /* dismiss any visible WS_POPUP window clicked outside its rect */
                {
                    window_t *pw = _wm.window_list;
                    while (pw)
                    {
                        window_t *pnext = pw->next;
                        if ((pw->flags & WF_VISIBLE) && _window_is_popup(pw))
                        {
                            bool inside = (mx >= pw->x && mx < pw->x + pw->w &&
                                           my >= pw->y && my < pw->y + pw->h);
                            if (!inside)
                            {
                                _dismiss_popup(pw);
                            }
                        }
                        pw = pnext;
                    }
                }

                /* route row-0 topbar clicks to the TopBar task without dropping focus */
                if (event_get_topbar_task() &&
                    my < (int32_t)FONT_CELL_H &&
                    !_fullscreen_covers(mx, my))
                {
                    event_t fwd = ev;
                    fwd.mouse_button.x = (int16_t)mx;
                    fwd.mouse_button.y = (int16_t)my;
                    fwd.mouse_button.modifiers = keyboard_get_modifiers();
                    event_post_topbar(&fwd);
                    break;
                }

                cycling = false;
                window_t *hit = wm_hit_test(mx, my);
                if (!hit)
                {
                    /* clicked on desktop/console -- check if any task has a modal */
                    if (_wm.focus && (_wm.focus->flags & WF_MODAL))
                    {
                        break;
                    }
                    /* unfocus all windows, return to Fool */
                    _wm_release_capture();
                    if (_wm.focus)
                    {
                        _wm.focus->flags &= ~WF_FOCUSED;
                        wm_render_decorations(_wm.focus);
                        _wm.focus = (0);
                        keyboard_flush_state();
                    }
                    task_t *fool = task_find(1);
                    if (fool)
                    {
                        event_set_focused(fool);
                        task_wake(fool);
                    }
                    break;
                }

                /* modal input blocking: if clicked window's owner has a modal,
                   and the click target is not that modal, redirect focus to modal */
                if (!(hit->flags & WF_MODAL))
                {
                    window_t *modal = _find_modal_for_task(hit->owner_task_id);
                    if (modal)
                    {
                        wm_focus(modal);
                        break;
                    }
                }

                /* Restore the collapsed bar before recomputing button geometry.
                 * A close click must still target the collapsed bar itself. */
                if (_window_is_minimized(hit) && !_on_close_btn(hit, mx, my))
                {
                    wm_focus(hit);
                    break;
                }
                /* focus on click */
                if (_wm.focus != hit && !_window_is_minimized(hit))
                {
                    wm_focus(hit);
                }

                /* check decoration button clicks */
                if (_on_close_btn(hit, mx, my))
                {
                    /* modal windows: signal done, hide, notify owner (caller destroys via win_modal_result) */
                    if (hit->flags & WF_MODAL)
                    {
                        hit->modal_done   = 1;
                        hit->modal_result = 0;
                        hit->flags |= WF_CLOSE_REQUESTED;
                        hit->flags &= ~WF_VISIBLE;
                        _sync_window_canvases(hit);
                        compositor_mark_dirty(hit->x, hit->y, hit->w, hit->h);

                        task_t *owner = task_find(hit->owner_task_id);
                        if (owner)
                        {
                            task_wake(owner);
                        }
                        break;
                    }

                    uint32_t owner_id = hit->owner_task_id;
                    task_t *owner = owner_id ? task_find(owner_id) : (0);
                    if (!owner)
                    {
                        wm_destroy(hit);
                        break;
                    }

                    if (hit->flags & WF_CONFIRM_CLOSE)
                    {
                        msg_post(owner, MSG_WM_CLOSE_REQUEST, (int64_t)hit->id, 0);
                        task_wake(owner);
                        break;
                    }
                    hit->flags |= WF_CLOSE_REQUESTED;
                    hit->flags &= ~WF_VISIBLE;

                    if (_wm.focus == hit)
                    {
                        hit->flags &= ~WF_FOCUSED;
                        _wm.focus = (0);
                        _wm_transfer_focus_on_close(hit);
                    }

                    _sync_window_canvases(hit);

                    /* notify owning task and wake it so it can observe the close request */
                    msg_post(owner, MSG_WM_WINDOW_DESTROYED, (int64_t)hit->id, 0);
                    task_wake(owner);
                    break;
                }

                if (_on_min_btn(hit, mx, my))
                {
                    if (hit->flags & WF_MINIMIZED)
                    {
                        wm_restore(hit);
                    }
                    else
                    {
                        wm_minimize(hit);
                    }
                    break;
                }

                if (_on_max_btn(hit, mx, my))
                {
                    wm_maximize_toggle(hit);
                    /* notify owner task of new client dimensions */
                    {
                        uint16_t client_h = (hit->h > TITLE_BAR_H)
                                          ? (hit->h - TITLE_BAR_H) : 1;
                        task_t *owner = task_find(hit->owner_task_id);
                        if (owner)
                        {
                            msg_post(owner, MSG_WM_WINDOW_RESIZED,
                                     (int64_t)hit->id,
                                     ((int64_t)hit->w << 16) |
                                     (int64_t)client_h);
                        }
                    }
                    break;
                }

                /* top-edge resize strip (top 4px of resizable window) before titlebar drag */
                uint8_t top_edge = _detect_edge(hit, mx, my);
                if ((top_edge & EDGE_TOP) && my < (int32_t)hit->y + 4)
                {
                    _wm.resize.active  = 1;
                    _wm.resize.target  = hit;
                    _wm.resize.edge    = top_edge;
                    _wm.resize.start_x = (int16_t)mx;
                    _wm.resize.start_y = (int16_t)my;
                    _wm.resize.orig_x  = hit->x;
                    _wm.resize.orig_y  = hit->y;
                    _wm.resize.orig_w  = hit->w;
                    _wm.resize.orig_h  = hit->h;
                    break;
                }

                /* title bar drag (not on buttons) */
                if (_in_title_bar(hit, mx, my) &&
                    (hit->flags & WF_DRAGGABLE) &&
                    !(hit->flags & (WF_MAXIMIZED | WF_FULLSCREEN)))
                {
                    _wm.drag.active   = 1;
                    _wm.drag.target   = hit;
                    _wm.drag.offset_x = (int16_t)(mx - hit->x);
                    _wm.drag.offset_y = (int16_t)(my - hit->y);
                    break;
                }

                /* edge resize */
                uint8_t edge = _detect_edge(hit, mx, my);
                if (edge)
                {
                    _wm.resize.active  = 1;
                    _wm.resize.target  = hit;
                    _wm.resize.edge    = edge;
                    _wm.resize.start_x = (int16_t)mx;
                    _wm.resize.start_y = (int16_t)my;
                    _wm.resize.orig_x  = hit->x;
                    _wm.resize.orig_y  = hit->y;
                    _wm.resize.orig_w  = hit->w;
                    _wm.resize.orig_h  = hit->h;
                    break;
                }

                /* client area click -- forward to owning task */
                {
                    event_t fwd = ev;
                    fwd.mouse_button.x = (int16_t)mx;
                    fwd.mouse_button.y = (int16_t)my;
                    fwd.mouse_button.modifiers = keyboard_get_modifiers();
                    event_post_focused(&fwd);
                }
            }
            else
            {
                /* mouse-up: end drag or resize */
                if (_wm.resize.active && _wm.resize.target)
                {
                    /* notify owner task of new client dimensions */
                    window_t *rw = _wm.resize.target;
                    uint16_t client_h = (rw->h > TITLE_BAR_H) ? (rw->h - TITLE_BAR_H) : 1;
                    task_t *owner = task_find(rw->owner_task_id);
                    if (owner)
                    {
                        msg_post(owner, MSG_WM_WINDOW_RESIZED,
                                 (int64_t)rw->id,
                                 ((int64_t)rw->w << 16) | (int64_t)client_h);
                    }
                }
                _wm.drag.active = 0;
                _wm.resize.active = 0;

                /* forward mouse-up to focused task */
                {
                    event_t fwd = ev;
                    fwd.mouse_button.x = (int16_t)_wm.mouse_x;
                    fwd.mouse_button.y = (int16_t)_wm.mouse_y;
                    fwd.mouse_button.modifiers = keyboard_get_modifiers();
                    event_post_focused(&fwd);
                }
            }
            break;
        }

        case EV_KEY_PRESS:
            /* Alt+Tab routed here by keyboard driver */
            if ((ev.key.modifiers & MOD_ALT) && ev.key.scancode == SC_TAB)
            {
                wm_focus_next();
            }
            break;

        case EV_MOUSE_SCROLL:
            /* forward scroll to focused task */
            event_post_focused(&ev);
            break;

        case EV_MSG:
        {
            int64_t code = ev.msg.code;

            if (code == MSG_WM_CREATE_WINDOW)
            {
                uint32_t owner_id = (uint32_t)ev.msg.arg1;
                uint16_t req_w    = (uint16_t)(ev.msg.arg2 >> 16);
                uint16_t req_h    = (uint16_t)(ev.msg.arg2 & 0xFFFF);
                window_t *win = wm_create(owner_id, req_w, req_h);

                /* auto-focus unless a modal dialog currently owns focus */
                if (win && !(_wm.focus && (_wm.focus->flags & WF_MODAL)))
                {
                    wm_focus(win);
                }

                /* respond to requesting task */
                task_t *req = task_find(owner_id);
                if (req)
                {
                    int64_t win_ptr = win ? (int64_t)(uint64_t)win : 0;
                    int64_t canvas_ptr = win ? (int64_t)(uint64_t)win->canvas : 0;
                    bool prev_dead = (req->window != (0) &&
                                      ((req->window->flags & WF_CLOSE_REQUESTED) ||
                                       !(req->window->flags & WF_VISIBLE)));
                    if (win && owner_id != 1 && (req->window == (0) || prev_dead))
                    {
                        req->window = win;
                    }
                    msg_post(req, MSG_WM_WINDOW_CREATED, win_ptr, canvas_ptr);
                }
            }
            else if (code == MSG_WM_OPEN_WINDOW)
            {
                uint32_t owner_id = (uint32_t)((uint64_t)ev.msg.arg1 & 0xFFFFFFFFULL);
                uint16_t style    = (uint16_t)(((uint64_t)ev.msg.arg1 >> 32) & 0xFFFFULL);
                uint16_t req_x    = (uint16_t)(((uint64_t)ev.msg.arg2 >> 48) & 0xFFFFULL);
                uint16_t req_y    = (uint16_t)(((uint64_t)ev.msg.arg2 >> 32) & 0xFFFFULL);
                uint16_t req_w    = (uint16_t)(((uint64_t)ev.msg.arg2 >> 16) & 0xFFFFULL);
                uint16_t req_h    = (uint16_t)((uint64_t)ev.msg.arg2 & 0xFFFFULL);
                window_t *win = wm_create_open(owner_id, req_x, req_y, req_w, req_h, style);

                /* popups may focus above an active modal; ordinary windows do not steal modal focus */
                if (win && (!(_wm.focus && (_wm.focus->flags & WF_MODAL)) || _window_is_popup(win)))
                {
                    wm_focus(win);
                }

                task_t *req = task_find(owner_id);
                if (req)
                {
                    int64_t win_ptr = win ? (int64_t)(uint64_t)win : 0;
                    int64_t canvas_ptr = win ? (int64_t)(uint64_t)win->canvas : 0;
                    bool prev_dead = (req->window != (0) &&
                                      ((req->window->flags & WF_CLOSE_REQUESTED) ||
                                       !(req->window->flags & WF_VISIBLE)));
                    if (win && owner_id != 1 && (req->window == (0) || prev_dead))
                    {
                        req->window = win;
                    }
                    msg_post(req, MSG_WM_WINDOW_CREATED, win_ptr, canvas_ptr);
                }
            }
            else if (code == MSG_WM_CREATE_MODAL_WINDOW)
            {
                uint32_t owner_id = (uint32_t)ev.msg.arg1;
                uint16_t req_w    = (uint16_t)(ev.msg.arg2 >> 16);
                uint16_t req_h    = (uint16_t)(ev.msg.arg2 & 0xFFFF);
                window_t *win = wm_create_modal(owner_id, req_w, req_h, (0));

                /* respond to requesting task */
                task_t *req = task_find(owner_id);
                if (req)
                {
                    int64_t win_ptr = win ? (int64_t)(uint64_t)win : 0;
                    int64_t canvas_ptr = win ? (int64_t)(uint64_t)win->canvas : 0;
                    msg_post(req, MSG_WM_WINDOW_CREATED, win_ptr, canvas_ptr);
                }
            }
            else if (code == MSG_WM_DESTROY_WINDOW)
            {
                uint32_t win_id    = (uint32_t)ev.msg.arg1;
                uint32_t reply_tid = (uint32_t)ev.msg.arg2;
                window_t *win = wm_find(win_id);
                wm_destroy(win);
                if (reply_tid)
                {
                    task_t *req = task_find(reply_tid);
                    if (req)
                    {
                        msg_post(req, MSG_WM_WINDOW_ACK, (int64_t)win_id, 0);
                    }
                }
            }
            else if (code == MSG_WM_FOCUS_WINDOW)
            {
                uint32_t win_id    = (uint32_t)ev.msg.arg1;
                uint32_t reply_tid = (uint32_t)ev.msg.arg2;
                window_t *win = wm_find(win_id);
                wm_focus(win);
                if (reply_tid)
                {
                    task_t *req = task_find(reply_tid);
                    if (req)
                    {
                        msg_post(req, MSG_WM_WINDOW_ACK, (int64_t)win_id, 0);
                    }
                }
            }
            else if (code == MSG_WM_MOVE_WINDOW)
            {
                uint32_t win_id    = (uint32_t)((uint64_t)ev.msg.arg1 & 0xFFFFFFFFULL);
                uint32_t reply_tid = (uint32_t)((uint64_t)ev.msg.arg1 >> 32);
                uint16_t nx        = (uint16_t)((uint64_t)ev.msg.arg2 >> 16);
                uint16_t ny        = (uint16_t)((uint64_t)ev.msg.arg2 & 0xFFFF);
                window_t *win = wm_find(win_id);
                wm_move(win, nx, ny);
                if (reply_tid)
                {
                    task_t *req = task_find(reply_tid);
                    if (req)
                    {
                        msg_post(req, MSG_WM_WINDOW_ACK, (int64_t)win_id, 0);
                    }
                }
            }
            else if (code == MSG_WM_SET_TOPMOST)
            {
                uint32_t win_id    = (uint32_t)((uint64_t)ev.msg.arg1 & 0xFFFFFFFFULL);
                uint32_t reply_tid = (uint32_t)((uint64_t)ev.msg.arg1 >> 32);
                int      enabled   = (int)ev.msg.arg2;
                window_t *win = wm_find(win_id);
                wm_set_always_on_top(win, enabled);
                if (reply_tid)
                {
                    task_t *req = task_find(reply_tid);
                    if (req)
                    {
                        msg_post(req, MSG_WM_WINDOW_ACK, (int64_t)win_id, 0);
                    }
                }
            }
            else if (code == MSG_WM_SET_MOUSE_CAPTURE)
            {
                uint32_t win_id    = (uint32_t)((uint64_t)ev.msg.arg1 & 0xFFFFFFFFULL);
                uint32_t reply_tid = (uint32_t)((uint64_t)ev.msg.arg1 >> 32);
                int      enabled   = (int)ev.msg.arg2;
                window_t *win = wm_find(win_id);
                wm_set_mouse_capture(win, enabled);
                if (reply_tid)
                {
                    task_t *req = task_find(reply_tid);
                    if (req)
                    {
                        msg_post(req, MSG_WM_WINDOW_ACK, (int64_t)win_id, 0);
                    }
                }
            }
            else if (code == MSG_WM_RESIZE_WINDOW)
            {
                uint32_t win_id    = (uint32_t)((uint64_t)ev.msg.arg1 & 0xFFFFFFFFULL);
                uint32_t reply_tid = (uint32_t)((uint64_t)ev.msg.arg1 >> 32);
                uint16_t new_w     = (uint16_t)((uint64_t)ev.msg.arg2 >> 16);
                uint16_t new_h     = (uint16_t)((uint64_t)ev.msg.arg2 & 0xFFFF);
                window_t *win      = wm_find(win_id);
                wm_resize(win, new_w, new_h);

                /* notify owner/requester task of new dimensions (or unblock if destroyed) */
                uint16_t rw = 0, rh = 0;
                uint32_t notify_tid = reply_tid;
                if (win)
                {
                    rw = win->w;
                    rh = _window_is_borderless(win)
                       ? win->h
                       : ((win->h > TITLE_BAR_H) ? (win->h - TITLE_BAR_H) : 1);
                    if (!notify_tid)
                    {
                        notify_tid = win->owner_task_id;
                    }
                }
                if (notify_tid)
                {
                    task_t *owner = task_find(notify_tid);
                    if (owner)
                    {
                        msg_post(owner, MSG_WM_WINDOW_RESIZED,
                                 (int64_t)win_id,
                                 ((int64_t)rw << 16) | (int64_t)rh);
                    }
                }
            }
            break;
        }

        default:
            break;
        }
    }
}
