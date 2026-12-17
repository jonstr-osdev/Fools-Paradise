/*************************************************************************************//*
/
/ JON-STR 03-26-2026
/  - Window Manager -- data structures and API declarations
/  - WM runs as a dedicated task (ADR-U11)
/  - Windows are IPC-created (ADR-U10)
/
*//*************************************************************************************/

#ifndef WM_H
#define WM_H

#include <stdint.h>
#include <stdbool.h>
#include "video/font_scale.h"

typedef struct canvas canvas_t;     /* forward decl */
typedef struct task   task_t;       /* forward decl */

/* ---- window flags ---- */

#define WF_FOCUSED          0x0001
#define WF_MAXIMIZED        0x0002
#define WF_VISIBLE          0x0004
#define WF_FULLSCREEN       0x0008
#define WF_MINIMIZED        0x0010
#define WF_ALWAYS_ON_TOP    0x0020

#define WF_CAN_CLOSE        0x0040
#define WF_CAN_MINIMIZE     0x0080
#define WF_CAN_MAXIMIZE     0x0100
#define WF_RESIZABLE        0x0200
#define WF_DRAGGABLE        0x0400
#define WF_CAN_PIN_TOPMOST  0x0800
#define WF_CLOSE_REQUESTED  0x1000
#define WF_CONTENT_SCALABLE 0x2000
#define WF_MODAL            0x4000
#define WF_CONFIRM_CLOSE    0x8000

#define WF_MODE_MASK        (WF_MINIMIZED | WF_MAXIMIZED | WF_FULLSCREEN)

/* ---- dimension constants ---- */

#define WM_CHROME_HPAD 4
#define WM_CHROME_VPAD 2

#define TITLE_BAR_H   (FONT_CELL_H + WM_CHROME_VPAD * 2)
#define WIN_MIN_W     (20 * FONT_CELL_W)
#define WIN_MIN_H     (5 * (FONT_CELL_H + 4) + TITLE_BAR_H)
#define CASCADE_X     FONT_CELL_W
#define CASCADE_Y     (FONT_CELL_H + 4)

/* ---- WM IPC message codes ---- */

#define MSG_WM_CREATE_WINDOW       1
#define MSG_WM_DESTROY_WINDOW      2
#define MSG_WM_FOCUS_WINDOW        3
#define MSG_WM_RESIZE_WINDOW       4
#define MSG_WM_CREATE_MODAL_WINDOW 5
#define MSG_WM_MOVE_WINDOW         6
#define MSG_WM_SET_TOPMOST         7
#define MSG_WM_WINDOW_CREATED      100
#define MSG_WM_WINDOW_DESTROYED    101
#define MSG_WM_WINDOW_RESIZED      102
#define MSG_WM_WINDOW_ACK          103
#define MSG_WM_CLOSE_REQUEST       104

/* ---- resize edge bitmask ---- */

#define EDGE_LEFT   0x01
#define EDGE_RIGHT  0x02
#define EDGE_TOP    0x04
#define EDGE_BOTTOM 0x08
#define EDGE_GRAB   6

/* ---- per-window text cursor state (used by wprintf / win_putchar) ---- */

typedef struct {
    uint32_t col;           /* current column (char units) */
    uint32_t row;           /* current row    (char units) */
    uint32_t fg;            /* text foreground ARGB (0 = default white) */
    uint32_t bg;            /* text background ARGB (0 = default black) */
} win_text_state_t;

/* ---- window_t ---- */

typedef struct window {
    uint32_t       id;
    char           title[32];
    uint16_t       x, y;           /* screen position */
    uint16_t       w, h;           /* total size (including title bar) */
    uint16_t       min_w, min_h;   /* minimum dimensions */
    uint16_t       normal_x, normal_y, normal_w, normal_h;
    canvas_t      *canvas;         /* client area canvas */
    canvas_t      *deco;           /* title bar decoration canvas */
    uint32_t       owner_task_id;  /* task that requested this window */
    uint16_t       flags;
    int16_t        z_order;
    int64_t        modal_result;   /* result value set by win_modal_result() */
    uint8_t        modal_done;     /* 1 when modal has been dismissed */
    win_text_state_t text;         /* wprintf text cursor state */
    struct window *next;           /* linked list in wm_state_t */
    uint64_t       focus_rank;
    uint64_t       cycle_rank;
    uint16_t       pre_minimize_mode;
} window_t;

/* ---- drag / resize state ---- */

typedef struct {
    int            active;
    window_t      *target;
    int16_t        offset_x, offset_y;
} drag_state_t;

typedef struct {
    int            active;
    window_t      *target;
    uint8_t        edge;           /* bitmask: 1=left, 2=right, 4=top, 8=bottom */
    int16_t        start_x, start_y;
    uint16_t       orig_x, orig_y, orig_w, orig_h;
} resize_state_t;

/* ---- wm_state_t ---- */

typedef struct {
    window_t      *window_list;    /* head of window linked list */
    window_t      *focus;          /* currently focused window */
    uint32_t       window_count;
    uint32_t       next_id;
    uint16_t       cascade_x, cascade_y; /* next cascade position */
    uint16_t       screen_w, screen_h;
    int32_t        mouse_x, mouse_y;   /* last known mouse position */
    drag_state_t   drag;
    resize_state_t resize;
} wm_state_t;

/* ---- public API ---- */

void       wm_init(uint16_t screen_w, uint16_t screen_h);
void       wm_entry(void);

window_t  *wm_create(uint32_t owner_task_id, uint16_t w, uint16_t h);
window_t  *wm_create_modal(uint32_t owner_task_id, uint16_t w, uint16_t h,
                           const char *title);
void       wm_destroy(window_t *win);
void       wm_destroy_for_task(uint32_t task_id);

void       wm_move(window_t *win, uint16_t x, uint16_t y);
void       wm_resize(window_t *win, uint16_t w, uint16_t h);
void       wm_focus(window_t *win);

window_t  *wm_find(uint32_t id);
window_t  *wm_hit_test(int32_t x, int32_t y);

void       wm_render_decorations(window_t *win);
bool       wm_get_client_border(const canvas_t *c, uint32_t *out_color);
window_t  *wm_get_focused(void);
void       wm_maximize_toggle(window_t *win);
void       wm_minimize(window_t *win);
void       wm_restore(window_t *win);
void       wm_fullscreen(window_t *win);
void       wm_set_always_on_top(window_t *win, int enabled);
void       wm_set_title(window_t *win, const char *title);
int        wm_should_close(window_t *win);
void       wm_destroy_for_task_except(uint32_t task_id, window_t *keep);
void       wm_focus_next(void);
uint16_t   wm_get_width(void);
uint16_t   wm_get_height(void);

#endif /* WM_H */
