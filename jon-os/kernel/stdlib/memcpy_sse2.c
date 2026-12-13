/*************************************************************************************//*
/
/ JON-STR 03-21-2026
/  - SSE2 streaming-store memcpy for framebuffer blits
/  - Uses movdqa + movntdq to stream from WB RAM to WC/UC MMIO
/  - Compiled with -msse2 per-file override (global CFLAGS disable SSE)
/
*//*************************************************************************************/

#include "stdlib/memcpy_sse2.h"
#include <immintrin.h>

static inline void _memcpy_sse2_body(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    /* handle head: copy bytes until dst is 16-byte aligned */
    size_t head = (16 - ((uintptr_t)d & 0xF)) & 0xF;
    if (head > n)
    {
        head = n;
    }
    for (size_t i = 0; i < head; i++)
    {
        *d++ = *s++;
    }
    n -= head;

    /* bulk: 64 bytes per iteration (4x movdqa load + 4x movntdq store) */
    size_t chunks = n >> 6;     /* n / 64 */
    for (size_t i = 0; i < chunks; i++)
    {
        __m128i v0 = _mm_loadu_si128((const __m128i *)(s +  0));
        __m128i v1 = _mm_loadu_si128((const __m128i *)(s + 16));
        __m128i v2 = _mm_loadu_si128((const __m128i *)(s + 32));
        __m128i v3 = _mm_loadu_si128((const __m128i *)(s + 48));
        _mm_stream_si128((__m128i *)(d +  0), v0);
        _mm_stream_si128((__m128i *)(d + 16), v1);
        _mm_stream_si128((__m128i *)(d + 32), v2);
        _mm_stream_si128((__m128i *)(d + 48), v3);
        s += 64;
        d += 64;
    }
    n &= 63;   /* remainder */

    /* tail: remaining bytes */
    for (size_t i = 0; i < n; i++)
    {
        *d++ = *s++;
    }
}

void memcpy_sse2_nofence(void *dst, const void *src, size_t n)
{
    _memcpy_sse2_body(dst, src, n);
}

void memcpy_sse2(void *dst, const void *src, size_t n)
{
    _memcpy_sse2_body(dst, src, n);

    /* fence: ensure all streaming stores are globally visible */
    _mm_sfence();
}
