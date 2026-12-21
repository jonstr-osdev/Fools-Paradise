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

/* ---- win_create / win_open / win_create_modal shared IPC helper ---- */

static window_t *_win_create_ipc(int64_t msg_code, uint32_t arg1_hi, int64_t arg2,
                                 bool bind_primary)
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

    int64_t arg1 = (int64_t)(((uint64_t)arg1_hi << 32) | (uint64_t)self->id);
    msg_post(wm, msg_code, arg1, arg2);

    /* yield-loop: wait for WM to reply with MSG_WM_WINDOW_CREATED */
    ev_msg_t reply;
    if (_win_wait_reply(self, MSG_WM_WINDOW_CREATED, 0, false, &reply) != 0)
    {
        return (0);
    }

    window_t *win = (window_t *)(uint64_t)reply.arg1;
    if (bind_primary && win && self->id != 1)
    {
        bool prev_dead = (self->window != (0) &&
                          ((self->window->flags & WF_CLOSE_REQUESTED) ||
                           !(self->window->flags & WF_VISIBLE)));
        if (self->window == (0) || self->window == win || prev_dead)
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
    }
    return win;
}

window_t *win_create(uint16_t w, uint16_t h)
{
    int64_t packed = ((int64_t)w << 16) | (int64_t)h;
    return _win_create_ipc(MSG_WM_CREATE_WINDOW, 0, packed, true);
}

/* ---- win_open (configurable position + WS_* style) ---- */

