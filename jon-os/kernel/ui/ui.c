/*************************************************************************************//*
/
/ JON-STR 2026
/  - UI widget library implementation
/  - Label, Button, TextInput, ListBox widgets
/  - Panel manages focus, event dispatch, and rendering
/
*//*************************************************************************************/

#include "ui/ui.h"
#include "video/canvas.h"
#include "video/color.h"
#include "drivers/keyboard.h"
#include "stdlib/string.h"
#include "stdlib/stdlib.h"
#include "stdlib/stdio.h"

_Static_assert(sizeof(((ui_widget_t *)0)->slider) <= sizeof(((ui_widget_t *)0)->textinput),
               "slider fits inside existing ui_widget_t union");

/* ---- default colors ---- */
#define UI_COL_BORDER       COLOR_RGB(0x66, 0x66, 0x66)
#define UI_COL_FOCUS_BORDER COLOR_RGB(0x44, 0x88, 0xFF)
#define UI_COL_BTN_BG       COLOR_RGB(0x44, 0x44, 0x44)
#define UI_COL_BTN_FG       COL_WHITE
#define UI_COL_INPUT_BG     COLOR_RGB(0x1A, 0x1A, 0x1A)
#define UI_COL_INPUT_FG     COL_WHITE
#define UI_COL_SEL_BG       COLOR_RGB(0x33, 0x66, 0xCC)
#define UI_COL_SEL_FG       COL_WHITE
#define UI_COL_CURSOR       COL_WHITE
#define UI_COL_READONLY_FG  COLOR_RGB(0x88, 0xAA, 0xDD)

/* ==================================================================== */
/*  hit test                                                             */
/* ==================================================================== */

static int _hit(ui_widget_t *w, int16_t mx, int16_t my)
{
    return mx >= w->x && mx < w->x + w->w &&
           my >= w->y && my < w->y + w->h;
}

/* ==================================================================== */
/*  draw helpers                                                         */
/* ==================================================================== */

static void _draw_label(canvas_t *c, ui_widget_t *w, uint32_t panel_bg)
{
    canvas_text_px(c, (uint32_t)w->x, (uint32_t)w->y, w->label.text,
                   w->label.fg, panel_bg);
}

static void _draw_button(canvas_t *c, ui_widget_t *w)
{
    uint32_t border = w->focused ? UI_COL_FOCUS_BORDER : UI_COL_BORDER;

    canvas_fill_rect(c, (uint32_t)w->x, (uint32_t)w->y,
                     w->w, w->h, w->button.bg);
    canvas_rect(c, (uint32_t)w->x, (uint32_t)w->y,
                w->w, w->h, border);

    uint16_t tw = (uint16_t)(strlen(w->button.text) * UI_GLYPH_W);
    int16_t tx = w->x + (int16_t)((w->w - tw) / 2);
    int16_t ty = w->y + (int16_t)((w->h - UI_GLYPH_H) / 2);
    if (tx < w->x + UI_BORDER_WIDTH)
    {
        tx = w->x + UI_BORDER_WIDTH;
    }
    canvas_text_px(c, (uint32_t)tx, (uint32_t)ty, w->button.text,
                   w->button.fg, w->button.bg);
}

static void _draw_textinput(canvas_t *c, ui_widget_t *w)
{
    uint32_t border = w->focused ? UI_COL_FOCUS_BORDER : UI_COL_BORDER;

    canvas_fill_rect(c, (uint32_t)w->x, (uint32_t)w->y,
                     w->w, w->h, w->textinput.bg);
    canvas_rect(c, (uint32_t)w->x, (uint32_t)w->y,
                w->w, w->h, border);

    uint16_t inner_w = w->w - 2 * UI_BORDER_WIDTH - 2 * UI_PAD;
    uint16_t vis_chars = inner_w / UI_GLYPH_W;
    uint16_t text_x = (uint16_t)w->x + UI_BORDER_WIDTH + UI_PAD;
    uint16_t text_y = (uint16_t)w->y + UI_BORDER_WIDTH + UI_PAD;

    const char *buf = w->textinput.buf;
    uint16_t scroll = w->textinput.scroll;
    int has_ro = w->textinput.readonly_end > w->textinput.readonly_start;
    for (uint16_t i = 0; i < vis_chars && (scroll + i) < w->textinput.len; i++)
    {
        uint16_t idx = scroll + i;
        uint32_t fg = w->textinput.fg;
        if (has_ro && idx >= w->textinput.readonly_start && idx < w->textinput.readonly_end)
        {
            fg = UI_COL_READONLY_FG;
        }
        canvas_glyph_px(c, text_x + i * UI_GLYPH_W, text_y,
                (uint8_t)buf[idx], fg, w->textinput.bg);
    }

    if (w->focused)
    {
        uint16_t cur_x = text_x + (w->textinput.cursor - scroll) * UI_GLYPH_W;
        if (cur_x < (uint16_t)w->x + w->w - UI_BORDER_WIDTH)
        {
            canvas_vline(c, cur_x, text_y, UI_GLYPH_H, UI_COL_CURSOR);
        }
    }
}

static void _draw_listbox(canvas_t *c, ui_widget_t *w)
{
    uint32_t border = w->focused ? UI_COL_FOCUS_BORDER : UI_COL_BORDER;

    canvas_fill_rect(c, (uint32_t)w->x, (uint32_t)w->y,
                     w->w, w->h, w->listbox.bg);
    canvas_rect(c, (uint32_t)w->x, (uint32_t)w->y,
                w->w, w->h, border);

    uint16_t row_x = (uint16_t)w->x + UI_BORDER_WIDTH + UI_PAD;
    uint16_t row_y = (uint16_t)w->y + UI_BORDER_WIDTH;
    uint16_t vis = w->listbox.visible_rows;
    uint16_t scroll = w->listbox.scroll;
    uint16_t row_w = w->w - 2 * UI_BORDER_WIDTH;

    for (uint16_t i = 0; i < vis && (scroll + i) < w->listbox.count; i++)
    {
        uint16_t idx = scroll + i;
        uint32_t fg = w->listbox.fg;
        uint32_t bg = w->listbox.bg;

        if (idx == (uint16_t)w->listbox.selected)
        {
            fg = w->listbox.sel_fg;
            bg = w->listbox.sel_bg;
            canvas_fill_rect(c, (uint32_t)w->x + UI_BORDER_WIDTH, row_y + i * UI_ROW_H,
                             row_w, UI_ROW_H, bg);
        }

        const char *item = w->listbox.items[idx];
        uint16_t max_chars = (row_w - 2 * UI_PAD) / UI_GLYPH_W;
        for (uint16_t j = 0; j < max_chars && item[j]; j++)
        {
            canvas_glyph_px(c, row_x + j * UI_GLYPH_W,
                            row_y + i * UI_ROW_H + UI_PAD / 2,
                            (uint8_t)item[j], fg, bg);
        }
    }
}

