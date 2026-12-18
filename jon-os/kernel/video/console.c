/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - Framebuffer text console
/  - VESA 32bpp rendering with font16.h glyphs
/  - Scroll logic ported from bootable-barebones shell_scroll
/    (adapted from VGA text cells → pixel-row memcpy)
/
*//*************************************************************************************/

#include "video/console.h"
#include "proc/document.h"
#include "video/font_scale.h"
#include "video/canvas.h"
#include "video/compositor.h"
#include "video/win_api.h"
#include "video/wm.h"
#include "stdlib/string.h"
#include "stdlib/stdlib.h"
#include "task/task.h"
#include "arch/pit.h"
#include "arch/apic.h"
#include "arch/asm.h"

static canvas_t *_con_canvas;

static uint8_t  *g_fb;
static uint16_t  g_pitch;
static uint16_t  g_width;
static uint16_t  g_height;

static color_t  con_fg   = COL_LIGHT_GREY;   /* current foreground */
static color_t  con_bg   = COL_BLACK;        /* current background */

static uint32_t con_cx   = 0;               /* cursor column (glyphs) */
static uint32_t con_cy   = 0;               /* cursor row    (glyphs) */
static uint32_t con_cols = 0;               /* screen width  (glyphs) */
static uint32_t con_rows = 0;               /* screen height (glyphs) */
static uint32_t con_top  = 0;               /* reserved rows at top   */

/* ---- scrollback history ---- */

#define SB_MAX_COLS 512
#define SB_MAX_ROWS 512                      /* power of 2 for fast modulo */
#define CON_MAX_VISIBLE_ROWS 140             /* max visible rows (4096x2160 at 8x16) */
#define TAB_WIDTH   8

typedef struct {
    uint8_t  ch;
    bool typed; /* Set only by direct screen edits, never by program output. */
    color_t  fg;
    color_t  bg;
} sb_cell_t;

/* live text buffer -- ring of the visible rows; live_top is screen row 0 */
static sb_cell_t live_cells[SB_MAX_COLS * CON_MAX_VISIBLE_ROWS];
static uint32_t  live_top = 0;

/* what the canvas currently shows for each screen row (diffed by con_render) */
static sb_cell_t shown_cells[SB_MAX_COLS * CON_MAX_VISIBLE_ROWS];

/* scrollback ring */
static sb_cell_t sb_buf[SB_MAX_ROWS][SB_MAX_COLS];
static uint64_t live_source[CON_MAX_VISIBLE_ROWS];
static uint64_t sb_source[SB_MAX_ROWS];
static uint8_t  live_edited[CON_MAX_VISIBLE_ROWS];
static uint8_t  sb_edited[SB_MAX_ROWS];
static uint32_t  sb_write  = 0;             /* next write slot in ring  */
static uint32_t  sb_count  = 0;             /* total rows stored        */
static uint32_t  sb_offset = 0;             /* 0 = live, >0 = scrolled back */

void con_bind_source(uint32_t row, uint64_t source)
{
    if (row < con_rows)
    {
        uint32_t idx = (live_top + row) % con_rows;
        live_source[idx] = source;
        live_edited[idx] = 0;
    }
}

uint64_t con_source_at(uint32_t row)
{
    if (row >= con_rows)
    {
        return 0;
    }
    if (row < sb_offset)
    {
        return sb_source[(sb_write + SB_MAX_ROWS - sb_offset + row) % SB_MAX_ROWS];
    }
    return live_source[(live_top + row - sb_offset) % con_rows];
}

bool con_row_edited_at(uint32_t row)
{
    if (row >= con_rows)
    {
        return false;
    }
    if (row < sb_offset)
    {
        return sb_edited[(sb_write + SB_MAX_ROWS - sb_offset + row) % SB_MAX_ROWS] != 0;
    }
    return live_edited[(live_top + row - sb_offset) % con_rows] != 0;
}

