/*************************************************************************************//*
/
/ JON-STR 06-26-2026
/  - Window API -- high-level window functions exposed to MOSL
/  - win_current(), win_create(), win_canvas()
/  - IPC-based window creation with yield-loop wait
/
*//*************************************************************************************/

#include <stdbool.h>
#include "video/win_api.h"
#include "video/wm.h"
#include "task/task.h"
#include "event/event.h"
#include "stdlib/string.h"
#include "ui/ui.h"
#include "drivers/keyboard.h"

/* ---- win_current ---- */

window_t *win_current(void)
{
    task_t *self = task_current();
    if (!self || self->id == 1 || !self->window ||
        !(self->window->flags & WF_VISIBLE) ||
        (self->window->flags & WF_CLOSE_REQUESTED))
    {
        return (0);
    }
    return self->window;
}

/* ---- IPC reply wait helper ---- */

#define WIN_WAIT_DEFER_MAX 16

static int _win_wait_reply(task_t *self, int64_t expected_code,
                           uint32_t expected_arg1, bool check_arg1,
                           ev_msg_t *out)
{
    if (!self)
    {
        return -1;
    }

    for (int tries = 0; tries < 1000; tries++)
    {
        task_yield();

        ev_msg_t deferred[WIN_WAIT_DEFER_MAX];
        int ndef = 0;
        int matched = 0;
        ev_msg_t reply;
        while (ndef < WIN_WAIT_DEFER_MAX && msg_get(self, &reply) == 0)
        {
            if (reply.code == expected_code &&
                (!check_arg1 || (uint32_t)reply.arg1 == expected_arg1))
            {
                if (out)
                {
                    *out = reply;
                }
                matched = 1;
                break;
            }
            deferred[ndef++] = reply;
        }
        for (int i = 0; i < ndef; i++)
        {
            msg_post(self, deferred[i].code, deferred[i].arg1, deferred[i].arg2);
        }
        if (matched)
        {
            return 0;
        }
    }

    return -1;
}

/* ---- win_create ---- */

window_t *win_create(uint16_t w, uint16_t h)
{
    task_t *self = task_current();
    if (!self)
    {
        return (0);
    }

    task_t *wm = event_get_wm_task();
    if (!wm)
    {
        return (0);
    }

    int64_t packed = ((int64_t)w << 16) | (int64_t)h;
    msg_post(wm, MSG_WM_CREATE_WINDOW, (int64_t)self->id, packed);

    /* yield-loop: wait for WM to reply with MSG_WM_WINDOW_CREATED */
    ev_msg_t reply;
    if (_win_wait_reply(self, MSG_WM_WINDOW_CREATED, 0, false, &reply) == 0)
    {
        window_t *win = (window_t *)(uint64_t)reply.arg1;
        bool prev_dead = (self->window != (0) &&
                          ((self->window->flags & WF_CLOSE_REQUESTED) ||
                           !(self->window->flags & WF_VISIBLE)));
        if (win && self->id != 1 &&
            (self->window == (0) || self->window == win || prev_dead))
        {
            self->window = win;
            if (task_is_default_sink(self->sink[TASK_CHAN_OUT].emit))
            {
                self->sink[TASK_CHAN_OUT].emit = win_sink_emit;
            }
            if (task_is_default_sink(self->sink[TASK_CHAN_ERR].emit))
            {
                self->sink[TASK_CHAN_ERR].emit = win_sink_emit;
            }
        }
        return win;
    }

    return (0);
}

/* ---- win_open (configurable position + WS_* style) ---- */

window_t *win_open(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t style)
{
    task_t *self = task_current();
    if (!self)
    {
        return (0);
    }

    task_t *wm = event_get_wm_task();
    if (!wm)
    {
        return (0);
    }

    int64_t arg1 = (int64_t)(((uint64_t)style << 32) | (uint64_t)self->id);
    int64_t arg2 = (int64_t)(((uint64_t)x << 48) | ((uint64_t)y << 32) |
                             ((uint64_t)w << 16) | (uint64_t)h);
    msg_post(wm, MSG_WM_OPEN_WINDOW, arg1, arg2);

    ev_msg_t reply;
    if (_win_wait_reply(self, MSG_WM_WINDOW_CREATED, 0, false, &reply) == 0)
    {
        window_t *win = (window_t *)(uint64_t)reply.arg1;
        bool prev_dead = (self->window != (0) &&
                          ((self->window->flags & WF_CLOSE_REQUESTED) ||
                           !(self->window->flags & WF_VISIBLE)));
        if (win && self->id != 1 &&
            (self->window == (0) || self->window == win || prev_dead))
        {
            self->window = win;
            if (task_is_default_sink(self->sink[TASK_CHAN_OUT].emit))
            {
                self->sink[TASK_CHAN_OUT].emit = win_sink_emit;
            }
            if (task_is_default_sink(self->sink[TASK_CHAN_ERR].emit))
            {
                self->sink[TASK_CHAN_ERR].emit = win_sink_emit;
            }
        }
        return win;
    }

    return (0);
}

