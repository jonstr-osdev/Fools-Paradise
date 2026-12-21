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

void blit_scaled_sse2_nofence(uint8_t *dst, uint32_t dst_pitch,
                              const uint32_t *src, uint32_t src_stride,
                              uint32_t src_w, uint32_t src_h, uint32_t scale)
{
    if (!dst || !src || src_w == 0 || src_h == 0 || scale == 0)
    {
        return;
    }

    if (scale == 1)
    {
        size_t row_bytes = (size_t)src_w * 4;
        for (uint32_t y = 0; y < src_h; y++)
        {
            _memcpy_sse2_body(dst + (size_t)y * dst_pitch,
                              src + (size_t)y * src_stride, row_bytes);
        }
        return;
    }

    int aligned = ((((uintptr_t)dst & 15u) == 0) && ((dst_pitch & 15u) == 0));

    if (scale == 2)
    {
        for (uint32_t y = 0; y < src_h; y++)
        {
            const uint32_t *srow = src + (size_t)y * src_stride;
            uint32_t *d0 = (uint32_t *)(dst + (size_t)(y * 2) * dst_pitch);
            uint32_t *d1 = (uint32_t *)(dst + (size_t)(y * 2 + 1) * dst_pitch);
            uint32_t x = 0;
            if (aligned)
            {
                for (; x + 4 <= src_w; x += 4)
                {
                    __m128i s  = _mm_loadu_si128((const __m128i *)(srow + x));
                    __m128i lo = _mm_unpacklo_epi32(s, s);
                    __m128i hi = _mm_unpackhi_epi32(s, s);
                    _mm_stream_si128((__m128i *)(d0 + x * 2 + 0), lo);
                    _mm_stream_si128((__m128i *)(d0 + x * 2 + 4), hi);
                    _mm_stream_si128((__m128i *)(d1 + x * 2 + 0), lo);
                    _mm_stream_si128((__m128i *)(d1 + x * 2 + 4), hi);
                }
            }
            else
            {
                for (; x + 4 <= src_w; x += 4)
                {
                    __m128i s  = _mm_loadu_si128((const __m128i *)(srow + x));
                    __m128i lo = _mm_unpacklo_epi32(s, s);
                    __m128i hi = _mm_unpackhi_epi32(s, s);
                    _mm_storeu_si128((__m128i *)(d0 + x * 2 + 0), lo);
                    _mm_storeu_si128((__m128i *)(d0 + x * 2 + 4), hi);
                    _mm_storeu_si128((__m128i *)(d1 + x * 2 + 0), lo);
                    _mm_storeu_si128((__m128i *)(d1 + x * 2 + 4), hi);
                }
            }
            for (; x < src_w; x++)
            {
                uint32_t p = srow[x];
                d0[x * 2 + 0] = p; d0[x * 2 + 1] = p;
                d1[x * 2 + 0] = p; d1[x * 2 + 1] = p;
            }
        }
        return;
    }

    if (scale == 3)
    {
        for (uint32_t y = 0; y < src_h; y++)
        {
            const uint32_t *srow = src + (size_t)y * src_stride;
            uint32_t *d0 = (uint32_t *)(dst + (size_t)(y * 3 + 0) * dst_pitch);
            uint32_t *d1 = (uint32_t *)(dst + (size_t)(y * 3 + 1) * dst_pitch);
            uint32_t *d2 = (uint32_t *)(dst + (size_t)(y * 3 + 2) * dst_pitch);
            uint32_t x = 0;
            for (; x + 4 <= src_w; x += 4)
            {
                __m128i a0 = _mm_set1_epi32((int)srow[x + 0]);
                __m128i a1 = _mm_set1_epi32((int)srow[x + 1]);
                __m128i a2 = _mm_set1_epi32((int)srow[x + 2]);
                __m128i a3 = _mm_set1_epi32((int)srow[x + 3]);
                __m128i v0 = _mm_unpacklo_epi64(a0, _mm_unpacklo_epi32(a0, a1));
                __m128i v1 = _mm_unpacklo_epi64(a1, a2);
                __m128i v2 = _mm_unpacklo_epi64(_mm_unpacklo_epi32(a2, a3), a3);
                uint32_t dx = x * 3;
                if (aligned)
                {
                    _mm_stream_si128((__m128i *)(d0 + dx + 0), v0);
                    _mm_stream_si128((__m128i *)(d0 + dx + 4), v1);
                    _mm_stream_si128((__m128i *)(d0 + dx + 8), v2);
                    _mm_stream_si128((__m128i *)(d1 + dx + 0), v0);
                    _mm_stream_si128((__m128i *)(d1 + dx + 4), v1);
                    _mm_stream_si128((__m128i *)(d1 + dx + 8), v2);
                    _mm_stream_si128((__m128i *)(d2 + dx + 0), v0);
                    _mm_stream_si128((__m128i *)(d2 + dx + 4), v1);
                    _mm_stream_si128((__m128i *)(d2 + dx + 8), v2);
                }
                else
                {
                    _mm_storeu_si128((__m128i *)(d0 + dx + 0), v0);
                    _mm_storeu_si128((__m128i *)(d0 + dx + 4), v1);
                    _mm_storeu_si128((__m128i *)(d0 + dx + 8), v2);
                    _mm_storeu_si128((__m128i *)(d1 + dx + 0), v0);
                    _mm_storeu_si128((__m128i *)(d1 + dx + 4), v1);
                    _mm_storeu_si128((__m128i *)(d1 + dx + 8), v2);
                    _mm_storeu_si128((__m128i *)(d2 + dx + 0), v0);
                    _mm_storeu_si128((__m128i *)(d2 + dx + 4), v1);
                    _mm_storeu_si128((__m128i *)(d2 + dx + 8), v2);
                }
            }
            for (; x < src_w; x++)
            {
                uint32_t p = srow[x];
                uint32_t dx = x * 3;
                d0[dx + 0] = p; d0[dx + 1] = p; d0[dx + 2] = p;
                d1[dx + 0] = p; d1[dx + 1] = p; d1[dx + 2] = p;
                d2[dx + 0] = p; d2[dx + 1] = p; d2[dx + 2] = p;
            }
        }
        return;
    }

    if (scale == 4)
    {
        for (uint32_t y = 0; y < src_h; y++)
        {
            const uint32_t *srow = src + (size_t)y * src_stride;
            uint32_t *d0 = (uint32_t *)(dst + (size_t)(y * 4 + 0) * dst_pitch);
            uint32_t *d1 = (uint32_t *)(dst + (size_t)(y * 4 + 1) * dst_pitch);
            uint32_t *d2 = (uint32_t *)(dst + (size_t)(y * 4 + 2) * dst_pitch);
            uint32_t *d3 = (uint32_t *)(dst + (size_t)(y * 4 + 3) * dst_pitch);
            if (aligned)
            {
                for (uint32_t x = 0; x < src_w; x++)
                {
                    __m128i v = _mm_set1_epi32((int)srow[x]);
                    uint32_t dx = x * 4;
                    _mm_stream_si128((__m128i *)(d0 + dx), v);
                    _mm_stream_si128((__m128i *)(d1 + dx), v);
                    _mm_stream_si128((__m128i *)(d2 + dx), v);
                    _mm_stream_si128((__m128i *)(d3 + dx), v);
                }
            }
            else
            {
                for (uint32_t x = 0; x < src_w; x++)
                {
                    __m128i v = _mm_set1_epi32((int)srow[x]);
                    uint32_t dx = x * 4;
                    _mm_storeu_si128((__m128i *)(d0 + dx), v);
                    _mm_storeu_si128((__m128i *)(d1 + dx), v);
                    _mm_storeu_si128((__m128i *)(d2 + dx), v);
                    _mm_storeu_si128((__m128i *)(d3 + dx), v);
                }
            }
        }
        return;
    }

    for (uint32_t y = 0; y < src_h; y++)
    {
        const uint32_t *srow = src + (size_t)y * src_stride;
        for (uint32_t sy = 0; sy < scale; sy++)
        {
            uint32_t *drow = (uint32_t *)(dst + (size_t)(y * scale + sy) * dst_pitch);
            for (uint32_t x = 0; x < src_w; x++)
            {
                uint32_t p = srow[x];
                uint32_t base = x * scale;
                for (uint32_t sx = 0; sx < scale; sx++)
                {
                    drow[base + sx] = p;
                }
            }
        }
    }
}

