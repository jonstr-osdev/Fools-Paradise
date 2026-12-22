#pragma once
#include "proc/paradise.h"
#include "video/canvas.h"

/* Phase 4.4 C mirror structs (must match /lib/gfx/assets.mosl; NO FP/SSE types) */
typedef struct {
    u16  w;
    u16  h;
    u32  flags;
    u32 *pixels;
} para_sprite_t;
_Static_assert(sizeof(para_sprite_t) == 16, "para_sprite_t ABI");

typedef struct {
    i16 x;
    i16 y;
    i16 z;
    u16 _pad;
} para_mesh_vert_t;
_Static_assert(sizeof(para_mesh_vert_t) == 8, "para_mesh_vert_t ABI");

typedef struct {
    u16 i0;
    u16 i1;
    u16 i2;
    u16 _pad;
    u32 color;
} para_mesh_tri_t;
_Static_assert(sizeof(para_mesh_tri_t) == 12, "para_mesh_tri_t ABI");

typedef struct {
    u16               vert_count;
    u16               tri_count;
    u32               flags;
    para_mesh_vert_t *verts;
    para_mesh_tri_t  *tris;
} para_mesh3d_t;
_Static_assert(sizeof(para_mesh3d_t) == 24, "para_mesh3d_t ABI");


typedef struct { u32 count, rate; i16 *samples; } doc_wave_t;

/* MOSL SSOT C mirror structs (pure integer / IEEE-754 u32 bits; zero kernel SSE)
 * Byte-for-byte identical to sea::tri_t, sea::mesh_t, aot_sound_t, gfx::tex_t. */
typedef struct {
    u32 p0[3];
    u32 p1[3];
    u32 p2[3];
    u32 n[3];
    u32 uv0[2];
    u32 uv1[2];
    u32 uv2[2];
    u32 color;
} doc_sea_tri_t;
_Static_assert(sizeof(doc_sea_tri_t) == 76, "doc_sea_tri_t ABI == sea::tri_t");

typedef struct {
    doc_sea_tri_t *tris;
    u32            tri_count;
    u32            tri_cap;
    u32            bounds_min[3];
    u32            bounds_max[3];
    void          *ext;
} doc_sea_mesh_t;
_Static_assert(sizeof(doc_sea_mesh_t) == 48, "doc_sea_mesh_t ABI == sea::mesh_t");

typedef struct {
    i16      *pcm;
    u32       frames;
    u32       rate;
    u16       channels;
    u16       _pad;
    uint32_t  _pad2;
} doc_sound_t;
_Static_assert(sizeof(doc_sound_t) == 24, "doc_sound_t ABI == aot_sound_t");

typedef struct {
    u32 *pixels;
    u32  w;
    u32  h;
} doc_tex_t;
_Static_assert(sizeof(doc_tex_t) == 16, "doc_tex_t ABI == gfx::tex_t");

enum {
    DOC_SPRITE = 1, DOC_MESH, DOC_WAVE, DOC_TEXT, DOC_LINK, DOC_SOURCE, DOC_OUTPUT, DOC_ERROR,
    DOC_SEA_MESH = 9, DOC_SOUND = 10, DOC_TEX = 11
};
_Static_assert(ED_DRAWER_SPRITE == DOC_SPRITE, "ED_DRAWER_SPRITE must match DOC_SPRITE");
_Static_assert(ED_DRAWER_MESH3D == DOC_MESH, "ED_DRAWER_MESH3D must match DOC_MESH");
_Static_assert(ED_DRAWER_WAVEFORM == DOC_WAVE, "ED_DRAWER_WAVEFORM must match DOC_WAVE");
#define DOC_BYTES 16384
#define DOC_W 128
#define DOC_H 80
typedef struct {
    u32 kind, a, b, flags;
    char name[48];
    union { u32 pixels[DOC_BYTES/4]; i16 samples[DOC_BYTES/2]; char text[DOC_BYTES];
            struct { para_mesh_vert_t verts[64]; para_mesh_tri_t tris[64]; }; };
} doc_value_t;

void doc_preview(doc_value_t *v, canvas_t *sub);
bool doc_emit(doc_buffer_t *buf, doc_value_t *v);
bool doc_decode(doc_buffer_t *buf, u32 row, doc_value_t *v);
bool doc_load_fpfs(doc_buffer_t *buf, const char *path);
int doc_save_fpfs(doc_buffer_t *buf, const char *path, u32 mount, u32 lba);
bool doc_append(doc_buffer_t *buf, const char *line);
const u32 *doc_strip(u64 tag, u32 height);
void doc_capture(char c);
/* Console tags are transient view coordinates. The entry owns the entire
 * logical source, even when only part of it is visible in scrollback. */