static void _draw_textarea(canvas_t *c, ui_widget_t *w)
{
    uint32_t border = w->focused ? UI_COL_FOCUS_BORDER : UI_COL_BORDER;

    canvas_fill_rect(c, (uint32_t)w->x, (uint32_t)w->y,
                     w->w, w->h, w->textarea.bg);
    canvas_rect(c, (uint32_t)w->x, (uint32_t)w->y,
                w->w, w->h, border);

    if (!w->textarea.text)
    {
        return;
    }

    uint16_t vis = w->textarea.visible_rows;
    uint16_t scroll = w->textarea.scroll;
    uint16_t max_chars = (w->w - 2 * UI_BORDER_WIDTH - 2 * UI_PAD) / UI_GLYPH_W;
    uint16_t text_x = (uint16_t)w->x + UI_BORDER_WIDTH + UI_PAD;
    uint16_t text_y = (uint16_t)w->y + UI_BORDER_WIDTH;

    const char *p = w->textarea.text;
    uint16_t line = 0;

    /* Skip to scroll position */
    while (*p && line < scroll)
    {
        if (*p == '\n')
        {
            line++;
        }
        p++;
    }

    /* Draw visible lines */
    for (uint16_t row = 0; row < vis && *p; row++)
    {
        uint16_t col = 0;
        while (*p && *p != '\n' && col < max_chars)
        {
            canvas_glyph_px(c, text_x + col * UI_GLYPH_W,
                            text_y + row * UI_ROW_H + UI_PAD / 2,
                            (uint8_t)*p, w->textarea.fg, w->textarea.bg);
            col++;
            p++;
        }
        /* Skip rest of line if longer than visible */
        while (*p && *p != '\n')
        {
            p++;
        }
        if (*p == '\n')
        {
            p++;
        }
    }
}

static void _draw_checkbox(canvas_t *c, ui_widget_t *w, uint32_t panel_bg)
{
    uint16_t box_sz = UI_GLYPH_H;
    uint16_t bx = (uint16_t)w->x;
    uint16_t by = (uint16_t)w->y;
    uint32_t border = w->focused ? UI_COL_FOCUS_BORDER : UI_COL_BORDER;

    if (w->checkbox.checked)
    {
        canvas_fill_rect(c, bx, by, box_sz, box_sz, UI_COL_SEL_BG);
        canvas_glyph_px(c, bx + (box_sz - UI_GLYPH_W) / 2,
                        by, (uint8_t)'X', COL_WHITE, UI_COL_SEL_BG);
    }
    else
    {
        canvas_fill_rect(c, bx, by, box_sz, box_sz, w->checkbox.bg);
    }
    canvas_rect(c, bx, by, box_sz, box_sz, border);

    uint16_t text_x = bx + box_sz + UI_PAD;
    canvas_text_px(c, text_x, by, w->checkbox.text,
                   w->checkbox.fg, panel_bg);
}

static void _draw_text_clipped(canvas_t *c, uint16_t x, uint16_t y, uint16_t max_w,
                               const char *str, uint32_t fg, uint32_t bg)
{
    if (!str || max_w < UI_GLYPH_W)
    {
        return;
    }

    uint16_t max_chars = max_w / UI_GLYPH_W;
    for (uint16_t i = 0; i < max_chars && str[i]; i++)
    {
        canvas_glyph_px(c, x + i * UI_GLYPH_W, y, (uint8_t)str[i], fg, bg);
    }
}

static void _slider_track_rect(const ui_widget_t *w, int16_t *tx, int16_t *ty,
                               uint16_t *tw, uint16_t *th)
{
    if (w->slider.orientation == UI_SLIDER_VERTICAL)
    {
        if (w->slider.label[0] != '\0' && w->h >= (uint16_t)(UI_GLYPH_H * 2 + 12))
        {
            uint16_t bar_w = w->w < 14 ? w->w : 14;
            *tx = (int16_t)(w->x + (int16_t)((w->w - bar_w) / 2));
            *ty = (int16_t)(w->y + UI_GLYPH_H + 2);
            *tw = bar_w;
            *th = (uint16_t)(w->h - UI_GLYPH_H * 2 - 4);
            return;
        }
        *tx = w->x;
        *ty = w->y;
        *tw = w->w;
        *th = w->h;
        return;
    }

    if (w->slider.label[0] != '\0' && w->h >= (uint16_t)(UI_GLYPH_H + 8))
    {
        *tx = w->x;
        *ty = (int16_t)(w->y + UI_GLYPH_H + 2);
        *tw = w->w;
        *th = (uint16_t)(w->h - UI_GLYPH_H - 2);
        return;
    }

    *tx = w->x;
    *ty = w->y;
    *tw = w->w;
    *th = w->h;
}

