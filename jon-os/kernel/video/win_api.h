/*************************************************************************************//*
/
/ JON-STR 06-26-2026
/  - Window API -- high-level window functions exposed to MOSL
/  - Wraps WM IPC with blocking yield-loop pattern
/
*//*************************************************************************************/

#ifndef WIN_API_H
#define WIN_API_H

#include <stdint.h>

typedef struct window window_t;     /* forward decl */
typedef struct canvas canvas_t;     /* forward decl */

window_t *win_current(void);
window_t *win_create(uint16_t w, uint16_t h);
window_t *win_open(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t style);
canvas_t *win_canvas(window_t *win);
void      win_resize(window_t *win, uint16_t new_w, uint16_t new_h);
void      win_move(window_t *win, uint16_t x, uint16_t y);
void      win_focus(window_t *win);
void      win_set_always_on_top(window_t *win, int enabled);
void      win_set_mouse_capture(window_t *win, int enabled);
int       win_get_mouse_capture(window_t *win);
void      win_set_border(window_t *win, int enabled);
void      win_destroy(window_t *win);
void      win_destroy_id(uint32_t win_id);
void      win_set_title(window_t *win, const char *title);
int       win_should_close(window_t *win);
void      win_maximize(window_t *win);
void      win_fullscreen(window_t *win);
void      win_set_maximizable(window_t *win, int enabled);
void      win_set_resizable(window_t *win, int enabled);
window_t *win_create_modal(uint16_t w, uint16_t h, const char *title);
void      win_modal_result(window_t *modal, int64_t result);
int       win_confirm(const char *title, const char *message);
void      win_alert(const char *title, const char *message);

/* ---- window text output (win_text.c) ---- */
void      win_printf(window_t *win, const char *fmt, ...);
void      win_putchar(window_t *win, char c);
void      win_puts(window_t *win, const char *s);
void      win_clear(window_t *win);
void      win_set_text_fg(window_t *win, uint32_t fg);
void      win_set_text_bg(window_t *win, uint32_t bg);
void      win_sink_emit(char c);
void      win_sink_begin(void);
void      win_sink_end(void);

#endif /* WIN_API_H */
