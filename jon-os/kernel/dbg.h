#ifndef DBG_H
#define DBG_H

#include "arch/io.h"
#include "drivers/serial.h"
#include "stdlib/printf_core.h"
#include <stdarg.h>

#define DBG_SERIAL_PORT     0xE9
#define TEST_EXIT_PORT      0xF4

static inline void test_exit(uint8_t code)
{
    outb(TEST_EXIT_PORT, code);
}

static inline void dbg_serial(const char *s)
{
    while (*s)
    {
        outb(DBG_SERIAL_PORT, (uint8_t)*s);
        serial_putchar(*s);
        s++;
    }
}

static inline void dbg_hex32(unsigned int v)
{
    const char hex[] = "0123456789ABCDEF";
    char buf[11] = "0x00000000";

    for (int i = 9; i >= 2; i--)
    {
        buf[i] = hex[v & 0xF];
        v >>= 4;
    }

    dbg_serial(buf);
}

static inline void dbg_hex64(unsigned long long v)
{
    const char hex[] = "0123456789ABCDEF";
    char buf[19] = "0x0000000000000000";

    for (int i = 17; i >= 2; i--)
    {
        buf[i] = hex[v & 0xF];
        v >>= 4;
    }

    dbg_serial(buf);
}

/* ---- dbg_printf: formatted debug output to serial port ---- */

static inline void dbg_char(char c)
{
    outb(DBG_SERIAL_PORT, (uint8_t)c);
    serial_putchar(c);
}

static inline void dbg_emit(char c, void *ctx)
{
    (void)ctx;
    dbg_char(c);
}

static inline void dbg_vprintf(const char *fmt, va_list args)
{
    format_core(dbg_emit, (void *)0, fmt, args);
}

static inline void dbg_printf(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    dbg_vprintf(fmt, args);
    va_end(args);
}

#endif /* DBG_H */
