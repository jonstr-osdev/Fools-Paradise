/* Shared MOSL asset syntax, document links and canvas renderers.
 * Window chrome, debugger state and editor interaction stay in Paradise. */
#include "proc/document.h"
#include "stdlib/stdio.h"
#include "stdlib/string.h"

bool doc_str_contains_lit(const char *hay, u32 hay_len, const char *needle)
{
    u32 nlen = (u32)strlen(needle);
    if (!hay || nlen == 0 || hay_len < nlen)
    {
        return false;
    }
    for (u32 i = 0; i + nlen <= hay_len; i++)
    {
        if (memcmp(hay + i, needle, nlen) == 0)
        {
            return true;
        }
    }
    return false;
}

u8 doc_detect_para_tag(const ed_line_t *ln, u8 *out_rows)
{
    if (!ln || !ln->text || ln->len == 0)
    {
        return ED_DRAWER_NONE;
    }
    u32 i = 0;
    while (i < ln->len && (ln->text[i] == ' ' || ln->text[i] == '\t'))
    {
        i++;
    }
    if (i + 2 >= ln->len || ln->text[i] != '/' || ln->text[i + 1] != '/')
    {
        return ED_DRAWER_NONE;
    }
    i += 2;
    while (i < ln->len && (ln->text[i] == ' ' || ln->text[i] == '\t'))
    {
        i++;
    }
    if (i + 13 <= ln->len && memcmp(ln->text + i, "@para:sprite ", 13) == 0)
    {
        if (out_rows)
        {
            *out_rows = 12;
        }
        return ED_DRAWER_SPRITE;
    }
    if (i + 13 <= ln->len && memcmp(ln->text + i, "@para:mesh3d ", 13) == 0)
    {
        if (out_rows)
        {
            *out_rows = 12;
        }
        return ED_DRAWER_MESH3D;
    }
    if (i + 11 <= ln->len && memcmp(ln->text + i, "@para:wave ", 11) == 0)
    {
        if (out_rows)
        {
            *out_rows = 8;
        }
        return ED_DRAWER_WAVEFORM;
    }
    if (i + 14 <= ln->len && memcmp(ln->text + i, "@para:seamesh ", 14) == 0)
    {
        if (out_rows)
        {
            *out_rows = 12;
        }
        return ED_DRAWER_SEA_MESH;
    }
    if (i + 12 <= ln->len && memcmp(ln->text + i, "@para:asset ", 12) == 0)
    {
        if (out_rows)
        {
            *out_rows = 6;
        }
        return ED_DRAWER_ASSET;
    }
    return ED_DRAWER_NONE;
}

/* 65-entry Q8.8 sine LUT over [0 .. 90 deg] (angle 0..64 -> 0..256) */
static const i16 _sin65[65] = {
      0,   6,  13,  19,  25,  31,  38,  44,
     50,  56,  62,  68,  74,  80,  86,  92,
     98, 104, 110, 115, 121, 126, 132, 137,
    142, 148, 153, 158, 162, 167, 172, 177,
    181, 185, 189, 194, 198, 201, 205, 209,
    212, 216, 219, 222, 225, 228, 231, 233,
    237, 239, 241, 243, 245, 247, 249, 250,
    252, 253, 254, 255, 255, 255, 256, 256,
    256
};

i32 doc_sin_q8(i32 ang)
{
    u32 a = (u32)(ang & 255);
    u32 q = (a >> 6) & 3u;
    u32 idx = a & 63u;
    if (q == 0)
    {
        return (i32)_sin65[idx];
    }
    if (q == 1)
    {
        return (i32)_sin65[64u - idx];
    }
    if (q == 2)
    {
        return -(i32)_sin65[idx];
    }
    return -(i32)_sin65[64u - idx];
}

static i32 _cos_q8(i32 ang)
{
    return doc_sin_q8(ang + 64);
}

void doc_dr_pixel(canvas_t *sub, i32 off_x, i32 off_y, i32 lx, i32 ly, u32 col)
{
    if (!sub)
    {
        return;
    }
    i32 x = lx - off_x;
    i32 y = ly - off_y;
    if (x < 0 || y < 0 || x >= (i32)sub->w || y >= (i32)sub->h)
    {
        return;
    }
    canvas_pixel(sub, (u32)x, (u32)y, col);
}

void doc_dr_fill_rect(canvas_t *sub, i32 off_x, i32 off_y,
                          i32 lx, i32 ly, i32 rw, i32 rh, u32 col)
{
    if (!sub || rw <= 0 || rh <= 0)
    {
        return;
    }
    i32 x0 = lx - off_x;
    i32 y0 = ly - off_y;
    i32 x1 = x0 + rw;
    i32 y1 = y0 + rh;
    if (x0 < 0)
    {
        x0 = 0;
    }
    if (y0 < 0)
    {
        y0 = 0;
    }
    if (x1 > (i32)sub->w)
    {
        x1 = (i32)sub->w;
    }
    if (y1 > (i32)sub->h)
    {
        y1 = (i32)sub->h;
    }
    if (x1 > x0 && y1 > y0)
    {
        canvas_fill_rect(sub, (u32)x0, (u32)y0, (u32)(x1 - x0), (u32)(y1 - y0), col);
    }
}

