#ifndef PRINTF_CORE_H
#define PRINTF_CORE_H

#include <stdarg.h>
#include <stdint.h>
#include "string.h"

#define PTR_HEX_DIGITS  16

typedef struct
{
    int       is_mosl;
    va_list  *ap;
    int64_t **mp;
} fmt_arg_src_t;

typedef void (*fmt_f64_fn)(char *buf, fmt_arg_src_t *src, int frac_digits);

void format_core_ex(void (*emit)(char, void *), void *ctx,
                    const char *fmt, fmt_arg_src_t *src, fmt_f64_fn fmt_f64);

static inline void format_core(void (*emit)(char, void *), void *ctx,
                               const char *fmt, va_list args)
{
    va_list ap;
    va_copy(ap, args);
    fmt_arg_src_t src = { 0, &ap, (int64_t **)0 };
    format_core_ex(emit, ctx, fmt, &src, (fmt_f64_fn)0);
    va_end(ap);
}

#endif /* PRINTF_CORE_H */