static void _con_mark_view_edited(uint32_t row)
{
    if (row >= con_rows)
    {
        return;
    }
    if (row < sb_offset)
    {
        sb_edited[(sb_write + SB_MAX_ROWS - sb_offset + row) % SB_MAX_ROWS] = 1;
    }
    else
    {
        live_edited[(live_top + row - sb_offset) % con_rows] = 1;
    }
}

static inline sb_cell_t *live_row(uint32_t row)
{
    if (con_rows == 0)
    {
        return live_cells;
    }
    if (row >= con_rows)
    {
        row = con_rows - 1;
    }
    return &live_cells[((live_top + row) % con_rows) * SB_MAX_COLS];
}


/* ---- blinking block caret (C64 style) ---- */
/* The caret is NEVER drawn into the canvas buffer. The canvas always
   contains clean text content.  con_caret_tick() just tracks blink state
   and marks dirty rects.  The compositor overlays the caret block
   directly into hw_fb after compositing, via con_get_caret_rect(). */

#define CARET_BLINK_US  500000              /* 500 ms blink half-period */

static uint32_t caret_sx;                   /* tracked cursor column */
static uint32_t caret_sy;                   /* tracked cursor row    */
static int      caret_visible;              /* 1 if caret block should show */
static uint64_t caret_base_us;              /* timestamp of last blink reset */
static bool caret_hidden;
static volatile int caret_suppress;         /* set during scroll to block caret updates */


static int _suppress_wake = 0;

static struct {
    uint32_t x;
    uint32_t y;
    uint32_t w;
    uint32_t h;
    int      valid;
} _pending_dirty;

static inline void mark_dirty_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (!_con_canvas || w == 0 || h == 0)
    {
        return;
    }

    if (_suppress_wake)
    {
        uint32_t x2 = x + w;
        uint32_t y2 = y + h;

        if (!_pending_dirty.valid)
        {
            _pending_dirty.x = x;
            _pending_dirty.y = y;
            _pending_dirty.w = w;
            _pending_dirty.h = h;
            _pending_dirty.valid = 1;
            return;
        }

        uint32_t pending_x2 = _pending_dirty.x + _pending_dirty.w;
        uint32_t pending_y2 = _pending_dirty.y + _pending_dirty.h;

        if (x < _pending_dirty.x)
        {
            _pending_dirty.x = x;
        }
        if (y < _pending_dirty.y)
        {
            _pending_dirty.y = y;
        }
        if (x2 > pending_x2)
        {
            pending_x2 = x2;
        }
        if (y2 > pending_y2)
        {
            pending_y2 = y2;
        }

        _pending_dirty.w = pending_x2 - _pending_dirty.x;
        _pending_dirty.h = pending_y2 - _pending_dirty.y;
        return;
    }

    canvas_present_rect(_con_canvas, x, y, w, h);
}

static inline void flush_dirty(void)
{
    if (!_con_canvas)
    {
        return;
    }

    if (_pending_dirty.valid)
    {
        canvas_present_rect(_con_canvas,
                            _pending_dirty.x,
                            _pending_dirty.y,
                            _pending_dirty.w,
                            _pending_dirty.h);
        _pending_dirty.valid = 0;
        return;
    }

    canvas_present(_con_canvas);
}

static inline void mark_dirty(void)
{
    if (_con_canvas && !_suppress_wake)
    {
        flush_dirty();
    }
}


/* ---- low-level framebuffer helpers ---- */

/* fb_glyph_abs: render a glyph at ABSOLUTE screen cell (cx, cy_abs) */
static void fb_glyph_abs(uint32_t cx, uint32_t cy_abs, uint8_t ch, uint32_t fg, uint32_t bg)
{
    uint32_t px = cx * FONT_CELL_W;
    uint32_t py = cy_abs * FONT_CELL_H;

    font_blit_glyph_scaled((uint32_t *)g_fb, g_width, g_height,
                           g_pitch / sizeof(uint32_t), px, py, ch, fg, bg);

    mark_dirty_rect(px, py, FONT_CELL_W, FONT_CELL_H);
}