void doc_dr_rect(canvas_t *sub, i32 off_x, i32 off_y,
                     i32 lx, i32 ly, i32 rw, i32 rh, u32 col)
{
    if (rw <= 0 || rh <= 0)
    {
        return;
    }
    doc_dr_fill_rect(sub, off_x, off_y, lx, ly, rw, 1, col);
    doc_dr_fill_rect(sub, off_x, off_y, lx, ly + rh - 1, rw, 1, col);
    doc_dr_fill_rect(sub, off_x, off_y, lx, ly, 1, rh, col);
    doc_dr_fill_rect(sub, off_x, off_y, lx + rw - 1, ly, 1, rh, col);
}

void doc_dr_line(canvas_t *sub, i32 off_x, i32 off_y,
                     i32 x0, i32 y0, i32 x1, i32 y1, u32 col)
{
    i32 dx = x1 - x0;
    i32 dy = y1 - y0;
    i32 sx = (dx >= 0) ? 1 : -1;
    i32 sy = (dy >= 0) ? 1 : -1;
    if (dx < 0)
    {
        dx = -dx;
    }
    if (dy < 0)
    {
        dy = -dy;
    }
    i32 err = dx - dy;
    i32 steps = dx + dy + 2;
    while (steps-- > 0)
    {
        doc_dr_pixel(sub, off_x, off_y, x0, y0, col);
        if (x0 == x1 && y0 == y1)
        {
            break;
        }
        i32 e2 = err * 2;
        if (e2 > -dy)
        {
            err -= dy;
            x0 += sx;
        }
        if (e2 < dx)
        {
            err += dx;
            y0 += sy;
        }
    }
}

static void _dr_fill_tri(canvas_t *sub, i32 off_x, i32 off_y,
                         i32 x0, i32 y0, i32 x1, i32 y1, i32 x2, i32 y2,
                         u32 fill_col)
{
    if (y0 > y1)
    {
        i32 tx = x0, ty = y0;
        x0 = x1; y0 = y1;
        x1 = tx; y1 = ty;
    }
    if (y0 > y2)
    {
        i32 tx = x0, ty = y0;
        x0 = x2; y0 = y2;
        x2 = tx; y2 = ty;
    }
    if (y1 > y2)
    {
        i32 tx = x1, ty = y1;
        x1 = x2; y1 = y2;
        x2 = tx; y2 = ty;
    }
    i32 total_h = y2 - y0;
    if (total_h <= 0)
    {
        return;
    }

    for (i32 y = y0; y <= y2; y++)
    {
        bool second_half = (y > y1 || y1 == y0);
        i32 seg_h = second_half ? (y2 - y1) : (y1 - y0);
        if (seg_h <= 0)
        {
            seg_h = 1;
        }
        i32 ax = x0 + ((x2 - x0) * (y - y0)) / total_h;
        i32 bx = second_half
               ? (x1 + ((x2 - x1) * (y - y1)) / seg_h)
               : (x0 + ((x1 - x0) * (y - y0)) / seg_h);
        if (ax > bx)
        {
            i32 tmp = ax;
            ax = bx;
            bx = tmp;
        }
        doc_dr_fill_rect(sub, off_x, off_y, ax, y, (bx - ax) + 1, 1, fill_col);
    }
}

i32 doc_hex_nibble(char c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F')
    {
        return 10 + (c - 'A');
    }
    return -1;
}

bool doc_parse_para_anchor(const ed_line_t *ln, const char *prefix,
                               char *name_out, u32 name_cap,
                               u32 *out_a, u32 *out_b)
{
    if (!ln || !ln->text || !prefix)
    {
        return false;
    }
    u32 plen = (u32)strlen(prefix);
    u32 pos = 0;
    while (pos + plen <= ln->len)
    {
        if (memcmp(ln->text + pos, prefix, plen) == 0)
        {
            break;
        }
        pos++;
    }
    if (pos + plen > ln->len)
    {
        return false;
    }
    pos += plen;
    while (pos < ln->len && (ln->text[pos] == ' ' || ln->text[pos] == '\t'))
    {
        pos++;
    }
    u32 nstart = pos;
    while (pos < ln->len && ln->text[pos] != ' ' && ln->text[pos] != '\t')
    {
        pos++;
    }
    u32 nlen = pos - nstart;
    if (nlen == 0)
    {
        return false;
    }
    if (name_out && name_cap > 0)
    {
        u32 cp = (nlen < name_cap - 1) ? nlen : (name_cap - 1);
        memcpy(name_out, ln->text + nstart, cp);
        name_out[cp] = '\0';
    }

    u32 a = 0;
    u32 b = 0;
    while (pos < ln->len && (ln->text[pos] == ' ' || ln->text[pos] == '\t'))
    {
        pos++;
    }
    u32 astart = pos;
    while (pos < ln->len && ln->text[pos] >= '0' && ln->text[pos] <= '9')
    {
        a = a * 10u + (u32)(ln->text[pos] - '0');
        pos++;
    }
    if (pos == astart)
    {
        return false;
    }
    if (out_a)
    {
        *out_a = a;
    }
    if (out_b)
    {
        while (pos < ln->len && (ln->text[pos] == ' ' || ln->text[pos] == '\t'))
        {
            pos++;
        }
        u32 bstart = pos;
        while (pos < ln->len && ln->text[pos] >= '0' && ln->text[pos] <= '9')
        {
            b = b * 10u + (u32)(ln->text[pos] - '0');
            pos++;
        }
        *out_b = (pos > bstart) ? b : 0;
    }
    return true;
}