/* ---- win_canvas ---- */

canvas_t *win_canvas(window_t *win)
{
    if (!win)
    {
        return (0);
    }
    return win->canvas;
}

/* ---- win_resize ---- */

void win_resize(window_t *win, uint16_t new_w, uint16_t new_h)
{
    if (!win)
    {
        return;
    }

    task_t *self = task_current();
    task_t *wm = event_get_wm_task();
    if (!self || !wm || self == wm)
    {
        wm_resize(win, new_w, new_h);
        return;
    }

    uint32_t win_id = win->id;
    int64_t arg1 = ((int64_t)self->id << 32) | (int64_t)win_id;
    int64_t packed = ((int64_t)new_w << 16) | (int64_t)new_h;
    msg_post(wm, MSG_WM_RESIZE_WINDOW, arg1, packed);

    /* yield-loop: wait for WM to reply with MSG_WM_WINDOW_RESIZED */
    _win_wait_reply(self, MSG_WM_WINDOW_RESIZED, win_id, true, (0));
}

static void _win_wait_ack(task_t *self, uint32_t win_id)
{
    _win_wait_reply(self, MSG_WM_WINDOW_ACK, win_id, true, (0));
}

void win_move(window_t *win, uint16_t x, uint16_t y)
{
    if (!win)
    {
        return;
    }

    task_t *self = task_current();
    task_t *wm = event_get_wm_task();
    if (!self || !wm || self == wm)
    {
        wm_move(win, x, y);
        return;
    }

    uint32_t win_id = win->id;
    int64_t arg1 = ((int64_t)self->id << 32) | (int64_t)win_id;
    int64_t arg2 = ((int64_t)x << 16) | (int64_t)y;
    msg_post(wm, MSG_WM_MOVE_WINDOW, arg1, arg2);
    _win_wait_ack(self, win_id);
}

void win_focus(window_t *win)
{
    if (!win)
    {
        return;
    }

    task_t *self = task_current();
    task_t *wm = event_get_wm_task();
    if (!self || !wm || self == wm)
    {
        wm_focus(win);
        return;
    }

    uint32_t win_id = win->id;
    msg_post(wm, MSG_WM_FOCUS_WINDOW, (int64_t)win_id, (int64_t)self->id);
    _win_wait_ack(self, win_id);
}

void win_set_always_on_top(window_t *win, int enabled)
{
    if (!win)
    {
        return;
    }

    task_t *self = task_current();
    task_t *wm = event_get_wm_task();
    if (!self || !wm || self == wm)
    {
        wm_set_always_on_top(win, enabled);
        return;
    }

    uint32_t win_id = win->id;
    int64_t arg1 = ((int64_t)self->id << 32) | (int64_t)win_id;
    msg_post(wm, MSG_WM_SET_TOPMOST, arg1, (int64_t)enabled);
    _win_wait_ack(self, win_id);
}

void win_set_mouse_capture(window_t *win, int enabled)
{
    if (!win && enabled)
    {
        return;
    }

    task_t *self = task_current();
    task_t *wm = event_get_wm_task();
    if (!self || !wm || self == wm)
    {
        wm_set_mouse_capture(win, enabled);
        return;
    }

    uint32_t win_id = win ? win->id : 0;
    int64_t arg1 = ((int64_t)self->id << 32) | (int64_t)win_id;
    msg_post(wm, MSG_WM_SET_MOUSE_CAPTURE, arg1, (int64_t)enabled);
    _win_wait_ack(self, win_id);
}

int win_get_mouse_capture(window_t *win)
{
    return wm_get_mouse_capture(win);
}

void win_set_border(window_t *win, int enabled)
{
    if (!win)
    {
        return;
    }
    wm_set_border(win, enabled);
}

void win_destroy_id(uint32_t win_id)
{
    if (!win_id)
    {
        return;
    }

    task_t *self = task_current();
    task_t *wm = event_get_wm_task();
    if (!self || !wm || self == wm)
    {
        wm_destroy(wm_find(win_id));
        return;
    }

    msg_post(wm, MSG_WM_DESTROY_WINDOW, (int64_t)win_id, (int64_t)self->id);
    _win_wait_ack(self, win_id);
}