static void _draw_slider(canvas_t *c, ui_widget_t *w, uint32_t panel_bg)
{
    uint32_t border = w->focused ? UI_COL_FOCUS_BORDER : UI_COL_BORDER;
    int16_t tx = 0;
    int16_t ty = 0;
    uint16_t tw = 0;
    uint16_t th = 0;
    char vbuf[32];

    _slider_track_rect(w, &tx, &ty, &tw, &th);
    snprintf(vbuf, sizeof(vbuf), "%d%s", (int)w->slider.value, w->slider.suffix);

    if (w->slider.orientation == UI_SLIDER_VERTICAL)
    {
        if (w->slider.label[0] != '\0' && w->h >= (uint16_t)(UI_GLYPH_H * 2 + 12))
        {
            uint16_t lw = (uint16_t)(strlen(w->slider.label) * UI_GLYPH_W);
            uint16_t lx = (lw < w->w) ? (uint16_t)(w->x + (w->w - lw) / 2) : (uint16_t)w->x;
            _draw_text_clipped(c, lx, (uint16_t)w->y, w->w, w->slider.label,
                               w->slider.fg, panel_bg);

            uint16_t vw = (uint16_t)(strlen(vbuf) * UI_GLYPH_W);
            uint16_t vx = (vw < w->w) ? (uint16_t)(w->x + (w->w - vw) / 2) : (uint16_t)w->x;
            _draw_text_clipped(c, vx, (uint16_t)(w->y + w->h - UI_GLYPH_H), w->w,
                               vbuf, w->slider.fg, panel_bg);
        }

        if (tw >= 2 && th >= 2)
        {
            canvas_fill_rect(c, (uint32_t)tx, (uint32_t)ty, tw, th, w->slider.bg);
            canvas_rect(c, (uint32_t)tx, (uint32_t)ty, tw, th, border);

            uint16_t inner_h = (uint16_t)(th - 2);
            uint16_t fill_h = 0;
            int64_t span = (int64_t)w->slider.max - (int64_t)w->slider.min;
            if (span > 0 && inner_h > 0)
            {
                int64_t off = (int64_t)w->slider.value - (int64_t)w->slider.min;
                if (off < 0)
                {
                    off = 0;
                }
                if (off > span)
                {
                    off = span;
                }
                fill_h = (uint16_t)((off * (int64_t)inner_h) / span);
            }

            if (fill_h > 0 && tw > 2)
            {
                uint32_t fy = (uint32_t)(ty + th - 1 - fill_h);
                canvas_fill_rect(c, (uint32_t)(tx + 1), fy, (uint32_t)(tw - 2), fill_h,
                                 w->slider.fill_col);
            }

            if (tw > 2 && inner_h >= 2)
            {
                int32_t thumb_y = (int32_t)(ty + th - 1 - fill_h);
                if (thumb_y < ty + 1)
                {
                    thumb_y = ty + 1;
                }
                if (thumb_y > ty + th - 3)
                {
                    thumb_y = ty + th - 3;
                }
                canvas_fill_rect(c, (uint32_t)(tx + 1), (uint32_t)thumb_y,
                                 (uint32_t)(tw - 2), 2, COL_WHITE);
            }
        }
        return;
    }

    if (w->slider.label[0] != '\0' && w->h >= (uint16_t)(UI_GLYPH_H + 8))
    {
        uint16_t vw = (uint16_t)(strlen(vbuf) * UI_GLYPH_W);
        uint16_t vx = (vw < w->w) ? (uint16_t)(w->x + w->w - vw) : (uint16_t)w->x;
        if (vx > (uint16_t)w->x + UI_GLYPH_W)
        {
            uint16_t lbl_max = (uint16_t)(vx - (uint16_t)w->x - UI_PAD);
            _draw_text_clipped(c, (uint16_t)w->x, (uint16_t)w->y, lbl_max,
                               w->slider.label, UI_COL_READONLY_FG, panel_bg);
        }
        _draw_text_clipped(c, vx, (uint16_t)w->y,
                           (uint16_t)(w->x + w->w - vx), vbuf, w->slider.fg, panel_bg);
    }

    if (tw >= 2 && th >= 2)
    {
        canvas_fill_rect(c, (uint32_t)tx, (uint32_t)ty, tw, th, w->slider.bg);
        canvas_rect(c, (uint32_t)tx, (uint32_t)ty, tw, th, border);

        uint16_t inner_w = (uint16_t)(tw - 2);
        uint16_t fill_w = 0;
        int64_t span = (int64_t)w->slider.max - (int64_t)w->slider.min;
        if (span > 0 && inner_w > 0)
        {
            int64_t off = (int64_t)w->slider.value - (int64_t)w->slider.min;
            if (off < 0)
            {
                off = 0;
            }
            if (off > span)
            {
                off = span;
            }
            fill_w = (uint16_t)((off * (int64_t)inner_w) / span);
        }

        if (fill_w > 0 && th > 2)
        {
            canvas_fill_rect(c, (uint32_t)(tx + 1), (uint32_t)(ty + 1),
                             fill_w, (uint32_t)(th - 2), w->slider.fill_col);
        }

        if (th > 2 && inner_w >= 2)
        {
            int32_t thumb_x = (int32_t)(tx + 1 + fill_w);
            if (thumb_x > tx + tw - 3)
            {
                thumb_x = tx + tw - 3;
            }
            canvas_fill_rect(c, (uint32_t)thumb_x, (uint32_t)(ty + 1),
                             2, (uint32_t)(th - 2), COL_WHITE);
        }
    }
}

/* ==================================================================== */
/*  textinput scroll management                                          */
/* ==================================================================== */

static void _ti_ensure_visible(ui_widget_t *w)
{
    uint16_t inner_w = w->w - 2 * UI_BORDER_WIDTH - 2 * UI_PAD;
    uint16_t vis = inner_w / UI_GLYPH_W;
    if (vis == 0)
    {
        vis = 1;
    }

    if (w->textinput.cursor < w->textinput.scroll)
    {
        w->textinput.scroll = w->textinput.cursor;
    }
    else if (w->textinput.cursor >= w->textinput.scroll + vis)
    {
        w->textinput.scroll = w->textinput.cursor - vis + 1;
    }
}

/* ==================================================================== */
/*  listbox scroll management                                            */
/* ==================================================================== */

static void _lb_ensure_visible(ui_widget_t *w)
{
    if (w->listbox.selected < 0)
    {
        return;
    }
    uint16_t sel = (uint16_t)w->listbox.selected;
    if (sel < w->listbox.scroll)
    {
        w->listbox.scroll = sel;
    }
    else if (sel >= w->listbox.scroll + w->listbox.visible_rows)
    {
        w->listbox.scroll = sel - w->listbox.visible_rows + 1;
    }
}

/* ==================================================================== */
/*  key handlers per widget type                                         */
/* ==================================================================== */

static int _ti_has_readonly(ui_widget_t *w)
{
    return w->textinput.readonly_end > w->textinput.readonly_start;
}