static const char _doc_hex[] = "0123456789ABCDEF";

static u32 _doc_blob_rw(const doc_buffer_t *buf, u32 anchor_row, u32 blob_idx,
                        u32 byte_off, u8 *out_bytes, const u8 *in_bytes, u32 count)
{
    bool is_write = (in_bytes != (0));
    if (!buf || count == 0 || anchor_row + 1 >= buf->line_count
        || (!is_write && !out_bytes))
    {
        return 0;
    }

    u32 cur_blob = 0;
    bool in_blob = false;
    bool found = false;
    u32 cur_byte = 0;
    u32 written = 0;

    for (u32 r = anchor_row + 1; r < buf->line_count; r++)
    {
        ed_line_t *ln = buf->lines[r];
        if (!ln)
        {
            continue;
        }
        if (doc_str_contains_lit(ln->text, ln->len, "PARADISE_ASSETS_END")
            || doc_detect_para_tag(ln, (0)) != ED_DRAWER_NONE)
        {
            break;
        }

        u32 c = 0;
        while (c < ln->len)
        {
            if (!in_blob)
            {
                if (c + 7 <= ln->len && memcmp(ln->text + c, "__blob(", 7) == 0)
                {
                    in_blob = true;
                    found = (cur_blob == blob_idx);
                    c += 7;
                    continue;
                }
                c++;
                continue;
            }

            if (ln->text[c] == ')')
            {
                if (found)
                {
                    return is_write ? written : cur_byte;
                }
                in_blob = false;
                cur_blob++;
                c++;
                continue;
            }
            if (ln->text[c] == '"')
            {
                c++;
                while (c < ln->len && ln->text[c] != '"')
                {
                    if (found && c + 1 < ln->len && ln->text[c + 1] != '"')
                    {
                        i32 hi = doc_hex_nibble(ln->text[c]);
                        i32 lo = doc_hex_nibble(ln->text[c + 1]);
                        if (hi >= 0 && lo >= 0)
                        {
                            if (!is_write)
                            {
                                if (cur_byte < count)
                                {
                                    out_bytes[cur_byte++] = (u8)((hi << 4) | lo);
                                    c += 2;
                                    continue;
                                }
                            }
                            else
                            {
                                if (cur_byte >= byte_off && cur_byte - byte_off < count)
                                {
                                    u8 b = in_bytes[cur_byte - byte_off];
                                    ln->text[c] = _doc_hex[(b >> 4) & 0xF];
                                    ln->text[c + 1] = _doc_hex[b & 0xF];
                                    written++;
                                }
                                cur_byte++;
                                c += 2;
                                continue;
                            }
                        }
                    }
                    /* Read rejects odd, nonhex and excess payload bytes. */
                    if (found && !is_write)
                    {
                        return 0;
                    }
                    c++;
                }
                if (found && !is_write && c == ln->len)
                {
                    return 0;
                }
                if (c < ln->len && ln->text[c] == '"')
                {
                    c++;
                }
                continue;
            }
            c++;
        }
    }
    return is_write ? written : 0; /* read rejects missing closing parenthesis */
}

u32 doc_blob_read_bytes(const doc_buffer_t *buf, u32 anchor_row, u32 blob_idx,
                            u8 *out_bytes, u32 max_bytes)
{
    if (!out_bytes)
    {
        return 0;
    }
    return _doc_blob_rw(buf, anchor_row, blob_idx, 0, out_bytes, (0), max_bytes);
}

bool doc_blob_write_bytes(doc_buffer_t *buf, u32 anchor_row, u32 blob_idx,
                              u32 byte_off, const u8 *in_bytes, u32 count)
{
    if (!in_bytes)
    {
        return false;
    }
    return _doc_blob_rw(buf, anchor_row, blob_idx, byte_off, (0), in_bytes, count) > 0;
}

void doc_draw_sprite(canvas_t *sub, i32 off_x, i32 off_y,
                        i32 grid_x, i32 grid_y, i32 cell_px, u32 sw, u32 sh, u32 *px_buf)
{
    for (u32 y = 0; y < sh; y++)
    {
        for (u32 x = 0; x < sw; x++)
        {
            u32 c = px_buf[y * sw + x];
            u32 draw_c = ((c >> 24) == 0)
                       ? (((x ^ y) & 1u) ? 0xFF2B2B2B : 0xFF3A3A3A)
                       : c;
            doc_dr_fill_rect(sub, off_x, off_y,
                          grid_x + (i32)x * cell_px,
                          grid_y + (i32)y * cell_px,
                          cell_px > 2 ? cell_px - 1 : cell_px, cell_px > 2 ? cell_px - 1 : cell_px, draw_c);
        }
    }
}

