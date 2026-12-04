/* ── glyph-extractor ── TTF → 1bpp bitmap font for MOS64 ROM ─────────
 *
 *  Standalone host-side utility.  Reads a TrueType (.ttf) font file,
 *  rasterizes a range of codepoints at a chosen pixel height, and
 *  emits a packed 1bpp glyph bitmap suitable for embedding in the
 *  MOS64 ROM or linking into a program image.
 *
 *  Output formats:
 *    .bin   – raw binary (default)
 *    .h     – C header with uint8_t array   (--header)
 *    .asm   – MOS64 assembler .db directives (--asm)
 *
 *  Layout of the .bin:
 *    Bytes  0..15  : 16-byte header
 *    Bytes 16..end : glyph data, one glyph after another
 *
 *  Header (16 bytes, little-endian):
 *    [0]     magic 'M'
 *    [1]     magic 'F'
 *    [2]     magic 'N'
 *    [3]     magic 'T'
 *    [4]     version (1)
 *    [5]     glyph_width   (pixels, fixed-width cell)
 *    [6]     glyph_height  (pixels)
 *    [7]     bytes_per_row (ceil(glyph_width / 8))
 *    [8..9]  first_codepoint (LE16)
 *    [10..11] last_codepoint  (LE16)
 *    [12..13] glyph_count     (LE16)
 *    [14..15] reserved (0)
 *
 *  Each glyph occupies bytes_per_row × glyph_height bytes.
 *  Bit 7 of byte 0 is the leftmost pixel; bit 0 is the 8th pixel.
 *  Set bit = foreground, clear bit = background.
 *
 *  Uses stb_truetype.h (public domain / MIT, Sean Barrett).
 *  Build:  gcc -O2 -o glyph-extractor main.c -lm
 *
 *  License: same as the MOS64 toolchain.
 * ──────────────────────────────────────────────────────────────────── */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

/* ── Defaults ────────────────────────────────────────────────────── */

#define DEFAULT_HEIGHT       16
#define DEFAULT_FIRST_CP     0x20   /* space */
#define DEFAULT_LAST_CP      0x7E   /* tilde */
#define DEFAULT_THRESHOLD    80     /* lower catches more anti-aliased edge pixels */
#define DEFAULT_OVERSAMPLE   2      /* 2x default — critical for small cell sizes */

#define HEADER_SIZE          16
#define MAGIC_0 'M'
#define MAGIC_1 'F'
#define MAGIC_2 'N'
#define MAGIC_3 'T'
#define FORMAT_VERSION       1

/* ── Usage ───────────────────────────────────────────────────────── */

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [options] <input.ttf>\n"
        "\n"
        "Options:\n"
        "  -o <file>        Output file (default: font.bin)\n"
        "  --height <px>    Glyph cell height in pixels (default: 16)\n"
        "  --width <px>     Force cell width  (default: auto from font metrics)\n"
        "  --first <cp>     First codepoint, decimal or 0xHH (default: 0x20)\n"
        "  --last  <cp>     Last  codepoint, decimal or 0xHH (default: 0x7E)\n"
        "  --threshold <n>  Alpha threshold 0-255 for 1bpp (default: 128)\n"
        "  --oversample <n> Render at Nx then downsample (1,2,4; default: 2)\n"
        "  --fit-width      Scale so advance width fills cell width (small sizes)\n"
        "  --bold           Thicken strokes by 1px (morphological dilation)\n"
        "  --header         Emit C header (.h) instead of raw binary\n"
        "  --asm            Emit MOS64 assembler (.asm) instead of raw binary\n"
        "  --preview        Print ASCII art preview to stdout\n"
        "  --verbose        Print metrics and progress\n"
        "  -h, --help       Show this help\n"
        "\n"
        "Examples:\n"
        "  %s --height 16 IBMPlexMono-Regular.ttf\n"
        "  %s --height 8 --width 8 --first 0 --last 255 -o rom_font.h --header font.ttf\n"
        "\n"
        "Output .bin layout: 16-byte header + packed 1bpp glyph bitmaps.\n"
        "See source for header format details.\n",
        prog, prog, prog);
}

