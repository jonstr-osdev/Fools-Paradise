/*************************************************************************************//*
/
/ JON-STR 06-20-2026
/  - Freestanding RFC 1950 (zlib) + RFC 1951 (DEFLATE) inflater
/  - Shared by PNG decoding (codec_img.c) and binary FBX decompression (MOSL)
/
/  Mental Model:
/    An RFC 1950 zlib stream wraps an RFC 1951 DEFLATE bitstream:
/      [2-byte header: CMF + FLG] [DEFLATE blocks ...] [4-byte big-endian Adler-32]
/    DEFLATE reads bits LSB-first from each byte and emits a sequence of blocks until
/    the BFINAL bit is set:
/      - BTYPE=0 (Stored): byte-align, read 16-bit LEN and ~LEN, copy raw bytes.
/      - BTYPE=1 (Fixed Huffman): use RFC 1951 hardcoded canonical literal/length
/        (288 codes) and distance (32 codes) trees.
/      - BTYPE=2 (Dynamic Huffman): decode a 19-symbol code-length Huffman tree,
/        RLE-decode the literal/length + distance bit-length arrays, then build both
/        canonical trees.
/    Each Huffman-coded block emits literal bytes (0..255), end-of-block (256), or
/    LZ77 backreferences (257..285 length + 0..29 distance) copied from earlier bytes
/    in the already-inflated output buffer (acting directly as the 32 KiB sliding
/    window). Finally, the inflated bytes are verified against the trailing Adler-32.
/
/    All Huffman lookup tables live in a heap-allocated zl_state_t so C stack usage
/    stays well below 4 KiB. Zero recursion, zero libc, safe for task context.
/
*//*************************************************************************************/

#include "codec/codec.h"

#define ZL_MAX_BITS         15U
#define ZL_FAST_BITS        9U
#define ZL_FAST_SIZE        (1U << ZL_FAST_BITS)
#define ZL_FAST_MASK        (ZL_FAST_SIZE - 1U)
#define ZL_MAX_LITLEN       288U
#define ZL_MAX_DIST         32U
#define ZL_MAX_CODELEN      19U

typedef struct {
    const uint8_t *src;
    uint32_t       src_len;
    uint32_t       byte_pos;
    uint64_t       bit_buf;
    uint32_t       bit_cnt;
} zl_bits_t;

typedef struct {
    uint16_t fast[ZL_FAST_SIZE];          /* low 9 bits: sym, upper 7 bits: len (0=slow/invalid) */
    uint16_t count[ZL_MAX_BITS + 1U];     /* number of codes of each bit length 1..15 */
    uint16_t first_code[ZL_MAX_BITS + 1U];/* first canonical code of each bit length */
    uint16_t first_sym[ZL_MAX_BITS + 1U]; /* index into syms[] for first code of len */
    uint16_t syms[ZL_MAX_LITLEN];         /* symbols sorted by (bit_length, symbol) */
    uint16_t max_len;
    uint16_t total_syms;
} zl_huff_t;

typedef struct {
    zl_huff_t litlen;
    zl_huff_t dist;
    zl_huff_t codelen;
    uint8_t   lens[ZL_MAX_LITLEN + ZL_MAX_DIST];
    uint8_t   cl_lens[ZL_MAX_CODELEN];
} zl_state_t;

/* ---- RFC 1951 static lookup tables ---- */

static const uint8_t _zl_cl_order[ZL_MAX_CODELEN] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

static const uint16_t _zl_len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10,
    11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115,
    131, 163, 195, 227, 258
};

static const uint8_t _zl_len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0,
    1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4,
    5, 5, 5, 5, 0
};

static const uint16_t _zl_dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13,
    17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073,
    4097, 6145, 8193, 12289, 16385, 24577
};

static const uint8_t _zl_dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2,
    3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10,
    11, 11, 12, 12, 13, 13
};

/* ---- LSB-first bitstream reader ---- */