void doc_draw_mesh(canvas_t *sub, i32 off_x, i32 off_y,
                        i32 dr_w, i32 dr_h, i32 hdr_h, u32 nv, u32 nt, para_mesh_vert_t *verts, para_mesh_tri_t *tris, i32 yaw, i32 pitch, i32 zoom)
{
    i32 cy = hdr_h + (dr_h - hdr_h) / 2;
    i32 cx = dr_w / 2;
    i32 sy_v = doc_sin_q8(yaw);
    i32 cy_v = _cos_q8(yaw);
    i32 sp_v = doc_sin_q8(pitch);
    i32 cp_v = _cos_q8(pitch);

    i32 sx[64];
    i32 sy[64];
    i32 rz[64];
    for (u32 i = 0; i < nv; i++)
    {
        i32 x = (i32)verts[i].x;
        i32 y = (i32)verts[i].y;
        i32 z = (i32)verts[i].z;
        i32 x1 = (x * cy_v + z * sy_v) >> 8;
        i32 z1 = (-x * sy_v + z * cy_v) >> 8;
        i32 y2 = (y * cp_v - z1 * sp_v) >> 8;
        i32 z2 = (y * sp_v + z1 * cp_v) >> 8;
        i32 dist = 640 - z2;
        if (dist < 128)
        {
            dist = 128;
        }
        sx[i] = cx + (x1 * zoom) / dist;
        sy[i] = cy - (y2 * zoom) / dist;
        rz[i] = z2;
    }

    u16 order[64];
    i32 depth[64];
    for (u32 t = 0; t < nt; t++)
    {
        order[t] = (u16)t;
        u16 i0 = tris[t].i0 < nv ? tris[t].i0 : 0;
        u16 i1 = tris[t].i1 < nv ? tris[t].i1 : 0;
        u16 i2 = tris[t].i2 < nv ? tris[t].i2 : 0;
        depth[t] = rz[i0] + rz[i1] + rz[i2];
    }
    for (u32 i = 1; i < nt; i++)
    {
        u16 key = order[i];
        i32 kd = depth[i];
        u32 j = i;
        while (j > 0 && depth[j - 1] > kd)
        {
            order[j] = order[j - 1];
            depth[j] = depth[j - 1];
            j--;
        }
        order[j] = key;
        depth[j] = kd;
    }

    for (u32 oi = 0; oi < nt; oi++)
    {
        para_mesh_tri_t *tr = &tris[order[oi]];
        if (tr->i0 >= nv || tr->i1 >= nv || tr->i2 >= nv)
        {
            continue;
        }
        i32 x0 = sx[tr->i0], y0 = sy[tr->i0];
        i32 x1 = sx[tr->i1], y1 = sy[tr->i1];
        i32 x2 = sx[tr->i2], y2 = sy[tr->i2];
        u32 col = tr->color ? tr->color : 0xFF4488FF;
        _dr_fill_tri(sub, off_x, off_y, x0, y0, x1, y1, x2, y2, col);
        doc_dr_line(sub, off_x, off_y, x0, y0, x1, y1, 0xFFEEEEEE);
        doc_dr_line(sub, off_x, off_y, x1, y1, x2, y2, 0xFFEEEEEE);
        doc_dr_line(sub, off_x, off_y, x2, y2, x0, y0, 0xFFEEEEEE);
    }
}

void doc_draw_wave(canvas_t *sub, i32 off_x, i32 off_y,
                        i32 dr_w, i32 dr_h, i32 hdr_h, u32 nsamples, i16 *samples)
{
    i32 plot_x = 10;
    i32 plot_y = hdr_h + 6;
    i32 plot_w = dr_w - 20;
    i32 plot_h = dr_h - plot_y - 8;
    if (plot_w <= 8 || plot_h <= 8)
    {
        return;
    }
    i32 mid_y = plot_y + plot_h / 2;
    doc_dr_fill_rect(sub, off_x, off_y, plot_x, mid_y, plot_w, 1, 0xFF445566);

    i32 bar_w = plot_w / (i32)nsamples;
    if (bar_w < 2)
    {
        bar_w = 2;
    }
    i32 half_h = plot_h / 2 - 2;
    if (half_h < 2)
    {
        half_h = 2;
    }

    i32 prev_x = plot_x;
    i32 prev_y = mid_y;
    for (u32 i = 0; i < nsamples; i++)
    {
        i32 x = plot_x + ((i32)i * plot_w) / (i32)nsamples;
        i32 amp = ((i32)samples[i] * half_h) / 32767;
        i32 y = mid_y - amp;
        if (amp >= 0)
        {
            doc_dr_fill_rect(sub, off_x, off_y, x, y, bar_w > 2 ? bar_w - 1 : 1,
                          amp > 0 ? amp : 1, 0xFF337766);
        }
        else
        {
            doc_dr_fill_rect(sub, off_x, off_y, x, mid_y, bar_w > 2 ? bar_w - 1 : 1,
                          -amp, 0xFF337766);
        }
        if (i > 0)
        {
            doc_dr_line(sub, off_x, off_y, prev_x, prev_y, x, y, 0xFF66FFAA);
        }
        prev_x = x;
        prev_y = y;
    }
}