static int _ti_pos_in_readonly(ui_widget_t *w, uint16_t pos)
{
    return _ti_has_readonly(w) &&
           pos >= w->textinput.readonly_start &&
           pos < w->textinput.readonly_end;
}

static int _key_textinput(ui_widget_t *w, const ev_key_t *k)
{
    uint8_t sc = k->scancode;
    char ch = k->ascii;

    if (sc == SC_LEFT_ARROW)
    {
        if (w->textinput.cursor > 0)
        {
            w->textinput.cursor--;
            _ti_ensure_visible(w);
        }
        return 1;
    }
    if (sc == SC_RIGHT_ARROW)
    {
        if (w->textinput.cursor < w->textinput.len)
        {
            w->textinput.cursor++;
            _ti_ensure_visible(w);
        }
        return 1;
    }
    if (sc == SC_HOME)
    {
        w->textinput.cursor = 0;
        _ti_ensure_visible(w);
        return 1;
    }
    if (sc == SC_END)
    {
        w->textinput.cursor = w->textinput.len;
        _ti_ensure_visible(w);
        return 1;
    }
    if (sc == SC_BACKSPACE)
    {
        if (w->textinput.cursor > 0)
        {
            if (_ti_pos_in_readonly(w, w->textinput.cursor - 1))
            {
                return 1;
            }
            memmove(&w->textinput.buf[w->textinput.cursor - 1],
                    &w->textinput.buf[w->textinput.cursor],
                    w->textinput.len - w->textinput.cursor);
            w->textinput.cursor--;
            w->textinput.len--;
            w->textinput.buf[w->textinput.len] = '\0';
            if (_ti_has_readonly(w) && w->textinput.cursor < w->textinput.readonly_start)
            {
                w->textinput.readonly_start--;
                w->textinput.readonly_end--;
            }
            _ti_ensure_visible(w);
        }
        return 1;
    }
    if (sc == SC_DELETE)
    {
        if (w->textinput.cursor < w->textinput.len)
        {
            if (_ti_pos_in_readonly(w, w->textinput.cursor))
            {
                return 1;
            }
            memmove(&w->textinput.buf[w->textinput.cursor],
                    &w->textinput.buf[w->textinput.cursor + 1],
                    w->textinput.len - w->textinput.cursor - 1);
            w->textinput.len--;
            w->textinput.buf[w->textinput.len] = '\0';
            if (_ti_has_readonly(w) && w->textinput.cursor < w->textinput.readonly_start)
            {
                w->textinput.readonly_start--;
                w->textinput.readonly_end--;
            }
        }
        return 1;
    }

    if (ch >= 0x20 && ch <= 0x7E && w->textinput.len < w->textinput.max_len)
    {
        if (_ti_has_readonly(w) &&
            w->textinput.cursor > w->textinput.readonly_start &&
            w->textinput.cursor < w->textinput.readonly_end)
        {
            return 1;
        }
        memmove(&w->textinput.buf[w->textinput.cursor + 1],
                &w->textinput.buf[w->textinput.cursor],
                w->textinput.len - w->textinput.cursor);
        w->textinput.buf[w->textinput.cursor] = ch;
        w->textinput.cursor++;
        w->textinput.len++;
        w->textinput.buf[w->textinput.len] = '\0';
        if (_ti_has_readonly(w) && (w->textinput.cursor - 1) <= w->textinput.readonly_start)
        {
            w->textinput.readonly_start++;
            w->textinput.readonly_end++;
        }
        _ti_ensure_visible(w);
        return 1;
    }

    return 0;
}

static int _key_listbox(ui_widget_t *w, const ev_key_t *k)
{
    uint8_t sc = k->scancode;

    if (sc == SC_UP_ARROW)
    {
        if (w->listbox.selected > 0)
        {
            w->listbox.selected--;
            _lb_ensure_visible(w);
            if (w->listbox.on_select)
            {
                w->listbox.on_select(w, w->listbox.ctx);
            }
        }
        return 1;
    }
    if (sc == SC_DOWN_ARROW)
    {
        if (w->listbox.selected < w->listbox.count - 1)
        {
            w->listbox.selected++;
            _lb_ensure_visible(w);
            if (w->listbox.on_select)
            {
                w->listbox.on_select(w, w->listbox.ctx);
            }
        }
        return 1;
    }
    if (sc == SC_HOME)
    {
        if (w->listbox.count > 0)
        {
            w->listbox.selected = 0;
            _lb_ensure_visible(w);
            if (w->listbox.on_select)
            {
                w->listbox.on_select(w, w->listbox.ctx);
            }
        }
        return 1;
    }
    if (sc == SC_END)
    {
        if (w->listbox.count > 0)
        {
            w->listbox.selected = w->listbox.count - 1;
            _lb_ensure_visible(w);
            if (w->listbox.on_select)
            {
                w->listbox.on_select(w, w->listbox.ctx);
            }
        }
        return 1;
    }

    return 0;
}

static int _key_button(ui_widget_t *w, const ev_key_t *k)
{
    if (k->scancode == SC_ENTER || k->ascii == ' ')
    {
        if (w->button.on_click)
        {
            w->button.on_click(w, w->button.ctx);
        }
        return 1;
    }
    return 0;
}

static int _key_textarea(ui_widget_t *w, const ev_key_t *k)
{
    uint8_t sc = k->scancode;

    if (sc == SC_UP_ARROW)
    {
        if (w->textarea.scroll > 0)
        {
            w->textarea.scroll--;
        }
        return 1;
    }
    if (sc == SC_DOWN_ARROW)
    {
        if (w->textarea.scroll + w->textarea.visible_rows < w->textarea.total_lines)
        {
            w->textarea.scroll++;
        }
        return 1;
    }
    if (sc == SC_HOME)
    {
        w->textarea.scroll = 0;
        return 1;
    }
    if (sc == SC_END)
    {
        if (w->textarea.total_lines > w->textarea.visible_rows)
        {
            w->textarea.scroll = w->textarea.total_lines - w->textarea.visible_rows;
        }
        return 1;
    }

    return 0;
}

static void _checkbox_toggle(ui_widget_t *w)
{
    w->checkbox.checked = !w->checkbox.checked;
    if (w->checkbox.on_toggle)
    {
        w->checkbox.on_toggle(w, w->checkbox.ctx);
    }
}