/* ---- deferred text rendering ----
   Output only updates cells (the model).  con_render() rasterizes the
   cells that differ from what the canvas shows.  First output after idle
   wakes the compositor immediately; bursts pace to 33 Hz via con_tick(). */

#define CON_FRAME_TICKS  3

static volatile int      _con_dirty;
static volatile uint32_t _last_frame_tick;

void con_tick(void)
{
    if (_con_dirty && (uint32_t)(apic_get_ticks() - _last_frame_tick) >= CON_FRAME_TICKS)
    {
        compositor_wake();
    }
}

static void _con_touch(void)
{
    if (!_con_dirty)
    {
        _con_dirty = 1;
        if ((uint32_t)(apic_get_ticks() - _last_frame_tick) >= CON_FRAME_TICKS)
        {
            compositor_wake();
        }
    }
}

static void fb_glyph(uint32_t cx, uint32_t cy, uint8_t ch, uint32_t fg, uint32_t bg)
{
    if (cy < con_rows && cx < SB_MAX_COLS)
    {
        con_bind_source(cy, 0);
        sb_cell_t *cell = &live_row(cy)[cx];
        cell->typed = false;
        cell->ch = ch;
        cell->fg = fg;
        cell->bg = bg;
        sb_offset = 0;
        _con_touch();
    }
}

static sb_cell_t *view_row(uint32_t r)
{
    if (r < sb_offset)
    {
        uint32_t ring_idx = (sb_write + SB_MAX_ROWS - sb_offset + r) % SB_MAX_ROWS;
        return sb_buf[ring_idx];
    }
    return live_row(r - sb_offset);
}

static int _cell_same(const sb_cell_t *a, const sb_cell_t *b)
{
    uint8_t ca = (a->ch < ' ') ? ' ' : a->ch;
    uint8_t cb = (b->ch < ' ') ? ' ' : b->ch;

    if (a->bg != b->bg || ca != cb)
    {
        return 0;
    }
    return ca == ' ' || a->fg == b->fg;
}

void con_render(void)
{
    if (!_con_dirty)
    {
        return;
    }
    _last_frame_tick = apic_get_ticks();
    _con_dirty = 0;

    uint32_t cols = (con_cols < SB_MAX_COLS) ? con_cols : SB_MAX_COLS;
    uint32_t cell_w = FONT_CELL_W;
    uint32_t cell_h = FONT_CELL_H;
    uint32_t x1 = 0xFFFFFFFF;
    uint32_t y1 = 0xFFFFFFFF;
    uint32_t x2 = 0;
    uint32_t y2 = 0;

    uint32_t selected = (uint32_t)(con_source_at(con_cy) >> 32);
    for (uint32_t r = 0; r < con_rows; r++)
    {
        const sb_cell_t *src = view_row(r);
        const u32 *strip = doc_strip(con_source_at(r), cell_h);
        bool marked = selected && (uint32_t)(con_source_at(r) >> 32) == selected;
        sb_cell_t *dst = &shown_cells[r * SB_MAX_COLS];

        for (uint32_t c = 0; c < cols; c++)
        {
            /* Highlight source extent without inserting characters into text. */
            sb_cell_t cell = src[c];
            if (!c && marked) { cell.bg = 0x006040; }
            bool preview = strip && (c+1)*cell_w <= DOC_W;
            if (!preview && _cell_same(&cell, &dst[c]))
            {
                continue;
            }

            uint32_t px = c * cell_w;
            uint32_t py = (r + con_top) * cell_h;
            uint8_t  glyph = (src[c].ch < ' ') ? ' ' : src[c].ch;

            font_blit_glyph_scaled((uint32_t *)g_fb, g_width, g_height,
                                   g_pitch / sizeof(uint32_t), px, py,
                                   glyph, cell.fg, cell.bg);
            dst[c] = cell;
            if (preview && px + cell_w <= g_width && py + cell_h <= g_height)
            {
                for (u32 y=0;y<cell_h;++y)
                    memcpy((u32 *)g_fb+(py+y)*(g_pitch/4)+px,strip+y*DOC_W+px,cell_w*4);
                dst[c].ch = 0xff; /* repaint the exposed cells after scroll */
            }

            if (px < x1)
            {
                x1 = px;
            }
            if (py < y1)
            {
                y1 = py;
            }
            if (px + cell_w > x2)
            {
                x2 = px + cell_w;
            }
            if (py + cell_h > y2)
            {
                y2 = py + cell_h;
            }
        }
    }

    if (x1 != 0xFFFFFFFF && _con_canvas)
    {
        canvas_present_rect(_con_canvas, x1, y1, x2 - x1, y2 - y1);
    }
}