void doc_preview(doc_value_t *v, canvas_t *sub)
{
    u32 size = v->a > v->b ? v->a : v->b;
    if (v->kind == DOC_SPRITE)
        doc_draw_sprite(sub, 0, 0, 0, 0, DOC_H / size, v->a, v->b, v->pixels);
    if (v->kind == DOC_MESH)
        doc_draw_mesh(sub, 0, 0, DOC_W, DOC_H, 0, v->a, v->b, v->verts, v->tris, 28, 20, 180);
    if (v->kind == DOC_WAVE)
        doc_draw_wave(sub, 0, 0, DOC_W, DOC_H, 0, v->a, v->samples);
}

u32 doc_scan_line_chips(const ed_line_t *ln, para_chip_t *out, u32 max_chips)
{
    if (!ln || !ln->text || ln->len == 0 || !out || max_chips == 0)
    {
        return 0;
    }

    i32 comment_col = -1;
    bool in_str = false;
    for (u32 i = 0; i + 1 < ln->len; i++)
    {
        if (ln->text[i] == '"' && (i == 0 || ln->text[i - 1] != '\\'))
        {
            in_str = !in_str;
            continue;
        }
        if (!in_str && ln->text[i] == '/'
            && (ln->text[i + 1] == '/' || ln->text[i + 1] == '*'))
        {
            comment_col = (i32)i;
            break;
        }
    }
    if (comment_col < 0)
    {
        return 0;
    }

    static const struct { const char *pfx; u8 len; u8 kind; } _chip_defs[] = {
        { "[Open:", 6, CHIP_OPEN },
        { "[Run:",  5, CHIP_RUN  },
        { "[Msg:",  5, CHIP_MSG  },
        { "[Src:",  5, CHIP_SRC  },
        { "[Doc:",  5, CHIP_DOC  },
        { "[Sig:",  5, CHIP_SIG  },
        { "[Asset:", 7, CHIP_ASSET },
    };
    u32 count = 0;
    u32 c = (u32)comment_col;
    while (c < ln->len && count < max_chips)
    {
        if (ln->text[c] != '[')
        {
            c++;
            continue;
        }
        u8 kind = CHIP_NONE;
        u32 pfx_len = 0;
        for (u32 di = 0; di < sizeof(_chip_defs) / sizeof(_chip_defs[0]); di++)
        {
            if (c + _chip_defs[di].len <= ln->len
                && memcmp(ln->text + c, _chip_defs[di].pfx, _chip_defs[di].len) == 0)
            {
                kind = _chip_defs[di].kind;
                pfx_len = _chip_defs[di].len;
                break;
            }
        }
        if (kind == CHIP_NONE)
        {
            c++;
            continue;
        }

        u32 j = c + pfx_len;
        bool q = false;
        u32 end = ln->len;
        while (j < ln->len)
        {
            if (ln->text[j] == '"' && (j == 0 || ln->text[j - 1] != '\\'))
            {
                q = !q;
            }
            else if (!q && ln->text[j] == ']')
            {
                end = j + 1;
                break;
            }
            j++;
        }
        if (end > c + pfx_len && end <= ln->len && ln->text[end - 1] == ']')
        {
            u32 ps = c + pfx_len;
            u32 pe = end - 1;
            while (ps < pe && (ln->text[ps] == ' ' || ln->text[ps] == '\t'))
            {
                ps++;
            }
            while (pe > ps && (ln->text[pe - 1] == ' ' || ln->text[pe - 1] == '\t'))
            {
                pe--;
            }
            out[count].kind = kind;
            out[count].start_col = c;
            out[count].end_col = end;
            out[count].pay_start = ps;
            out[count].pay_len = pe - ps;
            count++;
            c = end;
            continue;
        }
        c++;
    }
    return count;
}

static void _bytes_to_hex_line(const u8 *src, u32 count, char *out, u32 out_cap)
{
    u32 pos = 0;
    const char *indent = "    \"";
    u32 ilen = 5;
    if (pos + ilen < out_cap)
    {
        memcpy(out + pos, indent, ilen);
        pos += ilen;
    }
    for (u32 i = 0; i < count && pos + 2 < out_cap; i++)
    {
        out[pos++] = _doc_hex[(src[i] >> 4) & 0xF];
        out[pos++] = _doc_hex[src[i] & 0xF];
    }
    if (pos + 2 < out_cap)
    {
        out[pos++] = '"';
    }
    out[pos] = '\0';
}