static int _key_checkbox(ui_widget_t *w, const ev_key_t *k)
{
    if (k->scancode == SC_ENTER || k->ascii == ' ')
    {
        _checkbox_toggle(w);
        return 1;
    }
    return 0;
}

static void _slider_apply_value(ui_widget_t *w, int32_t raw, int notify)
{
    int32_t lo = w->slider.min;
    int32_t hi = w->slider.max;
    int32_t step = w->slider.step > 0 ? w->slider.step : 1;

    if (raw < lo)
    {
        raw = lo;
    }
    if (raw > hi)
    {
        raw = hi;
    }

    int64_t off = (int64_t)raw - (int64_t)lo;
    if (step > 1)
    {
        off = ((off + (int64_t)step / 2) / (int64_t)step) * (int64_t)step;
    }

    int64_t snapped = (int64_t)lo + off;
    if (snapped < (int64_t)lo)
    {
        snapped = (int64_t)lo;
    }
    if (snapped > (int64_t)hi)
    {
        snapped = (int64_t)hi;
    }

    int32_t next_val = (int32_t)snapped;
    if (next_val != w->slider.value)
    {
        w->slider.value = next_val;
        if (notify && w->slider.on_change)
        {
            w->slider.on_change(w, w->slider.ctx);
        }
    }
}

static int32_t _slider_pos_to_value(const ui_widget_t *w, int16_t mx, int16_t my)
{
    int16_t tx = 0;
    int16_t ty = 0;
    uint16_t tw = 0;
    uint16_t th = 0;
    int64_t span = (int64_t)w->slider.max - (int64_t)w->slider.min;

    if (span <= 0)
    {
        return w->slider.min;
    }

    _slider_track_rect(w, &tx, &ty, &tw, &th);

    if (w->slider.orientation == UI_SLIDER_VERTICAL)
    {
        if (th <= 2)
        {
            return w->slider.min;
        }
        int32_t inner_h = (int32_t)(th - 2);
        int32_t rel = (int32_t)(ty + th - 2) - (int32_t)my;
        if (rel <= 0)
        {
            return w->slider.min;
        }
        if (rel >= inner_h)
        {
            return w->slider.max;
        }
        return (int32_t)((int64_t)w->slider.min + ((int64_t)rel * span + (int64_t)(inner_h / 2)) / (int64_t)inner_h);
    }

    if (tw <= 2)
    {
        return w->slider.min;
    }
    int32_t inner_w = (int32_t)(tw - 2);
    int32_t rel = (int32_t)mx - (int32_t)(tx + 1);
    if (rel <= 0)
    {
        return w->slider.min;
    }
    if (rel >= inner_w)
    {
        return w->slider.max;
    }
    return (int32_t)((int64_t)w->slider.min + ((int64_t)rel * span + (int64_t)(inner_w / 2)) / (int64_t)inner_w);
}

static int _key_slider(ui_widget_t *w, const ev_key_t *k)
{
    uint8_t sc = k->scancode;
    int32_t delta = w->slider.step > 0 ? w->slider.step : 1;

    if (k->modifiers & MOD_SHIFT)
    {
        delta *= 5;
    }

    if (sc == SC_HOME)
    {
        _slider_apply_value(w, w->slider.min, 1);
        return 1;
    }
    if (sc == SC_END)
    {
        _slider_apply_value(w, w->slider.max, 1);
        return 1;
    }

    if (w->slider.orientation == UI_SLIDER_VERTICAL)
    {
        if (sc == SC_UP_ARROW)
        {
            _slider_apply_value(w, w->slider.value + delta, 1);
            return 1;
        }
        if (sc == SC_DOWN_ARROW)
        {
            _slider_apply_value(w, w->slider.value - delta, 1);
            return 1;
        }
    }
    else
    {
        if (sc == SC_RIGHT_ARROW)
        {
            _slider_apply_value(w, w->slider.value + delta, 1);
            return 1;
        }
        if (sc == SC_LEFT_ARROW)
        {
            _slider_apply_value(w, w->slider.value - delta, 1);
            return 1;
        }
    }

    return 0;
}

/* ==================================================================== */
/*  mouse handlers                                                       */
/* ==================================================================== */

static int _mouse_textinput(ui_widget_t *w, int16_t mx)
{
    uint16_t text_x = (uint16_t)w->x + 1 + UI_PAD;
    int16_t rel = mx - (int16_t)text_x;
    uint16_t col = 0;
    if (rel > 0)
    {
        col = (uint16_t)rel / UI_GLYPH_W;
    }
    uint16_t pos = w->textinput.scroll + col;
    if (pos > w->textinput.len)
    {
        pos = w->textinput.len;
    }
    w->textinput.cursor = pos;
    return 1;
}

static int _mouse_listbox(ui_widget_t *w, int16_t my)
{
    int16_t rel = my - w->y - 1;
    if (rel < 0)
    {
        return 0;
    }
    uint16_t vis_rows = (w->h > 2) ? (uint16_t)((w->h - 2) / UI_ROW_H) : 1;
    uint16_t row = (uint16_t)rel / UI_ROW_H;
    if (row >= vis_rows)
    {
        return 1;
    }
    uint16_t idx = w->listbox.scroll + row;
    if (idx < w->listbox.count)
    {
        w->listbox.selected = (int16_t)idx;
        if (w->listbox.on_select)
        {
            w->listbox.on_select(w, w->listbox.ctx);
        }
    }
    return 1;
}

/* ==================================================================== */
/*  panel API                                                            */
/* ==================================================================== */

void ui_panel_init(ui_panel_t *p, canvas_t *canvas, uint32_t bg)
{
    p->canvas  = canvas;
    p->widgets = (0);
    p->focus   = (0);
    p->bg      = bg;
}

void ui_panel_add(ui_panel_t *p, ui_widget_t *w)
{
    w->next = (0);
    if (!p->widgets)
    {
        p->widgets = w;
    }
    else
    {
        ui_widget_t *tail = p->widgets;
        while (tail->next)
        {
            tail = tail->next;
        }
        tail->next = w;
    }

    if (!p->focus && w->focusable && w->enabled && w->visible)
    {
        p->focus = w;
        w->focused = 1;
    }
}