static inline void _zl_bits_refill(zl_bits_t *b)
{
    while (b->bit_cnt <= 56U && b->byte_pos < b->src_len)
    {
        b->bit_buf |= ((uint64_t)b->src[b->byte_pos++]) << b->bit_cnt;
        b->bit_cnt += 8U;
    }
}

static inline int32_t _zl_bits_read(zl_bits_t *b, uint32_t nbits, uint32_t *out_val)
{
    if (nbits == 0U)
    {
        *out_val = 0U;
        return CODEC_OK;
    }

    if (b->bit_cnt < nbits)
    {
        _zl_bits_refill(b);
        if (b->bit_cnt < nbits)
        {
            return CODEC_ERR_CORRUPT;
        }
    }

    *out_val = (uint32_t)(b->bit_buf & ((1ULL << nbits) - 1ULL));
    b->bit_buf >>= nbits;
    b->bit_cnt -= nbits;
    return CODEC_OK;
}

static void _zl_bits_align_byte(zl_bits_t *b)
{
    uint32_t drop = b->bit_cnt & 7U;
    if (drop != 0U)
    {
        b->bit_buf >>= drop;
        b->bit_cnt -= drop;
    }

    /* Rewind any whole prefetched bytes back into the source byte cursor. */
    uint32_t unread_bytes = b->bit_cnt >> 3;
    b->byte_pos -= unread_bytes;
    b->bit_buf = 0ULL;
    b->bit_cnt = 0U;
}

/* ---- canonical Huffman table construction & decoding ---- */

static uint32_t _zl_reverse_bits(uint32_t code, uint32_t len)
{
    uint32_t rev = 0U;
    for (uint32_t i = 0U; i < len; i++)
    {
        rev = (rev << 1) | (code & 1U);
        code >>= 1;
    }
    return rev;
}

static int32_t _zl_huff_build(zl_huff_t *h, const uint8_t *lens, uint32_t num_syms, bool allow_empty)
{
    uint16_t offsets[ZL_MAX_BITS + 1U];
    uint32_t total = 0U;
    uint32_t max_len = 0U;

    memset(h, 0, sizeof(*h));

    if (num_syms > ZL_MAX_LITLEN)
    {
        return CODEC_ERR_CORRUPT;
    }

    for (uint32_t i = 0U; i < num_syms; i++)
    {
        uint8_t l = lens[i];
        if (l > ZL_MAX_BITS)
        {
            return CODEC_ERR_CORRUPT;
        }
        if (l != 0U)
        {
            h->count[l]++;
            total++;
            if (l > max_len)
            {
                max_len = l;
            }
        }
    }

    h->max_len = (uint16_t)max_len;
    h->total_syms = (uint16_t)total;

    if (total == 0U)
    {
        return allow_empty ? CODEC_OK : CODEC_ERR_CORRUPT;
    }

    /* Validate Kraft inequality: reject oversubscribed or illegal incomplete trees. */
    int32_t left = 1;
    for (uint32_t len = 1U; len <= ZL_MAX_BITS; len++)
    {
        left <<= 1;
        left -= (int32_t)h->count[len];
        if (left < 0)
        {
            return CODEC_ERR_CORRUPT;
        }
    }

    if (left != 0 && !(total == 1U && max_len == 1U))
    {
        return CODEC_ERR_CORRUPT;
    }

    /* Compute starting canonical code and sorted symbol offset for each bit length. */
    uint32_t code = 0U;
    uint32_t sym_off = 0U;
    for (uint32_t len = 1U; len <= ZL_MAX_BITS; len++)
    {
        code <<= 1;
        h->first_code[len] = (uint16_t)code;
        h->first_sym[len] = (uint16_t)sym_off;
        offsets[len] = (uint16_t)sym_off;
        code += h->count[len];
        sym_off += h->count[len];
    }

    /* Sort symbols by (bit_length, symbol_value) and populate fast 9-bit table. */
    for (uint32_t sym = 0U; sym < num_syms; sym++)
    {
        uint32_t len = lens[sym];
        if (len == 0U)
        {
            continue;
        }

        uint32_t idx = offsets[len]++;
        h->syms[idx] = (uint16_t)sym;

        if (len <= ZL_FAST_BITS)
        {
            uint32_t canonical = (uint32_t)h->first_code[len] + (idx - (uint32_t)h->first_sym[len]);
            uint32_t rev = _zl_reverse_bits(canonical, len);
            uint32_t step = 1U << len;
            uint16_t entry = (uint16_t)((len << 9) | (sym & 0x1FFU));
            for (uint32_t slot = rev; slot < ZL_FAST_SIZE; slot += step)
            {
                h->fast[slot] = entry;
            }
        }
    }

    return CODEC_OK;
}