static bool _insert_blob_lines(void *state, doc_buffer_t *buf,
                               u32 *io_row, const u8 *data, u32 byte_len)
{
    char line_buf[96];
    u32 off = 0;
    while (off < byte_len)
    {
        u32 chunk = byte_len - off;
        if (chunk > 32)
        {
            chunk = 32;
        }
        _bytes_to_hex_line(data + off, chunk, line_buf, sizeof(line_buf));
        if (!doc_insert_line_at(state, buf, *io_row, line_buf))
        {
            return false;
        }
        (*io_row)++;
        off += chunk;
    }
    return true;
}

void doc_emit_sprite_block(void *s, doc_buffer_t *buf, u32 *ins,
                               const char *name, u32 w, u32 h, const u32 *px)
{
    char line[160];
    snprintf(line, sizeof(line), "// @para:sprite %s %u %u", name, w, h);
    doc_insert_line_at(s, buf, (*ins)++, line);
    snprintf(line, sizeof(line), "u32 *%s_px = (u32 *)__blob(", name);
    doc_insert_line_at(s, buf, (*ins)++, line);
    _insert_blob_lines(s, buf, ins, (const u8 *)px, w * h * 4u);
    doc_insert_line_at(s, buf, (*ins)++, ");");
    snprintf(line, sizeof(line), "gfx::sprite_t %s = { %u, %u, 0, %s_px };",
             name, w, h, name);
    doc_insert_line_at(s, buf, (*ins)++, line);
}

void doc_emit_wave_block(void *s, doc_buffer_t *buf, u32 *ins,
                             const char *name, u32 nsamples, const i16 *samp)
{
    char line[160];
    snprintf(line, sizeof(line), "// @para:wave %s %u", name, nsamples);
    doc_insert_line_at(s, buf, (*ins)++, line);
    snprintf(line, sizeof(line), "i16 *%s_s = (i16 *)__blob(", name);
    doc_insert_line_at(s, buf, (*ins)++, line);
    _insert_blob_lines(s, buf, ins, (const u8 *)samp, nsamples * 2u);
    doc_insert_line_at(s, buf, (*ins)++, ");");
}

void doc_emit_mesh_block(void *s, doc_buffer_t *buf, u32 *ins,
                             const char *name, u32 nv, u32 nt,
                             const para_mesh_vert_t *verts, const para_mesh_tri_t *tris)
{
    char line[160];
    snprintf(line, sizeof(line), "// @para:mesh3d %s %u %u", name, nv, nt);
    doc_insert_line_at(s, buf, (*ins)++, line);
    snprintf(line, sizeof(line), "gfx::mesh_vert_t *%s_v = (gfx::mesh_vert_t *)__blob(", name);
    doc_insert_line_at(s, buf, (*ins)++, line);
    _insert_blob_lines(s, buf, ins, (const u8 *)verts, nv * (u32)sizeof(para_mesh_vert_t));
    doc_insert_line_at(s, buf, (*ins)++, ");");
    snprintf(line, sizeof(line), "gfx::mesh_tri_t *%s_t = (gfx::mesh_tri_t *)__blob(", name);
    doc_insert_line_at(s, buf, (*ins)++, line);
    _insert_blob_lines(s, buf, ins, (const u8 *)tris, nt * (u32)sizeof(para_mesh_tri_t));
    doc_insert_line_at(s, buf, (*ins)++, ");");
    snprintf(line, sizeof(line), "gfx::mesh3d_t %s = { %u, %u, 0, %s_v, %s_t };",
             name, nv, nt, name, name);
    doc_insert_line_at(s, buf, (*ins)++, line);
}

bool doc_emit(doc_buffer_t *buf, doc_value_t *v)
{
    u32 row = buf->line_count - 1, start = row;
    u32 expected = v->kind == DOC_SPRITE ? 4 + (v->a*v->b*4+31)/32 :
                   v->kind == DOC_WAVE ? 3 + (v->a*2+31)/32 :
                   6 + (v->a*8+31)/32 + (v->b*12+31)/32;
    if (v->kind == DOC_SPRITE) doc_emit_sprite_block(0, buf, &row, v->name, v->a, v->b, v->pixels);
    else if (v->kind == DOC_MESH) doc_emit_mesh_block(0, buf, &row, v->name, v->a, v->b, v->verts, v->tris);
    else if (v->kind == DOC_WAVE) doc_emit_wave_block(0, buf, &row, v->name, v->a, v->samples);
    else return false;
    return row-start == expected && row+1 == buf->line_count;
}

bool doc_decode(doc_buffer_t *buf, u32 row, doc_value_t *v)
{
    ed_line_t *ln = buf->lines[row];
    char name[64];
    u32 a = 0, b = 0;
    u32 k = ln->drawer_kind;
    const char *tag = k == DOC_SPRITE ? "@para:sprite " : k == DOC_WAVE ? "@para:wave " : "@para:mesh3d ";
    if (!doc_parse_para_anchor(ln, tag, name, sizeof(name), &a, &b) || !a || strlen(name) >= sizeof(v->name))
        return false;
    strcpy(v->name, name);
    v->kind = k;
    v->a = a;
    v->b = b;
    if (k == DOC_SPRITE && a <= 64 && b && b <= 64)
        return doc_blob_read_bytes(buf, row, 0, (u8 *)v->pixels, a*b*4) == a*b*4;
    if (k == DOC_WAVE && a <= DOC_BYTES/2)
    {
        v->b = 44100;
        return doc_blob_read_bytes(buf, row, 0, (u8 *)v->samples, a*2) == a*2;
    }
    if (k == DOC_MESH && a <= 64 && b && b <= 64)
        return doc_blob_read_bytes(buf, row, 0, (u8 *)v->verts, a*8) == a*8 &&
               doc_blob_read_bytes(buf, row, 1, (u8 *)v->tris, b*12) == b*12;
    return false;
}

