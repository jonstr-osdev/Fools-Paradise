/*************************************************************************************//*
/
/ JON-STR 06-20-2026
/  - Freestanding kernel image decoders: PNG and JPEG (Baseline SOF0 + Progressive SOF2)
/  - Outputs 0xAARRGGBB (PNG) / 0xFFRRGGBB (JPEG) pixel arrays on the calling task heap
/
/  Mental Model:
/    1. PNG (ISO/IEC 15948):
/       Validates the 8-byte signature and walks big-endian length/type/data/CRC32
/       chunks (IHDR, PLTE, tRNS, concatenated IDAT, IEND). Inflates IDAT via shared
/       codec_zlib_inflate into raw filtered scanlines. Unfilters each scanline in
/       place using the 5 PNG filters (None, Sub, Up, Average, Paeth) across either
/       a single pass (non-interlaced) or 7 Adam7 sub-image passes, then unpacks
/       color types 0/2/3/4/6 at bit depths 1/2/4/8/16 with PLTE/tRNS into 0xAARRGGBB.
/
/    2. JPEG (ITU-T T.81 Baseline SOF0/SOF1 + Progressive SOF2):
/       Parses SOI, DQT (8/16-bit quantization tables), DHT (DC/AC canonical MSB-first
/       Huffman tables with 9-bit fast lookup), DRI/RST restart intervals, APPn/COM,
/       SOF0/SOF1/SOF2 frame geometry (1-comp grayscale or 3-comp YCbCr/RGB, 4:4:4,
/       4:2:2, 4:2:0, and general sampling factors), and one or more SOS scans.
/       Baseline interleaved scans stream MCU-by-MCU without storing full-image DCT
/       coefficients; Progressive and multi-scan frames accumulate quantized 8x8 DCT
/       blocks across spectral selection (Ss..Se) and successive approximation (Ah/Al)
/       scans. Each 8x8 block is dequantized, transformed via a separable 2D integer
/       IDCT (12-bit cosine butterflies, level shift +128, clamp [0,255]), upsampled
/       per component sampling factors, and converted via ITU-R BT.601 YCbCr -> RGB
/       (or passthrough RGB/gray) into 0xFFRRGGBB pixels.
/
/    All large decoder tables and workspaces live on the calling task heap and are
/    freed on every exit path, keeping C stack frames well under 4 KiB.
/
*//*************************************************************************************/

#include "codec/codec.h"

/* ======================================================================
   Shared big-endian & byte helpers
   ====================================================================== */

static inline uint16_t _img_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t _img_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           ((uint32_t)p[3]);
}

static inline uint8_t _img_clamp_u8(int32_t v)
{
    if (v < 0)
    {
        return 0U;
    }
    if (v > 255)
    {
        return 255U;
    }
    return (uint8_t)v;
}

/* ======================================================================
   PNG DECODER
   ====================================================================== */

#define PNG_MAX_RAW_BYTES   (160U * 1024U * 1024U)

typedef struct {
    uint32_t w;
    uint32_t h;
    uint8_t  bit_depth;
    uint8_t  color_type;
    uint8_t  interlace;
    uint8_t  channels;
    uint8_t  has_plte;
    uint8_t  has_trns;
    uint16_t plte_count;
    uint16_t trns_gray;
    uint16_t trns_r;
    uint16_t trns_g;
    uint16_t trns_b;
    uint8_t  plte[256U * 3U];
    uint8_t  trns_alpha[256U];
} png_state_t;

static const uint8_t _png_sig[8] = {
    0x89U, 0x50U, 0x4EU, 0x47U, 0x0DU, 0x0AU, 0x1AU, 0x0AU
};

/* IEEE 802.3 CRC-32 nibble table (reflected polynomial 0xEDB88320). */
static const uint32_t _png_crc_nibble[16] = {
    0x00000000U, 0x1DB71064U, 0x3B6E20C8U, 0x26D930ACU,
    0x76DC4190U, 0x6B6B51F4U, 0x4DB26158U, 0x5005713CU,
    0xEDB88320U, 0xF00F9344U, 0xD6D6A3E8U, 0xCB61B38CU,
    0x9B64C2B0U, 0x86D3D2D4U, 0xA00AE278U, 0xBDBDF21CU
};

static uint32_t _png_crc32(const uint8_t *data, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFU;
    for (uint32_t i = 0U; i < len; i++)
    {
        crc ^= (uint32_t)data[i];
        crc = (crc >> 4) ^ _png_crc_nibble[crc & 0x0FU];
        crc = (crc >> 4) ^ _png_crc_nibble[crc & 0x0FU];
    }
    return crc ^ 0xFFFFFFFFU;
}

static inline uint8_t _png_paeth(uint8_t a_u8, uint8_t b_u8, uint8_t c_u8)
{
    int32_t a = (int32_t)a_u8;
    int32_t b = (int32_t)b_u8;
    int32_t c = (int32_t)c_u8;
    int32_t p = a + b - c;
    int32_t pa = p - a;
    int32_t pb = p - b;
    int32_t pc = p - c;

    if (pa < 0)
    {
        pa = -pa;
    }
    if (pb < 0)
    {
        pb = -pb;
    }
    if (pc < 0)
    {
        pc = -pc;
    }

    if (pa <= pb && pa <= pc)
    {
        return a_u8;
    }
    if (pb <= pc)
    {
        return b_u8;
    }
    return c_u8;
}

static int32_t _png_unfilter_pass(uint8_t *buf, uint32_t ph, uint32_t row_bytes, uint32_t bpp)
{
    uint32_t stride = row_bytes + 1U;

    for (uint32_t y = 0U; y < ph; y++)
    {
        uint8_t *row_start = buf + ((uint64_t)y * (uint64_t)stride);
        uint8_t filter = row_start[0];
        uint8_t *cur = row_start + 1U;
        const uint8_t *prev = (y > 0U) ? (row_start - stride + 1U) : (0);

        if (filter == 0U)
        {
            /* None */
        }
        else if (filter == 1U)
        {
            /* Sub */
            for (uint32_t i = bpp; i < row_bytes; i++)
            {
                cur[i] = (uint8_t)(cur[i] + cur[i - bpp]);
            }
        }
        else if (filter == 2U)
        {
            /* Up */
            if (prev)
            {
                for (uint32_t i = 0U; i < row_bytes; i++)
                {
                    cur[i] = (uint8_t)(cur[i] + prev[i]);
                }
            }
        }
        else if (filter == 3U)
        {
            /* Average */
            for (uint32_t i = 0U; i < row_bytes; i++)
            {
                uint32_t a = (i >= bpp) ? (uint32_t)cur[i - bpp] : 0U;
                uint32_t b = prev ? (uint32_t)prev[i] : 0U;
                cur[i] = (uint8_t)(cur[i] + (uint8_t)((a + b) >> 1));
            }
        }
        else if (filter == 4U)
        {
            /* Paeth */
            for (uint32_t i = 0U; i < row_bytes; i++)
            {
                uint8_t a = (i >= bpp) ? cur[i - bpp] : 0U;
                uint8_t b = prev ? prev[i] : 0U;
                uint8_t c = (i >= bpp && prev) ? prev[i - bpp] : 0U;
                cur[i] = (uint8_t)(cur[i] + _png_paeth(a, b, c));
            }
        }
        else
        {
            return CODEC_ERR_CORRUPT;
        }
    }

    return CODEC_OK;
}

static uint8_t _png_scale_gray_sub8(uint32_t sample, uint8_t bit_depth)
{
    if (bit_depth == 1U)
    {
        return (sample != 0U) ? 255U : 0U;
    }
    if (bit_depth == 2U)
    {
        return (uint8_t)(sample * 85U);
    }
    if (bit_depth == 4U)
    {
        return (uint8_t)(sample * 17U);
    }
    return (uint8_t)sample;
}

static uint32_t _png_read_sub8(const uint8_t *row, uint32_t x, uint8_t bit_depth)
{
    if (bit_depth == 1U)
    {
        return ((uint32_t)row[x >> 3] >> (7U - (x & 7U))) & 0x01U;
    }
    if (bit_depth == 2U)
    {
        return ((uint32_t)row[x >> 2] >> (6U - ((x & 3U) << 1))) & 0x03U;
    }
    if (bit_depth == 4U)
    {
        return ((uint32_t)row[x >> 1] >> (4U - ((x & 1U) << 2))) & 0x0FU;
    }
    return (uint32_t)row[x];
}

