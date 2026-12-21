#ifndef MOSL_PRINTF_CORE_H
#define MOSL_PRINTF_CORE_H

#include "printf_core.h"

#define MOSL_PTR_HEX_DIGITS PTR_HEX_DIGITS

static inline void mosl_format_core(void (*emit)(char, void *), void *ctx,
                                    const char *fmt, int64_t **pp)
{
    fmt_arg_src_t src = { 1, (va_list *)0, pp };
    format_core_ex(emit, ctx, fmt, &src, (fmt_f64_fn)0);
}

#endif /* MOSL_PRINTF_CORE_H */