void win_destroy(window_t *win)
{
    if (win)
    {
        win_destroy_id(win->id);
    }
}

/* ---- win_set_title ---- */

void win_set_title(window_t *win, const char *title)
{
    if (!win || !title)
    {
        return;
    }

    wm_set_title(win, title);
}

int win_should_close(window_t *win)
{
    return wm_should_close(win);
}

/* ---- win_maximize ---- */

void win_maximize(window_t *win)
{
    if (!win)
    {
        return;
    }
    wm_maximize_toggle(win);
}

/* ---- win_fullscreen ---- */

void win_fullscreen(window_t *win)
{
    if (!win)
    {
        return;
    }

    wm_fullscreen(win);
}

/* ---- win_set_maximizable ---- */

void win_set_maximizable(window_t *win, int enabled)
{
    if (!win)
    {
        return;
    }

    if (enabled)
    {
        win->flags |= WF_CAN_MAXIMIZE;
    }
    else
    {
        if (win->flags & WF_MAXIMIZED)
        {
            wm_restore(win);
        }

        win->flags &= ~WF_CAN_MAXIMIZE;
    }

    wm_render_decorations(win);
}

/* ---- win_set_resizable ---- */

void win_set_resizable(window_t *win, int enabled)
{
    if (!win)
    {
        return;
    }
    if (enabled)
    {
        win->flags |= WF_RESIZABLE;
    }
    else
    {
        win->flags &= ~WF_RESIZABLE;
    }
}

/* ---- win_create_modal ---- */

window_t *win_create_modal(uint16_t w, uint16_t h, const char *title)
{
    task_t *self = task_current();
    if (!self)
    {
        return (0);
    }

    task_t *wm = event_get_wm_task();
    if (!wm)
    {
        return (0);
    }

    int64_t packed = ((int64_t)w << 16) | (int64_t)h;
    msg_post(wm, MSG_WM_CREATE_MODAL_WINDOW, (int64_t)self->id, packed);

    /* yield-loop: wait for WM to reply with MSG_WM_WINDOW_CREATED */
    ev_msg_t reply;
    if (_win_wait_reply(self, MSG_WM_WINDOW_CREATED, 0, false, &reply) == 0)
    {
        window_t *modal = (window_t *)(uint64_t)reply.arg1;
        if (modal && title)
        {
            wm_set_title(modal, title);
        }
        return modal;
    }

    return (0);
}

/* ---- win_modal_result ---- */

void win_modal_result(window_t *modal, int64_t result)
{
    if (!modal)
    {
        return;
    }

    modal->modal_result = result;
    modal->modal_done   = 1;
    modal->flags |= WF_CLOSE_REQUESTED;
    modal->flags &= ~WF_VISIBLE;
    win_destroy_id(modal->id);
}

/* ---- win_confirm ---- */

typedef struct {
    int yes;
    int no;
} _confirm_ctx_t;

static void _confirm_yes_click(ui_widget_t *w, void *ctx)
{
    ((_confirm_ctx_t *)ctx)->yes = 1;
}

static void _confirm_no_click(ui_widget_t *w, void *ctx)
{
    ((_confirm_ctx_t *)ctx)->no = 1;
}