void ui_panel_focus_next(ui_panel_t *p)
{
    if (!p->focus)
    {
        return;
    }
    ui_widget_t *start = p->focus->next ? p->focus->next : p->widgets;
    ui_widget_t *cur = start;
    while (cur)
    {
        if (cur->focusable && cur->enabled && cur->visible && cur != p->focus)
        {
            p->focus->focused = 0;
            p->focus = cur;
            cur->focused = 1;
            return;
        }
        cur = cur->next;
        if (!cur)
        {
            cur = p->widgets;
        }
        if (cur == start)
        {
            break;
        }
    }
}

void ui_panel_focus_prev(ui_panel_t *p)
{
    if (!p->focus)
    {
        return;
    }
    ui_widget_t *prev = (0);
    ui_widget_t *last_focusable = (0);
    for (ui_widget_t *cur = p->widgets; cur; cur = cur->next)
    {
        if (cur->focusable && cur->enabled && cur->visible)
        {
            if (cur == p->focus)
            {
                if (prev)
                {
                    p->focus->focused = 0;
                    p->focus = prev;
                    prev->focused = 1;
                    return;
                }
            }
            prev = cur;
            last_focusable = cur;
        }
    }
    if (last_focusable && last_focusable != p->focus)
    {
        p->focus->focused = 0;
        p->focus = last_focusable;
        last_focusable->focused = 1;
    }
}

int ui_panel_handle_event(ui_panel_t *p, const event_t *ev)
{
    if (ev->type == EV_FOCUS_LOST)
    {
        if (p->focus && p->focus->type == UI_SLIDER)
        {
            p->focus->slider.dragging = 0;
        }
        return 0;
    }

    if (ev->type == EV_KEY_PRESS)
    {
        const ev_key_t *k = &ev->key;

        if (k->scancode == SC_TAB)
        {
            if (k->modifiers & MOD_SHIFT)
            {
                ui_panel_focus_prev(p);
            }
            else
            {
                ui_panel_focus_next(p);
            }
            return 1;
        }

        if (p->focus && p->focus->enabled)
        {
            switch (p->focus->type)
            {
                case UI_TEXTINPUT: return _key_textinput(p->focus, k);
                case UI_LISTBOX:   return _key_listbox(p->focus, k);
                case UI_BUTTON:    return _key_button(p->focus, k);
                case UI_TEXTAREA:  return _key_textarea(p->focus, k);
                case UI_CHECKBOX:  return _key_checkbox(p->focus, k);
                case UI_SLIDER:    return _key_slider(p->focus, k);
                case UI_LABEL:     break;
            }
        }
    }

    if (ev->type == EV_MOUSE_SCROLL && p->focus && p->focus->enabled)
    {
        int8_t delta = ev->mouse_scroll.delta;

        if (p->focus->type == UI_LISTBOX && p->focus->listbox.count > 0)
        {
            uint16_t max_scroll = 0;
            if (p->focus->listbox.count > p->focus->listbox.visible_rows)
            {
                max_scroll = p->focus->listbox.count - p->focus->listbox.visible_rows;
            }
            if (delta > 0 && p->focus->listbox.scroll > 0)
            {
                p->focus->listbox.scroll--;
                return 1;
            }
            if (delta < 0 && p->focus->listbox.scroll < max_scroll)
            {
                p->focus->listbox.scroll++;
                return 1;
            }
            return 0;
        }
        if (p->focus->type == UI_TEXTAREA)
        {
            if (delta > 0 && p->focus->textarea.scroll > 0)
            {
                p->focus->textarea.scroll--;
                return 1;
            }
            if (delta < 0 && p->focus->textarea.scroll + p->focus->textarea.visible_rows
                < p->focus->textarea.total_lines)
            {
                p->focus->textarea.scroll++;
                return 1;
            }
            return 0;
        }
        if (p->focus->type == UI_SLIDER)
        {
            int32_t step = p->focus->slider.step > 0 ? p->focus->slider.step : 1;
            _slider_apply_value(p->focus, p->focus->slider.value + (int32_t)delta * step, 1);
            return 1;
        }
    }

    if (ev->type == EV_MOUSE_MOVE)
    {
        if (p->focus && p->focus->enabled && p->focus->type == UI_SLIDER &&
            p->focus->slider.dragging)
        {
            int16_t mx = (int16_t)(ev->mouse_move.x - (int32_t)p->canvas->x);
            int16_t my = (int16_t)(ev->mouse_move.y - (int32_t)p->canvas->y);
            _slider_apply_value(p->focus, _slider_pos_to_value(p->focus, mx, my), 1);
            return 1;
        }
        return 0;
    }

    if (ev->type == EV_MOUSE_BUTTON && !ev->mouse_button.pressed)
    {
        if (ev->mouse_button.button == 0 && p->focus && p->focus->type == UI_SLIDER &&
            p->focus->slider.dragging)
        {
            p->focus->slider.dragging = 0;
            return 1;
        }
        return 0;
    }

    if (ev->type == EV_MOUSE_BUTTON && ev->mouse_button.pressed)
    {
        if (p->focus && p->focus->type == UI_SLIDER)
        {
            p->focus->slider.dragging = 0;
        }

        int16_t mx = ev->mouse_button.x - (int16_t)p->canvas->x;
        int16_t my = ev->mouse_button.y - (int16_t)p->canvas->y;

        for (ui_widget_t *w = p->widgets; w; w = w->next)
        {
            if (!w->visible || !w->enabled || !_hit(w, mx, my))
            {
                continue;
            }

            if (w->focusable && w != p->focus)
            {
                if (p->focus)
                {
                    p->focus->focused = 0;
                }
                p->focus = w;
                w->focused = 1;
            }

            switch (w->type)
            {
                case UI_BUTTON:
                    if (w->button.on_click)
                    {
                        w->button.on_click(w, w->button.ctx);
                    }
                    return 1;
                case UI_TEXTINPUT:
                    _mouse_textinput(w, mx);
                    return 1;
                case UI_LISTBOX:
                    _mouse_listbox(w, my);
                    return 1;
                case UI_CHECKBOX:
                    _checkbox_toggle(w);
                    return 1;
                case UI_SLIDER:
                    if (ev->mouse_button.button == 0)
                    {
                        w->slider.dragging = 1;
                        _slider_apply_value(w, _slider_pos_to_value(w, mx, my), 1);
                    }
                    return 1;
                case UI_LABEL:
                case UI_TEXTAREA:
                    break;
            }
        }
    }

    return 0;
}

