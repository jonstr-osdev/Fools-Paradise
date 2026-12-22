/*************************************************************************************//*
/
/  kernel/gfx/sw_pbr_span.c -- Stateless Freestanding Clang -O2 SSE2 PBR/Classic Span Kernel
/   - Compiled with -O2 -msse2 -ffreestanding -mno-red-zone (zero libm/heap/global deps).
/   - Exact ADR-03 parity with /lib/sea/sw_pbr.mosl reference rasterizer.
/
*//*************************************************************************************/

#include "gfx/sw_pbr_span.h"
#include <xmmintrin.h>

#define SP_F_TRANS    (1u << 0)
#define SP_F_UNLIT    (1u << 1)
#define SP_F_CUTOUT   (1u << 2)
#define SP_F_ORM      (1u << 3)
#define SP_F_FOG      (1u << 4)
#define SP_F_SUN      (1u << 5)
#define SP_F_SHADOW   (1u << 6)
#define SP_F_GI       (1u << 7)
#define SP_F_ENV      (1u << 8)
#define SP_F_EMISS    (1u << 9)
#define SP_F_ADDITIVE (1u << 10)

#define SP_SHADE_FLAT    0u
#define SP_SHADE_GOURAUD 1u
#define SP_SHADE_PIXEL   2u

#define SP_LIGHT_POINT   1u
#define SP_LIGHT_DIR     2u
#define SP_LIGHT_SPOT    3u

#define SP_PI          3.14159265358979f
#define SP_INV_PI      0.318309886f
#define SP_MIN_ROUGH   0.04f
#define SP_MIN_DENOM   0.001f
#define SP_INV255      0.0039215686f

static inline float sp_clamp(float x, float lo, float hi)
{
    if (x < lo)
    {
        return lo;
    }
    if (x > hi)
    {
        return hi;
    }
    return x;
}

static inline float sp_sqrt(float x)
{
    return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(x)));
}

static inline float sp_rsqrt_nr(float x)
{
    float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
    return y * (1.5f - 0.5f * x * y * y);
}

static inline int32_t sp_floor_i32(float x)
{
    int32_t i = (int32_t)x;
    return (x < (float)i) ? (i - 1) : i;
}

static inline int32_t sp_ceil_i32(float x)
{
    int32_t i = (int32_t)x;
    return (x > (float)i) ? (i + 1) : i;
}

/* Fast freestanding powf(base in [0,1], exp > 0) for Blinn-Phong specular highlight */
static inline float sp_pow_unit(float base, float exp_v)
{
    if (base <= 0.0f)
    {
        return 0.0f;
    }
    if (base >= 1.0f || exp_v <= 0.0f)
    {
        return 1.0f;
    }
    /* Fast integer exponent path for common shininess values, else log2/exp2 approx */
    int32_t ie = (int32_t)(exp_v + 0.5f);
    float diff = exp_v - (float)ie;
    if (ie >= 1 && ie <= 256 && diff > -0.02f && diff < 0.02f)
    {
        float res = 1.0f;
        float b   = base;
        uint32_t e = (uint32_t)ie;
        while (e > 0u)
        {
            if (e & 1u)
            {
                res *= b;
            }
            b *= b;
            e >>= 1u;
        }
        return res;
    }
    /* Bit-level log2 + exp2 polynomial (freestanding, ~0.1% accuracy for specular) */
    union { float f; uint32_t u; } v;
    v.f = base;
    int32_t ex = (int32_t)((v.u >> 23) & 0xFFu) - 127;
    v.u = (v.u & 0x007FFFFFu) | 0x3F800000u;
    float m = v.f - 1.0f;
    float lg2 = (float)ex + m * (1.4426950f - m * (0.7213475f - m * 0.4808983f));
    float p = lg2 * exp_v;
    if (p < -30.0f)
    {
        return 0.0f;
    }
    int32_t ip = sp_floor_i32(p);
    float fp = p - (float)ip;
    float ep = 1.0f + fp * (0.6931472f + fp * (0.2402265f + fp * 0.0555041f));
    v.u = (uint32_t)(ip + 127) << 23;
    return v.f * ep;
}

static inline void sp_tex_tap(const sw_pbr_span_tex_t *tex, float u, float v,
                              uint32_t *i00, uint32_t *i10, uint32_t *i01, uint32_t *i11,
                              float *w00, float *w10, float *w01, float *w11)
{
    int32_t tw = (int32_t)tex->w;
    int32_t th = (int32_t)tex->h;
    if (!(u == u) || u > 1048576.0f || u < -1048576.0f)
    {
        u = 0.0f;
    }
    if (!(v == v) || v > 1048576.0f || v < -1048576.0f)
    {
        v = 0.0f;
    }
    float fu = u - (float)sp_floor_i32(u);
    float fv = v - (float)sp_floor_i32(v);
    float sx = fu * (float)tw - 0.5f;
    float sy = fv * (float)th - 0.5f;
    int32_t x0 = sp_floor_i32(sx);
    int32_t y0 = sp_floor_i32(sy);
    float fx = sx - (float)x0;
    float fy = sy - (float)y0;
    int32_t x1 = x0 + 1;
    int32_t y1 = y0 + 1;

    if ((tw & (tw - 1)) == 0 && (th & (th - 1)) == 0)
    {
        int32_t wm = tw - 1;
        int32_t hm = th - 1;
        x0 &= wm; x1 &= wm;
        y0 &= hm; y1 &= hm;
    }
    else
    {
        if (x0 < 0)
        {
            x0 += tw;
        }
        if (x0 >= tw)
        {
            x0 -= tw;
        }
        if (x1 < 0)
        {
            x1 += tw;
        }
        if (x1 >= tw)
        {
            x1 -= tw;
        }
        if (y0 < 0)
        {
            y0 += th;
        }
        if (y0 >= th)
        {
            y0 -= th;
        }
        if (y1 < 0)
        {
            y1 += th;
        }
        if (y1 >= th)
        {
            y1 -= th;
        }
    }
    uint32_t r0 = (uint32_t)y0 * tex->w;
    uint32_t r1 = (uint32_t)y1 * tex->w;
    *i00 = r0 + (uint32_t)x0;
    *i10 = r0 + (uint32_t)x1;
    *i01 = r1 + (uint32_t)x0;
    *i11 = r1 + (uint32_t)x1;
    float omx = 1.0f - fx;
    float omy = 1.0f - fy;
    *w00 = omx * omy;
    *w10 = fx  * omy;
    *w01 = omx * fy;
    *w11 = fx  * fy;
}

static inline void sp_sample_srgb_lin(const sw_pbr_span_tex_t *tex, const float *lut,
                                      float u, float v, float *r, float *g, float *b, float *a)
{
    if (tex->w == 1u && tex->h == 1u)
    {
        uint32_t p = tex->pixels[0];
        *r = lut[(p >> 16) & 0xFFu];
        *g = lut[(p >> 8)  & 0xFFu];
        *b = lut[p & 0xFFu];
        *a = (float)((p >> 24) & 0xFFu) * SP_INV255;
        return;
    }
    uint32_t i00, i10, i01, i11;
    float w00, w10, w01, w11;
    sp_tex_tap(tex, u, v, &i00, &i10, &i01, &i11, &w00, &w10, &w01, &w11);
    const uint32_t *px = tex->pixels;
    uint32_t p00 = px[i00], p10 = px[i10], p01 = px[i01], p11 = px[i11];
    *r = lut[(p00 >> 16) & 0xFFu] * w00 + lut[(p10 >> 16) & 0xFFu] * w10 +
         lut[(p01 >> 16) & 0xFFu] * w01 + lut[(p11 >> 16) & 0xFFu] * w11;
    *g = lut[(p00 >> 8)  & 0xFFu] * w00 + lut[(p10 >> 8)  & 0xFFu] * w10 +
         lut[(p01 >> 8)  & 0xFFu] * w01 + lut[(p11 >> 8)  & 0xFFu] * w11;
    *b = lut[p00 & 0xFFu]         * w00 + lut[p10 & 0xFFu]         * w10 +
         lut[p01 & 0xFFu]         * w01 + lut[p11 & 0xFFu]         * w11;
    *a = ((float)((p00 >> 24) & 0xFFu) * w00 + (float)((p10 >> 24) & 0xFFu) * w10 +
          (float)((p01 >> 24) & 0xFFu) * w01 + (float)((p11 >> 24) & 0xFFu) * w11) * SP_INV255;
}

static inline void sp_sample_linear(const sw_pbr_span_tex_t *tex,
                                    float u, float v, float *r, float *g, float *b, float *a)
{
    if (tex->w == 1u && tex->h == 1u)
    {
        uint32_t p = tex->pixels[0];
        *r = (float)((p >> 16) & 0xFFu) * SP_INV255;
        *g = (float)((p >> 8)  & 0xFFu) * SP_INV255;
        *b = (float)(p & 0xFFu)         * SP_INV255;
        *a = (float)((p >> 24) & 0xFFu) * SP_INV255;
        return;
    }
    uint32_t i00, i10, i01, i11;
    float w00, w10, w01, w11;
    sp_tex_tap(tex, u, v, &i00, &i10, &i01, &i11, &w00, &w10, &w01, &w11);
    const uint32_t *px = tex->pixels;
    uint32_t p00 = px[i00], p10 = px[i10], p01 = px[i01], p11 = px[i11];
    w00 *= SP_INV255; w10 *= SP_INV255; w01 *= SP_INV255; w11 *= SP_INV255;
    *r = (float)((p00 >> 16) & 0xFFu) * w00 + (float)((p10 >> 16) & 0xFFu) * w10 +
         (float)((p01 >> 16) & 0xFFu) * w01 + (float)((p11 >> 16) & 0xFFu) * w11;
    *g = (float)((p00 >> 8)  & 0xFFu) * w00 + (float)((p10 >> 8)  & 0xFFu) * w10 +
         (float)((p01 >> 8)  & 0xFFu) * w01 + (float)((p11 >> 8)  & 0xFFu) * w11;
    *b = (float)(p00 & 0xFFu)         * w00 + (float)(p10 & 0xFFu)         * w10 +
         (float)(p01 & 0xFFu)         * w01 + (float)(p11 & 0xFFu)         * w11;
    *a = (float)((p00 >> 24) & 0xFFu) * w00 + (float)((p10 >> 24) & 0xFFu) * w10 +
         (float)((p01 >> 24) & 0xFFu) * w01 + (float)((p11 >> 24) & 0xFFu) * w11;
}