/* ── Helpers ─────────────────────────────────────────────────────── */

static uint32_t parse_codepoint(const char *s)
{
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        return (uint32_t)strtoul(s, NULL, 16);
    return (uint32_t)strtoul(s, NULL, 10);
}

static uint8_t *load_file(const char *path, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    if (out_size) *out_size = (size_t)sz;
    return buf;
}

/* Write little-endian 16. */
static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

/* ── Main ────────────────────────────────────────────────────────── */

int main(int argc, char **argv)
{
    /* --- parse args --- */
    const char *input_path  = NULL;
    const char *output_path = "font.bin";
    int   cell_height  = DEFAULT_HEIGHT;
    int   cell_width   = 0;          /* 0 = auto-detect */
    int   first_cp     = DEFAULT_FIRST_CP;
    int   last_cp      = DEFAULT_LAST_CP;
    int   threshold    = DEFAULT_THRESHOLD;
    int   oversample  = DEFAULT_OVERSAMPLE;
    int   fit_width    = 0;
    int   bold         = 0;
    int   emit_header  = 0;
    int   emit_asm     = 0;
    int   preview      = 0;
    int   verbose      = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]); return 0;
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            output_path = argv[++i];
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            cell_height = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            cell_width = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--first") == 0 && i + 1 < argc) {
            first_cp = (int)parse_codepoint(argv[++i]);
        } else if (strcmp(argv[i], "--last") == 0 && i + 1 < argc) {
            last_cp = (int)parse_codepoint(argv[++i]);
        } else if (strcmp(argv[i], "--threshold") == 0 && i + 1 < argc) {
            threshold = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--oversample") == 0 && i + 1 < argc) {
            oversample = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--fit-width") == 0) {
            fit_width = 1;
        } else if (strcmp(argv[i], "--bold") == 0) {
            bold = 1;
        } else if (strcmp(argv[i], "--header") == 0) {
            emit_header = 1;
        } else if (strcmp(argv[i], "--asm") == 0) {
            emit_asm = 1;
        } else if (strcmp(argv[i], "--preview") == 0) {
            preview = 1;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            verbose = 1;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        } else {
            input_path = argv[i];
        }
    }

    if (!input_path) { usage(argv[0]); return 1; }
    if (first_cp > last_cp) {
        fprintf(stderr, "Error: --first (0x%X) > --last (0x%X)\n", first_cp, last_cp);
        return 1;
    }
    if (cell_height < 4 || cell_height > 128) {
        fprintf(stderr, "Error: --height must be 4..128\n");
        return 1;
    }
    if (oversample != 1 && oversample != 2 && oversample != 4) {
        fprintf(stderr, "Error: --oversample must be 1, 2, or 4\n");
        return 1;
    }

    /* --- load TTF --- */
    size_t ttf_size = 0;
    uint8_t *ttf_data = load_file(input_path, &ttf_size);
    if (!ttf_data) { fprintf(stderr, "Failed to load: %s\n", input_path); return 1; }

    stbtt_fontinfo font;
    if (!stbtt_InitFont(&font, ttf_data, stbtt_GetFontOffsetForIndex(ttf_data, 0))) {
        fprintf(stderr, "stbtt_InitFont failed — is this a valid TTF?\n");
        free(ttf_data);
        return 1;
    }

    /* When oversampling, render at Nx the target size then downsample. */
    int render_height = cell_height * oversample;
    float scale;

    if (fit_width && cell_width > 0) {
        /* --fit-width: scale so the font's advance width maps to
         * cell_width (in oversampled coordinates = cell_width * oversample).
         * This ensures glyphs fill the cell width, ideal for small cells. */
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&font, 'M', &adv, &lsb);
        if (adv > 0) {
            scale = (float)(cell_width * oversample) / (float)adv;
        } else {
            scale = stbtt_ScaleForPixelHeight(&font, (float)render_height);
        }
    } else {
        scale = stbtt_ScaleForPixelHeight(&font, (float)render_height);
    }

    /* --- determine cell width --- */
    if (cell_width <= 0) {
        /* Use the advance width of 'M' (or first printable glyph) as
         * the cell width.  For monospaced fonts all advances are equal.
         * For proportional fonts this gives the widest common glyph. */
        int adv = 0, lsb = 0;
        int probe_cp = 'M';
        if (probe_cp < first_cp || probe_cp > last_cp)
            probe_cp = first_cp;
        stbtt_GetCodepointHMetrics(&font, probe_cp, &adv, &lsb);
        cell_width = (int)ceilf(adv * scale / oversample);
        if (cell_width < 1) cell_width = (cell_height + 1) / 2;
    }
    if (cell_width > 128) {
        fprintf(stderr, "Error: computed cell_width %d too large (max 128)\n", cell_width);
        free(ttf_data);
        return 1;
    }

    int glyph_count   = last_cp - first_cp + 1;
    int bytes_per_row  = (cell_width + 7) / 8;
    int glyph_bytes    = bytes_per_row * cell_height;
    size_t data_size   = (size_t)glyph_count * glyph_bytes;
    size_t total_size  = HEADER_SIZE + data_size;

    if (verbose) {
        printf("Font:        %s\n", input_path);
        printf("Cell:        %d x %d pixels\n", cell_width, cell_height);
        printf("Range:       U+0x%X .. U+0x%X  (%d glyphs)\n",
               first_cp, last_cp, glyph_count);
        printf("Bytes/row:   %d\n", bytes_per_row);
        printf("Glyph size:  %d bytes\n", glyph_bytes);
        printf("Data size:   %zu bytes  (+%d header = %zu total)\n",
               data_size, HEADER_SIZE, total_size);
        printf("Scale:       %.6f\n", scale);
        printf("Oversample:  %dx\n", oversample);
        printf("Threshold:   %d\n", threshold);
    }

    /* --- get font vertical metrics for baseline positioning --- */
    int ascent, descent, line_gap;
    stbtt_GetFontVMetrics(&font, &ascent, &descent, &line_gap);
    /* Baseline in the oversampled coordinate space. */
    int os_baseline = (int)(ascent * scale);
    int render_width = cell_width * oversample;

    /* In --fit-width mode the rendered height may exceed render_height.
     * Compute the actual pixel height from font metrics at this scale. */
    int actual_render_h = (int)ceilf((ascent - descent) * scale);
    if (actual_render_h > render_height)
        render_height = actual_render_h;

    /* --- allocate output buffer --- */
    uint8_t *out = (uint8_t *)calloc(1, total_size);
    if (!out) { fprintf(stderr, "Out of memory\n"); free(ttf_data); return 1; }

    /* --- write header --- */
    out[0]  = MAGIC_0;
    out[1]  = MAGIC_1;
    out[2]  = MAGIC_2;
    out[3]  = MAGIC_3;
    out[4]  = FORMAT_VERSION;
    out[5]  = (uint8_t)cell_width;
    out[6]  = (uint8_t)cell_height;
    out[7]  = (uint8_t)bytes_per_row;
    write_le16(&out[8],  (uint16_t)first_cp);
    write_le16(&out[10], (uint16_t)last_cp);
    write_le16(&out[12], (uint16_t)glyph_count);
    out[14] = 0;
    out[15] = 0;

    /* --- rasterize each glyph --- */
    int missing = 0;
    for (int cp = first_cp; cp <= last_cp; cp++) {
        int gi = stbtt_FindGlyphIndex(&font, cp);
        if (gi == 0 && cp != 0) {
            missing++;
            if (verbose)
                printf("  U+0x%X: missing glyph\n", cp);
            continue;   /* leave as zeroes = blank */
        }

        /* Get the 8-bit alpha bitmap from stb_truetype.
         * When oversampling or fit-width is active, this may be at a
         * different resolution than the final output cell. */
        int w = 0, h = 0, xoff = 0, yoff = 0;
        uint8_t *bmp = stbtt_GetCodepointBitmap(&font, 0, scale,
                                                  cp, &w, &h, &xoff, &yoff);
        if (!bmp) continue;

        /* Position glyph in the high-res coordinate space.
         * yoff is relative to baseline (negative = above baseline). */
        int y_start = os_baseline + yoff;
        int x_start = xoff;
        if (x_start < 0) x_start = 0;

        int idx = cp - first_cp;
        uint8_t *dst = &out[HEADER_SIZE + idx * glyph_bytes];

        if (oversample == 1 && !fit_width) {
            /* --- No oversampling, no fit-width: direct 1bpp thresholding --- */
            for (int row = 0; row < h; row++) {
                int cy = y_start + row;
                if (cy < 0 || cy >= cell_height) continue;
                for (int col = 0; col < w; col++) {
                    int cx = x_start + col;
                    if (cx < 0 || cx >= cell_width) continue;
                    uint8_t alpha = bmp[row * w + col];
                    if (alpha >= threshold) {
                        int byte_idx = cy * bytes_per_row + (cx >> 3);
                        int bit_idx  = 7 - (cx & 7);
                        dst[byte_idx] |= (uint8_t)(1 << bit_idx);
                    }
                }
            }
        } else {
            /* --- High-res render → downsample to cell_width × cell_height.
             *
             * The high-res canvas may be non-square relative to the output
             * (especially with --fit-width).  We downsample with independent
             * X and Y ratios so the glyph fills the output cell.
             *
             * hi_w × hi_h  = high-res canvas (render_width × render_height)
             * cell_w × cell_h = output dimensions
             * x_ratio = hi_w / cell_w,  y_ratio = hi_h / cell_h
             *
             * Each output pixel (ox, oy) samples a rectangle of size
             * x_ratio × y_ratio from the high-res canvas. --- */

            int hi_w = render_width;
            int hi_h = render_height;

            /* Build the high-res alpha canvas. */
            int hi_area = hi_w * hi_h;
            uint8_t *hi_grid = (uint8_t *)calloc(1, (size_t)hi_area);
            if (!hi_grid) { stbtt_FreeBitmap(bmp, NULL); continue; }

            /* Splat the stb bitmap into the high-res grid. */
            for (int row = 0; row < h; row++) {
                int gy = y_start + row;
                if (gy < 0 || gy >= hi_h) continue;
                for (int col = 0; col < w; col++) {
                    int gx = x_start + col;
                    if (gx < 0 || gx >= hi_w) continue;
                    hi_grid[gy * hi_w + gx] = bmp[row * w + col];
                }
            }

            /* Downsample with per-axis ratios. */
            for (int oy = 0; oy < cell_height; oy++) {
                /* Y source range for this output row. */
                int y0 = (oy * hi_h) / cell_height;
                int y1 = ((oy + 1) * hi_h) / cell_height;
                if (y1 <= y0) y1 = y0 + 1;

                for (int ox = 0; ox < cell_width; ox++) {
                    /* X source range for this output column. */
                    int x0 = (ox * hi_w) / cell_width;
                    int x1 = ((ox + 1) * hi_w) / cell_width;
                    if (x1 <= x0) x1 = x0 + 1;

                    /* Average alpha in the source rectangle. */
                    int sum = 0;
                    int count = 0;
                    for (int sy = y0; sy < y1 && sy < hi_h; sy++) {
                        for (int sx = x0; sx < x1 && sx < hi_w; sx++) {
                            sum += hi_grid[sy * hi_w + sx];
                            count++;
                        }
                    }
                    int avg = count > 0 ? sum / count : 0;
                    if (avg >= threshold) {
                        int byte_idx = oy * bytes_per_row + (ox >> 3);
                        int bit_idx  = 7 - (ox & 7);
                        dst[byte_idx] |= (uint8_t)(1 << bit_idx);
                    }
                }
            }
            free(hi_grid);
        }

        stbtt_FreeBitmap(bmp, NULL);
    }

    if (verbose && missing > 0)
        printf("Warning: %d codepoints had no glyph in this font.\n", missing);

    /* --- bold / dilation pass: OR each row with itself shifted ±1 bit --- */
    if (bold) {
        for (int cp = first_cp; cp <= last_cp; cp++) {
            int idx = cp - first_cp;
            uint8_t *g = &out[HEADER_SIZE + idx * glyph_bytes];
            for (int row = 0; row < cell_height; row++) {
                /* For single-byte-per-row fonts (width <= 8), this is simple.
                 * For wider fonts we'd need to carry bits across byte boundaries. */
                if (bytes_per_row == 1) {
                    uint8_t orig = g[row];
                    g[row] = orig | (orig << 1) | (orig >> 1);
                } else {
                    /* Multi-byte: process left-to-right, carry bits across bytes. */
                    uint8_t prev_carry = 0;
                    uint8_t saved[16]; /* max bytes_per_row = ceil(128/8) = 16 */
                    memcpy(saved, &g[row * bytes_per_row], (size_t)bytes_per_row);
                    for (int b = 0; b < bytes_per_row; b++) {
                        uint8_t orig = saved[b];
                        uint8_t left  = (uint8_t)(orig << 1) | prev_carry;
                        uint8_t right = (uint8_t)(orig >> 1);
                        if (b + 1 < bytes_per_row)
                            right |= (uint8_t)(saved[b + 1] << 7);
                        g[row * bytes_per_row + b] = orig | left | right;
                        prev_carry = (uint8_t)(orig >> 7);
                    }
                }
            }
        }
        if (verbose) printf("Applied bold/dilation pass.\n");
    }

    /* --- preview --- */
    if (preview) {
        for (int cp = first_cp; cp <= last_cp; cp++) {
            int idx = cp - first_cp;
            uint8_t *g = &out[HEADER_SIZE + idx * glyph_bytes];
            printf("--- U+0x%X '%c' ---\n", cp, (cp >= 0x20 && cp <= 0x7E) ? cp : '.');
            for (int row = 0; row < cell_height; row++) {
                for (int col = 0; col < cell_width; col++) {
                    int byte_idx = row * bytes_per_row + (col >> 3);
                    int bit_idx  = 7 - (col & 7);
                    int set = (g[byte_idx] >> bit_idx) & 1;
                    putchar(set ? '#' : '.');
                }
                putchar('\n');
            }
        }
    }

    /* --- emit output --- */
    if (emit_header) {
        /* C header output */
        FILE *f = fopen(output_path, "w");
        if (!f) { perror(output_path); free(out); free(ttf_data); return 1; }

        fprintf(f, "/* Auto-generated by glyph-extractor — do not edit. */\n");
        fprintf(f, "#ifndef FONT_DATA_H\n#define FONT_DATA_H\n\n");
        fprintf(f, "#include <stdint.h>\n\n");
        fprintf(f, "#define FONT_GLYPH_WIDTH    %d\n", cell_width);
        fprintf(f, "#define FONT_GLYPH_HEIGHT   %d\n", cell_height);
        fprintf(f, "#define FONT_BYTES_PER_ROW  %d\n", bytes_per_row);
        fprintf(f, "#define FONT_FIRST_CP       0x%X\n", first_cp);
        fprintf(f, "#define FONT_LAST_CP        0x%X\n", last_cp);
        fprintf(f, "#define FONT_GLYPH_COUNT    %d\n", glyph_count);
        fprintf(f, "#define FONT_GLYPH_BYTES    %d\n", glyph_bytes);
        fprintf(f, "#define FONT_DATA_SIZE      %zu\n\n", data_size);

        /* Header bytes */
        fprintf(f, "static const uint8_t font_header[%d] = {\n    ", HEADER_SIZE);
        for (int i = 0; i < HEADER_SIZE; i++) {
            fprintf(f, "0x%X", out[i]);
            if (i < HEADER_SIZE - 1) fprintf(f, ", ");
        }
        fprintf(f, "\n};\n\n");

        /* Glyph data, one glyph per block for readability */
        fprintf(f, "static const uint8_t font_data[%zu] = {\n", data_size);
        for (int cp = first_cp; cp <= last_cp; cp++) {
            int idx = cp - first_cp;
            uint8_t *g = &out[HEADER_SIZE + idx * glyph_bytes];
            fprintf(f, "    /* U+0x%X '%c' */\n    ",
                    cp, (cp >= 0x20 && cp <= 0x7E) ? cp : '.');
            for (int b = 0; b < glyph_bytes; b++) {
                fprintf(f, "0x%X", g[b]);
                if (idx < glyph_count - 1 || b < glyph_bytes - 1)
                    fprintf(f, ",");
                if ((b + 1) % bytes_per_row == 0 && b < glyph_bytes - 1)
                    fprintf(f, "\n    ");
            }
            fprintf(f, "\n");
        }
        fprintf(f, "};\n\n#endif /* FONT_DATA_H */\n");
        fclose(f);

        if (verbose) printf("Wrote C header: %s\n", output_path);

    } else if (emit_asm) {
        /* MOS64 assembler output */
        FILE *f = fopen(output_path, "w");
        if (!f) { perror(output_path); free(out); free(ttf_data); return 1; }

        fprintf(f, "; Auto-generated by glyph-extractor — do not edit.\n");
        fprintf(f, "; Font: %s  Cell: %dx%d  Range: U+0x%X..U+0x%X\n\n",
                input_path, cell_width, cell_height, first_cp, last_cp);

        fprintf(f, "FONT_GLYPH_WIDTH   .equ %d\n", cell_width);
        fprintf(f, "FONT_GLYPH_HEIGHT  .equ %d\n", cell_height);
        fprintf(f, "FONT_BYTES_PER_ROW .equ %d\n", bytes_per_row);
        fprintf(f, "FONT_FIRST_CP      .equ 0x%X\n", first_cp);
        fprintf(f, "FONT_LAST_CP       .equ 0x%X\n", last_cp);
        fprintf(f, "FONT_GLYPH_COUNT   .equ %d\n", glyph_count);
        fprintf(f, "FONT_GLYPH_BYTES   .equ %d\n\n", glyph_bytes);

        /* Header */
        fprintf(f, "font_header:\n    .db ");
        for (int i = 0; i < HEADER_SIZE; i++) {
            fprintf(f, "0x%X", out[i]);
            if (i < HEADER_SIZE - 1) fprintf(f, ", ");
        }
        fprintf(f, "\n\n");

        /* Glyph data */
        fprintf(f, "font_data:\n");
        for (int cp = first_cp; cp <= last_cp; cp++) {
            int idx = cp - first_cp;
            uint8_t *g = &out[HEADER_SIZE + idx * glyph_bytes];
            fprintf(f, "    ; U+0x%X '%c'\n",
                    cp, (cp >= 0x20 && cp <= 0x7E) ? cp : '.');
            for (int row = 0; row < cell_height; row++) {
                fprintf(f, "    .db ");
                for (int b = 0; b < bytes_per_row; b++) {
                    fprintf(f, "0x%X", g[row * bytes_per_row + b]);
                    if (b < bytes_per_row - 1) fprintf(f, ", ");
                }
                fprintf(f, "\n");
            }
        }
        fclose(f);

        if (verbose) printf("Wrote ASM: %s\n", output_path);

    } else {
        /* Raw binary output (default) */
        FILE *f = fopen(output_path, "wb");
        if (!f) { perror(output_path); free(out); free(ttf_data); return 1; }
        if (fwrite(out, 1, total_size, f) != total_size) {
            perror("fwrite");
            fclose(f);
            free(out);
            free(ttf_data);
            return 1;
        }
        fclose(f);

        if (verbose) printf("Wrote binary: %s  (%zu bytes)\n", output_path, total_size);
    }

    printf("OK: %d glyphs, %dx%d cell, %zu bytes%s\n",
           glyph_count, cell_width, cell_height, total_size,
           missing ? " (some codepoints missing)" : "");

    free(out);
    free(ttf_data);
    return 0;
}