static int32_t _zl_huff_decode(zl_bits_t *b, const zl_huff_t *h, uint32_t *out_sym)
{
    if (h->total_syms == 0U)
    {
        return CODEC_ERR_CORRUPT;
    }

    if (b->bit_cnt < ZL_MAX_BITS)
    {
        _zl_bits_refill(b);
    }

    /* Fast path: single table lookup for codes of length 1..9 bits. */
    uint16_t entry = h->fast[(uint32_t)(b->bit_buf & ZL_FAST_MASK)];
    if (entry != 0U)
    {
        uint32_t len = (uint32_t)(entry >> 9);
        if (len > b->bit_cnt)
        {
            return CODEC_ERR_CORRUPT;
        }
        b->bit_buf >>= len;
        b->bit_cnt -= len;
        *out_sym = (uint32_t)(entry & 0x1FFU);
        return CODEC_OK;
    }

    /* Slow path: bit-by-bit canonical match for codes of length 10..15 bits. */
    uint32_t code = 0U;
    uint32_t max_len = h->max_len;
    if (max_len > b->bit_cnt)
    {
        max_len = b->bit_cnt;
    }

    for (uint32_t len = 1U; len <= max_len; len++)
    {
        code = (code << 1) | (uint32_t)((b->bit_buf >> (len - 1U)) & 1ULL);
        uint32_t cnt = h->count[len];
        if (cnt != 0U)
        {
            uint32_t first = h->first_code[len];
            if (code >= first && (code - first) < cnt)
            {
                b->bit_buf >>= len;
                b->bit_cnt -= len;
                *out_sym = (uint32_t)h->syms[h->first_sym[len] + (code - first)];
                return CODEC_OK;
            }
        }
    }

    return CODEC_ERR_CORRUPT;
}

/* ---- RFC 1951 fixed and dynamic tree setup ---- */

static int32_t _zl_build_fixed_trees(zl_state_t *st)
{
    uint32_t i;

    for (i = 0U; i <= 143U; i++)
    {
        st->lens[i] = 8U;
    }
    for (i = 144U; i <= 255U; i++)
    {
        st->lens[i] = 9U;
    }
    for (i = 256U; i <= 279U; i++)
    {
        st->lens[i] = 7U;
    }
    for (i = 280U; i <= 287U; i++)
    {
        st->lens[i] = 8U;
    }

    int32_t rc = _zl_huff_build(&st->litlen, st->lens, 288U, false);
    if (rc != CODEC_OK)
    {
        return rc;
    }

    for (i = 0U; i < 32U; i++)
    {
        st->lens[i] = 5U;
    }
    return _zl_huff_build(&st->dist, st->lens, 32U, false);
}