typedef struct { u32 id, book, kind; char *text; } doc_source_t;
bool doc_submission(doc_source_t *slot, const char *text, u32 id, bool note);
static inline u64 doc_position(u32 id, u32 line, u32 column, bool diagnostic)
{
    return ((u64)id << 32) | (diagnostic ? 0x80000000u : 0) |
           ((column & 0x7fffu) << 16) | (line & 0xffffu);
}
void doc_prompt(void);
u32 doc_use(const char *book);
u32 doc_put(const char *name, u32 kind, const void *data);
void *doc_get(const char *name, u32 kind);
u32 doc_id(const char *name);
u32 doc_kind(const char *name);
u32 doc_show(const char *name);
u32 doc_follow(u64 tag);
u32 doc_save(const char *path);
u32 doc_open(const char *path);
u32 doc_list(void);
u32 doc_play(const char *name);
u32 doc_export(const char *name, const char *path);
u32 doc_import(const char *name, const char *path, u32 kind);

typedef enum {
    CHIP_NONE = 0,
    CHIP_OPEN,
    CHIP_RUN,
    CHIP_MSG,
    CHIP_SRC,
    CHIP_DOC,
    CHIP_SIG,
    CHIP_ASSET,
} para_chip_kind_t;

typedef struct {
    u8   kind;
    u32  start_col;
    u32  end_col;
    u32  pay_start;
    u32  pay_len;
} para_chip_t;


bool doc_insert_line_at(void *context, doc_buffer_t *buf, u32 row, const char *text);
bool doc_str_contains_lit(const char *hay, u32 hay_len, const char *needle);
u8 doc_detect_para_tag(const ed_line_t *ln, u8 *out_rows);
i32 doc_sin_q8(i32 ang);
void doc_dr_pixel(canvas_t *sub, i32 off_x, i32 off_y, i32 lx, i32 ly, u32 col);
void doc_dr_rect(canvas_t *sub, i32 off_x, i32 off_y,
                     i32 lx, i32 ly, i32 rw, i32 rh, u32 col);
void doc_dr_fill_rect(canvas_t *sub, i32 off_x, i32 off_y,
                          i32 lx, i32 ly, i32 rw, i32 rh, u32 col);
void doc_dr_line(canvas_t *sub, i32 off_x, i32 off_y,
                     i32 x0, i32 y0, i32 x1, i32 y1, u32 col);
i32 doc_hex_nibble(char c);
bool doc_parse_para_anchor(const ed_line_t *ln, const char *prefix,
                               char *name_out, u32 name_cap,
                               u32 *out_a, u32 *out_b);
u32 doc_blob_read_bytes(const doc_buffer_t *buf, u32 anchor_row, u32 blob_idx,
                            u8 *out_bytes, u32 max_bytes);
bool doc_blob_write_bytes(doc_buffer_t *buf, u32 anchor_row, u32 blob_idx,
                              u32 byte_off, const u8 *in_bytes, u32 count);
void doc_draw_sprite(canvas_t *sub, i32 off_x, i32 off_y,
                        i32 grid_x, i32 grid_y, i32 cell_px, u32 sw, u32 sh, u32 *px_buf);
void doc_draw_mesh(canvas_t *sub, i32 off_x, i32 off_y,
                        i32 dr_w, i32 dr_h, i32 hdr_h, u32 nv, u32 nt, para_mesh_vert_t *verts, para_mesh_tri_t *tris, i32 yaw, i32 pitch, i32 zoom);
void doc_draw_wave(canvas_t *sub, i32 off_x, i32 off_y,
                        i32 dr_w, i32 dr_h, i32 hdr_h, u32 nsamples, i16 *samples);
u32 doc_scan_line_chips(const ed_line_t *ln, para_chip_t *out, u32 max_chips);
void doc_emit_sprite_block(void *s, doc_buffer_t *buf, u32 *ins,
                               const char *name, u32 w, u32 h, const u32 *px);
void doc_emit_mesh_block(void *s, doc_buffer_t *buf, u32 *ins,
                             const char *name, u32 nv, u32 nt,
                             const para_mesh_vert_t *verts, const para_mesh_tri_t *tris);
void doc_emit_wave_block(void *s, doc_buffer_t *buf, u32 *ins,
                             const char *name, u32 nsamples, const i16 *samp);

/* MOSL SSOT sea::mesh_t & @para:asset helpers (zero SSE in kernel) */
i32  doc_f32_bits_to_q8(u32 bits);
u32  doc_q8_to_f32_bits(i32 q8);
bool doc_parse_asset_anchor(const ed_line_t *ln, char *kind_out, u32 kind_cap,
                            char *name_out, u32 name_cap,
                            char *path_out, u32 path_cap);
void doc_draw_sea_mesh(canvas_t *sub, i32 off_x, i32 off_y,
                       i32 dr_w, i32 dr_h, i32 hdr_h,
                       const doc_sea_tri_t *tris, u32 tri_count,
                       i32 yaw, i32 pitch, i32 zoom);
void doc_emit_seamesh_block(void *s, doc_buffer_t *buf, u32 *ins,
                            const char *name, const doc_sea_mesh_t *mesh);
void doc_emit_asset_link(void *s, doc_buffer_t *buf, u32 *ins,
                         const char *kind, const char *name, const char *path);