/* ---- scroll: advance the live ring by one row ---- */

static void sb_save_top_row(void)
{
    uint32_t cols = (con_cols < SB_MAX_COLS) ? con_cols : SB_MAX_COLS;

    /* copy live row 0 into the scrollback ring */
    sb_source[sb_write] = live_source[live_top];
    sb_edited[sb_write] = live_edited[live_top];
    memcpy(sb_buf[sb_write], live_row(0), cols * sizeof(sb_cell_t));

    sb_write = (sb_write + 1) % SB_MAX_ROWS;
    if (sb_count < SB_MAX_ROWS)
    {
        sb_count++;
    }
}

static void con_scroll(void)
{
    caret_suppress = 1;

    /* save the top visible row into scrollback before it's lost */
    sb_save_top_row();

    /* the old top row becomes the new blank bottom row */
    uint32_t cols = (con_cols < SB_MAX_COLS) ? con_cols : SB_MAX_COLS;
    live_source[live_top] = 0;
    live_edited[live_top] = 0;
    live_top = (live_top + 1) % con_rows;
    for (uint32_t c = 0; c < cols; c++)
    {
        sb_cell_t *cell = &live_row(con_rows - 1)[c];
        cell->typed = false;
        cell->ch = ' ';
        cell->fg = COL_BLACK;
        cell->bg = COL_BLACK;
    }

    con_cy = con_rows - 1;

    caret_suppress = 0;

    _con_touch();
}


/* ---- public API ---- */

void con_init(uint8_t *fb, uint16_t pitch, uint16_t width, uint16_t height)
{
    g_fb     = fb;
    g_pitch  = pitch;
    g_width  = width;
    g_height = height;
    con_cols = width  / FONT_CELL_W;
    con_rows = height / FONT_CELL_H;
    if (con_cols > SB_MAX_COLS)
    {
        con_cols = SB_MAX_COLS;
    }
    if (con_rows > CON_MAX_VISIBLE_ROWS)
    {
        con_rows = CON_MAX_VISIBLE_ROWS;
    }
    live_top = 0;
    con_cx = 0;
    con_cy = 0;

}

void con_set_canvas(canvas_t *canvas)
{
    if (!canvas || !canvas->buf)
    {
        return;
    }
    _con_canvas = canvas;
    g_fb     = (uint8_t *)canvas->buf;
    g_pitch  = canvas->w * sizeof(uint32_t);
    g_width  = canvas->w;
    g_height = canvas->h;
}

void con_clear(void)
{
    uint32_t total = (uint32_t)g_pitch * g_height;
    memset(g_fb, 0, total);
    memset(live_source, 0, sizeof(live_source));
    memset(live_edited, 0, sizeof(live_edited));
    memset(live_cells, 0, sizeof(live_cells));
    memset(shown_cells, 0, sizeof(shown_cells));
    live_top = 0;
    sb_offset = 0;
    con_cx = 0;
    con_cy = 0;
    _con_dirty = 0;
    mark_dirty_rect(0, 0, g_width, g_height);
}

