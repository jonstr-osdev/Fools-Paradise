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
#include "mosl_printf_core.h"
#include "video/console.h"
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


/* ---- public API ---- */

void vprintf(const char *fmt, va_list args)
{
    format_core(emit_con, (void *)0, fmt, args);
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
    if (!buf || size == 0)
    {
        buf_ctx_t bctx = { (void *)0, 0, 0 };
        format_core(emit_buf, &bctx, fmt, args);
        return (int)bctx.pos;
    }

    buf_ctx_t bctx = { buf, 0, size };
    format_core(emit_buf, &bctx, fmt, args);

    size_t term = (bctx.pos < size) ? bctx.pos : size - 1;
    buf[term] = '\0';

    return (int)bctx.pos;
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
    mosl_format_core(emit_con, (void *)0, fmt, &va_args);
}

int mosl_vsnprintf(char *buf, size_t size, const char *fmt, int64_t *va_args)
{
    if (!buf || size == 0)
    {
        buf_ctx_t bctx = { (void *)0, 0, 0 };
        mosl_format_core(emit_buf, &bctx, fmt, &va_args);
        return (int)bctx.pos;
    }

    buf_ctx_t bctx = { buf, 0, size };
    mosl_format_core(emit_buf, &bctx, fmt, &va_args);

    size_t term = (bctx.pos < size) ? bctx.pos : size - 1;
    buf[term] = '\0';

    return (int)bctx.pos;
}
