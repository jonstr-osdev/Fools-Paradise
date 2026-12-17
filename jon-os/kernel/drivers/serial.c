/*************************************************************************************//*
/
/ JON-STR 06-2025
/  - COM1 UART 16550A serial driver -- 115200 baud, 8N1, output-only
/  - Blocking transmit (polls THRE bit), FIFO enabled, no receive
/
*//*************************************************************************************/

#include "serial.h"
#include "../stdlib/string.h"
#include "../arch/io.h"
#include "../arch/asm.h"

static int g_serial_init = 0;
static int g_serial_timeouts = 0;
static uint8_t g_dbg_ring[DBG_RING_SIZE];
static volatile uint64_t g_dbg_write_pos = 0;

void serial_init(void)
{
    /* Probe COM1 scratch register and LSR before enabling serial polling.
     * Laptops without a physical 16550A UART float 0xFF or stall THRE forever. */
    if (inb(COM1_PORT + 5) == 0xFF)
    {
        g_serial_init = 0;
        return;
    }
    outb(COM1_PORT + 7, 0xA5);
    if (inb(COM1_PORT + 7) != 0xA5)
    {
        g_serial_init = 0;
        return;
    }
    outb(COM1_PORT + 7, 0x5A);
    if (inb(COM1_PORT + 7) != 0x5A)
    {
        g_serial_init = 0;
        return;
    }

    outb(COM1_PORT + 1, 0x00);  /* disable all interrupts */
    outb(COM1_PORT + 3, 0x80);  /* enable DLAB (set baud rate divisor) */
    outb(COM1_PORT + 0, 0x01);  /* divisor 1 = 115200 baud (lo byte) */
    outb(COM1_PORT + 1, 0x00);  /* divisor hi byte */
    outb(COM1_PORT + 3, 0x03);  /* 8 bits, no parity, one stop bit */
    outb(COM1_PORT + 2, 0xC7);  /* enable FIFO, clear, 14-byte threshold */
    outb(COM1_PORT + 4, 0x0B);  /* IRQs enabled, RTS/DSR set */
    outb(COM1_PORT + 4, 0x0F);  /* normal operation mode */
    g_serial_timeouts = 0;
    g_serial_init = 1;
}

static int serial_tx_ready(void)
{
    uint8_t lsr = inb(COM1_PORT + 5);
    if (lsr == 0xFF)
    {
        return 0;
    }
    return lsr & 0x20;
}

void serial_putchar(char c)
{
    if (!g_serial_init)
    {
        return;
    }
    for (uint32_t tries = 0; tries < 50000; tries++)
    {
        if (serial_tx_ready())
        {
            g_serial_timeouts = 0;
            outb(COM1_PORT, (uint8_t)c);
            return;
        }
        __asm__ volatile("pause");
    }
    /* Disable unresponsive UART (e.g., stalled AMT SOL) so logging never hangs. */
    if (++g_serial_timeouts >= 4)
    {
        g_serial_init = 0;
    }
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

/* Pin the end, not the CPU. If the producer laps us between chunks,
 * drop the overwritten prefix rather than returning bytes from two laps. */
static uint32_t ring_copy(uint8_t *dst, uint64_t start, uint64_t end)
{
    uint32_t copied = 0;
    while (start < end)
    {
        uint64_t flags = cpu_save_cli();
        uint64_t now = g_dbg_write_pos;
        if (now - start > DBG_RING_SIZE)
        {
            start = now - DBG_RING_SIZE;
            copied = 0;
            cpu_restore_flags(flags);
            continue;
        }
        uint32_t index = (uint32_t)start & (DBG_RING_SIZE - 1U);
        uint32_t n = (uint32_t)(end - start);
        if (n > 512) { n = 512; }
        if (n > DBG_RING_SIZE - index) { n = DBG_RING_SIZE - index; }
        memcpy(dst + copied, g_dbg_ring + index, n);
        cpu_restore_flags(flags);
        copied += n;
        start += n;
    }
    return copied;
}

uint32_t dbg_ring_read(uint8_t *dst, uint32_t max, uint64_t *cursor)
{
    if (!dst || !max || !cursor) { return 0; }
    uint64_t end = g_dbg_write_pos;
    uint64_t start = *cursor;
    if (start >= end) { return 0; }
    if (end - start > DBG_RING_SIZE) { start = end - DBG_RING_SIZE; }
    if (end - start > max) { end = start + max; }
    uint32_t copied = ring_copy(dst, start, end);
    *cursor = end;
    return copied;
}

uint32_t dbg_ring_snapshot(uint8_t *dst, uint32_t max, uint64_t *cursor)
{
    if (!dst || !max || !cursor) { return 0; }
    uint64_t end = g_dbg_write_pos;
    if (max > DBG_RING_SIZE) { max = DBG_RING_SIZE; }
    uint64_t start = end > max ? end - max : 0;
    *cursor = end;
    return ring_copy(dst, start, end);
}

uint32_t dbg_ring_tail(uint8_t *dst, uint32_t max)
{
    uint64_t end;
    return dbg_ring_snapshot(dst, max, &end);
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