void con_putchar(char c)
{
    task_t *t = task_current();
    if (t)
    {
        task_sink_t *s = &t->sink[t->active_chan];
        if (s->emit)
        {
            s->emit(c);
            return;
        }
    }

    doc_capture(c);
    if (c == '\n') 
    {
        con_cx = 0;
        con_cy++;
    } 
    else if (c == '\b') 
    {
        if (con_cx > 0) 
        {
            con_cx--;
            fb_glyph(con_cx, con_cy, ' ', con_fg, con_bg);
        }
    } 
    else if (c == '\r') 
    {
        con_cx = 0;
    } 
    else if (c == '\t') 
    {
        con_cx = (con_cx + TAB_WIDTH) & ~(TAB_WIDTH - 1);
    } 
    else if (c >= ' ') 
    {
        fb_glyph(con_cx, con_cy, (uint8_t)c, con_fg, con_bg);
        con_cx++;
    }

    /* wrap at right edge */
    if (con_cx >= con_cols) 
    {
        con_cx = 0;
        con_cy++;
    }

    /* scroll when past bottom */
    if (con_cy >= con_rows)
    {
        con_scroll();
    }
}

void con_putchar_color(char c, color_t fg, color_t bg)
{
    color_t old_fg = con_fg;
    color_t old_bg = con_bg;
    con_fg = fg;
    con_bg = bg;
    con_putchar(c);
    con_fg = old_fg;
    con_bg = old_bg;
}

void con_puts(const char *s)
{
    if (!s)
    {
        return;
    }
    win_sink_begin();
    while (*s)
    {   
        con_putchar(*s++);
    }
    win_sink_end();
}

void con_puts_color(const char *s, color_t fg)
{
    if (!s)
    {
        return;
    }
    task_t *t = task_current();
    if (t && t->sink[t->active_chan].emit == win_sink_emit)
    {
        window_t *w = win_current();
        uint32_t old_wfg = w ? w->text.fg : 0;
        if (w)
        {
            w->text.fg = fg;
        }
        win_sink_begin();
        while (*s)
        {
            con_putchar(*s++);
        }
        win_sink_end();
        if (w)
        {
            w->text.fg = old_wfg;
        }
        return;
    }

    color_t old_fg = con_fg;
    con_fg = fg;
    while (*s)
    {
        con_putchar(*s++);
    }
    con_fg = old_fg;
}

void con_set_fg(color_t fg)
{
    con_fg = fg;
}

void con_set_bg(color_t bg)
{
    con_bg = bg;
}

color_t con_get_fg(void)
{
    return con_fg;
}

color_t con_get_bg(void)
{
    return con_bg;
}

uint32_t con_get_cx(void)
{
    return con_cx;
}

uint32_t con_get_cy(void)
{
    return con_cy;
}

uint32_t con_get_cols(void)
{
    return con_cols;
}

uint32_t con_get_rows(void)
{
    return con_rows;
}

void con_hide_cursor(void)
{
    caret_hidden = true;
}

void con_set_cursor(uint32_t cx, uint32_t cy)
{
    uint32_t old_cy = con_cy;
    caret_hidden = false;
    con_cx = cx;
    con_cy = cy;
    if (cy != old_cy && (con_source_at(cy) || con_source_at(old_cy)))
    {
        _con_touch();
    }
}

void con_redraw_row_from(uint32_t col, const char *buf, uint32_t len)
{
    if (!buf || con_cy >= con_rows)
    {
        return;
    }
    for (uint32_t i = 0; i < len && (col + i) < con_cols; i++)
    {
        fb_glyph(col + i, con_cy, (uint8_t)buf[i], con_fg, con_bg);
    }
}

void con_clear_row_from(uint32_t col)
{
    for (uint32_t i = col; i < con_cols; i++)
    {
        fb_glyph(i, con_cy, ' ', con_fg, con_bg);
    }
}

bool con_typed_at(uint32_t row, uint32_t col)
{
    return row < con_rows && col < con_cols && col < SB_MAX_COLS && view_row(row)[col].typed;
}

int con_abs_row_count(void)
{
    return (int)(sb_count + con_rows);
}

int con_vis_to_abs(uint32_t vis_row)
{
    return (int)sb_count - (int)sb_offset + (int)vis_row;
}

