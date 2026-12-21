/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Standard I/O -- printf, snprintf, vprintf, vsnprintf
/  - Ported from bootable-barebones stdio.c, adapted for 64-bit
/  - Callback-based format engine -- one parser for console + buffer output
/
*//*************************************************************************************/

#include "stdio.h"
#include "string.h"
#include "printf_core.h"
#include "video/console.h"
#include "video/win_api.h"
#include "video/wm.h"
#include "task/task.h"
#include "arch/io.h"

/* ---- output callback helpers ---- */

typedef struct
{
    char  *buf;
    size_t pos;
    size_t max;
} buf_ctx_t;

static void emit_con(char c, void *ctx)
{
    (void)ctx;
    con_putchar(c);
}

static void emit_buf(char c, void *ctx)
{
    buf_ctx_t *b = (buf_ctx_t *)ctx;
    if (b->max > 0 && b->pos < b->max - 1)
    {
        b->buf[b->pos] = c;
    }
    b->pos++;
}

static void fmt_build_f64(char *buf, double value, int frac_digits)
{
    union
    {
        double   f;
        uint64_t u;
    } bits;
    char *out = buf;
    uint64_t int_part;
    double round_unit = 0.5;
    double frac_part;

    bits.f = value;

    if ((bits.u & 0x7FFFFFFFFFFFFFFFULL) > 0x7FF0000000000000ULL)
    {
        strcpy(buf, "nan");
        return;
    }

    if ((bits.u & 0x7FFFFFFFFFFFFFFFULL) == 0x7FF0000000000000ULL)
    {
        if (bits.u >> 63)
        {
            strcpy(buf, "-inf");
        }
        else
        {
            strcpy(buf, "inf");
        }
        return;
    }

    if (frac_digits < 0)
    {
        frac_digits = 4;
    }
    if (frac_digits > 15)
    {
        frac_digits = 15;
    }

    if (bits.u >> 63)
    {
        *out++ = '-';
        value = -value;
    }

    for (int i = 0; i < frac_digits; i++)
    {
        round_unit /= 10.0;
    }
    value += round_unit;

    int_part = (uint64_t)value;
    utoa(int_part, out, 10);
    out += strlen(out);

    if (frac_digits <= 0)
    {
        *out = '\0';
        return;
    }

    *out++ = '.';
    frac_part = value - (double)int_part;

    for (int i = 0; i < frac_digits; i++)
    {
        int digit;

        frac_part *= 10.0;
        digit = (int)frac_part;
        if (digit < 0)
        {
            digit = 0;
        }
        if (digit > 9)
        {
            digit = 9;
        }
        *out++ = (char)('0' + digit);
        frac_part -= (double)digit;
    }

    *out = '\0';
}

static void _stdio_fmt_f64(char *buf, fmt_arg_src_t *src, int frac_digits)
{
    double value;

    if (src->is_mosl)
    {
        union
        {
            int64_t i;
            double  f;
        } u;
        u.i = *(*src->mp)++;
        value = u.f;
    }
    else
    {
        value = va_arg(*src->ap, double);
    }

    fmt_build_f64(buf, value, frac_digits);
}

static int _vsnprintf_common(char *buf, size_t size, const char *fmt,
                             fmt_arg_src_t *src)
{
    if (!buf || size == 0)
    {
        buf_ctx_t bctx = { (void *)0, 0, 0 };
        format_core_ex(emit_buf, &bctx, fmt, src, _stdio_fmt_f64);
        return (int)bctx.pos;
    }

    buf_ctx_t bctx = { buf, 0, size };
    format_core_ex(emit_buf, &bctx, fmt, src, _stdio_fmt_f64);

    size_t term = (bctx.pos < size) ? bctx.pos : size - 1;
    buf[term] = '\0';

    return (int)bctx.pos;
}

/* ---- public API ---- */

void stdio_format_va(void (*emit)(char, void *), void *ctx,
                     const char *fmt, va_list args)
{
    va_list ap;
    va_copy(ap, args);
    fmt_arg_src_t src = { 0, &ap, (int64_t **)0 };
    format_core_ex(emit, ctx, fmt, &src, _stdio_fmt_f64);
    va_end(ap);
}

void vprintf(const char *fmt, va_list args)
{
    win_sink_begin();
    stdio_format_va(emit_con, (void *)0, fmt, args);
    win_sink_end();
}

void printf(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
}

int vsnprintf(char *buf, size_t size, const char *fmt, va_list args)
{
    va_list ap;
    va_copy(ap, args);
    fmt_arg_src_t src = { 0, &ap, (int64_t **)0 };
    int ret = _vsnprintf_common(buf, size, fmt, &src);
    va_end(ap);
    return ret;
}

int snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int ret = vsnprintf(buf, size, fmt, args);
    va_end(args);
    return ret;
}

void cprintf(color_t fg, const char *fmt, ...)
{
    task_t *t = task_current();
    if (t && t->sink[t->active_chan].emit == win_sink_emit)
    {
        window_t *w = win_current();
        uint32_t old_wfg = w ? w->text.fg : 0;
        if (w)
        {
            w->text.fg = fg;
        }
        va_list args;
        va_start(args, fmt);
        vprintf(fmt, args);
        va_end(args);
        if (w)
        {
            w->text.fg = old_wfg;
        }
        return;
    }

    color_t old = con_get_fg();
    con_set_fg(fg);
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    con_set_fg(old);
}

/* ---- MOSL variadic API (i64* array, not va_list) ---- */

void mosl_vprintf(const char *fmt, int64_t *va_args)
{
    fmt_arg_src_t src = { 1, (va_list *)0, &va_args };
    win_sink_begin();
    format_core_ex(emit_con, (void *)0, fmt, &src, _stdio_fmt_f64);
    win_sink_end();
}

int mosl_vsnprintf(char *buf, size_t size, const char *fmt, int64_t *va_args)
{
    fmt_arg_src_t src = { 1, (va_list *)0, &va_args };
    return _vsnprintf_common(buf, size, fmt, &src);
}

void fmt_f64_bits(char *buf, size_t size, uint64_t raw_bits, int frac_digits)
{
    if (!buf || size == 0)
    {
        return;
    }

    union
    {
        uint64_t u;
        double   f;
    } bits;
    bits.u = raw_bits;

    char tmp[64];
    fmt_build_f64(tmp, bits.f, frac_digits);

    size_t len = strlen(tmp);
    size_t dot = 0;
    while (dot < len && tmp[dot] != '.')
    {
        dot++;
    }

    if (dot < len)
    {
        while (len > dot + 2 && tmp[len - 1] == '0')
        {
            len--;
        }
        tmp[len] = '\0';
    }

    size_t copy_len = (len < size - 1) ? len : (size - 1);
    memcpy(buf, tmp, copy_len);
    buf[copy_len] = '\0';
}
