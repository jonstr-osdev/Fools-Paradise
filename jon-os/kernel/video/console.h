#ifndef CONSOLE_H
#define CONSOLE_H

#include <stdint.h>
#include "video/color.h"
#include "video/canvas.h"

/* call once after VBE info is known */
void con_init(uint8_t *fb, uint16_t pitch, uint16_t width, uint16_t height);

/* retarget console rendering to a canvas buffer (call after heap init) */
void con_set_canvas(canvas_t *canvas);

void con_clear(void);
void con_putchar(char c);
void con_puts(const char *s);

/* colored output */
void con_set_fg(color_t fg);
void con_set_bg(color_t bg);
color_t con_get_fg(void);
color_t con_get_bg(void);
void con_putchar_color(char c, color_t fg, color_t bg);
void con_puts_color(const char *s, color_t fg);

/* cursor access -- shell uses these for line editing */
uint32_t con_get_cx(void);
uint32_t con_get_cy(void);
void con_set_cursor(uint32_t cx, uint32_t cy);
void con_hide_cursor(void);
uint32_t con_get_cols(void);
uint32_t con_get_rows(void);

/* redraw a range of chars on the current row (for inline editing) */
void con_redraw_row_from(uint32_t col, const char *buf, uint32_t len);

/* clear from column to end of current row */
void con_clear_row_from(uint32_t col);

/* direct live-screen row helpers for C64-style editing & multi-line blocks */
/* Opaque source identities travel with rows through the scrollback ring. */
void con_bind_source(uint32_t row, uint64_t source);
uint64_t con_source_at(uint32_t row);
bool con_typed_at(uint32_t row, uint32_t col);
bool con_row_edited_at(uint32_t row);
int  con_abs_row_count(void);
int  con_vis_to_abs(uint32_t vis_row);
uint32_t con_read_abs_row(int abs_row, char *out, uint32_t max_len,
                          uint64_t *out_src, bool *out_edited);
void con_rebind_abs_source(int start_abs, int end_abs, uint32_t new_id);
bool con_jump_to_source(uint32_t id, uint32_t line, uint32_t col);
uint32_t con_read_row(uint32_t row, char *out, uint32_t max_len);
void     con_draw_row_at(uint32_t row, uint32_t col, const char *buf, uint32_t len);
void     con_clear_row(uint32_t row);
void     con_row_insert_char(uint32_t row, uint32_t col, char ch, color_t fg, color_t bg);
void     con_row_delete_char(uint32_t row, uint32_t col);

/* blinking block caret -- call from compositor task */
void con_caret_tick(void);
void con_render(void);
void con_tick(void);

/* return caret pixel rect + color if visible (for compositor overlay) */
int  con_get_caret_rect(uint32_t *px, uint32_t *py, uint32_t *w, uint32_t *h,
                        uint32_t *color);

/* reserve top rows for status bar; text starts below them */
void con_set_reserved_top(uint32_t rows);

/* render string at absolute screen row (bypasses con_top offset) */
void con_bar_text(uint32_t col, uint32_t abs_row, const char *s,
                  color_t fg, color_t bg);

/* scrollback viewport -- scroll through output history */
void     con_scroll_back(uint32_t lines);
void     con_scroll_fwd(uint32_t lines);
uint32_t con_get_sb_offset(void);

/* framebuffer access -- direct pixel operations for Paradise programs */
uint8_t  *con_get_fb(void);           /* raw framebuffer pointer (32bpp ARGB) */
uint16_t  con_get_pitch(void);        /* bytes per scanline */
uint16_t  con_get_screen_width(void); /* screen width in pixels */
uint16_t  con_get_screen_height(void);/* screen height in pixels */
void      fb_pixel(uint32_t x, uint32_t y, uint32_t argb);
void      fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t argb);

#endif /* CONSOLE_H */
