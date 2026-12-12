/*************************************************************************************//*
/
/ JON-STR 06-2025
/  - COM1 UART 16550A serial driver -- 115200 baud, 8N1, output-only
/  - Blocking transmit (polls THRE bit), FIFO enabled, no receive
/
*//*************************************************************************************/

#include "serial.h"
#include "../arch/io.h"
#include "../arch/asm.h"

static int g_serial_init = 0;
static uint8_t g_dbg_ring[DBG_RING_SIZE];
static volatile uint64_t g_dbg_write_pos = 0;

void serial_init(void)
{
    outb(COM1_PORT + 1, 0x00);  /* disable all interrupts */
    outb(COM1_PORT + 3, 0x80);  /* enable DLAB (set baud rate divisor) */
    outb(COM1_PORT + 0, 0x01);  /* divisor 1 = 115200 baud (lo byte) */
    outb(COM1_PORT + 1, 0x00);  /* divisor hi byte */
    outb(COM1_PORT + 3, 0x03);  /* 8 bits, no parity, one stop bit */
    outb(COM1_PORT + 2, 0xC7);  /* enable FIFO, clear, 14-byte threshold */
    outb(COM1_PORT + 4, 0x0B);  /* IRQs enabled, RTS/DSR set */
    outb(COM1_PORT + 4, 0x0F);  /* normal operation mode */
    g_serial_init = 1;
}

static int serial_tx_ready(void)
{
    return inb(COM1_PORT + 5) & 0x20;
}

void serial_putchar(char c)
{
    if (!g_serial_init)
    {
        return;
    }
    while (!serial_tx_ready()) {}
    outb(COM1_PORT, (uint8_t)c);
}

void serial_puts(const char *s)
{
    while (*s)
    {
        serial_putchar(*s++);
    }
}

void dbg_ring_putc(char c)
{
    uint64_t flags = cpu_save_cli();
    g_dbg_ring[g_dbg_write_pos & (DBG_RING_SIZE - 1U)] = (uint8_t)c;
    g_dbg_write_pos++;
    cpu_restore_flags(flags);
}

uint32_t dbg_ring_read(uint8_t *dst, uint32_t max, uint64_t *cursor)
{
    if (!dst || max == 0 || !cursor)
    {
        return 0;
    }

    uint64_t flags = cpu_save_cli();
    uint64_t w = g_dbg_write_pos;
    uint64_t oldest = (w > DBG_RING_SIZE) ? (w - DBG_RING_SIZE) : 0;
    if (*cursor < oldest)
    {
        *cursor = oldest;
    }
    if (*cursor >= w)
    {
        cpu_restore_flags(flags);
        return 0;
    }

    uint64_t avail = w - *cursor;
    uint32_t n = (avail > max) ? max : (uint32_t)avail;
    for (uint32_t i = 0; i < n; i++)
    {
        dst[i] = g_dbg_ring[(*cursor + i) & (DBG_RING_SIZE - 1U)];
    }
    *cursor += n;
    cpu_restore_flags(flags);
    return n;
}

uint32_t dbg_ring_tail(uint8_t *dst, uint32_t max)
{
    if (!dst || max == 0)
    {
        return 0;
    }

    uint64_t flags = cpu_save_cli();
    uint64_t w = g_dbg_write_pos;
    uint64_t avail = (w > DBG_RING_SIZE) ? DBG_RING_SIZE : w;
    uint32_t n = (avail > max) ? max : (uint32_t)avail;
    uint64_t start = w - n;
    for (uint32_t i = 0; i < n; i++)
    {
        dst[i] = g_dbg_ring[(start + i) & (DBG_RING_SIZE - 1U)];
    }
    cpu_restore_flags(flags);
    return n;
}

void dbg_log(const char *s)
{
    while (*s)
    {
        outb(0xE9, (uint8_t)*s);
        serial_putchar(*s);
        dbg_ring_putc(*s);
        s++;
    }
}
