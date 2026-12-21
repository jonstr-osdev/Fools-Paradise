/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Unified event system -- per-task ring buffer
/  - Tagged union shape adapted from bootable-barebones event.h
/  - No malloc: fixed-size ring embedded in each task_t
/  - Routing: events posted to "focused" task via event_post_focused()
/
*//*************************************************************************************/

#ifndef EVENT_H
#define EVENT_H

#include <stdint.h>
#include "util/ringbuf.h"

/* ---- event types ---- */

typedef enum {
    EV_NONE = 0,
    EV_KEY_PRESS,           /* key went down                    */
    EV_KEY_RELEASE,         /* key went up                      */
    EV_MOUSE_BUTTON,        /* button press / release           */
    EV_MOUSE_SCROLL,        /* scroll wheel delta               */
    EV_MOUSE_MOVE,          /* absolute + delta mouse position  */
    EV_MSG,                 /* inter-task message (IPC)         */
    EV_IRQ = 7,             /* hardware IRQ event (coalesced)   */
    EV_FOCUS_LOST = 8       /* focused task must clear input state */
} event_type_t;

/* ---- modifier flags (captured at ISR time, never racy) ---- */
#define MOD_CTRL   0x01
#define MOD_SHIFT  0x02
#define MOD_ALT    0x04

/* ---- event payloads ---- */

typedef struct {
    uint8_t scancode;
    char    ascii;          /* 0 for non-printable / modifiers  */
    uint8_t modifiers;     /* MOD_CTRL | MOD_SHIFT | MOD_ALT   */
} ev_key_t;

typedef struct {
    uint8_t button;         /* 0=left, 1=right, 2=middle       */
    uint8_t pressed;        /* 1=down, 0=up                    */
    int16_t x, y;           /* screen position (filled by WM)  */
    uint8_t modifiers;      /* MOD_CTRL | MOD_SHIFT | MOD_ALT  */
} ev_mouse_button_t;

typedef struct {
    int8_t  delta;          /* +1 = scroll up, -1 = scroll down */
} ev_mouse_scroll_t;

typedef struct {
    int32_t x, y;           /* absolute position on screen      */
    int32_t dx, dy;         /* delta since last move event      */
} ev_mouse_move_t;

typedef struct {
    int64_t code;           /* message code (user-defined)      */
    int64_t arg1;           /* payload word 1                   */
    int64_t arg2;           /* payload word 2                   */
} ev_msg_t;

typedef struct {
    uint8_t  irq;
    uint8_t  _pad[3];
    uint32_t status;
    uint32_t count;
} ev_irq_t;

/* ---- tagged union ---- */

typedef struct {
    event_type_t type;
    union {
        ev_key_t            key;
        ev_mouse_button_t   mouse_button;
        ev_mouse_scroll_t   mouse_scroll;
        ev_mouse_move_t     mouse_move;
        ev_msg_t            msg;
        ev_irq_t            irq;
    };
} event_t;
_Static_assert(sizeof(event_t) == 32, "event_t ABI");

/* ---- per-task ring buffer ---- */

#define EVENT_QUEUE_SIZE 128

RINGBUF_DEFINE(event_t, event_ring, EVENT_QUEUE_SIZE)

typedef event_ring_t event_queue_t;

/* ---- API ---- */

void    event_queue_init(event_queue_t *q);
int     event_post(event_queue_t *q, const event_t *ev);  /* 0=ok, -1=full (called from IRQ) */
void    event_post_irq_coalesced(event_queue_t *q, uint8_t irq, uint32_t status);
event_t event_poll(event_queue_t *q);                      /* returns EV_NONE if empty (consumer side, CLI/STI) */
uint32_t event_poll_mask(event_queue_t *q, uint32_t type_mask, event_t *out); /* pop first matching type; preserve others */
event_t event_peek(event_queue_t *q);                      /* peek at next event without consuming */
uint32_t event_poll_key(event_queue_t *q);                  /* poll for EV_KEY_PRESS, return packed scancode|mods|ascii or 0 */

/* inject a synthetic key-press event into a queue (for testing) */
void    event_inject_key(event_queue_t *q, uint8_t scancode, char ascii, uint8_t modifiers);

/* route an event to whichever task has focus */
void    event_post_focused(const event_t *ev);

/* get / set the focused task (shell sets itself on init) */
struct task *event_get_focused(void);
void         event_set_focused(struct task *t);

/* route an event to the WM task (mouse events) */
void         event_post_wm(const event_t *ev);
void         event_set_wm_task(struct task *t);
struct task *event_get_wm_task(void);

/* route an event to the topbar task (row-0 mouse events) */
void         event_post_topbar(const event_t *ev);
void         event_set_topbar_task(struct task *t);
struct task *event_get_topbar_task(void);

/* ---- IPC messaging ---- */
int  msg_post(struct task *target, int64_t code, int64_t arg1, int64_t arg2);
int  msg_get(struct task *t, ev_msg_t *out);

#endif /* EVENT_H */
