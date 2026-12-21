#ifndef DBG_H
#define DBG_H

#include "arch/io.h"
#include "drivers/serial.h"
#include "stdlib/string.h"
#include <stdarg.h>

#define DBG_SERIAL_PORT     0xE9
#define TEST_EXIT_PORT      0xF4

static inline void test_exit(uint8_t code)
{
    outb(TEST_EXIT_PORT, code);
}

static inline void dbg_char(char c)
{
    outb(DBG_SERIAL_PORT, (uint8_t)c);
    serial_putchar(c);
    dbg_ring_putc(c);
}

void dbg_serial(const char *s);
void dbg_hex32(unsigned int v);
void dbg_hex64(unsigned long long v);
void dbg_vprintf(const char *fmt, va_list args);
void dbg_printf(const char *fmt, ...);

#endif /* DBG_H */
