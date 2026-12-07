/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Unified event system -- per-task ring buffer implementation
/  - Adapted from bootable-barebones event.c (malloc linked list → fixed ring)
/  - event_post: lock-free from IRQ side (single producer per IRQ)
/  - event_poll: CLI/STI on consumer side to prevent torn reads
/
*//*************************************************************************************/

#include "event/event.h"
#include "task/task.h"
#include "arch/asm.h"

/* ---- focused task (receives keyboard + mouse events) ---- */

static volatile struct task *focused = (0);

/* ---- WM task (receives mouse move/button/scroll events) ---- */

static volatile struct task *wm_task = (0);

struct task *event_get_focused(void)
{
    return (struct task *)focused;
}

void event_set_focused(struct task *t)
{
    focused = t;
}

struct task *event_get_wm_task(void)
{
    return (struct task *)wm_task;
}

void event_set_wm_task(struct task *t)
{
    wm_task = t;
}

void event_post_wm(const event_t *ev)
{
    struct task *t = (struct task *)wm_task;
    if (t)
    {
        event_post(&t->events, ev);
        task_wake(t);
    }
}

/* ---- ring buffer operations (delegated to ringbuf.h) ---- */

void event_queue_init(event_queue_t *q)
{
    event_ring_init(q);
}

int event_post(event_queue_t *q, const event_t *ev)
{
    if (!q || !ev)
    {
        return -1;
    }

    uint64_t flags = cpu_save_cli();
    int rc = event_ring_push(q, *ev);
    cpu_restore_flags(flags);
    return rc;
}

void event_post_irq_coalesced(event_queue_t *q, uint8_t irq, uint32_t status)
{
    if (!q)
    {
        return;
    }

    uint64_t flags = cpu_save_cli();

    uint16_t idx = q->tail;
    for (uint16_t steps = 0; idx != q->head && steps < EVENT_QUEUE_SIZE; steps++)
    {
        event_t *e = &q->buf[idx];
        if (e->type == EV_IRQ && e->irq.irq == irq)
        {
            e->irq.status |= status;
            e->irq.count++;
            cpu_restore_flags(flags);
            return;
        }
        idx = (uint16_t)((idx + 1) % EVENT_QUEUE_SIZE);
    }

    event_t ev;
    ev.type        = EV_IRQ;
    ev.irq.irq     = irq;
    ev.irq._pad[0] = 0;
    ev.irq._pad[1] = 0;
    ev.irq._pad[2] = 0;
    ev.irq.status  = status;
    ev.irq.count   = 1;
    event_ring_push(q, ev);

    cpu_restore_flags(flags);
}

event_t event_poll(event_queue_t *q)
{
    event_t ev;

    uint64_t flags = cpu_save_cli();

    if (event_ring_pop(q, &ev) != 0)
    {
        ev.type = EV_NONE;
    }

    cpu_restore_flags(flags);
    return ev;
}

event_t event_peek(event_queue_t *q)
{
    event_t ev;

    uint64_t flags = cpu_save_cli();

    if (event_ring_peek(q, &ev) != 0)
    {
        ev.type = EV_NONE;
    }

    cpu_restore_flags(flags);
    return ev;
}

uint32_t event_poll_key(event_queue_t *q)
{
    event_t ev = event_poll(q);
    if (ev.type == EV_KEY_PRESS)
    {
        return ((uint32_t)ev.key.scancode << 16) |
               ((uint32_t)ev.key.modifiers << 8) |
               (uint32_t)(uint8_t)ev.key.ascii;
    }
    return 0;
}

void event_inject_key(event_queue_t *q, uint8_t scancode, char ascii, uint8_t modifiers)
{
    event_t ev;
    ev.type          = EV_KEY_PRESS;
    ev.key.scancode  = scancode;
    ev.key.ascii     = ascii;
    ev.key.modifiers = modifiers;
    event_post(q, &ev);
}

/* ---- route to focused task ---- */

void event_post_focused(const event_t *ev)
{
    struct task *t = (struct task *)focused;
    if (t)
    {
        event_post(&t->events, ev);
        task_wake(t);
    }
}

/* ---- IPC messaging ---- */

int msg_post(struct task *target, int64_t code, int64_t arg1, int64_t arg2)
{
    if (!target)
    {
        return -1;
    }
    event_t ev;
    ev.type      = EV_MSG;
    ev.msg.code  = code;
    ev.msg.arg1  = arg1;
    ev.msg.arg2  = arg2;
    int rc = event_post(&target->events, &ev);
    if (rc == 0)
    {
        task_wake(target);
    }
    return rc;
}

int msg_get(struct task *t, ev_msg_t *out)
{
    if (!t || !out)
    {
        return -1;
    }

    uint64_t flags = cpu_save_cli();

    /* scan the ring for the first EV_MSG event.
     * Non-MSG events are re-enqueued to preserve them.
     * We iterate at most EVENT_QUEUE_SIZE times to avoid infinite loops. */
    event_queue_t *q = &t->events;
    for (int i = 0; i < EVENT_QUEUE_SIZE; i++)
    {
        event_t ev;
        if (event_ring_pop(q, &ev) != 0)
        {
            break;
        }
        if (ev.type == EV_MSG)
        {
            *out = ev.msg;
            cpu_restore_flags(flags);
            return 0;
        }
        /* re-enqueue non-MSG events to preserve them */
        event_ring_push(q, ev);
    }

    cpu_restore_flags(flags);
    return -1;
}
