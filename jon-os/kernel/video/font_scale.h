#ifndef FONT_SCALE_H
#define FONT_SCALE_H

#include <stdint.h>
#include "video/font16.h"

uint32_t font_scale_num(void);
uint32_t font_scale_den(void);
uint32_t font_effective_glyph_w(void);
uint32_t font_effective_glyph_h(void);
uint32_t font_cell_w(void);
uint32_t font_cell_h(void);

#define FONT_EFFECTIVE_GLYPH_W (font_effective_glyph_w())
#define FONT_EFFECTIVE_GLYPH_H (font_effective_glyph_h())
#define FONT_CELL_W            (font_cell_w())
#define FONT_CELL_H            (font_cell_h())

void font_scale_reset_defaults(void);
int  font_set_scale_ratio(uint32_t num, uint32_t den);

void font_blit_glyph_scaled(uint32_t *dst, uint32_t dst_w, uint32_t dst_h,
                            uint32_t dst_stride_px, uint32_t px, uint32_t py,
                            uint8_t ch, uint32_t fg, uint32_t bg);
void font_blit_glyph_native(uint32_t *dst, uint32_t dst_w, uint32_t dst_h,
                            uint32_t dst_stride_px, uint32_t px, uint32_t py,
                            uint8_t ch, uint32_t fg, uint32_t bg);

#endif /* FONT_SCALE_H */