static int32_t _zl_build_dynamic_trees(zl_bits_t *b, zl_state_t *st)
{
    uint32_t hlit_raw = 0U;
    uint32_t hdist_raw = 0U;
    uint32_t hclen_raw = 0U;

    if (_zl_bits_read(b, 5U, &hlit_raw) != CODEC_OK ||
        _zl_bits_read(b, 5U, &hdist_raw) != CODEC_OK ||
        _zl_bits_read(b, 4U, &hclen_raw) != CODEC_OK)
    {
        return CODEC_ERR_CORRUPT;
    }

    uint32_t hlit = hlit_raw + 257U;
    uint32_t hdist = hdist_raw + 1U;
    uint32_t hclen = hclen_raw + 4U;

    if (hlit > 286U || hdist > 32U || hclen > ZL_MAX_CODELEN)
    {
        return CODEC_ERR_CORRUPT;
    }

    memset(st->cl_lens, 0, sizeof(st->cl_lens));
    for (uint32_t i = 0U; i < hclen; i++)
    {
        uint32_t cl = 0U;
        if (_zl_bits_read(b, 3U, &cl) != CODEC_OK)
        {
            return CODEC_ERR_CORRUPT;
        }
        st->cl_lens[_zl_cl_order[i]] = (uint8_t)cl;
    }

    int32_t rc = _zl_huff_build(&st->codelen, st->cl_lens, ZL_MAX_CODELEN, false);
    if (rc != CODEC_OK)
    {
        return rc;
    }

    uint32_t total_codes = hlit + hdist;
    uint32_t idx = 0U;
    while (idx < total_codes)
    {
        uint32_t sym = 0U;
        rc = _zl_huff_decode(b, &st->codelen, &sym);
        if (rc != CODEC_OK)
        {
            return rc;
        }

        if (sym <= 15U)
        {
            st->lens[idx++] = (uint8_t)sym;
        }
        else if (sym == 16U)
        {
            uint32_t extra = 0U;
            if (idx == 0U || _zl_bits_read(b, 2U, &extra) != CODEC_OK)
            {
                return CODEC_ERR_CORRUPT;
            }
            uint32_t rep = 3U + extra;
            uint8_t prev = st->lens[idx - 1U];
            if (idx + rep > total_codes)
            {
                return CODEC_ERR_CORRUPT;
            }
            for (uint32_t k = 0U; k < rep; k++)
            {
                st->lens[idx++] = prev;
            }
        }
        else if (sym == 17U)
        {
            uint32_t extra = 0U;
            if (_zl_bits_read(b, 3U, &extra) != CODEC_OK)
            {
                return CODEC_ERR_CORRUPT;
            }
            uint32_t rep = 3U + extra;
            if (idx + rep > total_codes)
            {
                return CODEC_ERR_CORRUPT;
            }
            for (uint32_t k = 0U; k < rep; k++)
            {
                st->lens[idx++] = 0U;
            }
        }
        else if (sym == 18U)
        {
            uint32_t extra = 0U;
            if (_zl_bits_read(b, 7U, &extra) != CODEC_OK)
            {
                return CODEC_ERR_CORRUPT;
            }
            uint32_t rep = 11U + extra;
            if (idx + rep > total_codes)
            {
                return CODEC_ERR_CORRUPT;
            }
            for (uint32_t k = 0U; k < rep; k++)
            {
                st->lens[idx++] = 0U;
            }
        }
        else
        {
            return CODEC_ERR_CORRUPT;
        }
    }

    /* Symbol 256 (End-Of-Block) must have a non-zero code length in valid DEFLATE. */
    if (st->lens[256] == 0U)
    {
        return CODEC_ERR_CORRUPT;
    }

    rc = _zl_huff_build(&st->litlen, st->lens, hlit, false);
    if (rc != CODEC_OK)
    {
        return rc;
    }

    return _zl_huff_build(&st->dist, st->lens + hlit, hdist, true);
}

/* ---- RFC 1951 Huffman block decoder (LZ77 sliding window into dst) ---- */