static inline float sp_shadow_pcf(const sw_pbr_span_desc_t *d,
                                  float wpx, float wpy, float wpz,
                                  float gnx, float gny, float gnz, float ndotl)
{
    float dcx = wpx - d->sh_cx;
    float dcy = wpy - d->sh_cy;
    float dcz = wpz - d->sh_cz;
    float d2  = dcx * dcx + dcy * dcy + dcz * dcz;
    if (d2 >= d->sh_r_sh * d->sh_r_sh)
    {
        return 1.0f;
    }
    float frac = (d2 > 1e-6f) ? (sp_sqrt(d2) * d->sh_inv_r) : 0.0f;
    float fade = (frac > 0.85f) ? sp_clamp((frac - 0.85f) * 6.6666667f, 0.0f, 1.0f) : 0.0f;

    float bx = wpx + gnx * d->sh_noff;
    float by = wpy + gny * d->sh_noff;
    float bz = wpz + gnz * d->sh_noff;
    const float *m = d->sh_m;
    float cx = m[0] * bx + m[4] * by + m[8]  * bz + m[12];
    float cy = m[1] * bx + m[5] * by + m[9]  * bz + m[13];
    float cz = m[2] * bx + m[6] * by + m[10] * bz + m[14];
    float cw = m[3] * bx + m[7] * by + m[11] * bz + m[15];
    float iw = (cw > 0.0001f || cw < -0.0001f) ? (1.0f / cw) : 1.0f;

    float u    = cx * iw * 0.5f + 0.5f;
    float v    = 0.5f - cy * iw * 0.5f;
    float z_01 = cz * iw * 0.5f + 0.5f;
    if (u <= 0.0f || u >= 1.0f || v <= 0.0f || v >= 1.0f || z_01 <= 0.0f || z_01 >= 1.0f)
    {
        return 1.0f;
    }

    float nl = sp_clamp(ndotl, 0.0f, 1.0f);
    float db = d->sh_slope * (1.0f - nl);
    if (db < 0.0005f)
    {
        db = 0.0005f;
    }
    float zref = z_01 - db;

    uint32_t res = d->sh_res;
    float fx = u * (float)res - 0.5f;
    float fy = v * (float)res - 0.5f;
    int32_t ix0 = sp_floor_i32(fx);
    int32_t iy0 = sp_floor_i32(fy);
    float tx = fx - (float)ix0;
    float ty = fy - (float)iy0;
    int32_t ix1 = ix0 + 1;
    int32_t iy1 = iy0 + 1;
    int32_t irs = (int32_t)res;
    const float *sb = d->sh_buf;

    float d00 = (ix0 >= 0 && ix0 < irs && iy0 >= 0 && iy0 < irs) ? sb[(uint64_t)iy0 * res + (uint64_t)ix0] : 1.0f;
    float d10 = (ix1 >= 0 && ix1 < irs && iy0 >= 0 && iy0 < irs) ? sb[(uint64_t)iy0 * res + (uint64_t)ix1] : 1.0f;
    float d01 = (ix0 >= 0 && ix0 < irs && iy1 >= 0 && iy1 < irs) ? sb[(uint64_t)iy1 * res + (uint64_t)ix0] : 1.0f;
    float d11 = (ix1 >= 0 && ix1 < irs && iy1 >= 0 && iy1 < irs) ? sb[(uint64_t)iy1 * res + (uint64_t)ix1] : 1.0f;

    float s00 = (zref <= d00) ? 1.0f : 0.0f;
    float s10 = (zref <= d10) ? 1.0f : 0.0f;
    float s01 = (zref <= d01) ? 1.0f : 0.0f;
    float s11 = (zref <= d11) ? 1.0f : 0.0f;

    float ptop = s00 + (s10 - s00) * tx;
    float pbot = s01 + (s11 - s01) * tx;
    float pcf  = ptop + (pbot - ptop) * ty;
    return pcf + (1.0f - pcf) * fade;
}

