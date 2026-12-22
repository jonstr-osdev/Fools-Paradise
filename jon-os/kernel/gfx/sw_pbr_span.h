/*************************************************************************************//*
/
/  kernel/gfx/sw_pbr_span.h -- Stateless Freestanding Clang -O2 SSE2 PBR/Classic Span Kernel
/   - Zero global state, zero heap allocations; MOSL owns all buffers & pure-MOSL reference path.
/   - Exact ADR-03 Cook-Torrance GGX, TBN normal map, 2x2 PCF shadow, 8-probe Ambient Cube GI,
/     64x64+32x32 octahedral environment reflections, and Classic-Lit/Shadowed Blinn-Phong parity.
/
*//*************************************************************************************/

#ifndef KERNEL_GFX_SW_PBR_SPAN_H
#define KERNEL_GFX_SW_PBR_SPAN_H

#include <stdint.h>

typedef struct sw_pbr_span_light {
    float    px, py, pz;
    float    dx, dy, dz;
    float    radius, inv_radius, intensity, spot_cos;
    float    lin_r, lin_g, lin_b;
    float    srgb_r, srgb_g, srgb_b;
    uint8_t  type;
    uint8_t  _lpad[3];
} sw_pbr_span_light_t;

typedef struct sw_pbr_span_tri {
    float    x0, y0, iz0, u0, v0;
    float    wx0, wy0, wz0, nx0, ny0, nz0, ax0, ay0, az0;
    float    x1, y1, iz1, u1, v1;
    float    wx1, wy1, wz1, nx1, ny1, nz1, ax1, ay1, az1;
    float    x2, y2, iz2, u2, v2;
    float    wx2, wy2, wz2, nx2, ny2, nz2, ax2, ay2, az2;
    int32_t  min_x, max_x, min_y, max_y;
    float    max_invz, tan_w;
    float    gnx, gny, gnz;
    float    flat_r, flat_g, flat_b;
    uint32_t tri_color;
    uint32_t draw_idx;
    uint8_t  has_tbn;
    uint8_t  shade_mode;
    uint8_t  blend_mode;
    uint8_t  flags;
} sw_pbr_span_tri_t;

typedef struct sw_pbr_span_tex {
    const uint32_t *pixels;
    uint32_t        w;
    uint32_t        h;
} sw_pbr_span_tex_t;

typedef struct sw_pbr_span_desc {
    float                     *hdr_buf;
    uint32_t                  *ldr_buf;
    float                     *z_buf;
    const float               *srgb_to_lin;
    const float               *sh_buf;
    const float               *sh_m;
    const float               *gi_probes;
    const float               *env_pixels;
    const float               *env_rough;
    const sw_pbr_span_light_t *lights;

    sw_pbr_span_tex_t          t_alb;
    sw_pbr_span_tex_t          t_nrm;
    sw_pbr_span_tex_t          t_rgh;
    sw_pbr_span_tex_t          t_met;
    sw_pbr_span_tex_t          t_ao;
    sw_pbr_span_tex_t          t_emi;

    uint32_t rt_w, rt_h;
    int32_t  band_y0, band_y1;
    uint32_t light_count;
    uint32_t sh_res;
    uint32_t flags;        /* bit0:trans bit1:unlit bit2:cutout bit3:orm bit4:fog bit5:sun bit6:sh bit7:gi bit8:env bit9:emiss bit10:add */
    uint32_t shade_mode;

    float    cam_x, cam_y, cam_z;
    float    sun_dx, sun_dy, sun_dz;
    float    sun_lin_r, sun_lin_g, sun_lin_b;
    float    sun_srgb_r, sun_srgb_g, sun_srgb_b;
    float    ambient;

    float    sky_top_r, sky_top_g, sky_top_b;
    float    sky_bot_r, sky_bot_g, sky_bot_b;
    float    sky_nad_r, sky_nad_g, sky_nad_b;
    float    sky_avg_r, sky_avg_g, sky_avg_b;

    float    fog_lin_r, fog_lin_g, fog_lin_b;
    float    fog_srgb_r, fog_srgb_g, fog_srgb_b;
    float    fog_start, fog_inv_range;

    float    base_lin_r, base_lin_g, base_lin_b;
    float    base_srgb_r, base_srgb_g, base_srgb_b;
    float    metallic, roughness, ao_strength, normal_scale;
    float    em_r, em_g, em_b;
    float    specular, shininess, alpha_f;

    float    sh_cx, sh_cy, sh_cz;
    float    sh_r_sh, sh_inv_r, sh_noff, sh_slope;
    float    gi_ox, gi_oy, gi_oz, gi_inv_sp, gi_gain;
} sw_pbr_span_desc_t;

int32_t sw_pbr_tri_hdr(const sw_pbr_span_desc_t *d, const sw_pbr_span_tri_t *t);
int32_t sw_pbr_tri_classic(const sw_pbr_span_desc_t *d, const sw_pbr_span_tri_t *t);

#endif