int win_confirm(const char *title, const char *message)
{
    uint16_t margin = UI_PAD * 2;
    uint16_t gap = UI_PAD;

    /* derive modal width from message length */
    uint16_t msg_len = 0;
    if (message)
    {
        for (const char *p = message; *p; p++)
        {
            msg_len++;
        }
    }
    uint16_t content_w = msg_len * UI_GLYPH_W;
    uint16_t btn_yes_w = (uint16_t)(3 * UI_GLYPH_W + 2 * UI_GLYPH_W + 2);
    uint16_t btn_no_w  = (uint16_t)(2 * UI_GLYPH_W + 2 * UI_GLYPH_W + 2);
    uint16_t btn_h     = (uint16_t)(UI_GLYPH_H + 2 * UI_PAD + 2);
    uint16_t btns_w    = btn_yes_w + gap + btn_no_w;
    uint16_t inner_w   = content_w > btns_w ? content_w : btns_w;
    uint16_t modal_w   = inner_w + 2 * margin;

    /* derive modal client height (wm_create_modal adds TITLE_BAR_H) */
    uint16_t client_h  = margin + UI_GLYPH_H + gap + btn_h + margin;

    window_t *modal = win_create_modal(modal_w, client_h, title);
    if (!modal)
    {
        return 0;
    }

    canvas_t *cvs = modal->canvas;
    if (!cvs)
    {
        win_modal_result(modal, 0);
        return 0;
    }

    _confirm_ctx_t ctx;
    ctx.yes = 0;
    ctx.no  = 0;

    ui_panel_t   panel;
    ui_widget_t  lbl;
    ui_widget_t  btn_yes;
    ui_widget_t  btn_no;

    ui_panel_init(&panel, cvs, 0xFF2D2D2D);

    ui_label_init(&lbl, (int16_t)margin, (int16_t)margin, message, 0xFFCCCCCC);
    ui_panel_add(&panel, &lbl);

    int16_t btn_y = (int16_t)(cvs->h - margin - btn_h);
    int16_t btn_no_x = (int16_t)(cvs->w - margin) - (int16_t)btn_no_w;
    int16_t btn_yes_x = btn_no_x - (int16_t)gap - (int16_t)btn_yes_w;

    ui_button_init(&btn_yes, btn_yes_x, btn_y, btn_yes_w, btn_h, "Yes",
                   _confirm_yes_click, &ctx);
    ui_panel_add(&panel, &btn_yes);

    ui_button_init(&btn_no, btn_no_x, btn_y, btn_no_w, btn_h, "No",
                   _confirm_no_click, &ctx);
    ui_panel_add(&panel, &btn_no);

    ui_panel_draw(&panel);

    task_t *self = task_current();
    int done = 0;

    while (!done)
    {
        if (modal->modal_done)
        {
            done = 1;
            continue;
        }

        event_t ev = event_poll(&self->events);
        if (ev.type == EV_NONE)
        {
            task_sleep();
            continue;
        }

        if (ev.type == EV_KEY_PRESS)
        {
            if (ev.key.scancode == SC_ESCAPE)
            {
                done = 1;
                continue;
            }
            /* Let the focused button handle Enter just like Space. */
        }

        ui_panel_handle_event(&panel, &ev);
        ui_panel_draw(&panel);

        if (ctx.yes || ctx.no)
        {
            done = 1;
        }
    }

    int result = ctx.yes ? 1 : 0;
    win_modal_result(modal, (int64_t)result);
    return result;
}

/* ---- win_alert ---- */

static void _alert_ok_click(ui_widget_t *w, void *ctx)
{
    int *done = (int *)ctx;

    (void)w;
    *done = 1;
}

void win_alert(const char *title, const char *message)
{
    uint16_t margin = UI_PAD * 2;
    uint16_t gap = UI_PAD;
    uint16_t msg_len = 0;
    uint16_t content_w;
    uint16_t btn_w = (uint16_t)(2 * UI_GLYPH_W + 2 * UI_GLYPH_W + 2);
    uint16_t btn_h = (uint16_t)(UI_GLYPH_H + 2 * UI_PAD + 2);
    uint16_t inner_w;
    uint16_t client_h;
    uint16_t modal_w;
    int done = 0;
    window_t *modal;
    canvas_t *cvs;
    ui_panel_t panel;
    ui_widget_t label;
    ui_widget_t button;
    task_t *self;

    if (message)
    {
        for (const char *p = message; *p; p++)
        {
            msg_len++;
        }
    }
    content_w = msg_len * UI_GLYPH_W;
    inner_w = content_w > btn_w ? content_w : btn_w;
    modal_w = inner_w + 2 * margin;
    client_h = margin + UI_GLYPH_H + gap + btn_h + margin;

    modal = win_create_modal(modal_w, client_h, title);
    if (!modal)
    {
        return;
    }
    if (!modal->canvas)
    {
        win_modal_result(modal, 0);
        return;
    }

    cvs = modal->canvas;
    ui_panel_init(&panel, cvs, 0xFF2D2D2D);
    ui_label_init(&label, (int16_t)margin, (int16_t)margin,
                  message ? message : "", 0xFFCCCCCC);
    ui_panel_add(&panel, &label);

    ui_button_init(&button,
                   (int16_t)((cvs->w - btn_w) / 2),
                   (int16_t)(cvs->h - margin - btn_h),
                   btn_w, btn_h, "OK", _alert_ok_click, &done);
    ui_panel_add(&panel, &button);
    ui_panel_draw(&panel);

    self = task_current();
    while (!done)
    {
        event_t ev;

        if (modal->modal_done)
        {
            break;
        }
        ev = event_poll(&self->events);
        if (ev.type == EV_NONE)
        {
            task_sleep();
            continue;
        }
        if (ev.type == EV_KEY_PRESS
            && (ev.key.scancode == SC_ESCAPE || ev.key.scancode == SC_ENTER))
        {
            done = 1;
            continue;
        }
        ui_panel_handle_event(&panel, &ev);
        ui_panel_draw(&panel);
    }

    win_modal_result(modal, 0);
}