uint32_t con_read_abs_row(int abs_row, char *out, uint32_t max_len,
                          uint64_t *out_src, bool *out_edited)
{
    if (out_src)
    {
        *out_src = 0;
    }
    if (out_edited)
    {
        *out_edited = false;
    }
    if (!out || max_len == 0 || abs_row < 0 || abs_row >= (int)(sb_count + con_rows))
    {
        if (out && max_len > 0)
        {
            out[0] = '\0';
        }
        return 0;
    }

    const sb_cell_t *r;
    if ((uint32_t)abs_row < sb_count)
    {
        uint32_t ring_idx = (sb_write + SB_MAX_ROWS - sb_count + (uint32_t)abs_row) % SB_MAX_ROWS;
        r = sb_buf[ring_idx];
        if (out_src)
        {
            *out_src = sb_source[ring_idx];
        }
        if (out_edited)
        {
            *out_edited = sb_edited[ring_idx] != 0;
        }
    }
    else
    {
        uint32_t live_idx = (uint32_t)abs_row - sb_count;
        uint32_t slot = (live_top + live_idx) % con_rows;
        r = &live_cells[slot * SB_MAX_COLS];
        if (out_src)
        {
            *out_src = live_source[slot];
        }
        if (out_edited)
        {
            *out_edited = live_edited[slot] != 0;
        }
    }

    uint32_t cols = (con_cols < SB_MAX_COLS) ? con_cols : SB_MAX_COLS;
    uint32_t end = cols;
    while (end > 0 && r[end - 1].ch <= ' ')
    {
        end--;
    }

    uint32_t n = (end < max_len - 1) ? end : (max_len - 1);
    for (uint32_t i = 0; i < n; i++)
    {
        out[i] = (r[i].ch >= ' ') ? (char)r[i].ch : ' ';
    }
    out[n] = '\0';
    return n;
}

void con_rebind_abs_source(int start_abs, int end_abs, uint32_t new_id)
{
    int total = (int)(sb_count + con_rows);
    if (!new_id || start_abs < 0 || end_abs < start_abs || end_abs >= total)
    {
        return;
    }
    for (int abs_row = start_abs; abs_row <= end_abs; abs_row++)
    {
        uint32_t line = (uint32_t)(abs_row - start_abs);
        uint64_t tag = ((uint64_t)new_id << 32) | (line & 0xFFFFu);
        if ((uint32_t)abs_row < sb_count)
        {
            uint32_t ring_idx = (sb_write + SB_MAX_ROWS - sb_count + (uint32_t)abs_row) % SB_MAX_ROWS;
            sb_source[ring_idx] = tag;
            sb_edited[ring_idx] = 0;
        }
        else
        {
            uint32_t slot = (live_top + ((uint32_t)abs_row - sb_count)) % con_rows;
            live_source[slot] = tag;
            live_edited[slot] = 0;
        }
    }
}

bool con_jump_to_source(uint32_t id, uint32_t line, uint32_t col)
{
    if (!id || con_rows == 0)
    {
        return false;
    }
    int total = (int)(sb_count + con_rows);
    for (int abs_row = total - 1; abs_row >= 0; abs_row--)
    {
        uint64_t src = 0;
        if ((uint32_t)abs_row < sb_count)
        {
            uint32_t ring_idx = (sb_write + SB_MAX_ROWS - sb_count + (uint32_t)abs_row) % SB_MAX_ROWS;
            src = sb_source[ring_idx];
        }
        else
        {
            uint32_t slot = (live_top + ((uint32_t)abs_row - sb_count)) % con_rows;
            src = live_source[slot];
        }
        if ((uint32_t)(src >> 32) == id && !(src & 0x80000000u) && (src & 0xFFFFu) == line)
        {
            int view_start = (int)sb_count - (int)sb_offset;
            if (abs_row < view_start)
            {
                sb_offset = sb_count - (uint32_t)abs_row;
                if (sb_offset > sb_count)
                {
                    sb_offset = sb_count;
                }
                view_start = (int)sb_count - (int)sb_offset;
                _con_touch();
            }
            else if (abs_row >= view_start + (int)con_rows)
            {
                int need_start = abs_row - (int)con_rows + 1;
                sb_offset = (need_start < (int)sb_count) ? (sb_count - (uint32_t)need_start) : 0;
                view_start = (int)sb_count - (int)sb_offset;
                _con_touch();
            }
            uint32_t vis_row = (uint32_t)(abs_row - view_start);
            if (col >= con_cols && con_cols > 0)
            {
                col = con_cols - 1;
            }
            con_set_cursor(col, vis_row);
            return true;
        }
    }
    return false;
}