static int32_t _png_unpack_pass(const png_state_t *st, const uint8_t *raw_pass,
                                uint32_t pw, uint32_t ph, uint32_t row_bytes,
                                uint32_t x0, uint32_t y0, uint32_t dx, uint32_t dy,
                                uint32_t *out_px)
{
    uint32_t stride = row_bytes + 1U;

    for (uint32_t py = 0U; py < ph; py++)
    {
        const uint8_t *row = raw_pass + ((uint64_t)py * (uint64_t)stride) + 1U;
        uint32_t dst_y = y0 + py * dy;
        uint32_t *dst_row = out_px + ((uint64_t)dst_y * (uint64_t)st->w);

        for (uint32_t px = 0U; px < pw; px++)
        {
            uint8_t r = 0U;
            uint8_t g = 0U;
            uint8_t b = 0U;
            uint8_t a = 255U;

            if (st->color_type == 0U)
            {
                /* Grayscale (1, 2, 4, 8, 16-bit) */
                uint32_t raw_sample = 0U;
                uint8_t gray = 0U;
                if (st->bit_depth == 16U)
                {
                    raw_sample = (uint32_t)_img_be16(row + (px * 2U));
                    gray = (uint8_t)(raw_sample >> 8);
                }
                else
                {
                    raw_sample = _png_read_sub8(row, px, st->bit_depth);
                    gray = _png_scale_gray_sub8(raw_sample, st->bit_depth);
                }

                if (st->has_trns && raw_sample == (uint32_t)st->trns_gray)
                {
                    a = 0U;
                }
                r = gray;
                g = gray;
                b = gray;
            }
            else if (st->color_type == 2U)
            {
                /* Truecolor RGB (8 or 16-bit) */
                if (st->bit_depth == 8U)
                {
                    const uint8_t *p = row + (px * 3U);
                    r = p[0];
                    g = p[1];
                    b = p[2];
                    if (st->has_trns &&
                        (uint16_t)r == st->trns_r &&
                        (uint16_t)g == st->trns_g &&
                        (uint16_t)b == st->trns_b)
                    {
                        a = 0U;
                    }
                }
                else
                {
                    const uint8_t *p = row + (px * 6U);
                    uint16_t r16 = _img_be16(p + 0U);
                    uint16_t g16 = _img_be16(p + 2U);
                    uint16_t b16 = _img_be16(p + 4U);
                    if (st->has_trns &&
                        r16 == st->trns_r &&
                        g16 == st->trns_g &&
                        b16 == st->trns_b)
                    {
                        a = 0U;
                    }
                    r = (uint8_t)(r16 >> 8);
                    g = (uint8_t)(g16 >> 8);
                    b = (uint8_t)(b16 >> 8);
                }
            }
            else if (st->color_type == 3U)
            {
                /* Indexed Palette (1, 2, 4, 8-bit) */
                uint32_t idx = _png_read_sub8(row, px, st->bit_depth);
                if (idx >= (uint32_t)st->plte_count)
                {
                    return CODEC_ERR_CORRUPT;
                }
                r = st->plte[idx * 3U + 0U];
                g = st->plte[idx * 3U + 1U];
                b = st->plte[idx * 3U + 2U];
                a = st->trns_alpha[idx];
            }
            else if (st->color_type == 4U)
            {
                /* Grayscale + Alpha (8 or 16-bit) */
                uint8_t gray = 0U;
                if (st->bit_depth == 8U)
                {
                    gray = row[px * 2U + 0U];
                    a = row[px * 2U + 1U];
                }
                else
                {
                    gray = row[px * 4U + 0U];
                    a = row[px * 4U + 2U];
                }
                r = gray;
                g = gray;
                b = gray;
            }
            else
            {
                /* Truecolor RGBA (color_type == 6, 8 or 16-bit) */
                if (st->bit_depth == 8U)
                {
                    const uint8_t *p = row + (px * 4U);
                    r = p[0];
                    g = p[1];
                    b = p[2];
                    a = p[3];
                }
                else
                {
                    const uint8_t *p = row + (px * 8U);
                    r = p[0];
                    g = p[2];
                    b = p[4];
                    a = p[6];
                }
            }

            dst_row[x0 + px * dx] = ((uint32_t)a << 24) |
                                    ((uint32_t)r << 16) |
                                    ((uint32_t)g << 8)  |
                                    (uint32_t)b;
        }
    }

    return CODEC_OK;
}

static bool _png_validate_ihdr(png_state_t *st, const uint8_t *p)
{
    st->w = _img_be32(p + 0U);
    st->h = _img_be32(p + 4U);
    st->bit_depth = p[8];
    st->color_type = p[9];
    uint8_t comp = p[10];
    uint8_t filter = p[11];
    st->interlace = p[12];

    if (st->w == 0U || st->h == 0U ||
        st->w > CODEC_IMG_MAX_DIM || st->h > CODEC_IMG_MAX_DIM)
    {
        return false;
    }

    if (comp != 0U || filter != 0U || (st->interlace != 0U && st->interlace != 1U))
    {
        return false;
    }

    uint8_t bd = st->bit_depth;
    if (st->color_type == 0U)
    {
        st->channels = 1U;
        return (bd == 1U || bd == 2U || bd == 4U || bd == 8U || bd == 16U);
    }
    if (st->color_type == 2U)
    {
        st->channels = 3U;
        return (bd == 8U || bd == 16U);
    }
    if (st->color_type == 3U)
    {
        st->channels = 1U;
        return (bd == 1U || bd == 2U || bd == 4U || bd == 8U);
    }
    if (st->color_type == 4U)
    {
        st->channels = 2U;
        return (bd == 8U || bd == 16U);
    }
    if (st->color_type == 6U)
    {
        st->channels = 4U;
        return (bd == 8U || bd == 16U);
    }

    return false;
}

