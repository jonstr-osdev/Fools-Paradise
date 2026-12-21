#ifndef PRINTF_CORE_H
#define PRINTF_CORE_H

#include <stdarg.h>
#include <stdint.h>
#include "string.h"

#define PTR_HEX_DIGITS  16

static inline void fmt_emit_str(void (*emit)(char, void *), void *ctx, const char *s)
{
    while (*s)
    {
        emit(*s++, ctx);
    }
}

static inline void fmt_make_upper_hex(char *s)
{
    for (int i = 0; s[i] != '\0'; i++)
    {
        if (s[i] >= 'a' && s[i] <= 'f')
        {
            s[i] -= 32;
        }
    }
}

static inline void fmt_emit_padding(void (*emit)(char, void *), void *ctx,
                                    char fill, int count)
{
    while (count-- > 0)
    {
        emit(fill, ctx);
    }
}

#ifdef __SSE2__
static inline void fmt_build_f64(char *buf, double value, int frac_digits)
{
    union {
        double f;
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
#endif /* __SSE2__ */

static inline void format_core(void (*emit)(char, void *), void *ctx,
                               const char *fmt, va_list args)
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
            if (lflag >= 1)
            {
                num = va_arg(args, int64_t);
            }
            else
            {
                num = va_arg(args, int);
            }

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
            uint64_t num;
            if (lflag >= 1)
            {
                num = va_arg(args, uint64_t);
            }
            else
            {
                num = va_arg(args, unsigned int);
            }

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
            uint64_t num;
            int hex_width = width;
            int hex_zero_pad = zero_pad;

            if (lflag >= 1)
            {
                num = va_arg(args, uint64_t);
            }
            else
            {
                num = va_arg(args, uint64_t);
            }

            if (hex_width == 0)
            {
                hex_width = PTR_HEX_DIGITS;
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
            uint64_t ptr = (uint64_t)va_arg(args, void *);
            emit('0', ctx);
            emit('x', ctx);
            utoa(ptr, nbuf, 16);
            int pad = PTR_HEX_DIGITS - (int)strlen(nbuf);
            while (pad-- > 0)
            {
                emit('0', ctx);
            }
            fmt_emit_str(emit, ctx, nbuf);
            break;
        }

        case 's':
        {
            const char *s = va_arg(args, const char *);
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
            char ch = (char)va_arg(args, int);
            emit(ch, ctx);
            break;
        }

#ifdef __SSE2__
        case 'f':
        case 'F':
        {
            int frac_digits = 4;
            double num = va_arg(args, double);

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
#endif /* __SSE2__ */

        default:
            emit('%', ctx);
            emit(c, ctx);
            break;
        }
    }
}

#endif /* PRINTF_CORE_H */