uint32_t con_read_row(uint32_t row, char *out, uint32_t max_len)
{
    if (!out || max_len == 0 || row >= con_rows)
    {
        if (out && max_len > 0)
        {
            out[0] = '\0';
        }
        return 0;
    }

    uint32_t cols = (con_cols < SB_MAX_COLS) ? con_cols : SB_MAX_COLS;
    const sb_cell_t *r = view_row(row);
    uint32_t end = cols;

    while (end > 0 && r[end - 1].ch <= ' ')
    {
        end--;
    }

    uint32_t n = (end < max_len - 1) ? end : (max_len - 1);
    for (uint32_t i = 0; i < n; i++)
    {
        out[i] = (r[i].ch >= ' ') ? (char)r[i].ch : ' ';
    }
    out[n] = '\0';
    return n;
}

void con_draw_row_at(uint32_t row, uint32_t col, const char *buf, uint32_t len)
{
    if (row >= con_rows || !buf)
    {
        return;
    }
    for (uint32_t i = 0; i < len && (col + i) < con_cols; i++)
    {
        fb_glyph(col + i, row, (uint8_t)buf[i], con_fg, con_bg);
    }
}

void con_clear_row(uint32_t row)
{
    if (row >= con_rows)
    {
        return;
    }
    for (uint32_t i = 0; i < con_cols; i++)
    {
        fb_glyph(i, row, ' ', con_fg, con_bg);
    }
}

void con_row_insert_char(uint32_t row, uint32_t col, char ch, color_t fg, color_t bg)
{
    uint32_t cols = (con_cols < SB_MAX_COLS) ? con_cols : SB_MAX_COLS;
    if (row >= con_rows || col >= cols)
    {
        return;
    }
    sb_cell_t *r = view_row(row);
    for (uint32_t c = cols - 1; c > col; c--)
    {
        r[c] = r[c - 1];
    }
    r[col].typed = true;
    r[col].ch = (uint8_t)ch;
    r[col].fg = fg;
    r[col].bg = bg;
    _con_mark_view_edited(row);
    _con_touch();
}

void con_row_delete_char(uint32_t row, uint32_t col)
{
    uint32_t cols = (con_cols < SB_MAX_COLS) ? con_cols : SB_MAX_COLS;
    if (row >= con_rows || col >= cols)
    {
        return;
    }
    sb_cell_t *r = view_row(row);
    for (uint32_t c = col; c + 1 < cols; c++)
    {
        r[c] = r[c + 1];
    }
    r[cols - 1].typed = false;
    r[cols - 1].ch = ' ';
    r[cols - 1].fg = con_fg;
    r[cols - 1].bg = con_bg;
    _con_mark_view_edited(row);
    _con_touch();
}


/* ---- blinking block caret -- called from compositor task ---- */
/* No pixel manipulation here.  We just track blink state and mark
   dirty rects.  The compositor draws the caret into hw_fb after
   compositing via con_get_caret_rect(). */