/* ---- Pure-Integer IEEE-754 f32 <-> Q8.8 Converters (zero kernel SSE) ---- */

i32 doc_f32_bits_to_q8(u32 bits)
{
    u32 sign = bits >> 31;
    i32 exp  = (i32)((bits >> 23) & 0xFFu) - 127;
    u32 mant = bits & 0x7FFFFFu;
    if (exp < -12)
    {
        return 0;
    }
    if (exp > 16)
    {
        return sign ? -32767 : 32767;
    }
    u64 val = (u64)(0x800000u | mant);
    i32 shift = 15 - exp; /* 23 - 8 = 15 */
    u64 q = (shift >= 0) ? (val >> (u32)shift) : (val << (u32)(-shift));
    if (q > 32767u)
    {
        q = 32767u;
    }
    return sign ? -(i32)q : (i32)q;
}

u32 doc_q8_to_f32_bits(i32 q8)
{
    if (q8 == 0)
    {
        return 0u;
    }
    u32 sign = (q8 < 0) ? 0x80000000u : 0u;
    uint32_t mag = (q8 < 0) ? (0u - (uint32_t)q8) : (uint32_t)q8;
    i32 msb  = 31 - __builtin_clz(mag);
    i32 exp  = (msb - 8) + 127;
    u32 mant = (msb >= 23) ? ((mag >> (u32)(msb - 23)) & 0x7FFFFFu)
                           : ((mag << (u32)(23 - msb)) & 0x7FFFFFu);
    return sign | ((u32)exp << 23) | mant;
}

bool doc_parse_asset_anchor(const ed_line_t *ln, char *kind_out, u32 kind_cap,
                            char *name_out, u32 name_cap,
                            char *path_out, u32 path_cap)
{
    if (!ln || !ln->text || !kind_out || !name_out || !path_out ||
        kind_cap == 0 || name_cap == 0 || path_cap == 0)
    {
        return false;
    }
    u32 p = 0;
    while (p < ln->len && (ln->text[p] == ' ' || ln->text[p] == '\t' || ln->text[p] == '/'))
    {
        p++;
    }
    if (p + 12 > ln->len || memcmp(ln->text + p, "@para:asset ", 12) != 0)
    {
        return false;
    }
    p += 12;

    char *dsts[3] = { kind_out, name_out, path_out };
    u32   caps[3] = { kind_cap, name_cap, path_cap };
    for (u32 tok = 0; tok < 3; tok++)
    {
        while (p < ln->len && (ln->text[p] == ' ' || ln->text[p] == '\t'))
        {
            p++;
        }
        u32 n = 0;
        while (p < ln->len && ln->text[p] != ' ' && ln->text[p] != '\t' &&
               ln->text[p] != '\r' && ln->text[p] != '\n')
        {
            if (n + 1 < caps[tok])
            {
                dsts[tok][n++] = ln->text[p];
            }
            p++;
        }
        dsts[tok][n] = '\0';
        if (n == 0)
        {
            return false;
        }
    }
    return true;
}

void doc_draw_sea_mesh(canvas_t *sub, i32 off_x, i32 off_y,
                       i32 dr_w, i32 dr_h, i32 hdr_h,
                       const doc_sea_tri_t *tris, u32 tri_count,
                       i32 yaw, i32 pitch, i32 zoom)
{
    if (!sub || !tris || tri_count == 0 || dr_w <= 0 || dr_h <= 0)
    {
        return;
    }
    i32 sy = doc_sin_q8(yaw);
    i32 cy = doc_sin_q8(yaw + 64);
    i32 sp = doc_sin_q8(pitch);
    i32 cp = doc_sin_q8(pitch + 64);
    i32 cx = dr_w / 2;
    i32 cy_mid = hdr_h + (dr_h - hdr_h) / 2;

    u32 limit = (tri_count > 512u) ? 512u : tri_count;
    for (u32 ti = 0; ti < limit; ti++)
    {
        const doc_sea_tri_t *t = &tris[ti];
        const u32 *pts[3] = { t->p0, t->p1, t->p2 };
        i32 sx[3], sy_p[3];
        bool ok = true;

        for (u32 k = 0; k < 3; k++)
        {
            i32 x = doc_f32_bits_to_q8(pts[k][0]);
            i32 y = doc_f32_bits_to_q8(pts[k][1]);
            i32 z = doc_f32_bits_to_q8(pts[k][2]);
            i32 rx = (x * cy - z * sy) / 256;
            i32 rz = (x * sy + z * cy) / 256;
            i32 ry = (y * cp - rz * sp) / 256;
            i32 rz2 = (y * sp + rz * cp) / 256;
            i32 denom = 900 + rz2;
            if (denom < 64)
            {
                ok = false;
                break;
            }
            i64 px64 = (i64)cx + ((i64)rx * (i64)zoom) / (i64)denom;
            i64 py64 = (i64)cy_mid - ((i64)ry * (i64)zoom) / (i64)denom;
            if (px64 < -(i64)dr_w || px64 > (i64)(2 * dr_w) ||
                py64 < -(i64)dr_h || py64 > (i64)(2 * dr_h))
            {
                ok = false;
                break;
            }
            sx[k]   = (i32)px64;
            sy_p[k] = (i32)py64;
        }
        if (!ok)
        {
            continue;
        }
        u32 col = t->color ? t->color : 0xFF88CCFF;
        doc_dr_line(sub, off_x, off_y, sx[0], sy_p[0], sx[1], sy_p[1], col);
        doc_dr_line(sub, off_x, off_y, sx[1], sy_p[1], sx[2], sy_p[2], col);
        doc_dr_line(sub, off_x, off_y, sx[2], sy_p[2], sx[0], sy_p[0], col);
    }
}