window_t *win_open(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t style)
{
    int64_t arg2 = (int64_t)(((uint64_t)x << 48) | ((uint64_t)y << 32) |
                             ((uint64_t)w << 16) | (uint64_t)h);
    return _win_create_ipc(MSG_WM_OPEN_WINDOW, style, arg2, true);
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

/* ---- shared WM IPC request wrapper ---- */

static bool _win_ipc_call(int64_t code, uint32_t win_id, int64_t arg2, int64_t wait_reply)
{
    task_t *self = task_current();
    task_t *wm = event_get_wm_task();
    if (!self || !wm || self == wm)
    {
        return false;
    }

    int64_t arg1;
    if (code == MSG_WM_FOCUS_WINDOW || code == MSG_WM_DESTROY_WINDOW)
    {
        arg1 = (int64_t)win_id;
        arg2 = (int64_t)self->id;
    }
    else
    {
        arg1 = ((int64_t)self->id << 32) | (int64_t)win_id;
    }

    msg_post(wm, code, arg1, arg2);
    if (wait_reply)
    {
        _win_wait_reply(self, wait_reply, win_id, true, (0));
    }
    return true;
}

/* ---- win_resize ---- */

void win_resize(window_t *win, uint16_t new_w, uint16_t new_h)
{
    if (!win)
    {
        return;
    }
    int64_t packed = ((int64_t)new_w << 16) | (int64_t)new_h;
    if (!_win_ipc_call(MSG_WM_RESIZE_WINDOW, win->id, packed, MSG_WM_WINDOW_RESIZED))
    {
        wm_resize(win, new_w, new_h);
    }
}

void win_move(window_t *win, uint16_t x, uint16_t y)
{
    if (!win)
    {
        return;
    }
    int64_t packed = ((int64_t)x << 16) | (int64_t)y;
    if (!_win_ipc_call(MSG_WM_MOVE_WINDOW, win->id, packed, MSG_WM_WINDOW_ACK))
    {
        wm_move(win, x, y);
    }
}

void win_focus(window_t *win)
{
    if (!win)
    {
        return;
    }
    if (!_win_ipc_call(MSG_WM_FOCUS_WINDOW, win->id, 0, MSG_WM_WINDOW_ACK))
    {
        wm_focus(win);
    }
}

void win_set_always_on_top(window_t *win, int enabled)
{
    if (!win)
    {
        return;
    }
    if (!_win_ipc_call(MSG_WM_SET_TOPMOST, win->id, (int64_t)enabled, MSG_WM_WINDOW_ACK))
    {
        wm_set_always_on_top(win, enabled);
    }
}

void win_set_mouse_capture(window_t *win, int enabled)
{
    if (!win && enabled)
    {
        return;
    }
    uint32_t win_id = win ? win->id : 0;
    if (!_win_ipc_call(MSG_WM_SET_MOUSE_CAPTURE, win_id, (int64_t)enabled, MSG_WM_WINDOW_ACK))
    {
        wm_set_mouse_capture(win, enabled);
    }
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
    if (!_win_ipc_call(MSG_WM_DESTROY_WINDOW, win_id, 0, MSG_WM_WINDOW_ACK))
    {
        wm_destroy(wm_find(win_id));
    }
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
    int64_t packed = ((int64_t)w << 16) | (int64_t)h;
    window_t *modal = _win_create_ipc(MSG_WM_CREATE_MODAL_WINDOW, 0, packed, false);
    if (modal && title)
    {
        wm_set_title(modal, title);
    }
    return modal;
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

/* ---- shared modal dialog helper (win_confirm / win_alert) ---- */

typedef struct {
    int  done;
    int  result;
    bool enter_closes;
} _dialog_ctx_t;

static void _dialog_yes_click(ui_widget_t *w, void *ctx)
{
    _dialog_ctx_t *d = (_dialog_ctx_t *)ctx;
    (void)w;
    d->result = 1;
    d->done = 1;
}

static void _dialog_dismiss_click(ui_widget_t *w, void *ctx)
{
    _dialog_ctx_t *d = (_dialog_ctx_t *)ctx;
    (void)w;
    d->done = 1;
}

static int _dialog_on_event(const event_t *ev, void *ctx)
{
    _dialog_ctx_t *d = (_dialog_ctx_t *)ctx;

    if (ev->type == EV_KEY_PRESS)
    {
        if (ev->key.scancode == SC_ESCAPE ||
            (d->enter_closes && ev->key.scancode == SC_ENTER))
        {
            d->done = 1;
            return 1;
        }
    }
    return 0;
}

static int _win_dialog(const char *title, const char *message, bool is_confirm)
{
    uint16_t margin = UI_PAD * 2;
    uint16_t gap    = UI_PAD;
    uint16_t msg_len = message ? (uint16_t)strlen(message) : 0;
    uint16_t content_w = (uint16_t)(msg_len * UI_GLYPH_W);
    uint16_t btn_yes_w = (uint16_t)(3 * UI_GLYPH_W + 2 * UI_GLYPH_W + 2);
    uint16_t btn_no_w  = (uint16_t)(2 * UI_GLYPH_W + 2 * UI_GLYPH_W + 2);
    uint16_t btn_h     = (uint16_t)(UI_GLYPH_H + 2 * UI_PAD + 2);
    uint16_t btns_w    = is_confirm ? (uint16_t)(btn_yes_w + gap + btn_no_w) : btn_no_w;
    uint16_t inner_w   = content_w > btns_w ? content_w : btns_w;
    uint16_t modal_w   = (uint16_t)(inner_w + 2 * margin);
    uint16_t client_h  = (uint16_t)(margin + UI_GLYPH_H + gap + btn_h + margin);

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

    _dialog_ctx_t ctx;
    ctx.done = 0;
    ctx.result = 0;
    ctx.enter_closes = !is_confirm;

    ui_panel_t  panel;
    ui_widget_t lbl;
    ui_widget_t btn_primary;
    ui_widget_t btn_secondary;

    ui_panel_init(&panel, cvs, 0xFF2D2D2D);
    ui_label_init(&lbl, (int16_t)margin, (int16_t)margin,
                  message ? message : "", 0xFFCCCCCC);
    ui_panel_add(&panel, &lbl);

    int16_t btn_y = (int16_t)(cvs->h - margin - btn_h);
    if (is_confirm)
    {
        int16_t btn_no_x  = (int16_t)(cvs->w - margin) - (int16_t)btn_no_w;
        int16_t btn_yes_x = btn_no_x - (int16_t)gap - (int16_t)btn_yes_w;

        ui_button_init(&btn_primary, btn_yes_x, btn_y, btn_yes_w, btn_h, "Yes",
                       _dialog_yes_click, &ctx);
        ui_panel_add(&panel, &btn_primary);

        ui_button_init(&btn_secondary, btn_no_x, btn_y, btn_no_w, btn_h, "No",
                       _dialog_dismiss_click, &ctx);
        ui_panel_add(&panel, &btn_secondary);
    }
    else
    {
        ui_button_init(&btn_primary, (int16_t)((cvs->w - btn_no_w) / 2), btn_y,
                       btn_no_w, btn_h, "OK", _dialog_dismiss_click, &ctx);
        ui_panel_add(&panel, &btn_primary);
    }

    ui_modal_run(modal, (0), &panel, &ctx.done, _dialog_on_event, (0), &ctx);

    return ctx.result ? 1 : 0;
}

/* ---- win_confirm ---- */

int win_confirm(const char *title, const char *message)
{
    return _win_dialog(title, message, true);
}

/* ---- win_alert ---- */

void win_alert(const char *title, const char *message)
{
    (void)_win_dialog(title, message, false);
}