void blit_scaled_sse2(uint8_t *dst, uint32_t dst_pitch,
                      const uint32_t *src, uint32_t src_stride,
                      uint32_t src_w, uint32_t src_h, uint32_t scale)
{
    blit_scaled_sse2_nofence(dst, dst_pitch, src, src_stride, src_w, src_h, scale);
    _mm_sfence();
}

static inline void _copy_u32_cached(uint32_t *dst, const uint32_t *src, uint32_t count)
{
    uint32_t i = 0;
    for (; i + 16 <= count; i += 16)
    {
        __m128i v0 = _mm_loadu_si128((const __m128i *)(src + i +  0));
        __m128i v1 = _mm_loadu_si128((const __m128i *)(src + i +  4));
        __m128i v2 = _mm_loadu_si128((const __m128i *)(src + i +  8));
        __m128i v3 = _mm_loadu_si128((const __m128i *)(src + i + 12));
        _mm_storeu_si128((__m128i *)(dst + i +  0), v0);
        _mm_storeu_si128((__m128i *)(dst + i +  4), v1);
        _mm_storeu_si128((__m128i *)(dst + i +  8), v2);
        _mm_storeu_si128((__m128i *)(dst + i + 12), v3);
    }
    for (; i + 4 <= count; i += 4)
    {
        __m128i v = _mm_loadu_si128((const __m128i *)(src + i));
        _mm_storeu_si128((__m128i *)(dst + i), v);
    }
    for (; i < count; i++)
    {
        dst[i] = src[i];
    }
}

