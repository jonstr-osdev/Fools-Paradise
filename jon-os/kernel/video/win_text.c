/*************************************************************************************//*
/
/ JON-STR 07-06-2026
/  - Window text output -- wprintf, win_putchar, win_puts, win_clear
/  - Direct canvas text rendering bypassing the task sink system
/  - Lets MOSL programs target output to any window_t they hold a pointer to
/
*//*************************************************************************************/

#include "video/win_api.h"
#include "video/wm.h"
#include "video/canvas.h"
#include "video/font_scale.h"
#include "video/color.h"
#include "task/task.h"
#include "lang/lang.h"
#include "stdlib/string.h"
#include "stdlib/printf_core.h"

#include <stdarg.h>

/* ==================================================================== */
/*  internal helpers                                                    */
/* ==================================================================== */

static void _win_scroll_up(canvas_t *cvs, u32 bg)
{
    u32 row_px = FONT_CELL_H;
    u32 stride = cvs->w;
    u32 total  = stride * cvs->h;
    u32 shift  = stride * row_px;

    if (shift >= total)
    {
        canvas_clear(cvs, bg);
        return;
    }

    memmove(cvs->buf, cvs->buf + shift, (total - shift) * sizeof(uint32_t));
    if (bg == 0)
    {
        memset(cvs->buf + (total - shift), 0, shift * sizeof(uint32_t));
    }
    else
    {
        for (u32 i = total - shift; i < total; i++)
        {
            cvs->buf[i] = bg;
        }
    }
    cvs->has_dirty = true;
    cvs->dirty_x = 0;
    cvs->dirty_y = 0;
    cvs->dirty_w = cvs->w;
    cvs->dirty_h = cvs->h;
}

static void _win_emit_char(window_t *win, canvas_t *cvs, char c)
{
    win_text_state_t *ts = &win->text;
    u32 fg   = ts->fg ? ts->fg : COL_WHITE;
    u32 bg   = ts->bg;
    u32 cols = cvs->w / FONT_CELL_W;
    u32 rows = cvs->h / FONT_CELL_H;

    if (cols == 0 || rows == 0)
    {
        return;
    }

    if (c == '\n')
    {
        ts->col = 0;
        ts->row++;
    }
    else if (c == '\b')
    {
        if (ts->col > 0)
        {
            ts->col--;
            canvas_glyph(cvs, ts->col, ts->row, ' ', fg, bg);
        }
    }
    else if (c == '\r')
    {
        ts->col = 0;
    }
    else if (c == '\t')
    {
        ts->col = (ts->col + 4) & ~3u;
    }
    else
    {
        if (ts->col >= cols)
        {
            ts->col = 0;
            ts->row++;
        }

        while (ts->row >= rows)
        {
            _win_scroll_up(cvs, bg);
            ts->row--;
        }

        canvas_glyph(cvs, ts->col, ts->row, (u8)c, fg, bg);
        ts->col++;
    }

    while (ts->row >= rows)
    {
        _win_scroll_up(cvs, bg);
        ts->row--;
    }
}

/* ---- printf emit callback ---- */

typedef struct {
    window_t *win;
    canvas_t *cvs;
} wprintf_ctx_t;

static void _wprintf_emit(char c, void *ctx)
{
    wprintf_ctx_t *wc = (wprintf_ctx_t *)ctx;
    _win_emit_char(wc->win, wc->cvs, c);
}

/* ==================================================================== */
/*  public API                                                          */
/* ==================================================================== */

void win_putchar(window_t *win, char c)
{
    if (!win || !win->canvas)
    {
        return;
    }
    _win_emit_char(win, win->canvas, c);
    canvas_present(win->canvas);
}

void win_puts(window_t *win, const char *s)
{
    if (!win || !win->canvas || !s)
    {
        return;
    }
    canvas_t *cvs = win->canvas;
    while (*s)
    {
        _win_emit_char(win, cvs, *s++);
    }
    canvas_present(cvs);
}

void win_printf(window_t *win, const char *fmt, ...)
{
    if (!win || !win->canvas)
    {
        return;
    }
    wprintf_ctx_t wc = { win, win->canvas };
    va_list args;
    va_start(args, fmt);
    format_core(_wprintf_emit, &wc, fmt, args);
    va_end(args);
    canvas_present(win->canvas);
}

void win_clear(window_t *win)
{
    if (!win || !win->canvas)
    {
        return;
    }
    canvas_clear(win->canvas, win->text.bg);
    win->text.col = 0;
    win->text.row = 0;
    canvas_present(win->canvas);
}

void win_set_text_fg(window_t *win, uint32_t fg)
{
    if (!win)
    {
        return;
    }
    win->text.fg = fg;
}

void win_set_text_bg(window_t *win, uint32_t bg)
{
    if (!win)
    {
        return;
    }
    win->text.bg = bg;
}

static uint32_t _vga_idx_to_col(uint8_t idx)
{
    static const uint32_t vga16[16] = {
        COL_BLACK, COL_BLUE, COL_GREEN, COL_CYAN,
        COL_RED, COL_PURPLE, COL_BROWN, COL_LIGHT_GREY,
        COL_DARK_GREY, COL_LIGHT_BLUE, COL_LIGHT_GREEN, COL_CYAN,
        COL_LIGHT_RED, COL_PURPLE, COL_YELLOW, COL_WHITE
    };
    return vga16[idx & 0x0F];
}

void win_sink_begin(void)
{
    task_t *t = task_current();
    if (t)
    {
        t->win_sink_batch_depth++;
    }
}

void win_sink_end(void)
{
    task_t *t = task_current();
    if (t && t->win_sink_batch_depth > 0)
    {
        t->win_sink_batch_depth--;
        if (t->win_sink_batch_depth == 0)
        {
            window_t *win = win_current();
            if (win && win->canvas && win->canvas->has_dirty)
            {
                canvas_present(win->canvas);
            }
        }
    }
}

void win_sink_emit(char c)
{
    task_t *t = task_current();
    window_t *win = win_current();
    if (!win || !win->canvas)
    {
        return;
    }

    u32 saved_fg = win->text.fg;
    if (t && saved_fg == 0)
    {
        u8 fg_idx = t->sink[t->active_chan].fg;
        if (fg_idx != 0)
        {
            win->text.fg = _vga_idx_to_col(fg_idx);
        }
    }
    _win_emit_char(win, win->canvas, c);
    win->text.fg = saved_fg;
    if (!t || t->win_sink_batch_depth == 0 || c == '\n')
    {
        canvas_present(win->canvas);
    }
}
