#ifndef MOSL_PRINTF_CORE_H
#define MOSL_PRINTF_CORE_H

/*************************************************************************************//*
/
/ JON-STR 03-21-2026
/  - MOSL-compatible format core: consumes args from i64* array (MOSL va_start)
/  - Mirrors printf_core.h but uses i64** instead of va_list
/  - All MOSL values are 8 bytes -- no promotions, no type-width ambiguity
/
*//*************************************************************************************/

#include <stdint.h>
#include "string.h"

#define MOSL_PTR_HEX_DIGITS 16

static inline void mosl_format_core(void (*emit)(char, void *), void *ctx,
                                    const char *fmt, int64_t **pp)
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

        /* Skip 'l' / 'll' -- all MOSL args are 64-bit anyway */
        if (c == 'l')
        {
            c = *fmt++;
            if (c == 'l')
            {
                c = *fmt++;
            }
        }

        switch (c)
        {
        case 'd':
        case 'i':
        {
            int64_t num = *(*pp)++;

            itoa(num, nbuf, 10);
            int pad = width - (int)strlen(nbuf);

            if (left_align)
            {
                fmt_emit_str(emit, ctx, nbuf);
                while (pad-- > 0)
                {
                    emit(' ', ctx);
                }
            }
            else if (zero_pad && nbuf[0] == '-')
            {
                emit('-', ctx);
                while (pad-- > 0)
                {
                    emit('0', ctx);
                }
                fmt_emit_str(emit, ctx, nbuf + 1);
            }
            else
            {
                char fill = zero_pad ? '0' : ' ';
                while (pad-- > 0)
                {
                    emit(fill, ctx);
                }
                fmt_emit_str(emit, ctx, nbuf);
            }
            break;
        }

        case 'u':
        {
            uint64_t num = (uint64_t)*(*pp)++;

            utoa(num, nbuf, 10);
            int pad = width - (int)strlen(nbuf);
            if (!left_align)
            {
                while (pad-- > 0)
                {
                    emit(zero_pad ? '0' : ' ', ctx);
                }
            }
            fmt_emit_str(emit, ctx, nbuf);
            if (left_align)
            {
                while (pad-- > 0)
                {
                    emit(' ', ctx);
                }
            }
            break;
        }

        case 'x':
        case 'X':
        {
            uint64_t num = (uint64_t)*(*pp)++;
            int hex_width = width;
            int hex_zero_pad = zero_pad;

            if (hex_width == 0)
            {
                hex_width = MOSL_PTR_HEX_DIGITS;
                hex_zero_pad = 1;
            }

            utoa(num, nbuf, 16);
            if (c == 'X')
            {
                fmt_make_upper_hex(nbuf);
            }

            int pad = hex_width - (int)strlen(nbuf);
            if (!left_align)
            {
                while (pad-- > 0)
                {
                    emit(hex_zero_pad ? '0' : ' ', ctx);
                }
            }
            fmt_emit_str(emit, ctx, nbuf);
            if (left_align)
            {
                while (pad-- > 0)
                {
                    emit(' ', ctx);
                }
            }
            break;
        }

        case 'p':
        {
            uint64_t ptr = (uint64_t)*(*pp)++;
            emit('0', ctx);
            emit('x', ctx);
            utoa(ptr, nbuf, 16);
            int pad = MOSL_PTR_HEX_DIGITS - (int)strlen(nbuf);
            while (pad-- > 0)
            {
                emit('0', ctx);
            }
            fmt_emit_str(emit, ctx, nbuf);
            break;
        }

        case 's':
        {
            const char *s = (const char *)*(*pp)++;
            if (!s)
            {
                s = "(null)";
            }
            int pad = width - (int)strlen(s);
            if (!left_align)
            {
                while (pad-- > 0)
                {
                    emit(' ', ctx);
                }
            }
            fmt_emit_str(emit, ctx, s);
            if (left_align)
            {
                while (pad-- > 0)
                {
                    emit(' ', ctx);
                }
            }
            break;
        }

        case 'c':
        {
            char ch = (char)*(*pp)++;
            emit(ch, ctx);
            break;
        }

        case 'f':
        case 'F':
        {
            int frac_digits = 4;
            /* Reinterpret i64 bits as f64 */
            union {
                int64_t  i;
                double   f;
            } u;
            u.i = *(*pp)++;
            double num = u.f;

            if (*fmt >= '0' && *fmt <= '9')
            {
                frac_digits = 0;
                while (*fmt >= '0' && *fmt <= '9')
                {
                    frac_digits = frac_digits * 10 + (*fmt - '0');
                    fmt++;
                }
            }

            fmt_build_f64(nbuf, num, frac_digits);

            int pad = width - (int)strlen(nbuf);
            if (left_align)
            {
                fmt_emit_str(emit, ctx, nbuf);
                fmt_emit_padding(emit, ctx, ' ', pad);
            }
            else if (zero_pad && nbuf[0] == '-')
            {
                emit('-', ctx);
                fmt_emit_padding(emit, ctx, '0', pad);
                fmt_emit_str(emit, ctx, nbuf + 1);
            }
            else
            {
                fmt_emit_padding(emit, ctx, zero_pad ? '0' : ' ', pad);
                fmt_emit_str(emit, ctx, nbuf);
            }
            break;
        }

        default:
            emit('%', ctx);
            emit(c, ctx);
            break;
        }
    }
}

#endif /* MOSL_PRINTF_CORE_H */