void ui_panel_draw(ui_panel_t *p)
{
    canvas_clear(p->canvas, p->bg);

    for (ui_widget_t *w = p->widgets; w; w = w->next)
    {
        if (!w->visible)
        {
            continue;
        }

        switch (w->type)
        {
            case UI_LABEL:     _draw_label(p->canvas, w, p->bg);   break;
            case UI_BUTTON:    _draw_button(p->canvas, w);         break;
            case UI_TEXTINPUT: _draw_textinput(p->canvas, w);      break;
            case UI_LISTBOX:   _draw_listbox(p->canvas, w);        break;
            case UI_TEXTAREA:  _draw_textarea(p->canvas, w);       break;
            case UI_CHECKBOX:  _draw_checkbox(p->canvas, w, p->bg); break;
            case UI_SLIDER:    _draw_slider(p->canvas, w, p->bg);   break;
        }
    }

    canvas_present(p->canvas);
}

/* ==================================================================== */
/*  widget init functions                                                */
/* ==================================================================== */

void ui_label_init(ui_widget_t *w, int16_t x, int16_t y,
                   const char *text, uint32_t fg)
{
    memset(w, 0, sizeof(*w));
    w->type      = UI_LABEL;
    w->x         = x;
    w->y         = y;
    w->visible   = 1;
    w->enabled   = 1;
    w->focusable = 0;
    strncpy(w->label.text, text, sizeof(w->label.text) - 1);
    w->label.fg  = fg;
    w->w = (uint16_t)(strlen(w->label.text) * UI_GLYPH_W);
    w->h = UI_GLYPH_H;
}

void ui_button_init(ui_widget_t *w, int16_t x, int16_t y,
                    uint16_t bw, uint16_t bh, const char *text,
                    ui_callback_fn on_click, void *ctx)
{
    memset(w, 0, sizeof(*w));
    w->type            = UI_BUTTON;
    w->x               = x;
    w->y               = y;
    w->w               = bw;
    w->h               = bh;
    w->visible         = 1;
    w->enabled         = 1;
    w->focusable       = 1;
    strncpy(w->button.text, text, sizeof(w->button.text) - 1);
    w->button.fg       = UI_COL_BTN_FG;
    w->button.bg       = UI_COL_BTN_BG;
    w->button.on_click = on_click;
    w->button.ctx      = ctx;
}

void ui_textinput_init(ui_widget_t *w, int16_t x, int16_t y,
                       uint16_t ti_w, uint16_t max_len)
{
    memset(w, 0, sizeof(*w));
    w->type              = UI_TEXTINPUT;
    w->x                 = x;
    w->y                 = y;
    w->w                 = ti_w;
    w->h                 = 2 * UI_BORDER_WIDTH + 2 * UI_PAD + UI_GLYPH_H;
    w->visible           = 1;
    w->enabled           = 1;
    w->focusable         = 1;
    w->textinput.max_len = max_len < 255 ? max_len : 255;
    w->textinput.fg      = UI_COL_INPUT_FG;
    w->textinput.bg      = UI_COL_INPUT_BG;
}

void ui_listbox_init(ui_widget_t *w, int16_t x, int16_t y,
                     uint16_t lw, uint16_t lh)
{
    memset(w, 0, sizeof(*w));
    w->type                  = UI_LISTBOX;
    w->x                     = x;
    w->y                     = y;
    w->w                     = lw;
    w->h                     = lh;
    w->visible               = 1;
    w->enabled               = 1;
    w->focusable             = 1;
    w->listbox.selected      = -1;
    w->listbox.visible_rows  = (lh - 2 * UI_BORDER_WIDTH) / UI_ROW_H;
    w->listbox.fg            = UI_COL_INPUT_FG;
    w->listbox.bg            = UI_COL_INPUT_BG;
    w->listbox.sel_fg        = UI_COL_SEL_FG;
    w->listbox.sel_bg        = UI_COL_SEL_BG;
}

/* ==================================================================== */
/*  textinput helpers                                                    */
/* ==================================================================== */

void ui_textinput_set_text(ui_widget_t *w, const char *text)
{
    if (w->type != UI_TEXTINPUT)
    {
        return;
    }
    strncpy(w->textinput.buf, text, w->textinput.max_len);
    w->textinput.buf[w->textinput.max_len] = '\0';
    w->textinput.len = (uint16_t)strlen(w->textinput.buf);
    w->textinput.cursor = w->textinput.len;
    w->textinput.scroll = 0;
    _ti_ensure_visible(w);
}

const char *ui_textinput_get_text(ui_widget_t *w)
{
    if (w->type != UI_TEXTINPUT)
    {
        return "";
    }
    return w->textinput.buf;
}

void ui_textinput_set_readonly_span(ui_widget_t *w, uint16_t start, uint16_t end)
{
    if (w->type != UI_TEXTINPUT)
    {
        return;
    }
    w->textinput.readonly_start = start;
    w->textinput.readonly_end   = end;
}

/* ==================================================================== */
/*  listbox helpers                                                      */
/* ==================================================================== */

void ui_listbox_set_items(ui_widget_t *w, const char **items, uint16_t count)
{
    if (w->type != UI_LISTBOX)
    {
        return;
    }
    w->listbox.items    = items;
    w->listbox.count    = count;
    w->listbox.selected = count > 0 ? 0 : -1;
    w->listbox.scroll   = 0;
}

int16_t ui_listbox_get_selected(ui_widget_t *w)
{
    if (w->type != UI_LISTBOX)
    {
        return -1;
    }
    return w->listbox.selected;
}

/* ==================================================================== */
/*  textarea init / set_text                                             */
/* ==================================================================== */

static uint16_t _ta_count_lines(const char *text)
{
    if (!text || !*text)
    {
        return 0;
    }
    uint16_t n = 1;
    while (*text)
    {
        if (*text == '\n')
        {
            n++;
        }
        text++;
    }
    return n;
}