static int32_t _zl_decode_huff_block(zl_bits_t *b, const zl_state_t *st,
                                     uint8_t *dst, uint32_t dst_cap, uint32_t *out_pos)
{
    uint32_t pos = *out_pos;

    for (;;)
    {
        uint32_t sym = 0U;
        int32_t rc = _zl_huff_decode(b, &st->litlen, &sym);
        if (rc != CODEC_OK)
        {
            return rc;
        }

        if (sym < 256U)
        {
            if (pos >= dst_cap)
            {
                return CODEC_ERR_CORRUPT;
            }
            dst[pos++] = (uint8_t)sym;
        }
        else if (sym == 256U)
        {
            *out_pos = pos;
            return CODEC_OK;
        }
        else if (sym <= 285U)
        {
            uint32_t len_idx = sym - 257U;
            uint32_t extra = 0U;
            rc = _zl_bits_read(b, _zl_len_extra[len_idx], &extra);
            if (rc != CODEC_OK)
            {
                return rc;
            }
            uint32_t match_len = (uint32_t)_zl_len_base[len_idx] + extra;

            uint32_t dist_sym = 0U;
            rc = _zl_huff_decode(b, &st->dist, &dist_sym);
            if (rc != CODEC_OK || dist_sym >= 30U)
            {
                return CODEC_ERR_CORRUPT;
            }

            uint32_t dist_extra = 0U;
            rc = _zl_bits_read(b, _zl_dist_extra[dist_sym], &dist_extra);
            if (rc != CODEC_OK)
            {
                return rc;
            }
            uint32_t dist = (uint32_t)_zl_dist_base[dist_sym] + dist_extra;

            if (dist == 0U || dist > pos || match_len > dst_cap - pos)
            {
                return CODEC_ERR_CORRUPT;
            }

            /* Byte-wise copy handles overlapping RLE matches (dist < match_len). */
            for (uint32_t k = 0U; k < match_len; k++)
            {
                dst[pos] = dst[pos - dist];
                pos++;
            }
        }
        else
        {
            return CODEC_ERR_CORRUPT;
        }
    }
}

/* ---- RFC 1950 Adler-32 checksum ---- */

static uint32_t _zl_adler32(const uint8_t *data, uint32_t len)
{
    uint32_t s1 = 1U;
    uint32_t s2 = 0U;
    uint32_t i = 0U;

    while (i < len)
    {
        /* 5552 iterations is the largest block guaranteed not to overflow uint32_t s2. */
        uint32_t chunk = len - i;
        if (chunk > 5552U)
        {
            chunk = 5552U;
        }
        uint32_t end = i + chunk;
        while (i < end)
        {
            s1 += (uint32_t)data[i++];
            s2 += s1;
        }
        s1 %= 65521U;
        s2 %= 65521U;
    }

    return (s2 << 16) | s1;
}

/* ---- public RFC 1950/1951 zlib inflater ---- */

