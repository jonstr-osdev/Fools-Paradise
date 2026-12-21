/*************************************************************************************//*
/
/ JON-STR 03-24-2026
/  - Shared font metrics and raster helpers
/  - Supports rational scale factors via numerator/denominator
/
*//*************************************************************************************/

#define FONT_DEFINE_DATA
#include "video/font_scale.h"

static uint32_t _scale_num = JONOS_FONT_SCALE_NUM;
static uint32_t _scale_den = JONOS_FONT_SCALE_DEN;

#define FONT_MAX_OUT_W  256
#define FONT_MAX_OUT_H  256

_Static_assert((FONT_GLYPH_WIDTH * JONOS_FONT_SCALE_NUM + JONOS_FONT_SCALE_DEN - 1) / JONOS_FONT_SCALE_DEN <= FONT_MAX_OUT_W,
               "font scale exceeds FONT_MAX_OUT_W");
_Static_assert((FONT_GLYPH_HEIGHT * JONOS_FONT_SCALE_NUM + JONOS_FONT_SCALE_DEN - 1) / JONOS_FONT_SCALE_DEN <= FONT_MAX_OUT_H,
               "font scale exceeds FONT_MAX_OUT_H");

static uint8_t _src_col[FONT_MAX_OUT_W];
static uint8_t _src_row[FONT_MAX_OUT_H];
static int     _maps_valid = 0;

static uint32_t _scaled_dim_with(uint32_t native, uint32_t num, uint32_t den)
{
    return (uint32_t)(((uint64_t)native * num + den - 1) / den);
}

static uint32_t _scaled_dim(uint32_t native)
{
    return _scaled_dim_with(native, _scale_num, _scale_den);
}

static void _rebuild_maps(void)
{
    uint32_t out_w = _scaled_dim(FONT_GLYPH_WIDTH);
    uint32_t out_h = _scaled_dim(FONT_GLYPH_HEIGHT);

    for (uint32_t dx = 0; dx < out_w; dx++)
    {
        uint32_t sx = (dx * _scale_den) / _scale_num;

        if (sx >= FONT_GLYPH_WIDTH)
        {
            sx = FONT_GLYPH_WIDTH - 1;
        }
        _src_col[dx] = (uint8_t)sx;
    }

    for (uint32_t dy = 0; dy < out_h; dy++)
    {
        uint32_t sy = (dy * _scale_den) / _scale_num;

        if (sy >= FONT_GLYPH_HEIGHT)
        {
            sy = FONT_GLYPH_HEIGHT - 1;
        }
        _src_row[dy] = (uint8_t)sy;
    }

    _maps_valid = 1;
}

static const uint8_t *_glyph_bits_for(uint8_t ch)
{
    uint32_t idx;

    if (ch < FONT_FIRST_CP || ch > FONT_LAST_CP)
    {
        ch = ' ';
    }

    idx = ch - FONT_FIRST_CP;
    return &font_data[idx * FONT_GLYPH_BYTES];
}

uint32_t font_scale_num(void)
{
    return _scale_num;
}

uint32_t font_scale_den(void)
{
    return _scale_den;
}

uint32_t font_effective_glyph_w(void)
{
    return _scaled_dim(FONT_GLYPH_WIDTH);
}

uint32_t font_effective_glyph_h(void)
{
    return _scaled_dim(FONT_GLYPH_HEIGHT);
}

uint32_t font_cell_w(void)
{
    return font_effective_glyph_w();
}

uint32_t font_cell_h(void)
{
    return font_effective_glyph_h();
}

void font_scale_reset_defaults(void)
{
    _scale_num = JONOS_FONT_SCALE_NUM;
    _scale_den = JONOS_FONT_SCALE_DEN;
    _maps_valid = 0;
}

int font_set_scale_ratio(uint32_t num, uint32_t den)
{
    if (num == 0 || den == 0)
    {
        return 0;
    }
    if (_scaled_dim_with(FONT_GLYPH_WIDTH, num, den) > FONT_MAX_OUT_W
        || _scaled_dim_with(FONT_GLYPH_HEIGHT, num, den) > FONT_MAX_OUT_H)
    {
        return 0;
    }

    _scale_num = num;
    _scale_den = den;
    _maps_valid = 0;
    return 1;
}

void font_blit_glyph_scaled(uint32_t *dst, uint32_t dst_w, uint32_t dst_h,
                            uint32_t dst_stride_px, uint32_t px, uint32_t py,
                            uint8_t ch, uint32_t fg, uint32_t bg)
{
    const uint8_t *bits;
    uint32_t out_h;
    uint32_t out_w;

    if (!dst)
    {
        return;
    }

    if (!_maps_valid)
    {
        _rebuild_maps();
    }

    bits = _glyph_bits_for(ch);
    out_w = font_effective_glyph_w();
    out_h = font_effective_glyph_h();

    if (font_scale_num() == 2 && font_scale_den() == 1)
    {
        for (uint32_t row = 0; row < FONT_GLYPH_HEIGHT; row++)
        {
            uint32_t y0 = py + row * 2;
            uint8_t row_bits;

            if (y0 >= dst_h)
            {
                break;
            }

            row_bits = bits[row];
            uint32_t *dst0 = &dst[y0 * dst_stride_px];
            uint32_t *dst1 = (y0 + 1 < dst_h) ? &dst[(y0 + 1) * dst_stride_px] : (0);

            for (uint32_t col = 0; col < FONT_GLYPH_WIDTH; col++)
            {
                uint32_t x0 = px + col * 2;
                uint32_t color;

                if (x0 >= dst_w)
                {
                    break;
                }

                color = (row_bits & (0x80 >> col)) ? fg : bg;
                dst0[x0] = color;
                if (dst1)
                {
                    dst1[x0] = color;
                }
                if (x0 + 1 < dst_w)
                {
                    dst0[x0 + 1] = color;
                    if (dst1)
                    {
                        dst1[x0 + 1] = color;
                    }
                }
            }
        }
        return;
    }

    for (uint32_t dy = 0; dy < out_h; dy++)
    {
        uint32_t y = py + dy;
        uint8_t row_bits;

        if (y >= dst_h)
        {
            break;
        }

        row_bits = bits[_src_row[dy]];

        for (uint32_t dx = 0; dx < out_w; dx++)
        {
            uint32_t x = px + dx;
            uint32_t color;

            if (x >= dst_w)
            {
                break;
            }

            color = (row_bits & (0x80 >> _src_col[dx])) ? fg : bg;
            dst[y * dst_stride_px + x] = color;
        }
    }
}

void font_blit_glyph_native(uint32_t *dst, uint32_t dst_w, uint32_t dst_h,
                            uint32_t dst_stride_px, uint32_t px, uint32_t py,
                            uint8_t ch, uint32_t fg, uint32_t bg)
{
    const uint8_t *bits;

    if (!dst)
    {
        return;
    }

    bits = _glyph_bits_for(ch);

    for (uint32_t row = 0; row < FONT_GLYPH_HEIGHT; row++)
    {
        uint32_t y = py + row;
        uint8_t row_bits = bits[row];

        if (y >= dst_h)
        {
            break;
        }

        for (uint32_t col = 0; col < FONT_GLYPH_WIDTH; col++)
        {
            uint32_t x = px + col;
            uint32_t color;

            if (x >= dst_w)
            {
                break;
            }

            color = (row_bits & (0x80 >> col)) ? fg : bg;
            dst[y * dst_stride_px + x] = color;
        }
    }
}