int32_t sw_pbr_tri_hdr(const sw_pbr_span_desc_t *d, const sw_pbr_span_tri_t *t)
{
    int32_t y_lo = (t->min_y > d->band_y0) ? t->min_y : d->band_y0;
    int32_t y_hi = (t->max_y < d->band_y1) ? t->max_y : d->band_y1;
    if (y_lo > y_hi)
    {
        return 0;
    }

    float dy02 = t->y2 - t->y0;
    if (dy02 < 0.001f)
    {
        return 0;
    }
    float inv_dy02 = 1.0f / dy02;
    float dy01 = t->y1 - t->y0;
    float dy12 = t->y2 - t->y1;
    float inv_dy01 = (dy01 > 0.001f) ? (1.0f / dy01) : 0.0f;
    float inv_dy12 = (dy12 > 0.001f) ? (1.0f / dy12) : 0.0f;

    float tri_det = (t->x1 - t->x0) * dy02 - (t->x2 - t->x0) * dy01;
    if (tri_det > -0.0001f && tri_det < 0.0001f)
    {
        return 0;
    }
    float inv_det = 1.0f / tri_det;

    float diz_dx = ((t->iz1 - t->iz0) * dy02 - (t->iz2 - t->iz0) * dy01) * inv_det;
    float du_dx  = ((t->u1  - t->u0)  * dy02 - (t->u2  - t->u0)  * dy01) * inv_det;
    float dv_dx  = ((t->v1  - t->v0)  * dy02 - (t->v2  - t->v0)  * dy01) * inv_det;
    float dwx_dx = ((t->wx1 - t->wx0) * dy02 - (t->wx2 - t->wx0) * dy01) * inv_det;
    float dwy_dx = ((t->wy1 - t->wy0) * dy02 - (t->wy2 - t->wy0) * dy01) * inv_det;
    float dwz_dx = ((t->wz1 - t->wz0) * dy02 - (t->wz2 - t->wz0) * dy01) * inv_det;
    float dnx_dx = ((t->nx1 - t->nx0) * dy02 - (t->nx2 - t->nx0) * dy01) * inv_det;
    float dny_dx = ((t->ny1 - t->ny0) * dy02 - (t->ny2 - t->ny0) * dy01) * inv_det;
    float dnz_dx = ((t->nz1 - t->nz0) * dy02 - (t->nz2 - t->nz0) * dy01) * inv_det;

    int32_t interp_attr = (t->has_tbn != 0);
    float dax_dx = 0.0f, day_dx = 0.0f, daz_dx = 0.0f;
    if (interp_attr)
    {
        dax_dx = ((t->ax1 - t->ax0) * dy02 - (t->ax2 - t->ax0) * dy01) * inv_det;
        day_dx = ((t->ay1 - t->ay0) * dy02 - (t->ay2 - t->ay0) * dy01) * inv_det;
        daz_dx = ((t->az1 - t->az0) * dy02 - (t->az2 - t->az0) * dy01) * inv_det;
    }

    const uint32_t fl   = d->flags;
    const int32_t is_trans  = (fl & SP_F_TRANS)    != 0u;
    const int32_t is_unlit  = (fl & SP_F_UNLIT)    != 0u;
    const int32_t is_cutout = (fl & SP_F_CUTOUT)   != 0u;
    const int32_t is_orm    = (fl & SP_F_ORM)      != 0u;
    const int32_t do_fog    = (fl & SP_F_FOG)      != 0u;
    const int32_t has_sun   = (fl & SP_F_SUN)      != 0u;
    const int32_t has_sh    = (fl & SP_F_SHADOW)   != 0u;
    const int32_t has_gi    = (fl & SP_F_GI)       != 0u;
    const int32_t has_env   = (fl & SP_F_ENV)      != 0u;
    const int32_t has_emiss = (fl & SP_F_EMISS)    != 0u;
    const int32_t is_add    = (fl & SP_F_ADDITIVE) != 0u;

    const float *lut = d->srgb_to_lin;
    const sw_pbr_span_tex_t *t_alb = d->t_alb.pixels ? &d->t_alb : (const sw_pbr_span_tex_t *)0;
    const sw_pbr_span_tex_t *t_nrm = d->t_nrm.pixels ? &d->t_nrm : (const sw_pbr_span_tex_t *)0;
    const sw_pbr_span_tex_t *t_rgh = d->t_rgh.pixels ? &d->t_rgh : (const sw_pbr_span_tex_t *)0;
    const sw_pbr_span_tex_t *t_met = d->t_met.pixels ? &d->t_met : (const sw_pbr_span_tex_t *)0;
    const sw_pbr_span_tex_t *t_ao  = d->t_ao.pixels  ? &d->t_ao  : (const sw_pbr_span_tex_t *)0;
    const sw_pbr_span_tex_t *t_emi = d->t_emi.pixels ? &d->t_emi : (const sw_pbr_span_tex_t *)0;

    const sw_pbr_span_tex_t *t_pri = t_alb ? t_alb : (t_nrm ? t_nrm : (t_rgh ? t_rgh : (t_met ? t_met : (t_ao ? t_ao : t_emi))));
    uint32_t pri_w = t_pri ? t_pri->w : 0u;
    uint32_t pri_h = t_pri ? t_pri->h : 0u;
    int32_t  pri_multi = (pri_w > 1u && pri_h > 1u);
    int32_t  alb_same  = pri_multi && t_alb && t_alb->w == pri_w && t_alb->h == pri_h;
    int32_t  nrm_same  = pri_multi && t_nrm && t_nrm->w == pri_w && t_nrm->h == pri_h;
    int32_t  rgh_same  = pri_multi && t_rgh && t_rgh->w == pri_w && t_rgh->h == pri_h;
    int32_t  met_same  = pri_multi && t_met && t_met->w == pri_w && t_met->h == pri_h;
    int32_t  ao_same   = pri_multi && t_ao  && t_ao->w  == pri_w && t_ao->h  == pri_h;
    int32_t  emi_same  = pri_multi && t_emi && t_emi->w == pri_w && t_emi->h == pri_h;

    const int32_t  max_w   = (int32_t)d->rt_w - 1;
    const uint64_t stride  = (uint64_t)d->rt_w;
    const float    tan_sgn = (t->tan_w < 0.0f) ? -1.0f : 1.0f;
    const float    gnx = t->gnx, gny = t->gny, gnz = t->gnz;
    const float    fog_s2 = d->fog_start * d->fog_start;
    int32_t wrote_any = 0;

    for (int32_t py = y_lo; py <= y_hi; py++)
    {
        float fy = sp_clamp((float)py + 0.5f, t->y0, t->y2);
        float tl = (fy - t->y0) * inv_dy02;
        float xa  = t->x0  + (t->x2  - t->x0)  * tl;
        float iza = t->iz0 + (t->iz2 - t->iz0) * tl;
        float ua  = t->u0  + (t->u2  - t->u0)  * tl;
        float va  = t->v0  + (t->v2  - t->v0)  * tl;
        float wxa = t->wx0 + (t->wx2 - t->wx0) * tl;
        float wya = t->wy0 + (t->wy2 - t->wy0) * tl;
        float wza = t->wz0 + (t->wz2 - t->wz0) * tl;
        float nxa = t->nx0 + (t->nx2 - t->nx0) * tl;
        float nya = t->ny0 + (t->ny2 - t->ny0) * tl;
        float nza = t->nz0 + (t->nz2 - t->nz0) * tl;
        float axa = 0.0f, aya = 0.0f, aza = 0.0f;
        if (interp_attr)
        {
            axa = t->ax0 + (t->ax2 - t->ax0) * tl;
            aya = t->ay0 + (t->ay2 - t->ay0) * tl;
            aza = t->az0 + (t->az2 - t->az0) * tl;
        }

        float xb, izb, ub, vb, wxb, wyb, wzb, nxb, nyb, nzb;
        float axb = 0.0f, ayb = 0.0f, azb = 0.0f;
        if (fy < t->y1 && dy01 > 0.001f)
        {
            float ts = (fy - t->y0) * inv_dy01;
            xb  = t->x0  + (t->x1  - t->x0)  * ts;
            izb = t->iz0 + (t->iz1 - t->iz0) * ts;
            ub  = t->u0  + (t->u1  - t->u0)  * ts;
            vb  = t->v0  + (t->v1  - t->v0)  * ts;
            wxb = t->wx0 + (t->wx1 - t->wx0) * ts;
            wyb = t->wy0 + (t->wy1 - t->wy0) * ts;
            wzb = t->wz0 + (t->wz1 - t->wz0) * ts;
            nxb = t->nx0 + (t->nx1 - t->nx0) * ts;
            nyb = t->ny0 + (t->ny1 - t->ny0) * ts;
            nzb = t->nz0 + (t->nz1 - t->nz0) * ts;
            if (interp_attr)
            {
                axb = t->ax0 + (t->ax1 - t->ax0) * ts;
                ayb = t->ay0 + (t->ay1 - t->ay0) * ts;
                azb = t->az0 + (t->az1 - t->az0) * ts;
            }
        }
        else if (dy12 > 0.001f)
        {
            float ts = (fy - t->y1) * inv_dy12;
            xb  = t->x1  + (t->x2  - t->x1)  * ts;
            izb = t->iz1 + (t->iz2 - t->iz1) * ts;
            ub  = t->u1  + (t->u2  - t->u1)  * ts;
            vb  = t->v1  + (t->v2  - t->v1)  * ts;
            wxb = t->wx1 + (t->wx2 - t->wx1) * ts;
            wyb = t->wy1 + (t->wy2 - t->wy1) * ts;
            wzb = t->wz1 + (t->wz2 - t->wz1) * ts;
            nxb = t->nx1 + (t->nx2 - t->nx1) * ts;
            nyb = t->ny1 + (t->ny2 - t->ny1) * ts;
            nzb = t->nz1 + (t->nz2 - t->nz1) * ts;
            if (interp_attr)
            {
                axb = t->ax1 + (t->ax2 - t->ax1) * ts;
                ayb = t->ay1 + (t->ay2 - t->ay1) * ts;
                azb = t->az1 + (t->az2 - t->az1) * ts;
            }
        }
        else
        {
            xb  = t->x1;  izb = t->iz1; ub  = t->u1;  vb  = t->v1;
            wxb = t->wx1; wyb = t->wy1; wzb = t->wz1;
            nxb = t->nx1; nyb = t->ny1; nzb = t->nz1;
            if (interp_attr)
            {
                axb = t->ax1; ayb = t->ay1; azb = t->az1;
            }
        }

        if (xa > xb)
        {
            float tmp;
            tmp = xa;  xa  = xb;  xb  = tmp;
            tmp = iza; iza = izb; izb = tmp;
            tmp = ua;  ua  = ub;  ub  = tmp;
            tmp = va;  va  = vb;  vb  = tmp;
            tmp = wxa; wxa = wxb; wxb = tmp;
            tmp = wya; wya = wyb; wyb = tmp;
            tmp = wza; wza = wzb; wzb = tmp;
            tmp = nxa; nxa = nxb; nxb = tmp;
            tmp = nya; nya = nyb; nyb = tmp;
            tmp = nza; nza = nzb; nzb = tmp;
            if (interp_attr)
            {
                tmp = axa; axa = axb; axb = tmp;
                tmp = aya; aya = ayb; ayb = tmp;
                tmp = aza; aza = azb; azb = tmp;
            }
        }

        int32_t x0 = sp_ceil_i32(xa - 0.5f);
        int32_t x1 = sp_floor_i32(xb - 0.5f);
        if (x0 < 0)
        {
            x0 = 0;
        }
        if (x1 > max_w)
        {
            x1 = max_w;
        }
        if (x1 < x0)
        {
            continue;
        }

        float dx_sub = ((float)x0 + 0.5f) - xa;
        float iz = iza + diz_dx * dx_sub;
        float uu = ua  + du_dx  * dx_sub;
        float vv = va  + dv_dx  * dx_sub;
        float wx = wxa + dwx_dx * dx_sub;
        float wy = wya + dwy_dx * dx_sub;
        float wz = wza + dwz_dx * dx_sub;
        float nx = nxa + dnx_dx * dx_sub;
        float ny = nya + dny_dx * dx_sub;
        float nz = nza + dnz_dx * dx_sub;
        float ax = axa + dax_dx * dx_sub;
        float ay = aya + day_dx * dx_sub;
        float az = aza + daz_dx * dx_sub;

        uint64_t row_base = (uint64_t)py * stride;
        float *z_row   = d->z_buf + row_base;
        float *hdr_row = d->hdr_buf + (row_base * 4u);

        for (int32_t px = x0; px <= x1; px++)
        {
            if (iz > z_row[px] && iz > 1e-6f)
            {
                float w   = 1.0f / iz;
                float pu  = uu * w;
                float pv  = vv * w;
                float wpx = wx * w;
                float wpy = wy * w;
                float wpz = wz * w;

                uint32_t ti00 = 0, ti10 = 0, ti01 = 0, ti11 = 0;
                float tw00 = 1.0f, tw10 = 0.0f, tw01 = 0.0f, tw11 = 0.0f;
                float tw00n = SP_INV255, tw10n = 0.0f, tw01n = 0.0f, tw11n = 0.0f;
                if (pri_multi)
                {
                    sp_tex_tap(t_pri, pu, pv, &ti00, &ti10, &ti01, &ti11, &tw00, &tw10, &tw01, &tw11);
                    tw00n = tw00 * SP_INV255; tw10n = tw10 * SP_INV255;
                    tw01n = tw01 * SP_INV255; tw11n = tw11 * SP_INV255;
                }

                float base_r = d->base_lin_r;
                float base_g = d->base_lin_g;
                float base_b = d->base_lin_b;
                float alpha  = d->alpha_f;

                if (t_alb)
                {
                    float tr, tg, tb, ta;
                    if (alb_same)
                    {
                        const uint32_t *ap = t_alb->pixels;
                        uint32_t p00 = ap[ti00], p10 = ap[ti10], p01 = ap[ti01], p11 = ap[ti11];
                        ta = (float)((p00 >> 24) & 0xFFu) * tw00n + (float)((p10 >> 24) & 0xFFu) * tw10n +
                             (float)((p01 >> 24) & 0xFFu) * tw01n + (float)((p11 >> 24) & 0xFFu) * tw11n;
                        if (is_cutout && ta < 0.5f)
                        {
                            goto next_pix_hdr;
                        }
                        tr = lut[(p00 >> 16) & 0xFFu] * tw00 + lut[(p10 >> 16) & 0xFFu] * tw10 +
                             lut[(p01 >> 16) & 0xFFu] * tw01 + lut[(p11 >> 16) & 0xFFu] * tw11;
                        tg = lut[(p00 >> 8)  & 0xFFu] * tw00 + lut[(p10 >> 8)  & 0xFFu] * tw10 +
                             lut[(p01 >> 8)  & 0xFFu] * tw01 + lut[(p11 >> 8)  & 0xFFu] * tw11;
                        tb = lut[p00 & 0xFFu]         * tw00 + lut[p10 & 0xFFu]         * tw10 +
                             lut[p01 & 0xFFu]         * tw01 + lut[p11 & 0xFFu]         * tw11;
                    }
                    else
                    {
                        sp_sample_srgb_lin(t_alb, lut, pu, pv, &tr, &tg, &tb, &ta);
                        if (is_cutout && ta < 0.5f)
                        {
                            goto next_pix_hdr;
                        }
                    }
                    base_r *= tr; base_g *= tg; base_b *= tb; alpha *= ta;
                }

                float em_r = 0.0f, em_g = 0.0f, em_b = 0.0f;
                if (has_emiss)
                {
                    if (t_emi)
                    {
                        float er, eg, eb, ea;
                        if (emi_same)
                        {
                            const uint32_t *ep = t_emi->pixels;
                            uint32_t p00 = ep[ti00], p10 = ep[ti10], p01 = ep[ti01], p11 = ep[ti11];
                            er = lut[(p00 >> 16) & 0xFFu] * tw00 + lut[(p10 >> 16) & 0xFFu] * tw10 +
                                 lut[(p01 >> 16) & 0xFFu] * tw01 + lut[(p11 >> 16) & 0xFFu] * tw11;
                            eg = lut[(p00 >> 8)  & 0xFFu] * tw00 + lut[(p10 >> 8)  & 0xFFu] * tw10 +
                                 lut[(p01 >> 8)  & 0xFFu] * tw01 + lut[(p11 >> 8)  & 0xFFu] * tw11;
                            eb = lut[p00 & 0xFFu]         * tw00 + lut[p10 & 0xFFu]         * tw10 +
                                 lut[p01 & 0xFFu]         * tw01 + lut[p11 & 0xFFu]         * tw11;
                        }
                        else
                        {
                            sp_sample_srgb_lin(t_emi, lut, pu, pv, &er, &eg, &eb, &ea);
                        }
                        em_r = er * d->em_r; em_g = eg * d->em_g; em_b = eb * d->em_b;
                    }
                    else
                    {
                        em_r = d->em_r; em_g = d->em_g; em_b = d->em_b;
                    }
                }

                float out_r = base_r + em_r;
                float out_g = base_g + em_g;
                float out_b = base_b + em_b;

                if (!is_unlit)
                {
                    float Nx = gnx, Ny = gny, Nz = gnz;
                    float wnx = nx * w, wny = ny * w, wnz = nz * w;
                    float n_lsq = wnx * wnx + wny * wny + wnz * wnz;
                    if (n_lsq > 1e-6f)
                    {
                        float inv_n = sp_rsqrt_nr(n_lsq);
                        Nx = wnx * inv_n; Ny = wny * inv_n; Nz = wnz * inv_n;
                    }
                    if (t_nrm)
                    {
                        float mr, mg, mb, ma;
                        if (nrm_same)
                        {
                            const uint32_t *np = t_nrm->pixels;
                            uint32_t p00 = np[ti00], p10 = np[ti10], p01 = np[ti01], p11 = np[ti11];
                            mr = (float)((p00 >> 16) & 0xFFu) * tw00n + (float)((p10 >> 16) & 0xFFu) * tw10n +
                                 (float)((p01 >> 16) & 0xFFu) * tw01n + (float)((p11 >> 16) & 0xFFu) * tw11n;
                            mg = (float)((p00 >> 8)  & 0xFFu) * tw00n + (float)((p10 >> 8)  & 0xFFu) * tw10n +
                                 (float)((p01 >> 8)  & 0xFFu) * tw01n + (float)((p11 >> 8)  & 0xFFu) * tw11n;
                            mb = (float)(p00 & 0xFFu)         * tw00n + (float)(p10 & 0xFFu)         * tw10n +
                                 (float)(p01 & 0xFFu)         * tw01n + (float)(p11 & 0xFFu)         * tw11n;
                        }
                        else
                        {
                            sp_sample_linear(t_nrm, pu, pv, &mr, &mg, &mb, &ma);
                        }
                        float twx = ax * w, twy = ay * w, twz = az * w;
                        float ndt = Nx * twx + Ny * twy + Nz * twz;
                        float Tx  = twx - Nx * ndt;
                        float Ty  = twy - Ny * ndt;
                        float Tz  = twz - Nz * ndt;
                        float t_lsq = Tx * Tx + Ty * Ty + Tz * Tz;
                        if (t_lsq > 1e-6f)
                        {
                            float inv_t = sp_rsqrt_nr(t_lsq);
                            Tx *= inv_t; Ty *= inv_t; Tz *= inv_t;
                            float Bx = (Ny * Tz - Nz * Ty) * tan_sgn;
                            float By = (Nz * Tx - Nx * Tz) * tan_sgn;
                            float Bz = (Nx * Ty - Ny * Tx) * tan_sgn;
                            float tnx = (mr * 2.0f - 1.0f) * d->normal_scale;
                            float tny = (mg * 2.0f - 1.0f) * d->normal_scale;
                            float tnz = mb * 2.0f - 1.0f;
                            float rx = Tx * tnx + Bx * tny + Nx * tnz;
                            float ry = Ty * tnx + By * tny + Ny * tnz;
                            float rz = Tz * tnx + Bz * tny + Nz * tnz;
                            float r_lsq = rx * rx + ry * ry + rz * rz;
                            if (r_lsq > 1e-6f)
                            {
                                float inv_r = sp_rsqrt_nr(r_lsq);
                                Nx = rx * inv_r; Ny = ry * inv_r; Nz = rz * inv_r;
                            }
                        }
                    }

                    float rough_s = 1.0f, metal_s = 1.0f, ao_s = 1.0f;
                    if (is_orm && t_rgh)
                    {
                        if (rgh_same)
                        {
                            const uint32_t *rp = t_rgh->pixels;
                            uint32_t p00 = rp[ti00], p10 = rp[ti10], p01 = rp[ti01], p11 = rp[ti11];
                            ao_s    = (float)((p00 >> 16) & 0xFFu) * tw00n + (float)((p10 >> 16) & 0xFFu) * tw10n +
                                      (float)((p01 >> 16) & 0xFFu) * tw01n + (float)((p11 >> 16) & 0xFFu) * tw11n;
                            rough_s = (float)((p00 >> 8)  & 0xFFu) * tw00n + (float)((p10 >> 8)  & 0xFFu) * tw10n +
                                      (float)((p01 >> 8)  & 0xFFu) * tw01n + (float)((p11 >> 8)  & 0xFFu) * tw11n;
                            metal_s = (float)(p00 & 0xFFu)         * tw00n + (float)(p10 & 0xFFu)         * tw10n +
                                      (float)(p01 & 0xFFu)         * tw01n + (float)(p11 & 0xFFu)         * tw11n;
                        }
                        else
                        {
                            float oa;
                            sp_sample_linear(t_rgh, pu, pv, &ao_s, &rough_s, &metal_s, &oa);
                        }
                    }
                    else
                    {
                        if (t_rgh)
                        {
                            if (rgh_same)
                            {
                                const uint32_t *rp = t_rgh->pixels;
                                rough_s = (float)((rp[ti00] >> 16) & 0xFFu) * tw00n + (float)((rp[ti10] >> 16) & 0xFFu) * tw10n +
                                          (float)((rp[ti01] >> 16) & 0xFFu) * tw01n + (float)((rp[ti11] >> 16) & 0xFFu) * tw11n;
                            }
                            else
                            {
                                float g0, b0, a0;
                                sp_sample_linear(t_rgh, pu, pv, &rough_s, &g0, &b0, &a0);
                            }
                        }
                        if (t_met)
                        {
                            if (met_same)
                            {
                                const uint32_t *mp = t_met->pixels;
                                metal_s = (float)((mp[ti00] >> 16) & 0xFFu) * tw00n + (float)((mp[ti10] >> 16) & 0xFFu) * tw10n +
                                          (float)((mp[ti01] >> 16) & 0xFFu) * tw01n + (float)((mp[ti11] >> 16) & 0xFFu) * tw11n;
                            }
                            else
                            {
                                float g0, b0, a0;
                                sp_sample_linear(t_met, pu, pv, &metal_s, &g0, &b0, &a0);
                            }
                        }
                    }
                    if (t_ao)
                    {
                        if (ao_same)
                        {
                            const uint32_t *op = t_ao->pixels;
                            ao_s = (float)((op[ti00] >> 16) & 0xFFu) * tw00n + (float)((op[ti10] >> 16) & 0xFFu) * tw10n +
                                   (float)((op[ti01] >> 16) & 0xFFu) * tw01n + (float)((op[ti11] >> 16) & 0xFFu) * tw11n;
                        }
                        else
                        {
                            float g0, b0, a0;
                            sp_sample_linear(t_ao, pu, pv, &ao_s, &g0, &b0, &a0);
                        }
                    }

                    float rough = sp_clamp(d->roughness * rough_s, SP_MIN_ROUGH, 1.0f);
                    float metal = sp_clamp(d->metallic  * metal_s, 0.0f, 1.0f);
                    float ao    = 1.0f + (ao_s - 1.0f) * d->ao_strength;

                    float alpha_r = rough * rough;
                    float a2      = alpha_r * alpha_r;
                    float a2_m1   = a2 - 1.0f;
                    float r_p1    = rough + 1.0f;
                    float k_g     = (r_p1 * r_p1) * 0.125f;
                    float mk_g    = 1.0f - k_g;
                    float inv_m   = 1.0f - metal;
                    float F0_r    = 0.04f + (base_r - 0.04f) * metal;
                    float F0_g    = 0.04f + (base_g - 0.04f) * metal;
                    float F0_b    = 0.04f + (base_b - 0.04f) * metal;
                    float diff_br = base_r * inv_m * SP_INV_PI;
                    float diff_bg = base_g * inv_m * SP_INV_PI;
                    float diff_bb = base_b * inv_m * SP_INV_PI;

                    float Vx = d->cam_x - wpx, Vy = d->cam_y - wpy, Vz = d->cam_z - wpz;
                    float v_lsq = Vx * Vx + Vy * Vy + Vz * Vz;
                    if (v_lsq > 1e-6f)
                    {
                        float inv_v = sp_rsqrt_nr(v_lsq);
                        Vx *= inv_v; Vy *= inv_v; Vz *= inv_v;
                    }
                    else
                    {
                        Vx = 0.0f; Vy = 0.0f; Vz = 1.0f;
                    }

                    float NdotV = sp_clamp(Nx * Vx + Ny * Vy + Nz * Vz, 0.0f, 1.0f);
                    float den_v = NdotV * mk_g + k_g;
                    if (den_v < SP_MIN_DENOM)
                    {
                        den_v = SP_MIN_DENOM;
                    }
                    float gv = NdotV / den_v;

                    float lo_r = 0.0f, lo_g = 0.0f, lo_b = 0.0f;
                    if (has_sun)
                    {
                        float Lx = d->sun_dx, Ly = d->sun_dy, Lz = d->sun_dz;
                        float NdotL = Nx * Lx + Ny * Ly + Nz * Lz;
                        if (NdotL > 0.0f)
                        {
                            if (NdotL > 1.0f)
                            {
                                NdotL = 1.0f;
                            }
                            float vis = has_sh ? sp_shadow_pcf(d, wpx, wpy, wpz, gnx, gny, gnz, NdotL) : 1.0f;
                            if (vis > 0.0001f)
                            {
                                float Hx = Vx + Lx, Hy = Vy + Ly, Hz = Vz + Lz;
                                float h_lsq = Hx * Hx + Hy * Hy + Hz * Hz;
                                if (h_lsq > 1e-6f)
                                {
                                    float inv_h = sp_rsqrt_nr(h_lsq);
                                    Hx *= inv_h; Hy *= inv_h; Hz *= inv_h;
                                }
                                else
                                {
                                    Hx = Nx;
                                    Hy = Ny;
                                    Hz = Nz;
                                }
                                float NdotH = sp_clamp(Nx * Hx + Ny * Hy + Nz * Hz, 0.0f, 1.0f);
                                float VdotH = sp_clamp(Vx * Hx + Vy * Hy + Vz * Hz, 0.0f, 1.0f);
                                float dt_v  = NdotH * NdotH * a2_m1 + 1.0f;
                                float d_den = SP_PI * dt_v * dt_v;
                                if (d_den < 1e-6f)
                                {
                                    d_den = 1e-6f;
                                }
                                float D = a2 / d_den;
                                float den_l = NdotL * mk_g + k_g;
                                if (den_l < SP_MIN_DENOM)
                                {
                                    den_l = SP_MIN_DENOM;
                                }
                                float G = gv * (NdotL / den_l);
                                float om = 1.0f - VdotH;
                                float om2 = om * om;
                                float om5 = om2 * om2 * om;
                                float Fr = F0_r + (1.0f - F0_r) * om5;
                                float Fg = F0_g + (1.0f - F0_g) * om5;
                                float Fb = F0_b + (1.0f - F0_b) * om5;
                                float sden = 4.0f * NdotV * NdotL;
                                if (sden < SP_MIN_DENOM)
                                {
                                    sden = SP_MIN_DENOM;
                                }
                                float sk = (D * G) / sden;
                                float vn = vis * NdotL;
                                lo_r += ((1.0f - Fr) * diff_br + sk * Fr) * d->sun_lin_r * vn;
                                lo_g += ((1.0f - Fg) * diff_bg + sk * Fg) * d->sun_lin_g * vn;
                                lo_b += ((1.0f - Fb) * diff_bb + sk * Fb) * d->sun_lin_b * vn;
                            }
                        }
                    }

                    int32_t sh_prim_done = has_sun;
                    for (uint32_t li = 0u; li < d->light_count; li++)
                    {
                        const sw_pbr_span_light_t *lt = &d->lights[li];
                        float Lx = 0.0f, Ly = 1.0f, Lz = 0.0f, gain = 0.0f;
                        if (lt->type == SP_LIGHT_DIR)
                        {
                            Lx = -lt->dx; Ly = -lt->dy; Lz = -lt->dz;
                            float d_nl = Nx * Lx + Ny * Ly + Nz * Lz;
                            if (d_nl > 0.0f)
                            {
                                float d_vis = 1.0f;
                                if (!sh_prim_done && has_sh)
                                {
                                    d_vis = sp_shadow_pcf(d, wpx, wpy, wpz, gnx, gny, gnz, d_nl);
                                    sh_prim_done = 1;
                                }
                                gain = lt->intensity * SP_PI * d_vis;
                            }
                        }
                        else
                        {
                            float ldx = lt->px - wpx, ldy = lt->py - wpy, ldz = lt->pz - wpz;
                            float dsq = ldx * ldx + ldy * ldy + ldz * ldz;
                            if (dsq < lt->radius * lt->radius && dsq > 0.0001f)
                            {
                                float inv_d = sp_rsqrt_nr(dsq);
                                float dist  = dsq * inv_d;
                                Lx = ldx * inv_d; Ly = ldy * inv_d; Lz = ldz * inv_d;
                                float att = 1.0f - dist * lt->inv_radius;
                                float spot_mul = 1.0f;
                                if (lt->type == SP_LIGHT_SPOT)
                                {
                                    float cos_a = -(Lx * lt->dx + Ly * lt->dy + Lz * lt->dz);
                                    if (cos_a < lt->spot_cos)
                                    {
                                        spot_mul = 0.0f;
                                    }
                                    else
                                    {
                                        float span = 1.0f - lt->spot_cos;
                                        spot_mul = (span > 0.001f) ? sp_clamp((cos_a - lt->spot_cos) / span, 0.0f, 1.0f) : 1.0f;
                                    }
                                }
                                gain = att * att * lt->intensity * spot_mul * SP_PI;
                            }
                        }
                        if (gain > 0.0001f)
                        {
                            float NdotL = Nx * Lx + Ny * Ly + Nz * Lz;
                            if (NdotL > 0.0f)
                            {
                                if (NdotL > 1.0f)
                                {
                                    NdotL = 1.0f;
                                }
                                float Hx = Vx + Lx, Hy = Vy + Ly, Hz = Vz + Lz;
                                float h_lsq = Hx * Hx + Hy * Hy + Hz * Hz;
                                if (h_lsq > 1e-6f)
                                {
                                    float inv_h = sp_rsqrt_nr(h_lsq);
                                    Hx *= inv_h; Hy *= inv_h; Hz *= inv_h;
                                }
                                else
                                {
                                    Hx = Nx;
                                    Hy = Ny;
                                    Hz = Nz;
                                }
                                float NdotH = sp_clamp(Nx * Hx + Ny * Hy + Nz * Hz, 0.0f, 1.0f);
                                float VdotH = sp_clamp(Vx * Hx + Vy * Hy + Vz * Hz, 0.0f, 1.0f);
                                float dt_v  = NdotH * NdotH * a2_m1 + 1.0f;
                                float d_den = SP_PI * dt_v * dt_v;
                                if (d_den < 1e-6f)
                                {
                                    d_den = 1e-6f;
                                }
                                float D = a2 / d_den;
                                float den_l = NdotL * mk_g + k_g;
                                if (den_l < SP_MIN_DENOM)
                                {
                                    den_l = SP_MIN_DENOM;
                                }
                                float G = gv * (NdotL / den_l);
                                float om = 1.0f - VdotH;
                                float om2 = om * om;
                                float om5 = om2 * om2 * om;
                                float Fr = F0_r + (1.0f - F0_r) * om5;
                                float Fg = F0_g + (1.0f - F0_g) * om5;
                                float Fb = F0_b + (1.0f - F0_b) * om5;
                                float sden = 4.0f * NdotV * NdotL;
                                if (sden < SP_MIN_DENOM)
                                {
                                    sden = SP_MIN_DENOM;
                                }
                                float sk = (D * G) / sden;
                                float gn_l = gain * NdotL;
                                lo_r += ((1.0f - Fr) * diff_br + sk * Fr) * lt->lin_r * gn_l;
                                lo_g += ((1.0f - Fg) * diff_bg + sk * Fg) * lt->lin_g * gn_l;
                                lo_b += ((1.0f - Fb) * diff_bb + sk * Fb) * lt->lin_b * gn_l;
                            }
                        }
                    }

                    float omr  = 1.0f - rough;
                    float mxf  = (omr > F0_r) ? omr : F0_r;
                    float myf  = (omr > F0_g) ? omr : F0_g;
                    float mzf  = (omr > F0_b) ? omr : F0_b;
                    float omv  = 1.0f - NdotV;
                    float omv2 = omv * omv;
                    float omv5 = omv2 * omv2 * omv;
                    float Fer  = F0_r + (mxf - F0_r) * omv5;
                    float Feg  = F0_g + (myf - F0_g) * omv5;
                    float Feb  = F0_b + (mzf - F0_b) * omv5;

                    float irr_r = 0.0f, irr_g = 0.0f, irr_b = 0.0f;
                    if (has_gi)
                    {
                        float gx = (wpx - d->gi_ox) * d->gi_inv_sp;
                        float gy = (wpy - d->gi_oy) * d->gi_inv_sp;
                        float gz = (wpz - d->gi_oz) * d->gi_inv_sp;
                        int32_t x0g = sp_floor_i32(gx);
                        int32_t y0g = sp_floor_i32(gy);
                        int32_t z0g = sp_floor_i32(gz);
                        if (x0g < 0)
                        {
                            x0g = 0;
                        }
                        if (x0g > 7)
                        {
                            x0g = 7;
                        }
                        if (y0g < 0)
                        {
                            y0g = 0;
                        }
                        if (y0g > 3)
                        {
                            y0g = 3;
                        }
                        if (z0g < 0)
                        {
                            z0g = 0;
                        }
                        if (z0g > 7)
                        {
                            z0g = 7;
                        }
                        int32_t x1g = (x0g < 7) ? (x0g + 1) : 7;
                        int32_t y1g = (y0g < 3) ? (y0g + 1) : 3;
                        int32_t z1g = (z0g < 7) ? (z0g + 1) : 7;
                        float txg = sp_clamp(gx - (float)x0g, 0.0f, 1.0f);
                        float tyg = sp_clamp(gy - (float)y0g, 0.0f, 1.0f);
                        float tzg = sp_clamp(gz - (float)z0g, 0.0f, 1.0f);
                        float nx2 = Nx * Nx, ny2 = Ny * Ny, nz2 = Nz * Nz;
                        uint32_t fxo = (Nx >= 0.0f) ? 0u : 3u;
                        uint32_t fyo = (Ny >= 0.0f) ? 6u : 9u;
                        uint32_t fzo = (Nz >= 0.0f) ? 12u : 15u;
                        const float *prb = d->gi_probes;
                        float omxg = 1.0f - txg, omyg = 1.0f - tyg, omzg = 1.0f - tzg;
                        float gw[8];
                        gw[0] = omxg * omyg * omzg; gw[1] = txg * omyg * omzg;
                        gw[2] = omxg * tyg  * omzg; gw[3] = txg * tyg  * omzg;
                        gw[4] = omxg * omyg * tzg;  gw[5] = txg * omyg * tzg;
                        gw[6] = omxg * tyg  * tzg;  gw[7] = txg * tyg  * tzg;
                        uint32_t pi[8];
                        pi[0] = (uint32_t)((z0g * 4 + y0g) * 8 + x0g) * 18u;
                        pi[1] = (uint32_t)((z0g * 4 + y0g) * 8 + x1g) * 18u;
                        pi[2] = (uint32_t)((z0g * 4 + y1g) * 8 + x0g) * 18u;
                        pi[3] = (uint32_t)((z0g * 4 + y1g) * 8 + x1g) * 18u;
                        pi[4] = (uint32_t)((z1g * 4 + y0g) * 8 + x0g) * 18u;
                        pi[5] = (uint32_t)((z1g * 4 + y0g) * 8 + x1g) * 18u;
                        pi[6] = (uint32_t)((z1g * 4 + y1g) * 8 + x0g) * 18u;
                        pi[7] = (uint32_t)((z1g * 4 + y1g) * 8 + x1g) * 18u;
                        for (uint32_t c = 0u; c < 8u; c++)
                        {
                            const float *p = prb + pi[c];
                            float wc = gw[c];
                            irr_r += (p[fxo + 0] * nx2 + p[fyo + 0] * ny2 + p[fzo + 0] * nz2) * wc;
                            irr_g += (p[fxo + 1] * nx2 + p[fyo + 1] * ny2 + p[fzo + 1] * nz2) * wc;
                            irr_b += (p[fxo + 2] * nx2 + p[fyo + 2] * ny2 + p[fzo + 2] * nz2) * wc;
                        }
                        irr_r *= d->gi_gain; irr_g *= d->gi_gain; irr_b *= d->gi_gain;
                    }
                    else if (d->ambient > 0.0001f)
                    {
                        float cny = sp_clamp(Ny, -1.0f, 1.0f);
                        float hr = d->sky_bot_r, hg = d->sky_bot_g, hb = d->sky_bot_b;
                        if (cny >= 0.0f)
                        {
                            hr += (d->sky_top_r - hr) * cny;
                            hg += (d->sky_top_g - hg) * cny;
                            hb += (d->sky_top_b - hb) * cny;
                        }
                        else
                        {
                            float ty = -cny;
                            hr += (d->sky_nad_r - hr) * ty;
                            hg += (d->sky_nad_g - hg) * ty;
                            hb += (d->sky_nad_b - hb) * ty;
                        }
                        float fill = d->ambient * 0.20f;
                        irr_r = hr * d->ambient + fill;
                        irr_g = hg * d->ambient + fill;
                        irr_b = hb * d->ambient + fill;
                    }

                    float two_ndv = 2.0f * (Nx * Vx + Ny * Vy + Nz * Vz);
                    float rx = two_ndv * Nx - Vx;
                    float ry = two_ndv * Ny - Vy;
                    float rz = two_ndv * Nz - Vz;
                    float r_lsq = rx * rx + ry * ry + rz * rz;
                    if (r_lsq > 1e-6f)
                    {
                        float inv_r = sp_rsqrt_nr(r_lsq);
                        rx *= inv_r; ry *= inv_r; rz *= inv_r;
                    }

                    float env_r = 0.0f, env_g = 0.0f, env_b = 0.0f;
                    if (has_env)
                    {
                        float l1 = (rx >= 0.0f ? rx : -rx) + (ry >= 0.0f ? ry : -ry) + (rz >= 0.0f ? rz : -rz);
                        float inv_l1 = (l1 > 1e-6f) ? (1.0f / l1) : 1.0f;
                        float ox = rx * inv_l1, oy = ry * inv_l1, oz = rz * inv_l1;
                        if (oz < 0.0f)
                        {
                            float axo = (ox >= 0.0f ? ox : -ox);
                            float ayo = (oy >= 0.0f ? oy : -oy);
                            float nxo = (1.0f - ayo) * (ox >= 0.0f ? 1.0f : -1.0f);
                            float nyo = (1.0f - axo) * (oy >= 0.0f ? 1.0f : -1.0f);
                            ox = nxo; oy = nyo;
                        }
                        float eu = sp_clamp(ox * 0.5f + 0.5f, 0.0f, 1.0f);
                        float ev = sp_clamp(oy * 0.5f + 0.5f, 0.0f, 1.0f);

                        float csx = eu * 64.0f - 0.5f, csy = ev * 64.0f - 0.5f;
                        int32_t cx0 = sp_floor_i32(csx), cy0 = sp_floor_i32(csy);
                        float cfx = sp_clamp(csx - (float)cx0, 0.0f, 1.0f);
                        float cfy = sp_clamp(csy - (float)cy0, 0.0f, 1.0f);
                        int32_t cx1 = cx0 + 1, cy1 = cy0 + 1;
                        if (cx0 < 0)
                        {
                            cx0 = 0;
                        }
                        if (cx0 > 63)
                        {
                            cx0 = 63;
                        }
                        if (cy0 < 0)
                        {
                            cy0 = 0;
                        }
                        if (cy0 > 63)
                        {
                            cy0 = 63;
                        }
                        if (cx1 < 0)
                        {
                            cx1 = 0;
                        }
                        if (cx1 > 63)
                        {
                            cx1 = 63;
                        }
                        if (cy1 < 0)
                        {
                            cy1 = 0;
                        }
                        if (cy1 > 63)
                        {
                            cy1 = 63;
                        }
                        uint32_t co00 = ((uint32_t)cy0 * 64u + (uint32_t)cx0) * 4u;
                        uint32_t co10 = ((uint32_t)cy0 * 64u + (uint32_t)cx1) * 4u;
                        uint32_t co01 = ((uint32_t)cy1 * 64u + (uint32_t)cx0) * 4u;
                        uint32_t co11 = ((uint32_t)cy1 * 64u + (uint32_t)cx1) * 4u;
                        float cw00 = (1.0f - cfx) * (1.0f - cfy), cw10 = cfx * (1.0f - cfy);
                        float cw01 = (1.0f - cfx) * cfy,          cw11 = cfx * cfy;
                        const float *ep = d->env_pixels;
                        env_r = ep[co00 + 0] * cw00 + ep[co10 + 0] * cw10 + ep[co01 + 0] * cw01 + ep[co11 + 0] * cw11;
                        env_g = ep[co00 + 1] * cw00 + ep[co10 + 1] * cw10 + ep[co01 + 1] * cw01 + ep[co11 + 1] * cw11;
                        env_b = ep[co00 + 2] * cw00 + ep[co10 + 2] * cw10 + ep[co01 + 2] * cw01 + ep[co11 + 2] * cw11;

                        if (alpha_r >= 0.005f)
                        {
                            float rsx = eu * 32.0f - 0.5f, rsy = ev * 32.0f - 0.5f;
                            int32_t rx0 = sp_floor_i32(rsx), ry0 = sp_floor_i32(rsy);
                            float rfx = sp_clamp(rsx - (float)rx0, 0.0f, 1.0f);
                            float rfy = sp_clamp(rsy - (float)ry0, 0.0f, 1.0f);
                            int32_t rx1 = rx0 + 1, ry1 = ry0 + 1;
                            if (rx0 < 0)
                            {
                                rx0 = 0;
                            }
                            if (rx0 > 31)
                            {
                                rx0 = 31;
                            }
                            if (ry0 < 0)
                            {
                                ry0 = 0;
                            }
                            if (ry0 > 31)
                            {
                                ry0 = 31;
                            }
                            if (rx1 < 0)
                            {
                                rx1 = 0;
                            }
                            if (rx1 > 31)
                            {
                                rx1 = 31;
                            }
                            if (ry1 < 0)
                            {
                                ry1 = 0;
                            }
                            if (ry1 > 31)
                            {
                                ry1 = 31;
                            }
                            uint32_t ro00 = ((uint32_t)ry0 * 32u + (uint32_t)rx0) * 4u;
                            uint32_t ro10 = ((uint32_t)ry0 * 32u + (uint32_t)rx1) * 4u;
                            uint32_t ro01 = ((uint32_t)ry1 * 32u + (uint32_t)rx0) * 4u;
                            uint32_t ro11 = ((uint32_t)ry1 * 32u + (uint32_t)rx1) * 4u;
                            float rw00 = (1.0f - rfx) * (1.0f - rfy), rw10 = rfx * (1.0f - rfy);
                            float rw01 = (1.0f - rfx) * rfy,          rw11 = rfx * rfy;
                            const float *rp = d->env_rough;
                            float re = rp[ro00 + 0] * rw00 + rp[ro10 + 0] * rw10 + rp[ro01 + 0] * rw01 + rp[ro11 + 0] * rw11;
                            float ge = rp[ro00 + 1] * rw00 + rp[ro10 + 1] * rw10 + rp[ro01 + 1] * rw01 + rp[ro11 + 1] * rw11;
                            float be = rp[ro00 + 2] * rw00 + rp[ro10 + 2] * rw10 + rp[ro01 + 2] * rw01 + rp[ro11 + 2] * rw11;
                            env_r += (re - env_r) * alpha_r;
                            env_g += (ge - env_g) * alpha_r;
                            env_b += (be - env_b) * alpha_r;
                        }
                    }
                    else
                    {
                        float cry = sp_clamp(ry, -1.0f, 1.0f);
                        float sr = d->sky_bot_r, sg = d->sky_bot_g, sb = d->sky_bot_b;
                        if (cry >= 0.0f)
                        {
                            float t_up = sp_sqrt(cry);
                            sr += (d->sky_top_r - sr) * t_up;
                            sg += (d->sky_top_g - sg) * t_up;
                            sb += (d->sky_top_b - sb) * t_up;
                        }
                        else
                        {
                            float t_dn = sp_clamp(-cry * 1.4f, 0.0f, 1.0f);
                            sr += (d->sky_nad_r - sr) * t_dn;
                            sg += (d->sky_nad_g - sg) * t_dn;
                            sb += (d->sky_nad_b - sb) * t_dn;
                        }
                        env_r = sr + (d->sky_avg_r - sr) * alpha_r;
                        env_g = sg + (d->sky_avg_g - sg) * alpha_r;
                        env_b = sb + (d->sky_avg_b - sb) * alpha_r;
                    }

                    out_r = lo_r + ((1.0f - Fer) * inv_m * base_r * irr_r + env_r * Fer) * ao + em_r;
                    out_g = lo_g + ((1.0f - Feg) * inv_m * base_g * irr_g + env_g * Feg) * ao + em_g;
                    out_b = lo_b + ((1.0f - Feb) * inv_m * base_b * irr_b + env_b * Feb) * ao + em_b;
                }

                if (do_fog)
                {
                    float fdx = wpx - d->cam_x, fdy = wpy - d->cam_y, fdz = wpz - d->cam_z;
                    float fd2 = fdx * fdx + fdy * fdy + fdz * fdz;
                    if (fd2 > fog_s2)
                    {
                        float ft = sp_clamp((sp_sqrt(fd2) - d->fog_start) * d->fog_inv_range, 0.0f, 1.0f);
                        out_r += (d->fog_lin_r - out_r) * ft;
                        out_g += (d->fog_lin_g - out_g) * ft;
                        out_b += (d->fog_lin_b - out_b) * ft;
                    }
                }

                uint64_t poff = (uint64_t)px * 4u;
                if (!is_trans)
                {
                    z_row[px]         = iz;
                    hdr_row[poff + 0] = out_r;
                    hdr_row[poff + 1] = out_g;
                    hdr_row[poff + 2] = out_b;
                    hdr_row[poff + 3] = 1.0f;
                    wrote_any = 1;
                }
                else
                {
                    float eff_a = sp_clamp(alpha, 0.0f, 1.0f);
                    if (eff_a > 0.0001f)
                    {
                        if (is_add)
                        {
                            hdr_row[poff + 0] += out_r * eff_a;
                            hdr_row[poff + 1] += out_g * eff_a;
                            hdr_row[poff + 2] += out_b * eff_a;
                        }
                        else
                        {
                            float inv_a = 1.0f - eff_a;
                            hdr_row[poff + 0] = out_r * eff_a + hdr_row[poff + 0] * inv_a;
                            hdr_row[poff + 1] = out_g * eff_a + hdr_row[poff + 1] * inv_a;
                            hdr_row[poff + 2] = out_b * eff_a + hdr_row[poff + 2] * inv_a;
                        }
                    }
                }
            }
next_pix_hdr:
            iz += diz_dx;
            uu += du_dx; vv += dv_dx;
            wx += dwx_dx; wy += dwy_dx; wz += dwz_dx;
            nx += dnx_dx; ny += dny_dx; nz += dnz_dx;
            if (interp_attr)
            {
                ax += dax_dx;
                ay += day_dx;
                az += daz_dx;
            }
        }
    }
    return wrote_any;
}

