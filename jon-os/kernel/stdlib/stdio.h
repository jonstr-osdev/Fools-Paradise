#ifndef STDIO_H
#define STDIO_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include "video/color.h"

void printf(const char *fmt, ...);
void vprintf(const char *fmt, va_list args);
int  snprintf(char *buf, size_t size, const char *fmt, ...);
int  vsnprintf(char *buf, size_t size, const char *fmt, va_list args);
void cprintf(color_t fg, const char *fmt, ...);
void stdio_format_va(void (*emit)(char, void *), void *ctx,
                     const char *fmt, va_list args);

/* MOSL variadic API -- takes i64* array from MOSL va_start, not C va_list */
void mosl_vprintf(const char *fmt, int64_t *va_args);
int  mosl_vsnprintf(char *buf, size_t size, const char *fmt, int64_t *va_args);

/* Format IEEE-754 double raw_bits into buf, stripping trailing zeros after '.' */
void fmt_f64_bits(char *buf, size_t size, uint64_t raw_bits, int frac_digits);

#endif /* STDIO_H */
