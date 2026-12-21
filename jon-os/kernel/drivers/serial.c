/*************************************************************************************//*
/
/ JON-STR 06-2025
/  - COM1 UART 16550A serial driver -- 115200 baud, 8N1, output-only
/  - Blocking transmit (polls THRE bit), FIFO enabled, no receive
/
*//*************************************************************************************/

#include "serial.h"
#include "../dbg.h"
#include "../stdlib/printf_core.h"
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

/* ---- shared non-SSE formatter & serial debug output ---- */

static void _fmt_emit_str(void (*emit)(char, void *), void *ctx, const char *s)
{
    while (*s)
    {
        emit(*s++, ctx);
    }
}

static void _fmt_make_upper_hex(char *s)
{
    for (int i = 0; s[i] != '\0'; i++)
    {
        if (s[i] >= 'a' && s[i] <= 'f')
        {
            s[i] -= 32;
        }
    }
}

static void _fmt_emit_padding(void (*emit)(char, void *), void *ctx,
                              char fill, int count)
{
    while (count-- > 0)
    {
        emit(fill, ctx);
    }
}

static void fmt_emit_padded(void (*emit)(char, void *), void *ctx,
                            const char *s, int width, int left_align,
                            int zero_pad, int allow_sign)
{
    int pad = width - (int)strlen(s);

    if (left_align)
    {
        _fmt_emit_str(emit, ctx, s);
        _fmt_emit_padding(emit, ctx, ' ', pad);
    }
    else if (allow_sign && zero_pad && s[0] == '-')
    {
        emit('-', ctx);
        _fmt_emit_padding(emit, ctx, '0', pad);
        _fmt_emit_str(emit, ctx, s + 1);
    }
    else
    {
        _fmt_emit_padding(emit, ctx, zero_pad ? '0' : ' ', pad);
        _fmt_emit_str(emit, ctx, s);
    }
}

void format_core_ex(void (*emit)(char, void *), void *ctx,
                    const char *fmt, fmt_arg_src_t *src, fmt_f64_fn fmt_f64)
{
    char c;
    char nbuf[65];

    while ((c = *fmt++) != '\0')
    {
        if (c != '%')
        {
            emit(c, ctx);
            continue;
        }

        c = *fmt++;
        if (c == '\0')
        {
            break;
        }

        if (c == '%')
        {
            emit('%', ctx);
            continue;
        }

        int zero_pad = 0;
        int left_align = 0;
        for (;;)
        {
            if (c == '0')
            {
                zero_pad = 1;
                c = *fmt++;
            }
            else if (c == '-')
            {
                left_align = 1;
                c = *fmt++;
            }
            else
            {
                break;
            }
        }

        int width = 0;
        while (c >= '0' && c <= '9')
        {
            width = width * 10 + (c - '0');
            c = *fmt++;
        }

        int lflag = 0;
        if (c == 'l')
        {
            lflag = 1;
            c = *fmt++;
            if (c == 'l')
            {
                lflag = 2;
                c = *fmt++;
            }
        }

        switch (c)
        {
        case 'd':
        case 'i':
        {
            int64_t num;
            if (src->is_mosl)
            {
                num = *(*src->mp)++;
            }
            else if (lflag >= 1)
            {
                num = va_arg(*src->ap, int64_t);
            }
            else
            {
                num = va_arg(*src->ap, int);
            }

            itoa(num, nbuf, 10);
            fmt_emit_padded(emit, ctx, nbuf, width, left_align, zero_pad, 1);
            break;
        }

        case 'u':
        {
            uint64_t num;
            if (src->is_mosl)
            {
                num = (uint64_t)*(*src->mp)++;
            }
            else if (lflag >= 1)
            {
                num = va_arg(*src->ap, uint64_t);
            }
            else
            {
                num = va_arg(*src->ap, unsigned int);
            }

            utoa(num, nbuf, 10);
            fmt_emit_padded(emit, ctx, nbuf, width, left_align, zero_pad, 0);
            break;
        }

        case 'x':
        case 'X':
        {
            uint64_t num;
            int hex_width = width;
            int hex_zero_pad = zero_pad;

            if (src->is_mosl)
            {
                num = (uint64_t)*(*src->mp)++;
            }
            else
            {
                num = va_arg(*src->ap, uint64_t);
            }

            if (hex_width == 0)
            {
                hex_width = PTR_HEX_DIGITS;
                hex_zero_pad = 1;
            }

            utoa(num, nbuf, 16);
            if (c == 'X')
            {
                _fmt_make_upper_hex(nbuf);
            }

            fmt_emit_padded(emit, ctx, nbuf, hex_width, left_align, hex_zero_pad, 0);
            break;
        }

        case 'p':
        {
            uint64_t ptr = src->is_mosl
                ? (uint64_t)*(*src->mp)++
                : (uint64_t)(uintptr_t)va_arg(*src->ap, void *);
            emit('0', ctx);
            emit('x', ctx);
            utoa(ptr, nbuf, 16);
            fmt_emit_padded(emit, ctx, nbuf, PTR_HEX_DIGITS, 0, 1, 0);
            break;
        }

        case 's':
        {
            const char *s = src->is_mosl
                ? (const char *)(uintptr_t)*(*src->mp)++
                : va_arg(*src->ap, const char *);
            if (!s)
            {
                s = "(null)";
            }
            fmt_emit_padded(emit, ctx, s, width, left_align, 0, 0);
            break;
        }

        case 'c':
        {
            char ch = src->is_mosl
                ? (char)*(*src->mp)++
                : (char)va_arg(*src->ap, int);
            emit(ch, ctx);
            break;
        }

        case 'f':
        case 'F':
        {
            if (fmt_f64)
            {
                int frac_digits = 4;
                if (*fmt >= '0' && *fmt <= '9')
                {
                    frac_digits = 0;
                    while (*fmt >= '0' && *fmt <= '9')
                    {
                        frac_digits = frac_digits * 10 + (*fmt - '0');
                        fmt++;
                    }
                }
                fmt_f64(nbuf, src, frac_digits);
                fmt_emit_padded(emit, ctx, nbuf, width, left_align, zero_pad, 1);
                break;
            }
            emit('%', ctx);
            emit(c, ctx);
            break;
        }

        default:
            emit('%', ctx);
            emit(c, ctx);
            break;
        }
    }
}

void dbg_serial(const char *s)
{
    dbg_log(s);
}

static void _dbg_hex_u64(uint64_t v, int digits)
{
    static const char hex[] = "0123456789ABCDEF";
    char buf[19];

    buf[0] = '0';
    buf[1] = 'x';
    for (int i = digits + 1; i >= 2; i--)
    {
        buf[i] = hex[v & 0xFU];
        v >>= 4;
    }
    buf[digits + 2] = '\0';
    dbg_log(buf);
}

void dbg_hex32(unsigned int v)
{
    _dbg_hex_u64((uint64_t)v, 8);
}

void dbg_hex64(unsigned long long v)
{
    _dbg_hex_u64((uint64_t)v, 16);
}

static void _dbg_emit(char c, void *ctx)
{
    (void)ctx;
    dbg_char(c);
}

void dbg_vprintf(const char *fmt, va_list args)
{
    va_list ap;
    va_copy(ap, args);
    fmt_arg_src_t src = { 0, &ap, (int64_t **)0 };
    format_core_ex(_dbg_emit, (void *)0, fmt, &src, (fmt_f64_fn)0);
    va_end(ap);
}

void dbg_printf(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    dbg_vprintf(fmt, args);
    va_end(args);
}