void con_caret_tick(void)
{
    uint64_t now = pit_timestamp_us();

    if (caret_suppress)
    {
        return;
    }

    int should_show = (((now - caret_base_us) / CARET_BLINK_US) & 1) == 0;
    int changed = 0;

    /* cursor moved? */
    if (caret_sx != con_cx || caret_sy != con_cy)
    {
        /* mark old position dirty so compositor erases stale caret */
        if (caret_visible)
        {
            compositor_mark_dirty((uint16_t)(caret_sx * FONT_CELL_W),
                                  (uint16_t)((caret_sy + con_top) * FONT_CELL_H),
                                  FONT_CELL_W, FONT_CELL_H);
        }

        caret_sx = con_cx;
        caret_sy = con_cy;
        caret_base_us = now;
        should_show = 1;
        changed = 1;
    }

    if (caret_hidden)
    {
        should_show = 0;
    }

    /* blink toggle? */
    if (should_show != caret_visible)
    {
        caret_visible = should_show;
        changed = 1;
    }

    /* mark current position dirty so compositor overlays (or erases) caret */
    if (changed)
    {
        compositor_mark_dirty((uint16_t)(caret_sx * FONT_CELL_W),
                              (uint16_t)((caret_sy + con_top) * FONT_CELL_H),
                              FONT_CELL_W, FONT_CELL_H);
    }
}

int con_get_caret_rect(uint32_t *px, uint32_t *py, uint32_t *w, uint32_t *h,
                       uint32_t *color)
{
    if (!caret_visible || caret_sy >= con_rows || caret_sx >= con_cols)
    {
        return 0;
    }
    *px    = caret_sx * FONT_CELL_W;
    *py    = (caret_sy + con_top) * FONT_CELL_H;
    *w     = FONT_CELL_W;
    *h     = FONT_CELL_H;
    *color = con_fg;
    return 1;
}

void con_set_reserved_top(uint32_t rows)
{
    con_top  = rows;
    con_rows = g_height / FONT_CELL_H - rows;
    if (con_rows > CON_MAX_VISIBLE_ROWS)
    {
        con_rows = CON_MAX_VISIBLE_ROWS;
    }
    live_top = 0;
    con_cx   = 0;
    con_cy   = 0;
}

void con_bar_text(uint32_t col, uint32_t abs_row, const char *s, color_t fg, color_t bg)
{
    _suppress_wake++;
    while (*s && col < con_cols)
    {
        fb_glyph_abs(col, abs_row, (uint8_t)*s, fg, bg);
        col++;
        s++;
    }
    _suppress_wake--;
    mark_dirty();
}


/* ---- scrollback viewport ---- */

void con_scroll_back(uint32_t lines)
{
    if (sb_count == 0)
    {
        return;
    }

    sb_offset += lines;
    if (sb_offset > sb_count)
    {
        sb_offset = sb_count;
    }

    _con_touch();
}

/* ---- framebuffer access ---- */

uint8_t *con_get_fb(void)
{
    return g_fb;
}

uint16_t con_get_pitch(void)
{
    return g_pitch;
}

uint16_t con_get_screen_width(void)
{
    return g_width;
}

uint16_t con_get_screen_height(void)
{
    return g_height;
}

void fb_pixel(uint32_t x, uint32_t y, uint32_t argb)
{
    if (x < g_width && y < g_height)
    {
        uint32_t *row = (uint32_t *)(g_fb + y * g_pitch);
        row[x] = argb;
        mark_dirty_rect(x, y, 1, 1);
    }
}

void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t argb)
{
    if (x >= g_width || y >= g_height)
    {
        return;
    }
    if (x + w > g_width)
    {
        w = g_width  - x;
    }
    if (y + h > g_height)
    {
        h = g_height - y;
    }
    for (uint32_t row = y; row < y + h; row++)
    {
        uint32_t *px = (uint32_t *)(g_fb + row * g_pitch) + x;
        for (uint32_t col = 0; col < w; col++)
        {
            px[col] = argb;
        }
    }
    mark_dirty_rect(x, y, w, h);
}


uint32_t con_get_sb_offset(void)
{
    return sb_offset;
}

void con_scroll_fwd(uint32_t lines)
{
    if (sb_offset == 0)
    {
        return;
    }

    if (lines >= sb_offset)
    {
        sb_offset = 0;
    }
    else
    {
        sb_offset -= lines;
    }

    _con_touch();
}