int32_t codec_decode_png(const uint8_t *data, uint32_t len,
                         uint32_t **out_px, uint32_t *out_w, uint32_t *out_h)
{
    if (!data || !out_px || !out_w || !out_h)
    {
        return CODEC_ERR_INVALID;
    }

    *out_px = (0);
    *out_w = 0U;
    *out_h = 0U;

    /* Minimum PNG: 8B sig + 25B IHDR + 12B IEND = 45 bytes. */
    if (len < 45U || memcmp(data, _png_sig, 8U) != 0)
    {
        return CODEC_ERR_CORRUPT;
    }

    png_state_t *st = (png_state_t *)codec_task_calloc(1U, sizeof(png_state_t));
    uint8_t *idat_copy = (0);
    uint8_t *raw_buf = (0);
    uint32_t *pixels = (0);
    int32_t rc = CODEC_ERR_CORRUPT;

    if (!st)
    {
        return CODEC_ERR_OOM;
    }

    memset(st->trns_alpha, 0xFF, sizeof(st->trns_alpha));

    /* First pass: parse headers, verify CRCs, and locate / count IDAT payloads. */
    uint32_t pos = 8U;
    bool seen_ihdr = false;
    bool seen_iend = false;
    uint32_t idat_count = 0U;
    uint32_t single_idat_off = 0U;
    uint64_t total_idat_bytes = 0U;
    bool idat_closed = false;

    while (pos < len)
    {
        if (len - pos < 12U)
        {
            rc = CODEC_ERR_CORRUPT;
            goto cleanup;
        }

        uint32_t clen = _img_be32(data + pos);
        if (clen > 0x7FFFFFFFU || (uint64_t)pos + 12ULL + (uint64_t)clen > (uint64_t)len)
        {
            rc = CODEC_ERR_CORRUPT;
            goto cleanup;
        }

        const uint8_t *ctype = data + pos + 4U;
        const uint8_t *cpayload = data + pos + 8U;
        uint32_t expected_crc = _img_be32(data + pos + 8U + clen);
        uint32_t actual_crc = _png_crc32(ctype, 4U + clen);
        if (actual_crc != expected_crc)
        {
            rc = CODEC_ERR_CORRUPT;
            goto cleanup;
        }

        uint32_t tag = _img_be32(ctype);

        if (!seen_ihdr)
        {
            if (tag != 0x49484452U || clen != 13U) /* "IHDR" */
            {
                rc = CODEC_ERR_CORRUPT;
                goto cleanup;
            }
            if (!_png_validate_ihdr(st, cpayload))
            {
                rc = CODEC_ERR_UNSUPPORTED;
                goto cleanup;
            }
            seen_ihdr = true;
        }
        else if (tag == 0x49484452U) /* duplicate "IHDR" */
        {
            rc = CODEC_ERR_CORRUPT;
            goto cleanup;
        }
        else if (tag == 0x504C5445U) /* "PLTE" */
        {
            if (idat_count > 0U || clen == 0U || clen > 768U || (clen % 3U) != 0U)
            {
                rc = CODEC_ERR_CORRUPT;
                goto cleanup;
            }
            st->plte_count = (uint16_t)(clen / 3U);
            memcpy(st->plte, cpayload, (size_t)clen);
            st->has_plte = 1U;
        }
        else if (tag == 0x74524E53U) /* "tRNS" */
        {
            if (idat_count > 0U)
            {
                rc = CODEC_ERR_CORRUPT;
                goto cleanup;
            }
            if (st->color_type == 0U)
            {
                if (clen != 2U)
                {
                    rc = CODEC_ERR_CORRUPT;
                    goto cleanup;
                }
                st->trns_gray = _img_be16(cpayload);
                st->has_trns = 1U;
            }
            else if (st->color_type == 2U)
            {
                if (clen != 6U)
                {
                    rc = CODEC_ERR_CORRUPT;
                    goto cleanup;
                }
                st->trns_r = _img_be16(cpayload + 0U);
                st->trns_g = _img_be16(cpayload + 2U);
                st->trns_b = _img_be16(cpayload + 4U);
                st->has_trns = 1U;
            }
            else if (st->color_type == 3U)
            {
                if (!st->has_plte || clen > (uint32_t)st->plte_count)
                {
                    rc = CODEC_ERR_CORRUPT;
                    goto cleanup;
                }
                memcpy(st->trns_alpha, cpayload, (size_t)clen);
                st->has_trns = 1U;
            }
            else
            {
                rc = CODEC_ERR_CORRUPT;
                goto cleanup;
            }
        }
        else if (tag == 0x49444154U) /* "IDAT" */
        {
            if (idat_closed)
            {
                rc = CODEC_ERR_CORRUPT;
                goto cleanup;
            }
            if (idat_count == 0U)
            {
                single_idat_off = pos + 8U;
            }
            idat_count++;
            total_idat_bytes += (uint64_t)clen;
        }
        else if (tag == 0x49454E44U) /* "IEND" */
        {
            if (clen != 0U)
            {
                rc = CODEC_ERR_CORRUPT;
                goto cleanup;
            }
            seen_iend = true;
            pos += 12U;
            break;
        }
        else
        {
            if (idat_count > 0U)
            {
                idat_closed = true;
            }
            /* Reject unknown critical chunks (bit 5 of first byte == 0). */
            if ((ctype[0] & 0x20U) == 0U)
            {
                rc = CODEC_ERR_UNSUPPORTED;
                goto cleanup;
            }
        }

        pos += 12U + clen;
    }

    if (!seen_ihdr || !seen_iend || idat_count == 0U || total_idat_bytes == 0U ||
        total_idat_bytes > (uint64_t)len)
    {
        rc = CODEC_ERR_CORRUPT;
        goto cleanup;
    }

    if (st->color_type == 3U && !st->has_plte)
    {
        rc = CODEC_ERR_CORRUPT;
        goto cleanup;
    }

    /* Point directly at single IDAT or concatenate multi-IDAT payloads. */
    const uint8_t *idat_ptr = (0);
    uint32_t idat_len = (uint32_t)total_idat_bytes;

    if (idat_count == 1U)
    {
        idat_ptr = data + single_idat_off;
    }
    else
    {
        idat_copy = (uint8_t *)codec_task_alloc((size_t)idat_len);
        if (!idat_copy)
        {
            rc = CODEC_ERR_OOM;
            goto cleanup;
        }

        uint32_t scan_pos = 8U;
        uint32_t dst_off = 0U;
        while (scan_pos < len)
        {
            uint32_t clen = _img_be32(data + scan_pos);
            uint32_t tag = _img_be32(data + scan_pos + 4U);
            if (tag == 0x49444154U && clen > 0U)
            {
                memcpy(idat_copy + dst_off, data + scan_pos + 8U, (size_t)clen);
                dst_off += clen;
            }
            if (tag == 0x49454E44U)
            {
                break;
            }
            scan_pos += 12U + clen;
        }
        idat_ptr = idat_copy;
    }

    /* Compute exact expected inflated scanline size (non-interlaced or Adam7). */
    static const uint32_t adam7_x0[7] = { 0U, 4U, 0U, 2U, 0U, 1U, 0U };
    static const uint32_t adam7_y0[7] = { 0U, 0U, 4U, 0U, 2U, 0U, 1U };
    static const uint32_t adam7_dx[7] = { 8U, 8U, 4U, 4U, 2U, 2U, 1U };
    static const uint32_t adam7_dy[7] = { 8U, 8U, 8U, 4U, 4U, 2U, 2U };

    uint32_t bpp_bits = (uint32_t)st->channels * (uint32_t)st->bit_depth;
    uint32_t filter_bpp = (bpp_bits + 7U) >> 3;
    uint32_t pass_count = (st->interlace == 1U) ? 7U : 1U;
    uint64_t expected_raw = 0U;

    for (uint32_t p = 0U; p < pass_count; p++)
    {
        uint32_t x0 = (st->interlace == 1U) ? adam7_x0[p] : 0U;
        uint32_t y0 = (st->interlace == 1U) ? adam7_y0[p] : 0U;
        uint32_t dx = (st->interlace == 1U) ? adam7_dx[p] : 1U;
        uint32_t dy = (st->interlace == 1U) ? adam7_dy[p] : 1U;
        uint32_t pw = (st->w > x0) ? ((st->w - x0 + dx - 1U) / dx) : 0U;
        uint32_t ph = (st->h > y0) ? ((st->h - y0 + dy - 1U) / dy) : 0U;

        if (pw == 0U || ph == 0U)
        {
            continue;
        }

        uint64_t row_bytes = ((uint64_t)pw * (uint64_t)bpp_bits + 7ULL) >> 3;
        uint64_t pass_bytes = (row_bytes + 1ULL) * (uint64_t)ph;
        expected_raw += pass_bytes;
        if (expected_raw > (uint64_t)PNG_MAX_RAW_BYTES)
        {
            rc = CODEC_ERR_OOM;
            goto cleanup;
        }
    }

    raw_buf = (uint8_t *)codec_task_alloc((size_t)expected_raw);
    if (!raw_buf)
    {
        rc = CODEC_ERR_OOM;
        goto cleanup;
    }

    uint32_t inflated_len = 0U;
    rc = codec_zlib_inflate(idat_ptr, idat_len, raw_buf, (uint32_t)expected_raw, &inflated_len);
    if (rc != CODEC_OK)
    {
        goto cleanup;
    }
    if ((uint64_t)inflated_len != expected_raw)
    {
        rc = CODEC_ERR_CORRUPT;
        goto cleanup;
    }

    /* Allocate final task-heap pixel array (overflow guarded by w,h <= 4096). */
    uint64_t px_bytes = (uint64_t)st->w * (uint64_t)st->h * 4ULL;
    pixels = (uint32_t *)codec_task_alloc((size_t)px_bytes);
    if (!pixels)
    {
        rc = CODEC_ERR_OOM;
        goto cleanup;
    }

    uint64_t raw_off = 0U;
    for (uint32_t p = 0U; p < pass_count; p++)
    {
        uint32_t x0 = (st->interlace == 1U) ? adam7_x0[p] : 0U;
        uint32_t y0 = (st->interlace == 1U) ? adam7_y0[p] : 0U;
        uint32_t dx = (st->interlace == 1U) ? adam7_dx[p] : 1U;
        uint32_t dy = (st->interlace == 1U) ? adam7_dy[p] : 1U;
        uint32_t pw = (st->w > x0) ? ((st->w - x0 + dx - 1U) / dx) : 0U;
        uint32_t ph = (st->h > y0) ? ((st->h - y0 + dy - 1U) / dy) : 0U;

        if (pw == 0U || ph == 0U)
        {
            continue;
        }

        uint32_t row_bytes = (uint32_t)(((uint64_t)pw * (uint64_t)bpp_bits + 7ULL) >> 3);
        rc = _png_unfilter_pass(raw_buf + raw_off, ph, row_bytes, filter_bpp);
        if (rc != CODEC_OK)
        {
            goto cleanup;
        }

        rc = _png_unpack_pass(st, raw_buf + raw_off, pw, ph, row_bytes,
                              x0, y0, dx, dy, pixels);
        if (rc != CODEC_OK)
        {
            goto cleanup;
        }

        raw_off += ((uint64_t)row_bytes + 1ULL) * (uint64_t)ph;
    }

    *out_px = pixels;
    *out_w = st->w;
    *out_h = st->h;
    pixels = (0);
    rc = CODEC_OK;

cleanup:
    codec_task_free(pixels);
    codec_task_free(raw_buf);
    codec_task_free(idat_copy);
    codec_task_free(st);
    return rc;
}

/* ======================================================================
   JPEG DECODER (Baseline SOF0/SOF1 + Progressive SOF2)
   ====================================================================== */

#define JPG_FAST_BITS       9U
#define JPG_FAST_SIZE       (1U << JPG_FAST_BITS)
#define JPG_MAX_COMPS       3U
#define JPG_MAX_MCU_BLOCKS  10U
#define JPG_MAX_COEF_BYTES  (128U * 1024U * 1024U)

typedef struct {
    const uint8_t *data;
    uint32_t       len;
    uint32_t       pos;
    uint32_t       bit_buf;   /* MSB-aligned valid bits */
    int32_t        bit_cnt;   /* valid bit count in top of bit_buf */
    uint8_t        marker;    /* non-zero when 0xFF <marker> halted refill */
    uint8_t        eof;       /* non-zero when end of input buffer reached */
} jpg_bits_t;

typedef struct {
    uint16_t fast[JPG_FAST_SIZE]; /* (len << 8) | sym for 1..9 bit codes; 0 = slow/invalid */
    int32_t  maxcode[17];         /* largest code for bit length 1..16 (-1 if none) */
    int32_t  valoffset[17];       /* first_sym[len] - first_code[len] */
    uint8_t  values[256];
    uint8_t  valid;
} jpg_huff_t;

typedef struct {
    uint8_t  id;
    uint8_t  h_samp;
    uint8_t  v_samp;
    uint8_t  tq;
    uint32_t bw;                  /* non-interleaved block columns (ceil(comp_w/8)) */
    uint32_t bh;                  /* non-interleaved block rows (ceil(comp_h/8)) */
    uint32_t stride_blocks;       /* mcu_cols * h_samp */
    uint32_t total_blocks_y;      /* mcu_rows * v_samp */
    int32_t  dc_pred;
    int16_t *coefs;               /* allocated only for progressive or multi-scan frames */
} jpg_comp_t;

typedef struct {
    uint32_t    w;
    uint32_t    h;
    uint32_t    max_h;
    uint32_t    max_v;
    uint32_t    mcu_w;
    uint32_t    mcu_h;
    uint32_t    mcu_cols;
    uint32_t    mcu_rows;
    uint16_t    restart_interval;
    uint8_t     ncomp;
    uint8_t     progressive;
    uint8_t     seen_sof;
    uint8_t     adobe_transform;
    uint8_t     has_adobe;
    uint8_t     qt_valid[4];
    uint16_t    qt[4][64];        /* de-zigzagged natural 8x8 order */
    jpg_huff_t  dc_huff[4];
    jpg_huff_t  ac_huff[4];
    jpg_comp_t  comp[JPG_MAX_COMPS];
    int16_t     blk_tmp[64];
    int32_t     idct_tmp[64];
    uint8_t     mcu_px[JPG_MAX_COMPS][JPG_MAX_MCU_BLOCKS * 64U];
} jpg_state_t;