int32_t sw_pbr_tri_classic(const sw_pbr_span_desc_t *d, const sw_pbr_span_tri_t *t)
{
    int32_t y_lo = (t->min_y > d->band_y0) ? t->min_y : d->band_y0;
    int32_t y_hi = (t->max_y < d->band_y1) ? t->max_y : d->band_y1;
    if (y_lo > y_hi)
    {
        return 0;
    }

    float dy02 = t->y2 - t->y0;
    if (dy02 < 0.001f)
    {
        return 0;
    }
    float inv_dy02 = 1.0f / dy02;
    float dy01 = t->y1 - t->y0;
    float dy12 = t->y2 - t->y1;
    float inv_dy01 = (dy01 > 0.001f) ? (1.0f / dy01) : 0.0f;
    float inv_dy12 = (dy12 > 0.001f) ? (1.0f / dy12) : 0.0f;

    float tri_det = (t->x1 - t->x0) * dy02 - (t->x2 - t->x0) * dy01;
    if (tri_det > -0.0001f && tri_det < 0.0001f)
    {
        return 0;
    }
    float inv_det = 1.0f / tri_det;

    float diz_dx = ((t->iz1 - t->iz0) * dy02 - (t->iz2 - t->iz0) * dy01) * inv_det;
    float du_dx  = ((t->u1  - t->u0)  * dy02 - (t->u2  - t->u0)  * dy01) * inv_det;
    float dv_dx  = ((t->v1  - t->v0)  * dy02 - (t->v2  - t->v0)  * dy01) * inv_det;
    float dwx_dx = ((t->wx1 - t->wx0) * dy02 - (t->wx2 - t->wx0) * dy01) * inv_det;
    float dwy_dx = ((t->wy1 - t->wy0) * dy02 - (t->wy2 - t->wy0) * dy01) * inv_det;
    float dwz_dx = ((t->wz1 - t->wz0) * dy02 - (t->wz2 - t->wz0) * dy01) * inv_det;
    float dnx_dx = ((t->nx1 - t->nx0) * dy02 - (t->nx2 - t->nx0) * dy01) * inv_det;
    float dny_dx = ((t->ny1 - t->ny0) * dy02 - (t->ny2 - t->ny0) * dy01) * inv_det;
    float dnz_dx = ((t->nz1 - t->nz0) * dy02 - (t->nz2 - t->nz0) * dy01) * inv_det;

    const uint32_t fl   = d->flags;
    const int32_t is_trans  = (fl & SP_F_TRANS)    != 0u;
    const int32_t is_unlit  = (fl & SP_F_UNLIT)    != 0u;
    const int32_t is_cutout = (fl & SP_F_CUTOUT)   != 0u;
    const int32_t do_fog    = (fl & SP_F_FOG)      != 0u;
    const int32_t has_sun   = (fl & SP_F_SUN)      != 0u;
    const int32_t has_sh    = (fl & SP_F_SHADOW)   != 0u;
    const int32_t has_emiss = (fl & SP_F_EMISS)    != 0u;
    const int32_t is_add    = (fl & SP_F_ADDITIVE) != 0u;
    const int32_t has_spec  = (d->specular > 0.001f);
    const int32_t use_gour  = (t->shade_mode == SP_SHADE_GOURAUD && !has_sh);
    const int32_t use_flat  = (t->shade_mode == SP_SHADE_FLAT    && !has_sh);

    float dax_dx = 0.0f, day_dx = 0.0f, daz_dx = 0.0f;
    if (use_gour)
    {
        dax_dx = ((t->ax1 - t->ax0) * dy02 - (t->ax2 - t->ax0) * dy01) * inv_det;
        day_dx = ((t->ay1 - t->ay0) * dy02 - (t->ay2 - t->ay0) * dy01) * inv_det;
        daz_dx = ((t->az1 - t->az0) * dy02 - (t->az2 - t->az0) * dy01) * inv_det;
    }

    const sw_pbr_span_tex_t *t_alb = d->t_alb.pixels ? &d->t_alb : (const sw_pbr_span_tex_t *)0;
    const int32_t  max_w  = (int32_t)d->rt_w - 1;
    const uint64_t stride = (uint64_t)d->rt_w;
    const float    gnx = t->gnx, gny = t->gny, gnz = t->gnz;
    const float    fog_s2 = d->fog_start * d->fog_start;
    int32_t wrote_any = 0;

    for (int32_t py = y_lo; py <= y_hi; py++)
    {
        float fy = sp_clamp((float)py + 0.5f, t->y0, t->y2);
        float tl = (fy - t->y0) * inv_dy02;
        float xa  = t->x0  + (t->x2  - t->x0)  * tl;
        float iza = t->iz0 + (t->iz2 - t->iz0) * tl;
        float ua  = t->u0  + (t->u2  - t->u0)  * tl;
        float va  = t->v0  + (t->v2  - t->v0)  * tl;
        float wxa = t->wx0 + (t->wx2 - t->wx0) * tl;
        float wya = t->wy0 + (t->wy2 - t->wy0) * tl;
        float wza = t->wz0 + (t->wz2 - t->wz0) * tl;
        float nxa = t->nx0 + (t->nx2 - t->nx0) * tl;
        float nya = t->ny0 + (t->ny2 - t->ny0) * tl;
        float nza = t->nz0 + (t->nz2 - t->nz0) * tl;
        float axa = 0.0f, aya = 0.0f, aza = 0.0f;
        if (use_gour)
        {
            axa = t->ax0 + (t->ax2 - t->ax0) * tl;
            aya = t->ay0 + (t->ay2 - t->ay0) * tl;
            aza = t->az0 + (t->az2 - t->az0) * tl;
        }

        float xb, izb, ub, vb, wxb, wyb, wzb, nxb, nyb, nzb;
        float axb = 0.0f, ayb = 0.0f, azb = 0.0f;
        if (fy < t->y1 && dy01 > 0.001f)
        {
            float ts = (fy - t->y0) * inv_dy01;
            xb  = t->x0  + (t->x1  - t->x0)  * ts;
            izb = t->iz0 + (t->iz1 - t->iz0) * ts;
            ub  = t->u0  + (t->u1  - t->u0)  * ts;
            vb  = t->v0  + (t->v1  - t->v0)  * ts;
            wxb = t->wx0 + (t->wx1 - t->wx0) * ts;
            wyb = t->wy0 + (t->wy1 - t->wy0) * ts;
            wzb = t->wz0 + (t->wz1 - t->wz0) * ts;
            nxb = t->nx0 + (t->nx1 - t->nx0) * ts;
            nyb = t->ny0 + (t->ny1 - t->ny0) * ts;
            nzb = t->nz0 + (t->nz1 - t->nz0) * ts;
            if (use_gour)
            {
                axb = t->ax0 + (t->ax1 - t->ax0) * ts;
                ayb = t->ay0 + (t->ay1 - t->ay0) * ts;
                azb = t->az0 + (t->az1 - t->az0) * ts;
            }
        }
        else if (dy12 > 0.001f)
        {
            float ts = (fy - t->y1) * inv_dy12;
            xb  = t->x1  + (t->x2  - t->x1)  * ts;
            izb = t->iz1 + (t->iz2 - t->iz1) * ts;
            ub  = t->u1  + (t->u2  - t->u1)  * ts;
            vb  = t->v1  + (t->v2  - t->v1)  * ts;
            wxb = t->wx1 + (t->wx2 - t->wx1) * ts;
            wyb = t->wy1 + (t->wy2 - t->wy1) * ts;
            wzb = t->wz1 + (t->wz2 - t->wz1) * ts;
            nxb = t->nx1 + (t->nx2 - t->nx1) * ts;
            nyb = t->ny1 + (t->ny2 - t->ny1) * ts;
            nzb = t->nz1 + (t->nz2 - t->nz1) * ts;
            if (use_gour)
            {
                axb = t->ax1 + (t->ax2 - t->ax1) * ts;
                ayb = t->ay1 + (t->ay2 - t->ay1) * ts;
                azb = t->az1 + (t->az2 - t->az1) * ts;
            }
        }
        else
        {
            xb  = t->x1;  izb = t->iz1; ub  = t->u1;  vb  = t->v1;
            wxb = t->wx1; wyb = t->wy1; wzb = t->wz1;
            nxb = t->nx1; nyb = t->ny1; nzb = t->nz1;
            if (use_gour)
            {
                axb = t->ax1;
                ayb = t->ay1;
                azb = t->az1;
            }
        }

        if (xa > xb)
        {
            float tmp;
            tmp = xa;  xa  = xb;  xb  = tmp;
            tmp = iza; iza = izb; izb = tmp;
            tmp = ua;  ua  = ub;  ub  = tmp;
            tmp = va;  va  = vb;  vb  = tmp;
            tmp = wxa; wxa = wxb; wxb = tmp;
            tmp = wya; wya = wyb; wyb = tmp;
            tmp = wza; wza = wzb; wzb = tmp;
            tmp = nxa; nxa = nxb; nxb = tmp;
            tmp = nya; nya = nyb; nyb = tmp;
            tmp = nza; nza = nzb; nzb = tmp;
            if (use_gour)
            {
                tmp = axa; axa = axb; axb = tmp;
                tmp = aya; aya = ayb; ayb = tmp;
                tmp = aza; aza = azb; azb = tmp;
            }
        }

        int32_t x0 = sp_ceil_i32(xa - 0.5f);
        int32_t x1 = sp_floor_i32(xb - 0.5f);
        if (x0 < 0)
        {
            x0 = 0;
        }
        if (x1 > max_w)
        {
            x1 = max_w;
        }
        if (x1 < x0)
        {
            continue;
        }

        float dx_sub = ((float)x0 + 0.5f) - xa;
        float iz = iza + diz_dx * dx_sub;
        float uu = ua  + du_dx  * dx_sub;
        float vv = va  + dv_dx  * dx_sub;
        float wx = wxa + dwx_dx * dx_sub;
        float wy = wya + dwy_dx * dx_sub;
        float wz = wza + dwz_dx * dx_sub;
        float nx = nxa + dnx_dx * dx_sub;
        float ny = nya + dny_dx * dx_sub;
        float nz = nza + dnz_dx * dx_sub;
        float ax = axa + dax_dx * dx_sub;
        float ay = aya + day_dx * dx_sub;
        float az = aza + daz_dx * dx_sub;

        uint64_t row_base = (uint64_t)py * stride;
        float    *z_row   = d->z_buf + row_base;
        uint32_t *col_row = d->ldr_buf + row_base;

        for (int32_t px = x0; px <= x1; px++)
        {
            if (iz > z_row[px] && iz > 1e-6f)
            {
                float w   = 1.0f / iz;
                float ar  = d->base_srgb_r;
                float ag  = d->base_srgb_g;
                float ab  = d->base_srgb_b;
                float alpha = d->alpha_f;

                if (t_alb)
                {
                    float tr, tg, tb, ta;
                    sp_sample_linear(t_alb, uu * w, vv * w, &tr, &tg, &tb, &ta);
                    if (is_cutout && ta < 0.5f)
                    {
                        goto next_pix_cls;
                    }
                    ar *= tr; ag *= tg; ab *= tb; alpha *= ta;
                }

                float cr = ar, cg = ag, cb = ab;
                float wpx = wx * w, wpy = wy * w, wpz = wz * w;
                if (!is_unlit)
                {
                    float lr, lg, lb;
                    if (use_gour)
                    {
                        lr = ax * w; lg = ay * w; lb = az * w;
                    }
                    else if (use_flat)
                    {
                        lr = t->flat_r; lg = t->flat_g; lb = t->flat_b;
                    }
                    else
                    {
                        float Nx = gnx, Ny = gny, Nz = gnz;
                        float wnx = nx * w, wny = ny * w, wnz = nz * w;
                        float n_lsq = wnx * wnx + wny * wny + wnz * wnz;
                        if (n_lsq > 1e-6f)
                        {
                            float inv_n = sp_rsqrt_nr(n_lsq);
                            Nx = wnx * inv_n; Ny = wny * inv_n; Nz = wnz * inv_n;
                        }
                        lr = d->ambient; lg = d->ambient; lb = d->ambient;

                        float vx = d->cam_x - wpx, vy = d->cam_y - wpy, vz = d->cam_z - wpz;
                        float v_lsq = vx * vx + vy * vy + vz * vz;
                        if (v_lsq > 1e-6f)
                        {
                            float inv_v = sp_rsqrt_nr(v_lsq);
                            vx *= inv_v; vy *= inv_v; vz *= inv_v;
                        }
                        else
                        {
                            vx = 0.0f;
                            vy = 0.0f;
                            vz = 1.0f;
                        }

                        float ndotl = Nx * d->sun_dx + Ny * d->sun_dy + Nz * d->sun_dz;
                        if (ndotl > 0.0f)
                        {
                            float vis  = has_sh ? sp_shadow_pcf(d, wpx, wpy, wpz, gnx, gny, gnz, ndotl) : 1.0f;
                            float dmul = ndotl * vis;
                            lr += d->sun_srgb_r * dmul;
                            lg += d->sun_srgb_g * dmul;
                            lb += d->sun_srgb_b * dmul;
                            if (has_spec && vis > 0.001f)
                            {
                                float hx = d->sun_dx + vx, hy = d->sun_dy + vy, hz = d->sun_dz + vz;
                                float h_lsq = hx * hx + hy * hy + hz * hz;
                                if (h_lsq > 1e-6f)
                                {
                                    float ndoth = (Nx * hx + Ny * hy + Nz * hz) * sp_rsqrt_nr(h_lsq);
                                    if (ndoth > 0.0f)
                                    {
                                        float sp = sp_pow_unit(ndoth, d->shininess) * d->specular * vis;
                                        lr += d->sun_srgb_r * sp;
                                        lg += d->sun_srgb_g * sp;
                                        lb += d->sun_srgb_b * sp;
                                    }
                                }
                            }
                        }

                        int32_t sh_prim_done = has_sun;
                        for (uint32_t li = 0u; li < d->light_count; li++)
                        {
                            const sw_pbr_span_light_t *lt = &d->lights[li];
                            float contrib = 0.0f, ldx = 0.0f, ldy = 1.0f, ldz = 0.0f;
                            if (lt->type == SP_LIGHT_DIR)
                            {
                                ldx = -lt->dx; ldy = -lt->dy; ldz = -lt->dz;
                                float pnd = Nx * ldx + Ny * ldy + Nz * ldz;
                                if (pnd > 0.0f)
                                {
                                    float dir_vis = 1.0f;
                                    if (!sh_prim_done && has_sh)
                                    {
                                        dir_vis = sp_shadow_pcf(d, wpx, wpy, wpz, gnx, gny, gnz, pnd);
                                        sh_prim_done = 1;
                                    }
                                    contrib = pnd * lt->intensity * dir_vis;
                                }
                            }
                            else
                            {
                                float tx = lt->px - wpx, ty = lt->py - wpy, tz = lt->pz - wpz;
                                float dsq = tx * tx + ty * ty + tz * tz;
                                if (dsq < lt->radius * lt->radius && dsq > 0.0001f)
                                {
                                    float inv_d = sp_rsqrt_nr(dsq);
                                    float dist  = dsq * inv_d;
                                    ldx = tx * inv_d; ldy = ty * inv_d; ldz = tz * inv_d;
                                    float pnd = Nx * ldx + Ny * ldy + Nz * ldz;
                                    if (pnd > 0.0f)
                                    {
                                        float att = 1.0f - dist * lt->inv_radius;
                                        float spot_mul = 1.0f;
                                        if (lt->type == SP_LIGHT_SPOT)
                                        {
                                            float cos_a = -(ldx * lt->dx + ldy * lt->dy + ldz * lt->dz);
                                            if (cos_a < lt->spot_cos)
                                            {
                                                spot_mul = 0.0f;
                                            }
                                            else
                                            {
                                                float span = 1.0f - lt->spot_cos;
                                                spot_mul = (span > 0.001f) ? sp_clamp((cos_a - lt->spot_cos) / span, 0.0f, 1.0f) : 1.0f;
                                            }
                                        }
                                        contrib = pnd * att * att * lt->intensity * spot_mul;
                                    }
                                }
                            }
                            if (contrib > 0.0001f)
                            {
                                float sp_add = 0.0f;
                                if (has_spec)
                                {
                                    float hx = ldx + vx, hy = ldy + vy, hz = ldz + vz;
                                    float h_lsq = hx * hx + hy * hy + hz * hz;
                                    if (h_lsq > 1e-6f)
                                    {
                                        float ndoth = (Nx * hx + Ny * hy + Nz * hz) * sp_rsqrt_nr(h_lsq);
                                        if (ndoth > 0.0f)
                                        {
                                            sp_add = sp_pow_unit(ndoth, d->shininess) * d->specular * contrib;
                                        }
                                    }
                                }
                                float tot = contrib + sp_add;
                                lr += tot * lt->srgb_r;
                                lg += tot * lt->srgb_g;
                                lb += tot * lt->srgb_b;
                            }
                        }
                        if (has_emiss)
                        {
                            lr += d->em_r; lg += d->em_g; lb += d->em_b;
                        }
                        lr = sp_clamp(lr, 0.0f, 2.0f);
                        lg = sp_clamp(lg, 0.0f, 2.0f);
                        lb = sp_clamp(lb, 0.0f, 2.0f);
                    }
                    cr = ar * lr; cg = ag * lg; cb = ab * lb;
                }

                if (do_fog)
                {
                    float fdx = wpx - d->cam_x, fdy = wpy - d->cam_y, fdz = wpz - d->cam_z;
                    float fd2 = fdx * fdx + fdy * fdy + fdz * fdz;
                    if (fd2 > fog_s2)
                    {
                        float ft = sp_clamp((sp_sqrt(fd2) - d->fog_start) * d->fog_inv_range, 0.0f, 1.0f);
                        cr += (d->fog_srgb_r - cr) * ft;
                        cg += (d->fog_srgb_g - cg) * ft;
                        cb += (d->fog_srgb_b - cb) * ft;
                    }
                }

                int32_t ri = (int32_t)(sp_clamp(cr, 0.0f, 1.0f) * 255.0f + 0.5f);
                int32_t gi = (int32_t)(sp_clamp(cg, 0.0f, 1.0f) * 255.0f + 0.5f);
                int32_t bi = (int32_t)(sp_clamp(cb, 0.0f, 1.0f) * 255.0f + 0.5f);
                uint32_t out_col = 0xFF000000u | ((uint32_t)ri << 16) | ((uint32_t)gi << 8) | (uint32_t)bi;

                if (!is_trans)
                {
                    z_row[px]   = iz;
                    col_row[px] = out_col;
                    wrote_any   = 1;
                }
                else
                {
                    uint32_t a256 = (uint32_t)(sp_clamp(alpha, 0.0f, 1.0f) * 256.0f);
                    if (a256 > 0u)
                    {
                        if (is_add)
                        {
                            uint32_t dst = col_row[px];
                            uint32_t rr = ((dst >> 16) & 0xFFu) + ((((out_col >> 16) & 0xFFu) * a256) >> 8);
                            uint32_t rg = ((dst >> 8)  & 0xFFu) + ((((out_col >> 8)  & 0xFFu) * a256) >> 8);
                            uint32_t rb = (dst & 0xFFu)         + (((out_col & 0xFFu)         * a256) >> 8);
                            if (rr > 255u)
                            {
                                rr = 255u;
                            }
                            if (rg > 255u)
                            {
                                rg = 255u;
                            }
                            if (rb > 255u)
                            {
                                rb = 255u;
                            }
                            col_row[px] = 0xFF000000u | (rr << 16) | (rg << 8) | rb;
                        }
                        else if (a256 >= 256u)
                        {
                            col_row[px] = out_col;
                        }
                        else
                        {
                            uint32_t inv = 256u - a256;
                            uint32_t dst = col_row[px];
                            uint32_t rr = (((out_col >> 16) & 0xFFu) * a256 + ((dst >> 16) & 0xFFu) * inv) >> 8;
                            uint32_t rg = (((out_col >> 8)  & 0xFFu) * a256 + ((dst >> 8)  & 0xFFu) * inv) >> 8;
                            uint32_t rb = ((out_col & 0xFFu)         * a256 + (dst & 0xFFu)         * inv) >> 8;
                            col_row[px] = 0xFF000000u | (rr << 16) | (rg << 8) | rb;
                        }
                    }
                }
            }
next_pix_cls:
            iz += diz_dx;
            uu += du_dx; vv += dv_dx;
            wx += dwx_dx; wy += dwy_dx; wz += dwz_dx;
            nx += dnx_dx; ny += dny_dx; nz += dnz_dx;
            if (use_gour)
            {
                ax += dax_dx;
                ay += day_dx;
                az += daz_dx;
            }
        }
    }
    return wrote_any;
}