int32_t codec_zlib_inflate(const uint8_t *src, uint32_t src_len,
                           uint8_t *dst, uint32_t dst_cap, uint32_t *out_len)
{
    if (!src || !out_len || (dst_cap > 0U && !dst))
    {
        return CODEC_ERR_INVALID;
    }

    *out_len = 0U;

    /* Minimum valid zlib stream: 2-byte header + 4-byte Adler-32. */
    if (src_len < 6U)
    {
        return CODEC_ERR_CORRUPT;
    }

    uint8_t cmf = src[0];
    uint8_t flg = src[1];
    uint32_t hdr = ((uint32_t)cmf << 8) | (uint32_t)flg;

    if ((hdr % 31U) != 0U)
    {
        return CODEC_ERR_CORRUPT;
    }

    uint8_t cm = cmf & 0x0FU;
    uint8_t cinfo = (cmf >> 4) & 0x0FU;
    uint8_t fdict = (flg >> 5) & 0x01U;

    if (cm != 8U || fdict != 0U)
    {
        return CODEC_ERR_UNSUPPORTED;
    }

    if (cinfo > 7U)
    {
        return CODEC_ERR_CORRUPT;
    }

    zl_state_t *st = (zl_state_t *)codec_task_calloc(1U, sizeof(zl_state_t));
    if (!st)
    {
        return CODEC_ERR_OOM;
    }

    zl_bits_t bits;
    bits.src = src;
    bits.src_len = src_len;
    bits.byte_pos = 2U;
    bits.bit_buf = 0ULL;
    bits.bit_cnt = 0U;

    uint32_t out_pos = 0U;
    int32_t rc = CODEC_OK;

    for (;;)
    {
        uint32_t bfinal = 0U;
        uint32_t btype = 0U;

        rc = _zl_bits_read(&bits, 1U, &bfinal);
        if (rc != CODEC_OK)
        {
            goto cleanup;
        }
        rc = _zl_bits_read(&bits, 2U, &btype);
        if (rc != CODEC_OK)
        {
            goto cleanup;
        }

        if (btype == 0U)
        {
            /* Stored (uncompressed) block. */
            _zl_bits_align_byte(&bits);
            if (bits.src_len - bits.byte_pos < 4U)
            {
                rc = CODEC_ERR_CORRUPT;
                goto cleanup;
            }

            uint16_t blen = (uint16_t)((uint16_t)src[bits.byte_pos] |
                                       ((uint16_t)src[bits.byte_pos + 1U] << 8));
            uint16_t nlen = (uint16_t)((uint16_t)src[bits.byte_pos + 2U] |
                                       ((uint16_t)src[bits.byte_pos + 3U] << 8));
            bits.byte_pos += 4U;

            if ((uint16_t)(blen ^ nlen) != 0xFFFFU)
            {
                rc = CODEC_ERR_CORRUPT;
                goto cleanup;
            }

            if ((uint32_t)blen > bits.src_len - bits.byte_pos ||
                (uint32_t)blen > dst_cap - out_pos)
            {
                rc = CODEC_ERR_CORRUPT;
                goto cleanup;
            }

            if (blen > 0U)
            {
                memcpy(dst + out_pos, src + bits.byte_pos, (size_t)blen);
                bits.byte_pos += (uint32_t)blen;
                out_pos += (uint32_t)blen;
            }
        }
        else if (btype == 1U)
        {
            rc = _zl_build_fixed_trees(st);
            if (rc != CODEC_OK)
            {
                goto cleanup;
            }
            rc = _zl_decode_huff_block(&bits, st, dst, dst_cap, &out_pos);
            if (rc != CODEC_OK)
            {
                goto cleanup;
            }
        }
        else if (btype == 2U)
        {
            rc = _zl_build_dynamic_trees(&bits, st);
            if (rc != CODEC_OK)
            {
                goto cleanup;
            }
            rc = _zl_decode_huff_block(&bits, st, dst, dst_cap, &out_pos);
            if (rc != CODEC_OK)
            {
                goto cleanup;
            }
        }
        else
        {
            rc = CODEC_ERR_CORRUPT;
            goto cleanup;
        }

        if (bfinal != 0U)
        {
            break;
        }
    }

    /* Byte-align and verify the trailing big-endian Adler-32 checksum. */
    _zl_bits_align_byte(&bits);
    if (bits.src_len - bits.byte_pos < 4U)
    {
        rc = CODEC_ERR_CORRUPT;
        goto cleanup;
    }

    uint32_t expected_adler = ((uint32_t)src[bits.byte_pos + 0U] << 24) |
                              ((uint32_t)src[bits.byte_pos + 1U] << 16) |
                              ((uint32_t)src[bits.byte_pos + 2U] << 8)  |
                              ((uint32_t)src[bits.byte_pos + 3U]);
    uint32_t actual_adler = (out_pos > 0U) ? _zl_adler32(dst, out_pos) : 1U;

    if (actual_adler != expected_adler)
    {
        rc = CODEC_ERR_CORRUPT;
        goto cleanup;
    }

    *out_len = out_pos;
    rc = CODEC_OK;

cleanup:
    codec_task_free(st);
    return rc;
}