/* Maps zig-zag index 0..63 to natural row-major 8x8 index 0..63. */
static const uint8_t _jpg_unzig[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

/* ---- JPEG MSB-first entropy bitstream reader ---- */

static void _jpg_bits_init(jpg_bits_t *b, const uint8_t *data, uint32_t len, uint32_t pos)
{
    b->data = data;
    b->len = len;
    b->pos = pos;
    b->bit_buf = 0U;
    b->bit_cnt = 0;
    b->marker = 0U;
    b->eof = 0U;
}

static void _jpg_bits_refill(jpg_bits_t *b)
{
    while (b->bit_cnt <= 24)
    {
        if (b->marker != 0U || b->eof != 0U)
        {
            break;
        }
        if (b->pos >= b->len)
        {
            b->eof = 1U;
            break;
        }

        uint8_t byte = b->data[b->pos++];
        if (byte == 0xFFU)
        {
            while (b->pos < b->len && b->data[b->pos] == 0xFFU)
            {
                b->pos++;
            }
            if (b->pos >= b->len)
            {
                b->eof = 1U;
                break;
            }
            uint8_t next = b->data[b->pos++];
            if (next != 0x00U)
            {
                b->marker = next;
                break;
            }
            /* 0xFF 0x00 represents a literal 0xFF data byte. */
        }

        b->bit_buf |= ((uint32_t)byte << (uint32_t)(24 - b->bit_cnt));
        b->bit_cnt += 8;
    }
}

static inline int32_t _jpg_read_bits(jpg_bits_t *b, uint32_t nbits, uint32_t *out_val)
{
    if (nbits == 0U)
    {
        *out_val = 0U;
        return CODEC_OK;
    }

    if (b->bit_cnt < (int32_t)nbits)
    {
        _jpg_bits_refill(b);
        if (b->bit_cnt < (int32_t)nbits)
        {
            return CODEC_ERR_CORRUPT;
        }
    }

    *out_val = b->bit_buf >> (32U - nbits);
    b->bit_buf <<= nbits;
    b->bit_cnt -= (int32_t)nbits;
    return CODEC_OK;
}

static inline int32_t _jpg_get_bit(jpg_bits_t *b)
{
    if (b->bit_cnt < 1)
    {
        _jpg_bits_refill(b);
        if (b->bit_cnt < 1)
        {
            return -1;
        }
    }

    int32_t bit = (int32_t)(b->bit_buf >> 31);
    b->bit_buf <<= 1;
    b->bit_cnt -= 1;
    return bit;
}

static inline int32_t _jpg_extend(uint32_t val, uint32_t nbits)
{
    if (nbits == 0U)
    {
        return 0;
    }
    uint32_t half = 1U << (nbits - 1U);
    if (val < half)
    {
        return (int32_t)val - (int32_t)((1U << nbits) - 1U);
    }
    return (int32_t)val;
}

/* ---- JPEG canonical Huffman build & decode ---- */

static int32_t _jpg_huff_build(jpg_huff_t *h, const uint8_t *counts, const uint8_t *vals)
{
    memset(h, 0, sizeof(*h));

    uint32_t total = 0U;
    for (uint32_t len = 1U; len <= 16U; len++)
    {
        total += (uint32_t)counts[len - 1U];
    }
    if (total > 256U)
    {
        return CODEC_ERR_CORRUPT;
    }

    memcpy(h->values, vals, (size_t)total);

    int32_t code = 0;
    uint32_t sym_idx = 0U;
    for (uint32_t len = 1U; len <= 16U; len++)
    {
        uint32_t cnt = (uint32_t)counts[len - 1U];
        if (cnt == 0U)
        {
            h->maxcode[len] = -1;
            h->valoffset[len] = 0;
        }
        else
        {
            h->valoffset[len] = (int32_t)sym_idx - code;
            for (uint32_t k = 0U; k < cnt; k++)
            {
                if (code >= (1 << len))
                {
                    return CODEC_ERR_CORRUPT;
                }
                if (len <= JPG_FAST_BITS)
                {
                    uint32_t shift = JPG_FAST_BITS - len;
                    uint32_t start = (uint32_t)code << shift;
                    uint32_t count = 1U << shift;
                    uint16_t entry = (uint16_t)((len << 8) | (uint32_t)vals[sym_idx]);
                    for (uint32_t s = 0U; s < count; s++)
                    {
                        h->fast[start + s] = entry;
                    }
                }
                code++;
                sym_idx++;
            }
            h->maxcode[len] = code - 1;
        }
        code <<= 1;
    }

    h->valid = 1U;
    return CODEC_OK;
}

static int32_t _jpg_huff_decode(jpg_bits_t *b, const jpg_huff_t *h, uint32_t *out_sym)
{
    if (!h->valid)
    {
        return CODEC_ERR_CORRUPT;
    }

    if (b->bit_cnt < 16)
    {
        _jpg_bits_refill(b);
    }

    uint32_t peek = b->bit_buf >> (32U - JPG_FAST_BITS);
    uint16_t entry = h->fast[peek];
    if (entry != 0U)
    {
        uint32_t len = (uint32_t)(entry >> 8);
        if ((int32_t)len > b->bit_cnt)
        {
            return CODEC_ERR_CORRUPT;
        }
        b->bit_buf <<= len;
        b->bit_cnt -= (int32_t)len;
        *out_sym = (uint32_t)(entry & 0xFFU);
        return CODEC_OK;
    }

    int32_t code = 0;
    for (uint32_t len = 1U; len <= 16U; len++)
    {
        if ((int32_t)len > b->bit_cnt)
        {
            return CODEC_ERR_CORRUPT;
        }
        code = (code << 1) | (int32_t)((b->bit_buf >> (32U - len)) & 1U);
        if (code <= h->maxcode[len])
        {
            uint32_t idx = (uint32_t)(code + h->valoffset[len]);
            if (idx >= 256U)
            {
                return CODEC_ERR_CORRUPT;
            }
            b->bit_buf <<= len;
            b->bit_cnt -= (int32_t)len;
            *out_sym = (uint32_t)h->values[idx];
            return CODEC_OK;
        }
    }

    return CODEC_ERR_CORRUPT;
}

/* ---- JPEG restart marker synchronization ---- */

static int32_t _jpg_handle_restart(jpg_bits_t *b, jpg_state_t *st, uint32_t rst_idx, uint32_t *eobrun)
{
    uint8_t expected = (uint8_t)(0xD0U + (rst_idx & 7U));

    b->bit_buf = 0U;
    b->bit_cnt = 0;

    if (b->marker == 0U)
    {
        while (b->pos < b->len && b->data[b->pos] != 0xFFU)
        {
            b->pos++;
        }
        while (b->pos < b->len && b->data[b->pos] == 0xFFU)
        {
            b->pos++;
        }
        if (b->pos >= b->len)
        {
            return CODEC_ERR_CORRUPT;
        }
        b->marker = b->data[b->pos++];
    }

    if (b->marker != expected)
    {
        return CODEC_ERR_CORRUPT;
    }

    b->marker = 0U;
    for (uint32_t c = 0U; c < st->ncomp; c++)
    {
        st->comp[c].dc_pred = 0;
    }
    *eobrun = 0U;
    return CODEC_OK;
}

/* ---- Separable 8x8 integer IDCT (12-bit cosine butterflies) ---- */

static void _jpg_idct_8x8(const int16_t *in_blk, const uint16_t *qt, int32_t *tmp, uint8_t *out_px)
{
    /* cos(k * pi / 16) * 4096 */
    const int64_t C1 = 4017;
    const int64_t C2 = 3784;
    const int64_t C3 = 3406;
    const int64_t C4 = 2896;
    const int64_t C5 = 2276;
    const int64_t C6 = 1567;
    const int64_t C7 = 799;

    /* Pass 1: 1D IDCT across rows (leaves 3 fractional bits in tmp). */
    for (uint32_t r = 0U; r < 8U; r++)
    {
        uint32_t row = r * 8U;
        int64_t x0 = (int64_t)in_blk[row + 0U] * (int64_t)qt[row + 0U];
        int64_t x1 = (int64_t)in_blk[row + 1U] * (int64_t)qt[row + 1U];
        int64_t x2 = (int64_t)in_blk[row + 2U] * (int64_t)qt[row + 2U];
        int64_t x3 = (int64_t)in_blk[row + 3U] * (int64_t)qt[row + 3U];
        int64_t x4 = (int64_t)in_blk[row + 4U] * (int64_t)qt[row + 4U];
        int64_t x5 = (int64_t)in_blk[row + 5U] * (int64_t)qt[row + 5U];
        int64_t x6 = (int64_t)in_blk[row + 6U] * (int64_t)qt[row + 6U];
        int64_t x7 = (int64_t)in_blk[row + 7U] * (int64_t)qt[row + 7U];

        if ((x1 | x2 | x3 | x4 | x5 | x6 | x7) == 0)
        {
            int32_t dc = (int32_t)((x0 * C4 + 512) >> 10);
            tmp[row + 0U] = dc;
            tmp[row + 1U] = dc;
            tmp[row + 2U] = dc;
            tmp[row + 3U] = dc;
            tmp[row + 4U] = dc;
            tmp[row + 5U] = dc;
            tmp[row + 6U] = dc;
            tmp[row + 7U] = dc;
            continue;
        }

        int64_t a0 = (x0 + x4) * C4;
        int64_t a1 = (x0 - x4) * C4;
        int64_t b0 = x2 * C2 + x6 * C6;
        int64_t b1 = x2 * C6 - x6 * C2;

        int64_t e0 = a0 + b0;
        int64_t e1 = a1 + b1;
        int64_t e2 = a1 - b1;
        int64_t e3 = a0 - b0;

        int64_t o0 = x1 * C1 + x3 * C3 + x5 * C5 + x7 * C7;
        int64_t o1 = x1 * C3 - x3 * C7 - x5 * C1 - x7 * C5;
        int64_t o2 = x1 * C5 - x3 * C1 + x5 * C7 + x7 * C3;
        int64_t o3 = x1 * C7 - x3 * C5 + x5 * C3 - x7 * C1;

        tmp[row + 0U] = (int32_t)((e0 + o0 + 512) >> 10);
        tmp[row + 1U] = (int32_t)((e1 + o1 + 512) >> 10);
        tmp[row + 2U] = (int32_t)((e2 + o2 + 512) >> 10);
        tmp[row + 3U] = (int32_t)((e3 + o3 + 512) >> 10);
        tmp[row + 4U] = (int32_t)((e3 - o3 + 512) >> 10);
        tmp[row + 5U] = (int32_t)((e2 - o2 + 512) >> 10);
        tmp[row + 6U] = (int32_t)((e1 - o1 + 512) >> 10);
        tmp[row + 7U] = (int32_t)((e0 - o0 + 512) >> 10);
    }

    /* Pass 2: 1D IDCT down columns, round >> 16, level-shift +128, clamp [0, 255]. */
    for (uint32_t c = 0U; c < 8U; c++)
    {
        int64_t x0 = (int64_t)tmp[0U * 8U + c];
        int64_t x1 = (int64_t)tmp[1U * 8U + c];
        int64_t x2 = (int64_t)tmp[2U * 8U + c];
        int64_t x3 = (int64_t)tmp[3U * 8U + c];
        int64_t x4 = (int64_t)tmp[4U * 8U + c];
        int64_t x5 = (int64_t)tmp[5U * 8U + c];
        int64_t x6 = (int64_t)tmp[6U * 8U + c];
        int64_t x7 = (int64_t)tmp[7U * 8U + c];

        int64_t a0 = (x0 + x4) * C4;
        int64_t a1 = (x0 - x4) * C4;
        int64_t b0 = x2 * C2 + x6 * C6;
        int64_t b1 = x2 * C6 - x6 * C2;

        int64_t e0 = a0 + b0;
        int64_t e1 = a1 + b1;
        int64_t e2 = a1 - b1;
        int64_t e3 = a0 - b0;

        int64_t o0 = x1 * C1 + x3 * C3 + x5 * C5 + x7 * C7;
        int64_t o1 = x1 * C3 - x3 * C7 - x5 * C1 - x7 * C5;
        int64_t o2 = x1 * C5 - x3 * C1 + x5 * C7 + x7 * C3;
        int64_t o3 = x1 * C7 - x3 * C5 + x5 * C3 - x7 * C1;

        out_px[0U * 8U + c] = _img_clamp_u8((int32_t)((e0 + o0 + 32768) >> 16) + 128);
        out_px[1U * 8U + c] = _img_clamp_u8((int32_t)((e1 + o1 + 32768) >> 16) + 128);
        out_px[2U * 8U + c] = _img_clamp_u8((int32_t)((e2 + o2 + 32768) >> 16) + 128);
        out_px[3U * 8U + c] = _img_clamp_u8((int32_t)((e3 + o3 + 32768) >> 16) + 128);
        out_px[4U * 8U + c] = _img_clamp_u8((int32_t)((e3 - o3 + 32768) >> 16) + 128);
        out_px[5U * 8U + c] = _img_clamp_u8((int32_t)((e2 - o2 + 32768) >> 16) + 128);
        out_px[6U * 8U + c] = _img_clamp_u8((int32_t)((e1 - o1 + 32768) >> 16) + 128);
        out_px[7U * 8U + c] = _img_clamp_u8((int32_t)((e0 - o0 + 32768) >> 16) + 128);
    }
}

/* ---- MCU upsampling + YCbCr -> 0xFFRRGGBB output ---- */

static void _jpg_emit_mcu(const jpg_state_t *st, uint32_t mx, uint32_t my, uint32_t *out_px)
{
    uint32_t base_x = mx * st->mcu_w;
    uint32_t base_y = my * st->mcu_h;
    uint32_t lim_x = st->mcu_w;
    uint32_t lim_y = st->mcu_h;
    bool is_rgb = false;

    if (base_x + lim_x > st->w)
    {
        lim_x = st->w - base_x;
    }
    if (base_y + lim_y > st->h)
    {
        lim_y = st->h - base_y;
    }

    if (st->ncomp == 3U)
    {
        if (st->has_adobe && st->adobe_transform == 0U)
        {
            is_rgb = true;
        }
        else if (st->comp[0].id == 'R' && st->comp[1].id == 'G' && st->comp[2].id == 'B')
        {
            is_rgb = true;
        }
    }

    for (uint32_t ly = 0U; ly < lim_y; ly++)
    {
        uint32_t *dst_row = out_px + ((uint64_t)(base_y + ly) * (uint64_t)st->w) + (uint64_t)base_x;

        if (st->ncomp == 1U)
        {
            uint32_t hs = st->comp[0].h_samp;
            uint32_t vs = st->comp[0].v_samp;
            uint32_t cy = (ly * vs) / st->max_v;
            uint32_t by = cy >> 3;
            uint32_t py = cy & 7U;
            for (uint32_t lx = 0U; lx < lim_x; lx++)
            {
                uint32_t cx = (lx * hs) / st->max_h;
                uint32_t bx = cx >> 3;
                uint32_t px = cx & 7U;
                uint8_t yv = st->mcu_px[0][(by * hs + bx) * 64U + py * 8U + px];
                dst_row[lx] = 0xFF000000U | ((uint32_t)yv << 16) | ((uint32_t)yv << 8) | (uint32_t)yv;
            }
        }
        else
        {
            uint32_t hs0 = st->comp[0].h_samp;
            uint32_t vs0 = st->comp[0].v_samp;
            uint32_t hs1 = st->comp[1].h_samp;
            uint32_t vs1 = st->comp[1].v_samp;
            uint32_t hs2 = st->comp[2].h_samp;
            uint32_t vs2 = st->comp[2].v_samp;

            uint32_t cy0 = (ly * vs0) / st->max_v;
            uint32_t cy1 = (ly * vs1) / st->max_v;
            uint32_t cy2 = (ly * vs2) / st->max_v;

            uint32_t by0 = cy0 >> 3;
            uint32_t py0 = cy0 & 7U;
            uint32_t by1 = cy1 >> 3;
            uint32_t py1 = cy1 & 7U;
            uint32_t by2 = cy2 >> 3;
            uint32_t py2 = cy2 & 7U;

            for (uint32_t lx = 0U; lx < lim_x; lx++)
            {
                uint32_t cx0 = (lx * hs0) / st->max_h;
                uint32_t cx1 = (lx * hs1) / st->max_h;
                uint32_t cx2 = (lx * hs2) / st->max_h;

                uint8_t c0 = st->mcu_px[0][(by0 * hs0 + (cx0 >> 3)) * 64U + py0 * 8U + (cx0 & 7U)];
                uint8_t c1 = st->mcu_px[1][(by1 * hs1 + (cx1 >> 3)) * 64U + py1 * 8U + (cx1 & 7U)];
                uint8_t c2 = st->mcu_px[2][(by2 * hs2 + (cx2 >> 3)) * 64U + py2 * 8U + (cx2 & 7U)];

                if (is_rgb)
                {
                    dst_row[lx] = 0xFF000000U | ((uint32_t)c0 << 16) | ((uint32_t)c1 << 8) | (uint32_t)c2;
                }
                else
                {
                    int32_t yv = (int32_t)c0;
                    int32_t cb = (int32_t)c1 - 128;
                    int32_t cr = (int32_t)c2 - 128;

                    uint8_t r = _img_clamp_u8(yv + ((91881 * cr + 32768) >> 16));
                    uint8_t g = _img_clamp_u8(yv + ((-22554 * cb - 46802 * cr + 32768) >> 16));
                    uint8_t b = _img_clamp_u8(yv + ((116130 * cb + 32768) >> 16));

                    dst_row[lx] = 0xFF000000U | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
                }
            }
        }
    }
}

/* ---- Baseline & Progressive block entropy decoders ---- */

static int32_t _jpg_decode_block_baseline(jpg_bits_t *b, const jpg_huff_t *dc_h,
                                          const jpg_huff_t *ac_h, int32_t *dc_pred,
                                          int16_t *out_blk)
{
    memset(out_blk, 0, 64U * sizeof(int16_t));

    /* DC coefficient */
    uint32_t s = 0U;
    int32_t rc = _jpg_huff_decode(b, dc_h, &s);
    if (rc != CODEC_OK || s > 15U)
    {
        return CODEC_ERR_CORRUPT;
    }

    uint32_t bits = 0U;
    rc = _jpg_read_bits(b, s, &bits);
    if (rc != CODEC_OK)
    {
        return rc;
    }

    int32_t diff = _jpg_extend(bits, s);
    *dc_pred += diff;
    out_blk[0] = (int16_t)(*dc_pred);

    /* AC coefficients 1..63 */
    uint32_t k = 1U;
    while (k < 64U)
    {
        uint32_t rs = 0U;
        rc = _jpg_huff_decode(b, ac_h, &rs);
        if (rc != CODEC_OK)
        {
            return rc;
        }

        uint32_t r = rs >> 4;
        uint32_t mag = rs & 0x0FU;

        if (mag == 0U)
        {
            if (r == 15U)
            {
                k += 16U;
                continue;
            }
            if (r == 0U)
            {
                break;
            }
            return CODEC_ERR_CORRUPT;
        }

        if (mag > 15U)
        {
            return CODEC_ERR_CORRUPT;
        }

        k += r;
        if (k >= 64U)
        {
            return CODEC_ERR_CORRUPT;
        }

        rc = _jpg_read_bits(b, mag, &bits);
        if (rc != CODEC_OK)
        {
            return rc;
        }
        out_blk[_jpg_unzig[k]] = (int16_t)_jpg_extend(bits, mag);
        k++;
    }

    return CODEC_OK;
}

static int32_t _jpg_decode_dc_first(jpg_bits_t *b, const jpg_huff_t *dc_h,
                                    int32_t *dc_pred, uint8_t al, int16_t *blk)
{
    uint32_t s = 0U;
    int32_t rc = _jpg_huff_decode(b, dc_h, &s);
    if (rc != CODEC_OK || s > 15U)
    {
        return CODEC_ERR_CORRUPT;
    }

    uint32_t bits = 0U;
    rc = _jpg_read_bits(b, s, &bits);
    if (rc != CODEC_OK)
    {
        return rc;
    }

    int32_t diff = _jpg_extend(bits, s);
    *dc_pred += diff;
    blk[0] = (int16_t)((uint32_t)(*dc_pred) << al);
    return CODEC_OK;
}

static int32_t _jpg_decode_dc_refine(jpg_bits_t *b, uint8_t al, int16_t *blk)
{
    int32_t bit = _jpg_get_bit(b);
    if (bit < 0)
    {
        return CODEC_ERR_CORRUPT;
    }
    if (bit != 0)
    {
        blk[0] = (int16_t)((uint16_t)blk[0] | (uint16_t)(1U << al));
    }
    return CODEC_OK;
}

static int32_t _jpg_decode_ac_first(jpg_bits_t *b, const jpg_huff_t *ac_h,
                                    uint8_t ss, uint8_t se, uint8_t al,
                                    uint32_t *eobrun, int16_t *blk)
{
    if (*eobrun > 0U)
    {
        (*eobrun)--;
        return CODEC_OK;
    }

    uint32_t k = ss;
    while (k <= se)
    {
        uint32_t rs = 0U;
        int32_t rc = _jpg_huff_decode(b, ac_h, &rs);
        if (rc != CODEC_OK)
        {
            return rc;
        }

        uint32_t r = rs >> 4;
        uint32_t s = rs & 0x0FU;

        if (s == 0U)
        {
            if (r == 15U)
            {
                k += 16U;
                continue;
            }
            uint32_t extra = 0U;
            rc = _jpg_read_bits(b, r, &extra);
            if (rc != CODEC_OK)
            {
                return rc;
            }
            *eobrun = (1U << r) + extra - 1U;
            break;
        }

        if (s > 15U)
        {
            return CODEC_ERR_CORRUPT;
        }

        k += r;
        if (k > se)
        {
            return CODEC_ERR_CORRUPT;
        }

        uint32_t bits = 0U;
        rc = _jpg_read_bits(b, s, &bits);
        if (rc != CODEC_OK)
        {
            return rc;
        }

        int32_t val = _jpg_extend(bits, s);
        blk[_jpg_unzig[k]] = (int16_t)((uint32_t)val << al);
        k++;
    }

    return CODEC_OK;
}

static int32_t _jpg_decode_ac_refine(jpg_bits_t *b, const jpg_huff_t *ac_h,
                                     uint8_t ss, uint8_t se, uint8_t al,
                                     uint32_t *eobrun, int16_t *blk)
{
    int32_t p1 = (int32_t)(1U << al);
    int32_t m1 = -(int32_t)(1U << al);
    uint32_t k = ss;

    if (*eobrun == 0U)
    {
        while (k <= se)
        {
            uint32_t rs = 0U;
            int32_t rc = _jpg_huff_decode(b, ac_h, &rs);
            if (rc != CODEC_OK)
            {
                return rc;
            }

            uint32_t r = rs >> 4;
            uint32_t s = rs & 0x0FU;
            int32_t new_val = 0;

            if (s != 0U)
            {
                if (s != 1U)
                {
                    return CODEC_ERR_CORRUPT;
                }
                int32_t sign_bit = _jpg_get_bit(b);
                if (sign_bit < 0)
                {
                    return CODEC_ERR_CORRUPT;
                }
                new_val = (sign_bit != 0) ? p1 : m1;
            }
            else
            {
                if (r != 15U)
                {
                    uint32_t extra = 0U;
                    rc = _jpg_read_bits(b, r, &extra);
                    if (rc != CODEC_OK)
                    {
                        return rc;
                    }
                    *eobrun = (1U << r) + extra;
                    break;
                }
            }

            while (k <= se)
            {
                int16_t *cp = &blk[_jpg_unzig[k]];
                if (*cp != 0)
                {
                    int32_t bit = _jpg_get_bit(b);
                    if (bit < 0)
                    {
                        return CODEC_ERR_CORRUPT;
                    }
                    if (bit != 0 && (((uint16_t)(*cp) & (uint16_t)p1) == 0U))
                    {
                        *cp = (int16_t)(*cp + ((*cp > 0) ? p1 : m1));
                    }
                }
                else
                {
                    if (r == 0U)
                    {
                        break;
                    }
                    r--;
                }
                k++;
            }

            if (k > se)
            {
                return CODEC_ERR_CORRUPT;
            }
            if (s != 0U)
            {
                blk[_jpg_unzig[k]] = (int16_t)new_val;
            }
            k++;
        }
    }

    if (*eobrun > 0U)
    {
        while (k <= se)
        {
            int16_t *cp = &blk[_jpg_unzig[k]];
            if (*cp != 0)
            {
                int32_t bit = _jpg_get_bit(b);
                if (bit < 0)
                {
                    return CODEC_ERR_CORRUPT;
                }
                if (bit != 0 && (((uint16_t)(*cp) & (uint16_t)p1) == 0U))
                {
                    *cp = (int16_t)(*cp + ((*cp > 0) ? p1 : m1));
                }
            }
            k++;
        }
        (*eobrun)--;
    }

    return CODEC_OK;
}

/* ---- Marker segment parsers ---- */

static int32_t _jpg_parse_dqt(jpg_state_t *st, const uint8_t *p, uint32_t seg_len)
{
    uint32_t off = 0U;
    while (off < seg_len)
    {
        uint8_t info = p[off++];
        uint8_t pq = info >> 4;
        uint8_t tq = info & 0x0FU;

        if (pq > 1U || tq > 3U)
        {
            return CODEC_ERR_CORRUPT;
        }

        uint32_t need = (pq == 0U) ? 64U : 128U;
        if (seg_len - off < need)
        {
            return CODEC_ERR_CORRUPT;
        }

        for (uint32_t i = 0U; i < 64U; i++)
        {
            uint16_t qv = (pq == 0U) ? (uint16_t)p[off + i] : _img_be16(p + off + i * 2U);
            if (qv == 0U)
            {
                return CODEC_ERR_CORRUPT;
            }
            st->qt[tq][_jpg_unzig[i]] = qv;
        }

        st->qt_valid[tq] = 1U;
        off += need;
    }

    return CODEC_OK;
}

static int32_t _jpg_parse_dht(jpg_state_t *st, const uint8_t *p, uint32_t seg_len)
{
    uint32_t off = 0U;
    while (off < seg_len)
    {
        if (seg_len - off < 17U)
        {
            return CODEC_ERR_CORRUPT;
        }

        uint8_t info = p[off++];
        uint8_t tc = info >> 4;
        uint8_t th = info & 0x0FU;

        if (tc > 1U || th > 3U)
        {
            return CODEC_ERR_CORRUPT;
        }

        const uint8_t *counts = p + off;
        off += 16U;

        uint32_t total = 0U;
        for (uint32_t i = 0U; i < 16U; i++)
        {
            total += (uint32_t)counts[i];
        }

        if (total > 256U || seg_len - off < total)
        {
            return CODEC_ERR_CORRUPT;
        }

        jpg_huff_t *dst = (tc == 0U) ? &st->dc_huff[th] : &st->ac_huff[th];
        int32_t rc = _jpg_huff_build(dst, counts, p + off);
        if (rc != CODEC_OK)
        {
            return rc;
        }

        off += total;
    }

    return CODEC_OK;
}

static int32_t _jpg_parse_sof(jpg_state_t *st, const uint8_t *p, uint32_t seg_len, bool is_progressive)
{
    if (st->seen_sof)
    {
        return CODEC_ERR_CORRUPT;
    }
    if (seg_len < 6U)
    {
        return CODEC_ERR_CORRUPT;
    }

    uint8_t precision = p[0];
    uint32_t h = (uint32_t)_img_be16(p + 1U);
    uint32_t w = (uint32_t)_img_be16(p + 3U);
    uint8_t ncomp = p[5];

    if (precision != 8U)
    {
        return CODEC_ERR_UNSUPPORTED;
    }
    if (w == 0U || h == 0U || w > CODEC_IMG_MAX_DIM || h > CODEC_IMG_MAX_DIM)
    {
        return CODEC_ERR_UNSUPPORTED;
    }
    if (ncomp != 1U && ncomp != 3U)
    {
        return CODEC_ERR_UNSUPPORTED;
    }
    if (seg_len != (uint32_t)(6U + (uint32_t)ncomp * 3U))
    {
        return CODEC_ERR_CORRUPT;
    }

    st->w = w;
    st->h = h;
    st->ncomp = ncomp;
    st->progressive = is_progressive ? 1U : 0U;
    st->max_h = 1U;
    st->max_v = 1U;

    uint32_t mcu_blocks = 0U;
    for (uint32_t i = 0U; i < ncomp; i++)
    {
        uint8_t cid = p[6U + i * 3U + 0U];
        uint8_t hv  = p[6U + i * 3U + 1U];
        uint8_t tq  = p[6U + i * 3U + 2U];
        uint8_t hs  = hv >> 4;
        uint8_t vs  = hv & 0x0FU;

        if (hs == 0U || hs > 4U || vs == 0U || vs > 4U || tq > 3U)
        {
            return CODEC_ERR_CORRUPT;
        }
        for (uint32_t j = 0U; j < i; j++)
        {
            if (st->comp[j].id == cid)
            {
                return CODEC_ERR_CORRUPT;
            }
        }

        st->comp[i].id = cid;
        st->comp[i].h_samp = hs;
        st->comp[i].v_samp = vs;
        st->comp[i].tq = tq;
        if (hs > st->max_h)
        {
            st->max_h = hs;
        }
        if (vs > st->max_v)
        {
            st->max_v = vs;
        }
        mcu_blocks += (uint32_t)hs * (uint32_t)vs;
    }

    if (mcu_blocks > JPG_MAX_MCU_BLOCKS)
    {
        return CODEC_ERR_UNSUPPORTED;
    }

    st->mcu_w = st->max_h * 8U;
    st->mcu_h = st->max_v * 8U;
    st->mcu_cols = (st->w + st->mcu_w - 1U) / st->mcu_w;
    st->mcu_rows = (st->h + st->mcu_h - 1U) / st->mcu_h;

    for (uint32_t i = 0U; i < ncomp; i++)
    {
        uint32_t cw = (st->w * (uint32_t)st->comp[i].h_samp + st->max_h - 1U) / st->max_h;
        uint32_t ch = (st->h * (uint32_t)st->comp[i].v_samp + st->max_v - 1U) / st->max_v;
        st->comp[i].bw = (cw + 7U) >> 3;
        st->comp[i].bh = (ch + 7U) >> 3;
        st->comp[i].stride_blocks = st->mcu_cols * (uint32_t)st->comp[i].h_samp;
        st->comp[i].total_blocks_y = st->mcu_rows * (uint32_t)st->comp[i].v_samp;
    }

    st->seen_sof = 1U;
    return CODEC_OK;
}

static int32_t _jpg_ensure_coef_buffers(jpg_state_t *st)
{
    uint64_t total_bytes = 0U;

    for (uint32_t c = 0U; c < st->ncomp; c++)
    {
        if (st->comp[c].coefs)
        {
            continue;
        }
        uint64_t nblocks = (uint64_t)st->comp[c].stride_blocks * (uint64_t)st->comp[c].total_blocks_y;
        uint64_t bytes = nblocks * 64ULL * sizeof(int16_t);
        total_bytes += bytes;
        if (total_bytes > (uint64_t)JPG_MAX_COEF_BYTES || bytes == 0U)
        {
            return CODEC_ERR_OOM;
        }
        st->comp[c].coefs = (int16_t *)codec_task_calloc((size_t)(nblocks * 64ULL), sizeof(int16_t));
        if (!st->comp[c].coefs)
        {
            return CODEC_ERR_OOM;
        }
    }

    return CODEC_OK;
}

static int32_t _jpg_decode_scan(jpg_state_t *st, const uint8_t *data, uint32_t len,
                                uint32_t seg_off, uint32_t seg_len,
                                uint32_t **out_pixels, bool *used_coefs,
                                uint32_t *next_pos, uint8_t *next_marker)
{
    if (!st->seen_sof || seg_len < 6U)
    {
        return CODEC_ERR_CORRUPT;
    }

    const uint8_t *p = data + seg_off;
    uint8_t ns = p[0];
    if (ns == 0U || ns > st->ncomp || seg_len != (uint32_t)(4U + (uint32_t)ns * 2U))
    {
        return CODEC_ERR_CORRUPT;
    }

    uint32_t scan_comp[JPG_MAX_COMPS];
    uint8_t scan_td[JPG_MAX_COMPS];
    uint8_t scan_ta[JPG_MAX_COMPS];

    for (uint32_t j = 0U; j < ns; j++)
    {
        uint8_t cid = p[1U + j * 2U + 0U];
        uint8_t tdta = p[1U + j * 2U + 1U];
        uint8_t td = tdta >> 4;
        uint8_t ta = tdta & 0x0FU;

        if (td > 3U || ta > 3U)
        {
            return CODEC_ERR_CORRUPT;
        }

        uint32_t found = 0xFFFFFFFFU;
        for (uint32_t c = 0U; c < st->ncomp; c++)
        {
            if (st->comp[c].id == cid)
            {
                found = c;
                break;
            }
        }
        if (found == 0xFFFFFFFFU)
        {
            return CODEC_ERR_CORRUPT;
        }
        for (uint32_t k = 0U; k < j; k++)
        {
            if (scan_comp[k] == found)
            {
                return CODEC_ERR_CORRUPT;
            }
        }

        scan_comp[j] = found;
        scan_td[j] = td;
        scan_ta[j] = ta;
    }

    uint8_t ss = p[1U + (uint32_t)ns * 2U + 0U];
    uint8_t se = p[1U + (uint32_t)ns * 2U + 1U];
    uint8_t ahal = p[1U + (uint32_t)ns * 2U + 2U];
    uint8_t ah = ahal >> 4;
    uint8_t al = ahal & 0x0FU;

    if (ss > se || se > 63U || ah > 13U || al > 13U)
    {
        return CODEC_ERR_CORRUPT;
    }

    if (!st->progressive)
    {
        if (ss != 0U || se != 63U || ah != 0U || al != 0U)
        {
            return CODEC_ERR_CORRUPT;
        }
    }
    else
    {
        if (ss == 0U && se != 0U)
        {
            return CODEC_ERR_CORRUPT;
        }
        if (ss > 0U && ns != 1U)
        {
            return CODEC_ERR_CORRUPT;
        }
        if (ah != 0U && ah != (uint8_t)(al + 1U))
        {
            return CODEC_ERR_CORRUPT;
        }
    }

    for (uint32_t c = 0U; c < st->ncomp; c++)
    {
        st->comp[c].dc_pred = 0;
    }

    jpg_bits_t bits;
    _jpg_bits_init(&bits, data, len, seg_off + seg_len);
    uint32_t eobrun = 0U;
    uint32_t rst_todo = st->restart_interval;
    uint32_t rst_idx = 0U;

    /* Streaming baseline fast path: single interleaved scan covering all components. */
    if (!st->progressive && ns == st->ncomp && !(*used_coefs))
    {
        for (uint32_t j = 0U; j < ns; j++)
        {
            uint32_t c = scan_comp[j];
            if (!st->qt_valid[st->comp[c].tq] ||
                !st->dc_huff[scan_td[j]].valid ||
                !st->ac_huff[scan_ta[j]].valid)
            {
                return CODEC_ERR_CORRUPT;
            }
        }

        if (!(*out_pixels))
        {
            uint64_t px_bytes = (uint64_t)st->w * (uint64_t)st->h * 4ULL;
            *out_pixels = (uint32_t *)codec_task_alloc((size_t)px_bytes);
            if (!(*out_pixels))
            {
                return CODEC_ERR_OOM;
            }
        }

        uint32_t total_mcus = st->mcu_cols * st->mcu_rows;
        uint32_t mcu_done = 0U;

        for (uint32_t my = 0U; my < st->mcu_rows; my++)
        {
            for (uint32_t mx = 0U; mx < st->mcu_cols; mx++)
            {
                for (uint32_t j = 0U; j < ns; j++)
                {
                    uint32_t c = scan_comp[j];
                    uint32_t hs = st->comp[c].h_samp;
                    uint32_t vs = st->comp[c].v_samp;
                    const jpg_huff_t *dc_h = &st->dc_huff[scan_td[j]];
                    const jpg_huff_t *ac_h = &st->ac_huff[scan_ta[j]];
                    const uint16_t *qt = st->qt[st->comp[c].tq];

                    for (uint32_t by = 0U; by < vs; by++)
                    {
                        for (uint32_t bx = 0U; bx < hs; bx++)
                        {
                            int32_t rc = _jpg_decode_block_baseline(
                                &bits, dc_h, ac_h, &st->comp[c].dc_pred, st->blk_tmp);
                            if (rc != CODEC_OK)
                            {
                                return rc;
                            }
                            uint8_t *dst_blk = st->mcu_px[c] + (by * hs + bx) * 64U;
                            _jpg_idct_8x8(st->blk_tmp, qt, st->idct_tmp, dst_blk);
                        }
                    }
                }

                _jpg_emit_mcu(st, mx, my, *out_pixels);
                mcu_done++;

                if (st->restart_interval != 0U && mcu_done < total_mcus)
                {
                    rst_todo--;
                    if (rst_todo == 0U)
                    {
                        int32_t rc = _jpg_handle_restart(&bits, st, rst_idx++, &eobrun);
                        if (rc != CODEC_OK)
                        {
                            return rc;
                        }
                        rst_todo = st->restart_interval;
                    }
                }
            }
        }

        *next_pos = bits.pos;
        *next_marker = bits.marker;
        return CODEC_OK;
    }

    /* Progressive or multi-scan path: accumulate coefficients in per-component buffers. */
    *used_coefs = true;
    int32_t rc = _jpg_ensure_coef_buffers(st);
    if (rc != CODEC_OK)
    {
        return rc;
    }

    if (ns == 1U)
    {
        /* Non-interleaved scan (all progressive AC scans and single-comp DC/baseline scans). */
        uint32_t c = scan_comp[0];
        jpg_comp_t *comp = &st->comp[c];
        const jpg_huff_t *dc_h = &st->dc_huff[scan_td[0]];
        const jpg_huff_t *ac_h = &st->ac_huff[scan_ta[0]];
        uint32_t total_blks = comp->bw * comp->bh;
        uint32_t blk_done = 0U;

        for (uint32_t by = 0U; by < comp->bh; by++)
        {
            for (uint32_t bx = 0U; bx < comp->bw; bx++)
            {
                int16_t *blk = comp->coefs +
                               ((uint64_t)by * (uint64_t)comp->stride_blocks + (uint64_t)bx) * 64ULL;

                if (!st->progressive)
                {
                    rc = _jpg_decode_block_baseline(&bits, dc_h, ac_h, &comp->dc_pred, blk);
                }
                else if (ss == 0U && ah == 0U)
                {
                    rc = _jpg_decode_dc_first(&bits, dc_h, &comp->dc_pred, al, blk);
                }
                else if (ss == 0U && ah != 0U)
                {
                    rc = _jpg_decode_dc_refine(&bits, al, blk);
                }
                else if (ah == 0U)
                {
                    rc = _jpg_decode_ac_first(&bits, ac_h, ss, se, al, &eobrun, blk);
                }
                else
                {
                    rc = _jpg_decode_ac_refine(&bits, ac_h, ss, se, al, &eobrun, blk);
                }

                if (rc != CODEC_OK)
                {
                    return rc;
                }

                blk_done++;
                if (st->restart_interval != 0U && blk_done < total_blks)
                {
                    rst_todo--;
                    if (rst_todo == 0U)
                    {
                        rc = _jpg_handle_restart(&bits, st, rst_idx++, &eobrun);
                        if (rc != CODEC_OK)
                        {
                            return rc;
                        }
                        rst_todo = st->restart_interval;
                    }
                }
            }
        }
    }
    else
    {
        /* Interleaved progressive DC scan (ns > 1, ss == 0, se == 0). */
        uint32_t total_mcus = st->mcu_cols * st->mcu_rows;
        uint32_t mcu_done = 0U;

        for (uint32_t my = 0U; my < st->mcu_rows; my++)
        {
            for (uint32_t mx = 0U; mx < st->mcu_cols; mx++)
            {
                for (uint32_t j = 0U; j < ns; j++)
                {
                    uint32_t c = scan_comp[j];
                    jpg_comp_t *comp = &st->comp[c];
                    const jpg_huff_t *dc_h = &st->dc_huff[scan_td[j]];
                    uint32_t hs = comp->h_samp;
                    uint32_t vs = comp->v_samp;

                    for (uint32_t by = 0U; by < vs; by++)
                    {
                        for (uint32_t bx = 0U; bx < hs; bx++)
                        {
                            uint32_t gx = mx * hs + bx;
                            uint32_t gy = my * vs + by;
                            int16_t *blk = comp->coefs +
                                           ((uint64_t)gy * (uint64_t)comp->stride_blocks + (uint64_t)gx) * 64ULL;

                            if (ah == 0U)
                            {
                                rc = _jpg_decode_dc_first(&bits, dc_h, &comp->dc_pred, al, blk);
                            }
                            else
                            {
                                rc = _jpg_decode_dc_refine(&bits, al, blk);
                            }
                            if (rc != CODEC_OK)
                            {
                                return rc;
                            }
                        }
                    }
                }

                mcu_done++;
                if (st->restart_interval != 0U && mcu_done < total_mcus)
                {
                    rst_todo--;
                    if (rst_todo == 0U)
                    {
                        rc = _jpg_handle_restart(&bits, st, rst_idx++, &eobrun);
                        if (rc != CODEC_OK)
                        {
                            return rc;
                        }
                        rst_todo = st->restart_interval;
                    }
                }
            }
        }
    }

    *next_pos = bits.pos;
    *next_marker = bits.marker;
    return CODEC_OK;
}

static int32_t _jpg_reconstruct_from_coefs(jpg_state_t *st, uint32_t **out_pixels)
{
    for (uint32_t c = 0U; c < st->ncomp; c++)
    {
        if (!st->qt_valid[st->comp[c].tq] || !st->comp[c].coefs)
        {
            return CODEC_ERR_CORRUPT;
        }
    }

    if (!(*out_pixels))
    {
        uint64_t px_bytes = (uint64_t)st->w * (uint64_t)st->h * 4ULL;
        *out_pixels = (uint32_t *)codec_task_alloc((size_t)px_bytes);
        if (!(*out_pixels))
        {
            return CODEC_ERR_OOM;
        }
    }

    for (uint32_t my = 0U; my < st->mcu_rows; my++)
    {
        for (uint32_t mx = 0U; mx < st->mcu_cols; mx++)
        {
            for (uint32_t c = 0U; c < st->ncomp; c++)
            {
                jpg_comp_t *comp = &st->comp[c];
                const uint16_t *qt = st->qt[comp->tq];
                uint32_t hs = comp->h_samp;
                uint32_t vs = comp->v_samp;

                for (uint32_t by = 0U; by < vs; by++)
                {
                    for (uint32_t bx = 0U; bx < hs; bx++)
                    {
                        uint32_t gx = mx * hs + bx;
                        uint32_t gy = my * vs + by;
                        const int16_t *blk = comp->coefs +
                                             ((uint64_t)gy * (uint64_t)comp->stride_blocks + (uint64_t)gx) * 64ULL;
                        uint8_t *dst_blk = st->mcu_px[c] + (by * hs + bx) * 64U;
                        _jpg_idct_8x8(blk, qt, st->idct_tmp, dst_blk);
                    }
                }
            }
            _jpg_emit_mcu(st, mx, my, *out_pixels);
        }
    }

    return CODEC_OK;
}

int32_t codec_decode_jpg(const uint8_t *data, uint32_t len,
                         uint32_t **out_px, uint32_t *out_w, uint32_t *out_h)
{
    if (!data || !out_px || !out_w || !out_h)
    {
        return CODEC_ERR_INVALID;
    }

    *out_px = (0);
    *out_w = 0U;
    *out_h = 0U;

    if (len < 4U || data[0] != 0xFFU || data[1] != 0xD8U)
    {
        return CODEC_ERR_CORRUPT;
    }

    jpg_state_t *st = (jpg_state_t *)codec_task_calloc(1U, sizeof(jpg_state_t));
    uint32_t *pixels = (0);
    int32_t rc = CODEC_ERR_CORRUPT;

    if (!st)
    {
        return CODEC_ERR_OOM;
    }

    uint32_t pos = 2U;
    uint8_t pending_marker = 0U;
    uint32_t scan_count = 0U;
    bool seen_eoi = false;
    bool used_coefs = false;

    for (;;)
    {
        uint8_t marker = 0U;

        if (pending_marker != 0U)
        {
            marker = pending_marker;
            pending_marker = 0U;
        }
        else
        {
            while (pos < len && data[pos] != 0xFFU)
            {
                pos++;
            }
            while (pos < len && data[pos] == 0xFFU)
            {
                pos++;
            }
            if (pos >= len)
            {
                break;
            }
            marker = data[pos++];
        }

        /* Skip standalone markers (TEM, RST0..7, stuffed 0x00). */
        if (marker == 0x00U || marker == 0x01U || (marker >= 0xD0U && marker <= 0xD7U))
        {
            continue;
        }

        if (marker == 0xD9U) /* EOI */
        {
            seen_eoi = true;
            break;
        }

        if (marker == 0xD8U) /* unexpected nested SOI */
        {
            rc = CODEC_ERR_CORRUPT;
            goto cleanup;
        }

        /* All other JPEG markers carry a 2-byte big-endian length including itself. */
        if (len - pos < 2U)
        {
            rc = CODEC_ERR_CORRUPT;
            goto cleanup;
        }

        uint32_t seg_total = (uint32_t)_img_be16(data + pos);
        if (seg_total < 2U || (uint64_t)pos + (uint64_t)seg_total > (uint64_t)len)
        {
            rc = CODEC_ERR_CORRUPT;
            goto cleanup;
        }

        uint32_t seg_off = pos + 2U;
        uint32_t seg_len = seg_total - 2U;
        pos += seg_total;

        if (marker == 0xDBU) /* DQT */
        {
            rc = _jpg_parse_dqt(st, data + seg_off, seg_len);
            if (rc != CODEC_OK)
            {
                goto cleanup;
            }
        }
        else if (marker == 0xC4U) /* DHT */
        {
            rc = _jpg_parse_dht(st, data + seg_off, seg_len);
            if (rc != CODEC_OK)
            {
                goto cleanup;
            }
        }
        else if (marker == 0xDDU) /* DRI */
        {
            if (seg_len != 2U)
            {
                rc = CODEC_ERR_CORRUPT;
                goto cleanup;
            }
            st->restart_interval = _img_be16(data + seg_off);
        }
        else if (marker == 0xC0U || marker == 0xC1U) /* SOF0 Baseline / SOF1 Extended */
        {
            rc = _jpg_parse_sof(st, data + seg_off, seg_len, false);
            if (rc != CODEC_OK)
            {
                goto cleanup;
            }
        }
        else if (marker == 0xC2U) /* SOF2 Progressive */
        {
            rc = _jpg_parse_sof(st, data + seg_off, seg_len, true);
            if (rc != CODEC_OK)
            {
                goto cleanup;
            }
        }
        else if ((marker >= 0xC3U && marker <= 0xCFU) && marker != 0xC4U && marker != 0xC8U && marker != 0xCCU)
        {
            /* Unsupported SOF variant (lossless, hierarchical, arithmetic). */
            rc = CODEC_ERR_UNSUPPORTED;
            goto cleanup;
        }
        else if (marker == 0xEEU) /* APP14 Adobe color transform */
        {
            if (seg_len >= 12U && memcmp(data + seg_off, "Adobe", 5U) == 0)
            {
                st->has_adobe = 1U;
                st->adobe_transform = data[seg_off + 11U];
            }
        }
        else if (marker == 0xDAU) /* SOS */
        {
            rc = _jpg_decode_scan(st, data, len, seg_off, seg_len,
                                  &pixels, &used_coefs, &pos, &pending_marker);
            if (rc != CODEC_OK)
            {
                goto cleanup;
            }
            scan_count++;
        }
        else
        {
            /* Skip APP0..APP15, COM, etc. */
        }
    }

    if (!st->seen_sof || !seen_eoi || scan_count == 0U)
    {
        rc = CODEC_ERR_CORRUPT;
        goto cleanup;
    }

    if (used_coefs)
    {
        rc = _jpg_reconstruct_from_coefs(st, &pixels);
        if (rc != CODEC_OK)
        {
            goto cleanup;
        }
    }

    if (!pixels)
    {
        rc = CODEC_ERR_CORRUPT;
        goto cleanup;
    }

    *out_px = pixels;
    *out_w = st->w;
    *out_h = st->h;
    pixels = (0);
    rc = CODEC_OK;

cleanup:
    for (uint32_t c = 0U; c < JPG_MAX_COMPS; c++)
    {
        codec_task_free(st->comp[c].coefs);
    }
    codec_task_free(pixels);
    codec_task_free(st);
    return rc;
}
