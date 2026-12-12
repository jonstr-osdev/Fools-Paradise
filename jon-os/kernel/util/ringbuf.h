/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Generic fixed-size ring buffer (macro-based)
/  - Zero-allocation, zero-dependency -- just include and instantiate
/
/  Usage:
/      RINGBUF_DEFINE(char, my_chars, 64)
/
/  Generates:
/      typedef struct { char buf[64]; uint8_t head, tail; } my_chars_t;
/      void    my_chars_init(my_chars_t *r);
/      int     my_chars_push(my_chars_t *r, char item);   // 0=ok, -1=full
/      int     my_chars_pop(my_chars_t *r, char *out);     // 0=ok, -1=empty
/
*//*************************************************************************************/

#ifndef RINGBUF_H
#define RINGBUF_H

#include <stdint.h>

/*
 * RINGBUF_DEFINE(type, name, capacity)
 *
 *   type     -- element type (char, key_event_t, event_t, ...)
 *   name     -- prefix for the generated type and functions
 *   capacity -- max elements (power-of-two recommended but not required)
 */
#define RINGBUF_DEFINE(type, name, capacity)                                    \
                                                                                \
typedef struct {                                                                \
    type     buf[capacity];                                                     \
    uint16_t head;          /* next write slot  */                              \
    uint16_t tail;          /* next read  slot  */                              \
} name##_t;                                                                     \
                                                                                \
static inline void name##_init(name##_t *r)                                     \
{                                                                               \
    r->head = 0;                                                                \
    r->tail = 0;                                                                \
}                                                                               \
                                                                                \
static inline int name##_push(name##_t *r, type item)                           \
{                                                                               \
    uint16_t next = (uint16_t)((r->head + 1) % (capacity));                     \
    if (next == r->tail) return -1;     /* full */                              \
    r->buf[r->head] = item;                                                     \
    r->head = next;                                                             \
    return 0;                                                                   \
}                                                                               \
                                                                                \
static inline int name##_pop(name##_t *r, type *out)                            \
{                                                                               \
    if (r->head == r->tail) return -1;  /* empty */                             \
    *out = r->buf[r->tail];                                                     \
    r->tail = (uint16_t)((r->tail + 1) % (capacity));                           \
    return 0;                                                                   \
}                                                                               \
                                                                                \
static inline __attribute__((unused)) int name##_peek(name##_t *r, type *out)   \
{                                                                               \
    if (r->head == r->tail) return -1;  /* empty */                             \
    *out = r->buf[r->tail];                                                     \
    return 0;                                                                   \
}                                                                               \
                                                                                \
static inline __attribute__((unused)) uint16_t name##_count(const name##_t *r)  \
{                                                                               \
    return (uint16_t)(((uint32_t)r->head + (uint32_t)(capacity) -               \
                       (uint32_t)r->tail) % (uint32_t)(capacity));              \
}

#endif /* RINGBUF_H */