void blit_stretch_u32(uint32_t *dst, uint32_t dst_stride, uint32_t dst_w, uint32_t dst_h,
                      const uint32_t *src, uint32_t src_stride, uint32_t src_w, uint32_t src_h)
{
    if (!dst || !src || dst_w == 0 || dst_h == 0 || src_w == 0 || src_h == 0)
    {
        return;
    }

    if (dst_w == src_w && dst_h == src_h)
    {
        for (uint32_t y = 0; y < dst_h; y++)
        {
            _copy_u32_cached(dst + (size_t)y * dst_stride,
                             src + (size_t)y * src_stride, dst_w);
        }
        return;
    }

    if (dst_w == src_w * 2 && dst_h == src_h * 2)
    {
        for (uint32_t y = 0; y < src_h; y++)
        {
            const uint32_t *srow = src + (size_t)y * src_stride;
            uint32_t *d0 = dst + (size_t)(y * 2) * dst_stride;
            uint32_t *d1 = dst + (size_t)(y * 2 + 1) * dst_stride;
            uint32_t x = 0;
            for (; x + 4 <= src_w; x += 4)
            {
                __m128i s  = _mm_loadu_si128((const __m128i *)(srow + x));
                __m128i lo = _mm_unpacklo_epi32(s, s);
                __m128i hi = _mm_unpackhi_epi32(s, s);
                _mm_storeu_si128((__m128i *)(d0 + x * 2 + 0), lo);
                _mm_storeu_si128((__m128i *)(d0 + x * 2 + 4), hi);
                _mm_storeu_si128((__m128i *)(d1 + x * 2 + 0), lo);
                _mm_storeu_si128((__m128i *)(d1 + x * 2 + 4), hi);
            }
            for (; x < src_w; x++)
            {
                uint32_t p = srow[x];
                d0[x * 2 + 0] = p; d0[x * 2 + 1] = p;
                d1[x * 2 + 0] = p; d1[x * 2 + 1] = p;
            }
        }
        return;
    }

    uint64_t x_step = (((uint64_t)src_w) << 16) / (uint64_t)dst_w;
    uint64_t y_step = (((uint64_t)src_h) << 16) / (uint64_t)dst_h;
    uint64_t fy = 0;
    uint32_t prev_sy = 0xFFFFFFFFu;
    uint32_t *prev_drow = (uint32_t *)0;

    for (uint32_t dy = 0; dy < dst_h; dy++)
    {
        uint32_t sy = (uint32_t)(fy >> 16);
        if (sy >= src_h)
        {
            sy = src_h - 1;
        }
        fy += y_step;

        uint32_t *drow = dst + (size_t)dy * dst_stride;
        if (sy == prev_sy && prev_drow)
        {
            _copy_u32_cached(drow, prev_drow, dst_w);
            continue;
        }

        const uint32_t *srow = src + (size_t)sy * src_stride;
        uint64_t fx = 0;
        uint32_t dx = 0;
        for (; dx + 4 <= dst_w; dx += 4)
        {
            uint32_t p0 = srow[fx >> 16]; fx += x_step;
            uint32_t p1 = srow[fx >> 16]; fx += x_step;
            uint32_t p2 = srow[fx >> 16]; fx += x_step;
            uint32_t p3 = srow[fx >> 16]; fx += x_step;
            drow[dx + 0] = p0;
            drow[dx + 1] = p1;
            drow[dx + 2] = p2;
            drow[dx + 3] = p3;
        }
        for (; dx < dst_w; dx++)
        {
            uint32_t sx = (uint32_t)(fx >> 16);
            if (sx >= src_w) { sx = src_w - 1; }
            drow[dx] = srow[sx];
            fx += x_step;
        }
        prev_sy = sy;
        prev_drow = drow;
    }
}