void ui_textarea_init(ui_widget_t *w, int16_t x, int16_t y,
                      uint16_t tw, uint16_t th)
{
    memset(w, 0, sizeof(*w));
    w->type           = UI_TEXTAREA;
    w->x              = x;
    w->y              = y;
    w->w              = tw;
    w->h              = th;
    w->visible        = 1;
    w->enabled        = 1;
    w->focusable      = 1;
    w->textarea.fg    = UI_COL_INPUT_FG;
    w->textarea.bg    = UI_COL_INPUT_BG;
    w->textarea.text  = (0);
    w->textarea.scroll = 0;
    w->textarea.visible_rows = (th - 2) / UI_ROW_H;
    w->textarea.total_lines  = 0;
}

void ui_textarea_set_text(ui_widget_t *w, const char *text)
{
    w->textarea.text = text;
    w->textarea.scroll = 0;
    w->textarea.total_lines = _ta_count_lines(text);
}

/* ==================================================================== */
/*  checkbox init / helpers                                              */
/* ==================================================================== */

void ui_checkbox_init(ui_widget_t *w, int16_t x, int16_t y,
                      const char *text, ui_callback_fn on_toggle, void *ctx)
{
    memset(w, 0, sizeof(*w));
    w->type              = UI_CHECKBOX;
    w->x                 = x;
    w->y                 = y;
    w->visible           = 1;
    w->enabled           = 1;
    w->focusable         = 1;
    strncpy(w->checkbox.text, text, sizeof(w->checkbox.text) - 1);
    w->checkbox.fg       = UI_COL_INPUT_FG;
    w->checkbox.bg       = UI_COL_INPUT_BG;
    w->checkbox.checked  = 0;
    w->checkbox.on_toggle = on_toggle;
    w->checkbox.ctx      = ctx;

    uint16_t box_sz = UI_GLYPH_H;
    w->w = (uint16_t)(box_sz + UI_PAD + strlen(text) * UI_GLYPH_W);
    w->h = (uint16_t)(UI_GLYPH_H + 2);
}

uint8_t ui_checkbox_is_checked(ui_widget_t *w)
{
    if (w->type != UI_CHECKBOX)
    {
        return 0;
    }
    return w->checkbox.checked;
}

void ui_checkbox_set_checked(ui_widget_t *w, uint8_t checked)
{
    if (!w || w->type != UI_CHECKBOX)
    {
        return;
    }
    w->checkbox.checked = checked ? 1 : 0;
}

void ui_label_set_text(ui_widget_t *w, const char *text)
{
    if (!w || w->type != UI_LABEL)
    {
        return;
    }
    strncpy(w->label.text, text ? text : "", sizeof(w->label.text) - 1);
    w->label.text[sizeof(w->label.text) - 1] = '\0';
    w->w = (uint16_t)(strlen(w->label.text) * UI_GLYPH_W);
}

void ui_button_set_text(ui_widget_t *w, const char *text)
{
    if (!w || w->type != UI_BUTTON)
    {
        return;
    }
    strncpy(w->button.text, text ? text : "", sizeof(w->button.text) - 1);
    w->button.text[sizeof(w->button.text) - 1] = '\0';
}

/* ==================================================================== */
/*  slider init / helpers                                                */
/* ==================================================================== */

void ui_slider_init(ui_widget_t *w, int16_t x, int16_t y,
                    uint16_t sw, uint16_t sh, uint8_t orientation)
{
    if (!w)
    {
        return;
    }
    memset(w, 0, sizeof(*w));
    w->type               = UI_SLIDER;
    w->x                  = x;
    w->y                  = y;
    w->w                  = sw;
    w->h                  = sh;
    w->visible            = 1;
    w->enabled            = 1;
    w->focusable          = 1;
    w->slider.min         = 0;
    w->slider.max         = 100;
    w->slider.value       = 0;
    w->slider.step        = 1;
    w->slider.orientation = (orientation == UI_SLIDER_VERTICAL)
                            ? UI_SLIDER_VERTICAL : UI_SLIDER_HORIZONTAL;
    w->slider.fg          = UI_COL_INPUT_FG;
    w->slider.bg          = UI_COL_INPUT_BG;
    w->slider.fill_col    = UI_COL_SEL_BG;
}

void ui_slider_set_range(ui_widget_t *w, int32_t min, int32_t max, int32_t step)
{
    if (!w || w->type != UI_SLIDER)
    {
        return;
    }
    if (max < min)
    {
        int32_t tmp = min;
        min = max;
        max = tmp;
    }
    if (step <= 0)
    {
        step = 1;
    }
    w->slider.min  = min;
    w->slider.max  = max;
    w->slider.step = step;
    _slider_apply_value(w, w->slider.value, 0);
}

void ui_slider_set_value(ui_widget_t *w, int32_t value)
{
    if (!w || w->type != UI_SLIDER)
    {
        return;
    }
    _slider_apply_value(w, value, 0);
}

int32_t ui_slider_get_value(ui_widget_t *w)
{
    if (!w || w->type != UI_SLIDER)
    {
        return 0;
    }
    return w->slider.value;
}

void ui_slider_set_label(ui_widget_t *w, const char *label, const char *suffix)
{
    if (!w || w->type != UI_SLIDER)
    {
        return;
    }
    strncpy(w->slider.label, label ? label : "", sizeof(w->slider.label) - 1);
    w->slider.label[sizeof(w->slider.label) - 1] = '\0';
    strncpy(w->slider.suffix, suffix ? suffix : "", sizeof(w->slider.suffix) - 1);
    w->slider.suffix[sizeof(w->slider.suffix) - 1] = '\0';
}

void ui_slider_set_callback(ui_widget_t *w, ui_callback_fn on_change, void *ctx)
{
    if (!w || w->type != UI_SLIDER)
    {
        return;
    }
    w->slider.on_change = on_change;
    w->slider.ctx       = ctx;
}

/* ==================================================================== */
/*  alloc helpers (MOSL cannot sizeof C types)                           */
/* ==================================================================== */

ui_widget_t *ui_widget_alloc(void)
{
    return (ui_widget_t *)calloc(1, sizeof(ui_widget_t));
}

void ui_widget_free(ui_widget_t *w)
{
    free(w);
}

ui_panel_t *ui_panel_alloc(void)
{
    return (ui_panel_t *)calloc(1, sizeof(ui_panel_t));
}

void ui_panel_free(ui_panel_t *p)
{
    free(p);
}