static void _fmt_q8_f32(char *out, u32 cap, i32 q8)
{
    bool neg = (q8 < 0);
    uint32_t mag = neg ? (0u - (uint32_t)q8) : (uint32_t)q8;
    uint32_t whole = mag >> 8;
    uint32_t frac = ((mag & 0xFFu) * 1000u + 128u) >> 8;
    if (frac >= 1000u)
    {
        whole++;
        frac -= 1000u;
    }
    snprintf(out, cap, "%s%u.%03uf", (neg && (whole || frac)) ? "-" : "", whole, frac);
}

void doc_emit_seamesh_block(void *s, doc_buffer_t *buf, u32 *ins,
                            const char *name, const doc_sea_mesh_t *mesh)
{
    if (!buf || !ins || !name || !mesh || !mesh->tris || mesh->tri_count == 0)
    {
        return;
    }
    char line[320];
    u32 nt = mesh->tri_count;
    snprintf(line, sizeof(line), "// @para:seamesh %s %u", name, nt);
    doc_insert_line_at(s, buf, (*ins)++, line);
    snprintf(line, sizeof(line), "sea::tri_t *%s_tris = (sea::tri_t *)__blob(", name);
    doc_insert_line_at(s, buf, (*ins)++, line);
    _insert_blob_lines(s, buf, ins, (const u8 *)mesh->tris, nt * (u32)sizeof(doc_sea_tri_t));
    doc_insert_line_at(s, buf, (*ins)++, ");");

    i32 bmin[3], bmax[3];
    bool has_bounds = false;
    for (u32 a = 0; a < 3; a++)
    {
        if (mesh->bounds_min[a] != 0u || mesh->bounds_max[a] != 0u)
        {
            has_bounds = true;
            break;
        }
    }
    if (has_bounds)
    {
        for (u32 a = 0; a < 3; a++)
        {
            bmin[a] = doc_f32_bits_to_q8(mesh->bounds_min[a]);
            bmax[a] = doc_f32_bits_to_q8(mesh->bounds_max[a]);
            if (bmin[a] > bmax[a])
            {
                has_bounds = false;
                break;
            }
        }
    }
    if (!has_bounds)
    {
        bmin[0] = bmin[1] = bmin[2] = 32767;
        bmax[0] = bmax[1] = bmax[2] = -32767;
        for (u32 ti = 0; ti < nt; ti++)
        {
            const u32 *pts[3] = { mesh->tris[ti].p0, mesh->tris[ti].p1, mesh->tris[ti].p2 };
            for (u32 k = 0; k < 3; k++)
            {
                for (u32 a = 0; a < 3; a++)
                {
                    i32 v = doc_f32_bits_to_q8(pts[k][a]);
                    if (v < bmin[a]) { bmin[a] = v; }
                    if (v > bmax[a]) { bmax[a] = v; }
                }
            }
        }
    }

    char mn[3][20], mx[3][20];
    for (u32 a = 0; a < 3; a++)
    {
        _fmt_q8_f32(mn[a], sizeof(mn[a]), bmin[a]);
        _fmt_q8_f32(mx[a], sizeof(mx[a]), bmax[a]);
    }
    snprintf(line, sizeof(line),
             "sea::mesh_t %s = { %s_tris, %u, %u, { { %s, %s, %s }, { %s, %s, %s } } };",
             name, name, nt, nt, mn[0], mn[1], mn[2], mx[0], mx[1], mx[2]);
    doc_insert_line_at(s, buf, (*ins)++, line);
}

void doc_emit_asset_link(void *s, doc_buffer_t *buf, u32 *ins,
                         const char *kind, const char *name, const char *path)
{
    if (!buf || !ins || !kind || !name || !path)
    {
        return;
    }
    char line[384];
    snprintf(line, sizeof(line), "// @para:asset %s %s %s", kind, name, path);
    doc_insert_line_at(s, buf, (*ins)++, line);
}
