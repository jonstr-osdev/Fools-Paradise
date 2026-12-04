/*************************************************************************************//*
/
/ JON-STR 06-2025
/  - COM1 UART 16550A serial driver -- 115200 baud, 8N1, output-only
/  - Blocking transmit (polls THRE bit), FIFO enabled, no receive
/
*//*************************************************************************************/

#include "serial.h"
#include "../arch/io.h"

static int g_serial_init = 0;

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

void dbg_log(const char *s)
{
    while (*s)
    {
        outb(0xE9, (uint8_t)*s);
        serial_putchar(*s);
        s++;
    }
}
