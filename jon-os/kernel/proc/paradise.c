/*************************************************************************************//*
/
/ JON-STR 03-10-2026
/  - Paradise -- C64 / TempleOS style unified screen editor + compiler
/  - ONE screen: the document IS the editor IS the terminal
/  - Type code, navigate freely, edit any line in-place
/  - Ctrl+Enter  compiles + executes; output renders directly to console
/  - Escape  exits Paradise back to Fool
/  - MOSL syntax highlighting on every visible line
/
*//*************************************************************************************/

#include "proc/paradise.h"
#include "video/canvas.h"
#include "video/console.h"
#include "video/color.h"
#include "video/font16.h"
#include "video/wm.h"
#include "video/win_api.h"
#include "stdlib/stdio.h"
#include "stdlib/string.h"
#include "stdlib/stdlib.h"
#include "task/task.h"
#include "lang/lang.h"
#include "event/event.h"
#include "drivers/keyboard.h"
#include "fs/fpfs.h"
#include "video/compositor.h"
#include "ui/ui.h"
#include "ui/ui_file_browser.h"
#include "ui/ui_menubar.h"
#include "dbg.h"
#include "dbg/debugger.h"
#include "mm/pmm.h"
#include "arch/pit.h"
#include "sys/plug.h"
#include "sys/hook.h"

/* palette-index colors for document lines (VGA compatible) */
#define COLOR_PROMPT  0x03   /* cyan    */
#define COLOR_INPUT   0x0F   /* white   */
#define COLOR_OUTPUT  0x0A   /* green   */
#define COLOR_ERROR   0x04   /* red     */

/* syntax highlighting token tags (W-028)
   Values 0x80+ avoid collision with REPL palette indices.
   _fg_to_rgb() maps these to full RGB colors. */
#define SYN_DEFAULT   0x80
#define SYN_KEYWORD   0x81
#define SYN_TYPE      0x82
#define SYN_STRING    0x83
#define SYN_COMMENT   0x84
#define SYN_NUMBER    0x85
#define SYN_OPERATOR  0x86
#define SYN_PUNC      0x87
#define SYN_IDENT     0x88
#define SYN_PREPROC   0x89

#define FIND_MAX_LEN  128

#define DBG_MAX_EXPAND_SLOTS 32
#define DBG_MAX_EXPAND_DEPTH 8
#define DBG_ARRAY_EXPAND_CAP 64
#define DBG_SEARCH_MAX_LEN   64
#define DBG_MAX_MMIO_SAMPLES 16
#define DBG_MMIO_LO          0xC0000000ULL
#define DBG_MMIO_HI          0x800000000ULL

/* ---- per-instance state (section 9.2 of TASK_OWNERSHIP spec) ---- */

#define GUTTER_COLS  6   /* 5 digits + 1 separator */

/* Forward declaration for menu callbacks */
struct paradise_state;

/* Phase 4.3 viewport-clipped canvas APIs */
extern bool canvas_subview_clipped(canvas_t *out, canvas_t *parent,
                                   int32_t x, int32_t y, int32_t w, int32_t h,
                                   int32_t vp_x, int32_t vp_y, int32_t vp_w, int32_t vp_h,
                                   int32_t *src_off_x, int32_t *src_off_y);
extern void canvas_blit_scaled_clipped(canvas_t *c, int32_t dx, int32_t dy,
                                       const uint32_t *src, uint32_t src_w, uint32_t src_h,
                                       uint32_t scale,
                                       int32_t vp_x, int32_t vp_y, int32_t vp_w, int32_t vp_h);

#include "proc/document.h"
#define PARA_MAX_MESH_STATES 16
#define PARA_OUTPUT_CAP      4096
#define PARA_MAX_TABS        8

typedef struct {
    doc_buffer_t *buf;
    bool          asset_region_raw_open;
    u32           bp_lines[DBG_MAX_BREAKPOINTS];
    bool          bp_enabled[DBG_MAX_BREAKPOINTS];
    u32           bp_count;
} para_tab_t;

typedef struct paradise_state {
    char             *child_snapshot;    /* snapshot of editor buffer for F5 child */
    char              child_filename[256]; /* filename passed to F5/F4 child compiler */
    window_t         *editor_window;     /* this Paradise's editor window */
    debug_session_t  *debug_session;     /* active debug session (owned by Paradise) */
    bool              child_run_debug;   /* true = F5 debug run, false = F4 plain run */
    u32               debug_stopped_line; /* source line where child is stopped (0=none) */
    u32               last_stop_gen;      /* last seen stop_generation */
    u64               last_stopped_rbp;   /* RBP on previous stop for expansion persistence */
    bool              debug_panel_focus;  /* true when panel owns nav/scroll input */
    u32               debug_panel_scroll; /* first visible row in debug panel */
    u32               debug_panel_cursor; /* selected row in debug panel */
    bool              locals_collapsed;   /* true to hide local vars in panel */
    bool              globals_collapsed;  /* true to hide global vars in panel */
    /* ---- struct/array expand ---- */
    void             *expand_addrs[DBG_MAX_EXPAND_SLOTS];  /* expanded addresses */
    u32               expand_depths[DBG_MAX_EXPAND_SLOTS]; /* depth per expanded slot */
    u32               expand_count;       /* number of expanded slots in use */
    /* ---- globals watch cache ---- */
    hash_glbl_var_t **globals_cache;      /* deduplicated global vars per stop_generation */
    u32               globals_cache_count;
    u32               globals_cache_cap;
    u32               globals_cache_gen;
    bool              globals_cache_valid;
    /* ---- MMIO watch sample cache (per stop_generation) ---- */
    u64               mmio_sample_addrs[DBG_MAX_MMIO_SAMPLES];
    u64               mmio_sample_vals[DBG_MAX_MMIO_SAMPLES];
    u8                mmio_sample_widths[DBG_MAX_MMIO_SAMPLES];
    u32               mmio_sample_gen;
    u32               mmio_sample_count;
    /* ---- status message ---- */
    char              status_msg[128];
    /* ---- debug panel search ---- */
    bool              dbg_search_active;  /* true when panel search bar is open */
    char              dbg_search_text[DBG_SEARCH_MAX_LEN]; /* search query */
    u32               dbg_search_len;     /* length of search text */
    u32               dbg_search_cursor;  /* cursor within search text */
    u32               dbg_search_match;   /* item_idx of current match, ~0u if none */
    /* ---- find/replace ---- */
    u8    find_active;                  /* 0 = off, 1 = find, 2 = find+replace */
    char  find_text[FIND_MAX_LEN];      /* current search string */
    u32   find_text_len;                /* length of search string */
    u32   find_cursor;                  /* cursor position within find input */
    char  replace_text[FIND_MAX_LEN];   /* replacement string */
    u32   replace_text_len;
    u32   replace_cursor;               /* cursor within replace input */
    u8    find_focus;                   /* 0 = find field, 1 = replace field */
    u32   find_match_row;               /* row of current match highlight */
    u32   find_match_col;               /* col of current match highlight */
    /* ---- tabs ---- */
    para_tab_t    tabs[PARA_MAX_TABS];
    u8            tab_count;
    u8            active_tab;
    doc_buffer_t *debug_buf;            /* tab buffer that owns active F4/F5 child */
    u16           tab_x0[PARA_MAX_TABS];
    u16           tab_x1[PARA_MAX_TABS];
    u16           tab_plus_x0;
    u16           tab_plus_x1;
    /* ---- menu ---- */
    menu_bar_t    menu_bar;
    doc_buffer_t *active_buf;
    u8            mouse_dragging;
    /* ---- autocomplete ---- */
    hash_entry_t *ac_matches[32];
    u8            ac_active;
    u8            ac_count;
    u8            ac_selected;
    u32           ac_col;            /* column where prefix starts */
    u32           ac_row;            /* row where triggered */
    u8            ac_plen;           /* typed prefix length */
    /* ---- Phase 4.4 living documents, drawers, chips & watch lenses ---- */
    bool          asset_region_raw_open;
    u32           drawer_sel_color;
    bool          drawer_drag_active;
    u8            drawer_drag_kind;
    u32           drawer_drag_row;
    i32           drawer_drag_last_x;
    i32           drawer_drag_last_y;
    i32           last_mouse_x;
    i32           last_mouse_y;
    u32           mesh_asset_ids[PARA_MAX_MESH_STATES];
    i16           mesh_yaws[PARA_MAX_MESH_STATES];
    i16           mesh_pitches[PARA_MAX_MESH_STATES];
    i16           mesh_zooms[PARA_MAX_MESH_STATES];
    u32           mesh_state_count;
    /* ---- Run chip isolated output panel ---- */
    bool          output_panel_open;
    bool          output_dirty;
    bool          run_chip_running;
    bool          render_dirty;
    bool          scroll_ensure_dirty;
    bool          assets_dirty;
    bool          output_timer_pending;
    unsigned long last_output_render_ms;
    char          run_chip_cmd[256];
    char          output_buf[PARA_OUTPUT_CAP];
    u32           output_len;
    /* ---- Watch visual lens ---- */
    bool          watch_lens_active;
} paradise_state_t;

typedef struct {
    int  done;
    bool ok;
    bool enter_ok;
    u32  modal_id;
} goto_line_ctx_t;

/* forward decls */
static void _update_title(paradise_state_t *state, doc_buffer_t *buf);
static void _kill_child(void);
static void _dbg_clear_all_expanded(paradise_state_t *ps);
static void _dbg_search_close(paradise_state_t *s);
static void _bp_shift_buf(paradise_state_t *state, doc_buffer_t *buf,
                          u32 min_line_1, i32 delta);
static void _bp_adjust_lines_span(paradise_state_t *state, doc_buffer_t *buf,
                                  u32 first_removed, u32 count);
static void _f4_spawn(doc_buffer_t *buf);
static void _f5_spawn(doc_buffer_t *buf);
static void _hotpatch_current_item(paradise_state_t *state, doc_buffer_t *buf);
static void _doc_refresh_assets_buf(doc_buffer_t *buf, bool raw_open);
static void _doc_unfold_at(paradise_state_t *state, doc_buffer_t *buf, u32 doc_row);
static void _ctrl_r_modal(paradise_state_t *s, doc_buffer_t *buf);
static u32  _calc_vis_rows(paradise_state_t *state, canvas_t *cvs);
static u32  _output_panel_height(paradise_state_t *state, canvas_t *cvs);
static void _output_panel_render(paradise_state_t *state, canvas_t *cvs);
static bool _dbg_addr_is_safe_ram(u64 addr, u64 sz);
static bool _tab_child_alive(paradise_state_t *s);
static bool _tab_is_debug_active(paradise_state_t *s, doc_buffer_t *buf);
static void _tab_sync_ds_on_child_end(paradise_state_t *s);
static void _tab_switch(paradise_state_t *s, u8 idx);
static int  _tab_open_new(paradise_state_t *s, const char *path);
static bool _tab_close(paradise_state_t *s, u8 idx);
static bool _para_open_file_at(paradise_state_t *s, const char *path,
                               u32 target_line, u32 vis_rows);
static bool _symbol_info_name(paradise_state_t *s, const char *word);
static void _extract_word_at_cursor(doc_buffer_t *buf, char *out, u32 cap);
static void _prepare_document_replace(paradise_state_t *s);
static void _para_reset_child_session(paradise_state_t *s, bool clear_bps);



/* ---- global clipboard (T-006) ---- */
#define CLIPBOARD_MAX_SIZE  262144
static char *g_clipboard_buf = (0);
static u32   g_clipboard_len = 0;

/* ==================================================================== */
/*  Color mapping: u8 palette index → color_t (32bpp RGB)              */
/* ==================================================================== */

static color_t _fg_to_rgb(u8 fg)
{
    switch (fg)
    {
        /* REPL palette indices (doc_t path) */
        case COLOR_PROMPT: return COL_CYAN;
        case COLOR_OUTPUT: return COL_LIGHT_GREEN;
        case COLOR_ERROR:  return COL_RED;
        case COLOR_INPUT:  return COL_WHITE;

        /* editor syntax tags (ed_line_t path) */
        case SYN_DEFAULT:  return COLOR_RGB(0xD4, 0xD4, 0xD4);
        case SYN_KEYWORD:  return COLOR_RGB(0x56, 0x9C, 0xD6);
        case SYN_TYPE:     return COLOR_RGB(0x4E, 0xC9, 0xB0);
        case SYN_STRING:   return COLOR_RGB(0xCE, 0x91, 0x78);
        case SYN_COMMENT:  return COLOR_RGB(0x6A, 0x99, 0x55);
        case SYN_NUMBER:   return COLOR_RGB(0xB5, 0xCE, 0xA8);
        case SYN_OPERATOR: return COLOR_RGB(0xD4, 0xD4, 0xD4);
        case SYN_PUNC:     return COLOR_RGB(0xDA, 0xDA, 0x00);
        case SYN_IDENT:    return COLOR_RGB(0xDC, 0xDC, 0xAA);
        case SYN_PREPROC:  return COLOR_RGB(0xC5, 0x86, 0xC0);

        default:           return COL_WHITE;
    }
}

/* ==================================================================== */
/*  Public API                                                          */
/* ==================================================================== */

/* ==================================================================== */
/*  doc_buffer_t -- growable line-based document model (W-014)           */
/* ==================================================================== */

#define ED_LINE_INIT_CAP   80
#define DOC_LINES_INIT_CAP 64

ed_line_t *ed_line_create(u32 initial_cap)
{
    if (initial_cap == 0)
    {
        initial_cap = ED_LINE_INIT_CAP;
    }
    ed_line_t *ln = (ed_line_t *)malloc(sizeof(ed_line_t));
    if (!ln)
    {
        return (0);
    }
    memset(ln, 0, sizeof(ed_line_t));
    static u32 serial;
    ln->uid = __atomic_add_fetch(&serial, 1, __ATOMIC_RELAXED);
    ln->text = (char *)calloc(initial_cap, 1);
    if (!ln->text)
    {
        free(ln);
        return (0);
    }
    ln->len = 0;
    ln->cap = initial_cap;
    return ln;
}

void ed_line_destroy(ed_line_t *line)
{
    if (!line)
    {
        return;
    }
    free(line->text);
    free(line);
}

void ed_line_ensure_cap(ed_line_t *line, u32 needed)
{
    if (!line || needed <= line->cap)
    {
        return;
    }
    u32 new_cap = line->cap;
    while (new_cap < needed)
    {
        new_cap *= 2;
    }
    char *new_text = (char *)calloc(new_cap, 1);
    if (!new_text)
    {
        return;
    }
    memcpy(new_text, line->text, line->len);
    free(line->text);
    line->text = new_text;
    line->cap  = new_cap;
}

/* ---- doc_buffer lifecycle ---- */

doc_buffer_t *doc_buffer_create(void)
{
    doc_buffer_t *buf = (doc_buffer_t *)malloc(sizeof(doc_buffer_t));
    if (!buf)
    {
        return (0);
    }
    memset(buf, 0, sizeof(doc_buffer_t));

    buf->line_cap = DOC_LINES_INIT_CAP;
    buf->lines = (ed_line_t **)calloc(buf->line_cap, sizeof(ed_line_t *));
    if (!buf->lines)
    {
        free(buf);
        return (0);
    }

    /* start with one empty line */
    ed_line_t *first = ed_line_create(ED_LINE_INIT_CAP);
    if (!first)
    {
        free(buf->lines);
        free(buf);
        return (0);
    }
    buf->lines[0] = first;
    buf->line_count = 1;
    return buf;
}

void doc_buffer_destroy(doc_buffer_t *buf)
{
    if (!buf)
    {
        return;
    }
    for (u32 i = 0; i < buf->line_count; i++)
    {
        ed_line_destroy(buf->lines[i]);
    }
    for (u32 i = 0; i < UNDO_MAX_DEPTH; i++)
    {
        if (buf->undo.entries[i].text_heap)
        {
            free(buf->undo.entries[i].text_heap);
        }
    }
    free(buf->saved_bytes);
    free(buf->lines);
    free(buf);
}

static void _doc_ensure_lines_cap(doc_buffer_t *buf, u32 needed)
{
    if (needed <= buf->line_cap)
    {
        return;
    }
    u32 new_cap = buf->line_cap;
    while (new_cap < needed)
    {
        new_cap *= 2;
    }
    ed_line_t **new_arr = (ed_line_t **)calloc(new_cap, sizeof(ed_line_t *));
    if (!new_arr)
    {
        return;
    }
    memcpy(new_arr, buf->lines, buf->line_count * sizeof(ed_line_t *));
    free(buf->lines);
    buf->lines = new_arr;
    buf->line_cap = new_cap;
}

/* append a blank line at the end of the document */
static void _doc_append_blank_line(doc_buffer_t *buf)
{
    _doc_ensure_lines_cap(buf, buf->line_count + 1);
    ed_line_t *ln = ed_line_create(ED_LINE_INIT_CAP);
    if (!ln)
    {
        return;
    }
    buf->lines[buf->line_count] = ln;
    buf->line_count++;
}

/* ==================================================================== */
/*  Visual row mapping & asset fold/drawer metadata                     */
/* ==================================================================== */

static u32 _line_vis_height(const ed_line_t *ln)
{
    if (!ln || ln->fold_hidden)
    {
        return 0;
    }
    u32 h = 1;
    if (ln->drawer_kind != ED_DRAWER_NONE && !ln->drawer_collapsed)
    {
        h += (u32)ln->drawer_rows;
    }
    return h;
}

static u32 _doc_total_vrows(const doc_buffer_t *buf)
{
    if (!buf || buf->line_count == 0)
    {
        return 0;
    }
    u32 total = 0;
    for (u32 i = 0; i < buf->line_count; i++)
    {
        total += _line_vis_height(buf->lines[i]);
    }
    return total;
}

static u32 _doc_row_to_vrow(const doc_buffer_t *buf, u32 doc_row)
{
    if (!buf || buf->line_count == 0)
    {
        return 0;
    }
    u32 limit = (doc_row < buf->line_count) ? doc_row : buf->line_count;
    u32 v = 0;
    for (u32 i = 0; i < limit; i++)
    {
        v += _line_vis_height(buf->lines[i]);
    }
    if (doc_row > buf->line_count)
    {
        v += (doc_row - buf->line_count);
    }
    return v;
}

static bool _vrow_to_doc_hit(const doc_buffer_t *buf, u32 vrow,
                             u32 *out_doc_row, i32 *out_drawer_subrow)
{
    if (!buf || buf->line_count == 0)
    {
        if (out_doc_row)
        {
            *out_doc_row = 0;
        }
        if (out_drawer_subrow)
        {
            *out_drawer_subrow = -1;
        }
        return false;
    }

    u32 cur_v = 0;
    u32 last_vis_row = 0;
    for (u32 i = 0; i < buf->line_count; i++)
    {
        ed_line_t *ln = buf->lines[i];
        u32 h = _line_vis_height(ln);
        if (h == 0)
        {
            continue;
        }
        last_vis_row = i;
        if (vrow < cur_v + h)
        {
            if (out_doc_row)
            {
                *out_doc_row = i;
            }
            if (out_drawer_subrow)
            {
                u32 off = vrow - cur_v;
                *out_drawer_subrow = (off == 0) ? -1 : (i32)(off - 1);
            }
            return true;
        }
        cur_v += h;
    }

    if (out_doc_row)
    {
        *out_doc_row = last_vis_row;
    }
    if (out_drawer_subrow)
    {
        *out_drawer_subrow = -1;
    }
    return false;
}

static void _doc_refresh_assets_buf(doc_buffer_t *buf, bool raw_open)
{
    if (!buf || buf->line_count == 0)
    {
        return;
    }

    bool in_assets = false;
    bool has_para_anchor = false;
    u8   anchor_kind = ED_DRAWER_NONE;
    bool in_raw_blob = false;

    u32 cur_asset_id = 0;

    for (u32 r = 0; r < buf->line_count; r++)
    {
        ed_line_t *ln = buf->lines[r];
        if (!ln)
        {
            continue;
        }
        u8 old_kind = ln->drawer_kind;
        u8 old_collapsed = ln->drawer_collapsed;

        ln->drawer_kind = ED_DRAWER_NONE;
        ln->drawer_rows = 0;
        ln->drawer_collapsed = 0;
        ln->fold_hidden = 0;
        ln->asset_id = 0;

        if (doc_str_contains_lit(ln->text, ln->len, "PARADISE_ASSETS_BEGIN"))
        {
            in_assets = true;
            has_para_anchor = false;
            anchor_kind = ED_DRAWER_NONE;
            in_raw_blob = false;
            cur_asset_id = 0;
            continue;
        }
        if (doc_str_contains_lit(ln->text, ln->len, "PARADISE_ASSETS_END"))
        {
            in_assets = false;
            has_para_anchor = false;
            anchor_kind = ED_DRAWER_NONE;
            in_raw_blob = false;
            cur_asset_id = 0;
            continue;
        }

        u8 drows = 0;
        u8 dkind = doc_detect_para_tag(ln, &drows);
        if (dkind != ED_DRAWER_NONE)
        {
            ln->drawer_kind = dkind;
            ln->drawer_rows = drows;
            ln->drawer_collapsed = (old_kind == dkind) ? old_collapsed : 0;
            ln->asset_id = ln->uid;
            ln->fold_hidden = 0;
            in_raw_blob = false;
            if (dkind == ED_DRAWER_ASSET)
            {
                has_para_anchor = false;
                anchor_kind = ED_DRAWER_NONE;
                cur_asset_id = 0;
            }
            else
            {
                cur_asset_id = ln->uid;
                has_para_anchor = true;
                anchor_kind = dkind;
            }
            continue;
        }

        if (in_assets && !has_para_anchor)
        {
            /* raw (anchor-less) blob inside the assets region */
            ln->asset_id = cur_asset_id;
            {
                bool starts_blob = doc_str_contains_lit(ln->text, ln->len, "__blob(");
                if (starts_blob)
                {
                    in_raw_blob = true;
                    ln->fold_hidden = 0;
                }
                else if (in_raw_blob)
                {
                    if (!raw_open)
                    {
                        ln->fold_hidden = 1;
                    }
                    if (doc_str_contains_lit(ln->text, ln->len, ");"))
                    {
                        in_raw_blob = false;
                    }
                }
            }
        }
        else if (has_para_anchor)
        {
            bool is_body = doc_str_contains_lit(ln->text, ln->len, "__blob(")
                        || doc_str_contains_lit(ln->text, ln->len, ");")
                        || doc_str_contains_lit(ln->text, ln->len, "sprite_t")
                        || doc_str_contains_lit(ln->text, ln->len, "mesh3d_t")
                        || doc_str_contains_lit(ln->text, ln->len, "sea::mesh_t")
                        || doc_str_contains_lit(ln->text, ln->len, "sea::tri_t")
                        || in_raw_blob;
            if (!is_body)
            {
                u32 q = 0;
                while (q < ln->len && (ln->text[q] == ' ' || ln->text[q] == '\t'))
                {
                    q++;
                }
                if (q < ln->len && ln->text[q] == '"')
                {
                    is_body = true;
                }
            }
            if (is_body)
            {
                ln->asset_id = cur_asset_id;
                if (!raw_open)
                {
                    ln->fold_hidden = 1;
                }
                if (doc_str_contains_lit(ln->text, ln->len, "__blob("))
                {
                    in_raw_blob = true;
                }
                if (doc_str_contains_lit(ln->text, ln->len, ");"))
                {
                    in_raw_blob = false;
                    if (anchor_kind == ED_DRAWER_WAVEFORM)
                    {
                        has_para_anchor = false;
                        anchor_kind = ED_DRAWER_NONE;
                        cur_asset_id = 0;
                    }
                }
                if (doc_str_contains_lit(ln->text, ln->len, "sprite_t")
                    || doc_str_contains_lit(ln->text, ln->len, "mesh3d_t")
                    || doc_str_contains_lit(ln->text, ln->len, "sea::mesh_t"))
                {
                    has_para_anchor = false;
                    anchor_kind = ED_DRAWER_NONE;
                    cur_asset_id = 0;
                }
            }
            else
            {
                has_para_anchor = false;
                anchor_kind = ED_DRAWER_NONE;
                cur_asset_id = 0;
            }
        }
    }

    if (buf->cursor_row < buf->line_count && buf->lines[buf->cursor_row]
        && buf->lines[buf->cursor_row]->fold_hidden)
    {
        u32 r = buf->cursor_row;
        while (r > 0 && buf->lines[r] && buf->lines[r]->fold_hidden)
        {
            r--;
        }
        if (buf->lines[r] && buf->lines[r]->fold_hidden)
        {
            r = buf->cursor_row;
            while (r + 1 < buf->line_count && buf->lines[r] && buf->lines[r]->fold_hidden)
            {
                r++;
            }
        }
        buf->cursor_row = r;
        if (buf->lines[r] && buf->cursor_col > buf->lines[r]->len)
        {
            buf->cursor_col = buf->lines[r]->len;
        }
    }
}

static void _doc_unfold_at(paradise_state_t *state, doc_buffer_t *buf, u32 doc_row)
{
    if (!buf || doc_row >= buf->line_count || !buf->lines[doc_row])
    {
        return;
    }
    if (!buf->lines[doc_row]->fold_hidden)
    {
        return;
    }
    if (state)
    {
        state->asset_region_raw_open = true;
    }
    _doc_refresh_assets_buf(buf, true);
}

/* ==================================================================== */
/*  Cursor navigation (W-015)                                           */
/* ==================================================================== */

void doc_cursor_up(doc_buffer_t *buf)
{
    if (!buf || buf->line_count == 0)
    {
        return;
    }
    u32 r = buf->cursor_row;
    while (r > 0)
    {
        r--;
        if (!buf->lines[r] || !buf->lines[r]->fold_hidden)
        {
            buf->cursor_row = r;
            return;
        }
    }
}

void doc_cursor_down(doc_buffer_t *buf)
{
    if (!buf || buf->line_count == 0)
    {
        return;
    }
    u32 r = buf->cursor_row + 1;
    while (r < buf->line_count && buf->lines[r] && buf->lines[r]->fold_hidden)
    {
        r++;
    }
    if (r >= buf->line_count)
    {
        /* auto-extend: append blank line */
        _doc_append_blank_line(buf);
        buf->cursor_row = buf->line_count - 1;
    }
    else
    {
        buf->cursor_row = r;
    }
}

void doc_cursor_left(doc_buffer_t *buf)
{
    if (buf->cursor_col > 0)
    {
        buf->cursor_col--;
    }
}

void doc_cursor_right(doc_buffer_t *buf)
{
    /* no right clamp -- virtual cursor past EOL */
    buf->cursor_col++;
}

void doc_cursor_home(doc_buffer_t *buf)
{
    buf->cursor_col = 0;
}

void doc_cursor_end(doc_buffer_t *buf)
{
    ed_line_t *ln = buf->lines[buf->cursor_row];
    buf->cursor_col = ln->len;
}

void doc_cursor_page_up(doc_buffer_t *buf, u32 page_rows)
{
    if (!buf || buf->line_count == 0)
    {
        return;
    }
    u32 cur_v = _doc_row_to_vrow(buf, buf->cursor_row);
    u32 target_v = (cur_v > page_rows) ? (cur_v - page_rows) : 0;
    u32 hit_row = 0;
    i32 subrow = -1;
    if (_vrow_to_doc_hit(buf, target_v, &hit_row, &subrow))
    {
        buf->cursor_row = hit_row;
    }
    else
    {
        buf->cursor_row = 0;
    }
    while (buf->cursor_row < buf->line_count
           && buf->lines[buf->cursor_row]
           && buf->lines[buf->cursor_row]->fold_hidden)
    {
        buf->cursor_row++;
    }
}

void doc_cursor_page_down(doc_buffer_t *buf, u32 page_rows)
{
    if (!buf || buf->line_count == 0)
    {
        return;
    }
    u32 cur_v = _doc_row_to_vrow(buf, buf->cursor_row);
    u32 total_v = _doc_total_vrows(buf);
    u32 target_v = cur_v + page_rows;
    if (target_v < total_v)
    {
        u32 hit_row = buf->cursor_row;
        i32 subrow = -1;
        if (_vrow_to_doc_hit(buf, target_v, &hit_row, &subrow))
        {
            buf->cursor_row = hit_row;
            return;
        }
    }
    u32 extra = (target_v >= total_v) ? (target_v - total_v + 1) : 1;
    if (extra > page_rows)
    {
        extra = page_rows;
    }
    for (u32 i = 0; i < extra; i++)
    {
        _doc_append_blank_line(buf);
    }
    buf->cursor_row = buf->line_count - 1;
}

void doc_cursor_ctrl_home(doc_buffer_t *buf)
{
    buf->cursor_row = 0;
    while (buf->cursor_row + 1 < buf->line_count
           && buf->lines[buf->cursor_row]
           && buf->lines[buf->cursor_row]->fold_hidden)
    {
        buf->cursor_row++;
    }
    buf->cursor_col = 0;
}

void doc_cursor_ctrl_end(doc_buffer_t *buf)
{
    buf->cursor_row = buf->line_count - 1;
    while (buf->cursor_row > 0
           && buf->lines[buf->cursor_row]
           && buf->lines[buf->cursor_row]->fold_hidden)
    {
        buf->cursor_row--;
    }
    ed_line_t *ln = buf->lines[buf->cursor_row];
    buf->cursor_col = ln->len;
}

static void doc_cursor_goto_line(doc_buffer_t *buf, u32 line_number, u32 visible_rows)
{
    if (!buf || buf->line_count == 0)
    {
        return;
    }

    if (line_number == 0)
    {
        line_number = 1;
    }

    if (line_number > buf->line_count)
    {
        line_number = buf->line_count;
    }

    buf->cursor_row = line_number - 1;
    paradise_state_t *st = task_current() ? (paradise_state_t *)task_current()->proc_data : (0);
    _doc_unfold_at(st, buf, buf->cursor_row);

    ed_line_t *ln = buf->lines[buf->cursor_row];
    if (ln)
    {
        if (buf->cursor_col > ln->len)
        {
            buf->cursor_col = ln->len;
        }
    }
    else
    {
        buf->cursor_col = 0;
    }

    doc_scroll_ensure_visible(buf, visible_rows);
}

/* ==================================================================== */
/*  Core editing operations (W-016)                                     */
/* ==================================================================== */

/* fill virtual space with spaces if cursor is past EOL */
static void _fill_virtual_space(ed_line_t *ln, u32 col)
{
    if (col > ln->len)
    {
        ed_line_ensure_cap(ln, col + 1);
        for (u32 i = ln->len; i < col; i++)
        {
            ln->text[i] = ' ';
        }
        ln->len = col;
    }
}

void doc_insert_char(doc_buffer_t *buf, char ch, u8 fg_color)
{
    (void)fg_color;
    ed_line_t *ln = buf->lines[buf->cursor_row];

    /* fill virtual space if cursor past EOL */
    _fill_virtual_space(ln, buf->cursor_col);

    ed_line_ensure_cap(ln, ln->len + 2);
    u32 pos = buf->cursor_col;

    /* shift right */
    if (pos < ln->len)
    {
        memmove(&ln->text[pos + 1], &ln->text[pos], ln->len - pos);
    }
    ln->text[pos] = ch;
    ln->len++;
    buf->cursor_col++;
    buf->modified = 1;
}

void doc_backspace(doc_buffer_t *buf)
{
    if (buf->cursor_col == 0 && buf->cursor_row == 0)
    {
        return;
    }

    if (buf->cursor_col == 0)
    {
        /* join current line onto previous */
        u32 prev_row = buf->cursor_row - 1;
        ed_line_t *prev = buf->lines[prev_row];
        ed_line_t *cur  = buf->lines[buf->cursor_row];
        u32 join_col = prev->len;

        ed_line_ensure_cap(prev, prev->len + cur->len + 1);
        memcpy(&prev->text[prev->len], cur->text, cur->len);
        prev->len += cur->len;

        /* remove current line from array */
        ed_line_destroy(cur);
        for (u32 i = buf->cursor_row; i < buf->line_count - 1; i++)
        {
            buf->lines[i] = buf->lines[i + 1];
        }
        buf->line_count--;
        buf->lines[buf->line_count] = (0);

        buf->cursor_row = prev_row;
        buf->cursor_col = join_col;
    }
    else
    {
        ed_line_t *ln = buf->lines[buf->cursor_row];
        u32 pos = buf->cursor_col;

        if (pos <= ln->len)
        {
            /* delete char before cursor */
            if (pos < ln->len)
            {
                memmove(&ln->text[pos - 1], &ln->text[pos], ln->len - pos);
            }
            ln->len--;
        }
        buf->cursor_col--;
    }
    buf->modified = 1;
}

void doc_delete(doc_buffer_t *buf)
{
    ed_line_t *ln = buf->lines[buf->cursor_row];

    if (buf->cursor_col < ln->len)
    {
        /* delete char at cursor */
        u32 pos = buf->cursor_col;
        if (pos < ln->len - 1)
        {
            memmove(&ln->text[pos], &ln->text[pos + 1], ln->len - pos - 1);
        }
        ln->len--;
        buf->modified = 1;
    }
    else if (buf->cursor_row < buf->line_count - 1)
    {
        /* join next line onto current */
        ed_line_t *next = buf->lines[buf->cursor_row + 1];
        ed_line_ensure_cap(ln, ln->len + next->len + 1);
        memcpy(&ln->text[ln->len], next->text, next->len);
        ln->len += next->len;

        ed_line_destroy(next);
        for (u32 i = buf->cursor_row + 1; i < buf->line_count - 1; i++)
        {
            buf->lines[i] = buf->lines[i + 1];
        }
        buf->line_count--;
        buf->lines[buf->line_count] = (0);
        buf->modified = 1;
    }
}

void doc_split_line(doc_buffer_t *buf)
{
    ed_line_t *ln = buf->lines[buf->cursor_row];
    u32 pos = buf->cursor_col;

    /* create new line with content after cursor */
    u32 tail_len = (pos < ln->len) ? (ln->len - pos) : 0;
    ed_line_t *new_ln = ed_line_create(tail_len > ED_LINE_INIT_CAP ? tail_len + 1 : ED_LINE_INIT_CAP);
    if (!new_ln)
    {
        return;
    }

    if (tail_len > 0)
    {
        memcpy(new_ln->text, &ln->text[pos], tail_len);
        new_ln->len = tail_len;
    }

    /* truncate current line at cursor */
    if (pos < ln->len)
    {
        ln->len = pos;
    }

    /* insert new line into array after current */
    _doc_ensure_lines_cap(buf, buf->line_count + 1);
    for (u32 i = buf->line_count; i > buf->cursor_row + 1; i--)
    {
        buf->lines[i] = buf->lines[i - 1];
    }
    buf->lines[buf->cursor_row + 1] = new_ln;
    buf->line_count++;

    buf->cursor_row++;
    buf->cursor_col = 0;
    buf->modified = 1;
}

void doc_tab(doc_buffer_t *buf, u8 fg_color)
{
    u32 tab_stop = 4;
    u32 spaces = tab_stop - (buf->cursor_col % tab_stop);
    for (u32 i = 0; i < spaces; i++)
    {
        doc_insert_char(buf, ' ', fg_color);
    }
}

/* ==================================================================== */
/*  Viewport scrolling (W-017)                                          */
/* ==================================================================== */

void doc_scroll_ensure_visible(doc_buffer_t *buf, u32 visible_rows)
{
    if (!buf || visible_rows == 0)
    {
        return;
    }
    u32 cur_vrow = _doc_row_to_vrow(buf, buf->cursor_row);
    if (cur_vrow < buf->scroll_top)
    {
        buf->scroll_top = cur_vrow;
    }
    else if (cur_vrow >= buf->scroll_top + visible_rows)
    {
        buf->scroll_top = cur_vrow - visible_rows + 1;
    }
}

/* ==================================================================== */
/*  Syntax highlighting (W-028)                                         */
/* ==================================================================== */

static const char *_kw_list[] = {
    "if", "else", "while", "for", "do", "switch", "case", "default",
    "break", "continue", "return", "goto", "struct", "union", "enum",
    "sizeof", "typedef", "static", "const", "extern", "volatile", "inline",
    "true", "false", "nullptr", "null", "asm", "unsafe", (0)
};

static const char *_type_list[] = {
    "void", "u8", "u16", "u32", "u64", "i8", "i16", "i32", "i64",
    "f64", "bool", (0)
};

static bool _is_ident_start(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool _is_ident_char(char c)
{
    return _is_ident_start(c) || (c >= '0' && c <= '9');
}

static bool _word_in_list(const char *word, u32 len, const char **list)
{
    for (int i = 0; list[i]; i++)
    {
        if (strlen(list[i]) == len && memcmp(word, list[i], len) == 0)
        {
            return true;
        }
    }
    return false;
}

static void _editor_highlight_line(const ed_line_t *ln, u8 *fg_out)
{
    if (!ln || !fg_out || ln->len == 0)
    {
        return;
    }
    const char *text = ln->text;
    u32 len = ln->len;
    u32 i = 0;

    memset(fg_out, SYN_DEFAULT, len);

    /* preprocessor directives: #define, #include, etc. */
    {
        u32 j = 0;
        while (j < len && (text[j] == ' ' || text[j] == '\t'))
        {
            j++;
        }
        if (j < len && text[j] == '#')
        {
            u32 hash_pos = j;
            j++;
            while (j < len && (text[j] == ' ' || text[j] == '\t'))
            {
                j++;
            }
            while (j < len && _is_ident_char(text[j]))
            {
                j++;
            }
            /* color '#' + directive keyword */
            memset(fg_out + hash_pos, SYN_PREPROC, j - hash_pos);

            /* skip whitespace after directive, color the macro name */
            while (j < len && (text[j] == ' ' || text[j] == '\t'))
            {
                j++;
            }
            if (j < len && _is_ident_start(text[j]))
            {
                u32 name_start = j;
                while (j < len && _is_ident_char(text[j]))
                {
                    j++;
                }
                memset(fg_out + name_start, SYN_IDENT, j - name_start);
            }
            /* let the rest of the line fall through to normal highlighting */
            i = j;
        }
    }

    while (i < len)
    {
        /* line comments */
        if (i + 1 < len && text[i] == '/' && text[i + 1] == '/')
        {
            memset(fg_out + i, SYN_COMMENT, len - i);
            return;
        }

        /* strings */
        if (text[i] == '"' || text[i] == '\'')
        {
            char quote = text[i];
            u32 start = i;
            i++;
            while (i < len && text[i] != quote)
            {
                if (text[i] == '\\' && i + 1 < len)
                {
                    i++;
                }
                i++;
            }
            if (i < len)
            {
                i++;
            }
            memset(fg_out + start, SYN_STRING, i - start);
            continue;
        }

        /* numbers */
        if (text[i] >= '0' && text[i] <= '9')
        {
            u32 start = i;
            if (text[i] == '0' && i + 1 < len && (text[i + 1] == 'x' || text[i + 1] == 'X'))
            {
                i += 2;
                while (i < len && ((text[i] >= '0' && text[i] <= '9') ||
                       (text[i] >= 'a' && text[i] <= 'f') ||
                       (text[i] >= 'A' && text[i] <= 'F')))
                {
                    i++;
                }
            }
            else
            {
                while (i < len && text[i] >= '0' && text[i] <= '9')
                {
                    i++;
                }
                if (i < len && text[i] == '.')
                {
                    i++;
                    while (i < len && text[i] >= '0' && text[i] <= '9')
                    {
                        i++;
                    }
                }
            }
            memset(fg_out + start, SYN_NUMBER, i - start);
            continue;
        }

        /* identifiers / keywords / types */
        if (_is_ident_start(text[i]))
        {
            u32 start = i;
            while (i < len && _is_ident_char(text[i]))
            {
                i++;
            }
            u32 word_len = i - start;
            if (_word_in_list(text + start, word_len, _kw_list))
            {
                memset(fg_out + start, SYN_KEYWORD, word_len);
            }
            else if (_word_in_list(text + start, word_len, _type_list))
            {
                memset(fg_out + start, SYN_TYPE, word_len);
            }
            else
            {
                memset(fg_out + start, SYN_IDENT, word_len);
            }
            continue;
        }

        /* operators */
        if (text[i] == '+' || text[i] == '-' || text[i] == '*' ||
            text[i] == '/' || text[i] == '%' || text[i] == '&' ||
            text[i] == '|' || text[i] == '^' || text[i] == '~' ||
            text[i] == '!' || text[i] == '<' || text[i] == '>' ||
            text[i] == '=' || text[i] == '?')
        {
            fg_out[i] = SYN_OPERATOR;
            i++;
            continue;
        }

        /* punctuation */
        if (text[i] == '(' || text[i] == ')' || text[i] == '{' ||
            text[i] == '}' || text[i] == '[' || text[i] == ']' ||
            text[i] == ';' || text[i] == ',' || text[i] == '.' ||
            text[i] == ':')
        {
            fg_out[i] = SYN_PUNC;
            i++;
            continue;
        }

        i++;
    }
}

/* ==================================================================== */
/*  FPFS file I/O (W-030)                                               */
/* ==================================================================== */

static void _doc_clear_undo(doc_buffer_t *buf)
{
    if (!buf)
    {
        return;
    }
    for (u32 i = 0; i < UNDO_MAX_DEPTH; i++)
    {
        if (buf->undo.entries[i].text_heap)
        {
            free(buf->undo.entries[i].text_heap);
        }
    }
    memset(&buf->undo, 0, sizeof(buf->undo));
}

static void _doc_reset_empty(doc_buffer_t *buf)
{
    free(buf->saved_bytes);
    buf->saved_bytes = (0);
    buf->mount_id = buf->file_lba = buf->saved_size = 0;
    buf->bom = buf->crlf = false;
    for (u32 i = 0; i < buf->line_count; i++)
    {
        ed_line_destroy(buf->lines[i]);
    }
    buf->line_count = 0;
    buf->cursor_row = 0;
    buf->cursor_col = 0;
    buf->scroll_top = 0;
    buf->sel_active = 0;
    buf->sel_anchor_row = 0;
    buf->sel_anchor_col = 0;
    _doc_clear_undo(buf);
}

static void _doc_take_contents(doc_buffer_t *dst, doc_buffer_t *src)
{
    if (!dst || !src || dst == src)
    {
        return;
    }

    _doc_reset_empty(dst);
    free(dst->lines);
    *dst = *src;
    free(src);
}

static bool _text_bytes(const char *data, u32 size)
{
    for (u32 i = 0; i < size; i++)
    {
        u8 c = (u8)data[i];
        if (c < 32 && c != '\n' && c != '\t' &&
            !(c == '\r' && i + 1 < size && data[i + 1] == '\n')) { return false; }
    }
    return true;
}

/* Store absolute paths so later directory changes cannot redirect Save. */
static bool _doc_path(char out[256], const char *path)
{
    size_t n = 1;
    out[0] = '/';
    const char *parts[2] = { path[0] == '/' ? "" : task_current()->cwd_path, path };
    for (int j = 0; j < 2; j++)
    {
        const char *p = parts[j];
        while (*p)
        {
            while (*p == '/') { p++; }
            const char *start = p;
            while (*p && *p != '/') { p++; }
            size_t len = p - start;
            if (!len || (len == 1 && start[0] == '.')) { continue; }
            if (len == 2 && start[0] == '.' && start[1] == '.')
            {
                while (n > 1 && out[n - 1] != '/') { n--; }
                if (n > 1) { n--; }
                continue;
            }
            if (n > 1) { out[n++] = '/'; }
            if (n + len >= 256) { return false; }
            memcpy(out + n, start, len);
            n += len;
        }
    }
    out[n] = 0;
    return n > 1;
}

/* Fill a private document first. A failed read must never replace a tab. */
static const char *_doc_load_error(doc_buffer_t *dst, const char *filename)
{
    task_t *me = task_current();
    fpfs_dirent_t ent;
    u32 generation = fpfs_mount_generation();
    char path[256];
    if (!dst || !filename || !_doc_path(path, filename) || fpfs_resolve_path(path, me->cwd_lba, me->cwd_secs, &ent) < 0
        || (ent.flags & FPFS_FLAG_DIR) || ent.size > 0x7FFFFFFFu)
    {
        return "Invalid or missing file";
    }
    u32 size = ent.size;
    char *tmp = (char *)malloc((size_t)size + 1);
    if (!tmp)
    {
        return "Out of memory";
    }
    int rb = size ? fpfs_read(&ent, tmp, size) : 0;
    if (rb != (int)size || generation != fpfs_mount_generation())
    {
        free(tmp);
        return "Read failed or disk changed";
    }
    if (!_text_bytes(tmp, size))
    {
        dbg_printf("PARADISE: refused binary file %s\r\n", path);
        free(tmp);
        return "Not a text file";
    }
    tmp[rb] = 0;
    doc_buffer_t *buf = doc_buffer_create();
    if (!buf)
    {
        free(tmp);
        return "Out of memory";
    }
    _doc_reset_empty(buf);

    /* strip UTF-8 BOM if present */
    char *p = tmp;
    if (rb >= 3 && (u8)p[0] == 0xEF && (u8)p[1] == 0xBB && (u8)p[2] == 0xBF)
    {
        buf->bom = true;
        p += 3;
    }

    /* parse by newlines into ed_line_t entries (stripping \r) */
    for (;;)
    {
        char *nl = (0);
        for (char *s = p; *s; s++)
        {
            if (*s == '\n')
            {
                nl = s;
                break;
            }
        }

        u32 raw_len = nl ? (u32)(nl - p) : (u32)strlen(p);
        u32 len = 0;
        for (u32 k = 0; k < raw_len; k++)
        {
            if (p[k] != '\r')
            {
                len++;
            }
        }
        _doc_ensure_lines_cap(buf, buf->line_count + 1);
        ed_line_t *ln = buf->line_count < buf->line_cap
                      ? ed_line_create(len < ED_LINE_INIT_CAP ? ED_LINE_INIT_CAP : len + 1) : (0);
        if (!ln)
        {
            doc_buffer_destroy(buf);
            free(tmp);
            return "Out of memory";
        }
        u32 out_i = 0;
        for (u32 k = 0; k < raw_len; k++)
        {
            if (p[k] != '\r')
            {
                ln->text[out_i++] = p[k];
            }
        }
        ln->len = len;
        buf->lines[buf->line_count++] = ln;

        if (!nl)
        {
            break;
        }
        if (nl > p && nl[-1] == '\r') { buf->crlf = true; }
        p = nl + 1;
    }

    strcpy(buf->filename, path);
    buf->saved_bytes = tmp;
    buf->saved_size = size;
    buf->file_lba = ent.start_lba;
    buf->mount_id = generation;
    buf->modified = 0;
    _doc_refresh_assets_buf(buf, false);
    dbg_printf("PARADISE:OPEN rows=%u bytes=%u %s\r\n", buf->line_count, size, path);
    _doc_take_contents(dst, buf);
    return (0);
}

bool doc_load_fpfs(doc_buffer_t *dst, const char *filename)
{
    return !_doc_load_error(dst, filename);
}

static bool _editor_load(paradise_state_t *s, doc_buffer_t *buf, const char *path)
{
    const char *error = _doc_load_error(buf, path);
    if (!error) return true;
    snprintf(s->status_msg, sizeof(s->status_msg), "%s: %s", error, path);
    dbg_printf("PARADISE:OPEN failed: %s\r\n", s->status_msg);
    s->render_dirty = true;
    return false;
}

int doc_save_fpfs(doc_buffer_t *buf, const char *filename, u32 expected_mount, u32 expected_lba)
{
    /* Hold through comparison, replacement and the new identity lookup. */
    FPFS_WRITE_SCOPE();
    uint32_t generation = fpfs_mount_generation();
    dbg_printf("PARADISE:SAVE: filename='%s' lines=%u\r\n",
              filename ? filename : "(null)", buf->line_count);

    char path[256];
    if (!_doc_path(path, filename)) { return -1; }
    bool same = buf->filename[0] && !strcmp(path, buf->filename);
    if (expected_mount != generation || (same && buf->mount_id != generation)) { return -2; }

    /* Compare bytes even when an in-place writer kept size and LBA unchanged.
     * Reject binary overwrite targets in Save As as well as on open. */
    fpfs_dirent_t ent;
    int found = fpfs_resolve_path(path, 0, 0, &ent);
    if (expected_lba ? (found != 0 || ent.start_lba != expected_lba) : found == 0) { return -2; }
    if (found == 0)
    {
        if ((ent.flags & FPFS_FLAG_DIR) || ent.size > 0x7fffffffu) { return -1; }
        if (same && (ent.start_lba != buf->file_lba || ent.size != buf->saved_size))
        {
            return -2;
        }
        char *check = malloc((size_t)ent.size + 1);
        if (!check) { return -1; }
        bool valid = (!ent.size || fpfs_read(&ent, check, ent.size) == (int)ent.size)
                  && _text_bytes(check, ent.size);
        bool changed = same && valid && ent.size && memcmp(check, buf->saved_bytes, ent.size);
        free(check);
        if (!valid || changed || generation != fpfs_mount_generation()) { return -2; }
        if (same && !buf->modified)
        {
            dbg_serial("PARADISE:SAVE: unchanged\r\n");
            return 0;
        }
    }
    else if (same) { return -2; }

    bool exact = !buf->modified && buf->saved_bytes;
    size_t total = buf->bom ? 3 : 0;
    for (u32 i = 0; i < buf->line_count; i++) { total += buf->lines[i]->len + 2; }
    if (exact) { total = buf->saved_size; }
    if (total > 0x7fffffffu) { return -1; }
    char *flat = malloc(total + 1);
    if (!flat) { return -1; }
    u32 pos = 0;
    if (exact)
    {
        pos = buf->saved_size;
        memcpy(flat, buf->saved_bytes, pos);
    }
    else
    {
        if (buf->bom) { memcpy(flat, "\xEF\xBB\xBF", 3); pos = 3; }
        for (u32 i = 0; i < buf->line_count; i++)
        {
            memcpy(flat + pos, buf->lines[i]->text, buf->lines[i]->len);
            pos += buf->lines[i]->len;
            if (i + 1 < buf->line_count)
            {
                if (buf->crlf) { flat[pos++] = '\r'; }
                flat[pos++] = '\n';
            }
        }
    }
    flat[pos] = 0;
    filename = path;
    task_t *me = task_current();

    /* resolve parent directory so paths like "lib/std.mosl" write into
       the correct subdirectory, not as a flat name in CWD */
    fpfs_dirent_t parent;
    const char *basename = filename;
    if (fpfs_resolve_parent(filename, me->cwd_lba, me->cwd_secs,
                            &parent, &basename) < 0)
    {
        dbg_printf("PARADISE:SAVE: resolve_parent FAILED for '%s'\r\n", filename);
        free(flat);
        return -1;
    }

    u32 dir_lba  = parent.start_lba;
    u32 dir_secs = parent.size / 512;
    if (dir_secs == 0)
    {
        dir_secs = 4;
    }

    dbg_printf("PARADISE:SAVE: dir_lba=%u dir_secs=%u basename='%s' size=%u\r\n",
              dir_lba, dir_secs, basename, pos);
    int rc = fpfs_save_path_if(path, flat, pos, generation, expected_lba);
    if (!rc && (generation != fpfs_mount_generation() || fpfs_find(dir_lba, dir_secs, basename, &ent))) { rc = -1; }

    dbg_printf("PARADISE:SAVE: fpfs_write rc=%d read_only=%d\r\n", rc, fpfs_is_read_only());
    if (rc == 0)
    {
        free(buf->saved_bytes);
        buf->saved_bytes = flat;
        buf->saved_size = pos;
        buf->file_lba = ent.start_lba;
        buf->mount_id = generation;
        strcpy(buf->filename, path);
        buf->modified = 0;
    }
    else { free(flat); }
    return rc;
}

/* ==================================================================== */
/*  Selection helpers (T-001)                                           */
/* ==================================================================== */

static void doc_sel_start(doc_buffer_t *buf)
{
    if (!buf->sel_active)
    {
        buf->sel_anchor_row = buf->cursor_row;
        buf->sel_anchor_col = buf->cursor_col;
        buf->sel_active = 1;
    }
}

static void doc_sel_clear(doc_buffer_t *buf)
{
    buf->sel_active = 0;
}

static void doc_sel_get_range(doc_buffer_t *buf, u32 *sr, u32 *sc, u32 *er, u32 *ec)
{
    if (buf->sel_anchor_row < buf->cursor_row
        || (buf->sel_anchor_row == buf->cursor_row
            && buf->sel_anchor_col <= buf->cursor_col))
    {
        *sr = buf->sel_anchor_row;
        *sc = buf->sel_anchor_col;
        *er = buf->cursor_row;
        *ec = buf->cursor_col;
    }
    else
    {
        *sr = buf->cursor_row;
        *sc = buf->cursor_col;
        *er = buf->sel_anchor_row;
        *ec = buf->sel_anchor_col;
    }
}

static char *doc_sel_to_text(doc_buffer_t *buf, u32 *out_len)
{
    if (!buf->sel_active)
    {
        *out_len = 0;
        return (0);
    }

    u32 sr, sc, er, ec;
    doc_sel_get_range(buf, &sr, &sc, &er, &ec);

    /* count total length */
    u32 total = 0;
    if (sr == er)
    {
        ed_line_t *ln = buf->lines[sr];
        u32 end = ec < ln->len ? ec : ln->len;
        u32 start = sc < ln->len ? sc : ln->len;
        total = end > start ? end - start : 0;
    }
    else
    {
        ed_line_t *first = buf->lines[sr];
        total += (first->len > sc) ? first->len - sc : 0;
        total++;
        for (u32 r = sr + 1; r < er; r++)
        {
            total += buf->lines[r]->len;
            total++;
        }
        ed_line_t *last = buf->lines[er];
        u32 last_len = ec < last->len ? ec : last->len;
        total += last_len;
    }

    char *result = (char *)malloc(total + 1);
    if (!result)
    {
        *out_len = 0;
        return (0);
    }

    u32 pos = 0;
    if (sr == er)
    {
        ed_line_t *ln = buf->lines[sr];
        u32 end = ec < ln->len ? ec : ln->len;
        u32 start = sc < ln->len ? sc : ln->len;
        u32 len = end > start ? end - start : 0;
        memcpy(result, ln->text + start, len);
        pos = len;
    }
    else
    {
        ed_line_t *first = buf->lines[sr];
        u32 flen = (first->len > sc) ? first->len - sc : 0;
        memcpy(result, first->text + sc, flen);
        pos = flen;
        result[pos++] = '\n';
        for (u32 r = sr + 1; r < er; r++)
        {
            ed_line_t *mid = buf->lines[r];
            memcpy(result + pos, mid->text, mid->len);
            pos += mid->len;
            result[pos++] = '\n';
        }
        ed_line_t *last = buf->lines[er];
        u32 last_len = ec < last->len ? ec : last->len;
        memcpy(result + pos, last->text, last_len);
        pos += last_len;
    }

    result[pos] = '\0';
    *out_len = pos;
    return result;
}

static void doc_sel_delete(doc_buffer_t *buf)
{
    if (!buf->sel_active)
    {
        return;
    }

    u32 sr, sc, er, ec;
    doc_sel_get_range(buf, &sr, &sc, &er, &ec);

    if (sr == er)
    {
        ed_line_t *ln = buf->lines[sr];
        u32 del_end = ec < ln->len ? ec : ln->len;
        u32 del_start = sc < ln->len ? sc : ln->len;
        if (del_end > del_start)
        {
            u32 tail = ln->len - del_end;
            if (tail > 0)
            {
                memmove(ln->text + del_start, ln->text + del_end, tail);
            }
            ln->len -= (del_end - del_start);
        }
    }
    else
    {
        ed_line_t *first = buf->lines[sr];
        ed_line_t *last  = buf->lines[er];

        if (sc < first->len)
        {
            first->len = sc;
        }

        u32 last_tail = (ec < last->len) ? last->len - ec : 0;
        if (last_tail > 0)
        {
            ed_line_ensure_cap(first, first->len + last_tail + 1);
            memcpy(first->text + first->len, last->text + ec, last_tail);
            first->len += last_tail;
        }

        for (u32 r = sr + 1; r <= er; r++)
        {
            ed_line_destroy(buf->lines[r]);
        }

        u32 removed = er - sr;
        for (u32 r = sr + 1; r + removed < buf->line_count; r++)
        {
            buf->lines[r] = buf->lines[r + removed];
        }
        buf->line_count -= removed;
    }

    buf->cursor_row = sr;
    buf->cursor_col = sc;
    doc_sel_clear(buf);
    buf->modified = 1;
}

/* ==================================================================== */
/*  Clipboard (T-006)                                                   */
/* ==================================================================== */

static void _doc_expand_sel_for_assets(doc_buffer_t *buf)
{
    if (!buf || !buf->sel_active || buf->line_count == 0)
    {
        return;
    }
    u32 sr, sc, er, ec;
    doc_sel_get_range(buf, &sr, &sc, &er, &ec);

    bool forward = (buf->sel_anchor_row < buf->cursor_row)
                || (buf->sel_anchor_row == buf->cursor_row
                    && buf->sel_anchor_col <= buf->cursor_col);

    if (sr < buf->line_count && buf->lines[sr] && buf->lines[sr]->fold_hidden
        && buf->lines[sr]->asset_id != 0)
    {
        u32 aid = buf->lines[sr]->asset_id;
        while (sr > 0 && buf->lines[sr - 1] && buf->lines[sr - 1]->asset_id == aid)
        {
            sr--;
        }
        sc = 0;
    }

    if (er < buf->line_count && buf->lines[er] && buf->lines[er]->asset_id != 0)
    {
        u32 aid = buf->lines[er]->asset_id;
        bool has_hidden_tail = (er + 1 < buf->line_count && buf->lines[er + 1]
                                && buf->lines[er + 1]->fold_hidden
                                && buf->lines[er + 1]->asset_id == aid);
        if (has_hidden_tail)
        {
            while (er + 1 < buf->line_count && buf->lines[er + 1]
                   && buf->lines[er + 1]->fold_hidden
                   && buf->lines[er + 1]->asset_id == aid)
            {
                er++;
            }
            ec = buf->lines[er]->len;
        }
    }

    if (forward)
    {
        buf->sel_anchor_row = sr;
        buf->sel_anchor_col = sc;
        buf->cursor_row = er;
        buf->cursor_col = ec;
    }
    else
    {
        buf->cursor_row = sr;
        buf->cursor_col = sc;
        buf->sel_anchor_row = er;
        buf->sel_anchor_col = ec;
    }
}

static void _clipboard_copy(doc_buffer_t *buf)
{
    if (!buf->sel_active)
    {
        return;
    }
    _doc_expand_sel_for_assets(buf);
    u32 len = 0;
    char *text = doc_sel_to_text(buf, &len);
    if (!text || len == 0)
    {
        if (text)
        {
            free(text);
        }
        return;
    }
    if (len > CLIPBOARD_MAX_SIZE)
    {
        free(text);
        return;
    }
    if (g_clipboard_buf)
    {
        heap_free(task_get_heap(task_get_root()), g_clipboard_buf);
        g_clipboard_buf = (0);
    }
    char *shared = (char *)heap_alloc(task_get_heap(task_get_root()), len + 1);
    if (shared)
    {
        memcpy(shared, text, len);
        shared[len] = '\0';
        g_clipboard_buf = shared;
        g_clipboard_len = len;
    }
    else
    {
        g_clipboard_len = 0;
    }
    free(text);
}

static void _clipboard_cut(doc_buffer_t *buf)
{
    if (!buf->sel_active)
    {
        return;
    }
    _clipboard_copy(buf);
    doc_sel_delete(buf);
}

static void _clipboard_paste(doc_buffer_t *buf)
{
    if (!g_clipboard_buf || g_clipboard_len == 0)
    {
        return;
    }
    if (buf->sel_active)
    {
        doc_sel_delete(buf);
    }
    for (u32 i = 0; i < g_clipboard_len; i++)
    {
        if (g_clipboard_buf[i] == '\n')
        {
            doc_split_line(buf);
        }
        else
        {
            doc_insert_char(buf, g_clipboard_buf[i], COLOR_INPUT);
        }
    }
    buf->modified = 1;
}

/* ==================================================================== */
/*  Undo/Redo stack operations (T-012)                                  */
/* ==================================================================== */

static u8 _undo_in_progress = 0;

static char *undo_entry_text(undo_entry_t *e)
{
    return e->text_heap ? e->text_heap : e->text_inline;
}

static void undo_push(undo_stack_t *stk, undo_entry_t *entry)
{
    undo_entry_t *slot = &stk->entries[stk->head];
    if (slot->text_heap)
    {
        free(slot->text_heap);
        slot->text_heap = (0);
    }
    *slot = *entry;
    stk->head = (stk->head + 1) % UNDO_MAX_DEPTH;
    if (stk->count < UNDO_MAX_DEPTH)
    {
        stk->count++;
    }
    stk->redo_count = 0;
}

static undo_entry_t *undo_pop(undo_stack_t *stk)
{
    if (stk->count == 0)
    {
        return (0);
    }
    stk->head = (stk->head + UNDO_MAX_DEPTH - 1) % UNDO_MAX_DEPTH;
    stk->count--;
    stk->redo_count++;
    return &stk->entries[stk->head];
}

static undo_entry_t *undo_pop_redo(undo_stack_t *stk)
{
    if (stk->redo_count == 0)
    {
        return (0);
    }
    undo_entry_t *e = &stk->entries[stk->head];
    stk->head = (stk->head + 1) % UNDO_MAX_DEPTH;
    stk->count++;
    stk->redo_count--;
    return e;
}

static u8 undo_try_coalesce(undo_stack_t *stk, undo_entry_t *entry)
{
    if (stk->count == 0)
    {
        return 0;
    }
    u32 prev_idx = (stk->head + UNDO_MAX_DEPTH - 1) % UNDO_MAX_DEPTH;
    undo_entry_t *prev = &stk->entries[prev_idx];

    if (prev->type == UNDO_INSERT_CHAR && entry->type == UNDO_INSERT_CHAR
        && prev->row == entry->row
        && entry->col == prev->col + prev->text_len
        && prev->text_len < UNDO_TEXT_INLINE - 1)
    {
        prev->text_inline[prev->text_len] = entry->text_inline[0];
        prev->text_len++;
        stk->redo_count = 0;
        return 1;
    }

    if (prev->type == UNDO_DELETE_CHAR && entry->type == UNDO_DELETE_CHAR
        && prev->row == entry->row
        && entry->col == prev->col - 1
        && prev->text_len < UNDO_TEXT_INLINE - 1)
    {
        memmove(&prev->text_inline[1], &prev->text_inline[0], prev->text_len);
        prev->text_inline[0] = entry->text_inline[0];
        prev->col = entry->col;
        prev->text_len++;
        stk->redo_count = 0;
        return 1;
    }

    return 0;
}

static void _undo_record_ex(doc_buffer_t *buf, undo_action_type_t type,
                            u32 row, u32 col, u32 cur_row, u32 cur_col,
                            const char *text, u32 len, bool try_coalesce)
{
    if (!buf || _undo_in_progress)
    {
        return;
    }
    undo_entry_t ue;
    memset(&ue, 0, sizeof(ue));
    ue.type = type;
    ue.row = row;
    ue.col = col;
    ue.cursor_row = cur_row;
    ue.cursor_col = cur_col;
    ue.text_len = len;
    if (len > 0 && text)
    {
        if (len <= UNDO_TEXT_INLINE)
        {
            memcpy(ue.text_inline, text, len);
        }
        else
        {
            ue.text_heap = (char *)malloc(len);
            if (!ue.text_heap)
            {
                return;
            }
            memcpy(ue.text_heap, text, len);
        }
    }
    if (!try_coalesce || !undo_try_coalesce(&buf->undo, &ue))
    {
        undo_push(&buf->undo, &ue);
    }
}

static void _undo_record(doc_buffer_t *buf, undo_action_type_t type,
                         u32 row, u32 col, u32 cur_row, u32 cur_col,
                         const char *text, u32 len)
{
    _undo_record_ex(buf, type, row, col, cur_row, cur_col, text, len, false);
}

static void _undo_insert_raw(doc_buffer_t *buf, u32 row, u32 col,
                             const char *text, u32 len)
{
    buf->cursor_row = row;
    buf->cursor_col = col;
    for (u32 i = 0; i < len; i++)
    {
        if (text[i] == '\n')
        {
            doc_split_line(buf);
        }
        else
        {
            doc_insert_char(buf, text[i], COLOR_INPUT);
        }
    }
}

static void _undo_delete_raw(doc_buffer_t *buf, u32 row, u32 col, u32 len)
{
    buf->cursor_row = row;
    buf->cursor_col = col;
    for (u32 i = 0; i < len; i++)
    {
        doc_delete(buf);
    }
}

static void _undo_apply(doc_buffer_t *buf, undo_entry_t *e, bool is_undo)
{
    if (!e)
    {
        return;
    }
    _undo_in_progress = 1;

    bool is_ins = (e->type == UNDO_INSERT_CHAR || e->type == UNDO_INSERT_TEXT);
    bool is_del = (e->type == UNDO_DELETE_CHAR || e->type == UNDO_DELETE_TEXT);

    if ((is_del && is_undo) || (is_ins && !is_undo))
    {
        _undo_insert_raw(buf, e->row, e->col, undo_entry_text(e), e->text_len);
    }
    else if ((is_ins && is_undo) || (is_del && !is_undo))
    {
        _undo_delete_raw(buf, e->row, e->col, e->text_len);
    }
    else if ((e->type == UNDO_SPLIT_LINE && is_undo)
             || (e->type == UNDO_JOIN_LINE && !is_undo))
    {
        buf->cursor_row = e->row + 1;
        buf->cursor_col = 0;
        doc_backspace(buf);
    }
    else if ((e->type == UNDO_JOIN_LINE && is_undo)
             || (e->type == UNDO_SPLIT_LINE && !is_undo))
    {
        buf->cursor_row = e->row;
        buf->cursor_col = e->col;
        doc_split_line(buf);
    }

    if (is_undo)
    {
        buf->cursor_row = e->cursor_row;
        buf->cursor_col = e->cursor_col;
    }
    buf->modified = 1;
    _undo_in_progress = 0;
}

static void _delete_sel_with_undo(paradise_state_t *state, doc_buffer_t *buf)
{
    if (!buf || !buf->sel_active)
    {
        return;
    }
    u32 s_sr = 0;
    u32 s_sc = 0;
    u32 s_er = 0;
    u32 s_ec = 0;
    doc_sel_get_range(buf, &s_sr, &s_sc, &s_er, &s_ec);
    if (!_undo_in_progress)
    {
        u32 slen = 0;
        char *stxt = doc_sel_to_text(buf, &slen);
        if (stxt && slen > 0)
        {
            _undo_record(buf, UNDO_DELETE_TEXT, s_sr, s_sc,
                         buf->cursor_row, buf->cursor_col, stxt, slen);
        }
        if (stxt)
        {
            free(stxt);
        }
    }
    doc_sel_delete(buf);
    if (s_er > s_sr)
    {
        _bp_adjust_lines_span(state, buf, s_sr + 1, s_er - s_sr);
    }
}

static void _edit_cut(paradise_state_t *s, doc_buffer_t *buf)
{
    if (!buf || !buf->sel_active)
    {
        return;
    }
    _clipboard_copy(buf);
    _delete_sel_with_undo(s, buf);
    _doc_refresh_assets_buf(buf, s ? s->asset_region_raw_open : false);
    _update_title(s, buf);
}

static void _edit_paste(paradise_state_t *s, doc_buffer_t *buf)
{
    if (!buf)
    {
        return;
    }
    if (buf->sel_active)
    {
        _delete_sel_with_undo(s, buf);
    }
    if (g_clipboard_buf && g_clipboard_len > 0)
    {
        if (buf->cursor_col > 0
            && doc_str_contains_lit(g_clipboard_buf, g_clipboard_len, "// @para:"))
        {
            doc_split_line(buf);
        }
        u32 paste_row = buf->cursor_row;
        _undo_record(buf, UNDO_INSERT_TEXT, buf->cursor_row, buf->cursor_col,
                     buf->cursor_row, buf->cursor_col, g_clipboard_buf, g_clipboard_len);
        u32 nl_count = 0;
        for (u32 i = 0; i < g_clipboard_len; i++)
        {
            if (g_clipboard_buf[i] == '\n')
            {
                nl_count++;
            }
        }
        _clipboard_paste(buf);
        if (nl_count > 0)
        {
            _bp_shift_buf(s, buf, paste_row + 1, (i32)nl_count);
        }
    }
    _doc_refresh_assets_buf(buf, s ? s->asset_region_raw_open : false);
    _update_title(s, buf);
}

/* ==================================================================== */
/*  Find/Replace (T-008..T-011)                                         */
/* ==================================================================== */

static void _find_open(paradise_state_t *s)
{
    s->find_active = 1;
    memset(s->find_text, 0, FIND_MAX_LEN);
    s->find_text_len = 0;
    s->find_cursor = 0;
    s->find_focus = 0;
}

static void _find_close(paradise_state_t *s)
{
    s->find_active = 0;
}

static i32 _str_find_ci(const char *hay, u32 hay_len,
                         const char *needle, u32 needle_len, u32 start)
{
    if (needle_len == 0 || hay_len == 0 || start + needle_len > hay_len)
    {
        return -1;
    }
    for (u32 i = start; i + needle_len <= hay_len; i++)
    {
        u32 j;
        for (j = 0; j < needle_len; j++)
        {
            char a = hay[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z')
            {
                a = a + 32;
            }
            if (b >= 'A' && b <= 'Z')
            {
                b = b + 32;
            }
            if (a != b)
            {
                break;
            }
        }
        if (j == needle_len)
        {
            return (i32)i;
        }
    }
    return -1;
}

static void _find_next(paradise_state_t *s, doc_buffer_t *buf, i32 direction)
{
    if (s->find_text_len == 0)
    {
        return;
    }
    u32 total_lines = buf->line_count;
    if (total_lines == 0)
    {
        return;
    }

    if (direction == +1)
    {
        u32 start_row = buf->cursor_row;
        u32 start_col = buf->cursor_col + 1;

        for (u32 i = 0; i < total_lines; i++)
        {
            u32 row = (start_row + i) % total_lines;
            u32 col_start = (i == 0) ? start_col : 0;
            ed_line_t *ln = buf->lines[row];

            i32 pos = _str_find_ci(ln->text, ln->len,
                                   s->find_text, s->find_text_len, col_start);
            if (pos >= 0)
            {
                _doc_unfold_at(s, buf, row);
                buf->cursor_row = row;
                buf->cursor_col = (u32)pos;
                s->find_match_row = row;
                s->find_match_col = (u32)pos;
                return;
            }
        }
    }
    else
    {
        u32 start_row = buf->cursor_row;
        i32 start_col = (i32)buf->cursor_col - 1;

        for (u32 i = 0; i < total_lines; i++)
        {
            u32 row = (start_row + total_lines - i) % total_lines;
            ed_line_t *ln = buf->lines[row];
            i32 max_col = (i == 0) ? start_col : (i32)ln->len;

            i32 last_match = -1;
            u32 search_pos = 0;
            while (search_pos + s->find_text_len <= ln->len)
            {
                i32 pos = _str_find_ci(ln->text, ln->len,
                                       s->find_text, s->find_text_len,
                                       search_pos);
                if (pos < 0)
                {
                    break;
                }
                if (pos <= max_col)
                {
                    last_match = pos;
                }
                search_pos = (u32)pos + 1;
            }

            if (last_match >= 0)
            {
                _doc_unfold_at(s, buf, row);
                buf->cursor_row = row;
                buf->cursor_col = (u32)last_match;
                s->find_match_row = row;
                s->find_match_col = (u32)last_match;
                return;
            }
        }
    }
}

static void _find_replace_one(paradise_state_t *s, doc_buffer_t *buf)
{
    if (s->find_text_len == 0)
    {
        return;
    }

    ed_line_t *ln = buf->lines[buf->cursor_row];
    i32 check = _str_find_ci(ln->text, ln->len,
                             s->find_text, s->find_text_len, buf->cursor_col);
    if (check < 0 || (u32)check != buf->cursor_col)
    {
        _find_next(s, buf, +1);
        return;
    }

    _undo_record(buf, UNDO_DELETE_TEXT, buf->cursor_row, buf->cursor_col,
                 buf->cursor_row, buf->cursor_col,
                 ln->text + buf->cursor_col, s->find_text_len);

    for (u32 i = 0; i < s->find_text_len; i++)
    {
        doc_delete(buf);
    }

    if (s->replace_text_len > 0)
    {
        _undo_record(buf, UNDO_INSERT_TEXT, buf->cursor_row, buf->cursor_col,
                     buf->cursor_row, buf->cursor_col,
                     s->replace_text, s->replace_text_len);
    }

    for (u32 i = 0; i < s->replace_text_len; i++)
    {
        if (s->replace_text[i] == '\n')
        {
            doc_split_line(buf);
        }
        else
        {
            doc_insert_char(buf, s->replace_text[i], COLOR_INPUT);
        }
    }

    buf->modified = 1;
    _update_title(s, buf);
    _find_next(s, buf, +1);
}

static void _find_bar_key(paradise_state_t *s, doc_buffer_t *buf,
                          u8 sc, u8 mods, char ch)
{
    char *field;
    u32 *field_len;
    u32 *field_cursor;
    (void)mods;

    if (s->find_focus == 0)
    {
        field = s->find_text;
        field_len = &s->find_text_len;
        field_cursor = &s->find_cursor;
    }
    else
    {
        field = s->replace_text;
        field_len = &s->replace_text_len;
        field_cursor = &s->replace_cursor;
    }

    if (sc == SC_BACKSPACE)
    {
        if (*field_cursor > 0)
        {
            u32 pos = *field_cursor - 1;
            u32 tail = *field_len - *field_cursor;
            if (tail > 0)
            {
                memmove(&field[pos], &field[*field_cursor], tail);
            }
            (*field_len)--;
            field[*field_len] = '\0';
            (*field_cursor)--;
        }
        return;
    }

    if (sc == SC_LEFT_ARROW)
    {
        if (*field_cursor > 0)
        {
            (*field_cursor)--;
        }
        return;
    }

    if (sc == SC_RIGHT_ARROW)
    {
        if (*field_cursor < *field_len)
        {
            (*field_cursor)++;
        }
        return;
    }

    if (sc == SC_TAB)
    {
        if (s->find_active == 2)
        {
            s->find_focus = s->find_focus ? 0 : 1;
        }
        return;
    }

    if (sc == SC_ENTER)
    {
        if (s->find_focus == 0)
        {
            _find_next(s, buf, +1);
        }
        else
        {
            _find_replace_one(s, buf);
        }
        return;
    }

    /* printable character */
    if (ch >= 0x20 && ch <= 0x7E && *field_len < FIND_MAX_LEN - 1)
    {
        u32 pos = *field_cursor;
        u32 tail = *field_len - pos;
        if (tail > 0)
        {
            memmove(&field[pos + 1], &field[pos], tail);
        }
        field[pos] = ch;
        (*field_len)++;
        field[*field_len] = '\0';
        (*field_cursor)++;
    }
}

static void _find_bar_render_row(canvas_t *cvs, u32 row_y, u32 width,
                                 const char *label, const char *text, u32 len,
                                 u32 cursor, bool focused)
{
    color_t bar_bg = 0xFF3C3C3C;
    color_t text_fg = COL_WHITE;
    color_t label_fg = 0xFFCCCCCC;

    for (u32 c = 0; c < width; c++)
    {
        canvas_glyph(cvs, c, row_y, ' ', text_fg, bar_bg);
    }

    u32 col = 1;
    while (*label && col < width)
    {
        canvas_glyph(cvs, col++, row_y, (u8)*label++, label_fg, bar_bg);
    }
    u32 field_start = col;

    for (u32 i = 0; i < len && col < width; i++)
    {
        canvas_glyph(cvs, col++, row_y, (u8)text[i], text_fg, bar_bg);
    }

    if (focused)
    {
        u32 cur_col = field_start + cursor;
        if (cur_col < width)
        {
            u8 ch = (cursor < len) ? (u8)text[cursor] : ' ';
            canvas_glyph(cvs, cur_col, row_y, ch, bar_bg, text_fg);
        }
    }
}

static void _find_bar_render(paradise_state_t *s, canvas_t *cvs,
                             u32 bar_y, u32 width)
{
    _find_bar_render_row(cvs, bar_y, width, "Find: ",
                         s->find_text, s->find_text_len, s->find_cursor,
                         s->find_focus == 0);
    if (s->find_active == 2)
    {
        _find_bar_render_row(cvs, bar_y + 1, width, "Repl: ",
                             s->replace_text, s->replace_text_len,
                             s->replace_cursor, s->find_focus == 1);
    }
}

/* ==================================================================== */
/*  Editor rendering (W-018)                                            */
/* ==================================================================== */

/* helper: render a right-aligned decimal line number (with optional prefix) in the 6-col gutter */
static void _gutter_draw_num(canvas_t *canvas, u32 row, char prefix, u32 num,
                             color_t fg, color_t bg)
{
    char buf[16];
    if (prefix)
    {
        snprintf(buf, sizeof(buf), "%c%4u ", prefix, num);
    }
    else
    {
        snprintf(buf, sizeof(buf), "%5u ", num);
    }
    for (u32 c = 0; c < GUTTER_COLS && buf[c]; c++)
    {
        canvas_glyph(canvas, c, row, (u8)buf[c], fg, bg);
    }
}

static u32 _dbg_panel_height(canvas_t *cvs)
{
    u32 total = cvs->h / FONT_CELL_H;
    u32 panel = total / 4;
    if (panel < 4)
    {
        panel = 4;
    }
    return panel;
}

static u32 _output_panel_height(paradise_state_t *state, canvas_t *cvs)
{
    if (!state || !state->output_panel_open || !cvs)
    {
        return 0;
    }
    u32 total = cvs->h / FONT_CELL_H;
    u32 h = total / 5;
    if (h < 5)
    {
        h = 5;
    }
    if (h > 10)
    {
        h = 10;
    }
    return h;
}

static u32 _calc_vis_rows(paradise_state_t *state, canvas_t *cvs)
{
    if (!cvs)
    {
        return 1;
    }
    u32 total_rows = (u32)(cvs->h / FONT_CELL_H);
    bool show_dbg = (state && state->debug_stopped_line > 0
                     && _tab_is_debug_active(state, state->active_buf));
    u32 bottom_reserved = show_dbg ? _dbg_panel_height(cvs) : 1;
    u32 vis_rows = (total_rows > bottom_reserved)
                 ? (total_rows - bottom_reserved) : 1;

    if (state && state->output_panel_open)
    {
        u32 oh = _output_panel_height(state, cvs);
        if (vis_rows > oh)
        {
            vis_rows -= oh;
        }
        else
        {
            vis_rows = 1;
        }
    }

    u32 find_bar_rows = 0;
    if (state && state->find_active == 1)
    {
        find_bar_rows = 1;
    }
    else if (state && state->find_active == 2)
    {
        find_bar_rows = 2;
    }
    if (vis_rows > find_bar_rows)
    {
        vis_rows -= find_bar_rows;
    }
    else
    {
        vis_rows = 1;
    }

    if (state && state->menu_bar.menu_count > 0 && vis_rows > 1)
    {
        vis_rows--;
    }
    return vis_rows;
}

static void _viewport_row_to_doc(paradise_state_t *state, doc_buffer_t *buf,
                                 canvas_t *cvs, u32 grid_row,
                                 u32 *out_doc_row, i32 *out_subrow)
{
    u32 text_start_row = (state && state->menu_bar.menu_count > 0) ? 1 : 0;
    u32 vis_rows = _calc_vis_rows(state, cvs);
    u32 rel = 0;
    if (grid_row >= text_start_row)
    {
        rel = grid_row - text_start_row;
        if (vis_rows > 0 && rel >= vis_rows)
        {
            rel = vis_rows - 1;
        }
    }
    _vrow_to_doc_hit(buf, buf->scroll_top + rel, out_doc_row, out_subrow);
}

static void _update_title(paradise_state_t *state, doc_buffer_t *buf)
{
    char title[280];
    snprintf(title, sizeof(title), "%s%s", buf->modified ? "* " : "", buf->filename);
    win_set_title(state->editor_window, title);
}

/* ==================================================================== */
/*  Autocomplete popup                                                  */
/* ==================================================================== */

static void _ac_apply_completion(paradise_state_t *s, doc_buffer_t *buf,
                                 u32 row, u32 start, u32 old_end, const char *name)
{
    ed_line_t *ln = buf->lines[row];
    u32 nlen = (u32)strlen(name);
    if (old_end > ln->len)
    {
        old_end = ln->len;
    }
    u32 old_len = (old_end > start) ? (old_end - start) : 0;
    u8 was_modified = buf->modified;

    if (nlen >= old_len && old_len > 0
        && memcmp(&ln->text[start], name, old_len) == 0)
    {
        u32 add_len = nlen - old_len;
        if (add_len > 0)
        {
            _undo_record(buf, UNDO_INSERT_TEXT, row, old_end,
                         row, old_end, name + old_len, add_len);
        }
    }
    else
    {
        if (old_len > 0)
        {
            _undo_record(buf, UNDO_DELETE_TEXT, row, start,
                         row, old_end, &ln->text[start], old_len);
        }
        if (nlen > 0)
        {
            _undo_record(buf, UNDO_INSERT_TEXT, row, start,
                         row, old_end, name, nlen);
        }
    }

    u32 tail = ln->len - old_end;
    ed_line_ensure_cap(ln, start + nlen + tail + 1);
    memmove(&ln->text[start + nlen], &ln->text[old_end], tail);
    memcpy(&ln->text[start], name, nlen);
    ln->len = start + nlen + tail;
    buf->cursor_row = row;
    buf->cursor_col = start + nlen;
    buf->modified = 1;
    if (!was_modified)
    {
        _update_title(s, buf);
    }
}

static void _ac_trigger(paradise_state_t *s)
{
    doc_buffer_t *buf = s->active_buf;
    if (!buf)
    {
        return;
    }

    ed_line_t *ln = buf->lines[buf->cursor_row];
    u32 end = buf->cursor_col;
    if (end > ln->len)
    {
        end = ln->len;
    }

    u32 start = end;
    while (start > 0 && _is_ident_char(ln->text[start - 1]))
    {
        start--;
    }
    if (start == end)
    {
        return;
    }

    char prefix[64];
    u32 plen = end - start;
    if (plen >= sizeof(prefix))
    {
        plen = sizeof(prefix) - 1;
    }
    memcpy(prefix, &ln->text[start], plen);
    prefix[plen] = '\0';

    hash_entry_t *matches[32];
    int n = hash_prefix_match(task_current()->ht, prefix, matches, 32);
    if (n == 0)
    {
        return;
    }

    if (n == 1)
    {
        /* single match -- complete inline */
        _ac_apply_completion(s, buf, buf->cursor_row, start, end, matches[0]->str);
        return;
    }

    /* multiple matches -- activate popup */
    s->ac_active = 1;
    s->ac_count  = (u8)n;
    s->ac_selected = 0;
    s->ac_col    = start;
    s->ac_row    = buf->cursor_row;
    s->ac_plen   = (u8)plen;
    for (int i = 0; i < n; i++)
    {
        s->ac_matches[i] = matches[i];
    }
}

static void _ac_insert(paradise_state_t *s)
{
    if (!s->ac_active || s->ac_selected >= s->ac_count)
    {
        return;
    }

    doc_buffer_t *buf = s->active_buf;
    if (!buf)
    {
        return;
    }

    const char *name = s->ac_matches[s->ac_selected]->str;
    u32 old_end = s->ac_col + s->ac_plen;
    _ac_apply_completion(s, buf, s->ac_row, s->ac_col, old_end, name);
    s->ac_active = 0;
}

static void _ac_render_popup(paradise_state_t *s, doc_buffer_t *buf, canvas_t *cvs)
{
    if (!s->ac_active || s->ac_count == 0)
    {
        return;
    }

    /* compute popup position in pixels relative to canvas */
    u32 menu_rows = (s->menu_bar.menu_count > 0) ? 1 : 0;
    u32 vis_rows = _calc_vis_rows(s, cvs);
    u32 ac_vrow = _doc_row_to_vrow(buf, s->ac_row);
    if (ac_vrow < buf->scroll_top || ac_vrow >= buf->scroll_top + vis_rows)
    {
        return;
    }
    u32 gutter_px = GUTTER_COLS * FONT_CELL_W;
    u32 cursor_screen_row = (ac_vrow - buf->scroll_top) + menu_rows;
    u32 popup_x = gutter_px + s->ac_col * FONT_CELL_W;
    u32 popup_y = (cursor_screen_row + 1) * FONT_CELL_H;

    /* determine popup dimensions */
    u32 max_show = s->ac_count;
    if (max_show > 10)
    {
        max_show = 10;
    }
    u32 avail_rows = cvs->h / UI_ROW_H;
    if (avail_rows < 1)
    {
        avail_rows = 1;
    }
    if (max_show > avail_rows)
    {
        max_show = avail_rows;
    }
    u32 ac_start = 0;
    if ((u32)s->ac_selected >= max_show)
    {
        ac_start = (u32)s->ac_selected - max_show + 1;
    }
    if (ac_start + max_show > s->ac_count)
    {
        ac_start = (s->ac_count > max_show) ? (s->ac_count - max_show) : 0;
    }
    u32 max_name_len = 0;
    for (u32 i = 0; i < max_show; i++)
    {
        u32 nlen = (u32)strlen(s->ac_matches[ac_start + i]->str);
        if (nlen > max_name_len)
        {
            max_name_len = nlen;
        }
    }
    u32 popup_w = (max_name_len + 2) * UI_GLYPH_W;
    if (popup_w > cvs->w)
    {
        popup_w = cvs->w;
    }
    u32 popup_h = max_show * UI_ROW_H;

    /* clamp to canvas bounds */
    if (popup_x + popup_w > cvs->w)
    {
        popup_x = cvs->w > popup_w ? cvs->w - popup_w : 0;
    }
    if (popup_y + popup_h > cvs->h)
    {
        /* show above cursor instead */
        if (cursor_screen_row * FONT_CELL_H >= popup_h)
        {
            popup_y = cursor_screen_row * FONT_CELL_H - popup_h;
        }
        else
        {
            popup_y = (cvs->h > popup_h) ? (cvs->h - popup_h) : 0;
        }
    }

    /* draw background */
    color_t bg_norm = 0xFF2D2D2D;
    color_t bg_sel  = 0xFF264F78;
    color_t fg_norm = 0xFFCCCCCC;
    color_t fg_sel  = 0xFFFFFFFF;

    for (u32 i = 0; i < max_show; i++)
    {
        u32 idx = ac_start + i;
        u32 ry = popup_y + i * UI_ROW_H;
        color_t bg = (idx == (u32)s->ac_selected) ? bg_sel : bg_norm;
        color_t fg = (idx == (u32)s->ac_selected) ? fg_sel : fg_norm;

        /* fill row background */
        for (u32 py = ry; py < ry + UI_ROW_H && py < cvs->h; py++)
        {
            canvas_hline(cvs, popup_x, py, popup_w, bg);
        }

        /* draw name */
        canvas_text_px(cvs, popup_x + UI_GLYPH_W, ry + UI_PAD / 2,
                   s->ac_matches[idx]->str, fg, bg);
    }

    /* border */
    canvas_rect(cvs, popup_x, popup_y, popup_w, popup_h, 0xFF555555);
    canvas_present(cvs);
}

/* ==================================================================== */
/*  Go-to-definition (F12)                                              */
/* ==================================================================== */

static hash_table_t *_active_symbol_ht(paradise_state_t *s)
{
    if (s && s->debug_buf && s->active_buf != s->debug_buf)
    {
        return task_current()->ht;
    }
    task_t *child = task_find_child(task_current(), "F5-child");
    if (child && child->ht)
    {
        return child->ht;
    }
    if (s && s->debug_session && s->debug_session->target_task_id != 0)
    {
        task_t *target = task_find(s->debug_session->target_task_id);
        if (target && target->ht)
        {
            return target->ht;
        }
    }
    return task_current()->ht;
}

static void _extract_word_at_cursor(doc_buffer_t *buf, char *out, u32 cap)
{
    if (!out || cap == 0)
    {
        return;
    }
    out[0] = '\0';
    if (!buf || buf->line_count == 0 || buf->cursor_row >= buf->line_count)
    {
        return;
    }
    ed_line_t *ln = buf->lines[buf->cursor_row];
    if (!ln || ln->len == 0)
    {
        return;
    }
    u32 pos = buf->cursor_col;
    if (pos > ln->len)
    {
        pos = ln->len;
    }
    u32 start = pos;
    u32 end = pos;
    while (start > 0 && _is_ident_char(ln->text[start - 1]))
    {
        start--;
    }
    while (end < ln->len && _is_ident_char(ln->text[end]))
    {
        end++;
    }
    if (start == end)
    {
        return;
    }
    /* extend backwards across :: namespace separator */
    u32 ns_start = start;
    if (ns_start >= 2 && ln->text[ns_start - 1] == ':' && ln->text[ns_start - 2] == ':')
    {
        u32 ns = ns_start - 2;
        while (ns > 0 && _is_ident_char(ln->text[ns - 1]))
        {
            ns--;
        }
        if (ns < ns_start - 2)
        {
            ns_start = ns;
        }
    }
    u32 wlen = end - ns_start;
    if (wlen >= cap)
    {
        wlen = cap - 1;
    }
    memcpy(out, ln->text + ns_start, wlen);
    out[wlen] = '\0';
}

/* ==================================================================== */
/*  Multi-tab document management (M1-M5)                               */
/* ==================================================================== */

static bool _tab_child_alive(paradise_state_t *s)
{
    /* F4 and the startup phase of F5 have no debugger target yet. */
    if (s && s->debug_buf && task_find_child(task_current(), "F5-child"))
    {
        return true;
    }
    return s && s->debug_session && s->debug_session->target_task_id != 0
        && task_find(s->debug_session->target_task_id) != (0);
}

static bool _tab_is_debug_active(paradise_state_t *s, doc_buffer_t *buf)
{
    if (!s || !buf)
    {
        return false;
    }
    if (s->debug_buf)
    {
        return s->debug_buf == buf;
    }
    return s->tab_count <= 1 || buf == s->active_buf;
}

static para_tab_t *_tab_find_for_buf(paradise_state_t *s, doc_buffer_t *buf)
{
    if (!s || !buf)
    {
        return (0);
    }
    for (u8 i = 0; i < s->tab_count; i++)
    {
        if (s->tabs[i].buf == buf)
        {
            return &s->tabs[i];
        }
    }
    return (0);
}

/* True iff `buf`'s authoritative breakpoints currently live in `s->debug_session`. */
static bool _bp_uses_ds(paradise_state_t *s, doc_buffer_t *buf)
{
    if (!s || !buf || !s->debug_session)
    {
        return false;
    }
    return s->debug_buf ? (s->debug_buf == buf) : (buf == s->active_buf);
}

static i32 _tab_bp_find_idx(const para_tab_t *tab, u32 line_1)
{
    if (!tab)
    {
        return -1;
    }
    for (u32 i = 0; i < tab->bp_count; i++)
    {
        if (tab->bp_lines[i] == line_1)
        {
            return (i32)i;
        }
    }
    return -1;
}

static void _tab_bp_remove_at(para_tab_t *tab, u32 idx)
{
    if (!tab || idx >= tab->bp_count)
    {
        return;
    }
    for (u32 j = idx; j + 1 < tab->bp_count; j++)
    {
        tab->bp_lines[j] = tab->bp_lines[j + 1];
        tab->bp_enabled[j] = tab->bp_enabled[j + 1];
    }
    tab->bp_count--;
}

static void _tab_save_bps_from_ds(para_tab_t *tab, debug_session_t *ds)
{
    if (!tab || !ds)
    {
        return;
    }
    u32 n = ds->bp_count < DBG_MAX_BREAKPOINTS ? ds->bp_count : DBG_MAX_BREAKPOINTS;
    tab->bp_count = n;
    for (u32 i = 0; i < n; i++)
    {
        tab->bp_lines[i] = ds->breakpoints[i].line;
        tab->bp_enabled[i] = ds->breakpoints[i].enabled;
    }
}

static void _tab_load_bps_into_ds(const para_tab_t *tab, debug_session_t *ds)
{
    if (!tab || !ds)
    {
        return;
    }
    ds->bp_count = 0;
    u32 n = tab->bp_count < DBG_MAX_BREAKPOINTS ? tab->bp_count : DBG_MAX_BREAKPOINTS;
    for (u32 i = 0; i < n; i++)
    {
        dbg_breakpoint_t *bp = &ds->breakpoints[ds->bp_count++];
        memset(bp, 0, sizeof(*bp));
        bp->line = tab->bp_lines[i];
        bp->enabled = tab->bp_enabled[i];
        bp->needs_replant = true;
    }
}

static void _tab_sync_ds_on_child_end(paradise_state_t *s)
{
    if (!s || !s->debug_session)
    {
        return;
    }
    if (s->debug_buf)
    {
        para_tab_t *dtab = _tab_find_for_buf(s, s->debug_buf);
        if (dtab)
        {
            _tab_save_bps_from_ds(dtab, s->debug_session);
        }
        if (s->active_buf != s->debug_buf && s->active_tab < s->tab_count)
        {
            _tab_load_bps_into_ds(&s->tabs[s->active_tab], s->debug_session);
        }
        s->debug_buf = (0);
    }
}

static void _tab_bp_query(paradise_state_t *s, doc_buffer_t *buf, u32 line_1,
                          bool *out_enabled, bool *out_disabled)
{
    *out_enabled = false;
    *out_disabled = false;
    if (!s || !buf)
    {
        return;
    }
    if (_bp_uses_ds(s, buf))
    {
        *out_enabled = dbg_has_breakpoint(s->debug_session, line_1);
        *out_disabled = dbg_has_breakpoint_disabled(s->debug_session, line_1);
        return;
    }
    para_tab_t *tab = _tab_find_for_buf(s, buf);
    i32 idx = _tab_bp_find_idx(tab, line_1);
    if (idx >= 0)
    {
        *out_enabled = tab->bp_enabled[idx];
        *out_disabled = !tab->bp_enabled[idx];
    }
}

static void _tab_bp_toggle(paradise_state_t *s, u32 line_1)
{
    if (!s || !s->active_buf)
    {
        return;
    }
    if (_bp_uses_ds(s, s->active_buf))
    {
        dbg_toggle_breakpoint(s->debug_session, line_1);
        return;
    }
    para_tab_t *tab = _tab_find_for_buf(s, s->active_buf);
    if (!tab)
    {
        return;
    }
    i32 idx = _tab_bp_find_idx(tab, line_1);
    if (idx >= 0)
    {
        _tab_bp_remove_at(tab, (u32)idx);
        return;
    }
    if (tab->bp_count < DBG_MAX_BREAKPOINTS)
    {
        tab->bp_lines[tab->bp_count] = line_1;
        tab->bp_enabled[tab->bp_count] = true;
        tab->bp_count++;
    }
}

static void _tab_bp_disable_toggle(paradise_state_t *s, u32 line_1)
{
    if (!s || !s->active_buf)
    {
        return;
    }
    if (_bp_uses_ds(s, s->active_buf))
    {
        dbg_disable_toggle(s->debug_session, line_1);
        return;
    }
    para_tab_t *tab = _tab_find_for_buf(s, s->active_buf);
    i32 idx = _tab_bp_find_idx(tab, line_1);
    if (idx >= 0)
    {
        tab->bp_enabled[idx] = !tab->bp_enabled[idx];
    }
}

static bool _tab_is_blank_untitled(doc_buffer_t *b)
{
    return b && !b->filename[0] && !b->modified
        && b->line_count == 1 && b->lines[0] && b->lines[0]->len == 0;
}

static void _tab_switch(paradise_state_t *s, u8 idx)
{
    if (!s || idx >= s->tab_count)
    {
        return;
    }
    bool swap_ds = (!s->debug_buf && s->debug_session != (0));
    if (s->active_tab < s->tab_count)
    {
        s->tabs[s->active_tab].asset_region_raw_open = s->asset_region_raw_open;
        if (swap_ds)
        {
            _tab_save_bps_from_ds(&s->tabs[s->active_tab], s->debug_session);
        }
    }
    s->active_tab = idx;
    s->active_buf = s->tabs[idx].buf;
    s->asset_region_raw_open = s->tabs[idx].asset_region_raw_open;
    if (swap_ds)
    {
        _tab_load_bps_into_ds(&s->tabs[idx], s->debug_session);
    }
    if (!_tab_is_debug_active(s, s->active_buf))
    {
        s->debug_panel_focus = false;
        _dbg_search_close(s);
    }
    s->ac_active = 0;
    s->mouse_dragging = 0;
    s->drawer_drag_active = false;
    _update_title(s, s->active_buf);
    s->assets_dirty = true;
    s->scroll_ensure_dirty = true;
    s->render_dirty = true;
}

/* Compare resolved files as well as path strings (relative vs absolute). */
static bool _same_document(const char *a, const char *b)
{
    if (!a || !b || !a[0] || !b[0]) { return false; }
    if (strcmp(a, b) == 0) { return true; }
    task_t *me = task_current();
    fpfs_dirent_t left, right;
    return me && fpfs_resolve_path(a, me->cwd_lba, me->cwd_secs, &left) == 0
              && fpfs_resolve_path(b, me->cwd_lba, me->cwd_secs, &right) == 0
              && left.start_lba == right.start_lba;
}

static bool _destination_busy(paradise_state_t *s, const char *path)
{
    for (u8 i = 0; i < s->tab_count; i++)
    {
        doc_buffer_t *other = s->tabs[i].buf;
        if (other && other != s->active_buf && _same_document(other->filename, path))
        {
            snprintf(s->status_msg, sizeof(s->status_msg), "Already open in tab %u", (unsigned)i + 1);
            s->render_dirty = true;
            return true;
        }
    }
    return false;
}

static int _tab_open_new(paradise_state_t *s, const char *path)
{
    if (!s)
    {
        return -1;
    }
    if (path && path[0])
    {
        for (u8 i = 0; i < s->tab_count; i++)
        {
            if (s->tabs[i].buf && _same_document(s->tabs[i].buf->filename, path))
            {
                _tab_switch(s, i);
                return (int)i;
            }
        }
    }
    if (s->tab_count >= PARA_MAX_TABS)
    {
        snprintf(s->status_msg, sizeof(s->status_msg),
                 "Max %u tabs open", (unsigned)PARA_MAX_TABS);
        return -1;
    }
    doc_buffer_t *nb = doc_buffer_create();
    if (!nb)
    {
        snprintf(s->status_msg, sizeof(s->status_msg), "Out of memory creating tab");
        s->render_dirty = true;
        return -1;
    }
    if (path && path[0] && !_editor_load(s, nb, path))
    {
        doc_buffer_destroy(nb);
        s->render_dirty = true;
        return -1;
    }
    u8 idx = s->tab_count++;
    memset(&s->tabs[idx], 0, sizeof(para_tab_t));
    s->tabs[idx].buf = nb;
    _tab_switch(s, idx);
    return (int)idx;
}

static bool _tab_close(paradise_state_t *s, u8 idx)
{
    if (!s || idx >= s->tab_count)
    {
        return false;
    }
    doc_buffer_t *tbuf = s->tabs[idx].buf;
    if (tbuf && tbuf->modified
        && !win_confirm("Unsaved Changes", "Discard unsaved changes?"))
    {
        return false;
    }
    if (tbuf && tbuf == s->debug_buf)
    {
        _para_reset_child_session(s, true);
    }
    if (s->tab_count <= 1)
    {
        if (tbuf)
        {
            ed_line_t *blank = ed_line_create(ED_LINE_INIT_CAP);
            if (!blank)
            {
                return false;
            }
            _doc_reset_empty(tbuf);
            tbuf->lines[0] = blank;
            tbuf->line_count = 1;
            tbuf->filename[0] = '\0';
            tbuf->modified = 0;
            s->asset_region_raw_open = false;
            s->tabs[0].bp_count = 0;
            if (s->debug_session && !_tab_child_alive(s))
            {
                s->debug_session->bp_count = 0;
            }
            _doc_refresh_assets_buf(tbuf, false);
            _update_title(s, tbuf);
            s->scroll_ensure_dirty = true;
            s->render_dirty = true;
        }
        return true;
    }
    doc_buffer_destroy(tbuf);
    for (u8 i = idx; i + 1 < s->tab_count; i++)
    {
        s->tabs[i] = s->tabs[i + 1];
    }
    s->tab_count--;
    memset(&s->tabs[s->tab_count], 0, sizeof(para_tab_t));
    s->tab_x0[s->tab_count] = 0;
    s->tab_x1[s->tab_count] = 0;

    bool closed_active = (s->active_tab == idx);
    u8 next = (idx < s->tab_count) ? idx : (u8)(s->tab_count - 1);
    if (s->active_tab > idx && s->active_tab > 0)
    {
        s->active_tab--;
    }
    else if (closed_active)
    {
        s->active_tab = next;
    }
    s->active_buf = s->tabs[s->active_tab].buf;
    s->asset_region_raw_open = s->tabs[s->active_tab].asset_region_raw_open;
    if (closed_active && !s->debug_buf && s->debug_session)
    {
        _tab_load_bps_into_ds(&s->tabs[s->active_tab], s->debug_session);
    }
    s->ac_active = 0;
    s->mouse_dragging = 0;
    s->drawer_drag_active = false;
    _update_title(s, s->active_buf);
    s->assets_dirty = true;
    s->scroll_ensure_dirty = true;
    s->render_dirty = true;
    return true;
}

static bool _para_open_file_at(paradise_state_t *s, const char *path,
                               u32 target_line, u32 vis_rows)
{
    if (!s || !path || !path[0])
    {
        return false;
    }
    doc_buffer_t *cur = s->active_buf;
    if (!cur || !_same_document(cur->filename, path))
    {
        int found = -1;
        for (u8 i = 0; i < s->tab_count; i++)
        {
            if (s->tabs[i].buf && _same_document(s->tabs[i].buf->filename, path))
            {
                found = (int)i;
                break;
            }
        }
        if (found >= 0)
        {
            _tab_switch(s, (u8)found);
        }
        else if (_tab_is_blank_untitled(cur))
        {
            if (!_editor_load(s, cur, path))
            {
                return false;
            }
            _prepare_document_replace(s);
            _update_title(s, cur);
            s->assets_dirty = true;
        }
        else if (_tab_open_new(s, path) < 0)
        {
            return false;
        }
    }
    doc_buffer_t *dst = s->active_buf;
    if (!dst)
    {
        return false;
    }
    doc_sel_clear(dst);
    doc_cursor_goto_line(dst, target_line > 0 ? target_line : 1, vis_rows);
    s->scroll_ensure_dirty = true;
    s->render_dirty = true;
    return true;
}

static void _goto_definition(paradise_state_t *s, doc_buffer_t *buf, u32 vis_rows)
{
    if (!buf || buf->line_count == 0)
    {
        return;
    }

    char name[128];
    _extract_word_at_cursor(buf, name, sizeof(name));
    if (!name[0])
    {
        return;
    }
    u32 nlen = (u32)strlen(name);

    /* try compiler hash table first (target child's ht, then Paradise's ht) */
    hash_table_t *ht = _active_symbol_ht(s);
    if (ht)
    {
        hash_entry_t *he = (hash_entry_t *)hash_find(name, ht,
                            HTT_FUN | HTT_GLBL_VAR | HTT_CLASS);
        bool same_src = he && (!he->src_file ||
                        (buf->filename[0]
                         ? strcmp(he->src_file, buf->filename) == 0
                         : strcmp(he->src_file, "F5") == 0));
        if (same_src && he->src_line > 0)
        {
            u32 target = he->src_line - 1;  /* src_line is 1-based, cursor_row is 0-based */
            if (target < buf->line_count)
            {
                _doc_unfold_at(s, buf, target);
                buf->cursor_row = target;
                buf->cursor_col = 0;
                doc_scroll_ensure_visible(buf, vis_rows);
                return;
            }
        }
        else if (he && he->src_file && he->src_file[0] && he->src_line > 0
                 && strcmp(he->src_file, "F5") != 0
                 && strcmp(he->src_file, "REPL") != 0
                 && strcmp(he->src_file, "chip") != 0)
        {
            fpfs_dirent_t ent;
            task_t *self = task_current();
            if (self && fpfs_resolve_path(he->src_file, self->cwd_lba, self->cwd_secs, &ent) == 0
                && _para_open_file_at(s, he->src_file, he->src_line, vis_rows))
            {
                snprintf(s->status_msg, sizeof(s->status_msg),
                         "%s -> %s:%u", name, he->src_file, he->src_line);
                return;
            }
        }
    }

    /* fallback: text scan for definition pattern -- find line where name
       appears after a type keyword and before '(' (function def) */
    for (u32 row = 0; row < buf->line_count; row++)
    {
        ed_line_t *scan = buf->lines[row];
        if (!scan || scan->len == 0)
        {
            continue;
        }

        /* search for the identifier in this line */
        for (u32 c = 0; c + nlen <= scan->len; c++)
        {
            if (memcmp(&scan->text[c], name, nlen) != 0)
            {
                continue;
            }
            /* check word boundary */
            if (c > 0 && _is_ident_char(scan->text[c - 1]))
            {
                continue;
            }
            if (c + nlen < scan->len && _is_ident_char(scan->text[c + nlen]))
            {
                continue;
            }

            /* check if this looks like a definition:
               - preceded by a type word (non-empty ident before the name)
               - followed by '(' (function def) or '=' or ';' (var def)
               - line starts with no/minimal indentation (top-level) */
            bool looks_like_def = false;

            /* check for function def: name followed by '(' */
            u32 after = c + nlen;
            while (after < scan->len && scan->text[after] == ' ')
            {
                after++;
            }
            if (after < scan->len && scan->text[after] == '(')
            {
                /* verify there's a type token before the name */
                if (c > 0)
                {
                    u32 before = c - 1;
                    while (before > 0 && scan->text[before] == ' ')
                    {
                        before--;
                    }
                    if (_is_ident_char(scan->text[before]) || scan->text[before] == '*')
                    {
                        looks_like_def = true;
                    }
                }
            }

            /* check for variable def: preceded by type, followed by ';' or '=' or ',' */
            if (!looks_like_def && c > 1)
            {
                u32 before = c - 1;
                while (before > 0 && scan->text[before] == ' ')
                {
                    before--;
                }
                if (_is_ident_char(scan->text[before]))
                {
                    if (after < scan->len &&
                        (scan->text[after] == ';' || scan->text[after] == '='
                         || scan->text[after] == ',' || scan->text[after] == '['))
                    {
                        looks_like_def = true;
                    }
                }
            }

            /* check for struct/class def: "class Name" or "struct Name" */
            if (!looks_like_def && c >= 6)
            {
                u32 kw_end = c;
                while (kw_end > 0 && scan->text[kw_end - 1] == ' ')
                {
                    kw_end--;
                }
                if (kw_end >= 6 && memcmp(&scan->text[kw_end - 6], "struct", 6) == 0)
                {
                    looks_like_def = true;
                }
                if (kw_end >= 5 && memcmp(&scan->text[kw_end - 5], "class", 5) == 0)
                {
                    looks_like_def = true;
                }
                if (kw_end >= 4 && memcmp(&scan->text[kw_end - 4], "enum", 4) == 0)
                {
                    looks_like_def = true;
                }
            }

            if (looks_like_def)
            {
                _doc_unfold_at(s, buf, row);
                buf->cursor_row = row;
                buf->cursor_col = c;
                doc_scroll_ensure_visible(buf, vis_rows);
                return;
            }
        }
    }
}

/* ==================================================================== */
/*  Menu system (T-015..T-019)                                          */
/* ==================================================================== */

static void _menu_bar_init(paradise_state_t *s)
{
    menubar_init(&s->menu_bar);
}

static void _menu_close(paradise_state_t *s)
{
    menubar_close(&s->menu_bar);
}

static void _split_browser_seed(const char *path, char *dir_out, uint32_t dir_cap,
                                char *name_out, uint32_t name_cap)
{
    const char *slash = (0);
    uint32_t dir_len;

    if (dir_out && dir_cap > 0)
    {
        dir_out[0] = '\0';
    }
    if (name_out && name_cap > 0)
    {
        name_out[0] = '\0';
    }
    if (!path || !path[0])
    {
        return;
    }

    for (const char *p = path; *p; p++)
    {
        if (*p == '/')
        {
            slash = p;
        }
    }
    if (!slash)
    {
        if (name_out && name_cap > 0)
        {
            strncpy(name_out, path, name_cap - 1);
            name_out[name_cap - 1] = '\0';
        }
        return;
    }

    dir_len = (uint32_t)(slash - path);
    if (dir_out && dir_cap > 0)
    {
        if (dir_len == 0)
        {
            dir_out[0] = '/';
            dir_out[1] = '\0';
        }
        else
        {
            if (dir_len >= dir_cap)
            {
                dir_len = dir_cap - 1;
            }
            memcpy(dir_out, path, dir_len);
            dir_out[dir_len] = '\0';
        }
    }

    if (name_out && name_cap > 0)
    {
        strncpy(name_out, slash + 1, name_cap - 1);
        name_out[name_cap - 1] = '\0';
    }
}

/* Do not hold the writer guard while waiting for a human decision. Bind
 * that decision to the mounted disk and file seen before the prompt. */
static bool _confirm_destination(const char *path, u32 *mount, u32 *lba)
{
    task_t *me = task_current();
    fpfs_dirent_t existing;
    *mount = fpfs_mount_generation();
    *lba = 0;
    if (fpfs_resolve_path(path, me->cwd_lba, me->cwd_secs, &existing) != 0) { return true; }
    *lba = existing.start_lba;
    return win_confirm("Overwrite?", "File already exists. Overwrite?");
}

static int _confirm_document_replace(doc_buffer_t *buf)
{
    return !buf || !buf->modified
        || win_confirm("Unsaved Changes", "Discard unsaved changes?");
}

static void _prepare_document_replace(paradise_state_t *s)
{
    if (!s)
    {
        return;
    }
    if (!_tab_child_alive(s) || _tab_is_debug_active(s, s->active_buf))
    {
        _para_reset_child_session(s, true);
    }
    if (s->active_tab < s->tab_count)
    {
        s->tabs[s->active_tab].bp_count = 0;
    }
    s->asset_region_raw_open = false;
}

static void _open_file_dialog(paradise_state_t *s, bool in_new_tab)
{
    doc_buffer_t *buf = s->active_buf;
    file_browser_config_t cfg;
    file_browser_result_t result;
    char dir_seed[FILE_BROWSER_PATH_MAX];
    char name_seed[FILE_BROWSER_NAME_MAX];

    if (!buf)
    {
        return;
    }

    _split_browser_seed(buf->filename, dir_seed, sizeof(dir_seed),
                        name_seed, sizeof(name_seed));

    memset(&cfg, 0, sizeof(cfg));
    cfg.title = in_new_tab ? "Open in Tab" : "Open File";
    cfg.initial_path = dir_seed;
    cfg.mode = FILE_BROWSER_MODE_OPEN;

    if (!ui_file_browser_modal(&cfg, &result) || !result.accepted)
    {
        return;
    }
    for (u8 i = 0; i < s->tab_count; i++)
    {
        if (_same_document(s->tabs[i].buf->filename, result.path))
        {
            _tab_switch(s, i);
            return;
        }
    }
    if (in_new_tab && !_tab_is_blank_untitled(buf))
    {
        _tab_open_new(s, result.path);
        return;
    }
    if (!_confirm_document_replace(buf))
    {
        return;
    }
    if (!_editor_load(s, buf, result.path))
    {
        s->render_dirty = true;
        return;
    }
    _prepare_document_replace(s);
    _update_title(s, buf);
    s->assets_dirty = true;
}

static void _open_dialog(paradise_state_t *s)
{
    _open_file_dialog(s, false);
}

static void _save_failed(paradise_state_t *s, int rc)
{
    snprintf(s->status_msg, sizeof(s->status_msg), "Save failed. Document remains open.");
    win_alert("Save Failed", rc == -2 ? "File or disk changed. Use Save As with a new name."
              : "Check the path, free space and drive. Your edits are still open.");
}

static void _save_as_dialog(paradise_state_t *s)
{
    doc_buffer_t *buf = s->active_buf;
    file_browser_config_t cfg;
    file_browser_result_t result;
    char dir_seed[FILE_BROWSER_PATH_MAX];
    char name_seed[FILE_BROWSER_NAME_MAX];
    u32 expected_mount, expected_lba;

    if (!buf)
    {
        return;
    }

    _split_browser_seed(buf->filename, dir_seed, sizeof(dir_seed),
                        name_seed, sizeof(name_seed));

    memset(&cfg, 0, sizeof(cfg));
    cfg.title = "Save As";
    cfg.initial_path = dir_seed;
    cfg.name_hint = name_seed[0] ? name_seed : (buf->filename[0] ? buf->filename : (0));
    cfg.mode = FILE_BROWSER_MODE_SAVE;

    if (!ui_file_browser_modal(&cfg, &result) || !result.accepted)
    {
        return;
    }

    if (_destination_busy(s, result.path))
    {
        return;
    }
    if (!_confirm_destination(result.path, &expected_mount, &expected_lba)) { return; }

    int rc = doc_save_fpfs(buf, result.path, expected_mount, expected_lba);
    if (rc < 0)
    {
        _save_failed(s, rc);
    }
    else
    {
        snprintf(s->status_msg, sizeof(s->status_msg), "Saved %s", buf->filename);
    }
    _update_title(s, buf);
}

static void _doc_new_blank(paradise_state_t *s)
{
    doc_buffer_t *buf = s ? s->active_buf : (0);
    ed_line_t *blank;

    if (!buf || !_confirm_document_replace(buf))
    {
        return;
    }

    blank = ed_line_create(ED_LINE_INIT_CAP);
    if (!blank)
    {
        return;
    }

    _prepare_document_replace(s);
    _doc_reset_empty(buf);
    buf->lines[0] = blank;
    buf->line_count = 1;
    buf->filename[0] = '\0';
    buf->modified = 0;
    _doc_refresh_assets_buf(buf, false);
    _update_title(s, buf);
}

static void _doc_new_from_template(paradise_state_t *s)
{
    doc_buffer_t *buf = s ? s->active_buf : (0);
    doc_buffer_t *template_buf;
    file_browser_config_t cfg;
    file_browser_result_t source;
    file_browser_result_t destination;

    if (!buf || !_confirm_document_replace(buf))
    {
        return;
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.title = "Choose Template";
    cfg.initial_path = "/";
    cfg.mode = FILE_BROWSER_MODE_OPEN;
    if (!ui_file_browser_modal(&cfg, &source) || !source.accepted)
    {
        return;
    }

    template_buf = doc_buffer_create();
    if (!template_buf)
    {
        return;
    }
    if (!_editor_load(s, template_buf, source.path))
    {
        doc_buffer_destroy(template_buf);
        dbg_printf("PARADISE: template load failed: %s\r\n", source.path);
        return;
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.title = "Create From Template";
    cfg.initial_path = "/";
    cfg.mode = FILE_BROWSER_MODE_SAVE;
    if (!ui_file_browser_modal(&cfg, &destination) || !destination.accepted)
    {
        doc_buffer_destroy(template_buf);
        return;
    }
    if (_destination_busy(s, destination.path))
    {
        doc_buffer_destroy(template_buf);
        return;
    }
    if (_same_document(source.path, destination.path))
    {
        doc_buffer_destroy(template_buf);
        win_alert("Choose a New Path",
                  "The destination must not replace the template.");
        return;
    }
    u32 expected_mount, expected_lba;
    if (!_confirm_destination(destination.path, &expected_mount, &expected_lba))
    {
        doc_buffer_destroy(template_buf);
        return;
    }
    if (doc_save_fpfs(template_buf, destination.path, expected_mount, expected_lba) != 0)
    {
        doc_buffer_destroy(template_buf);
        win_alert("Create Failed", "Could not save the new document.");
        return;
    }

    _prepare_document_replace(s);
    _doc_take_contents(buf, template_buf);
    _doc_refresh_assets_buf(buf, false);
    _update_title(s, buf);
}

static void _doc_save(paradise_state_t *s)
{
    doc_buffer_t *buf = s ? s->active_buf : (0);
    dbg_printf("PARADISE:MENU_SAVE: buf=%p filename='%s'\r\n",
              (void *)buf, (buf && buf->filename[0]) ? buf->filename : "(empty)");
    if (buf && buf->filename[0])
    {
        int rc = doc_save_fpfs(buf, buf->filename, buf->mount_id, buf->file_lba);
        if (rc < 0)
        {
            _save_failed(s, rc);
        }
        else
        {
            snprintf(s->status_msg, sizeof(s->status_msg), "Saved %s", buf->filename);
        }
        _update_title(s, buf);
    }
    else if (buf)
    {
        _save_as_dialog(s);
    }
}

/* ---- unified integer parsers ---- */

#define PARSE_INT_ALLOW_SIGN   0x01u
#define PARSE_INT_ALLOW_SPACE  0x02u
#define PARSE_INT_ALLOW_HEX    0x04u
#define PARSE_INT_FORCE_HEX    0x08u
#define PARSE_INT_FULL_MATCH   0x10u

static bool _parse_int_core(const char *s, u32 len, u32 flags, i64 *out_val)
{
    if (!s || !out_val)
    {
        return false;
    }
    u32 i = 0;
    if (flags & PARSE_INT_ALLOW_SPACE)
    {
        while (i < len && (s[i] == ' ' || s[i] == '\t'))
        {
            i++;
        }
        if (flags & PARSE_INT_FULL_MATCH)
        {
            while (len > i && (s[len - 1] == ' ' || s[len - 1] == '\t'))
            {
                len--;
            }
        }
    }
    if (i >= len)
    {
        return false;
    }
    bool neg = false;
    if (flags & PARSE_INT_ALLOW_SIGN)
    {
        if (s[i] == '-')
        {
            neg = true;
            i++;
        }
        else if (s[i] == '+')
        {
            i++;
        }
    }
    bool is_hex = (flags & PARSE_INT_FORCE_HEX) != 0;
    if (is_hex || (flags & PARSE_INT_ALLOW_HEX))
    {
        if (i + 2 <= len && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X'))
        {
            is_hex = true;
            i += 2;
        }
        else if (is_hex && i < len && s[i] == '#')
        {
            i++;
        }
    }
    u32 start = i;
    u64 acc = 0;
    while (i < len)
    {
        i32 d = is_hex ? doc_hex_nibble(s[i])
                       : ((s[i] >= '0' && s[i] <= '9') ? (s[i] - '0') : -1);
        if (d < 0)
        {
            if (flags & PARSE_INT_FULL_MATCH)
            {
                return false;
            }
            break;
        }
        acc = is_hex ? ((acc << 4) | (u64)d) : (acc * 10ULL + (u64)d);
        i++;
    }
    if (i == start)
    {
        return false;
    }
    *out_val = neg ? -(i64)acc : (i64)acc;
    return true;
}

static u32 _parse_u32_decimal(const char *text)
{
    i64 val = 0;
    if (!text || !_parse_int_core(text, (u32)strlen(text), PARSE_INT_FULL_MATCH, &val))
    {
        return 0;
    }
    return (u32)val;
}

static bool _parse_i64_tok(const char *s, u32 len, i64 *out_val)
{
    return _parse_int_core(s, len,
                           PARSE_INT_ALLOW_SIGN | PARSE_INT_ALLOW_SPACE
                           | PARSE_INT_ALLOW_HEX | PARSE_INT_FULL_MATCH,
                           out_val);
}

static i32 _parse_i32_str(const char *s, i32 fallback)
{
    i64 val = 0;
    if (!s || !_parse_int_core(s, (u32)strlen(s),
                               PARSE_INT_ALLOW_SIGN | PARSE_INT_ALLOW_SPACE, &val))
    {
        return fallback;
    }
    return (i32)val;
}

static u32 _parse_hex_u32_str(const char *s, u32 fallback)
{
    i64 val = 0;
    if (!s || !_parse_int_core(s, (u32)strlen(s),
                               PARSE_INT_ALLOW_SPACE | PARSE_INT_FORCE_HEX, &val))
    {
        return fallback;
    }
    return (u32)val;
}

/* ---- shared modal helpers (routed through ui_modal_run) ---- */

static void _gl_ok_click(ui_widget_t *w, void *ctx)
{
    (void)w;
    goto_line_ctx_t *gctx = (goto_line_ctx_t *)ctx;
    if (gctx)
    {
        gctx->ok = true;
        gctx->done = 1;
    }
}

static void _gl_cancel_click(ui_widget_t *w, void *ctx)
{
    (void)w;
    goto_line_ctx_t *gctx = (goto_line_ctx_t *)ctx;
    if (gctx)
    {
        gctx->done = 1;
    }
}

static int _modal_simple_event(const event_t *ev, void *ctx)
{
    goto_line_ctx_t *mc = (goto_line_ctx_t *)ctx;
    if (!mc)
    {
        return 0;
    }
    if (ev->type == EV_KEY_PRESS)
    {
        if (ev->key.scancode == SC_ESCAPE)
        {
            mc->done = 1;
            return 1;
        }
        if (mc->enter_ok && ev->key.scancode == SC_ENTER)
        {
            mc->ok = true;
            mc->done = 1;
            return 1;
        }
    }
    else if (ev->type == EV_MSG && ev->msg.code == MSG_WM_WINDOW_DESTROYED
             && mc->modal_id && (u32)ev->msg.arg1 == mc->modal_id)
    {
        mc->done = 1;
        return 1;
    }
    return 0;
}

static void _modal_run_simple(window_t *modal, window_t *parent, ui_panel_t *panel,
                              goto_line_ctx_t *ctx, bool enter_ok)
{
    ctx->done = 0;
    ctx->ok = false;
    ctx->enter_ok = enter_ok;
    ctx->modal_id = modal ? modal->id : 0;
    ui_modal_run(modal, parent, panel, &ctx->done, _modal_simple_event, (0), ctx);
}

static void _goto_line_dialog(paradise_state_t *s, doc_buffer_t *buf)
{
    if (!s || !buf || !s->editor_window || !s->editor_window->canvas)
    {
        return;
    }

    uint16_t margin = UI_PAD * 2;
    uint16_t gap    = UI_PAD;

    /* derive widths from content -- same pattern as win_confirm() */
    uint16_t label_w      = 12 * UI_GLYPH_W;                             /* "Line Number:" */
    uint16_t btn_ok_w     = (uint16_t)(2 * UI_GLYPH_W + 2 * UI_GLYPH_W + 2);
    uint16_t btn_cancel_w = (uint16_t)(6 * UI_GLYPH_W + 2 * UI_GLYPH_W + 2);
    uint16_t btn_h        = (uint16_t)(UI_GLYPH_H + 2 * UI_PAD + 2);
    uint16_t input_h      = btn_h;
    uint16_t btns_w       = btn_ok_w + gap + btn_cancel_w;

    uint16_t inner_w = label_w;
    if (btns_w > inner_w)
    {
        inner_w = btns_w;
    }
    uint16_t modal_w = inner_w + 2 * margin;

    uint16_t client_h = (uint16_t)(margin + UI_GLYPH_H + gap
                                   + input_h + gap + btn_h + margin);

    window_t *modal = win_create_modal(modal_w, client_h, "Go To Line");
    if (!modal)
    {
        return;
    }

    canvas_t *cvs = modal->canvas;
    if (!cvs)
    {
        win_modal_result(modal, 0);
        return;
    }

    goto_line_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    ui_panel_t panel;
    ui_widget_t lbl;
    ui_widget_t input;
    ui_widget_t btn_ok;
    ui_widget_t btn_cancel;

    ui_panel_init(&panel, cvs, 0xFF2D2D2D);

    int16_t cur_y = (int16_t)margin;

    ui_label_init(&lbl, (int16_t)margin, cur_y, "Line Number:", 0xFFCCCCCC);
    ui_panel_add(&panel, &lbl);
    cur_y += (int16_t)(UI_GLYPH_H + gap);

    uint16_t input_w = (cvs->w > 2 * margin) ? (uint16_t)(cvs->w - 2 * margin) : inner_w;
    ui_textinput_init(&input, (int16_t)margin, cur_y, input_w, 15);
    ui_panel_add(&panel, &input);

    int16_t btn_y = (int16_t)(cvs->h - margin) - (int16_t)btn_h;
    int16_t btn_cancel_x = (int16_t)(cvs->w - margin) - (int16_t)btn_cancel_w;
    int16_t btn_ok_x = btn_cancel_x - (int16_t)gap - (int16_t)btn_ok_w;

    ui_button_init(&btn_ok, btn_ok_x, btn_y, btn_ok_w, btn_h,
                   "OK", _gl_ok_click, &ctx);
    ui_panel_add(&panel, &btn_ok);

    ui_button_init(&btn_cancel, btn_cancel_x, btn_y, btn_cancel_w, btn_h,
                   "Cancel", _gl_cancel_click, &ctx);
    ui_panel_add(&panel, &btn_cancel);

    _modal_run_simple(modal, s->editor_window, &panel, &ctx, true);

    if (ctx.ok)
    {
        const char *text = ui_textinput_get_text(&input);
        u32 line_number = _parse_u32_decimal(text);
        u32 visible_rows = _calc_vis_rows(s, s->editor_window->canvas);

        if (line_number > 0)
        {
            doc_sel_clear(buf);
            doc_cursor_goto_line(buf, line_number, visible_rows);
        }
    }
}

/* ---- symbol info modal (Ctrl+H / F1 on word) ---- */

static bool _symbol_info_name(paradise_state_t *s, const char *word)
{
    if (!s || !word || !word[0] || !s->editor_window || !s->editor_window->canvas)
    {
        return false;
    }

    /* Look up in hash table (target child's ht first, then Paradise's ht) */
    hash_table_t *ht = _active_symbol_ht(s);
    if (!ht)
    {
        return false;
    }

    hash_fun_t *hf = (hash_fun_t *)hash_find(word, ht, HTT_FUN);
    hash_class_t *cls = (0);
    hash_glbl_var_t *gv = (0);

    if (!hf)
    {
        cls = (hash_class_t *)hash_find(word, ht, HTT_CLASS);
    }
    if (!hf && !cls)
    {
        gv = (hash_glbl_var_t *)hash_find(word, ht, HTT_GLBL_VAR);
    }
    if (!hf && !cls && !gv)
    {
        return false;  /* symbol not found */
    }

    hash_entry_t *he = hf ? (hash_entry_t *)hf
                     : (cls ? (hash_entry_t *)cls : (hash_entry_t *)gv);
    bool has_src = false;
    char edit_file[256];
    u32 edit_line = he ? he->src_line : 0;
    edit_file[0] = '\0';
    if (he && edit_line > 0 && he->src_file && he->src_file[0])
    {
        strncpy(edit_file, he->src_file, sizeof(edit_file) - 1);
        edit_file[sizeof(edit_file) - 1] = '\0';
        has_src = (strcmp(edit_file, "REPL") != 0 && strcmp(edit_file, "chip") != 0);
    }

    /* Build display text */
    char info[2048];
    u32 ipos = 0;

    if (hf)
    {
        char sig[512];
        sig_render(hf, sig, sizeof(sig));

        ipos += (u32)snprintf(info + ipos, sizeof(info) - ipos,
                              "%s%s\n", word, sig);

        if (hf->flags & Ff_C_IMPORT)
        {
            ipos += (u32)snprintf(info + ipos, sizeof(info) - ipos,
                                  "[C import]\n");
        }
        if (hf->exe_addr)
        {
            ipos += (u32)snprintf(info + ipos, sizeof(info) - ipos,
                                  "addr: %p\n", hf->exe_addr);
        }
        if (hf->src_file && hf->src_line > 0)
        {
            ipos += (u32)snprintf(info + ipos, sizeof(info) - ipos,
                                  "src: %s:%u\n", hf->src_file, hf->src_line);
        }
        if (hf->doc)
        {
            ipos += (u32)snprintf(info + ipos, sizeof(info) - ipos,
                                  "\n%s", hf->doc);
        }
    }
    else if (cls)
    {
        ipos += (u32)snprintf(info + ipos, sizeof(info) - ipos,
                              "struct %s  (size: %u)\n", word, (u32)cls->size);
        if (cls->src_file && cls->src_line > 0)
        {
            ipos += (u32)snprintf(info + ipos, sizeof(info) - ipos,
                                  "src: %s:%u\n", cls->src_file, cls->src_line);
        }
        if (cls->doc)
        {
            ipos += (u32)snprintf(info + ipos, sizeof(info) - ipos,
                                  "\n%s", cls->doc);
        }
    }
    else if (gv)
    {
        ipos += (u32)snprintf(info + ipos, sizeof(info) - ipos,
                              "global %s\n", word);
        if (gv->data_addr)
        {
            ipos += (u32)snprintf(info + ipos, sizeof(info) - ipos,
                                  "addr: %p\n", gv->data_addr);
        }
        if (gv->src_file && gv->src_line > 0)
        {
            ipos += (u32)snprintf(info + ipos, sizeof(info) - ipos,
                                  "src: %s:%u\n", gv->src_file, gv->src_line);
        }
        if (gv->doc)
        {
            ipos += (u32)snprintf(info + ipos, sizeof(info) - ipos,
                                  "\n%s", gv->doc);
        }
    }

    /* Create modal with textarea (and [Edit source] button when located) */
    uint16_t scr_w = wm_get_width();
    uint16_t scr_h = wm_get_height();
    uint16_t si_w = (uint16_t)(45 * UI_GLYPH_W + 2 * UI_PAD);
    uint16_t si_h = (uint16_t)(18 * UI_ROW_H + 2 * UI_PAD);
    if (scr_w > 32 && si_w > scr_w - 32)
    {
        si_w = scr_w - 32;
    }
    if (scr_h > 64 && si_h > scr_h - 64)
    {
        si_h = scr_h - 64;
    }
    window_t *modal = win_create_modal(si_w, si_h, "Symbol Info");
    if (!modal)
    {
        return true;
    }

    canvas_t *cvs = modal->canvas;
    if (!cvs)
    {
        win_modal_result(modal, 0);
        return true;
    }

    ui_panel_t panel;
    ui_widget_t textarea;
    ui_widget_t btn_edit;
    goto_line_ctx_t mc;
    memset(&mc, 0, sizeof(mc));

    uint16_t btn_h = (uint16_t)(UI_ROW_H + 6);
    uint16_t ta_h = (cvs->h > 2 * UI_PAD) ? (uint16_t)(cvs->h - 2 * UI_PAD) : 16;
    if (has_src && ta_h > btn_h + UI_PAD)
    {
        ta_h = (uint16_t)(ta_h - btn_h - UI_PAD);
    }

    ui_panel_init(&panel, cvs, 0xFF2D2D2D);
    ui_textarea_init(&textarea, UI_PAD, UI_PAD,
                     (uint16_t)(cvs->w - 2 * UI_PAD), ta_h);
    ui_textarea_set_text(&textarea, info);
    ui_panel_add(&panel, &textarea);

    if (has_src)
    {
        uint16_t btn_w = (uint16_t)(16 * UI_GLYPH_W);
        if (btn_w + 2 * UI_PAD > cvs->w)
        {
            btn_w = (uint16_t)(cvs->w - 2 * UI_PAD);
        }
        ui_button_init(&btn_edit, UI_PAD, (int16_t)(UI_PAD + ta_h + UI_PAD),
                       btn_w, btn_h, "Edit source", _gl_ok_click, &mc);
        ui_panel_add(&panel, &btn_edit);
    }

    _modal_run_simple(modal, s->editor_window, &panel, &mc, false);

    if (mc.ok && has_src)
    {
        task_t *self = task_current();
        u32 vis_rows = _calc_vis_rows(s, s->editor_window->canvas);
        if (strcmp(edit_file, "F5") == 0)
        {
            if (s->active_buf)
            {
                doc_cursor_goto_line(s->active_buf, edit_line, vis_rows);
            }
        }
        else if (self)
        {
            fpfs_dirent_t ent;
            if (fpfs_resolve_path(edit_file, self->cwd_lba, self->cwd_secs, &ent) == 0)
            {
                _para_open_file_at(s, edit_file, edit_line, vis_rows);
            }
        }
    }
    return true;
}

static void _symbol_info(paradise_state_t *s, doc_buffer_t *buf)
{
    if (!s || !buf)
    {
        return;
    }
    char word[256];
    _extract_word_at_cursor(buf, word, sizeof(word));
    if (word[0])
    {
        _symbol_info_name(s, word);
    }
}

/* ---- read-only Paradise help screen ---- */

static void _help_paradise(paradise_state_t *s)
{
    static const char help_text[] =
        "PARADISE HELP\n"
        "\n"
        "FILE\n"
        "Ctrl+N       New blank document; asks before discarding edits.\n"
        "Ctrl+Shift+N Choose a source, then name and place the copy.\n"
        "Ctrl+O       Open a document; unsaved edits need confirmation.\n"
        "Ctrl+S       Save; an unnamed document opens Save As.\n"
        "Ctrl+Shift+S Save As; choose a folder and filename.\n"
        "Ctrl+T / W   New tab / Close tab. Ctrl+PgUp/PgDn switch tabs.\n"
        "\n"
        "EDITING\n"
        "Arrows move; Home/End move to line ends. PgUp/PgDn move a page.\n"
        "Ctrl+Home/End move to the start or end of the document.\n"
        "Shift+arrows select text. Ctrl+A selects the whole document.\n"
        "Enter splits a line; Backspace/Delete remove text.\n"
        "Tab inserts spaces to the next 4-column stop.\n"
        "Ctrl+Z undo; Ctrl+Y redo; Ctrl+X/C/V cut, copy and paste.\n"
        "Ctrl+D deletes the current line.\n"
        "\n"
        "FIND AND CODE\n"
        "Ctrl+F find; Ctrl+Shift+H replace; Ctrl+G go to a line.\n"
        "Ctrl+H / F1 on word: symbol info + Edit source; F12: go to def.\n"
        "Ctrl+Space opens autocomplete. //# documents declarations.\n"
        "Clickable comment chips: [Open: path:line], [Src: sym],\n"
        "[Doc: sym], [Sig: sym], [Run: cmd], and [Msg: code,arg].\n"
        "Compile errors & crash lines in Output jump to file:line.\n"
        "\n"
        "LIVING ASSETS\n"
        "Ctrl+R inserts or edits sprite, mesh and waveform assets.\n"
        "Paradise stores their data blocks in the document.\n"
        "Use the drawer controls to edit, collapse or show raw data.\n"
        "\n"
        "RUN AND DEBUG\n"
        "F4 run without debugging. F5 start or continue debugging.\n"
        "F6 stop; F7 step into; F8 step over; F10 step out.\n"
        "F9 toggles a breakpoint.\n"
        "Ctrl+Enter hot-patches the current function.\n"
        "Ctrl+Tab switches focus to/from Watch while stopped.\n"
        "While stopped, arrows move through locals and globals.\n"
        "Enter expands or collapses values with child fields.\n"
        "\n"
        "MENUS AND FILE BROWSER\n"
        "Click File, Edit, Debug or Help to open its menu.\n"
        "F1 opens this help.\n"
        "In a file browser, double-click a folder or '..' to enter it.\n"
        "Use Up for the parent. In Open, Enter opens files or folders.\n"
        "In Save, choose a folder and filename.\n"
        "Enter a folder name and choose Create.\n"
        "Folder creation needs a writable filesystem.\n"
        "Fool browse uses this same UI.\n"
        "\n"
        "Esc closes menus, autocomplete, find and output panels first.\n"
        "Otherwise it exits Paradise; unsaved changes need confirmation.\n";
    window_t *modal;
    canvas_t *cvs;
    ui_panel_t panel;
    ui_widget_t instructions;
    ui_widget_t text;
    goto_line_ctx_t ctx;
    uint16_t margin = 3 * UI_PAD;
    uint16_t gap = 2 * UI_PAD;
    uint16_t modal_w = 72 * UI_GLYPH_W + 2 * margin;
    uint16_t modal_h = 24 * UI_ROW_H + 2 * margin;

    modal = win_create_modal(modal_w, modal_h, "Paradise Help");
    if (!modal || !modal->canvas)
    {
        if (modal)
        {
            win_modal_result(modal, 0);
        }
        return;
    }

    cvs = modal->canvas;
    ui_panel_init(&panel, cvs, 0xFF2D2D2D);
    ui_label_init(&instructions, (int16_t)margin, (int16_t)margin,
                  "Read only: Up/Down or wheel scroll; Home/End jump; Esc closes.",
                  0xFFDCDCAA);
    ui_panel_add(&panel, &instructions);

    ui_textarea_init(&text, (int16_t)margin,
                     (int16_t)(margin + UI_GLYPH_H + gap),
                     cvs->w - 2 * margin,
                     cvs->h - 2 * margin - UI_GLYPH_H - gap);
    ui_textarea_set_text(&text, help_text);
    ui_panel_add(&panel, &text);

    _modal_run_simple(modal, s ? s->editor_window : (0), &panel, &ctx, true);
}

/* ---- unified debug actions (keyboard + Debug menu) ---- */

static void _dbg_clear_ui_state(paradise_state_t *s)
{
    if (!s)
    {
        return;
    }
    s->debug_stopped_line = 0;
    s->debug_panel_focus = false;
    s->last_stopped_rbp = 0;
    s->globals_cache_valid = false;
    s->mmio_sample_count = 0;
    s->watch_lens_active = false;
    _dbg_clear_all_expanded(s);
    _dbg_search_close(s);
}

static void _dbg_action_run_no_debug(paradise_state_t *s)
{
    if (!s || !s->active_buf) { return; }
    if (_tab_child_alive(s) && s->debug_buf && s->active_buf != s->debug_buf)
    {
        snprintf(s->status_msg, sizeof(s->status_msg), "Switch to the running tab or press F6 to stop it.");
        return;
    }
    _f4_spawn(s->active_buf);
}

static void _dbg_action_start_continue(paradise_state_t *s)
{
    if (!s || !s->active_buf)
    {
        return;
    }
    debug_session_t *ds = s->debug_session;
    if (_tab_child_alive(s) && s->debug_buf && s->active_buf != s->debug_buf)
    {
        snprintf(s->status_msg, sizeof(s->status_msg), "Switch to the running tab or press F6 to stop it.");
        return;
    }
    if (ds && ds->stop_reason != DBG_STOP_NONE && ds->stop_reason != DBG_STOP_EXIT)
    {
        s->debug_stopped_line = 0;
        s->debug_panel_focus = false;
        _dbg_search_close(s);
        dbg_continue(ds);
    }
    else if (ds && ds->target_task_id != 0 && ds->stop_reason == DBG_STOP_NONE
             && task_find(ds->target_task_id) != (0))
    {
        /* child is already running freely under debugger -- no-op */
        return;
    }
    else
    {
        _f5_spawn(s->active_buf);
    }
}

static void _para_reset_child_session(paradise_state_t *s, bool clear_bps)
{
    if (!s)
    {
        return;
    }
    if (s->debug_session)
    {
        debug_session_t *ds = s->debug_session;
        dbg_session_reset_child(ds, ds->target_task_id != 0
                                && task_find(ds->target_task_id) != (0));
        if (clear_bps)
        {
            ds->bp_count = 0;
        }
        ds->stop_at_first = false;
        s->last_stop_gen = ds->stop_generation;
    }
    _dbg_clear_ui_state(s);
    _kill_child();
    _tab_sync_ds_on_child_end(s);
}

static void _dbg_action_stop(paradise_state_t *s)
{
    _para_reset_child_session(s, false);
}

typedef enum {
    DBG_STEP_ACT_INTO = 0,
    DBG_STEP_ACT_OVER,
    DBG_STEP_ACT_OUT,
} dbg_step_act_t;

static void _dbg_action_step(paradise_state_t *s, dbg_step_act_t kind)
{
    debug_session_t *ds = s ? s->debug_session : (0);
    if (!ds || ds->stop_reason == DBG_STOP_NONE || ds->stop_reason == DBG_STOP_EXIT)
    {
        return;
    }
    s->debug_stopped_line = 0;
    s->debug_panel_focus = false;
    _dbg_search_close(s);
    if (kind == DBG_STEP_ACT_INTO)
    {
        dbg_step_into(ds);
    }
    else if (kind == DBG_STEP_ACT_OVER)
    {
        dbg_step_over(ds);
    }
    else
    {
        dbg_step_out(ds);
    }
}

static void _dbg_action_toggle_bp(paradise_state_t *s)
{
    if (s && s->active_buf)
    {
        u32 bp_line = s->active_buf->cursor_row + 1;
        _tab_bp_toggle(s, bp_line);
    }
}

static char _hp_err_buf[256];
static u32  _hp_err_len = 0;

static void _hp_err_emit(char c)
{
    if (_hp_err_len + 1 < sizeof(_hp_err_buf))
    {
        _hp_err_buf[_hp_err_len++] = c;
        _hp_err_buf[_hp_err_len] = '\0';
    }
}

static void _hp_format_err(char *dst, u32 dst_cap, const char *err_buf)
{
    const char *msg = err_buf;
    if (!msg || !msg[0])
    {
        snprintf(dst, dst_cap, "Hot-patch failed: compile error");
        return;
    }

    u32 elen = (u32)strlen(msg);
    for (u32 i = 0; i + 7 <= elen; i++)
    {
        if (memcmp(msg + i, "error: ", 7) == 0)
        {
            msg = msg + i + 7;
            break;
        }
    }

    char clean[128];
    u32 ci = 0;
    while (msg[ci] && msg[ci] != '\n' && msg[ci] != '\r'
           && ci + 1 < sizeof(clean))
    {
        clean[ci] = msg[ci];
        ci++;
    }
    clean[ci] = '\0';

    if (clean[0])
    {
        snprintf(dst, dst_cap, "Hot-patch failed: %s", clean);
    }
    else
    {
        snprintf(dst, dst_cap, "Hot-patch failed: compile error");
    }
}

static bool _dbg_merge_stmt_map(debug_session_t *ds, stmt_map_t *nw)
{
    if (!ds || !nw || nw->count == 0)
    {
        return false;
    }
    if (!ds->stmt_map)
    {
        ds->stmt_map = nw;
        return true;
    }

    stmt_map_t *old = ds->stmt_map;
    u32 total = old->count + nw->count;
    if (total > old->capacity)
    {
        stmt_entry_t *merged = (stmt_entry_t *)malloc(sizeof(stmt_entry_t) * total);
        if (!merged)
        {
            return false;
        }
        if (old->entries)
        {
            memcpy(merged, old->entries, sizeof(stmt_entry_t) * old->count);
            free(old->entries);
        }
        old->entries = merged;
        old->capacity = total;
    }

    if (old->capacity >= total && old->entries && nw->entries)
    {
        memcpy(&old->entries[old->count], nw->entries,
               sizeof(stmt_entry_t) * nw->count);
        old->count = total;
        /* insertion sort by code_addr */
        for (u32 i = 1; i < old->count; i++)
        {
            stmt_entry_t tmp = old->entries[i];
            u32 j = i;
            while (j > 0 && old->entries[j - 1].code_addr > tmp.code_addr)
            {
                old->entries[j] = old->entries[j - 1];
                j--;
            }
            old->entries[j] = tmp;
        }
    }
    return false;
}

static bool _hp_is_ctrl_kw(const char *s, u32 len)
{
    if (len == 2 && memcmp(s, "if", 2) == 0)
    {
        return true;
    }
    if (len == 2 && memcmp(s, "do", 2) == 0)
    {
        return true;
    }
    if (len == 3 && memcmp(s, "for", 3) == 0)
    {
        return true;
    }
    if (len == 5 && memcmp(s, "while", 5) == 0)
    {
        return true;
    }
    if (len == 6 && memcmp(s, "switch", 6) == 0)
    {
        return true;
    }
    return false;
}

static bool _hotpatch_find_item(doc_buffer_t *buf, u32 cursor_row,
                                u32 *out_start_row, u32 *out_end_row,
                                u32 *out_end_col,
                                bool *out_in_ns, char *out_ns_name,
                                u32 ns_name_cap,
                                u32 *out_ns_open_row, u32 *out_ns_open_col)
{
    if (!buf || buf->line_count == 0 || cursor_row >= buf->line_count)
    {
        return false;
    }

    bool in_block_comment = false;
    bool in_preproc_cont = false;
    bool in_string = false;
    bool in_char = false;
    i32 brace_depth = 0;

    bool in_ns = false;
    char ns_name[NAMESPACE_MAX_LEN];
    ns_name[0] = '\0';
    u32 ns_open_row = 0;
    u32 ns_open_col = 0;

    bool pending_ns = false;
    bool pending_ns_has_name = false;
    char pending_ns_name[NAMESPACE_MAX_LEN];
    pending_ns_name[0] = '\0';

    i32 stmt_start_row = -1;
    i32 paren_depth = 0;
    bool saw_lparen = false;
    bool saw_eq_outside_paren = false;
    bool saw_ctrl_kw = false;

    i32 block_start_row = -1;
    bool block_is_func = false;

    for (u32 row = 0; row < buf->line_count; row++)
    {
        ed_line_t *ln = buf->lines[row];
        const char *text = (ln && ln->text) ? ln->text : "";
        u32 len = ln ? ln->len : 0;

        if (in_preproc_cont)
        {
            in_preproc_cont = (len > 0 && text[len - 1] == '\\');
            continue;
        }
        if (!in_block_comment && !in_string && !in_char)
        {
            u32 fc = 0;
            while (fc < len && (text[fc] == ' ' || text[fc] == '\t' || text[fc] == '\r'))
            {
                fc++;
            }
            if (fc < len && text[fc] == '#')
            {
                in_preproc_cont = (len > 0 && text[len - 1] == '\\');
                continue;
            }
        }

        u32 col = 0;
        while (col < len)
        {
            if (in_block_comment)
            {
                if (col + 1 < len && text[col] == '*' && text[col + 1] == '/')
                {
                    in_block_comment = false;
                    col += 2;
                }
                else
                {
                    col++;
                }
                continue;
            }
            if (in_string)
            {
                if (text[col] == '\\' && col + 1 < len)
                {
                    col += 2;
                }
                else if (text[col] == '"')
                {
                    in_string = false;
                    col++;
                }
                else
                {
                    col++;
                }
                continue;
            }
            if (in_char)
            {
                if (text[col] == '\\' && col + 1 < len)
                {
                    col += 2;
                }
                else if (text[col] == '\'')
                {
                    in_char = false;
                    col++;
                }
                else
                {
                    col++;
                }
                continue;
            }

            if (col + 1 < len && text[col] == '/' && text[col + 1] == '/')
            {
                break;
            }
            if (col + 1 < len && text[col] == '/' && text[col + 1] == '*')
            {
                in_block_comment = true;
                col += 2;
                continue;
            }

            char ch = text[col];
            if (ch == ' ' || ch == '\t' || ch == '\r')
            {
                col++;
                continue;
            }

            i32 decl_depth = in_ns ? 1 : 0;

            if (ch == '"')
            {
                if (brace_depth == decl_depth && stmt_start_row < 0)
                {
                    stmt_start_row = (i32)row;
                }
                in_string = true;
                col++;
                continue;
            }
            if (ch == '\'')
            {
                if (brace_depth == decl_depth && stmt_start_row < 0)
                {
                    stmt_start_row = (i32)row;
                }
                in_char = true;
                col++;
                continue;
            }

            if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_')
            {
                u32 id_start = col;
                while (col < len && _is_ident_char(text[col]))
                {
                    col++;
                }
                u32 id_len = col - id_start;
                if (brace_depth == decl_depth)
                {
                    if (brace_depth == 0 && paren_depth == 0)
                    {
                        if (stmt_start_row < 0 && id_len == 9
                            && memcmp(&text[id_start], "namespace", 9) == 0)
                        {
                            pending_ns = true;
                            pending_ns_has_name = false;
                        }
                        else if (pending_ns && !pending_ns_has_name)
                        {
                            u32 cp = id_len < (NAMESPACE_MAX_LEN - 1)
                                   ? id_len : (NAMESPACE_MAX_LEN - 1);
                            memcpy(pending_ns_name, &text[id_start], cp);
                            pending_ns_name[cp] = '\0';
                            pending_ns_has_name = true;
                        }
                        else
                        {
                            pending_ns = false;
                            pending_ns_has_name = false;
                        }
                    }
                    if (stmt_start_row < 0)
                    {
                        stmt_start_row = (i32)row;
                        saw_ctrl_kw = _hp_is_ctrl_kw(&text[id_start], id_len);
                    }
                }
                continue;
            }

            if (brace_depth == decl_depth && stmt_start_row < 0
                && ch != '{' && ch != '}' && ch != ';')
            {
                stmt_start_row = (i32)row;
            }

            if (ch == '(')
            {
                if (brace_depth == decl_depth)
                {
                    if (paren_depth == 0)
                    {
                        saw_lparen = true;
                    }
                    paren_depth++;
                }
            }
            else if (ch == ')')
            {
                if (brace_depth == decl_depth && paren_depth > 0)
                {
                    paren_depth--;
                }
            }
            else if (ch == '=')
            {
                if (brace_depth == decl_depth && paren_depth == 0)
                {
                    saw_eq_outside_paren = true;
                }
            }
            else if (ch == ';')
            {
                if (brace_depth == decl_depth && paren_depth == 0)
                {
                    stmt_start_row = -1;
                    paren_depth = 0;
                    saw_lparen = false;
                    saw_eq_outside_paren = false;
                    saw_ctrl_kw = false;
                    pending_ns = false;
                    pending_ns_has_name = false;
                }
            }
            else if (ch == '{')
            {
                if (brace_depth == 0 && pending_ns && pending_ns_has_name)
                {
                    in_ns = true;
                    strncpy(ns_name, pending_ns_name, sizeof(ns_name) - 1);
                    ns_name[sizeof(ns_name) - 1] = '\0';
                    ns_open_row = row;
                    ns_open_col = col;
                    brace_depth++;
                    stmt_start_row = -1;
                    paren_depth = 0;
                    saw_lparen = false;
                    saw_eq_outside_paren = false;
                    saw_ctrl_kw = false;
                    pending_ns = false;
                    pending_ns_has_name = false;
                }
                else
                {
                    if (brace_depth == decl_depth)
                    {
                        block_start_row = (stmt_start_row >= 0) ? stmt_start_row : (i32)row;
                        block_is_func = (stmt_start_row >= 0 && saw_lparen
                                         && !saw_eq_outside_paren && !saw_ctrl_kw);
                        pending_ns = false;
                        pending_ns_has_name = false;
                    }
                    brace_depth++;
                }
            }
            else if (ch == '}')
            {
                if (brace_depth > 0)
                {
                    brace_depth--;
                    if (in_ns && brace_depth == 0)
                    {
                        in_ns = false;
                        ns_name[0] = '\0';
                        stmt_start_row = -1;
                        paren_depth = 0;
                        saw_lparen = false;
                        saw_eq_outside_paren = false;
                        saw_ctrl_kw = false;
                    }
                    else if (brace_depth == decl_depth)
                    {
                        if (block_is_func && block_start_row >= 0
                            && cursor_row >= (u32)block_start_row
                            && cursor_row <= row)
                        {
                            *out_start_row = (u32)block_start_row;
                            *out_end_row = row;
                            *out_end_col = col;
                            *out_in_ns = in_ns;
                            if (out_ns_name && ns_name_cap > 0)
                            {
                                if (in_ns)
                                {
                                    strncpy(out_ns_name, ns_name, ns_name_cap - 1);
                                    out_ns_name[ns_name_cap - 1] = '\0';
                                }
                                else
                                {
                                    out_ns_name[0] = '\0';
                                }
                            }
                            *out_ns_open_row = ns_open_row;
                            *out_ns_open_col = ns_open_col;
                            return true;
                        }
                        block_start_row = -1;
                        block_is_func = false;
                        stmt_start_row = -1;
                        paren_depth = 0;
                        saw_lparen = false;
                        saw_eq_outside_paren = false;
                        saw_ctrl_kw = false;
                    }
                }
            }
            col++;
        }

        if (!(len > 0 && text[len - 1] == '\\'))
        {
            in_string = false;
            in_char = false;
        }
    }

    return false;
}

static char *_hotpatch_build_slice(doc_buffer_t *buf,
                                   u32 fn_start_row, u32 fn_end_row,
                                   u32 fn_end_col,
                                   bool in_ns, const char *ns_name,
                                   u32 ns_open_row, u32 ns_open_col)
{
    u32 ns_len = in_ns ? (u32)strlen(ns_name) : 0;
    u32 total = 0;
    if (in_ns)
    {
        total += 10 + ns_len + 3 + 2; /* "namespace " + name + " {\n" + "\n}" */
    }
    for (u32 r = fn_start_row; r <= fn_end_row; r++)
    {
        ed_line_t *ln = buf->lines[r];
        u32 line_len = ln ? ln->len : 0;
        u32 col0 = (in_ns && r == ns_open_row && ns_open_col + 1 <= line_len)
                 ? (ns_open_col + 1) : 0;
        u32 col1 = (r == fn_end_row && fn_end_col + 1 <= line_len)
                 ? (fn_end_col + 1) : line_len;
        if (col1 > col0)
        {
            total += col1 - col0;
        }
        if (r < fn_end_row)
        {
            total++;
        }
    }

    char *slice = (char *)malloc(total + 1);
    if (!slice)
    {
        return (0);
    }

    u32 pos = 0;
    if (in_ns)
    {
        memcpy(slice + pos, "namespace ", 10);
        pos += 10;
        memcpy(slice + pos, ns_name, ns_len);
        pos += ns_len;
        memcpy(slice + pos, " {\n", 3);
        pos += 3;
    }
    for (u32 r = fn_start_row; r <= fn_end_row; r++)
    {
        ed_line_t *ln = buf->lines[r];
        u32 line_len = ln ? ln->len : 0;
        u32 col0 = (in_ns && r == ns_open_row && ns_open_col + 1 <= line_len)
                 ? (ns_open_col + 1) : 0;
        u32 col1 = (r == fn_end_row && fn_end_col + 1 <= line_len)
                 ? (fn_end_col + 1) : line_len;
        if (col1 > col0 && ln && ln->text)
        {
            memcpy(slice + pos, ln->text + col0, col1 - col0);
            pos += col1 - col0;
        }
        if (r < fn_end_row)
        {
            slice[pos++] = '\n';
        }
    }
    if (in_ns)
    {
        memcpy(slice + pos, "\n}", 2);
        pos += 2;
    }
    slice[pos] = '\0';
    return slice;
}

static void _hotpatch_current_item(paradise_state_t *state, doc_buffer_t *buf)
{
    if (!state || !buf || buf->line_count == 0)
    {
        return;
    }

    task_t *me = task_current();
    task_t *child = me ? task_find_child(me, "F5-child") : (0);
    if (!child)
    {
        snprintf(state->status_msg, sizeof(state->status_msg),
                 "Hot-patch requires active F4/F5 child");
        return;
    }
    if (state->debug_buf && buf != state->debug_buf)
    {
        snprintf(state->status_msg, sizeof(state->status_msg),
                 "Hot-patch: switch to the tab running F4/F5 first");
        return;
    }

    debug_session_t *ds = state->debug_session;
    bool is_dbg = state->child_run_debug && ds
               && ds->target_task_id == (u32)child->id
               && g_dbg_session == ds;

    u32 fn_start_row = 0;
    u32 fn_end_row = 0;
    u32 fn_end_col = 0;
    bool in_ns = false;
    char ns_name[NAMESPACE_MAX_LEN];
    u32 ns_open_row = 0;
    u32 ns_open_col = 0;

    if (!_hotpatch_find_item(buf, buf->cursor_row,
                             &fn_start_row, &fn_end_row, &fn_end_col,
                             &in_ns, ns_name, sizeof(ns_name),
                             &ns_open_row, &ns_open_col))
    {
        snprintf(state->status_msg, sizeof(state->status_msg),
                 "Hot-patch: cursor not inside a function");
        return;
    }

    /* Allocate source slice on Paradise's heap */
    char *slice = _hotpatch_build_slice(buf, fn_start_row, fn_end_row, fn_end_col,
                                        in_ns, ns_name, ns_open_row, ns_open_col);
    if (!slice)
    {
        snprintf(state->status_msg, sizeof(state->status_msg),
                 "Hot-patch failed: out of memory");
        return;
    }

    /* Hold child and temporarily unplant active BPs */
    child->hotpatch_hold = 1;
    if (is_dbg)
    {
        for (u32 i = 0; i < ds->bp_count; i++)
        {
            if (ds->breakpoints[i].is_planted)
            {
                dbg_bp_unplant(&ds->breakpoints[i]);
            }
        }
    }

    /* Capture compiler error/output text away from raw framebuffer console */
    task_sink_t saved_out = me->sink[TASK_CHAN_OUT];
    task_sink_t saved_err = me->sink[TASK_CHAN_ERR];
    _hp_err_len = 0;
    _hp_err_buf[0] = '\0';
    me->sink[TASK_CHAN_OUT].emit = _hp_err_emit;
    me->sink[TASK_CHAN_ERR].emit = _hp_err_emit;

    /* Compile, merge stmt_map, and free compiler maps strictly on child heap */
    me->alloc_override = &child->heap;

    u32 cc_flags = CCF_LIVE | CCF_HOTPATCH | (is_dbg ? CCF_DEBUG : 0);
    const char *cfname = buf->filename[0]
                       ? buf->filename
                       : (state->child_filename[0] ? state->child_filename : "F5");
    compiler_ctx_t *cc = compiler_ctx_new_for_task(child, slice, cc_flags,
                                                   (char *)cfname);

    bool cc_alloc_ok = (cc != (0));
    bool hp_ok = false;
    bool had_compile_err = false;
    char hp_name[64];
    u64 hp_addr = 0;
    hp_name[0] = '\0';

    if (cc)
    {
        cc->line_num = in_ns ? fn_start_row : (fn_start_row + 1);
        cc->abort_on_error = true;
        exec_cmd_line(cc);

        me->sink[TASK_CHAN_OUT] = saved_out;
        me->sink[TASK_CHAN_ERR] = saved_err;

        had_compile_err = (cc->total_error_cnt > 0 || cc->error_cnt > 0);
        if (!had_compile_err && cc->hotpatched_fun)
        {
            hp_ok = true;
            if (cc->hotpatched_fun->str)
            {
                strncpy(hp_name, cc->hotpatched_fun->str, sizeof(hp_name) - 1);
                hp_name[sizeof(hp_name) - 1] = '\0';
            }
            hp_addr = (u64)cc->hotpatched_fun->exe_addr;

            if (is_dbg)
            {
                if (ds->stmt_map && ds->stmt_map->entries)
                {
                    u32 seq = cc->hotpatched_fun->seq;
                    for (u32 i = 0; i < ds->stmt_map->count; i++)
                    {
                        if (ds->stmt_map->entries[i].func_seq == seq)
                        {
                            ds->stmt_map->entries[i].retired = 1;
                        }
                    }
                }

                if (cc->stmt_map && cc->stmt_map->count > 0)
                {
                    if (_dbg_merge_stmt_map(ds, cc->stmt_map))
                    {
                        cc->stmt_map = (0);
                    }
                }

                u64 old_addr = cc->hotpatched_old_addr;
                u64 old_size = (u64)cc->hotpatched_old_size;
                if (old_addr && old_size > 0)
                {
                    for (u32 i = 0; i < ds->bp_count; i++)
                    {
                        dbg_breakpoint_t *bp = &ds->breakpoints[i];
                        if (bp->planted_addr >= old_addr
                            && bp->planted_addr < old_addr + old_size)
                        {
                            bp->planted_addr = 0;
                            bp->is_planted = false;
                            bp->needs_replant = false;
                        }
                    }
                }
            }
        }

        if (cc->stmt_map)
        {
            if (cc->stmt_map->entries)
            {
                free(cc->stmt_map->entries);
            }
            free(cc->stmt_map);
            cc->stmt_map = (0);
        }
        if (cc->probe_map)
        {
            if (cc->probe_map->probes)
            {
                free(cc->probe_map->probes);
            }
            free(cc->probe_map);
            cc->probe_map = (0);
        }
        compiler_ctx_del(cc);
    }
    else
    {
        me->sink[TASK_CHAN_OUT] = saved_out;
        me->sink[TASK_CHAN_ERR] = saved_err;
    }

    if (is_dbg)
    {
        dbg_plant_pending_bps(ds);
    }

    me->alloc_override = (0);
    child->hotpatch_hold = 0;
    free(slice);

    if (hp_ok)
    {
        snprintf(state->status_msg, sizeof(state->status_msg),
                 "Hot-patched %s @ 0x%llx",
                 hp_name[0] ? hp_name : "fn",
                 (unsigned long long)hp_addr);
    }
    else if (!cc_alloc_ok)
    {
        snprintf(state->status_msg, sizeof(state->status_msg),
                 "Hot-patch failed: out of memory");
    }
    else if (had_compile_err)
    {
        _hp_format_err(state->status_msg, sizeof(state->status_msg), _hp_err_buf);
    }
    else
    {
        snprintf(state->status_msg, sizeof(state->status_msg),
                 "Hot-patch failed: fn not found in child");
    }
}

/* ---- unified menu & command action dispatch ---- */

typedef enum {
    PARA_ACT_NONE = 0,
    PARA_ACT_NEW,
    PARA_ACT_NEW_TEMPLATE,
    PARA_ACT_OPEN,
    PARA_ACT_SAVE,
    PARA_ACT_SAVE_AS,
    PARA_ACT_NEW_TAB,
    PARA_ACT_OPEN_IN_TAB,
    PARA_ACT_CLOSE_TAB,
    PARA_ACT_UNDO,
    PARA_ACT_REDO,
    PARA_ACT_CUT,
    PARA_ACT_COPY,
    PARA_ACT_PASTE,
    PARA_ACT_FIND,
    PARA_ACT_GOTO_LINE,
    PARA_ACT_REPLACE,
    PARA_ACT_SYMBOL_INFO,
    PARA_ACT_INSERT_ASSET,
    PARA_ACT_RUN_NO_DBG,
    PARA_ACT_START_CONT,
    PARA_ACT_STOP_DBG,
    PARA_ACT_STEP_INTO,
    PARA_ACT_STEP_OVER,
    PARA_ACT_STEP_OUT,
    PARA_ACT_TOGGLE_BP,
    PARA_ACT_HOTPATCH,
    PARA_ACT_HELP,
} para_action_id_t;

static void _para_exec_action(paradise_state_t *s, para_action_id_t act)
{
    if (!s)
    {
        return;
    }
    doc_buffer_t *buf = s->active_buf;
    switch (act)
    {
        case PARA_ACT_NEW:          _doc_new_blank(s); break;
        case PARA_ACT_NEW_TEMPLATE: _doc_new_from_template(s); break;
        case PARA_ACT_OPEN:         _open_dialog(s); break;
        case PARA_ACT_SAVE:         _doc_save(s); break;
        case PARA_ACT_SAVE_AS:      _save_as_dialog(s); break;
        case PARA_ACT_NEW_TAB:      _tab_open_new(s, (0)); break;
        case PARA_ACT_OPEN_IN_TAB:  _open_file_dialog(s, true); break;
        case PARA_ACT_CLOSE_TAB:    _tab_close(s, s->active_tab); break;
        case PARA_ACT_UNDO:
        case PARA_ACT_REDO:
            if (buf)
            {
                bool is_undo = (act == PARA_ACT_UNDO);
                undo_entry_t *ue = is_undo ? undo_pop(&buf->undo)
                                           : undo_pop_redo(&buf->undo);
                if (ue)
                {
                    _undo_apply(buf, ue, is_undo);
                    _doc_refresh_assets_buf(buf, s->asset_region_raw_open);
                    _update_title(s, buf);
                }
            }
            break;
        case PARA_ACT_CUT:          if (buf) { _edit_cut(s, buf); } break;
        case PARA_ACT_COPY:         if (buf) { _clipboard_copy(buf); } break;
        case PARA_ACT_PASTE:        if (buf) { _edit_paste(s, buf); } break;
        case PARA_ACT_FIND:         _find_open(s); break;
        case PARA_ACT_GOTO_LINE:    _goto_line_dialog(s, buf); break;
        case PARA_ACT_REPLACE:      _find_open(s); s->find_active = 2; break;
        case PARA_ACT_SYMBOL_INFO:  _symbol_info(s, buf); break;
        case PARA_ACT_INSERT_ASSET: if (buf) { _ctrl_r_modal(s, buf); } break;
        case PARA_ACT_RUN_NO_DBG:   _dbg_action_run_no_debug(s); break;
        case PARA_ACT_START_CONT:   _dbg_action_start_continue(s); break;
        case PARA_ACT_STOP_DBG:     _dbg_action_stop(s); break;
        case PARA_ACT_STEP_INTO:    _dbg_action_step(s, DBG_STEP_ACT_INTO); break;
        case PARA_ACT_STEP_OVER:    _dbg_action_step(s, DBG_STEP_ACT_OVER); break;
        case PARA_ACT_STEP_OUT:     _dbg_action_step(s, DBG_STEP_ACT_OUT); break;
        case PARA_ACT_TOGGLE_BP:    _dbg_action_toggle_bp(s); break;
        case PARA_ACT_HOTPATCH:     _hotpatch_current_item(s, buf); break;
        case PARA_ACT_HELP:         _help_paradise(s); break;
        default: break;
    }
}

static void _menu_dispatch(void *ctx)
{
    paradise_state_t *s = (paradise_state_t *)task_current()->proc_data;
    _para_exec_action(s, (para_action_id_t)(uintptr_t)ctx);
}

/* ---- menu population ---- */

static void _menu_bar_populate(paradise_state_t *s)
{
    static const struct {
        const char      *label;
        const char      *shortcut;
        para_action_id_t act;
        u8               sep_after;
    } spec[] = {
        { "File",                 (0),            PARA_ACT_NONE,         0 },
        { "New",                  "Ctrl+N",       PARA_ACT_NEW,          0 },
        { "New From Template...", "Ctrl+Shift+N", PARA_ACT_NEW_TEMPLATE, 0 },
        { "Open",                 "Ctrl+O",       PARA_ACT_OPEN,         0 },
        { "Save",                 "Ctrl+S",       PARA_ACT_SAVE,         0 },
        { "Save As",              "Ctrl+Shift+S", PARA_ACT_SAVE_AS,      1 },
        { "New Tab",              "Ctrl+T",       PARA_ACT_NEW_TAB,      0 },
        { "Open in Tab",          "",             PARA_ACT_OPEN_IN_TAB,  0 },
        { "Close Tab",            "Ctrl+W",       PARA_ACT_CLOSE_TAB,    0 },

        { "Edit",                 (0),            PARA_ACT_NONE,         0 },
        { "Undo",                 "Ctrl+Z",       PARA_ACT_UNDO,         0 },
        { "Redo",                 "Ctrl+Y",       PARA_ACT_REDO,         1 },
        { "Cut",                  "Ctrl+X",       PARA_ACT_CUT,          0 },
        { "Copy",                 "Ctrl+C",       PARA_ACT_COPY,         0 },
        { "Paste",                "Ctrl+V",       PARA_ACT_PASTE,        1 },
        { "Find",                 "Ctrl+F",       PARA_ACT_FIND,         0 },
        { "Go To Line",           "Ctrl+G",       PARA_ACT_GOTO_LINE,    0 },
        { "Replace",              "Ctrl+Shift+H", PARA_ACT_REPLACE,      0 },
        { "Symbol Info",          "Ctrl+H",       PARA_ACT_SYMBOL_INFO,  0 },
        { "Insert Asset",         "Ctrl+R",       PARA_ACT_INSERT_ASSET, 0 },

        { "Debug",                (0),            PARA_ACT_NONE,         0 },
        { "Run (No Debug)",       "F4",           PARA_ACT_RUN_NO_DBG,   0 },
        { "Start / Continue",     "F5",           PARA_ACT_START_CONT,   0 },
        { "Stop",                 "F6",           PARA_ACT_STOP_DBG,     1 },
        { "Step Into",            "F7",           PARA_ACT_STEP_INTO,    0 },
        { "Step Over",            "F8",           PARA_ACT_STEP_OVER,    0 },
        { "Step Out",             "F10",          PARA_ACT_STEP_OUT,     1 },
        { "Toggle Breakpoint",    "F9",           PARA_ACT_TOGGLE_BP,    0 },
        { "Hot-Patch Function",   "Ctrl+Enter",   PARA_ACT_HOTPATCH,     0 },

        { "Help",                 (0),            PARA_ACT_NONE,         0 },
        { "Paradise Help",        "F1",           PARA_ACT_HELP,         0 },
    };

    menu_t *cur = (0);
    for (u32 i = 0; i < (u32)(sizeof(spec) / sizeof(spec[0])); i++)
    {
        if (spec[i].act == PARA_ACT_NONE)
        {
            cur = menubar_add_menu(&s->menu_bar, spec[i].label);
        }
        else if (cur)
        {
            menu_add_entry(cur, spec[i].label, spec[i].shortcut,
                           _menu_dispatch, (void *)(uintptr_t)spec[i].act);
            if (spec[i].sep_after)
            {
                menu_add_separator(cur);
            }
        }
    }

    menubar_layout(&s->menu_bar);
}

/* ==================================================================== */
/*  Phase 4.4: Living Documents, Inline Drawers & Comment Chips         */
/* ==================================================================== */

/* MOSL sprites store ARGB. Canvas color keys are unrelated to alpha. */
static const u32 _para_palette[16] = {
    0,
    0xFF000000u | COLOR_RGB(0x00, 0x00, 0x00),
    0xFF000000u | COLOR_RGB(0xFF, 0xFF, 0xFF),
    0xFF000000u | COLOR_RGB(0xDD, 0x44, 0x44),
    0xFF000000u | COLOR_RGB(0x44, 0xDD, 0x66),
    0xFF000000u | COLOR_RGB(0x33, 0x88, 0xFF),
    0xFF000000u | COLOR_RGB(0xFF, 0xDD, 0x33),
    0xFF000000u | COLOR_RGB(0xFF, 0x88, 0x22),
    0xFF000000u | COLOR_RGB(0xCC, 0x44, 0xCC),
    0xFF000000u | COLOR_RGB(0x44, 0xDD, 0xDD),
    0xFF000000u | COLOR_RGB(0x88, 0x55, 0x22),
    0xFF000000u | COLOR_RGB(0x77, 0x77, 0x77),
    0xFF000000u | COLOR_RGB(0xBB, 0xBB, 0xBB),
    0xFF000000u | COLOR_RGB(0xFF, 0x99, 0xAA),
    0xFF000000u | COLOR_RGB(0xAA, 0xFF, 0x66),
    0xFF000000u | COLOR_RGB(0x4E, 0xC9, 0xB0),
};

static void _dr_text(canvas_t *sub, i32 off_x, i32 off_y,
                     i32 lx, i32 ly, const char *str, u32 fg, u32 bg)
{
    if (!sub || !str)
    {
        return;
    }
    i32 cw = (i32)FONT_CELL_W;
    i32 ch = (i32)FONT_CELL_H;
    i32 sx = lx - off_x;
    i32 sy = ly - off_y;
    if (sy < 0 || sy + ch > (i32)sub->h)
    {
        return;
    }
    for (u32 i = 0; str[i]; i++)
    {
        i32 gx = sx + (i32)i * cw;
        if (gx >= 0 && gx + cw <= (i32)sub->w)
        {
            canvas_glyph_px(sub, (u32)gx, (u32)sy, (u8)str[i], fg, bg);
        }
    }
}

static bool _read_sprite_obj(void *obj_ptr, hash_class_t *sc,
                             u32 *out_w, u32 *out_h, u64 *out_pixels)
{
    u64 addr = (u64)(uintptr_t)obj_ptr;
    if (!addr || !_dbg_addr_is_safe_ram(addr, sizeof(para_sprite_t)))
    {
        return false;
    }
    const para_sprite_t *sp = (const para_sprite_t *)(uintptr_t)addr;
    u32 w = sp->w;
    u32 h = sp->h;
    u64 px = (u64)(uintptr_t)sp->pixels;

    if (sc && sc->member_lst)
    {
        bool got_w = false;
        bool got_h = false;
        bool got_px = false;
        for (member_lst_t *m = sc->member_lst; m; m = m->next)
        {
            if (!m->str)
            {
                continue;
            }
            if (strcmp(m->str, "w") == 0)
            {
                w = (m->size == 2)
                  ? (u32)*(const u16 *)(uintptr_t)(addr + (u64)m->offset)
                  : *(const u32 *)(uintptr_t)(addr + (u64)m->offset);
                got_w = true;
            }
            else if (strcmp(m->str, "h") == 0)
            {
                h = (m->size == 2)
                  ? (u32)*(const u16 *)(uintptr_t)(addr + (u64)m->offset)
                  : *(const u32 *)(uintptr_t)(addr + (u64)m->offset);
                got_h = true;
            }
            else if (strcmp(m->str, "pixels") == 0 || strcmp(m->str, "buf") == 0)
            {
                px = *(const u64 *)(uintptr_t)(addr + (u64)m->offset);
                got_px = true;
            }
        }
        if (!(got_w && got_h && got_px))
        {
            w = sp->w;
            h = sp->h;
            px = (u64)(uintptr_t)sp->pixels;
        }
    }

    if (w == 0 || h == 0 || w > 512 || h > 512 || px == 0)
    {
        return false;
    }
    if (!_dbg_addr_is_safe_ram(px, (u64)w * (u64)h * 4ULL))
    {
        return false;
    }
    *out_w = w;
    *out_h = h;
    *out_pixels = px;
    return true;
}

static void _sprite_sync_live_child(const char *name, u32 px_x, u32 px_y,
                                    u32 expected_w, u32 expected_h, u32 argb)
{
    if (!name || !name[0])
    {
        return;
    }
    task_t *me = task_current();
    task_t *child = me ? task_find_child(me, "F5-child") : (0);
    if (!child || !child->ht)
    {
        return;
    }

    hash_glbl_var_t *gv = (hash_glbl_var_t *)hash_find(name, child->ht, HTT_GLBL_VAR);
    if (gv && gv->data_addr)
    {
        u32 sw = 0;
        u32 sh = 0;
        u64 pixels_addr = 0;
        if (_read_sprite_obj(gv->data_addr, gv->var_class, &sw, &sh, &pixels_addr))
        {
            if (sw == expected_w && sh == expected_h && px_x < sw && px_y < sh)
            {
                u32 *dst = (u32 *)(uintptr_t)pixels_addr;
                dst[px_y * sw + px_x] = argb;
            }
        }
    }

}

static u32 _mesh_state_slot(paradise_state_t *s, u32 asset_id)
{
    for (u32 i = 0; i < s->mesh_state_count; i++)
    {
        if (s->mesh_asset_ids[i] == asset_id)
        {
            return i;
        }
    }
    u32 slot = s->mesh_state_count;
    if (slot < PARA_MAX_MESH_STATES)
    {
        s->mesh_state_count++;
    }
    else
    {
        slot = asset_id % PARA_MAX_MESH_STATES;
    }
    s->mesh_asset_ids[slot] = asset_id;
    s->mesh_yaws[slot] = 28;
    s->mesh_pitches[slot] = 20;
    s->mesh_zooms[slot] = 220;
    return slot;
}

static void _drawer_box_bounds(paradise_state_t *state, canvas_t *cvs,
                               u32 rel_row, i32 subrow, u8 drawer_rows,
                               i32 *out_x, i32 *out_y, i32 *out_w, i32 *out_h)
{
    u32 text_start_row = (state && state->menu_bar.menu_count > 0) ? 1 : 0;
    i32 dr_x = (i32)(GUTTER_COLS * FONT_CELL_W);
    i32 dr_y = ((i32)text_start_row + (i32)rel_row - subrow) * (i32)FONT_CELL_H;
    i32 dr_w = (i32)cvs->w - dr_x - (i32)FONT_CELL_W;
    i32 max_dr_w = (FONT_CELL_W > 8) ? (i32)(68 * FONT_CELL_W) : 540;
    if (dr_w > max_dr_w)
    {
        dr_w = max_dr_w;
    }
    if (dr_w < 120)
    {
        dr_w = (i32)cvs->w - dr_x;
    }
    i32 dr_h = (i32)drawer_rows * (i32)FONT_CELL_H;
    *out_x = dr_x;
    *out_y = dr_y;
    *out_w = dr_w;
    *out_h = dr_h;
}

static u32 _para_mosl_env_u32(const char *name, u32 fallback, u32 min_v, u32 max_v)
{
    task_t *me = task_current();
    hash_table_t *ht = (me && me->ht) ? me->ht : lang_get_root_ht();
    hash_glbl_var_t *gv = ht ? (hash_glbl_var_t *)hash_find(name, ht, HTT_GLBL_VAR) : (0);
    if (!gv || !gv->data_addr)
    {
        return fallback;
    }
    i64 raw = *(const i64 *)gv->data_addr;
    if (raw < (i64)min_v)
    {
        return min_v;
    }
    if (raw > (i64)max_v)
    {
        return max_v;
    }
    return (u32)raw;
}

static i32 _sprite_cell_px(i32 dr_w, i32 dr_h, u32 sw, u32 sh)
{
    i32 hdr_h = (i32)FONT_CELL_H + 4;
    i32 grid_x = 8;
    i32 grid_y = hdr_h + 4;
    i32 avail_h = dr_h - grid_y - 6;
    i32 avail_w = dr_w - grid_x - 160;
    if (avail_w < 32)
    {
        avail_w = dr_w - grid_x - 8;
    }
    i32 cy = avail_h / (i32)sh;
    i32 cx = avail_w / (i32)sw;
    i32 cell_px = (cy < cx) ? cy : cx;
    if (cell_px < 1)
    {
        cell_px = 1;
    }
    if (cell_px > 14)
    {
        cell_px = 14;
    }
    return cell_px;
}

static void _dr_draw_header(canvas_t *sub, i32 off_x, i32 off_y, i32 dr_w,
                            const char *hdr, u32 title_fg)
{
    i32 hdr_h = (i32)FONT_CELL_H + 4;
    doc_dr_fill_rect(sub, off_x, off_y, 1, 1, dr_w - 2, hdr_h - 1, 0xFF202838);
    _dr_text(sub, off_x, off_y, 6, 2, hdr, title_fg, 0xFF202838);

    i32 btn_x = dr_w - (i32)(4 * FONT_CELL_W) - 4;
    i32 edit_x = btn_x - (i32)(7 * FONT_CELL_W) - 4;
    doc_dr_fill_rect(sub, off_x, off_y, edit_x, 2, (i32)(6 * FONT_CELL_W) + 2,
                  (i32)FONT_CELL_H, 0xFF3A4458);
    _dr_text(sub, off_x, off_y, edit_x + 2, 2, "[Edit]", 0xFF88DDFF, 0xFF3A4458);
    doc_dr_fill_rect(sub, off_x, off_y, btn_x, 2, (i32)(3 * FONT_CELL_W) + 2,
                  (i32)FONT_CELL_H, 0xFF3A4458);
    _dr_text(sub, off_x, off_y, btn_x + 2, 2, "[-]", 0xFFFFCC66, 0xFF3A4458);
}

static void _drawer_render_sprite(paradise_state_t *state, doc_buffer_t *buf,
                                  u32 anchor_row, canvas_t *sub,
                                  i32 off_x, i32 off_y, i32 dr_w, i32 dr_h,
                                  i32 vp_x, i32 vp_y, i32 vp_w, i32 vp_h,
                                  i32 dr_x, i32 dr_y)
{
    char name[64];
    u32 max_w = _para_mosl_env_u32("PARA_MAX_SPRITE_W", 32, 4, 64);
    u32 max_h = _para_mosl_env_u32("PARA_MAX_SPRITE_H", 32, 4, 64);
    u32 sw = _para_mosl_env_u32("PARA_DEF_SPRITE_W", 16, 4, max_w);
    u32 sh = _para_mosl_env_u32("PARA_DEF_SPRITE_H", 16, 4, max_h);
    name[0] = '\0';
    if (!doc_parse_para_anchor(buf->lines[anchor_row], "@para:sprite ",
                            name, sizeof(name), &sw, &sh))
    {
        return;
    }
    if (!sw || !sh || sw > 64 || sh > 64) { return; }

    static u32 px_buf[64 * 64];
    memset(px_buf, 0, sw * sh * sizeof(u32));
    doc_blob_read_bytes(buf, anchor_row, 0, (u8 *)px_buf, sw * sh * 4u);

    i32 hdr_h = (i32)FONT_CELL_H + 4;
    char hdr[96];
    snprintf(hdr, sizeof(hdr), "Sprite %s (%ux%u) L:Paint R/Alt:Pick", name, sw, sh);
    _dr_draw_header(sub, off_x, off_y, dr_w, hdr, 0xFF88CCFF);

    i32 grid_x = 8;
    i32 grid_y = hdr_h + 4;
    i32 cell_px = _sprite_cell_px(dr_w, dr_h, sw, sh);

    doc_draw_sprite(sub, off_x, off_y, grid_x, grid_y, cell_px, sw, sh, px_buf);
    i32 pal_x = grid_x + (i32)sw * cell_px + 12;
    i32 pal_y = grid_y;
    i32 sw_sz = 16;
    for (u32 i = 0; i < 16; i++)
    {
        i32 px = pal_x + (i32)(i % 4u) * (sw_sz + 3);
        i32 py = pal_y + (i32)(i / 4u) * (sw_sz + 3);
        u32 sc = (_para_palette[i] == 0) ? 0xFF262626 : _para_palette[i];
        doc_dr_fill_rect(sub, off_x, off_y, px, py, sw_sz, sw_sz, sc);
        if (_para_palette[i] == 0)
        {
            doc_dr_line(sub, off_x, off_y, px + 2, py + 2, px + sw_sz - 3, py + sw_sz - 3, 0xFFFF5555);
        }
        if (state && state->drawer_sel_color == _para_palette[i])
        {
            doc_dr_rect(sub, off_x, off_y, px - 1, py - 1, sw_sz + 2, sw_sz + 2, 0xFFFFFFFF);
        }
    }

    /* Live 2x thumbnail preview via canvas_blit_scaled_clipped */
    i32 pv_x = dr_x + pal_x + 4 * (sw_sz + 3) + 12;
    i32 pv_y = dr_y + pal_y;
    u32 pv_scale = (sw <= 16 && sh <= 16) ? 2u : 1u;
    if (sub->parent)
    {
        canvas_blit_scaled_clipped(sub->parent, pv_x, pv_y,
                                   px_buf, sw, sh, pv_scale,
                                   vp_x, vp_y, vp_w, vp_h);
    }
}

static void _drawer_render_mesh3d(paradise_state_t *state, doc_buffer_t *buf,
                                  u32 anchor_row, canvas_t *sub,
                                  i32 off_x, i32 off_y, i32 dr_w, i32 dr_h)
{
    char name[64];
    u32 nv = 0;
    u32 nt = 0;
    name[0] = '\0';
    if (!doc_parse_para_anchor(buf->lines[anchor_row], "@para:mesh3d ",
                            name, sizeof(name), &nv, &nt))
    {
        return;
    }
    if (nv == 0 || nv > 64)
    {
        nv = 8;
    }
    if (nt == 0 || nt > 64)
    {
        nt = 12;
    }

    static para_mesh_vert_t verts[64];
    static para_mesh_tri_t tris[64];
    memset(verts, 0, nv * sizeof(para_mesh_vert_t));
    memset(tris, 0, nt * sizeof(para_mesh_tri_t));
    doc_blob_read_bytes(buf, anchor_row, 0, (u8 *)verts, nv * (u32)sizeof(para_mesh_vert_t));
    doc_blob_read_bytes(buf, anchor_row, 1, (u8 *)tris, nt * (u32)sizeof(para_mesh_tri_t));

    u32 slot = state ? _mesh_state_slot(state, buf->lines[anchor_row]->asset_id) : 0;
    i32 yaw = state ? (i32)state->mesh_yaws[slot] : 28;
    i32 pitch = state ? (i32)state->mesh_pitches[slot] : 20;
    i32 zoom = state ? (i32)state->mesh_zooms[slot] : 220;

    i32 hdr_h = (i32)FONT_CELL_H + 4;
    char hdr[96];
    snprintf(hdr, sizeof(hdr), "Mesh3D %s (%uV/%uT) Drag:Orbit Wheel:Zoom", name, nv, nt);
    _dr_draw_header(sub, off_x, off_y, dr_w, hdr, 0xFF66DD99);

    doc_draw_mesh(sub, off_x, off_y, dr_w, dr_h, hdr_h, nv, nt, verts, tris, yaw, pitch, zoom);

}

static void _drawer_render_waveform(doc_buffer_t *buf, u32 anchor_row, canvas_t *sub,
                                    i32 off_x, i32 off_y, i32 dr_w, i32 dr_h)
{
    char name[64];
    u32 nsamples = 64;
    name[0] = '\0';
    if (!doc_parse_para_anchor(buf->lines[anchor_row], "@para:wave ",
                            name, sizeof(name), &nsamples, (0)))
    {
        return;
    }
    if (nsamples == 0 || nsamples > DOC_BYTES / 2)
    {
        nsamples = 64;
    }

    static i16 samples[DOC_BYTES / 2];
    memset(samples, 0, nsamples * sizeof(i16));
    doc_blob_read_bytes(buf, anchor_row, 0, (u8 *)samples, nsamples * 2u);

    i32 hdr_h = (i32)FONT_CELL_H + 4;
    char hdr[96];
    snprintf(hdr, sizeof(hdr), "Waveform %s (%u x i16)", name, nsamples);
    _dr_draw_header(sub, off_x, off_y, dr_w, hdr, 0xFFE5C07B);

    doc_draw_wave(sub, off_x, off_y, dr_w, dr_h, hdr_h, nsamples, samples);

}

static void _drawer_render(paradise_state_t *state, doc_buffer_t *buf,
                           canvas_t *canvas, u32 doc_row,
                           u32 rel_row, i32 subrow)
{
    if (!buf || doc_row >= buf->line_count)
    {
        return;
    }
    ed_line_t *ln = buf->lines[doc_row];
    if (!ln || ln->drawer_kind == ED_DRAWER_NONE || ln->drawer_collapsed)
    {
        return;
    }

    u32 text_start_row = (state && state->menu_bar.menu_count > 0) ? 1 : 0;
    u32 vis_rows = _calc_vis_rows(state, canvas);
    i32 vp_x = 0;
    i32 vp_y = (i32)(text_start_row * FONT_CELL_H);
    i32 vp_w = (i32)canvas->w;
    i32 vp_h = (i32)(vis_rows * FONT_CELL_H);

    i32 dr_x = 0, dr_y = 0, dr_w = 0, dr_h = 0;
    _drawer_box_bounds(state, canvas, rel_row, subrow, ln->drawer_rows,
                       &dr_x, &dr_y, &dr_w, &dr_h);

    canvas_t sub;
    int32_t off_x = 0;
    int32_t off_y = 0;
    if (!canvas_subview_clipped(&sub, canvas, dr_x, dr_y, dr_w, dr_h,
                                vp_x, vp_y, vp_w, vp_h, &off_x, &off_y))
    {
        return;
    }

    doc_dr_fill_rect(&sub, off_x, off_y, 0, 0, dr_w, dr_h, 0xFF161B26);
    doc_dr_rect(&sub, off_x, off_y, 0, 0, dr_w, dr_h, 0xFF3B4B6B);

    if (ln->drawer_kind == ED_DRAWER_SPRITE)
    {
        _drawer_render_sprite(state, buf, doc_row, &sub, off_x, off_y, dr_w, dr_h,
                              vp_x, vp_y, vp_w, vp_h, dr_x, dr_y);
    }
    else if (ln->drawer_kind == ED_DRAWER_MESH3D)
    {
        _drawer_render_mesh3d(state, buf, doc_row, &sub, off_x, off_y, dr_w, dr_h);
    }
    else if (ln->drawer_kind == ED_DRAWER_WAVEFORM)
    {
        _drawer_render_waveform(buf, doc_row, &sub, off_x, off_y, dr_w, dr_h);
    }
    else if (ln->drawer_kind == ED_DRAWER_SEA_MESH)
    {
        char name[64];
        u32 nt = 0;
        name[0] = '\0';
        if (doc_parse_para_anchor(ln, "@para:seamesh ", name, sizeof(name), &nt, (0)) && nt > 0)
        {
            if (nt > 2048u) { nt = 2048u; }
            doc_sea_tri_t *tris = (doc_sea_tri_t *)calloc(nt, sizeof(doc_sea_tri_t));
            if (tris)
            {
                doc_blob_read_bytes(buf, doc_row, 0, (u8 *)tris, nt * (u32)sizeof(doc_sea_tri_t));
                u32 slot = state ? _mesh_state_slot(state, ln->asset_id) : 0;
                i32 yaw = state ? (i32)state->mesh_yaws[slot] : 28;
                i32 pitch = state ? (i32)state->mesh_pitches[slot] : 20;
                i32 zoom = state ? (i32)state->mesh_zooms[slot] : 220;
                i32 hdr_h = (i32)FONT_CELL_H + 4;
                char hdr[96];
                snprintf(hdr, sizeof(hdr), "SeaMesh %s (%u tris) [Edit->ModelEd]", name, nt);
                _dr_draw_header(&sub, off_x, off_y, dr_w, hdr, 0xFF66CCFF);
                doc_draw_sea_mesh(&sub, off_x, off_y, dr_w, dr_h, hdr_h, tris, nt, yaw, pitch, zoom);
                free(tris);
            }
        }
    }
    else if (ln->drawer_kind == ED_DRAWER_ASSET)
    {
        char kind[24], name[64], path[FILE_BROWSER_PATH_MAX];
        if (doc_parse_asset_anchor(ln, kind, sizeof(kind), name, sizeof(name), path, sizeof(path)))
        {
            i32 hdr_h = (i32)FONT_CELL_H + 4;
            char hdr[128];
            snprintf(hdr, sizeof(hdr), "Asset [%s] %s  [Edit->Plugin]", kind, name);
            _dr_draw_header(&sub, off_x, off_y, dr_w, hdr, 0xFFE5C07B);
            char info[FILE_BROWSER_PATH_MAX + 16];
            snprintf(info, sizeof(info), "FPFS: %s", path);
            _dr_text(&sub, off_x, off_y, 10, hdr_h + 10, info, 0xFFC8D6EC, 0xFF161B26);
        }
    }
}

static bool _drawer_handle_sprite_at(paradise_state_t *state, doc_buffer_t *buf,
                                     u32 doc_row, i32 local_x, i32 local_y,
                                     i32 dr_w, i32 dr_h, u8 btn, u8 mods, bool is_drag)
{
    char name[64];
    u32 max_w = _para_mosl_env_u32("PARA_MAX_SPRITE_W", 32, 4, 64);
    u32 max_h = _para_mosl_env_u32("PARA_MAX_SPRITE_H", 32, 4, 64);
    u32 sw = _para_mosl_env_u32("PARA_DEF_SPRITE_W", 16, 4, max_w);
    u32 sh = _para_mosl_env_u32("PARA_DEF_SPRITE_H", 16, 4, max_h);
    if (!doc_parse_para_anchor(buf->lines[doc_row], "@para:sprite ",
                            name, sizeof(name), &sw, &sh))
    {
        return false;
    }
    if (!sw || !sh || sw > 64 || sh > 64) { return false; }

    i32 hdr_h = (i32)FONT_CELL_H + 4;
    i32 grid_x = 8;
    i32 grid_y = hdr_h + 4;
    i32 cell_px = _sprite_cell_px(dr_w, dr_h, sw, sh);

    if (local_x >= grid_x && local_y >= grid_y
        && local_x < grid_x + (i32)sw * cell_px
        && local_y < grid_y + (i32)sh * cell_px)
    {
        u32 px = (u32)((local_x - grid_x) / cell_px);
        u32 py = (u32)((local_y - grid_y) / cell_px);
        u32 off = (py * sw + px) * 4u;
        if (btn == 1 || (mods & MOD_ALT))
        {
            static u32 tmp_px[64 * 64];
            memset(tmp_px, 0, sw * sh * sizeof(u32));
            doc_blob_read_bytes(buf, doc_row, 0, (u8 *)tmp_px, sw * sh * 4u);
            state->drawer_sel_color = tmp_px[py * sw + px];
            snprintf(state->status_msg, sizeof(state->status_msg),
                     "Eyedropper: 0x%08X", state->drawer_sel_color);
        }
        else if (btn == 0)
        {
            u32 col = state->drawer_sel_color;
            if (doc_blob_write_bytes(buf, doc_row, 0, off, (const u8 *)&col, 4u))
            {
                u8 was_mod = buf->modified;
                buf->modified = 1;
                if (!was_mod)
                {
                    _update_title(state, buf);
                }
                if (state->debug_buf == buf) _sprite_sync_live_child(name, px, py, sw, sh, col);
            }
        }
        return true;
    }

    if (!is_drag && btn == 0)
    {
        i32 pal_x = grid_x + (i32)sw * cell_px + 12;
        i32 pal_y = grid_y;
        i32 sw_sz = 16;
        for (u32 i = 0; i < 16; i++)
        {
            i32 sx = pal_x + (i32)(i % 4u) * (sw_sz + 3);
            i32 sy = pal_y + (i32)(i / 4u) * (sw_sz + 3);
            if (local_x >= sx && local_x < sx + sw_sz
                && local_y >= sy && local_y < sy + sw_sz)
            {
                state->drawer_sel_color = _para_palette[i];
                return true;
            }
        }
    }
    return false;
}

static bool _doc_delete_line_at(paradise_state_t *state, doc_buffer_t *buf, u32 row)
{
    if (!buf || row >= buf->line_count || buf->line_count <= 1)
    {
        return false;
    }
    ed_line_destroy(buf->lines[row]);
    for (u32 i = row; i + 1 < buf->line_count; i++)
    {
        buf->lines[i] = buf->lines[i + 1];
    }
    buf->line_count--;
    if (buf->cursor_row > row)
    {
        buf->cursor_row--;
    }
    else if (buf->cursor_row >= buf->line_count)
    {
        buf->cursor_row = buf->line_count - 1;
    }
    if (state)
    {
        _bp_adjust_lines_span(state, buf, row, 1);
    }
    buf->modified = 1;
    return true;
}

static u32 _asset_find_end_row(const doc_buffer_t *buf, u32 anchor_row)
{
    if (!buf || anchor_row >= buf->line_count)
    {
        return anchor_row;
    }
    u32 aid = buf->lines[anchor_row] ? buf->lines[anchor_row]->asset_id : 0;
    u32 end_row = anchor_row;
    for (u32 r = anchor_row + 1; r < buf->line_count; r++)
    {
        ed_line_t *ln = buf->lines[r];
        if (!ln)
        {
            break;
        }
        if (doc_str_contains_lit(ln->text, ln->len, "PARADISE_ASSETS_END")
            || doc_detect_para_tag(ln, (0)) != ED_DRAWER_NONE)
        {
            break;
        }
        if (aid != 0 && ln->asset_id != aid)
        {
            break;
        }
        end_row = r;
    }
    return end_row;
}

static bool _drawer_handle_wave_at(paradise_state_t *state, doc_buffer_t *buf,
                                   u32 doc_row, i32 local_x, i32 local_y,
                                   i32 dr_w, i32 dr_h)
{
    char name[64];
    u32 nsamples = 64;
    if (!doc_parse_para_anchor(buf->lines[doc_row], "@para:wave ",
                            name, sizeof(name), &nsamples, (0)))
    {
        return false;
    }
    if (nsamples == 0 || nsamples > DOC_BYTES / 2)
    {
        nsamples = 64;
    }
    i32 hdr_h = (i32)FONT_CELL_H + 4;
    i32 plot_x = 10;
    i32 plot_y = hdr_h + 6;
    i32 plot_w = dr_w - 20;
    i32 plot_h = dr_h - plot_y - 8;
    if (plot_w <= 8 || plot_h <= 8)
    {
        return false;
    }
    if (local_x < plot_x || local_x >= plot_x + plot_w
        || local_y < plot_y || local_y >= plot_y + plot_h)
    {
        return false;
    }
    i32 mid_y = plot_y + plot_h / 2;
    i32 half_h = plot_h / 2 - 2;
    if (half_h < 2)
    {
        half_h = 2;
    }
    u32 idx = (u32)(((local_x - plot_x) * (i32)nsamples) / plot_w);
    if (idx >= nsamples)
    {
        idx = nsamples - 1;
    }
    i32 amp = ((mid_y - local_y) * 32767) / half_h;
    if (amp > 32767)
    {
        amp = 32767;
    }
    if (amp < -32768)
    {
        amp = -32768;
    }
    i16 s_val = (i16)amp;
    if (doc_blob_write_bytes(buf, doc_row, 0, idx * 2u, (const u8 *)&s_val, 2u))
    {
        u8 was_mod = buf->modified;
        buf->modified = 1;
        if (!was_mod)
        {
            _update_title(state, buf);
        }
        snprintf(state->status_msg, sizeof(state->status_msg),
                 "Wave %s[%u] = %d", name, idx, (int)s_val);
    }
    return true;
}

static void _modal_add_field(ui_panel_t *panel, ui_widget_t *lbl, ui_widget_t *inp,
                             int16_t x, int16_t *cy, uint16_t w, uint16_t max_len,
                             uint16_t gap, uint16_t btn_h, const char *prompt,
                             const char *init_val)
{
    ui_label_init(lbl, x, *cy, prompt, 0xFFCCCCCC);
    ui_panel_add(panel, lbl);
    *cy += (int16_t)(UI_GLYPH_H + gap);
    ui_textinput_init(inp, x, *cy, w, max_len);
    if (init_val)
    {
        ui_textinput_set_text(inp, init_val);
    }
    ui_panel_add(panel, inp);
    *cy += (int16_t)(btn_h + gap);
}

static void _modal_add_ok_cancel(ui_panel_t *panel, canvas_t *cvs,
                                 ui_widget_t *btn_ok, ui_widget_t *btn_cancel,
                                 uint16_t margin, uint16_t gap, uint16_t bw,
                                 uint16_t btn_h, const char *ok_text,
                                 goto_line_ctx_t *ctx)
{
    int16_t btn_y = (int16_t)(cvs->h - margin) - (int16_t)btn_h;
    ui_button_init(btn_cancel, (int16_t)(cvs->w - margin) - (int16_t)bw, btn_y,
                   bw, btn_h, "Cancel", _gl_cancel_click, ctx);
    ui_button_init(btn_ok, btn_cancel->x - (int16_t)gap - (int16_t)bw, btn_y,
                   bw, btn_h, ok_text, _gl_ok_click, ctx);
    ui_panel_add(panel, btn_ok);
    ui_panel_add(panel, btn_cancel);
}

static void _asset_delete_span(paradise_state_t *state, doc_buffer_t *buf, u32 anchor_row)
{
    u32 end_row = _asset_find_end_row(buf, anchor_row);
    for (u32 r = end_row; r > anchor_row; r--)
    {
        _doc_delete_line_at(state, buf, r);
    }
    _doc_delete_line_at(state, buf, anchor_row);
}

static void _asset_finish_edit(paradise_state_t *state, doc_buffer_t *buf, u32 anchor_row)
{
    if (anchor_row < buf->line_count)
    {
        buf->cursor_row = anchor_row;
        buf->cursor_col = 0;
        doc_sel_clear(buf);
    }
    _doc_refresh_assets_buf(buf, state->asset_region_raw_open);
    _update_title(state, buf);
}

static void _sprite_edit_modal(paradise_state_t *state, doc_buffer_t *buf, u32 anchor_row)
{
    if (!state || !buf || anchor_row >= buf->line_count)
    {
        return;
    }
    char name[64];
    u32 max_w = _para_mosl_env_u32("PARA_MAX_SPRITE_W", 32, 4, 64);
    u32 max_h = _para_mosl_env_u32("PARA_MAX_SPRITE_H", 32, 4, 64);
    u32 sw = 16;
    u32 sh = 16;
    if (!doc_parse_para_anchor(buf->lines[anchor_row], "@para:sprite ",
                            name, sizeof(name), &sw, &sh))
    {
        return;
    }
    if (!sw || !sh || sw > 64 || sh > 64) return;
    if (max_w < sw) max_w = sw;
    if (max_h < sh) max_h = sh;

    uint16_t margin = UI_PAD * 2;
    uint16_t gap = UI_PAD;
    uint16_t inner_w = 34 * UI_GLYPH_W;
    uint16_t btn_h = (uint16_t)(UI_GLYPH_H + 2 * UI_PAD + 2);
    uint16_t modal_w = inner_w + 2 * margin;
    uint16_t client_h = (uint16_t)(margin + 2 * (UI_GLYPH_H + gap + btn_h + gap) + btn_h + margin);

    window_t *modal = win_create_modal(modal_w, client_h, "Edit Sprite Attributes");
    if (!modal || !modal->canvas)
    {
        if (modal) { win_modal_result(modal, 0); }
        return;
    }

    goto_line_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ui_panel_t panel;
    ui_widget_t lbl_w, in_w, lbl_h, in_h, btn_ok, btn_cancel;
    ui_panel_init(&panel, modal->canvas, 0xFF2D2D2D);

    char tmp[16], w_prompt[48], h_prompt[48];
    int16_t cy = (int16_t)margin;
    snprintf(w_prompt, sizeof(w_prompt), "Width (4..%u):", max_w);
    snprintf(tmp, sizeof(tmp), "%u", sw);
    _modal_add_field(&panel, &lbl_w, &in_w, (int16_t)margin, &cy, inner_w, 8, gap, btn_h, w_prompt, tmp);
    snprintf(h_prompt, sizeof(h_prompt), "Height (4..%u):", max_h);
    snprintf(tmp, sizeof(tmp), "%u", sh);
    _modal_add_field(&panel, &lbl_h, &in_h, (int16_t)margin, &cy, inner_w, 8, gap, btn_h, h_prompt, tmp);
    _modal_add_ok_cancel(&panel, modal->canvas, &btn_ok, &btn_cancel,
                         margin, gap, (uint16_t)(8 * UI_GLYPH_W), btn_h, "Apply", &ctx);
    _modal_run_simple(modal, state->editor_window, &panel, &ctx, true);

    if (!ctx.ok)
    {
        return;
    }
    i32 nw_i = _parse_i32_str(ui_textinput_get_text(&in_w), (i32)sw);
    i32 nh_i = _parse_i32_str(ui_textinput_get_text(&in_h), (i32)sh);
    if (nw_i < 4) { nw_i = 4; }
    if (nw_i > (i32)max_w) { nw_i = (i32)max_w; }
    if (nh_i < 4) { nh_i = 4; }
    if (nh_i > (i32)max_h) { nh_i = (i32)max_h; }
    u32 nw = (u32)nw_i;
    u32 nh = (u32)nh_i;
    if (nw == sw && nh == sh)
    {
        return;
    }

    static u32 old_px[64 * 64];
    static u32 new_px[64 * 64];
    memset(old_px, 0, sizeof(old_px));
    memset(new_px, 0, sizeof(new_px));
    doc_blob_read_bytes(buf, anchor_row, 0, (u8 *)old_px, sw * sh * 4u);
    u32 copy_w = (nw < sw) ? nw : sw;
    u32 copy_h = (nh < sh) ? nh : sh;
    for (u32 y = 0; y < copy_h; y++)
    {
        for (u32 x = 0; x < copy_w; x++)
        {
            new_px[y * nw + x] = old_px[y * sw + x];
        }
    }

    _asset_delete_span(state, buf, anchor_row);
    u32 ins = anchor_row;
    doc_emit_sprite_block(state, buf, &ins, name, nw, nh, new_px);
    _asset_finish_edit(state, buf, anchor_row);
}

static void _wave_edit_modal(paradise_state_t *state, doc_buffer_t *buf, u32 anchor_row)
{
    if (!state || !buf || anchor_row >= buf->line_count)
    {
        return;
    }
    char name[64];
    u32 nsamples = 64;
    if (!doc_parse_para_anchor(buf->lines[anchor_row], "@para:wave ",
                            name, sizeof(name), &nsamples, (0)))
    {
        return;
    }
    if (nsamples == 0 || nsamples > DOC_BYTES / 2)
    {
        nsamples = 64;
    }

    static const char *shapes[5] = {
        "Sine", "Square", "Triangle", "Sawtooth", "Noise"
    };

    uint16_t margin = UI_PAD * 2;
    uint16_t gap = UI_PAD;
    uint16_t inner_w = 36 * UI_GLYPH_W;
    uint16_t list_h = 5 * UI_ROW_H + 2 * UI_BORDER_WIDTH;
    uint16_t btn_h = (uint16_t)(UI_GLYPH_H + 2 * UI_PAD + 2);
    uint16_t modal_w = inner_w + 2 * margin;
    uint16_t client_h = (uint16_t)(margin + UI_GLYPH_H + gap + list_h + gap
                                   + 4 * (UI_GLYPH_H + gap + btn_h + gap) + btn_h + margin);

    window_t *modal = win_create_modal(modal_w, client_h, "Edit Waveform Attributes");
    if (!modal || !modal->canvas)
    {
        if (modal) { win_modal_result(modal, 0); }
        return;
    }

    goto_line_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ui_panel_t panel;
    ui_widget_t lbl_sh, lb_sh, lbl_n, in_n, lbl_cyc, in_cyc, lbl_amp, in_amp, lbl_duty, in_duty;
    ui_widget_t btn_ok, btn_cancel;
    ui_panel_init(&panel, modal->canvas, 0xFF2D2D2D);

    int16_t cy = (int16_t)margin;
    ui_label_init(&lbl_sh, (int16_t)margin, cy, "Shape:", 0xFFCCCCCC);
    ui_panel_add(&panel, &lbl_sh);
    cy += (int16_t)(UI_GLYPH_H + gap);

    ui_listbox_init(&lb_sh, (int16_t)margin, cy, inner_w, list_h);
    ui_listbox_set_items(&lb_sh, shapes, 5);
    ui_panel_add(&panel, &lb_sh);
    cy += (int16_t)(list_h + gap);

    char tmp[24];
    snprintf(tmp, sizeof(tmp), "%u", nsamples);
    _modal_add_field(&panel, &lbl_n, &in_n, (int16_t)margin, &cy, inner_w, 8, gap, btn_h, "Samples (1..8192):", tmp);
    _modal_add_field(&panel, &lbl_cyc, &in_cyc, (int16_t)margin, &cy, inner_w, 8, gap, btn_h, "Cycles (1..16):", "1");
    _modal_add_field(&panel, &lbl_amp, &in_amp, (int16_t)margin, &cy, inner_w, 8, gap, btn_h, "Amplitude (0..32767):", "28000");
    _modal_add_field(&panel, &lbl_duty, &in_duty, (int16_t)margin, &cy, inner_w, 8, gap, btn_h, "Square Duty % (1..99):", "50");
    _modal_add_ok_cancel(&panel, modal->canvas, &btn_ok, &btn_cancel,
                         margin, gap, (uint16_t)(8 * UI_GLYPH_W), btn_h, "Apply", &ctx);
    _modal_run_simple(modal, state->editor_window, &panel, &ctx, true);

    if (!ctx.ok)
    {
        return;
    }
    i16 shape = ui_listbox_get_selected(&lb_sh);
    i32 n_i = _parse_i32_str(ui_textinput_get_text(&in_n), (i32)nsamples);
    i32 cyc_i = _parse_i32_str(ui_textinput_get_text(&in_cyc), 1);
    i32 amp_i = _parse_i32_str(ui_textinput_get_text(&in_amp), 28000);
    i32 duty_i = _parse_i32_str(ui_textinput_get_text(&in_duty), 50);

    if (n_i < 1) { n_i = 1; }
    if (n_i > DOC_BYTES / 2) { n_i = DOC_BYTES / 2; }
    if (cyc_i < 1) { cyc_i = 1; }
    if (cyc_i > 16) { cyc_i = 16; }
    if (amp_i < 0) { amp_i = 0; }
    if (amp_i > 32767) { amp_i = 32767; }
    if (duty_i < 1) { duty_i = 1; }
    if (duty_i > 99) { duty_i = 99; }

    u32 new_n = (u32)n_i;
    static i16 samp[DOC_BYTES / 2];
    u32 rng = 0x12345678u;
    for (u32 i = 0; i < new_n; i++)
    {
        u32 phase_permil = ((i * (u32)cyc_i * 1000u) / new_n) % 1000u;
        i32 val = 0;
        if (shape == 0)
        {
            i32 phase = (i32)(i * (u32)cyc_i * 256u / new_n);
            val = (doc_sin_q8(phase) * amp_i) / 256;
        }
        else if (shape == 1)
        {
            val = (phase_permil < (u32)(duty_i * 10)) ? amp_i : -amp_i;
        }
        else if (shape == 2)
        {
            if (phase_permil < 250u) { val = (i32)((phase_permil * (u32)amp_i) / 250u); }
            else if (phase_permil < 750u) { val = amp_i - (i32)(((phase_permil - 250u) * 2u * (u32)amp_i) / 500u); }
            else { val = -amp_i + (i32)(((phase_permil - 750u) * (u32)amp_i) / 250u); }
        }
        else if (shape == 3)
        {
            val = -amp_i + (i32)((phase_permil * 2u * (u32)amp_i) / 1000u);
        }
        else
        {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            i32 s = (i32)(rng & 0xFFFFu) - 32768;
            val = (s * amp_i) / 32768;
        }
        samp[i] = (i16)val;
    }

    _asset_delete_span(state, buf, anchor_row);
    u32 ins = anchor_row;
    doc_emit_wave_block(state, buf, &ins, name, new_n, samp);
    _asset_finish_edit(state, buf, anchor_row);
}

typedef struct {
    goto_line_ctx_t   ctx;
    para_mesh_vert_t *verts;
    para_mesh_tri_t  *tris;
    u32               nv;
    u32               nt;
    char            (*v_labels)[36];
    const char      **v_ptrs;
    char            (*t_labels)[40];
    const char      **t_ptrs;
    ui_widget_t       lb_v, lb_t;
    ui_widget_t       in_vx, in_vy, in_vz;
    ui_widget_t       in_ti0, in_ti1, in_ti2, in_tc;
    ui_widget_t       btn_v_upd, btn_v_add, btn_v_del;
    ui_widget_t       btn_t_upd, btn_t_add, btn_t_del;
    i16               prev_vs;
    i16               prev_ts;
} mesh_modal_t;

static void _mesh_sync_vert_inputs(mesh_modal_t *m, i16 idx)
{
    if (!m || idx < 0 || (u32)idx >= m->nv)
    {
        return;
    }
    char tmp[24];
    snprintf(tmp, sizeof(tmp), "%d", (int)m->verts[idx].x);
    ui_textinput_set_text(&m->in_vx, tmp);
    snprintf(tmp, sizeof(tmp), "%d", (int)m->verts[idx].y);
    ui_textinput_set_text(&m->in_vy, tmp);
    snprintf(tmp, sizeof(tmp), "%d", (int)m->verts[idx].z);
    ui_textinput_set_text(&m->in_vz, tmp);
}

static void _mesh_sync_tri_inputs(mesh_modal_t *m, i16 idx)
{
    if (!m || idx < 0 || (u32)idx >= m->nt)
    {
        return;
    }
    char tmp[24];
    snprintf(tmp, sizeof(tmp), "%u", m->tris[idx].i0);
    ui_textinput_set_text(&m->in_ti0, tmp);
    snprintf(tmp, sizeof(tmp), "%u", m->tris[idx].i1);
    ui_textinput_set_text(&m->in_ti1, tmp);
    snprintf(tmp, sizeof(tmp), "%u", m->tris[idx].i2);
    ui_textinput_set_text(&m->in_ti2, tmp);
    snprintf(tmp, sizeof(tmp), "%08X", m->tris[idx].color);
    ui_textinput_set_text(&m->in_tc, tmp);
}

static void _mesh_rebuild_verts(mesh_modal_t *m, i16 sel)
{
    for (u32 i = 0; i < m->nv; i++)
    {
        snprintf(m->v_labels[i], 36, "V%u: %d,%d,%d",
                 i, (int)m->verts[i].x, (int)m->verts[i].y, (int)m->verts[i].z);
        m->v_ptrs[i] = m->v_labels[i];
    }
    ui_listbox_set_items(&m->lb_v, m->v_ptrs, (uint16_t)m->nv);
    if (sel >= (i16)m->nv)
    {
        sel = (i16)(m->nv - 1);
    }
    m->lb_v.listbox.selected = sel;
    m->prev_vs = sel;
}

static void _mesh_rebuild_tris(mesh_modal_t *m, i16 sel)
{
    for (u32 i = 0; i < m->nt; i++)
    {
        snprintf(m->t_labels[i], 40, "T%u: %u,%u,%u #%06X",
                 i, m->tris[i].i0, m->tris[i].i1, m->tris[i].i2,
                 m->tris[i].color & 0xFFFFFFu);
        m->t_ptrs[i] = m->t_labels[i];
    }
    ui_listbox_set_items(&m->lb_t, m->t_ptrs, (uint16_t)m->nt);
    if (sel >= (i16)m->nt)
    {
        sel = (i16)(m->nt - 1);
    }
    m->lb_t.listbox.selected = sel;
    m->prev_ts = sel;
}

static u16 _mesh_clamp_vidx(i32 v, u32 nv)
{
    if (v < 0)
    {
        return 0;
    }
    if (v >= (i32)nv)
    {
        return (u16)(nv - 1);
    }
    return (u16)v;
}

static void _mesh_read_tri(mesh_modal_t *m, para_mesh_tri_t *dst,
                           i32 d0, i32 d1, i32 d2, u32 def_col)
{
    dst->i0 = _mesh_clamp_vidx(_parse_i32_str(ui_textinput_get_text(&m->in_ti0), d0), m->nv);
    dst->i1 = _mesh_clamp_vidx(_parse_i32_str(ui_textinput_get_text(&m->in_ti1), d1), m->nv);
    dst->i2 = _mesh_clamp_vidx(_parse_i32_str(ui_textinput_get_text(&m->in_ti2), d2), m->nv);
    dst->color = _parse_hex_u32_str(ui_textinput_get_text(&m->in_tc), def_col);
}

static void _mesh_on_vert_sel(ui_widget_t *w, void *ctx)
{
    (void)w;
    mesh_modal_t *m = (mesh_modal_t *)ctx;
    i16 vs = ui_listbox_get_selected(&m->lb_v);
    if (vs != m->prev_vs && vs >= 0 && (u32)vs < m->nv)
    {
        m->prev_vs = vs;
        _mesh_sync_vert_inputs(m, vs);
    }
}

static void _mesh_on_tri_sel(ui_widget_t *w, void *ctx)
{
    (void)w;
    mesh_modal_t *m = (mesh_modal_t *)ctx;
    i16 ts = ui_listbox_get_selected(&m->lb_t);
    if (ts != m->prev_ts && ts >= 0 && (u32)ts < m->nt)
    {
        m->prev_ts = ts;
        _mesh_sync_tri_inputs(m, ts);
    }
}

static void _mesh_btn_click(ui_widget_t *w, void *ctx)
{
    mesh_modal_t *m = (mesh_modal_t *)ctx;
    i16 vs = ui_listbox_get_selected(&m->lb_v);
    i16 ts = ui_listbox_get_selected(&m->lb_t);

    if (w == &m->btn_v_upd && vs >= 0 && (u32)vs < m->nv)
    {
        m->verts[vs].x = (i16)_parse_i32_str(ui_textinput_get_text(&m->in_vx), m->verts[vs].x);
        m->verts[vs].y = (i16)_parse_i32_str(ui_textinput_get_text(&m->in_vy), m->verts[vs].y);
        m->verts[vs].z = (i16)_parse_i32_str(ui_textinput_get_text(&m->in_vz), m->verts[vs].z);
        _mesh_rebuild_verts(m, vs);
    }
    else if (w == &m->btn_v_add && m->nv < 64)
    {
        m->verts[m->nv].x = (i16)_parse_i32_str(ui_textinput_get_text(&m->in_vx), 0);
        m->verts[m->nv].y = (i16)_parse_i32_str(ui_textinput_get_text(&m->in_vy), 0);
        m->verts[m->nv].z = (i16)_parse_i32_str(ui_textinput_get_text(&m->in_vz), 0);
        m->verts[m->nv]._pad = 0;
        m->nv++;
        _mesh_rebuild_verts(m, (i16)(m->nv - 1));
    }
    else if (w == &m->btn_v_del && vs >= 0 && (u32)vs < m->nv && m->nv > 3)
    {
        for (u32 i = (u32)vs; i + 1 < m->nv; i++)
        {
            m->verts[i] = m->verts[i + 1];
        }
        m->nv--;
        _mesh_rebuild_verts(m, m->prev_vs);
    }
    else if (w == &m->btn_t_upd && ts >= 0 && (u32)ts < m->nt)
    {
        _mesh_read_tri(m, &m->tris[ts], m->tris[ts].i0, m->tris[ts].i1,
                       m->tris[ts].i2, m->tris[ts].color);
        _mesh_rebuild_tris(m, ts);
    }
    else if (w == &m->btn_t_add && m->nt < 64)
    {
        m->tris[m->nt]._pad = 0;
        _mesh_read_tri(m, &m->tris[m->nt], 0, 1, 2, 0xFF4488FF);
        m->nt++;
        _mesh_rebuild_tris(m, (i16)(m->nt - 1));
    }
    else if (w == &m->btn_t_del && ts >= 0 && (u32)ts < m->nt && m->nt > 1)
    {
        for (u32 i = (u32)ts; i + 1 < m->nt; i++)
        {
            m->tris[i] = m->tris[i + 1];
        }
        m->nt--;
        _mesh_rebuild_tris(m, m->prev_ts);
    }
}

static void _mesh_edit_modal(paradise_state_t *state, doc_buffer_t *buf, u32 anchor_row)
{
    if (!state || !buf || anchor_row >= buf->line_count)
    {
        return;
    }
    char name[64];
    u32 nv = 0;
    u32 nt = 0;
    if (!doc_parse_para_anchor(buf->lines[anchor_row], "@para:mesh3d ",
                            name, sizeof(name), &nv, &nt))
    {
        return;
    }
    if (nv == 0 || nv > 64) { nv = 8; }
    if (nt == 0 || nt > 64) { nt = 12; }

    static para_mesh_vert_t verts[64];
    static para_mesh_tri_t tris[64];
    memset(verts, 0, sizeof(verts));
    memset(tris, 0, sizeof(tris));
    doc_blob_read_bytes(buf, anchor_row, 0, (u8 *)verts, nv * (u32)sizeof(para_mesh_vert_t));
    doc_blob_read_bytes(buf, anchor_row, 1, (u8 *)tris, nt * (u32)sizeof(para_mesh_tri_t));

    static char v_labels[64][36];
    static const char *v_ptrs[64];
    static char t_labels[64][40];
    static const char *t_ptrs[64];

    uint16_t margin = UI_PAD * 2;
    uint16_t gap = UI_PAD;
    uint16_t col_w = 24 * UI_GLYPH_W;
    uint16_t modal_w = col_w * 2 + gap * 2 + margin * 2;
    uint16_t list_h = 6 * UI_ROW_H + 2 * UI_BORDER_WIDTH;
    uint16_t btn_h = (uint16_t)(UI_GLYPH_H + 2 * UI_PAD + 2);
    uint16_t client_h = (uint16_t)(margin + UI_GLYPH_H + gap + list_h + gap
                                   + 4 * (UI_GLYPH_H + gap + btn_h + gap)
                                   + btn_h + gap + btn_h + margin);

    window_t *modal = win_create_modal(modal_w, client_h, "Edit 3D Mesh");
    if (!modal || !modal->canvas)
    {
        if (modal) { win_modal_result(modal, 0); }
        return;
    }

    mesh_modal_t m;
    memset(&m, 0, sizeof(m));
    m.verts = verts;
    m.tris = tris;
    m.nv = nv;
    m.nt = nt;
    m.v_labels = v_labels;
    m.v_ptrs = v_ptrs;
    m.t_labels = t_labels;
    m.t_ptrs = t_ptrs;

    ui_panel_t panel;
    ui_widget_t lbl_v, lbl_vx, lbl_vy, lbl_vz;
    ui_widget_t lbl_t, lbl_ti0, lbl_ti1, lbl_ti2, lbl_tc;
    ui_widget_t btn_ok, btn_cancel;
    ui_panel_init(&panel, modal->canvas, 0xFF2D2D2D);

    int16_t lx = (int16_t)margin;
    int16_t rx = (int16_t)(margin + col_w + gap * 2);
    int16_t cy = (int16_t)margin;

    ui_label_init(&lbl_v, lx, cy, "Vertices:", 0xFFCCCCCC);
    ui_label_init(&lbl_t, rx, cy, "Triangles:", 0xFFCCCCCC);
    ui_panel_add(&panel, &lbl_v);
    ui_panel_add(&panel, &lbl_t);
    cy += (int16_t)(UI_GLYPH_H + gap);

    ui_listbox_init(&m.lb_v, lx, cy, col_w, list_h);
    m.lb_v.listbox.on_select = _mesh_on_vert_sel;
    m.lb_v.listbox.ctx = &m;
    ui_listbox_init(&m.lb_t, rx, cy, col_w, list_h);
    m.lb_t.listbox.on_select = _mesh_on_tri_sel;
    m.lb_t.listbox.ctx = &m;
    ui_panel_add(&panel, &m.lb_v);
    ui_panel_add(&panel, &m.lb_t);
    cy += (int16_t)(list_h + gap);

    int16_t vy = cy;
    _modal_add_field(&panel, &lbl_vx, &m.in_vx, lx, &vy, col_w, 12, gap, btn_h, "X:", (0));
    _modal_add_field(&panel, &lbl_vy, &m.in_vy, lx, &vy, col_w, 12, gap, btn_h, "Y:", (0));
    _modal_add_field(&panel, &lbl_vz, &m.in_vz, lx, &vy, col_w, 12, gap, btn_h, "Z:", (0));

    int16_t ty = cy;
    _modal_add_field(&panel, &lbl_ti0, &m.in_ti0, rx, &ty, col_w, 8, gap, btn_h, "i0:", (0));
    _modal_add_field(&panel, &lbl_ti1, &m.in_ti1, rx, &ty, col_w, 8, gap, btn_h, "i1:", (0));
    _modal_add_field(&panel, &lbl_ti2, &m.in_ti2, rx, &ty, col_w, 8, gap, btn_h, "i2:", (0));
    _modal_add_field(&panel, &lbl_tc, &m.in_tc, rx, &ty, col_w, 12, gap, btn_h, "Color (hex ARGB):", (0));

    int16_t act_y = (int16_t)(modal->canvas->h - margin - 2 * btn_h - gap);
    uint16_t sbw = (uint16_t)((col_w - 2 * gap) / 3);
    ui_button_init(&m.btn_v_upd, lx, act_y, sbw, btn_h, "SetV", _mesh_btn_click, &m);
    ui_button_init(&m.btn_v_add, lx + (int16_t)(sbw + gap), act_y, sbw, btn_h, "AddV", _mesh_btn_click, &m);
    ui_button_init(&m.btn_v_del, lx + (int16_t)(2 * (sbw + gap)), act_y, sbw, btn_h, "DelV", _mesh_btn_click, &m);
    ui_button_init(&m.btn_t_upd, rx, act_y, sbw, btn_h, "SetT", _mesh_btn_click, &m);
    ui_button_init(&m.btn_t_add, rx + (int16_t)(sbw + gap), act_y, sbw, btn_h, "AddT", _mesh_btn_click, &m);
    ui_button_init(&m.btn_t_del, rx + (int16_t)(2 * (sbw + gap)), act_y, sbw, btn_h, "DelT", _mesh_btn_click, &m);
    ui_panel_add(&panel, &m.btn_v_upd);
    ui_panel_add(&panel, &m.btn_v_add);
    ui_panel_add(&panel, &m.btn_v_del);
    ui_panel_add(&panel, &m.btn_t_upd);
    ui_panel_add(&panel, &m.btn_t_add);
    ui_panel_add(&panel, &m.btn_t_del);

    _modal_add_ok_cancel(&panel, modal->canvas, &btn_ok, &btn_cancel,
                         margin, gap, (uint16_t)(8 * UI_GLYPH_W), btn_h, "Apply", &m.ctx);

    _mesh_rebuild_verts(&m, 0);
    _mesh_rebuild_tris(&m, 0);
    _mesh_sync_vert_inputs(&m, 0);
    _mesh_sync_tri_inputs(&m, 0);

    _modal_run_simple(modal, state->editor_window, &panel, &m.ctx, false);

    if (!m.ctx.ok)
    {
        return;
    }

    _asset_delete_span(state, buf, anchor_row);
    u32 ins = anchor_row;
    doc_emit_mesh_block(state, buf, &ins, name, m.nv, m.nt, verts, tris);
    _asset_finish_edit(state, buf, anchor_row);
}

static void _seamesh_edit_modal(paradise_state_t *state, doc_buffer_t *buf, u32 anchor_row)
{
    if (!state || !buf || anchor_row >= buf->line_count)
    {
        return;
    }
    char name[64];
    u32 nt = 0;
    if (!doc_parse_para_anchor(buf->lines[anchor_row], "@para:seamesh ", name, sizeof(name), &nt, (0)) || nt == 0)
    {
        return;
    }
    if (nt > 2048u) { nt = 2048u; }

    u32 want_bytes = nt * (u32)sizeof(doc_sea_tri_t);
    doc_sea_mesh_t sm;
    memset(&sm, 0, sizeof(sm));
    sm.tris = (doc_sea_tri_t *)calloc(nt, sizeof(doc_sea_tri_t));
    if (!sm.tris) { return; }
    sm.tri_count = nt;
    sm.tri_cap = nt;
    sm.ext = (0);
    if (doc_blob_read_bytes(buf, anchor_row, 0, (u8 *)sm.tris, want_bytes) != want_bytes)
    {
        free(sm.tris);
        snprintf(state->status_msg, sizeof(state->status_msg),
                 "SeaMesh '%s' blob is corrupt or truncated", name);
        state->render_dirty = true;
        return;
    }

    plug_desc_t *pd = plug_find("model_editor");
    if (pd && plug_run_modal_c(pd, &sm, PLUG_ASSET_MESH, (0), "Sea Model Editor (Voxel+PS1)") > 0 &&
        sm.tris && sm.tri_count > 0)
    {
        _asset_delete_span(state, buf, anchor_row);
        u32 ins = anchor_row;
        doc_emit_seamesh_block(state, buf, &ins, name, &sm);
        _asset_finish_edit(state, buf, anchor_row);
    }
    if (sm.tris) { free(sm.tris); }
}

static void _asset_link_edit_modal(paradise_state_t *state, doc_buffer_t *buf, u32 anchor_row)
{
    if (!state || !buf || anchor_row >= buf->line_count)
    {
        return;
    }
    char kind[24], name[64], path[FILE_BROWSER_PATH_MAX];
    if (!doc_parse_asset_anchor(buf->lines[anchor_row], kind, sizeof(kind),
                                name, sizeof(name), path, sizeof(path)))
    {
        return;
    }
    const char *pname = "model_editor";
    if (strcmp(kind, "tex") == 0 || strcmp(kind, "sprite") == 0 || strcmp(kind, "bmp") == 0)
    {
        pname = "sprite_editor";
    }
    else if (strcmp(kind, "wav") == 0 || strcmp(kind, "sound") == 0 || strcmp(kind, "audio") == 0)
    {
        pname = "wav_editor";
    }
    plug_desc_t *pd = plug_find(pname);
    if (pd)
    {
        plug_run_modal_c(pd, path, PLUG_ASSET_PATH, (0), name);
    }
}

static bool _drawer_handle_mouse(paradise_state_t *state, doc_buffer_t *buf,
                                 canvas_t *cvs, u32 doc_row, u32 grid_row,
                                 i32 subrow, i32 client_x, i32 client_y,
                                 u8 btn, u8 mods)
{
    if (!state || !buf || doc_row >= buf->line_count)
    {
        return false;
    }
    ed_line_t *ln = buf->lines[doc_row];
    if (!ln || ln->drawer_kind == ED_DRAWER_NONE || ln->drawer_collapsed)
    {
        return false;
    }
    u32 text_start_row = (state->menu_bar.menu_count > 0) ? 1 : 0;
    u32 rel_row = (grid_row >= text_start_row) ? (grid_row - text_start_row) : 0;
    i32 dr_x = 0, dr_y = 0, dr_w = 0, dr_h = 0;
    _drawer_box_bounds(state, cvs, rel_row, subrow, ln->drawer_rows,
                       &dr_x, &dr_y, &dr_w, &dr_h);

    i32 lx = client_x - dr_x;
    i32 ly = client_y - dr_y;
    if (lx < 0 || ly < 0 || lx >= dr_w || ly >= dr_h)
    {
        return false;
    }

    i32 btn_x = dr_w - (i32)(4 * FONT_CELL_W) - 4;
    i32 edit_x = btn_x - (i32)(7 * FONT_CELL_W) - 4;
    if (btn == 0 && ly >= 0 && ly <= (i32)FONT_CELL_H + 4 && lx >= btn_x)
    {
        ln->drawer_collapsed = 1;
        return true;
    }
    if (btn == 0 && ly >= 0 && ly <= (i32)FONT_CELL_H + 4
        && lx >= edit_x && lx < btn_x)
    {
        if (ln->drawer_kind == ED_DRAWER_SPRITE)
        {
            _sprite_edit_modal(state, buf, doc_row);
        }
        else if (ln->drawer_kind == ED_DRAWER_MESH3D)
        {
            _mesh_edit_modal(state, buf, doc_row);
        }
        else if (ln->drawer_kind == ED_DRAWER_WAVEFORM)
        {
            _wave_edit_modal(state, buf, doc_row);
        }
        else if (ln->drawer_kind == ED_DRAWER_SEA_MESH)
        {
            _seamesh_edit_modal(state, buf, doc_row);
        }
        else if (ln->drawer_kind == ED_DRAWER_ASSET)
        {
            _asset_link_edit_modal(state, buf, doc_row);
        }
        return true;
    }

    if (ln->drawer_kind == ED_DRAWER_SPRITE)
    {
        _drawer_handle_sprite_at(state, buf, doc_row, lx, ly, dr_w, dr_h, btn, mods, false);
        if (btn == 0 && !(mods & MOD_ALT))
        {
            state->drawer_drag_active = true;
            state->drawer_drag_kind = ED_DRAWER_SPRITE;
            state->drawer_drag_row = doc_row;
            state->drawer_drag_last_x = client_x;
            state->drawer_drag_last_y = client_y;
        }
        return true;
    }

    if ((ln->drawer_kind == ED_DRAWER_MESH3D || ln->drawer_kind == ED_DRAWER_SEA_MESH) && btn == 0)
    {
        state->drawer_drag_active = true;
        state->drawer_drag_kind = ln->drawer_kind;
        state->drawer_drag_row = doc_row;
        state->drawer_drag_last_x = client_x;
        state->drawer_drag_last_y = client_y;
        return true;
    }

    if (ln->drawer_kind == ED_DRAWER_WAVEFORM && btn == 0)
    {
        if (_drawer_handle_wave_at(state, buf, doc_row, lx, ly, dr_w, dr_h))
        {
            state->drawer_drag_active = true;
            state->drawer_drag_kind = ED_DRAWER_WAVEFORM;
            state->drawer_drag_row = doc_row;
            state->drawer_drag_last_x = client_x;
            state->drawer_drag_last_y = client_y;
        }
        return true;
    }

    return true;
}

static void _drawer_handle_drag(paradise_state_t *state, doc_buffer_t *buf,
                                canvas_t *cvs, i32 client_x, i32 client_y)
{
    if (!state || !state->drawer_drag_active || !buf)
    {
        return;
    }
    u32 doc_row = state->drawer_drag_row;
    if (doc_row >= buf->line_count || !buf->lines[doc_row])
    {
        state->drawer_drag_active = false;
        return;
    }

    if (state->drawer_drag_kind == ED_DRAWER_MESH3D ||
        state->drawer_drag_kind == ED_DRAWER_SEA_MESH)
    {
        i32 dx = client_x - state->drawer_drag_last_x;
        i32 dy = client_y - state->drawer_drag_last_y;
        u32 slot = _mesh_state_slot(state, buf->lines[doc_row]->asset_id);
        state->mesh_yaws[slot] = (i16)((state->mesh_yaws[slot] + dx) & 255);
        state->mesh_pitches[slot] = (i16)((state->mesh_pitches[slot] + dy) & 255);
        state->drawer_drag_last_x = client_x;
        state->drawer_drag_last_y = client_y;
        return;
    }

    if (state->drawer_drag_kind == ED_DRAWER_SPRITE ||
        state->drawer_drag_kind == ED_DRAWER_WAVEFORM)
    {
        i32 rel_row = (i32)_doc_row_to_vrow(buf, doc_row) - (i32)buf->scroll_top + 1;
        i32 dr_x = 0, dr_y = 0, dr_w = 0, dr_h = 0;
        _drawer_box_bounds(state, cvs, (u32)rel_row, 0,
                           buf->lines[doc_row]->drawer_rows,
                           &dr_x, &dr_y, &dr_w, &dr_h);
        if (state->drawer_drag_kind == ED_DRAWER_SPRITE)
        {
            _drawer_handle_sprite_at(state, buf, doc_row,
                                     client_x - dr_x, client_y - dr_y,
                                     dr_w, dr_h, 0, 0, true);
        }
        else
        {
            _drawer_handle_wave_at(state, buf, doc_row,
                                   client_x - dr_x, client_y - dr_y,
                                   dr_w, dr_h);
        }
    }
}

static bool _drawer_handle_scroll(paradise_state_t *state, doc_buffer_t *buf,
                                  canvas_t *cvs, i8 delta)
{
    if (!state || !buf || !cvs || state->last_mouse_x < 0 || state->last_mouse_y < 0)
    {
        return false;
    }
    u32 text_start_row = (state->menu_bar.menu_count > 0) ? 1 : 0;
    u32 vis_rows = _calc_vis_rows(state, cvs);
    u32 grid_row = (u32)state->last_mouse_y / FONT_CELL_H;
    if (grid_row < text_start_row || grid_row >= text_start_row + vis_rows)
    {
        return false;
    }
    u32 hit_row = 0;
    i32 subrow = -1;
    _viewport_row_to_doc(state, buf, cvs, grid_row, &hit_row, &subrow);
    if (subrow >= 0 && hit_row < buf->line_count && buf->lines[hit_row]
        && (buf->lines[hit_row]->drawer_kind == ED_DRAWER_MESH3D ||
            buf->lines[hit_row]->drawer_kind == ED_DRAWER_SEA_MESH))
    {
        u32 slot = _mesh_state_slot(state, buf->lines[hit_row]->asset_id);
        i32 z = (i32)state->mesh_zooms[slot] + (i32)delta * 24;
        if (z < 64)
        {
            z = 64;
        }
        if (z > 1024)
        {
            z = 1024;
        }
        state->mesh_zooms[slot] = (i16)z;
        return true;
    }
    return false;
}

/* ---- Ctrl+R asset creator modal & doc insertion helpers ---- */

bool doc_insert_line_at(void *context, doc_buffer_t *buf,
                                u32 row, const char *text)
{
    paradise_state_t *state = context;
    if (!buf || !text)
    {
        return false;
    }
    if (row > buf->line_count)
    {
        row = buf->line_count;
    }
    u32 len = (u32)strlen(text);
    ed_line_t *ln = ed_line_create(len < ED_LINE_INIT_CAP ? ED_LINE_INIT_CAP : len + 1);
    if (!ln)
    {
        return false;
    }
    if (len > 0)
    {
        memcpy(ln->text, text, len);
        ln->len = len;
    }
    _doc_ensure_lines_cap(buf, buf->line_count + 1);
    if (buf->line_count == buf->line_cap) { ed_line_destroy(ln); return false; }
    for (u32 i = buf->line_count; i > row; i--)
    {
        buf->lines[i] = buf->lines[i - 1];
    }
    buf->lines[row] = ln;
    buf->line_count++;
    if (buf->cursor_row >= row)
    {
        buf->cursor_row++;
    }
    if (state)
    {
        _bp_shift_buf(state, buf, row, +1);
    }
    buf->modified = 1;
    return true;
}

static bool _doc_has_assets_include(const doc_buffer_t *buf)
{
    if (!buf)
    {
        return false;
    }
    for (u32 r = 0; r < buf->line_count; r++)
    {
        if (buf->lines[r]
            && doc_str_contains_lit(buf->lines[r]->text, buf->lines[r]->len,
                                 "/lib/gfx/assets.mosl"))
        {
            return true;
        }
    }
    return false;
}

static bool _doc_name_in_use(const doc_buffer_t *buf, const char *name)
{
    if (!buf || !name || !name[0])
    {
        return false;
    }
    for (u32 r = 0; r < buf->line_count; r++)
    {
        if (buf->lines[r]
            && doc_str_contains_lit(buf->lines[r]->text, buf->lines[r]->len, name))
        {
            return true;
        }
    }
    return false;
}

static void _make_unique_asset_name(const doc_buffer_t *buf, const char *base,
                                    char *out, u32 out_cap)
{
    for (u32 n = 1; n < 999; n++)
    {
        snprintf(out, out_cap, "%s_%u", base, n);
        if (!_doc_name_in_use(buf, out))
        {
            return;
        }
    }
    snprintf(out, out_cap, "%s_1", base);
}

static bool _str_ends_with_ci(const char *str, const char *suffix)
{
    if (!str || !suffix)
    {
        return false;
    }
    size_t slen = strlen(str);
    size_t suflen = strlen(suffix);
    if (slen < suflen)
    {
        return false;
    }
    const char *p = str + (slen - suflen);
    for (size_t i = 0; i < suflen; i++)
    {
        char a = p[i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') { a = (char)(a + ('a' - 'A')); }
        if (b >= 'A' && b <= 'Z') { b = (char)(b + ('a' - 'A')); }
        if (a != b)
        {
            return false;
        }
    }
    return true;
}

static void _insert_asset_block(paradise_state_t *s, doc_buffer_t *buf,
                                i32 preset_kind, const char *asset_name)
{
    if (!s || !buf || !asset_name || !asset_name[0])
    {
        return;
    }

    char picked_link[FILE_BROWSER_PATH_MAX];
    picked_link[0] = '\0';
    if (preset_kind == 5)
    {
        plug_cfg_t bcfg;
        memset(&bcfg, 0, sizeof(bcfg));
        bcfg.size = sizeof(bcfg);
        bcfg.mode = PLUG_MODE_MODAL;
        bcfg.args = "mode=open;title=Link FPFS Asset";
        if (plug_invoke_by_name("browse", (0), PLUG_ASSET_NONE, (0), &bcfg, picked_link) <= 0 ||
            !picked_link[0])
        {
            return;
        }
    }

    if (preset_kind != 5 && !_doc_has_assets_include(buf))
    {
        doc_insert_line_at(s, buf, 0, "#include \"/lib/gfx/assets.mosl\"");
    }
    if (preset_kind == 4)
    {
        bool has_sea_mesh = false;
        for (u32 r = 0; r < buf->line_count; r++)
        {
            if (buf->lines[r] && doc_str_contains_lit(buf->lines[r]->text, buf->lines[r]->len, "/lib/sea/mesh.mosl"))
            {
                has_sea_mesh = true;
                break;
            }
        }
        if (!has_sea_mesh)
        {
            doc_insert_line_at(s, buf, 0, "#include \"/lib/sea/mesh.mosl\"");
        }
    }

    i32 end_row = -1;
    for (u32 r = 0; r < buf->line_count; r++)
    {
        if (buf->lines[r]
            && doc_str_contains_lit(buf->lines[r]->text, buf->lines[r]->len,
                                 "PARADISE_ASSETS_END"))
        {
            end_row = (i32)r;
            break;
        }
    }

    u32 ins_row = 0;
    if (end_row >= 0)
    {
        ins_row = (u32)end_row;
    }
    else
    {
        while (ins_row < buf->line_count && buf->lines[ins_row])
        {
            const char *t = buf->lines[ins_row]->text;
            u32 len = buf->lines[ins_row]->len;
            if (doc_str_contains_lit(t, len, "#include") || len == 0)
            {
                ins_row++;
                continue;
            }
            break;
        }
        doc_insert_line_at(s, buf, ins_row++, "/* === PARADISE_ASSETS_BEGIN === */");
        doc_insert_line_at(s, buf, ins_row,   "/* === PARADISE_ASSETS_END === */");
    }

    u32 anchor_row = ins_row;

    if (preset_kind == 0)
    {
        u32 max_w = _para_mosl_env_u32("PARA_MAX_SPRITE_W", 32, 4, 64);
        u32 max_h = _para_mosl_env_u32("PARA_MAX_SPRITE_H", 32, 4, 64);
        u32 sw = _para_mosl_env_u32("PARA_DEF_SPRITE_W", 16, 4, max_w);
        u32 sh = _para_mosl_env_u32("PARA_DEF_SPRITE_H", 16, 4, max_h);
        static u32 px[64 * 64];
        for (u32 y = 0; y < sh; y++)
        {
            for (u32 x = 0; x < sw; x++)
            {
                if (x == 0 || x == sw - 1 || y == 0 || y == sh - 1)
                {
                    px[y * sw + x] = 0xFF4EC9B0;
                }
                else if ((x == sw / 3 || x == (sw * 2) / 3) && y == sh / 3)
                {
                    px[y * sw + x] = 0xFFFFFFFF;
                }
                else if (y == (sh * 2) / 3 && x >= sw / 3 && x <= (sw * 2) / 3)
                {
                    px[y * sw + x] = 0xFFFFDD33;
                }
                else
                {
                    px[y * sw + x] = 0xFF264F78;
                }
            }
        }
        doc_emit_sprite_block(s, buf, &ins_row, asset_name, sw, sh, px);
    }
    else if (preset_kind == 1 || preset_kind == 2)
    {
        para_mesh_vert_t verts[8];
        para_mesh_tri_t tris[12];
        u32 nv = 0;
        u32 nt = 0;
        memset(verts, 0, sizeof(verts));
        memset(tris, 0, sizeof(tris));

        if (preset_kind == 1)
        {
            nv = 8;
            nt = 12;
            static const i16 cv[8][3] = {
                {-160, -160, -160}, { 160, -160, -160},
                { 160,  160, -160}, {-160,  160, -160},
                {-160, -160,  160}, { 160, -160,  160},
                { 160,  160,  160}, {-160,  160,  160},
            };
            static const u16 ct[12][3] = {
                {0, 1, 2}, {0, 2, 3}, {4, 6, 5}, {4, 7, 6},
                {0, 4, 5}, {0, 5, 1}, {2, 6, 7}, {2, 7, 3},
                {0, 3, 7}, {0, 7, 4}, {1, 5, 6}, {1, 6, 2},
            };
            static const u32 cc[6] = {
                0xFF3377CC, 0xFF44AA66, 0xFFCC5544,
                0xFFCCAA33, 0xFFAA44AA, 0xFF33AAAA,
            };
            for (u32 i = 0; i < 8; i++)
            {
                verts[i].x = cv[i][0];
                verts[i].y = cv[i][1];
                verts[i].z = cv[i][2];
            }
            for (u32 i = 0; i < 12; i++)
            {
                tris[i].i0 = ct[i][0];
                tris[i].i1 = ct[i][1];
                tris[i].i2 = ct[i][2];
                tris[i].color = cc[i / 2u];
            }
        }
        else
        {
            nv = 5;
            nt = 6;
            static const i16 pv[5][3] = {
                {-180, -140, -180}, { 180, -140, -180},
                { 180, -140,  180}, {-180, -140,  180},
                {   0,  190,    0},
            };
            static const u16 pt[6][3] = {
                {0, 1, 4}, {1, 2, 4}, {2, 3, 4}, {3, 0, 4},
                {0, 2, 1}, {0, 3, 2},
            };
            static const u32 pc[6] = {
                0xFFDD6644, 0xFF44BB77, 0xFF4488DD,
                0xFFDDAA33, 0xFF777777, 0xFF777777,
            };
            for (u32 i = 0; i < 5; i++)
            {
                verts[i].x = pv[i][0];
                verts[i].y = pv[i][1];
                verts[i].z = pv[i][2];
            }
            for (u32 i = 0; i < 6; i++)
            {
                tris[i].i0 = pt[i][0];
                tris[i].i1 = pt[i][1];
                tris[i].i2 = pt[i][2];
                tris[i].color = pc[i];
            }
        }

        doc_emit_mesh_block(s, buf, &ins_row, asset_name, nv, nt, verts, tris);
    }
    else if (preset_kind == 4)
    {
        /* Sea 3D Mesh (sea::mesh_t) starter cube in pure integer IEEE-754 f32 bits */
        static const i16 cv[8][3] = {
            {-128, 0, -128}, { 128, 0, -128}, { 128, 256, -128}, {-128, 256, -128},
            {-128, 0,  128}, { 128, 0,  128}, { 128, 256,  128}, {-128, 256,  128}
        };
        static const u16 ct[12][3] = {
            {4,5,6},{4,6,7}, {1,0,3},{1,3,2},
            {5,1,2},{5,2,6}, {0,4,7},{0,7,3},
            {7,6,2},{7,2,3}, {0,1,5},{0,5,4}
        };
        static const u32 cc[12] = {
            0xFF9E4738,0xFF9E4738, 0xFF8C7A6B,0xFF8C7A6B,
            0xFFDCA652,0xFFDCA652, 0xFF7A5230,0xFF7A5230,
            0xFF4282B8,0xFF4282B8, 0xFF4D8A46,0xFF4D8A46
        };
        doc_sea_tri_t tris[12];
        memset(tris, 0, sizeof(tris));
        for (u32 i = 0; i < 12; i++)
        {
            for (u32 a = 0; a < 3; a++)
            {
                tris[i].p0[a] = doc_q8_to_f32_bits(cv[ct[i][0]][a]);
                tris[i].p1[a] = doc_q8_to_f32_bits(cv[ct[i][1]][a]);
                tris[i].p2[a] = doc_q8_to_f32_bits(cv[ct[i][2]][a]);
            }
            tris[i].n[1]  = doc_q8_to_f32_bits(256);
            tris[i].color = cc[i];
        }
        doc_sea_mesh_t sm;
        memset(&sm, 0, sizeof(sm));
        sm.tris = tris;
        sm.tri_count = 12;
        sm.tri_cap = 12;
        sm.ext = (0);
        sm.bounds_min[0] = doc_q8_to_f32_bits(-128);
        sm.bounds_min[1] = doc_q8_to_f32_bits(0);
        sm.bounds_min[2] = doc_q8_to_f32_bits(-128);
        sm.bounds_max[0] = doc_q8_to_f32_bits(128);
        sm.bounds_max[1] = doc_q8_to_f32_bits(256);
        sm.bounds_max[2] = doc_q8_to_f32_bits(128);
        doc_emit_seamesh_block(s, buf, &ins_row, asset_name, &sm);
    }
    else if (preset_kind == 5)
    {
        const char *kind = "mesh";
        if (_str_ends_with_ci(picked_link, ".bmp") || _str_ends_with_ci(picked_link, ".spr"))
        {
            kind = "tex";
        }
        else if (_str_ends_with_ci(picked_link, ".wav"))
        {
            kind = "wav";
        }
        doc_emit_asset_link(s, buf, &ins_row, kind, asset_name, picked_link);
    }
    else
    {
        i16 samp[64];
        for (u32 i = 0; i < 64; i++)
        {
            samp[i] = (i16)((doc_sin_q8((i32)(i * 4u)) * 28000) / 256);
        }
        doc_emit_wave_block(s, buf, &ins_row, asset_name, 64, samp);
    }

    _doc_refresh_assets_buf(buf, s->asset_region_raw_open);
    if (anchor_row < buf->line_count)
    {
        buf->cursor_row = anchor_row;
        buf->cursor_col = 0;
        if (buf->lines[anchor_row])
        {
            buf->lines[anchor_row]->drawer_collapsed = 0;
        }
    }
    _update_title(s, buf);
}

/* ---- living-asset line guards -------------------------------------- */

/* anchor row of the asset that owns `row` (or row itself if not an asset) */
static u32 _asset_anchor_row(const doc_buffer_t *buf, u32 row)
{
    while (row > 0 && buf->lines[row] && buf->lines[row]->drawer_kind == ED_DRAWER_NONE
           && buf->lines[row]->asset_id != 0
           && buf->lines[row - 1] && buf->lines[row - 1]->asset_id == buf->lines[row]->asset_id)
    {
        row--;
    }
    return row;
}

/* true when the line is an asset anchor tag or a (folded) asset body line:
   editing those by hand destroys the asset, so the editor redirects. */
static bool _line_is_asset(const doc_buffer_t *buf, u32 row)
{
    if (!buf || row >= buf->line_count || !buf->lines[row])
    {
        return false;
    }
    return buf->lines[row]->drawer_kind != ED_DRAWER_NONE
        || (buf->lines[row]->asset_id != 0 && buf->lines[row]->fold_hidden);
}

static bool _line_is_assets_marker(const doc_buffer_t *buf, u32 row)
{
    if (!buf || row >= buf->line_count || !buf->lines[row])
    {
        return false;
    }
    ed_line_t *ln = buf->lines[row];
    return doc_str_contains_lit(ln->text, ln->len, "PARADISE_ASSETS_BEGIN")
        || doc_str_contains_lit(ln->text, ln->len, "PARADISE_ASSETS_END");
}

static bool _line_is_protected_asset(const doc_buffer_t *buf, u32 row)
{
    return _line_is_asset(buf, row) || _line_is_assets_marker(buf, row);
}

/* put the caret on a fresh blank line directly below the asset block
   (stepping past PARADISE_ASSETS_END when at the end of the assets region) */
static void _asset_cursor_below(paradise_state_t *s, doc_buffer_t *buf)
{
    u32 row = buf->cursor_row;
    u32 next;
    if (row < buf->line_count && buf->lines[row]
        && doc_str_contains_lit(buf->lines[row]->text, buf->lines[row]->len,
                             "PARADISE_ASSETS_BEGIN"))
    {
        next = row;
    }
    else if (row < buf->line_count && buf->lines[row]
             && doc_str_contains_lit(buf->lines[row]->text, buf->lines[row]->len,
                                  "PARADISE_ASSETS_END"))
    {
        next = row + 1;
    }
    else
    {
        u32 anchor = _asset_anchor_row(buf, row);
        u32 end_row = _asset_find_end_row(buf, anchor);
        next = end_row + 1;
        if (next < buf->line_count && buf->lines[next]
            && doc_str_contains_lit(buf->lines[next]->text, buf->lines[next]->len,
                                 "PARADISE_ASSETS_END"))
        {
            next++;
        }
    }

    bool reuse = next < buf->line_count && buf->lines[next]
              && buf->lines[next]->len == 0 && buf->lines[next]->asset_id == 0
              && buf->lines[next]->drawer_kind == ED_DRAWER_NONE
              && !_line_is_assets_marker(buf, next);
    if (!reuse)
    {
        doc_insert_line_at(s, buf, next, "");
    }
    buf->cursor_row = next;
    buf->cursor_col = 0;
    doc_sel_clear(buf);
}

static void _asset_delete_block(paradise_state_t *s, doc_buffer_t *buf)
{
    u32 anchor = _asset_anchor_row(buf, buf->cursor_row);
    u32 end_row = _asset_find_end_row(buf, anchor);
    for (u32 r = end_row + 1; r > anchor; r--)
    {
        if (!_doc_delete_line_at(s, buf, r - 1))
        {
            break;
        }
    }
    if (buf->cursor_row >= buf->line_count)
    {
        buf->cursor_row = buf->line_count - 1;
    }
    buf->cursor_col = 0;
    doc_sel_clear(buf);
}

typedef struct {
    doc_buffer_t *buf;
    ui_widget_t  *input;
    char         *def_name;
    u32           def_cap;
    i16           prev_sel;
} ctrl_r_sel_ctx_t;

static void _ctrl_r_on_select(ui_widget_t *w, void *ctx)
{
    ctrl_r_sel_ctx_t *rc = (ctrl_r_sel_ctx_t *)ctx;
    i16 cur_sel = ui_listbox_get_selected(w);
    if (rc && cur_sel != rc->prev_sel && cur_sel >= 0)
    {
        rc->prev_sel = cur_sel;
        const char *base = (cur_sel == 0) ? "spr"
                         : (cur_sel == 3) ? "wave"
                         : (cur_sel == 4) ? "seamesh"
                         : (cur_sel == 5) ? "asset" : "mesh";
        _make_unique_asset_name(rc->buf, base, rc->def_name, rc->def_cap);
        ui_textinput_set_text(rc->input, rc->def_name);
    }
}

static void _ctrl_r_modal(paradise_state_t *s, doc_buffer_t *buf)
{
    if (!s || !buf || !s->editor_window || !s->editor_window->canvas)
    {
        return;
    }

    static const char *presets[6] = {
        "2D Sprite (16x16 ARGB)",
        "3D Mesh (Q8.8 Cube)",
        "3D Mesh (Q8.8 Pyramid)",
        "Waveform (64 x i16)",
        "Sea 3D Mesh (sea::mesh_t)",
        "Link FPFS Asset (@para:asset)",
    };

    uint16_t margin = UI_PAD * 2;
    uint16_t gap = UI_PAD;
    uint16_t inner_w = 34 * UI_GLYPH_W;
    uint16_t list_h = 6 * UI_ROW_H + 2 * UI_BORDER_WIDTH;
    uint16_t btn_h = (uint16_t)(UI_GLYPH_H + 2 * UI_PAD + 2);
    uint16_t modal_w = inner_w + 2 * margin;
    uint16_t client_h = (uint16_t)(margin + UI_GLYPH_H + gap + list_h + gap
                                   + UI_GLYPH_H + gap + btn_h + gap + btn_h + margin);

    window_t *modal = win_create_modal(modal_w, client_h, "Insert Living Asset");
    if (!modal || !modal->canvas)
    {
        if (modal) { win_modal_result(modal, 0); }
        return;
    }

    goto_line_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    ui_panel_t panel;
    ui_widget_t lbl_type, listbox, lbl_name, input, btn_ok, btn_cancel;
    char def_name[48];
    _make_unique_asset_name(buf, "spr", def_name, sizeof(def_name));

    ctrl_r_sel_ctx_t sel_ctx = { buf, &input, def_name, sizeof(def_name), 0 };

    ui_panel_init(&panel, modal->canvas, 0xFF2D2D2D);
    int16_t cy = (int16_t)margin;

    ui_label_init(&lbl_type, (int16_t)margin, cy, "Asset Type:", 0xFFCCCCCC);
    ui_panel_add(&panel, &lbl_type);
    cy += (int16_t)(UI_GLYPH_H + gap);

    ui_listbox_init(&listbox, (int16_t)margin, cy, inner_w, list_h);
    ui_listbox_set_items(&listbox, presets, 6);
    listbox.listbox.on_select = _ctrl_r_on_select;
    listbox.listbox.ctx = &sel_ctx;
    ui_panel_add(&panel, &listbox);
    cy += (int16_t)(list_h + gap);

    _modal_add_field(&panel, &lbl_name, &input, (int16_t)margin, &cy,
                     inner_w, 32, gap, btn_h, "Variable Name:", def_name);
    _modal_add_ok_cancel(&panel, modal->canvas, &btn_ok, &btn_cancel,
                         margin, gap, (uint16_t)(8 * UI_GLYPH_W), btn_h, "Insert", &ctx);

    _modal_run_simple(modal, s->editor_window, &panel, &ctx, true);

    if (ctx.ok)
    {
        i16 chosen = ui_listbox_get_selected(&listbox);
        if (chosen >= 0)
        {
            char final_name[48];
            const char *raw_name = ui_textinput_get_text(&input);
            strncpy(final_name, (raw_name && raw_name[0]) ? raw_name : def_name,
                    sizeof(final_name) - 1);
            final_name[sizeof(final_name) - 1] = '\0';
            _insert_asset_block(s, buf, (i32)chosen, final_name);
        }
    }
}

/* ---- Comment Action Chips ([Open: ...], [Run: ...], [Msg: ...]) ---- */

static void _output_append_char(paradise_state_t *ps, char c)
{
    if (!ps || c == '\r')
    {
        return;
    }
    if (ps->output_len + 1 < PARA_OUTPUT_CAP)
    {
        ps->output_buf[ps->output_len++] = c;
        ps->output_buf[ps->output_len] = '\0';
    }
    else
    {
        memmove(ps->output_buf, ps->output_buf + 512, PARA_OUTPUT_CAP - 512);
        ps->output_len = PARA_OUTPUT_CAP - 512;
        ps->output_buf[ps->output_len - 1] = c;
        ps->output_buf[ps->output_len] = '\0';
    }
    ps->output_dirty = true;
}

static void _output_append_str(paradise_state_t *ps, const char *s)
{
    if (!ps || !s)
    {
        return;
    }
    while (*s)
    {
        _output_append_char(ps, *s++);
    }
}

static u32 _output_split_lines(paradise_state_t *state, u32 *line_starts, u32 max_lines)
{
    u32 nlines = 0;
    if (state && state->output_len > 0 && max_lines > 0)
    {
        line_starts[nlines++] = 0;
        for (u32 i = 0; i < state->output_len && nlines < max_lines; i++)
        {
            if (state->output_buf[i] == '\n' && i + 1 < state->output_len)
            {
                line_starts[nlines++] = i + 1;
            }
        }
    }
    return nlines;
}

static void _run_chip_put_char(char c)
{
    task_t *self = task_current();
    paradise_state_t *ps = (self && self->parent)
                         ? (paradise_state_t *)self->parent->proc_data : (0);
    if (!ps)
    {
        return;
    }
    _output_append_char(ps, c);
    if (self && self->parent)
    {
        task_wake(self->parent);
    }
}

static void _run_chip_entry(void)
{
    task_t *self = task_current();
    paradise_state_t *ps = (self && self->parent)
                         ? (paradise_state_t *)self->parent->proc_data : (0);
    if (!ps)
    {
        return;
    }

    char cmd[256];
    strncpy(cmd, ps->run_chip_cmd, sizeof(cmd) - 1);
    cmd[sizeof(cmd) - 1] = '\0';

    self->sink[TASK_CHAN_OUT].emit = _run_chip_put_char;
    self->sink[TASK_CHAN_ERR].emit = _run_chip_put_char;

    fpfs_dirent_t ent;
    if (cmd[0] && fpfs_resolve_path(cmd, self->cwd_lba, self->cwd_secs, &ent) == 0
        && !(ent.flags & FPFS_FLAG_DIR) && ent.size > 0 && ent.size <= 64u * 1024u)
    {
        lang_compile_file(cmd, LANG_CF_SILENT);
    }
    else if (cmd[0])
    {
        char expr[280];
        u32 len = (u32)strlen(cmd);
        bool has_term = (len > 0 && (cmd[len - 1] == ';' || cmd[len - 1] == '}'));
        if (has_term)
        {
            snprintf(expr, sizeof(expr), "%s\n", cmd);
        }
        else
        {
            snprintf(expr, sizeof(expr), "%s;\n", cmd);
        }
        compiler_entry(self, expr, "chip");
    }

    ps->run_chip_running = false;
    ps->output_dirty = true;
    if (self && self->parent)
    {
        task_wake(self->parent);
    }
}

static bool _output_panel_bounds(paradise_state_t *state, canvas_t *cvs,
                                 u32 *out_start_row, u32 *out_oh)
{
    if (!state || !state->output_panel_open || !cvs)
    {
        return false;
    }
    u32 total_rows = cvs->h / FONT_CELL_H;
    u32 oh = _output_panel_height(state, cvs);
    bool show_dbg = (state->debug_stopped_line > 0
                     && _tab_is_debug_active(state, state->active_buf));
    u32 dbg_h = show_dbg ? _dbg_panel_height(cvs) : 0;
    u32 bottom_reserved = (dbg_h > 0) ? dbg_h : 1;
    if (oh == 0 || total_rows <= oh + bottom_reserved)
    {
        return false;
    }
    *out_start_row = total_rows - bottom_reserved - oh;
    *out_oh = oh;
    return true;
}

static u32 _output_line_end(const paradise_state_t *state, u32 start)
{
    u32 end = start;
    while (end < state->output_len && state->output_buf[end] != '\n')
    {
        end++;
    }
    return end;
}

static void _output_panel_render(paradise_state_t *state, canvas_t *cvs)
{
    u32 start_row = 0;
    u32 oh = 0;
    if (!_output_panel_bounds(state, cvs, &start_row, &oh))
    {
        return;
    }
    u32 vis_cols = cvs->w / FONT_CELL_W;

    color_t bg = 0xFF141E1A;
    color_t hdr_bg = 0xFF1E322A;
    for (u32 r = start_row; r < start_row + oh; r++)
    {
        color_t rbg = (r == start_row) ? hdr_bg : bg;
        for (u32 c = 0; c < vis_cols; c++)
        {
            canvas_glyph(cvs, c, r, ' ', rbg, rbg);
        }
    }

    char hdr[128];
    snprintf(hdr, sizeof(hdr), "-- Output: %s %s[Esc to close] --",
             state->run_chip_cmd,
             state->run_chip_running ? "(running) " : "");
    for (u32 c = 0; hdr[c] && c + 1 < vis_cols; c++)
    {
        canvas_glyph(cvs, c + 1, start_row, (u8)hdr[c], 0xFF66DD99, hdr_bg);
    }

    u32 body_rows = oh - 1;
    u32 line_starts[64];
    u32 nlines = _output_split_lines(state, line_starts, 64);
    u32 first_line = (nlines > body_rows) ? (nlines - body_rows) : 0;
    for (u32 li = first_line; li < nlines; li++)
    {
        u32 row = start_row + 1 + (li - first_line);
        u32 p = line_starts[li];
        u32 end = _output_line_end(state, p);
        bool is_err = doc_str_contains_lit(state->output_buf + p, end - p, "error:")
                   || doc_str_contains_lit(state->output_buf + p, end - p, "runtime exception");
        color_t fg = is_err ? 0xFFFF7777 : 0xFFCCCCCC;
        u32 col = 1;
        while (p < end && col + 1 < vis_cols)
        {
            u8 ch = (u8)state->output_buf[p++];
            if (ch < 0x20 || ch > 0x7E)
            {
                ch = ' ';
            }
            canvas_glyph(cvs, col++, row, ch, fg, bg);
        }
    }
    canvas_present(cvs);
}

static bool _output_panel_handle_click(paradise_state_t *state, doc_buffer_t *buf,
                                       canvas_t *cvs, u32 click_grid,
                                       u32 click_col, u32 vis_rows)
{
    u32 start_row = 0;
    u32 oh = 0;
    if (!_output_panel_bounds(state, cvs, &start_row, &oh))
    {
        return false;
    }
    if (click_grid < start_row || click_grid >= start_row + oh)
    {
        return false;
    }
    if (click_grid == start_row)
    {
        u32 hdr_len = (u32)strlen("-- Output:  [Esc to close] --")
                    + (u32)strlen(state->run_chip_cmd);
        if (click_col + 18 >= hdr_len)
        {
            state->output_panel_open = false;
            state->render_dirty = true;
        }
        return true;
    }

    u32 body_rows = oh - 1;
    u32 line_starts[64];
    u32 nlines = _output_split_lines(state, line_starts, 64);
    u32 first_line = (nlines > body_rows) ? (nlines - body_rows) : 0;
    u32 li = first_line + (click_grid - start_row - 1);
    if (li >= nlines)
    {
        return true;
    }

    u32 p = line_starts[li];
    u32 end = _output_line_end(state, p);
    /* Parse "<file>:<line>: ..." */
    u32 len = end - p;
    char path[256];
    for (u32 i = 0; i < len && i < sizeof(path) - 1; i++)
    {
        if (state->output_buf[p + i] == ':')
        {
            u32 j = i + 1;
            u32 lno = 0;
            while (j < len && state->output_buf[p + j] >= '0'
                   && state->output_buf[p + j] <= '9')
            {
                lno = lno * 10 + (u32)(state->output_buf[p + j] - '0');
                j++;
            }
            if (lno > 0 && j > i + 1)
            {
                memcpy(path, state->output_buf + p, i);
                path[i] = '\0';
                if (strcmp(path, "F5") == 0 || strcmp(path, "F4") == 0
                    || (buf && strcmp(path, buf->filename) == 0))
                {
                    if (state->active_buf)
                    {
                        doc_sel_clear(state->active_buf);
                        doc_cursor_goto_line(state->active_buf, lno, vis_rows);
                        state->scroll_ensure_dirty = true;
                        state->render_dirty = true;
                    }
                }
                else if (strcmp(path, "chip") != 0 && strcmp(path, "REPL") != 0)
                {
                    fpfs_dirent_t ent;
                    task_t *self = task_current();
                    if (self && fpfs_resolve_path(path, self->cwd_lba,
                                                  self->cwd_secs, &ent) == 0)
                    {
                        _para_open_file_at(state, path, lno, vis_rows);
                    }
                }
                return true;
            }
            break;
        }
        if (state->output_buf[p + i] == ' ')
        {
            break;
        }
    }
    return true;
}

static void _chip_execute(paradise_state_t *s, doc_buffer_t *buf,
                          const ed_line_t *ln, const para_chip_t *chip,
                          u32 vis_rows)
{
    if (!s || !buf || !ln || !chip || chip->pay_len == 0)
    {
        return;
    }

    char payload[256];
    u32 plen = chip->pay_len < sizeof(payload) - 1
             ? chip->pay_len : (sizeof(payload) - 1);
    memcpy(payload, ln->text + chip->pay_start, plen);
    payload[plen] = '\0';

    if (chip->kind == CHIP_ASSET)
    {
        for (u32 i=0;i<buf->line_count;++i)
        {
            ed_line_t *target=buf->lines[i];
            if (!target->drawer_kind) continue;
            char name[64];
            bool matched = false;
            if (target->drawer_kind == ED_DRAWER_ASSET)
            {
                char kind_tmp[24], path_tmp[FILE_BROWSER_PATH_MAX];
                matched = doc_parse_asset_anchor(target, kind_tmp, sizeof(kind_tmp),
                                                 name, sizeof(name),
                                                 path_tmp, sizeof(path_tmp));
            }
            else
            {
                const char *tag = target->drawer_kind == ED_DRAWER_WAVEFORM ? "@para:wave " :
                                  target->drawer_kind == ED_DRAWER_MESH3D   ? "@para:mesh3d " :
                                  target->drawer_kind == ED_DRAWER_SEA_MESH ? "@para:seamesh " :
                                                                              "@para:sprite ";
                matched = doc_parse_para_anchor(target, tag, name, sizeof(name), 0, 0);
            }
            if (!matched || strcmp(name, payload)) continue;
            buf->cursor_row=i;
            buf->cursor_col=0;
            target->drawer_collapsed=0;
            doc_scroll_ensure_visible(buf,vis_rows);
            s->render_dirty=true;
            dbg_printf("PARADISE:ASSET %s\r\n",name);
            return;
        }
        snprintf(s->status_msg,sizeof(s->status_msg),"Unknown asset %s",payload);
        return;
    }
    if (chip->kind == CHIP_OPEN)
    {
        i32 colon = -1;
        for (i32 i = (i32)plen - 1; i >= 0; i--)
        {
            if (payload[i] == ':')
            {
                colon = i;
                break;
            }
        }
        u32 target_line = 1;
        char path[256];
        if (colon > 0)
        {
            i64 ln_num = 1;
            if (_parse_i64_tok(payload + colon + 1, plen - (u32)colon - 1, &ln_num)
                && ln_num > 0)
            {
                target_line = (u32)ln_num;
            }
            memcpy(path, payload, (u32)colon);
            path[colon] = '\0';
        }
        else
        {
            strncpy(path, payload, sizeof(path) - 1);
            path[sizeof(path) - 1] = '\0';
        }

        if (_para_open_file_at(s, path, target_line, vis_rows))
        {
            snprintf(s->status_msg, sizeof(s->status_msg),
                     "Opened %s:%u", path, target_line);
        }
        return;
    }

    if (chip->kind == CHIP_SRC || chip->kind == CHIP_DOC || chip->kind == CHIP_SIG)
    {
        hash_table_t *ht = _active_symbol_ht(s);
        hash_entry_t *he = ht ? (hash_entry_t *)hash_find(payload, ht,
                            HTT_FUN | HTT_GLBL_VAR | HTT_CLASS) : (0);
        if (!he)
        {
            snprintf(s->status_msg, sizeof(s->status_msg),
                     "Symbol not found: %s", payload);
            return;
        }
        if (chip->kind == CHIP_DOC)
        {
            _symbol_info_name(s, payload);
            return;
        }
        if (chip->kind == CHIP_SIG)
        {
            if (he->type & HTT_FUN)
            {
                char sig[100];
                sig_render((hash_fun_t *)he, sig, sizeof(sig));
                snprintf(s->status_msg, sizeof(s->status_msg), "%s%s", payload, sig);
            }
            else if (he->type & HTT_CLASS)
            {
                snprintf(s->status_msg, sizeof(s->status_msg),
                         "struct %s (%u bytes)", payload,
                         (unsigned)((hash_class_t *)he)->size);
            }
            else
            {
                snprintf(s->status_msg, sizeof(s->status_msg), "global %s", payload);
            }
            return;
        }
        /* CHIP_SRC */
        if (he->src_line > 0 && he->src_file && he->src_file[0]
            && strcmp(he->src_file, "REPL") != 0
            && strcmp(he->src_file, "chip") != 0)
        {
            if (strcmp(he->src_file, "F5") == 0)
            {
                doc_sel_clear(buf);
                doc_cursor_goto_line(buf, he->src_line, vis_rows);
            }
            else
            {
                _para_open_file_at(s, he->src_file, he->src_line, vis_rows);
            }
            snprintf(s->status_msg, sizeof(s->status_msg),
                     "%s -> %s:%u", payload, he->src_file, he->src_line);
        }
        else
        {
            snprintf(s->status_msg, sizeof(s->status_msg),
                     "No MOSL source for %s", payload);
        }
        return;
    }

    if (chip->kind == CHIP_RUN)
    {
        task_t *old_chip = task_find_child(task_current(), "RunChip");
        if (old_chip)
        {
            task_kill(old_chip->id);
        }
        strncpy(s->run_chip_cmd, payload, sizeof(s->run_chip_cmd) - 1);
        s->run_chip_cmd[sizeof(s->run_chip_cmd) - 1] = '\0';
        s->output_len = 0;
        s->output_buf[0] = '\0';
        s->output_panel_open = true;
        s->output_dirty = true;
        s->run_chip_running = true;
        if (task_create("RunChip", _run_chip_entry) < 0)
        {
            s->run_chip_running = false;
            snprintf(s->output_buf, sizeof(s->output_buf),
                     "Failed to spawn RunChip task\n");
            s->output_len = (u32)strlen(s->output_buf);
        }
        return;
    }

    if (chip->kind == CHIP_MSG)
    {
        i32 comma = -1;
        for (u32 i = 0; i < plen; i++)
        {
            if (payload[i] == ',')
            {
                comma = (i32)i;
                break;
            }
        }
        i64 code = 0;
        i64 arg1 = 0;
        bool ok = false;
        if (comma >= 0)
        {
            ok = _parse_i64_tok(payload, (u32)comma, &code);
            if (ok)
            {
                _parse_i64_tok(payload + comma + 1, plen - (u32)comma - 1, &arg1);
            }
        }
        else
        {
            ok = _parse_i64_tok(payload, plen, &code);
        }

        task_t *child = task_find_child(task_current(), "F5-child");
        if (!ok)
        {
            snprintf(s->status_msg, sizeof(s->status_msg),
                     "Msg chip parse error: %s", payload);
        }
        else if (!child)
        {
            snprintf(s->status_msg, sizeof(s->status_msg),
                     "Msg chip: no active F4/F5 child");
        }
        else
        {
            msg_post(child, (int64_t)code, (int64_t)arg1, 0);
            snprintf(s->status_msg, sizeof(s->status_msg),
                     "Posted msg(%lld, %lld) to F5-child",
                     (long long)code, (long long)arg1);
        }
    }
}

static void _tabs_render(paradise_state_t *s, canvas_t *cvs, u32 vis_cols)
{
    if (!s || !cvs)
    {
        return;
    }
    u32 col = 2;
    if (s->menu_bar.menu_count > 0)
    {
        menu_t *last = &s->menu_bar.menus[s->menu_bar.menu_count - 1];
        col = (u32)last->x_offset + (u32)last->label_width + 2;
    }
    u32 max_lbl = (s->tab_count > 4) ? 10 : 14;
    for (u8 i = 0; i < PARA_MAX_TABS; i++)
    {
        s->tab_x0[i] = 0;
        s->tab_x1[i] = 0;
    }
    s->tab_plus_x0 = 0;
    s->tab_plus_x1 = 0;

    for (u8 i = 0; i < s->tab_count; i++)
    {
        doc_buffer_t *tb = s->tabs[i].buf;
        if (!tb || col + 4 >= vis_cols)
        {
            continue;
        }
        const char *name = "untitled";
        if (tb->filename[0])
        {
            const char *sl = tb->filename;
            for (const char *p = tb->filename; *p; p++)
            {
                if (*p == '/')
                {
                    sl = p + 1;
                }
            }
            if (*sl)
            {
                name = sl;
            }
        }
        char lbl[20];
        u32 len = 0;
        if (tb->modified)
        {
            lbl[len++] = '*';
        }
        while (*name && len < max_lbl)
        {
            lbl[len++] = *name++;
        }
        lbl[len] = '\0';

        bool act = (i == s->active_tab);
        color_t fg = act ? COL_WHITE : 0xFFBBBBBB;
        color_t bg = act ? 0xFF2D5580 : 0xFF2B2B2B;
        s->tab_x0[i] = (u16)col;
        canvas_glyph(cvs, col++, 0, ' ', fg, bg);
        for (u32 k = 0; k < len && col + 1 < vis_cols; k++)
        {
            canvas_glyph(cvs, col++, 0, (u8)lbl[k], fg, bg);
        }
        if (col < vis_cols)
        {
            canvas_glyph(cvs, col++, 0, ' ', fg, bg);
        }
        s->tab_x1[i] = (u16)col;
        col++;
    }

    if (s->tab_count < PARA_MAX_TABS && col + 3 <= vis_cols)
    {
        s->tab_plus_x0 = (u16)col;
        canvas_glyph(cvs, col++, 0, ' ', 0xFFDDDDDD, 0xFF333333);
        canvas_glyph(cvs, col++, 0, '+', 0xFFDDDDDD, 0xFF333333);
        canvas_glyph(cvs, col++, 0, ' ', 0xFFDDDDDD, 0xFF333333);
        s->tab_plus_x1 = (u16)col;
    }
}

static void _bar_emit(canvas_t *cvs, u32 *col, u32 max_col, u32 row,
                      const char *s, color_t fg, color_t bg)
{
    while (*s && *col < max_col)
    {
        canvas_glyph(cvs, (*col)++, row, (u8)*s++, fg, bg);
    }
}

static void _editor_render(doc_buffer_t *buf, canvas_t *canvas)
{
    paradise_state_t *state = (paradise_state_t *)task_current()->proc_data;
    u32 stop_line = (state && _tab_is_debug_active(state, buf))
                  ? state->debug_stopped_line : 0;
    u32 total_rows = (u32)(canvas->h / FONT_CELL_H);
    u32 vis_rows = _calc_vis_rows(state, canvas);
    u32 text_start_row = (state && state->menu_bar.menu_count > 0) ? 1 : 0;

    u32 vis_cols = (u32)(canvas->w / FONT_CELL_W);
    u32 text_cols = vis_cols > GUTTER_COLS ? vis_cols - GUTTER_COLS : 0;

    canvas_clear(canvas, COL_BLACK);

    /* menu bar + tab strip */
    if (text_start_row > 0)
    {
        /* Save (index 3) is enabled when buffer is unnamed or modified */
        state->menu_bar.menus[0].entries[3].enabled =
            (!buf->filename[0] || buf->modified) ? 1 : 0;
        menubar_render(&state->menu_bar, canvas, vis_cols);
        _tabs_render(state, canvas, vis_cols);
    }

    /* selection range (normalized) */
    u32 sel_sr = 0, sel_sc = 0, sel_er = 0, sel_ec = 0;
    if (buf->sel_active)
    {
        doc_sel_get_range(buf, &sel_sr, &sel_sc, &sel_er, &sel_ec);
    }

    u32 rel_row = 0;
    while (rel_row < vis_rows)
    {
        u32 row = text_start_row + rel_row;
        u32 doc_row = 0;
        i32 subrow = -1;
        if (!_vrow_to_doc_hit(buf, buf->scroll_top + rel_row, &doc_row, &subrow))
        {
            break;
        }
        if (doc_row >= buf->line_count)
        {
            break;
        }
        ed_line_t *ln = buf->lines[doc_row];

        if (subrow >= 0)
        {
            u32 rem = (u32)ln->drawer_rows - (u32)subrow;
            if (rel_row + rem > vis_rows)
            {
                rem = vis_rows - rel_row;
            }
            for (u32 gr = 0; gr < rem; gr++)
            {
                canvas_glyph(canvas, 4, row + gr, '|', 0xFF334466, COL_BLACK);
            }
            _drawer_render(state, buf, canvas, doc_row, rel_row, subrow);
            rel_row += rem;
            continue;
        }

        u32 line_num_1 = doc_row + 1;   /* 1-based */

        /* gutter: breakpoint marker or line number */
        bool is_bp = false;
        bool is_bp_disabled = false;
        _tab_bp_query(state, buf, line_num_1, &is_bp, &is_bp_disabled);
        bool is_stop = (stop_line != 0 && line_num_1 == stop_line);

        if (is_stop)
        {
            /* current execution line: => marker + yellow bg */
            canvas_glyph(canvas, 0, row, '=', COL_YELLOW, COL_BLACK);
            canvas_glyph(canvas, 1, row, '>', COL_YELLOW, COL_BLACK);
            for (u32 c = 2; c < 5; c++)
            {
                canvas_glyph(canvas, c, row, ' ', COL_YELLOW, COL_BLACK);
            }
            canvas_glyph(canvas, 5, row, ' ', COL_YELLOW, COL_BLACK);
        }
        else if (is_bp || is_bp_disabled)
        {
            /* breakpoint marker: red if enabled, dim grey if disabled */
            color_t bp_col = is_bp ? COL_RED : 0xFF555555;
            _gutter_draw_num(canvas, row, '*', line_num_1, bp_col, COL_BLACK);
        }
        else
        {
            /* normal line number */
            color_t gutter_fg = 0xFF555555;  /* dim grey */
            _gutter_draw_num(canvas, row, 0, line_num_1, gutter_fg, COL_BLACK);
        }

        /* syntax highlight into stack buffer (heap fallback only for lines > 512 chars) */
        u8 fg_stack[512];
        u8 *fg_buf = (ln->len > sizeof(fg_stack)) ? (u8 *)malloc(ln->len) : fg_stack;
        if (fg_buf)
        {
            _editor_highlight_line(ln, fg_buf);
        }

        /* pre-scan find matches and comment action chips on this line */
        u32 find_matches[64];
        u32 find_match_count = 0;
        if (state && state->find_active && state->find_text_len > 0)
        {
            u32 spos = 0;
            while (spos + state->find_text_len <= ln->len
                   && find_match_count < 64)
            {
                i32 fp = _str_find_ci(ln->text, ln->len,
                                      state->find_text, state->find_text_len,
                                      spos);
                if (fp < 0)
                {
                    break;
                }
                find_matches[find_match_count++] = (u32)fp;
                spos = (u32)fp + 1;
            }
        }
        para_chip_t chips[8];
        u32 chip_count = doc_scan_line_chips(ln, chips, 8);

        /* draw text shifted right by gutter */
        color_t line_bg = is_stop ? 0xFF333300 : COL_BLACK;
        for (u32 col = 0; col < text_cols && col < ln->len; col++)
        {
            color_t fg = _fg_to_rgb(fg_buf ? fg_buf[col] : SYN_DEFAULT);
            bool in_sel = false;
            if (buf->sel_active)
            {
                if (doc_row > sel_sr && doc_row < sel_er)
                {
                    in_sel = true;
                }
                else if (doc_row == sel_sr && doc_row == sel_er)
                {
                    in_sel = (col >= sel_sc && col < sel_ec);
                }
                else if (doc_row == sel_sr)
                {
                    in_sel = (col >= sel_sc);
                }
                else if (doc_row == sel_er)
                {
                    in_sel = (col < sel_ec);
                }
            }

            /* find match highlight (selection takes priority) */
            bool in_find = false;
            bool is_cur_match = false;
            if (!in_sel && find_match_count > 0)
            {
                for (u32 fi = 0; fi < find_match_count; fi++)
                {
                    if (col >= find_matches[fi]
                        && col < find_matches[fi] + state->find_text_len)
                    {
                        in_find = true;
                        if (doc_row == state->find_match_row
                            && find_matches[fi] == state->find_match_col)
                        {
                            is_cur_match = true;
                        }
                        break;
                    }
                }
            }

            u8 chip_kind = CHIP_NONE;
            if (!in_sel && !in_find && chip_count > 0)
            {
                for (u32 ci = 0; ci < chip_count; ci++)
                {
                    if (col >= chips[ci].start_col && col < chips[ci].end_col)
                    {
                        chip_kind = chips[ci].kind;
                        break;
                    }
                }
            }

            if (in_sel)
            {
                canvas_glyph(canvas, col + GUTTER_COLS, row, (u8)ln->text[col], line_bg, fg);
            }
            else if (in_find)
            {
                if (is_cur_match)
                {
                    canvas_glyph(canvas, col + GUTTER_COLS, row,
                                 (u8)ln->text[col], COL_BLACK, 0xFFFF8800);
                }
                else
                {
                    canvas_glyph(canvas, col + GUTTER_COLS, row,
                                 (u8)ln->text[col], 0xFF000000, 0xFFFFFF00);
                }
            }
            else if (chip_kind != CHIP_NONE)
            {
                color_t chip_bg = (chip_kind == CHIP_OPEN) ? 0xFF4EC9B0
                                : (chip_kind == CHIP_RUN)  ? 0xFF66DD99
                                : (chip_kind == CHIP_SRC)  ? 0xFF61AFEF
                                : (chip_kind == CHIP_DOC)  ? 0xFFC678DD
                                                           : 0xFFE5C07B;
                canvas_glyph(canvas, col + GUTTER_COLS, row,
                             (u8)ln->text[col], 0xFF111111, chip_bg);
            }
            else
            {
                canvas_glyph(canvas, col + GUTTER_COLS, row, (u8)ln->text[col], fg, line_bg);
            }
        }
        if (fg_buf && fg_buf != fg_stack)
        {
            free(fg_buf);
        }

        /* drawer collapse badge or asset fold badge after line text */
        if (ln->drawer_kind != ED_DRAWER_NONE)
        {
            const char *badge = ln->drawer_collapsed ? " [>]" : " [v]";
            u32 bc = ln->len;
            for (u32 bi = 0; badge[bi] && bc < text_cols; bi++, bc++)
            {
                canvas_glyph(canvas, bc + GUTTER_COLS, row, (u8)badge[bi],
                             0xFFFFCC66, 0xFF202838);
            }
        }
        else if (doc_str_contains_lit(ln->text, ln->len, "PARADISE_ASSETS_BEGIN"))
        {
            const char *badge = (state && state->asset_region_raw_open)
                              ? " [Hide Raw]" : " [Show Raw]";
            u32 bc = ln->len;
            for (u32 bi = 0; badge[bi] && bc < text_cols; bi++, bc++)
            {
                canvas_glyph(canvas, bc + GUTTER_COLS, row, (u8)badge[bi],
                             0xFF88CCFF, 0xFF202838);
            }
        }

        /* draw cursor if on this row */
        if (doc_row == buf->cursor_row && buf->cursor_col < text_cols)
        {
            u8 ch = ' ';
            if (buf->cursor_col < ln->len)
            {
                ch = (u8)ln->text[buf->cursor_col];
            }
            canvas_glyph(canvas, buf->cursor_col + GUTTER_COLS, row, ch, COL_BLACK, COL_WHITE);
        }

        rel_row++;
    }

    /* cursor on empty row past document end */
    if (buf->cursor_row >= buf->line_count)
    {
        u32 cur_v = _doc_row_to_vrow(buf, buf->cursor_row);
        if (cur_v >= buf->scroll_top && cur_v < buf->scroll_top + vis_rows
            && buf->cursor_col < text_cols)
        {
            u32 screen_row = (cur_v - buf->scroll_top) + text_start_row;
            canvas_glyph(canvas, buf->cursor_col + GUTTER_COLS, screen_row,
                         ' ', COL_BLACK, COL_WHITE);
        }
    }

    /* find bar */
    if (state && state->find_active != 0)
    {
        _find_bar_render(state, canvas, vis_rows + text_start_row, vis_cols);
    }

    /* RunChip output panel */
    if (state && state->output_panel_open)
    {
        _output_panel_render(state, canvas);
    }

    /* status bar -- very last row, NO GAP */
    {
        u32 bar_row = total_rows - 1;
        color_t bar_bg = 0xFF1E1E2E;   /* dark blue-grey */
        color_t bar_fg = 0xFFCCCCCC;   /* light grey */
        color_t acc_fg = 0xFF88AAFF;   /* accent blue for values */

        /* clear entire bar row */
        for (u32 c = 0; c < vis_cols; c++)
        {
            canvas_glyph(canvas, c, bar_row, ' ', bar_fg, bar_bg);
        }

        u32 col = 1;
        const char *fname = buf->filename[0] ? buf->filename : "[untitled]";
        _bar_emit(canvas, &col, vis_cols > 0 ? vis_cols - 1 : 0,
                  bar_row, fname, bar_fg, bar_bg);

        if (buf->modified && col + 2 < vis_cols)
        {
            canvas_glyph(canvas, col++, bar_row, ' ', bar_fg, bar_bg);
            canvas_glyph(canvas, col++, bar_row, '*', 0xFFFF8888, bar_bg);
        }

        col += 2;
        char ln_num[16], col_num[16];
        snprintf(ln_num, sizeof(ln_num), "%u", buf->cursor_row + 1);
        snprintf(col_num, sizeof(col_num), "%u", buf->cursor_col + 1);
        _bar_emit(canvas, &col, vis_cols, bar_row, "Ln ", bar_fg, bar_bg);
        _bar_emit(canvas, &col, vis_cols, bar_row, ln_num, acc_fg, bar_bg);
        _bar_emit(canvas, &col, vis_cols, bar_row, ", Col ", bar_fg, bar_bg);
        _bar_emit(canvas, &col, vis_cols, bar_row, col_num, acc_fg, bar_bg);

        col += 3;
        const char *hints = (state && state->status_msg[0])
                          ? state->status_msg
                          : "F4 Run | F5 Debug | F9 BP | ^+C Break";
        color_t hint_fg = (state && state->status_msg[0]) ? acc_fg : 0xFF666666;
        _bar_emit(canvas, &col, vis_cols > 15 ? vis_cols - 15 : 0,
                  bar_row, hints, hint_fg, bar_bg);

        char cnt[16];
        int p = snprintf(cnt, sizeof(cnt), "%u", buf->line_count);
        i32 start_col = (i32)vis_cols - (p + 6) - 1;
        if (start_col > (i32)col)
        {
            u32 sc = (u32)start_col;
            _bar_emit(canvas, &sc, vis_cols, bar_row, cnt, acc_fg, bar_bg);
            _bar_emit(canvas, &sc, vis_cols, bar_row, " lines", bar_fg, bar_bg);
        }
    }

    /* menu dropdown (renders OVER editor text, per ADR-004) */
    if (state && state->menu_bar.open_menu >= 0)
    {
        menubar_dropdown_render(&state->menu_bar, canvas, vis_cols);
    }

    canvas_present(canvas);
}

/* ==================================================================== */
/*  Debug panel -- renders locals/state at bottom of editor canvas       */
/* ==================================================================== */

static void _dbg_draw_str(canvas_t *cvs, u32 col, u32 row, const char *s, color_t fg, color_t bg)
{
    u32 cols = cvs->w / FONT_CELL_W;
    while (*s && col < cols)
    {
        canvas_glyph(cvs, col, row, (u8)*s, fg, bg);
        col++;
        s++;
    }
}

static void _dbg_draw_i64(canvas_t *cvs, u32 *col, u32 row, i64 val, color_t fg, color_t bg)
{
    char buf[24];
    int n = snprintf(buf, sizeof(buf), "%lld", (long long)val);
    _dbg_draw_str(cvs, *col, row, buf, fg, bg);
    *col += (u32)(n > 0 ? n : 0);
}

static void _dbg_draw_hex_n(canvas_t *cvs, u32 *col, u32 row, u64 val,
                            u32 nibbles, color_t fg, color_t bg)
{
    char buf[19];
    const char *hex = "0123456789ABCDEF";
    if (nibbles == 0 || nibbles > 16)
    {
        nibbles = 16;
    }
    buf[0] = '0';
    buf[1] = 'x';
    for (u32 i = 0; i < nibbles; i++)
    {
        u32 shift = (nibbles - 1 - i) * 4;
        buf[2 + i] = hex[(val >> shift) & 0xF];
    }
    buf[2 + nibbles] = '\0';
    _dbg_draw_str(cvs, *col, row, buf, fg, bg);
    *col += 2 + nibbles;
}

static u32 _dbg_panel_body_rows(canvas_t *cvs)
{
    u32 panel_rows = _dbg_panel_height(cvs);
    if (panel_rows <= 2)
    {
        return 1;
    }
    return panel_rows - 2;
}

static bool _dbg_addr_is_safe_ram(u64 addr, u64 sz)
{
    return addr >= 0x100000ULL && pmm_is_ram_range(addr, sz);
}

static bool _dbg_addr_is_mmio(u64 addr, u64 sz)
{
    if (sz == 0)
    {
        sz = 1;
    }
    if (addr + sz < addr)
    {
        return false;
    }
    if (addr < DBG_MMIO_LO || addr >= DBG_MMIO_HI || (addr + sz) > DBG_MMIO_HI)
    {
        return false;
    }
    return !pmm_is_ram_range(addr, sz);
}

static u32 _dbg_mmio_access_width(hash_class_t *cls)
{
    if (!cls)
    {
        return 4;
    }
    if (cls->ptr_stars_cnt > 1)
    {
        return 8;
    }
    if (cls->ptr_stars_cnt == 1 && cls->base_class)
    {
        hash_class_t *base = cls->base_class;
        if (!base->member_lst && base->raw_type != RT_VOID && base->raw_type != RT_STRUCT
            && (base->size == 1 || base->size == 2 || base->size == 4 || base->size == 8))
        {
            return (u32)base->size;
        }
        return 4;
    }
    if (!cls->member_lst)
    {
        switch (cls->raw_type)
        {
            case RT_U8:
            case RT_I8:
            case RT_BOOL:
                return 1;
            case RT_U16:
            case RT_I16:
                return 2;
            case RT_U32:
            case RT_I32:
            case RT_F32:
                return 4;
            case RT_U64:
            case RT_I64:
            case RT_F64:
                return 8;
            default:
                break;
        }
    }
    return 4;
}

static u64 _dbg_mmio_volatile_read(u64 addr, u32 width)
{
    switch (width)
    {
        case 1:
            return (u64)(*(volatile u8 *)(uintptr_t)addr);
        case 2:
            return (u64)(*(volatile u16 *)(uintptr_t)addr);
        case 8:
            return *(volatile u64 *)(uintptr_t)addr;
        case 4:
        default:
            return (u64)(*(volatile u32 *)(uintptr_t)addr);
    }
}

static void _dbg_mmio_cache_sync(paradise_state_t *ps, debug_session_t *ds)
{
    if (!ps || !ds)
    {
        return;
    }
    if (ps->mmio_sample_gen != ds->stop_generation)
    {
        ps->mmio_sample_count = 0;
        ps->mmio_sample_gen = ds->stop_generation;
    }
}

static bool _dbg_mmio_sample_find(paradise_state_t *ps, debug_session_t *ds,
                                  u64 addr, u32 width, u64 *out_val)
{
    if (!ps || !ds)
    {
        return false;
    }
    _dbg_mmio_cache_sync(ps, ds);
    for (u32 i = 0; i < ps->mmio_sample_count; i++)
    {
        if (ps->mmio_sample_addrs[i] == addr && ps->mmio_sample_widths[i] == (u8)width)
        {
            if (out_val)
            {
                *out_val = ps->mmio_sample_vals[i];
            }
            return true;
        }
    }
    return false;
}

static void _dbg_mmio_sample_now(paradise_state_t *ps, debug_session_t *ds,
                                 u64 addr, u32 width)
{
    if (!ps || !ds || !_dbg_addr_is_mmio(addr, width))
    {
        return;
    }
    _dbg_mmio_cache_sync(ps, ds);
    u64 val = _dbg_mmio_volatile_read(addr, width);
    for (u32 i = 0; i < ps->mmio_sample_count; i++)
    {
        if (ps->mmio_sample_addrs[i] == addr && ps->mmio_sample_widths[i] == (u8)width)
        {
            ps->mmio_sample_vals[i] = val;
            return;
        }
    }
    if (ps->mmio_sample_count < DBG_MAX_MMIO_SAMPLES)
    {
        u32 idx = ps->mmio_sample_count++;
        ps->mmio_sample_addrs[idx] = addr;
        ps->mmio_sample_vals[idx] = val;
        ps->mmio_sample_widths[idx] = (u8)width;
    }
    else
    {
        for (u32 i = 1; i < DBG_MAX_MMIO_SAMPLES; i++)
        {
            ps->mmio_sample_addrs[i - 1] = ps->mmio_sample_addrs[i];
            ps->mmio_sample_vals[i - 1] = ps->mmio_sample_vals[i];
            ps->mmio_sample_widths[i - 1] = ps->mmio_sample_widths[i];
        }
        ps->mmio_sample_addrs[DBG_MAX_MMIO_SAMPLES - 1] = addr;
        ps->mmio_sample_vals[DBG_MAX_MMIO_SAMPLES - 1] = val;
        ps->mmio_sample_widths[DBG_MAX_MMIO_SAMPLES - 1] = (u8)width;
    }
}

static i64 _dbg_read_scalar_mem(void *addr, hash_class_t *cls)
{
    if (!addr || !cls)
    {
        return 0;
    }

    u64 sz = 8;
    switch (cls->raw_type)
    {
        case RT_U8:
        case RT_BOOL:
        case RT_I8:
            sz = 1;
            break;
        case RT_U16:
        case RT_I16:
            sz = 2;
            break;
        case RT_U32:
        case RT_I32:
            sz = 4;
            break;
        default:
            sz = 8;
            break;
    }
    if (!_dbg_addr_is_safe_ram((u64)(uintptr_t)addr, sz))
    {
        return 0;
    }

    switch (cls->raw_type)
    {
        case RT_U8:
        case RT_BOOL:
            return (i64)(*(u8 *)addr);
        case RT_I8:
            return (i64)(*(i8 *)addr);
        case RT_U16:
            return (i64)(*(u16 *)addr);
        case RT_I16:
            return (i64)(*(i16 *)addr);
        case RT_U32:
            return (i64)(*(u32 *)addr);
        case RT_I32:
            return (i64)(*(i32 *)addr);
        case RT_U64:
        case RT_I64:
        default:
            return *(i64 *)addr;
    }
}

static u64 _dbg_read_f64_bits_mem(void *addr)
{
    if (!addr || !_dbg_addr_is_safe_ram((u64)(uintptr_t)addr, 8))
    {
        return 0;
    }
    return *(u64 *)addr;
}

/* forward declarations for walker */
static u32 _dbg_global_count(paradise_state_t *ps, debug_session_t *ds);
static hash_glbl_var_t *_dbg_global_at(paradise_state_t *ps, debug_session_t *ds, u32 want_idx);

/* ---- struct/array expand set helpers (keyed by addr + depth) ---- */

static bool _dbg_is_expanded(paradise_state_t *ps, void *addr, u32 depth)
{
    if (!ps || !addr)
    {
        return false;
    }
    for (u32 i = 0; i < ps->expand_count; i++)
    {
        if (ps->expand_addrs[i] == addr && ps->expand_depths[i] == depth)
        {
            return true;
        }
    }
    return false;
}

static void _dbg_set_expanded(paradise_state_t *ps, void *addr, u32 depth, bool expand)
{
    if (!ps || !addr)
    {
        return;
    }
    for (u32 i = 0; i < ps->expand_count; i++)
    {
        if (ps->expand_addrs[i] == addr && ps->expand_depths[i] == depth)
        {
            if (!expand)
            {
                ps->expand_addrs[i] = ps->expand_addrs[ps->expand_count - 1];
                ps->expand_depths[i] = ps->expand_depths[ps->expand_count - 1];
                ps->expand_count--;
            }
            return;
        }
    }
    if (expand && ps->expand_count < DBG_MAX_EXPAND_SLOTS)
    {
        ps->expand_addrs[ps->expand_count] = addr;
        ps->expand_depths[ps->expand_count] = depth;
        ps->expand_count++;
    }
}

static void _dbg_toggle_expanded(paradise_state_t *ps, void *addr, u32 depth)
{
    _dbg_set_expanded(ps, addr, depth, !_dbg_is_expanded(ps, addr, depth));
}

static void _dbg_clear_all_expanded(paradise_state_t *ps)
{
    if (!ps)
    {
        return;
    }
    ps->expand_count = 0;
}

/* ---- scope, array, and struct helpers ---- */

static u32 _dbg_dim_elem_count(const array_dim_t *dim)
{
    if (!dim || dim->cnt == 0)
    {
        return 0;
    }
    u32 total = 1;
    for (u32 d = 0; d < dim->cnt && d < ARRAY_MAX_DIMS; d++)
    {
        if (dim->sizes[d] == 0)
        {
            return 0;
        }
        total *= dim->sizes[d];
    }
    return total;
}

static bool _dbg_var_in_scope(debug_var_t *dv, u32 stopped_line)
{
    if (!dv)
    {
        return false;
    }
    if (dv->flags & MLF_PARAM)
    {
        return true;
    }
    if (stopped_line == 0)
    {
        return true;
    }
    if (dv->decl_line > 0 && stopped_line < dv->decl_line)
    {
        return false;
    }
    if (dv->scope_end_line > 0 && stopped_line > dv->scope_end_line)
    {
        return false;
    }
    return true;
}

static u32 _dbg_visible_local_count(debug_info_t *di, u32 stopped_line)
{
    if (!di)
    {
        return 0;
    }
    u32 count = 0;
    for (u32 i = 0; i < di->var_count; i++)
    {
        if (_dbg_var_in_scope(&di->vars[i], stopped_line))
        {
            count++;
        }
    }
    return count;
}

static void *_dbg_local_data_addr(debug_session_t *ds, debug_var_t *dv)
{
    if (!dv)
    {
        return (0);
    }
    if (dv->flags & MLF_STATIC)
    {
        return dv->static_data;
    }
    if (!ds)
    {
        return (0);
    }
    u64 rbp = ds->trap_frame ? ds->trap_frame->rbp : ds->stopped_rbp;
    if (!rbp)
    {
        return (0);
    }
    u64 slot = (u64)((i64)rbp + dv->rbp_offset);
    if ((dv->flags & MLF_PARAM) && dv->var_class
        && dv->var_class->member_lst && dv->var_class->ptr_stars_cnt == 0)
    {
        if (!_dbg_addr_is_safe_ram(slot, sizeof(u64)))
        {
            return (0);
        }
        return (void *)(uintptr_t)(*(u64 *)slot);
    }
    return (void *)(uintptr_t)slot;
}

/*
 * _dbg_is_expandable -- returns true if the item is an array, a by-value
 * struct, or a non-null pointer-to-struct in valid RAM.
 */
static bool _dbg_is_expandable(hash_class_t *cls, void *addr, u32 elem_count)
{
    if (!cls || !addr)
    {
        return false;
    }
    if (elem_count > 0)
    {
        u64 elem_sz = (cls->size > 0) ? (u64)cls->size : 1;
        return _dbg_addr_is_safe_ram((u64)(uintptr_t)addr, elem_sz);
    }
    /* struct by value */
    if (cls->member_lst && cls->ptr_stars_cnt == 0)
    {
        u64 sz = (cls->size > 0) ? (u64)cls->size : 1;
        return _dbg_addr_is_safe_ram((u64)(uintptr_t)addr, sz);
    }
    /* pointer to struct: dereferenceable if non-null and in RAM */
    if (cls->ptr_stars_cnt == 1 && cls->base_class
        && cls->base_class->member_lst)
    {
        if (!_dbg_addr_is_safe_ram((u64)(uintptr_t)addr, sizeof(u64)))
        {
            return false;
        }
        u64 pval = *(u64 *)addr;
        if (pval == 0)
        {
            return false;
        }
        u64 sz = (cls->base_class->size > 0) ? (u64)cls->base_class->size : 1;
        return _dbg_addr_is_safe_ram(pval, sz);
    }
    return false;
}

/*
 * _dbg_struct_class -- return the struct's hash_class_t for member enumeration.
 * For by-value structs: returns cls itself.
 * For pointer-to-struct: returns cls->base_class.
 */
static hash_class_t *_dbg_struct_class(hash_class_t *cls)
{
    if (!cls)
    {
        return (0);
    }
    if (cls->member_lst && cls->ptr_stars_cnt == 0)
    {
        return cls;
    }
    if (cls->ptr_stars_cnt == 1 && cls->base_class
        && cls->base_class->member_lst)
    {
        return cls->base_class;
    }
    return (0);
}

/*
 * _dbg_member_data_addr -- compute the memory address of a struct member's data.
 */
static void *_dbg_member_data_addr(void *parent_addr, member_lst_t *m)
{
    if (!m)
    {
        return (0);
    }
    if (m->flags & MLF_STATIC)
    {
        return m->static_data;
    }
    if (!parent_addr)
    {
        return (0);
    }
    return (void *)((u8 *)parent_addr + m->offset);
}

/*
 * _dbg_deref_struct_addr -- for pointer-to-struct, dereference to get the
 * pointed-to struct's base address. For by-value struct, validate RAM and return addr.
 */
static void *_dbg_deref_struct_addr(hash_class_t *cls, void *addr)
{
    if (!cls || !addr)
    {
        return (0);
    }
    if (cls->ptr_stars_cnt == 1 && cls->base_class
        && cls->base_class->member_lst)
    {
        if (!_dbg_addr_is_safe_ram((u64)(uintptr_t)addr, sizeof(u64)))
        {
            return (0);
        }
        u64 pval = *(u64 *)addr;
        if (pval == 0)
        {
            return (0);
        }
        u64 sz = (cls->base_class->size > 0) ? (u64)cls->base_class->size : 1;
        if (!_dbg_addr_is_safe_ram(pval, sz))
        {
            return (0);
        }
        return (void *)(uintptr_t)pval;
    }
    u64 sz = (cls->size > 0) ? (u64)cls->size : 1;
    if (!_dbg_addr_is_safe_ram((u64)(uintptr_t)addr, sz))
    {
        return (0);
    }
    return addr;
}

/*
 * Walk info for a single item in the debug panel virtual tree.
 */
typedef struct {
    const char    *name;       /* variable, member, or element label */
    hash_class_t  *cls;        /* type of this item */
    void          *addr;       /* memory address of the data */
    u32            depth;      /* nesting depth (0 = top-level variable) */
    bool           is_header;  /* true for "Locals"/"Globals" section headers */
    u8             scope;      /* 'P' param, 'L' local, 'G' global, 'M' member, 'E' array element */
    u32            elem_count; /* > 0 for array variables/members */
    char           label[24];  /* "[idx]" storage for array elements */
} dbg_walk_item_t;

static u32 _dbg_walk_struct(paradise_state_t *ps, hash_class_t *cls, void *addr,
                            u32 depth, u32 *flat_idx, i32 target_idx,
                            dbg_walk_item_t *out);

static u32 _dbg_walk_array(paradise_state_t *ps, hash_class_t *cls, void *addr,
                           u32 elem_count, u32 depth, u32 *flat_idx,
                           i32 target_idx, dbg_walk_item_t *out)
{
    if (!cls || !addr || elem_count == 0 || depth >= DBG_MAX_EXPAND_DEPTH)
    {
        return 0;
    }
    u32 show = (elem_count > DBG_ARRAY_EXPAND_CAP) ? DBG_ARRAY_EXPAND_CAP : elem_count;
    u64 elem_sz = (cls->size > 0) ? (u64)cls->size : 8;
    u32 visited = 0;

    for (u32 i = 0; i < show; i++)
    {
        void *eaddr = (void *)((u8 *)addr + (u64)i * elem_sz);
        if (!_dbg_addr_is_safe_ram((u64)(uintptr_t)eaddr, elem_sz))
        {
            break;
        }
        if (target_idx >= 0 && (i32)*flat_idx == target_idx && out)
        {
            snprintf(out->label, sizeof(out->label), "[%u]", i);
            out->name = out->label;
            out->cls = cls;
            out->addr = eaddr;
            out->depth = depth;
            out->is_header = false;
            out->scope = 'E';
            out->elem_count = 0;
            return visited;
        }
        (*flat_idx)++;
        visited++;

        if (_dbg_is_expandable(cls, eaddr, 0) && _dbg_is_expanded(ps, eaddr, depth))
        {
            u32 sub = _dbg_walk_struct(ps, cls, eaddr, depth + 1,
                                       flat_idx, target_idx, out);
            visited += sub;
            if (target_idx >= 0 && out && out->name)
            {
                return visited;
            }
        }
    }
    return visited;
}

/*
 * _dbg_walk_struct -- walk expanded struct members, stopping early on target_idx.
 */
static u32 _dbg_walk_struct(paradise_state_t *ps, hash_class_t *cls, void *addr,
                            u32 depth, u32 *flat_idx, i32 target_idx,
                            dbg_walk_item_t *out)
{
    if (!cls || depth >= DBG_MAX_EXPAND_DEPTH)
    {
        return 0;
    }
    hash_class_t *sc = _dbg_struct_class(cls);
    if (!sc)
    {
        return 0;
    }
    void *struct_addr = _dbg_deref_struct_addr(cls, addr);
    if (!struct_addr)
    {
        return 0;
    }

    u32 visited = 0;
    member_lst_t *m = sc->member_lst;
    while (m)
    {
        if (m->flags & MLF_FUN)
        {
            m = m->next;
            continue;
        }
        void *maddr = _dbg_member_data_addr(struct_addr, m);
        u32 melem = _dbg_dim_elem_count(&m->dim);

        if (target_idx >= 0 && (i32)*flat_idx == target_idx && out)
        {
            out->name = m->str;
            out->cls = m->member_class;
            out->addr = maddr;
            out->depth = depth;
            out->is_header = false;
            out->scope = 'M';
            out->elem_count = melem;
            return visited;
        }
        (*flat_idx)++;
        visited++;

        if (maddr && _dbg_is_expandable(m->member_class, maddr, melem)
            && _dbg_is_expanded(ps, maddr, depth))
        {
            u32 sub = 0;
            if (melem > 0)
            {
                sub = _dbg_walk_array(ps, m->member_class, maddr, melem, depth + 1,
                                      flat_idx, target_idx, out);
            }
            else
            {
                sub = _dbg_walk_struct(ps, m->member_class, maddr, depth + 1,
                                       flat_idx, target_idx, out);
            }
            visited += sub;
            if (target_idx >= 0 && out && out->name)
            {
                return visited;
            }
        }
        m = m->next;
    }
    return visited;
}

static bool _dbg_walk_var(paradise_state_t *ps, const char *name,
                          hash_class_t *cls, void *vaddr, u8 scope, u32 elem_cnt,
                          u32 *fidx, i32 target_idx, dbg_walk_item_t *out)
{
    if (target_idx >= 0 && (i32)*fidx == target_idx && out)
    {
        out->name = name;
        out->cls = cls;
        out->addr = vaddr;
        out->depth = 0;
        out->is_header = false;
        out->scope = scope;
        out->elem_count = elem_cnt;
        return true;
    }
    (*fidx)++;

    if (cls && vaddr && _dbg_is_expandable(cls, vaddr, elem_cnt)
        && _dbg_is_expanded(ps, vaddr, 0))
    {
        if (elem_cnt > 0)
        {
            _dbg_walk_array(ps, cls, vaddr, elem_cnt, 1, fidx, target_idx, out);
        }
        else
        {
            _dbg_walk_struct(ps, cls, vaddr, 1, fidx, target_idx, out);
        }
        if (target_idx >= 0 && out && out->name)
        {
            return true;
        }
    }
    return false;
}

/*
 * _dbg_walk_tree -- unified tree walker & counter.
 * Pass target_idx = -1, out = NULL to count total visible items without allocating.
 */
static u32 _dbg_walk_tree(paradise_state_t *ps, debug_session_t *ds,
                          debug_info_t *di, i32 target_idx,
                          dbg_walk_item_t *out, bool *found)
{
    if (out)
    {
        memset(out, 0, sizeof(*out));
    }
    if (found)
    {
        *found = false;
    }

    u32 fidx = 0;

    /* Locals header at position 0 */
    if (target_idx >= 0 && (i32)fidx == target_idx && out)
    {
        out->name = "Locals";
        out->is_header = true;
        out->scope = 'L';
        if (found) { *found = true; }
        return fidx;
    }
    fidx++;

    /* Local variables (if not collapsed) */
    u32 local_count = di ? di->var_count : 0;
    u32 stop_ln = ds ? ds->stopped_line : 0;
    if (!ps || !ps->locals_collapsed)
    {
        for (u32 li = 0; li < local_count; li++)
        {
            debug_var_t *dv = &di->vars[li];
            if (!_dbg_var_in_scope(dv, stop_ln))
            {
                continue;
            }
            void *vaddr = _dbg_local_data_addr(ds, dv);
            u32 velem = _dbg_dim_elem_count(&dv->dim);
            if (_dbg_walk_var(ps, dv->name, dv->var_class, vaddr,
                              (dv->flags & MLF_PARAM) ? 'P' : 'L',
                              velem, &fidx, target_idx, out))
            {
                if (found) { *found = true; }
                return fidx;
            }
        }
    }

    /* Globals header */
    if (target_idx >= 0 && (i32)fidx == target_idx && out)
    {
        out->name = "Globals";
        out->is_header = true;
        out->scope = 'G';
        if (found) { *found = true; }
        return fidx;
    }
    fidx++;

    /* Global variables (if not collapsed) */
    if (!ps || !ps->globals_collapsed)
    {
        u32 gcnt = _dbg_global_count(ps, ds);
        for (u32 gi = 0; gi < gcnt; gi++)
        {
            hash_glbl_var_t *gv = _dbg_global_at(ps, ds, gi);
            if (!gv)
            {
                continue;
            }
            if (_dbg_walk_var(ps, gv->str, gv->var_class, gv->data_addr,
                              'G', gv->dim_cnt, &fidx, target_idx, out))
            {
                if (found) { *found = true; }
                return fidx;
            }
        }
    }

    return fidx;
}

static bool _dbg_walk_item(paradise_state_t *ps, debug_session_t *ds,
                           debug_info_t *di, u32 item_idx, dbg_walk_item_t *out)
{
    if (!out)
    {
        return false;
    }
    bool found = false;
    _dbg_walk_tree(ps, ds, di, (i32)item_idx, out, &found);
    return found;
}

static void _dbg_rebuild_globals_cache(paradise_state_t *ps, debug_session_t *ds)
{
    if (!ps || !ds)
    {
        return;
    }
    if (ps->globals_cache_valid && ps->globals_cache_gen == ds->stop_generation)
    {
        return;
    }

    ps->globals_cache_count = 0;
    ps->globals_cache_gen = ds->stop_generation;
    ps->globals_cache_valid = true;

    task_t *target = task_find(ds->target_task_id);
    if (!target || !target->ht)
    {
        return;
    }

    hash_table_t *ht = target->ht;
    while (ht)
    {
        for (u64 i = 0; i <= ht->mask; i++)
        {
            hash_entry_t *e = ht->buckets[i];
            while (e)
            {
                if ((e->type & HTT_GLBL_VAR) && !(e->type & HTT_CONST_VAL) && e->str)
                {
                    bool dup = false;
                    for (u32 k = 0; k < ps->globals_cache_count; k++)
                    {
                        if (ps->globals_cache[k]->str
                            && strcmp(ps->globals_cache[k]->str, e->str) == 0)
                        {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup)
                    {
                        if (ps->globals_cache_count >= ps->globals_cache_cap)
                        {
                            u32 new_cap = ps->globals_cache_cap ? ps->globals_cache_cap * 2 : 64;
                            hash_glbl_var_t **nc = (hash_glbl_var_t **)realloc(
                                ps->globals_cache, sizeof(hash_glbl_var_t *) * new_cap);
                            if (!nc)
                            {
                                return;
                            }
                            ps->globals_cache = nc;
                            ps->globals_cache_cap = new_cap;
                        }
                        ps->globals_cache[ps->globals_cache_count++] = (hash_glbl_var_t *)e;
                    }
                }
                e = e->next;
            }
        }
        ht = ht->parent;
    }
}

static u32 _dbg_global_count(paradise_state_t *ps, debug_session_t *ds)
{
    if (!ps || !ds)
    {
        return 0;
    }
    _dbg_rebuild_globals_cache(ps, ds);
    return ps->globals_cache_count;
}

static hash_glbl_var_t *_dbg_global_at(paradise_state_t *ps, debug_session_t *ds, u32 want_idx)
{
    if (!ps || !ds)
    {
        return (0);
    }
    _dbg_rebuild_globals_cache(ps, ds);
    if (want_idx >= ps->globals_cache_count)
    {
        return (0);
    }
    return ps->globals_cache[want_idx];
}

static u32 _dbg_panel_total_items(debug_session_t *ds, debug_info_t *di,
                                  paradise_state_t *ps)
{
    return _dbg_walk_tree(ps, ds, di, -1, (0), (0));
}

static void _dbg_panel_clamp(paradise_state_t *state, canvas_t *cvs,
                             debug_session_t *ds, debug_info_t *di)
{
    u32 total = _dbg_panel_total_items(ds, di, state);
    u32 body = _dbg_panel_body_rows(cvs);
    u32 max_scroll = total > body ? total - body : 0;

    if (total == 0)
    {
        state->debug_panel_cursor = 0;
        state->debug_panel_scroll = 0;
        return;
    }

    if (state->debug_panel_cursor >= total)
    {
        state->debug_panel_cursor = total - 1;
    }
    if (state->debug_panel_scroll > max_scroll)
    {
        state->debug_panel_scroll = max_scroll;
    }
    if (state->debug_panel_cursor < state->debug_panel_scroll)
    {
        state->debug_panel_scroll = state->debug_panel_cursor;
    }
    if (state->debug_panel_cursor >= state->debug_panel_scroll + body)
    {
        state->debug_panel_scroll = state->debug_panel_cursor - body + 1;
    }
}

static void _dbg_panel_move_cursor(paradise_state_t *state, canvas_t *cvs,
                                   debug_session_t *ds, debug_info_t *di,
                                   i32 delta)
{
    u32 total = _dbg_panel_total_items(ds, di, state);
    if (total == 0)
    {
        state->debug_panel_cursor = 0;
        state->debug_panel_scroll = 0;
        return;
    }

    i32 next = (i32)state->debug_panel_cursor + delta;
    if (next < 0)
    {
        next = 0;
    }
    if ((u32)next >= total)
    {
        next = (i32)total - 1;
    }

    state->debug_panel_cursor = (u32)next;
    _dbg_panel_clamp(state, cvs, ds, di);
}

static void _dbg_draw_str_preview(canvas_t *cvs, u32 *col, u32 row,
                                  u64 str_addr, u32 max_len,
                                  color_t val_fg, color_t bg)
{
    if (!str_addr || !_dbg_addr_is_safe_ram(str_addr, 1))
    {
        return;
    }
    _dbg_draw_str(cvs, *col, row, "\"", val_fg, bg);
    (*col)++;
    u32 cols = cvs->w / FONT_CELL_W;
    u32 max_chars = (cols > *col + 2) ? cols - *col - 2 : 0;
    if (max_chars > 48)
    {
        max_chars = 48;
    }
    if (max_len > 0 && max_chars > max_len)
    {
        max_chars = max_len;
    }
    u8 *sp = (u8 *)(uintptr_t)str_addr;
    u32 si = 0;
    while (si < max_chars && _dbg_addr_is_safe_ram(str_addr + si, 1) && sp[si] != 0)
    {
        u8 ch = sp[si];
        if (ch < 0x20 || ch > 0x7E)
        {
            ch = '.';
        }
        canvas_glyph(cvs, *col, row, ch, val_fg, bg);
        (*col)++;
        si++;
    }
    _dbg_draw_str(cvs, *col, row, "\"", val_fg, bg);
    (*col)++;
}

static void _dbg_draw_mmio_guard(canvas_t *cvs, u32 *col, u32 row,
                                 paradise_state_t *ps, debug_session_t *ds,
                                 u64 mmio_addr, u32 width,
                                 color_t type_fg, color_t val_fg, color_t bg)
{
    u64 sampled_val = 0;
    _dbg_draw_str(cvs, *col, row, "[MMIO @ ", type_fg, bg);
    *col += 8;
    _dbg_draw_hex_n(cvs, col, row, mmio_addr, 16, val_fg, bg);
    if (_dbg_mmio_sample_find(ps, ds, mmio_addr, width, &sampled_val))
    {
        _dbg_draw_str(cvs, *col, row, " = ", type_fg, bg);
        *col += 3;
        _dbg_draw_hex_n(cvs, col, row, sampled_val, width * 2, val_fg, bg);
        _dbg_draw_str(cvs, *col, row, "]", type_fg, bg);
        (*col)++;
    }
    else
    {
        _dbg_draw_str(cvs, *col, row, " - Enter to sample]", type_fg, bg);
        *col += 19;
    }
}

static void _dbg_panel_draw_value(canvas_t *cvs, u32 *col, u32 row,
                                  paradise_state_t *ps, debug_session_t *ds,
                                  hash_class_t *cls, void *addr, u32 elem_count,
                                  color_t type_fg, color_t val_fg, color_t bg)
{
    if (!cls)
    {
        return;
    }

    if (elem_count > 0)
    {
        _dbg_draw_str(cvs, *col, row, "[", type_fg, bg);
        (*col)++;
        _dbg_draw_i64(cvs, col, row, (i64)elem_count, type_fg, bg);
        _dbg_draw_str(cvs, *col, row, "] ", type_fg, bg);
        *col += 2;
        if (cls->ptr_stars_cnt == 0
            && (cls->raw_type == RT_U8 || cls->raw_type == RT_I8))
        {
            if (_dbg_addr_is_mmio((u64)(uintptr_t)addr, 1))
            {
                _dbg_draw_mmio_guard(cvs, col, row, ps, ds,
                                     (u64)(uintptr_t)addr, 1,
                                     type_fg, val_fg, bg);
            }
            else
            {
                _dbg_draw_str_preview(cvs, col, row, (u64)(uintptr_t)addr,
                                      elem_count, val_fg, bg);
            }
        }
        else
        {
            _dbg_draw_str(cvs, *col, row, "@ ", type_fg, bg);
            *col += 2;
            _dbg_draw_hex_n(cvs, col, row, (u64)(uintptr_t)addr, 16, val_fg, bg);
        }
        return;
    }

    if (cls->ptr_stars_cnt > 0)
    {
        u64 slot_addr = (u64)(uintptr_t)addr;
        if (addr && _dbg_addr_is_mmio(slot_addr, sizeof(u64)))
        {
            _dbg_draw_mmio_guard(cvs, col, row, ps, ds, slot_addr, 8,
                                 type_fg, val_fg, bg);
            return;
        }
        u64 pval = 0;
        if (addr && _dbg_addr_is_safe_ram(slot_addr, sizeof(u64)))
        {
            pval = (u64)(uintptr_t)(*(void **)addr);
        }
        u32 width = _dbg_mmio_access_width(cls);
        if (_dbg_addr_is_mmio(pval, width))
        {
            _dbg_draw_mmio_guard(cvs, col, row, ps, ds, pval, width,
                                 type_fg, val_fg, bg);
            return;
        }
        _dbg_draw_hex_n(cvs, col, row, pval, 16, val_fg, bg);
        /* u8* / i8*: also show string content after the hex address */
        if (pval && cls->ptr_stars_cnt == 1
            && (cls->raw_type == RT_U8 || cls->raw_type == RT_I8)
            && _dbg_addr_is_safe_ram(pval, 1))
        {
            _dbg_draw_str(cvs, *col, row, " ", val_fg, bg);
            (*col)++;
            _dbg_draw_str_preview(cvs, col, row, pval, 0, val_fg, bg);
        }
        return;
    }

    if (cls->raw_type == RT_F32)
    {
        if (addr && _dbg_addr_is_mmio((u64)(uintptr_t)addr, 4))
        {
            _dbg_draw_mmio_guard(cvs, col, row, ps, ds,
                                 (u64)(uintptr_t)addr, 4,
                                 type_fg, val_fg, bg);
            return;
        }
        char fbuf[32];
        union { f32 f; u32 u; } uf;
        union { f64 d; u64 u; } ud;
        uf.u = (u32)_dbg_read_f64_bits_mem(addr);
        ud.d = (f64)uf.f;
        fmt_f64_bits(fbuf, sizeof(fbuf), ud.u, 6);
        _dbg_draw_str(cvs, *col, row, fbuf, val_fg, bg);
        *col += strlen(fbuf);
        return;
    }

    if (cls->raw_type == RT_F64)
    {
        if (addr && _dbg_addr_is_mmio((u64)(uintptr_t)addr, 8))
        {
            _dbg_draw_mmio_guard(cvs, col, row, ps, ds,
                                 (u64)(uintptr_t)addr, 8,
                                 type_fg, val_fg, bg);
            return;
        }
        char fbuf[32];
        u64 bits = _dbg_read_f64_bits_mem(addr);
        fmt_f64_bits(fbuf, sizeof(fbuf), bits, 6);
        _dbg_draw_str(cvs, *col, row, fbuf, val_fg, bg);
        *col += strlen(fbuf);
        return;
    }

    if (cls->member_lst)
    {
        _dbg_draw_str(cvs, *col, row, "struct@", type_fg, bg);
        *col += 7;
        _dbg_draw_hex_n(cvs, col, row, (u64)(uintptr_t)addr, 16, val_fg, bg);
        return;
    }

    if (addr)
    {
        u32 width = _dbg_mmio_access_width(cls);
        if (_dbg_addr_is_mmio((u64)(uintptr_t)addr, width))
        {
            _dbg_draw_mmio_guard(cvs, col, row, ps, ds,
                                 (u64)(uintptr_t)addr, width,
                                 type_fg, val_fg, bg);
            return;
        }
    }

    _dbg_draw_i64(cvs, col, row, _dbg_read_scalar_mem(addr, cls), val_fg, bg);
}

static bool _dbg_item_mmio_target(const dbg_walk_item_t *wi, u64 *out_addr, u32 *out_width)
{
    if (!wi || wi->is_header || !wi->cls || !wi->addr || wi->elem_count > 0)
    {
        return false;
    }
    u64 addr = (u64)(uintptr_t)wi->addr;
    if (wi->cls->ptr_stars_cnt > 0)
    {
        if (_dbg_addr_is_mmio(addr, sizeof(u64)))
        {
            *out_addr = addr;
            *out_width = 8;
            return true;
        }
        if (!_dbg_addr_is_safe_ram(addr, sizeof(u64)))
        {
            return false;
        }
        u64 pval = (u64)(uintptr_t)(*(void **)wi->addr);
        u32 width = _dbg_mmio_access_width(wi->cls);
        if (_dbg_addr_is_mmio(pval, width))
        {
            *out_addr = pval;
            *out_width = width;
            return true;
        }
        return false;
    }
    u32 width = _dbg_mmio_access_width(wi->cls);
    if (_dbg_addr_is_mmio(addr, width))
    {
        *out_addr = addr;
        *out_width = width;
        return true;
    }
    return false;
}

/*
 * Debug panel search helpers.
 */
static void _dbg_search_open(paradise_state_t *s)
{
    s->dbg_search_active = true;
    memset(s->dbg_search_text, 0, DBG_SEARCH_MAX_LEN);
    s->dbg_search_len = 0;
    s->dbg_search_cursor = 0;
    s->dbg_search_match = ~0u;
}

static void _dbg_search_close(paradise_state_t *s)
{
    s->dbg_search_active = false;
}

/*
 * _dbg_search_find -- unified search-as-you-type (reset=true) and next/prev
 * match (reset=false, dir=+1/-1) over debug panel items.
 */
static void _dbg_search_find(paradise_state_t *s, debug_session_t *ds,
                             canvas_t *cvs, i32 dir, bool reset)
{
    if (reset)
    {
        s->dbg_search_match = ~0u;
    }
    if (s->dbg_search_len == 0)
    {
        return;
    }
    debug_info_t *di = dbg_get_func_debug_info(ds);
    u32 total = _dbg_panel_total_items(ds, di, s);
    if (total == 0)
    {
        return;
    }
    u32 idx = reset ? 0 : s->debug_panel_cursor;
    for (u32 i = 0; i < total; i++)
    {
        if (reset)
        {
            idx = i;
        }
        else if (dir > 0)
        {
            idx = (idx + 1) % total;
        }
        else
        {
            idx = (idx == 0) ? total - 1 : idx - 1;
        }
        dbg_walk_item_t wi;
        if (!_dbg_walk_item(s, ds, di, idx, &wi) || wi.is_header || !wi.name)
        {
            continue;
        }
        if (_str_find_ci(wi.name, (u32)strlen(wi.name),
                         s->dbg_search_text, s->dbg_search_len, 0) >= 0)
        {
            s->dbg_search_match = idx;
            s->debug_panel_cursor = idx;
            u32 body_rows = _dbg_panel_body_rows(cvs);
            if (idx < s->debug_panel_scroll)
            {
                s->debug_panel_scroll = idx;
            }
            else if (body_rows > 0 && idx >= s->debug_panel_scroll + body_rows)
            {
                s->debug_panel_scroll = idx - body_rows + 1;
            }
            return;
        }
    }
}

static void _dbg_lens_render(canvas_t *cvs, paradise_state_t *state,
                             debug_session_t *ds, debug_info_t *di,
                             u32 panel_start, u32 body_rows)
{
    if (!cvs || !state || !state->watch_lens_active || body_rows < 3)
    {
        return;
    }
    u32 vis_cols = cvs->w / FONT_CELL_W;
    u32 lens_col0 = vis_cols / 2;
    if (lens_col0 + 20 >= vis_cols)
    {
        return;
    }

    i32 lx = (i32)(lens_col0 * FONT_CELL_W);
    i32 ly = (i32)((panel_start + 1) * FONT_CELL_H);
    i32 lw = (i32)cvs->w - lx - 4;
    i32 lh = (i32)(body_rows * FONT_CELL_H);
    if (lw <= 32 || lh <= 24)
    {
        return;
    }

    color_t lbg = 0xFF101624;
    canvas_fill_rect(cvs, (u32)lx, (u32)ly, (u32)lw, (u32)lh, lbg);

    dbg_walk_item_t wi;
    if (!_dbg_walk_item(state, ds, di, state->debug_panel_cursor, &wi)
        || wi.is_header || !wi.cls || !wi.addr)
    {
        _dbg_draw_str(cvs, lens_col0 + 1, panel_start + 1,
                      "Lens: select a variable", 0xFF888888, lbg);
        canvas_rect(cvs, (u32)lx, (u32)ly, (u32)lw, (u32)lh, 0xFF3B4B6B);
        return;
    }

    u64 obj_addr = (u64)(uintptr_t)wi.addr;
    if (wi.cls->ptr_stars_cnt > 0)
    {
        if (!_dbg_addr_is_safe_ram(obj_addr, sizeof(u64)))
        {
            _dbg_draw_str(cvs, lens_col0 + 1, panel_start + 1,
                          "Lens: unsafe/MMIO pointer", 0xFFFF7777, lbg);
            canvas_rect(cvs, (u32)lx, (u32)ly, (u32)lw, (u32)lh, 0xFF3B4B6B);
            return;
        }
        obj_addr = *(const u64 *)(uintptr_t)obj_addr;
    }

    const char *cname = (wi.cls->ptr_stars_cnt > 0 && wi.cls->base_class)
                      ? wi.cls->base_class->str : wi.cls->str;
    u32 cname_len = cname ? (u32)strlen(cname) : 0;

    /* 1. canvas_t * thumbnail lens */
    if (cname && doc_str_contains_lit(cname, cname_len, "canvas_t")
        && _dbg_addr_is_safe_ram(obj_addr, sizeof(canvas_t)))
    {
        const canvas_t *tc = (const canvas_t *)(uintptr_t)obj_addr;
        if (tc->w > 0 && tc->h > 0 && tc->stride >= tc->w
            && tc->w <= 2048 && tc->h <= 2048 && tc->buf != 0
            && _dbg_addr_is_safe_ram((u64)(uintptr_t)tc->buf,
                                     (u64)tc->stride * (u64)tc->h * 4ULL))
        {
            char hdr[64];
            snprintf(hdr, sizeof(hdr), "Lens: canvas_t %ux%u", tc->w, tc->h);
            _dbg_draw_str(cvs, lens_col0 + 1, panel_start + 1, hdr, 0xFF88CCFF, lbg);
            i32 ty = ly + (i32)FONT_CELL_H + 2;
            i32 aw = lw - 8;
            i32 ah = lh - (i32)FONT_CELL_H - 6;
            if (aw > 4 && ah > 4)
            {
                u32 scale = 1;
                while (scale < 4
                       && (i32)(tc->w * (scale + 1)) <= aw
                       && (i32)(tc->h * (scale + 1)) <= ah)
                {
                    scale++;
                }
                if (tc->stride == tc->w)
                {
                    canvas_blit_scaled_clipped(cvs, lx + 4, ty, tc->buf,
                                               tc->w, tc->h, scale,
                                               lx + 2, ty, aw + 4, ah);
                }
                else
                {
                    for (u32 r = 0; r < tc->h && (i32)(r * scale) < ah; r++)
                    {
                        canvas_blit_scaled_clipped(cvs, lx + 4, ty + (i32)(r * scale),
                                                   tc->buf + r * tc->stride,
                                                   tc->w, 1, scale,
                                                   lx + 2, ty, aw + 4, ah);
                    }
                }
            }
            canvas_rect(cvs, (u32)lx, (u32)ly, (u32)lw, (u32)lh, 0xFF3B4B6B);
            return;
        }
    }

    /* 2. gfx::sprite_t * thumbnail lens */
    hash_class_t *sc = _dbg_struct_class(wi.cls);
    if (cname && doc_str_contains_lit(cname, cname_len, "sprite_t"))
    {
        u32 sw = 0;
        u32 sh = 0;
        u64 px_addr = 0;
        if (_read_sprite_obj((void *)(uintptr_t)obj_addr, sc, &sw, &sh, &px_addr))
        {
            char hdr[64];
            snprintf(hdr, sizeof(hdr), "Lens: sprite_t %ux%u", sw, sh);
            _dbg_draw_str(cvs, lens_col0 + 1, panel_start + 1, hdr, 0xFF66DD99, lbg);
            i32 ty = ly + (i32)FONT_CELL_H + 2;
            i32 aw = lw - 8;
            i32 ah = lh - (i32)FONT_CELL_H - 6;
            if (aw > 4 && ah > 4)
            {
                u32 scale = 1;
                while (scale < 8
                       && (i32)(sw * (scale + 1)) <= aw
                       && (i32)(sh * (scale + 1)) <= ah)
                {
                    scale++;
                }
                canvas_blit_scaled_clipped(cvs, lx + 4, ty,
                                           (const uint32_t *)(uintptr_t)px_addr,
                                           sw, sh, scale,
                                           lx + 2, ty, aw + 4, ah);
            }
            canvas_rect(cvs, (u32)lx, (u32)ly, (u32)lw, (u32)lh, 0xFF3B4B6B);
            return;
        }
    }

    /* 3. 64-byte Struct-over-Hex bitfield/field map */
    if (!obj_addr || !_dbg_addr_is_safe_ram(obj_addr, 1))
    {
        _dbg_draw_str(cvs, lens_col0 + 1, panel_start + 1,
                      "Lens: null or non-RAM address", 0xFFFF7777, lbg);
        canvas_rect(cvs, (u32)lx, (u32)ly, (u32)lw, (u32)lh, 0xFF3B4B6B);
        return;
    }

    char hdr[64];
    snprintf(hdr, sizeof(hdr), "Struct-Hex %s @ 0x%llx",
             wi.name ? wi.name : "mem", (unsigned long long)obj_addr);
    _dbg_draw_str(cvs, lens_col0 + 1, panel_start + 1, hdr, 0xFFE5C07B, lbg);

    static const color_t field_cols[6] = {
        0xFF4EC9B0, 0xFF88CCFF, 0xFFE5C07B, 0xFF66DD99, 0xFFFF88AA, 0xFFCC88FF
    };
    static const char hex[] = "0123456789ABCDEF";
    u32 lens_cols = vis_cols - lens_col0 - 2;
    u32 bytes_per_row = (lens_cols >= 56) ? 16u : 8u;
    u32 hex_rows = 64u / bytes_per_row;
    if (hex_rows > body_rows - 1)
    {
        hex_rows = body_rows - 1;
    }

    for (u32 r = 0; r < hex_rows; r++)
    {
        u32 row_y = panel_start + 2 + r;
        u32 base_off = r * bytes_per_row;
        u32 col = lens_col0 + 1;
        char off_lbl[8];
        snprintf(off_lbl, sizeof(off_lbl), "+%02X ", base_off);
        _dbg_draw_str(cvs, col, row_y, off_lbl, 0xFF777777, lbg);
        col += 4;

        for (u32 b = 0; b < bytes_per_row && col + 3 <= vis_cols; b++)
        {
            u32 off = base_off + b;
            color_t fg = 0xFFCCCCCC;
            if (sc && sc->member_lst)
            {
                u32 midx = 0;
                for (member_lst_t *m = sc->member_lst; m; m = m->next, midx++)
                {
                    u64 msz = (m->size > 0) ? (u64)m->size : 1ULL;
                    if (m->offset >= 0 && (u64)off >= (u64)m->offset
                        && (u64)off < (u64)m->offset + msz)
                    {
                        fg = field_cols[midx % 6u];
                        break;
                    }
                }
            }
            if (_dbg_addr_is_safe_ram(obj_addr + off, 1))
            {
                u8 bv = *(const u8 *)(uintptr_t)(obj_addr + off);
                char hx[4];
                hx[0] = hex[(bv >> 4) & 0xF];
                hx[1] = hex[bv & 0xF];
                hx[2] = ' ';
                hx[3] = '\0';
                _dbg_draw_str(cvs, col, row_y, hx, fg, lbg);
            }
            else
            {
                _dbg_draw_str(cvs, col, row_y, "?? ", 0xFF555555, lbg);
            }
            col += 3;
        }
    }

    if (sc && sc->member_lst && 2 + hex_rows < body_rows)
    {
        u32 lrow = panel_start + 2 + hex_rows;
        u32 col = lens_col0 + 1;
        u32 midx = 0;
        for (member_lst_t *m = sc->member_lst; m && col + 6 < vis_cols; m = m->next, midx++)
        {
            char tag[32];
            snprintf(tag, sizeof(tag), ".%s(+%lld) ",
                     m->str ? m->str : "?", (long long)m->offset);
            _dbg_draw_str(cvs, col, lrow, tag, field_cols[midx % 6u], lbg);
            col += (u32)strlen(tag);
        }
    }
    canvas_rect(cvs, (u32)lx, (u32)ly, (u32)lw, (u32)lh, 0xFF3B4B6B);
}

static void _dbg_panel_render_var_row(canvas_t *cvs, paradise_state_t *state,
                                      debug_session_t *ds, const dbg_walk_item_t *wi,
                                      u32 panel_row, u32 vis_cols,
                                      color_t name_fg, color_t member_fg,
                                      color_t type_fg, color_t val_fg,
                                      color_t scope_fg, color_t expand_fg,
                                      color_t row_bg)
{
    u32 col = 1;
    bool is_nested = (wi->scope == 'M' || wi->scope == 'E');
    bool expandable = wi->cls && wi->addr
                      && _dbg_is_expandable(wi->cls, wi->addr, wi->elem_count);
    bool exp = expandable && _dbg_is_expanded(state, wi->addr, wi->depth);

    if (is_nested)
    {
        u32 indent = 2 + wi->depth * 2;
        for (u32 s = 0; s < indent && col < vis_cols - 1; s++)
        {
            col++;
        }
        if (expandable)
        {
            _dbg_draw_str(cvs, col, panel_row, exp ? "v" : ">", expand_fg, row_bg);
        }
        col += 1;
        if (wi->scope == 'M')
        {
            _dbg_draw_str(cvs, col, panel_row, ".", member_fg, row_bg);
            col += 1;
        }
    }
    else
    {
        if (expandable)
        {
            _dbg_draw_str(cvs, col, panel_row, exp ? "v " : "> ", expand_fg, row_bg);
        }
        else
        {
            _dbg_draw_str(cvs, col, panel_row, "  ", row_bg, row_bg);
        }
        col += 2;

        const char *scope_str = (wi->scope == 'P') ? "P "
                              : (wi->scope == 'L') ? "L "
                              : (wi->scope == 'G') ? "G " : "  ";
        _dbg_draw_str(cvs, col, panel_row, scope_str, scope_fg, row_bg);
        col += 2;
    }

    color_t label_fg = is_nested ? member_fg : name_fg;
    if (wi->name)
    {
        _dbg_draw_str(cvs, col, panel_row, wi->name, label_fg, row_bg);
        col += strlen(wi->name);
    }
    _dbg_draw_str(cvs, col, panel_row, " : ", type_fg, row_bg);
    col += 3;
    if (wi->cls && wi->cls->str)
    {
        _dbg_draw_str(cvs, col, panel_row, wi->cls->str, type_fg, row_bg);
        col += strlen(wi->cls->str);
    }

    if (wi->elem_count > 0)
    {
        _dbg_draw_str(cvs, col, panel_row, " = ", val_fg, row_bg);
        col += 3;
        _dbg_panel_draw_value(cvs, &col, panel_row, state, ds, wi->cls, wi->addr,
                              wi->elem_count, type_fg, val_fg, row_bg);
    }
    else if (expandable && !exp)
    {
        hash_class_t *sc = _dbg_struct_class(wi->cls);
        if (sc)
        {
            _dbg_draw_str(cvs, col, panel_row, " {", type_fg, row_bg);
            col += 2;
            _dbg_draw_i64(cvs, &col, panel_row, (i64)sc->member_cnt, type_fg, row_bg);
            _dbg_draw_str(cvs, col, panel_row, " fields}", type_fg, row_bg);
        }
    }
    else if (!is_nested || !expandable)
    {
        _dbg_draw_str(cvs, col, panel_row, " = ", val_fg, row_bg);
        col += 3;
        _dbg_panel_draw_value(cvs, &col, panel_row, state, ds, wi->cls, wi->addr,
                              0, type_fg, val_fg, row_bg);
    }
}

static void _debug_panel_render(canvas_t *cvs, debug_session_t *ds)
{
    paradise_state_t *state = (paradise_state_t *)task_current()->proc_data;
    if (!ds || ds->stop_reason == DBG_STOP_NONE)
    {
        return;
    }
    if (state)
    {
        _dbg_mmio_cache_sync(state, ds);
    }

    u32 vis_rows = cvs->h / FONT_CELL_H;
    u32 vis_cols = cvs->w / FONT_CELL_W;
    u32 panel_rows = vis_rows / 4;  /* 25% of screen for debug panel */
    if (panel_rows < 4)
    {
        panel_rows = 4;
    }
    u32 panel_start = vis_rows - panel_rows;

    color_t panel_bg = 0xFF1A1A2E;    /* dark blue-ish */
    color_t header_fg = COL_YELLOW;
    color_t name_fg = 0xFF88CCFF;      /* light blue */
    color_t type_fg = 0xFF888888;      /* grey */
    color_t val_fg = COL_WHITE;
    color_t scope_fg = 0xFF66DD99;
    color_t focus_fg = 0xFF88FFAA;
    color_t idle_fg = 0xFF88AAFF;
    color_t sel_bg = 0xFF24344A;

    /* clear panel area */
    for (u32 r = panel_start; r < vis_rows; r++)
    {
        for (u32 c = 0; c < vis_cols; c++)
        {
            canvas_glyph(cvs, c, r, ' ', panel_bg, panel_bg);
        }
    }

    /* header bar */
    const char *reason_str = "Stopped";
    switch (ds->stop_reason)
    {
        case DBG_STOP_BREAKPOINT:  reason_str = "Breakpoint"; break;
        case DBG_STOP_STEP:        reason_str = "Step";       break;
        case DBG_STOP_USER_BREAK:  reason_str = "Break";      break;
        case DBG_STOP_EXCEPTION:   reason_str = "Exception";  break;
        default: break;
    }

    u32 hcol = 1;
    _dbg_draw_str(cvs, hcol, panel_start, "-- ", header_fg, panel_bg);
    hcol += 3;
    _dbg_draw_str(cvs, hcol, panel_start, reason_str, header_fg, panel_bg);
    hcol += strlen(reason_str);
    _dbg_draw_str(cvs, hcol, panel_start, " at line ", header_fg, panel_bg);
    hcol += 9;
    _dbg_draw_i64(cvs, &hcol, panel_start, (i64)ds->stopped_line, header_fg, panel_bg);
    _dbg_draw_str(cvs, hcol, panel_start, " -- ", header_fg, panel_bg);
    hcol += 4;
    if (state && state->debug_panel_focus)
    {
        _dbg_draw_str(cvs, hcol, panel_start, "PANEL", focus_fg, panel_bg);
    }
    else
    {
        _dbg_draw_str(cvs, hcol, panel_start, "EDITOR", idle_fg, panel_bg);
    }

    debug_info_t *di = dbg_get_func_debug_info(ds);
    u32 local_count = _dbg_visible_local_count(di, ds ? ds->stopped_line : 0);
    u32 total_items = _dbg_panel_total_items(ds, di, state);
    u32 body_rows = _dbg_panel_body_rows(cvs);

    if (state)
    {
        _dbg_panel_clamp(state, cvs, ds, di);
    }

    color_t member_fg  = 0xFFAADDFF;    /* lighter blue for .member names */
    color_t expand_fg  = 0xFFCCCC00;    /* yellow-ish expand/collapse arrows */

    for (u32 row = 0; row < body_rows; row++)
    {
        u32 panel_row = panel_start + 1 + row;
        if (panel_row >= vis_rows - 1)
        {
            break;
        }
        if (!state)
        {
            break;
        }

        u32 item_idx = state->debug_panel_scroll + row;
        if (item_idx >= total_items)
        {
            continue;
        }

        color_t row_bg = (state->debug_panel_focus && item_idx == state->debug_panel_cursor)
                       ? sel_bg : panel_bg;
        for (u32 c = 0; c < vis_cols; c++)
        {
            canvas_glyph(cvs, c, panel_row, ' ', row_bg, row_bg);
        }

        dbg_walk_item_t wi;
        if (!_dbg_walk_item(state, ds, di, item_idx, &wi))
        {
            continue;
        }

        u32 col = 1;

        if (wi.is_header)
        {
            /* Section header: Locals / Globals */
            bool collapsed = false;
            u32 count = 0;
            if (wi.scope == 'L')
            {
                collapsed = state->locals_collapsed;
                count = local_count;
            }
            else
            {
                collapsed = state->globals_collapsed;
                count = _dbg_global_count(state, ds);
            }
            const char *arrow = collapsed ? "> " : "v ";
            _dbg_draw_str(cvs, col, panel_row, arrow, header_fg, row_bg);
            col += 2;
            _dbg_draw_str(cvs, col, panel_row, wi.name, header_fg, row_bg);
            col += strlen(wi.name);
            _dbg_draw_str(cvs, col, panel_row, " (", header_fg, row_bg);
            col += 2;
            _dbg_draw_i64(cvs, &col, panel_row, (i64)count, header_fg, row_bg);
            _dbg_draw_str(cvs, col, panel_row, ")", header_fg, row_bg);
        }
        else
        {
            _dbg_panel_render_var_row(cvs, state, ds, &wi, panel_row, vis_cols,
                                      name_fg, member_fg, type_fg, val_fg,
                                      scope_fg, expand_fg, row_bg);
        }
    }

    _dbg_lens_render(cvs, state, ds, di, panel_start, body_rows);

    /* controls hint line at bottom */
    if (vis_rows > 0)
    {
        u32 hint_row = vis_rows - 1;
        if (state && state->dbg_search_active)
        {
            /* search bar */
            color_t bar_bg = 0xFF1A2A3A;
            for (u32 c = 0; c < vis_cols; c++)
            {
                canvas_glyph(cvs, c, hint_row, ' ', bar_bg, bar_bg);
            }
            u32 hc = 1;
            _dbg_draw_str(cvs, hc, hint_row, "Search: ", 0xFF88CCFF, bar_bg);
            hc += 8;
            for (u32 si = 0; si < state->dbg_search_len && hc < vis_cols - 1; si++)
            {
                canvas_glyph(cvs, hc, hint_row, (u8)state->dbg_search_text[si],
                             COL_WHITE, bar_bg);
                hc++;
            }
            /* blinking cursor */
            if (hc < vis_cols)
            {
                canvas_glyph(cvs, hc, hint_row, '_', 0xFF88CCFF, bar_bg);
            }
            /* match indicator */
            u32 mc = vis_cols > 12 ? vis_cols - 12 : 0;
            if (state->dbg_search_len > 0)
            {
                if (state->dbg_search_match != ~0u)
                {
                    _dbg_draw_str(cvs, mc, hint_row, "[found]", 0xFF66DD99, bar_bg);
                }
                else
                {
                    _dbg_draw_str(cvs, mc, hint_row, "[no match]", 0xFFDD6666, bar_bg);
                }
            }
        }
        else
        {
            _dbg_draw_str(cvs, 1, hint_row,
                "F5 Cont | F6 Stop | F7 Into | F8 Over | F10 Out | V Lens | Enter Toggle",
                0xFF666666, panel_bg);
        }
    }

    canvas_present(cvs);
}

/* ==================================================================== */
/*  F5 child execution (W-021..W-026)                                   */
/* ==================================================================== */

static int32_t _pre_exec_plant_bps(uint32_t hook_id, void *payload, void *userdata)
{
    (void)hook_id;
    compiler_ctx_t *cc = (compiler_ctx_t *)payload;
    debug_session_t *ds = (debug_session_t *)userdata;
    if (!cc || !ds)
    {
        return HOOK_CONTINUE;
    }

    /* always free old top_level_dbg and adopt cc->top_level_dbg (even if !cc->stmt_map) */
    if (cc->flags & CCF_DEBUG)
    {
        if (ds->top_level_dbg)
        {
            if (ds->top_level_dbg->vars)
            {
                for (u32 fi = 0; fi < ds->top_level_dbg->var_count; fi++)
                {
                    free(ds->top_level_dbg->vars[fi].name);
                }
                free(ds->top_level_dbg->vars);
            }
            free(ds->top_level_dbg);
            ds->top_level_dbg = (0);
        }
        if (cc->top_level_dbg)
        {
            ds->top_level_dbg = cc->top_level_dbg;
            cc->top_level_dbg = (0);
        }
    }

    if (!cc->stmt_map || cc->stmt_map->count == 0)
    {
        return HOOK_CONTINUE;
    }

    stmt_map_t *nw = cc->stmt_map;
    for (u32 i = 0; i < nw->count; i++)
    {
        u64 ca = nw->entries[i].code_addr;
        if (ca != 0)
        {
            if (ds->top_code_base == 0 || ca < ds->top_code_base)
            {
                ds->top_code_base = ca;
            }
            if (ca + 4096 > ds->top_code_limit)
            {
                ds->top_code_limit = ca + 4096;
            }
        }
    }

    /* merge new stmt_map entries into debug session's existing map */
    u32 old_count = ds->stmt_map ? ds->stmt_map->count : 0;
    if (_dbg_merge_stmt_map(ds, nw))
    {
        nw = (0);
    }
    cc->stmt_map = (0);

    /* plant breakpoints matching newly registered statements */
    dbg_plant_pending_bps(ds);

    /* arm first_stop_addr on the first newly added entry without a user BP or 0xCC */
    if (ds->stop_at_first || ds->step_mode == DBG_STEP_INTO
        || ds->step_mode == DBG_STEP_OVER)
    {
        stmt_entry_t *cand_arr = nw ? nw->entries : ds->stmt_map->entries;
        u32 cand_start = nw ? 0 : old_count;
        u32 cand_end = nw ? nw->count : ds->stmt_map->count;
        for (u32 ci = cand_start; ci < cand_end; ci++)
        {
            u64 addr = cand_arr[ci].code_addr;
            if (!addr)
            {
                continue;
            }
            if (dbg_bp_find_by_addr(ds, addr))
            {
                continue;
            }
            if (*(volatile u8 *)addr == 0xCC)
            {
                continue;
            }
            ds->first_stop_addr = addr;
            ds->first_stop_byte = *(volatile u8 *)addr;
            *(volatile u8 *)addr = 0xCC;
            ds->stop_at_first = false;
            dbg_printf("DBG:FIRST_STOP planted at 0x%llx line=%u\n",
                       (unsigned long long)addr, cand_arr[ci].source_line);
            break;
        }
    }

    if (nw)
    {
        free(nw->entries);
        free(nw);
    }
    return HOOK_CONTINUE;
}

static void _child_err_emit(char c)
{
    task_t *self = task_current();
    if (self && self->parent && self->parent->proc_data)
    {
        _output_append_char((paradise_state_t *)self->parent->proc_data, c);
    }
    win_sink_emit(c);
}

static void _child_entry(void)
{
    dbg_serial("CHILD:ALIVE\r\n");
    task_t *self = task_current();
    dbg_serial("CHILD:SELF-OK\r\n");

    /* request a window from the WM via win_api */
    u16 scr_w = wm_get_width();
    u16 scr_h = wm_get_height();
    u16 child_w = 800;
    u16 child_h = 600;
    if (child_w > scr_w)
    {
        child_w = scr_w - 20;
    }
    if (child_h > scr_h)
    {
        child_h = scr_h - 40;
    }
    dbg_serial("CHILD:PRE-WIN\r\n");
    window_t *win = win_create(child_w, child_h);
    dbg_serial("CHILD:WIN-OK\r\n");

    /* position child window in the right half of the screen */
    if (win)
    {
        u16 right_x = scr_w / 2;
        u16 top_y = FONT_CELL_H;
        wm_move(win, right_x, top_y);

        /* wire output through shared window text sink (window_t.text),
         * mirroring TASK_CHAN_ERR into Paradise's clickable Output panel */
        self->sink[TASK_CHAN_OUT].emit = win_sink_emit;
        self->sink[TASK_CHAN_ERR].emit = _child_err_emit;
        win_clear(win);
    }
    dbg_serial("CHILD:CVS-OK\r\n");

    /* read snapshot from parent's proc_data */
    paradise_state_t *parent_state = (paradise_state_t *)self->parent->proc_data;
    char *snap = parent_state ? parent_state->child_snapshot : (0);

    /* check if parent requested a debug run (F5, not F4) */
    debug_session_t *ds = parent_state ? parent_state->debug_session : (0);
    u32 dbg_flags = CCF_LIVE;
    if (ds && parent_state->child_run_debug)
    {
        dbg_flags = CCF_DEBUG | CCF_LIVE;
    }
    else
    {
        ds = (0);
    }

    dbg_serial("CHILD:SNAP-OK\r\n");

    /* compile and execute the snapshot */
    if (snap)
    {
        dbg_serial("CHILD:PRE-CTX\r\n");
        const char *cfname = (parent_state && parent_state->child_filename[0])
                           ? parent_state->child_filename : "F5";
        compiler_ctx_t *cc = compiler_ctx_new(snap, dbg_flags, (char *)cfname);
        if (cc)
        {
            /* if debugging, wire session and pre-allocate maps */
            if (dbg_flags & CCF_DEBUG)
            {
                cc->probe_map = (probe_map_t *)malloc(sizeof(probe_map_t));
                if (cc->probe_map)
                {
                    memset(cc->probe_map, 0, sizeof(probe_map_t));
                }
                ds->probe_map = cc->probe_map;
                ds->target_task_id = (u32)self->id;
                g_dbg_session = ds;
            }

            cc->abort_on_error = true;
            uint32_t pre_exec_h = 0u;
            if (dbg_flags & CCF_DEBUG)
            {
                pre_exec_h = hook_on_tagged(HOOK_LANG_PRE_EXEC, _pre_exec_plant_bps, ds,
                                            HOOK_F_TASK_LOCAL, 0, "paradise_pre_exec");
            }
            dbg_serial("CHILD:PRE-EXEC\r\n");
            exec_cmd_line(cc);
            if (pre_exec_h != 0u)
            {
                hook_off(pre_exec_h);
            }
            dbg_serial("CHILD:POST-EXEC\r\n");

            /* dump probe map for debugging */
            if (cc->probe_map)
            {
                dbg_printf("DBG:PROBE_MAP count=%u\n", cc->probe_map->count);
                for (u32 pi = 0; pi < cc->probe_map->count; pi++)
                {
                    debug_probe_t *dp = &cc->probe_map->probes[pi];
                    dbg_printf("  P[%u] line=%u seq=%u\n", pi, dp->source_line, dp->func_seq);
                }
            }

            if (cc->error_cnt > 0 && parent_state)
            {
                snprintf(parent_state->run_chip_cmd,
                         sizeof(parent_state->run_chip_cmd),
                         "Errors (%s)", cfname);
                parent_state->output_panel_open = true;
                parent_state->output_dirty = true;
                if (self->parent)
                {
                    task_wake(self->parent);
                }
            }

            if (ds && ds->probe_map == cc->probe_map)
            {
                ds->probe_map = (0);
            }
            compiler_ctx_del(cc);
            dbg_serial("CHILD:CTX-DEL\r\n");
        }
    }

    /* signal program exit to debugger */
    if (ds && (dbg_flags & CCF_DEBUG))
    {
        dbg_session_reset_child(ds, true);
        ds->stop_reason = DBG_STOP_EXIT;
        ds->stopped_line = 0;
        ds->stop_generation++;
        if (self->parent)
        {
            task_wake(self->parent);
        }
    }

    if (!self->window || wm_should_close(self->window))
    {
        dbg_serial("CHILD:CLOSE-REQUESTED\r\n");
        return;
    }

    dbg_serial("CHILD:DONE\r\n");

    /* program finished (or failed to compile): hand keyboard focus back to
       the editor.  Without this the F5-child window keeps focus, so typing,
       F4 re-run and Ctrl+S silently go to a dead window until you click. */
    if (self->parent && wm_get_focused() == self->window && self->parent->window
        && !(self->parent->window->flags & WF_MINIMIZED))
    {
        win_focus(self->parent->window);
        task_wake(self->parent);
    }
    /* stay alive (ADR-B01b) -- idle loop until WM destroys our window */
    for (;;)
    {
        event_t ev = event_poll(&self->events);
        if (ev.type == EV_MSG && ev.msg.code == MSG_WM_WINDOW_DESTROYED)
        {
            break;
        }
        if (ev.type == EV_NONE)
        {
            task_sleep();
        }
    }

    /* cleanup */
    dbg_serial("CHILD:EXIT\r\n");
}

static char *_doc_snapshot(doc_buffer_t *buf)
{
    u32 total = 0;
    for (u32 i = 0; i < buf->line_count; i++)
    {
        total += buf->lines[i]->len;
        if (i + 1 < buf->line_count)
        {
            total++;
        }
    }

    char *snap = (char *)malloc(total + 1);
    if (!snap)
    {
        return (0);
    }

    u32 pos = 0;
    for (u32 i = 0; i < buf->line_count; i++)
    {
        memcpy(snap + pos, buf->lines[i]->text, buf->lines[i]->len);
        pos += buf->lines[i]->len;
        if (i + 1 < buf->line_count)
        {
            snap[pos++] = '\n';
        }
    }
    snap[pos] = '\0';
    return snap;
}

static void _kill_child(void)
{
    task_t *child = task_find_child(task_current(), "F5-child");
    if (child)
    {
        task_kill(child->id);
    }
}

static void _spawn_child_doc(doc_buffer_t *buf, bool run_debug)
{
    paradise_state_t *state = (paradise_state_t *)task_current()->proc_data;
    if (!state || !buf)
    {
        return;
    }

    _para_reset_child_session(state, false);
    if (!state->run_chip_running)
    {
        state->output_len = 0;
        state->output_buf[0] = '\0';
        state->output_panel_open = false;
    }

    strncpy(state->child_filename, buf->filename, sizeof(state->child_filename) - 1);
    state->child_filename[sizeof(state->child_filename) - 1] = '\0';
    state->debug_buf = buf;
    state->child_run_debug = run_debug;

    char *snap = _doc_snapshot(buf);
    if (!snap)
    {
        state->debug_buf = (0);
        return;
    }

    if (state->child_snapshot)
    {
        free(state->child_snapshot);
    }
    state->child_snapshot = snap;

    int child_id = task_create("F5-child", _child_entry);
    if (child_id < 0)
    {
        free(state->child_snapshot);
        state->child_snapshot = (0);
        state->debug_buf = (0);
    }
}

static void _f5_spawn(doc_buffer_t *buf)
{
    _spawn_child_doc(buf, true);
}

/* ==================================================================== */
/*  _bp_shift_buf / _bp_adjust_lines_span -- shift BP line numbers      */
/* ==================================================================== */

/* Shift 1-based BP lines strictly greater than min_line_1 by delta
 * (pass min_line_1 = 0 to shift all breakpoints, e.g. line 0 insert). */
static void _bp_shift_buf(paradise_state_t *state, doc_buffer_t *buf,
                          u32 min_line_1, i32 delta)
{
    if (!state || !buf || delta == 0)
    {
        return;
    }
    if (_bp_uses_ds(state, buf))
    {
        debug_session_t *ds = state->debug_session;
        for (u32 i = 0; i < ds->bp_count; i++)
        {
            if (ds->breakpoints[i].line > min_line_1)
            {
                ds->breakpoints[i].line = (u32)((i32)ds->breakpoints[i].line + delta);
            }
        }
        return;
    }
    para_tab_t *tab = _tab_find_for_buf(state, buf);
    if (!tab)
    {
        return;
    }
    for (u32 i = 0; i < tab->bp_count; i++)
    {
        if (tab->bp_lines[i] > min_line_1)
        {
            tab->bp_lines[i] = (u32)((i32)tab->bp_lines[i] + delta);
        }
    }
}

static void _bp_adjust_lines_span(paradise_state_t *state, doc_buffer_t *buf,
                                  u32 first_removed, u32 count)
{
    if (!state || !buf || count == 0)
    {
        return;
    }
    u32 del_start = first_removed + 1;
    u32 del_end = first_removed + count;
    if (_bp_uses_ds(state, buf))
    {
        debug_session_t *ds = state->debug_session;
        u32 i = 0;
        while (i < ds->bp_count)
        {
            u32 ln = ds->breakpoints[i].line;
            if (ln >= del_start && ln <= del_end)
            {
                dbg_remove_breakpoint(ds, ln);
                continue;
            }
            if (ln > del_end)
            {
                ds->breakpoints[i].line = ln - count;
            }
            i++;
        }
        return;
    }
    para_tab_t *tab = _tab_find_for_buf(state, buf);
    if (!tab)
    {
        return;
    }
    u32 i = 0;
    while (i < tab->bp_count)
    {
        u32 ln = tab->bp_lines[i];
        if (ln >= del_start && ln <= del_end)
        {
            _tab_bp_remove_at(tab, i);
            continue;
        }
        if (ln > del_end)
        {
            tab->bp_lines[i] = ln - count;
        }
        i++;
    }
}

/* ==================================================================== */
/*  _f4_spawn -- run without debugger (spawn child, ignore breakpoints) */
/* ==================================================================== */

static void _f4_spawn(doc_buffer_t *buf)
{
    _spawn_child_doc(buf, false);
}

/* ==================================================================== */
/*  Entry point -- v2 windowed editor (W-019)                           */
/* ==================================================================== */

static void _output_wake_cb(void *ctx)
{
    task_t *t = task_find((u32)(uintptr_t)ctx);
    if (t)
    {
        task_wake(t);
    }
}

static void _editor_flush_render(paradise_state_t *state,
                                 doc_buffer_t *buf, canvas_t *cvs)
{
    if (!state || !state->render_dirty)
    {
        return;
    }

    state->render_dirty = false;
    if (state->assets_dirty)
    {
        state->assets_dirty = false;
        _doc_refresh_assets_buf(buf, state->asset_region_raw_open);
    }

    u32 vis_rows = _calc_vis_rows(state, cvs);
    if (state->scroll_ensure_dirty)
    {
        state->scroll_ensure_dirty = false;
        doc_scroll_ensure_visible(buf, vis_rows);
    }

    _editor_render(buf, cvs);
    if (state->debug_stopped_line > 0 && _tab_is_debug_active(state, buf))
    {
        _debug_panel_render(cvs, state->debug_session);
    }
    if (state->ac_active)
    {
        _ac_render_popup(state, buf, cvs);
    }
}

/* action: -1 = collapse, 0 = toggle, +1 = expand */
static void _dbg_panel_apply_item_action(paradise_state_t *state, canvas_t *cvs,
                                         i32 action, bool allow_mmio_sample)
{
    debug_session_t *ds = state->debug_session;
    debug_info_t *di = dbg_get_func_debug_info(ds);
    dbg_walk_item_t wi;
    if (_dbg_walk_item(state, ds, di, state->debug_panel_cursor, &wi))
    {
        if (wi.is_header && wi.scope == 'L')
        {
            state->locals_collapsed = (action == 0)
                                    ? !state->locals_collapsed : (action < 0);
        }
        else if (wi.is_header && wi.scope == 'G')
        {
            state->globals_collapsed = (action == 0)
                                     ? !state->globals_collapsed : (action < 0);
        }
        else
        {
            u64 mmio_addr = 0;
            u32 mmio_width = 4;
            if (allow_mmio_sample && _dbg_item_mmio_target(&wi, &mmio_addr, &mmio_width))
            {
                _dbg_mmio_sample_now(state, ds, mmio_addr, mmio_width);
            }
            else if (!wi.is_header && wi.cls && wi.addr
                     && _dbg_is_expandable(wi.cls, wi.addr, wi.elem_count))
            {
                if (action == 0)
                {
                    _dbg_toggle_expanded(state, wi.addr, wi.depth);
                }
                else
                {
                    _dbg_set_expanded(state, wi.addr, wi.depth, action > 0);
                }
            }
        }
        _dbg_panel_clamp(state, cvs, ds, di);
    }
}

static bool _confirm_exit(paradise_state_t *s, canvas_t *cvs)
{
    for (u8 i = 0; i < s->tab_count; ++i)
    {
        if (s->tabs[i].buf && s->tabs[i].buf->modified)
        {
            _editor_flush_render(s, s->active_buf, cvs);
            return win_confirm("Unsaved Changes", "Discard unsaved changes in all tabs?");
        }
    }
    return true;
}

void paradise_entry(void)
{
    dbg_serial("PARADISE:ALIVE\r\n");
    task_t *self = task_current();

    /* allocate per-instance state and wire proc_data */
    paradise_state_t *state = (paradise_state_t *)malloc(sizeof(paradise_state_t));
    if (!state)
    {
        dbg_serial("PARADISE: state alloc failed\r\n");
        return;
    }
    memset(state, 0, sizeof(paradise_state_t));
    state->drawer_sel_color = 0xFF000000u | COL_LIGHT_BLUE;
    state->last_mouse_x = -1;
    state->last_mouse_y = -1;
    self->proc_data = state;

    /* request a window from the WM via IPC */
    if (!event_get_wm_task())
    {
        dbg_serial("PARADISE: no WM task\r\n");
        self->proc_data = (0);
        free(state);
        return;
    }

    /* keep Paradise's editor canvas isolated from kernel printf/cprintf */
    task_detach_console();

    /* create a small initial window, then maximize to fill below topbar */
    window_t *win = win_create(640, 400);
    if (!win || !win->canvas)
    {
        dbg_serial("PARADISE: window creation failed\r\n");
        self->proc_data = (0);
        free(state);
        return;
    }
    /* win_create auto-attaches win_sink_emit; keep Paradise's editor canvas detached */
    task_detach_console();
    canvas_t *cvs = win->canvas;

    /* maximize: fill screen below topbar */
    state->editor_window = win;
    win->flags |= WF_CONFIRM_CLOSE;
    win_maximize(win);
    cvs = win->canvas;

    /* create the document buffer */
    doc_buffer_t *buf = doc_buffer_create();
    if (!buf)
    {
        dbg_serial("PARADISE: doc_buffer_create failed\r\n");
        win_destroy(win);
        self->proc_data = (0);
        free(state);
        return;
    }

    /* load pending file if any */
    if (self->cmdline[0] != '\0')
    {
        _editor_load(state, buf, self->cmdline);
        self->cmdline[0] = 0;
    }

    /* create debug session eagerly so breakpoints can be set before F5 */
    state->debug_session = dbg_session_create(0, (0));

    /* wire menu system and initial tab */
    memset(&state->tabs[0], 0, sizeof(para_tab_t));
    state->tabs[0].buf = buf;
    state->tab_count = 1;
    state->active_tab = 0;
    state->active_buf = buf;
    _menu_bar_init(state);
    _menu_bar_populate(state);

    /* initial render */
    u32 vis_rows = _calc_vis_rows(state, cvs);
    doc_scroll_ensure_visible(buf, vis_rows);
    _editor_render(buf, cvs);
    _update_title(state, buf);

    /* main editor loop -- event-driven */
    int win_already_destroyed = 0;
    for (;;)
    {
        buf = state->active_buf;
        if (state->debug_buf && !state->child_run_debug && !_tab_child_alive(state))
        {
            _tab_sync_ds_on_child_end(state);
        }
        event_t ev = event_poll(&self->events);

        if (ev.type == EV_NONE)
        {
            /* check if debug child has stopped (new stop event) */
            debug_session_t *ds = state->debug_session;
            if (ds && ds->stop_reason != DBG_STOP_NONE
                && ds->stop_generation != state->last_stop_gen)
            {
                state->last_stop_gen = ds->stop_generation;

                if (ds->stop_reason == DBG_STOP_EXIT)
                {
                    /* child finished -- clear debug UI and sync tab BPs */
                    dbg_session_reset_child(ds, false);
                    _dbg_clear_ui_state(state);
                    _tab_sync_ds_on_child_end(state);

                    vis_rows = _calc_vis_rows(state, cvs);
                    state->scroll_ensure_dirty = true;
                    state->render_dirty = true;
                }
                else
                {
                    /* if user is viewing another tab when a BP hits, jump to debugged tab */
                    if (state->debug_buf && state->active_buf != state->debug_buf)
                    {
                        for (u8 ti = 0; ti < state->tab_count; ti++)
                        {
                            if (state->tabs[ti].buf == state->debug_buf)
                            {
                                _tab_switch(state, ti);
                                buf = state->active_buf;
                                break;
                            }
                        }
                    }
                    u64 cur_rbp = ds->trap_frame ? ds->trap_frame->rbp : ds->stopped_rbp;
                    state->debug_stopped_line = ds->stopped_line;
                    if (cur_rbp == 0 || cur_rbp != state->last_stopped_rbp)
                    {
                        state->debug_panel_focus = false;
                        state->debug_panel_scroll = 0;
                        state->debug_panel_cursor = 0;
                        _dbg_clear_all_expanded(state);
                    }
                    state->last_stopped_rbp = cur_rbp;
                    _dbg_search_close(state);

                    /* recalculate vis_rows accounting for debug panel */
                    vis_rows = _calc_vis_rows(state, cvs);

                    /* move cursor to stopped line and scroll into view */
                    if (ds->stopped_line > 0 && ds->stopped_line <= buf->line_count)
                    {
                        _doc_unfold_at(state, buf, ds->stopped_line - 1);
                        buf->cursor_row = ds->stopped_line - 1;
                        buf->cursor_col = 0;
                        state->scroll_ensure_dirty = true;
                    }

                    state->render_dirty = true;
                }
            }

            if (state->output_dirty)
            {
                unsigned long now_ms = pit_get_uptime_ms();
                if (!state->run_chip_running
                    || (now_ms - state->last_output_render_ms) >= 30)
                {
                    state->output_dirty = false;
                    state->output_timer_pending = false;
                    state->last_output_render_ms = now_ms;
                    vis_rows = _calc_vis_rows(state, cvs);
                    state->render_dirty = true;
                }
                else if (!state->output_timer_pending)
                {
                    unsigned long rem = 30 - (now_ms - state->last_output_render_ms);
                    if (rem == 0)
                    {
                        rem = 1;
                    }
                    state->output_timer_pending = true;
                    timer_add(_output_wake_cb, (void *)(uintptr_t)self->id,
                              (uint32_t)rem, 1);
                }
            }

            if (state->render_dirty)
            {
                _editor_flush_render(state, buf, cvs);
                vis_rows = _calc_vis_rows(state, cvs);
            }

            task_sleep();
            continue;
        }

        if (ev.type == EV_KEY_PRESS)
        {
            u8 sc   = ev.key.scancode;
            if (sc == SC_LSHIFT || sc == SC_RSHIFT || sc == SC_LCTRL ||
                sc == SC_LALT || sc == SC_CAPSLOCK)
            {
                continue;
            }
            u8 mods = ev.key.modifiers;
            char ch  = ev.key.ascii;
            state->status_msg[0] = '\0';

            if (sc == SC_ESCAPE)
            {
                if (state->menu_bar.open_menu >= 0)
                {
                    _menu_close(state);
                    goto after_key;
                }
                if (state->ac_active)
                {
                    state->ac_active = 0;
                    goto after_key;
                }
                if (state->find_active != 0)
                {
                    _find_close(state);
                    goto after_key;
                }
                if (state->debug_stopped_line > 0 && state->debug_panel_focus
                    && state->dbg_search_active)
                {
                    _dbg_search_close(state);
                    goto after_key;
                }
                if (state->debug_stopped_line > 0 && state->debug_panel_focus)
                {
                    state->debug_panel_focus = false;
                    goto after_key;
                }
                if (state->output_panel_open)
                {
                    state->output_panel_open = false;
                    goto after_key;
                }
                if (!_confirm_exit(state, cvs)) { goto after_key; }
                break;
            }

            /* autocomplete popup key dispatch */
            if (state->ac_active)
            {
                if (sc == SC_UP_ARROW)
                {
                    if (state->ac_selected > 0)
                    {
                        state->ac_selected--;
                    }
                    goto after_key;
                }
                if (sc == SC_DOWN_ARROW)
                {
                    if (state->ac_selected < state->ac_count - 1)
                    {
                        state->ac_selected++;
                    }
                    goto after_key;
                }
                if (sc == SC_ENTER || sc == SC_TAB)
                {
                    _ac_insert(state);
                    state->assets_dirty = true;
                    goto after_key;
                }
                /* any other key closes popup and falls through */
                state->ac_active = 0;
            }

            if (mods & MOD_CTRL)
            {
                if (sc == SC_HOME)
                {
                    doc_sel_clear(buf);
                    doc_cursor_ctrl_home(buf);
                }
                else if (sc == SC_END)
                {
                    doc_sel_clear(buf);
                    doc_cursor_ctrl_end(buf);
                }
                else if (sc == SC_ENTER)  /* Ctrl+Enter: hot-patch current function */
                {
                    _editor_flush_render(state, buf, cvs);
                    _hotpatch_current_item(state, buf);
                }
                else if (sc == SC_N)  /* Ctrl+N / Ctrl+Shift+N */
                {
                    _editor_flush_render(state, buf, cvs);
                    if (ev.key.modifiers & MOD_SHIFT)
                    {
                        _doc_new_from_template(state);
                    }
                    else
                    {
                        _doc_new_blank(state);
                    }
                    state->assets_dirty = true;
                    goto after_key;
                }
                else if (sc == 0x1E)  /* Ctrl+A: select all */
                {
                    if (buf->line_count > 0)
                    {
                        buf->sel_active = 1;
                        buf->sel_anchor_row = 0;
                        buf->sel_anchor_col = 0;
                        buf->cursor_row = buf->line_count - 1;
                        buf->cursor_col = buf->lines[buf->cursor_row]->len;
                    }
                }
                else if (sc == 0x1F)  /* Ctrl+S / Ctrl+Shift+S */
                {
                    if (ev.key.modifiers & MOD_SHIFT)
                    {
                        _editor_flush_render(state, buf, cvs);
                        _save_as_dialog(state);
                    }
                    else
                    {
                        if (!buf->filename[0]) { _editor_flush_render(state, buf, cvs); }
                        _doc_save(state);
                    }
                }
                else if (sc == 0x18)  /* Ctrl+O */
                {
                    _editor_flush_render(state, buf, cvs);
                    _open_dialog(state);
                    state->assets_dirty = true;
                }
                else if (sc == 0x13)  /* Ctrl+R: insert/edit living asset */
                {
                    _editor_flush_render(state, buf, cvs);
                    _ctrl_r_modal(state, buf);
                    state->assets_dirty = true;
                }
                else if (sc == 0x2E)  /* Ctrl+C */
                {
                    _clipboard_copy(buf);
                }
                else if (sc == 0x2D)  /* Ctrl+X */
                {
                    _edit_cut(state, buf);
                    state->assets_dirty = true;
                }
                else if (sc == 0x2F)  /* Ctrl+V */
                {
                    _edit_paste(state, buf);
                    state->assets_dirty = true;
                }
                else if (sc == 0x20)  /* Ctrl+D: delete current line */
                {
                    state->assets_dirty = true;
                    doc_sel_clear(buf);
                    if (_line_is_asset(buf, buf->cursor_row))
                    {
                        _asset_delete_block(state, buf);
                        _update_title(state, buf);
                        goto after_key;
                    }
                    u8 was_modified = buf->modified;
                    u32 del_row = buf->cursor_row;
                    if (buf->line_count > 1)
                    {
                        ed_line_t *dln = buf->lines[del_row];
                        if (!_undo_in_progress)
                        {
                            u32 ulen = dln->len + 1;
                            bool trailing_nl = (del_row < buf->line_count - 1);
                            u32 urow = trailing_nl ? del_row : (del_row - 1);
                            u32 ucol = trailing_nl ? 0 : buf->lines[del_row - 1]->len;
                            char tmp_stack[256];
                            char *tmp = (ulen <= sizeof(tmp_stack))
                                      ? tmp_stack : (char *)malloc(ulen);
                            if (tmp)
                            {
                                if (trailing_nl)
                                {
                                    if (dln->len > 0) { memcpy(tmp, dln->text, dln->len); }
                                    tmp[dln->len] = '\n';
                                }
                                else
                                {
                                    tmp[0] = '\n';
                                    if (dln->len > 0) { memcpy(tmp + 1, dln->text, dln->len); }
                                }
                                _undo_record(buf, UNDO_DELETE_TEXT, urow, ucol,
                                             buf->cursor_row, buf->cursor_col, tmp, ulen);
                                if (tmp != tmp_stack) { free(tmp); }
                            }
                        }
                        ed_line_destroy(dln);
                        for (u32 i = del_row; i < buf->line_count - 1; i++)
                        {
                            buf->lines[i] = buf->lines[i + 1];
                        }
                        buf->line_count--;
                        buf->lines[buf->line_count] = (0);
                        if (buf->cursor_row >= buf->line_count)
                        {
                            buf->cursor_row = buf->line_count - 1;
                        }
                        if (buf->cursor_col > buf->lines[buf->cursor_row]->len)
                        {
                            buf->cursor_col = buf->lines[buf->cursor_row]->len;
                        }
                        _bp_adjust_lines_span(state, buf, del_row, 1);
                    }
                    else
                    {
                        ed_line_t *ln = buf->lines[0];
                        if (ln->len > 0)
                        {
                            _undo_record(buf, UNDO_DELETE_TEXT, 0, 0,
                                         buf->cursor_row, buf->cursor_col,
                                         ln->text, ln->len);
                        }
                        ln->len = 0;
                        buf->cursor_col = 0;
                    }
                    buf->modified = 1;
                    if (!was_modified)
                    {
                        _update_title(state, buf);
                    }
                }
                else if (sc == 0x21)  /* Ctrl+F */
                {
                    if (state->debug_stopped_line > 0 && state->debug_panel_focus)
                    {
                        _dbg_search_open(state);
                    }
                    else
                    {
                        _find_open(state);
                    }
                }
                else if (sc == 0x22)  /* Ctrl+G */
                {
                    _editor_flush_render(state, buf, cvs);
                    _goto_line_dialog(state, buf);
                }
                else if (sc == 0x23)  /* H: Ctrl+H = Symbol Info, Ctrl+Shift+H = Replace */
                {
                    if (ev.key.modifiers & MOD_SHIFT)
                    {
                        _find_open(state);
                        state->find_active = 2;
                    }
                    else
                    {
                        _editor_flush_render(state, buf, cvs);
                        _symbol_info(state, buf);
                    }
                }
                else if (sc == 0x2C)  /* Ctrl+Z */
                {
                    undo_entry_t *ue = undo_pop(&buf->undo);
                    if (ue)
                    {
                        _undo_apply(buf, ue, true);
                        _update_title(state, buf);
                        state->assets_dirty = true;
                    }
                }
                else if (sc == 0x15)  /* Ctrl+Y */
                {
                    undo_entry_t *ue = undo_pop_redo(&buf->undo);
                    if (ue)
                    {
                        _undo_apply(buf, ue, false);
                        _update_title(state, buf);
                        state->assets_dirty = true;
                    }
                }
                else if (sc == SC_TAB)  /* Ctrl+Tab -- toggle debug panel focus */
                {
                    if (state->debug_stopped_line > 0)
                    {
                        state->debug_panel_focus = !state->debug_panel_focus;
                        if (!state->debug_panel_focus)
                        {
                            _dbg_search_close(state);
                        }
                    }
                }
                else if (sc == SC_PGUP)  /* Ctrl+PgUp: previous tab */
                {
                    if (state->tab_count > 1)
                    {
                        u8 prev = (u8)((state->active_tab + state->tab_count - 1)
                                       % state->tab_count);
                        _tab_switch(state, prev);
                    }
                }
                else if (sc == SC_PGDN)  /* Ctrl+PgDn: next tab */
                {
                    if (state->tab_count > 1)
                    {
                        u8 next = (u8)((state->active_tab + 1) % state->tab_count);
                        _tab_switch(state, next);
                    }
                }
                else if (sc == 0x11)  /* Ctrl+W: close tab */
                {
                    _editor_flush_render(state, buf, cvs);
                    _tab_close(state, state->active_tab);
                }
                else if (sc == 0x14)  /* Ctrl+T: new tab */
                {
                    _editor_flush_render(state, buf, cvs);
                    _tab_open_new(state, (0));
                }
                else if (sc == 0x39)  /* Ctrl+Space -- autocomplete */
                {
                    _ac_trigger(state);
                }
                buf = state->active_buf;
                goto after_key;
            }

            /* find bar key routing */
            if (state->find_active != 0)
            {
                if (sc == SC_F3)
                {
                    if (mods & MOD_SHIFT)
                    {
                        _find_next(state, buf, -1);
                    }
                    else
                    {
                        _find_next(state, buf, +1);
                    }
                }
                else
                {
                    _find_bar_key(state, buf, sc, mods, ch);
                    state->assets_dirty = true;
                }
                goto after_key;
            }

            /* debug panel search key routing */
            if (state->dbg_search_active && state->debug_panel_focus)
            {
                if (sc == SC_ESCAPE)
                {
                    _dbg_search_close(state);
                }
                else if (sc == SC_ENTER)
                {
                    /* Enter on search: find next match */
                    _dbg_search_find(state, state->debug_session, cvs, +1, false);
                }
                else if (sc == SC_BACKSPACE)
                {
                    if (state->dbg_search_len > 0)
                    {
                        state->dbg_search_len--;
                        state->dbg_search_text[state->dbg_search_len] = '\0';
                        state->dbg_search_cursor = state->dbg_search_len;
                        _dbg_search_find(state, state->debug_session, cvs, +1, true);
                    }
                }
                else if (sc == SC_F3)
                {
                    _dbg_search_find(state, state->debug_session, cvs,
                                     (mods & MOD_SHIFT) ? -1 : +1, false);
                }
                else if (ch >= 0x20 && ch < 0x7F
                         && state->dbg_search_len < DBG_SEARCH_MAX_LEN - 1)
                {
                    state->dbg_search_text[state->dbg_search_len] = (char)ch;
                    state->dbg_search_len++;
                    state->dbg_search_text[state->dbg_search_len] = '\0';
                    state->dbg_search_cursor = state->dbg_search_len;
                    _dbg_search_find(state, state->debug_session, cvs, +1, true);
                }
                goto after_key;
            }

            if (state->debug_stopped_line > 0 && state->debug_panel_focus
                && !state->dbg_search_active && sc == 0x2F)
            {
                state->watch_lens_active = !state->watch_lens_active;
                goto after_key;
            }

            if (mods & MOD_SHIFT)
            {
                switch (sc)
                {
                    case SC_LEFT_ARROW:  doc_sel_start(buf); doc_cursor_left(buf);  goto after_key;
                    case SC_RIGHT_ARROW: doc_sel_start(buf); doc_cursor_right(buf); goto after_key;
                    case SC_UP_ARROW:    doc_sel_start(buf); doc_cursor_up(buf);    goto after_key;
                    case SC_DOWN_ARROW:  doc_sel_start(buf); doc_cursor_down(buf);  goto after_key;
                    case SC_HOME:        doc_sel_start(buf); doc_cursor_home(buf);  goto after_key;
                    case SC_END:         doc_sel_start(buf); doc_cursor_end(buf);   goto after_key;
                }
            }

            switch (sc)
            {
                case SC_UP_ARROW:
                    if (state->debug_stopped_line > 0 && state->debug_panel_focus)
                    {
                        _dbg_panel_move_cursor(state, cvs, state->debug_session,
                                               dbg_get_func_debug_info(state->debug_session), -1);
                    }
                    else
                    {
                        doc_sel_clear(buf);
                        doc_cursor_up(buf);
                    }
                    break;
                case SC_DOWN_ARROW:
                    if (state->debug_stopped_line > 0 && state->debug_panel_focus)
                    {
                        _dbg_panel_move_cursor(state, cvs, state->debug_session,
                                               dbg_get_func_debug_info(state->debug_session), 1);
                    }
                    else
                    {
                        doc_sel_clear(buf);
                        doc_cursor_down(buf);
                    }
                    break;
                case SC_LEFT_ARROW:
                    if (state->debug_stopped_line > 0 && state->debug_panel_focus)
                    {
                        _dbg_panel_apply_item_action(state, cvs, -1, false);
                    }
                    else
                    {
                        doc_sel_clear(buf);
                        doc_cursor_left(buf);
                    }
                    break;
                case SC_RIGHT_ARROW:
                    if (state->debug_stopped_line > 0 && state->debug_panel_focus)
                    {
                        _dbg_panel_apply_item_action(state, cvs, +1, false);
                    }
                    else
                    {
                        doc_sel_clear(buf);
                        doc_cursor_right(buf);
                    }
                    break;
                case SC_HOME:
                    if (state->debug_stopped_line > 0 && state->debug_panel_focus)
                    {
                        state->debug_panel_cursor = 0;
                        _dbg_panel_clamp(state, cvs, state->debug_session,
                                         dbg_get_func_debug_info(state->debug_session));
                    }
                    else
                    {
                        doc_sel_clear(buf);
                        doc_cursor_home(buf);
                    }
                    break;
                case SC_END:
                    if (state->debug_stopped_line > 0 && state->debug_panel_focus)
                    {
                        debug_info_t *di = dbg_get_func_debug_info(state->debug_session);
                        u32 total = _dbg_panel_total_items(state->debug_session, di, state);
                        state->debug_panel_cursor = total > 0 ? total - 1 : 0;
                        _dbg_panel_clamp(state, cvs, state->debug_session, di);
                    }
                    else
                    {
                        doc_sel_clear(buf);
                        doc_cursor_end(buf);
                    }
                    break;
                case SC_PGUP:
                    if (state->debug_stopped_line > 0 && state->debug_panel_focus)
                    {
                        _dbg_panel_move_cursor(state, cvs, state->debug_session,
                                               dbg_get_func_debug_info(state->debug_session),
                                               -(i32)_dbg_panel_body_rows(cvs));
                    }
                    else
                    {
                        doc_sel_clear(buf);
                        doc_cursor_page_up(buf, vis_rows);
                    }
                    break;
                case SC_PGDN:
                    if (state->debug_stopped_line > 0 && state->debug_panel_focus)
                    {
                        _dbg_panel_move_cursor(state, cvs, state->debug_session,
                                               dbg_get_func_debug_info(state->debug_session),
                                               (i32)_dbg_panel_body_rows(cvs));
                    }
                    else
                    {
                        doc_sel_clear(buf);
                        doc_cursor_page_down(buf, vis_rows);
                    }
                    break;
                case SC_BACKSPACE:
                    if (!(state->debug_stopped_line > 0 && state->debug_panel_focus))
                    {
                        state->assets_dirty = true;
                        u8 was_modified = buf->modified;
                        if (buf->sel_active)
                        {
                            _delete_sel_with_undo(state, buf);
                            if (!was_modified && buf->modified)
                            {
                                _update_title(state, buf);
                            }
                            break;
                        }
                        bool was_line_join = (buf->cursor_col == 0 && buf->cursor_row > 0);
                        if (_line_is_protected_asset(buf, buf->cursor_row))
                        {
                            break;   /* never hand-edit an asset tag/body/marker */
                        }
                        if (was_line_join && (_line_is_protected_asset(buf, buf->cursor_row - 1)
                            || (buf->lines[buf->cursor_row - 1]
                                && buf->lines[buf->cursor_row - 1]->asset_id != 0)))
                        {
                            /* don't join into an asset; an empty line just goes away */
                            if (buf->lines[buf->cursor_row]->len == 0)
                            {
                                _doc_delete_line_at(state, buf, buf->cursor_row);
                                if (buf->cursor_row >= buf->line_count)
                                {
                                    buf->cursor_row = buf->line_count - 1;
                                }
                                buf->cursor_col = 0;
                                _update_title(state, buf);
                            }
                            break;
                        }
                        u32 join_row = buf->cursor_row;
                        if (was_line_join)
                        {
                            _undo_record(buf, UNDO_JOIN_LINE,
                                         buf->cursor_row - 1, buf->lines[buf->cursor_row - 1]->len,
                                         buf->cursor_row, buf->cursor_col, (0), 0);
                        }
                        else if (buf->cursor_col > 0)
                        {
                            ed_line_t *bln = buf->lines[buf->cursor_row];
                            char bch = (buf->cursor_col - 1 < bln->len)
                                     ? bln->text[buf->cursor_col - 1] : '\0';
                            _undo_record_ex(buf, UNDO_DELETE_CHAR,
                                            buf->cursor_row, buf->cursor_col - 1,
                                            buf->cursor_row, buf->cursor_col,
                                            &bch, 1, true);
                        }
                        doc_backspace(buf);
                        if (was_line_join)
                        {
                            _bp_shift_buf(state, buf, join_row, -1);
                        }
                        if (!was_modified && buf->modified)
                        {
                            _update_title(state, buf);
                        }
                    }
                    break;
                case SC_DELETE:
                    if (!(state->debug_stopped_line > 0 && state->debug_panel_focus))
                    {
                        state->assets_dirty = true;
                        u8 was_modified = buf->modified;
                        if (buf->sel_active)
                        {
                            _delete_sel_with_undo(state, buf);
                            if (!was_modified && buf->modified)
                            {
                                _update_title(state, buf);
                            }
                            break;
                        }
                        bool was_eol_join = (buf->cursor_col >= buf->lines[buf->cursor_row]->len
                                             && buf->cursor_row < buf->line_count - 1);
                        if (_line_is_protected_asset(buf, buf->cursor_row)
                            || (was_eol_join && _line_is_protected_asset(buf, buf->cursor_row + 1)))
                        {
                            break;   /* never hand-edit an asset tag/body/marker */
                        }
                        u32 del_row = buf->cursor_row;
                        if (was_eol_join)
                        {
                            _undo_record(buf, UNDO_JOIN_LINE,
                                         buf->cursor_row, buf->lines[buf->cursor_row]->len,
                                         buf->cursor_row, buf->cursor_col, (0), 0);
                        }
                        else if (buf->cursor_col < buf->lines[buf->cursor_row]->len)
                        {
                            ed_line_t *dln = buf->lines[buf->cursor_row];
                            _undo_record(buf, UNDO_DELETE_CHAR,
                                         buf->cursor_row, buf->cursor_col,
                                         buf->cursor_row, buf->cursor_col,
                                         &dln->text[buf->cursor_col], 1);
                        }
                        doc_delete(buf);
                        if (was_eol_join)
                        {
                            _bp_shift_buf(state, buf, del_row + 1, -1);
                        }
                        if (!was_modified && buf->modified)
                        {
                            _update_title(state, buf);
                        }
                    }
                    break;
                case SC_ENTER:
                    if (state->debug_stopped_line > 0 && state->debug_panel_focus)
                    {
                        _dbg_panel_apply_item_action(state, cvs, 0, true);
                    }
                    else
                    {
                        state->assets_dirty = true;
                        u8 was_modified = buf->modified;
                        if (!buf->sel_active && _line_is_protected_asset(buf, buf->cursor_row))
                        {
                            /* Enter on an asset/marker line: open a fresh line safely outside */
                            _asset_cursor_below(state, buf);
                            _update_title(state, buf);
                            break;
                        }
                        if (buf->sel_active)
                        {
                            _delete_sel_with_undo(state, buf);
                        }
                        _undo_record(buf, UNDO_SPLIT_LINE,
                                     buf->cursor_row, buf->cursor_col,
                                     buf->cursor_row, buf->cursor_col, (0), 0);
                        u32 split_row = buf->cursor_row;
                        doc_split_line(buf);
                        _bp_shift_buf(state, buf, split_row + 1, +1);
                        if (!was_modified && buf->modified)
                        {
                            _update_title(state, buf);
                        }
                    }
                    break;
                case SC_TAB:
                    if (!(state->debug_stopped_line > 0 && state->debug_panel_focus))
                    {
                        state->assets_dirty = true;
                        u8 was_modified = buf->modified;
                        doc_sel_clear(buf);
                        if (_line_is_protected_asset(buf, buf->cursor_row))
                        {
                            _asset_cursor_below(state, buf);
                        }
                        u32 tab_spaces = 4 - (buf->cursor_col % 4);
                        _undo_record(buf, UNDO_INSERT_TEXT,
                                     buf->cursor_row, buf->cursor_col,
                                     buf->cursor_row, buf->cursor_col,
                                     "    ", tab_spaces);
                        doc_tab(buf, COLOR_INPUT);
                        if (!was_modified && buf->modified)
                        {
                            _update_title(state, buf);
                        }
                    }
                    break;
                case SC_F1:
                {
                    char word[256];
                    _extract_word_at_cursor(buf, word, sizeof(word));
                    _editor_flush_render(state, buf, cvs);
                    if (!word[0] || !_symbol_info_name(state, word))
                    {
                        _help_paradise(state);
                    }
                    buf = state->active_buf;
                    break;
                }
                case SC_F4:
                    _editor_flush_render(state, buf, cvs);
                    _dbg_action_run_no_debug(state);
                    break;
                case SC_F5:
                    _editor_flush_render(state, buf, cvs);
                    _dbg_action_start_continue(state);
                    break;
                case SC_F6:  _dbg_action_stop(state);                        break;
                case SC_F7:  _dbg_action_step(state, DBG_STEP_ACT_INTO);     break;
                case SC_F8:  _dbg_action_step(state, DBG_STEP_ACT_OVER);     break;
                case SC_F9:  _dbg_action_toggle_bp(state);                   break;
                case SC_F10: _dbg_action_step(state, DBG_STEP_ACT_OUT);      break;
                case SC_F12:  /* go-to-definition */
                    _goto_definition(state, buf, vis_rows);
                    buf = state->active_buf;
                    break;
                default:
                    if (!(state->debug_stopped_line > 0 && state->debug_panel_focus)
                        && ch >= 0x20 && ch <= 0x7E)
                    {
                        state->assets_dirty = true;
                        u8 was_modified = buf->modified;
                        if (!buf->sel_active && _line_is_protected_asset(buf, buf->cursor_row))
                        {
                            _asset_cursor_below(state, buf);
                        }
                        if (buf->sel_active)
                        {
                            _delete_sel_with_undo(state, buf);
                        }
                        doc_sel_clear(buf);
                        _undo_record_ex(buf, UNDO_INSERT_CHAR,
                                        buf->cursor_row, buf->cursor_col,
                                        buf->cursor_row, buf->cursor_col,
                                        &ch, 1, true);
                        doc_insert_char(buf, ch, COLOR_INPUT);
                        if (!was_modified && buf->modified)
                        {
                            _update_title(state, buf);
                        }
                    }
                    break;
            }

after_key:
            state->scroll_ensure_dirty = true;
            state->render_dirty = true;
        }
        else if (ev.type == EV_MSG)
        {
            if (ev.msg.code == MSG_WM_WINDOW_RESIZED)
            {
                vis_rows = _calc_vis_rows(state, cvs);
                state->scroll_ensure_dirty = true;
                state->render_dirty = true;
            }
            else if (ev.msg.code == MSG_WM_CLOSE_REQUEST && ev.msg.arg1 == win->id)
            {
                if (_confirm_exit(state, cvs)) { break; }
                state->render_dirty = true;
            }
            else if (ev.msg.code == MSG_WM_WINDOW_DESTROYED && ev.msg.arg1 == win->id)
            {
                win_already_destroyed = 1;
                break;
            }
            else if (ev.msg.code == MSG_TASK_CRASHED)
            {
                /* child crashed -- capture location before resetting debug state */
                debug_session_t *ds = state->debug_session;
                u8 crash_vec = (u8)(((u64)ev.msg.arg2) >> 56);
                u64 crash_rip = ((u64)ev.msg.arg2) & 0x00FFFFFFFFFFFFFFULL;
                u32 crash_line = ds ? dbg_find_line_for_addr(ds, crash_rip) : 0;
                const char *cfname = state->child_filename[0]
                                   ? state->child_filename
                                   : (buf && buf->filename[0] ? buf->filename : "F5");
                char crash_msg[256];
                snprintf(crash_msg, sizeof(crash_msg),
                         "%s:%u: runtime exception #%u (%s) rip=0x%llx\n",
                         cfname, crash_line > 0 ? crash_line : 1,
                         (unsigned)crash_vec, idt_exception_name(crash_vec),
                         (unsigned long long)crash_rip);
                _output_append_str(state, crash_msg);
                snprintf(state->run_chip_cmd, sizeof(state->run_chip_cmd),
                         "Crash (%s)", cfname);
                state->output_panel_open = true;
                state->output_dirty = true;

                if (ds)
                {
                    dbg_session_reset_child(ds, false);
                    state->last_stop_gen = ds->stop_generation;
                }
                _dbg_clear_ui_state(state);
                _tab_sync_ds_on_child_end(state);
                vis_rows = _calc_vis_rows(state, cvs);
                state->scroll_ensure_dirty = true;
                state->render_dirty = true;
            }
        }
        else if (ev.type == EV_MOUSE_SCROLL)
        {
            i32 delta = (i32)ev.mouse_scroll.delta * 3;
            if (_drawer_handle_scroll(state, buf, cvs, ev.mouse_scroll.delta))
            {
                state->render_dirty = true;
                continue;
            }
            if (state->debug_stopped_line > 0 && state->debug_panel_focus)
            {
                debug_info_t *di = dbg_get_func_debug_info(state->debug_session);
                _dbg_panel_move_cursor(state, cvs, state->debug_session, di,
                                       -delta);
            }
            else if (delta > 0)
            {
                /* scroll up */
                if (buf->scroll_top >= (u32)delta)
                {
                    buf->scroll_top -= (u32)delta;
                }
                else
                {
                    buf->scroll_top = 0;
                }
            }
            else if (delta < 0)
            {
                u32 total_vrows = _doc_total_vrows(buf);
                u32 max_scroll = (total_vrows > vis_rows) ? (total_vrows - vis_rows) : 0;
                buf->scroll_top += (u32)(-delta);
                if (buf->scroll_top > max_scroll)
                {
                    buf->scroll_top = max_scroll;
                }
            }
            state->render_dirty = true;
        }
        else if (ev.type == EV_MOUSE_BUTTON)
        {
            if (ev.mouse_button.pressed)
            {
                u8 btn = ev.mouse_button.button;
                window_t *ewin = state->editor_window;
                i32 tb = (ewin->flags & WF_FULLSCREEN) ? 0 : TITLE_BAR_H;
                i32 client_x = (i32)ev.mouse_button.x - (i32)ewin->x;
                i32 client_y = (i32)ev.mouse_button.y - (i32)ewin->y - tb;
                state->last_mouse_x = client_x;
                state->last_mouse_y = client_y;

                if (client_x >= 0 && client_y >= 0)
                {
                    u32 panel_start = (cvs->h / FONT_CELL_H) - _dbg_panel_height(cvs);
                    u32 panel_row = (u32)client_y / FONT_CELL_H;
                    if (state->debug_stopped_line > 0
                        && _tab_is_debug_active(state, buf)
                        && panel_row >= panel_start)
                    {
                        state->debug_panel_focus = true;
                        if (btn == 0)
                        {
                            debug_info_t *di = dbg_get_func_debug_info(state->debug_session);
                            u32 body_rows = _dbg_panel_body_rows(cvs);
                            u32 rel_row = panel_row - panel_start;
                            if (rel_row > 0 && rel_row <= body_rows)
                            {
                                u32 item_idx = state->debug_panel_scroll + rel_row - 1;
                                u32 total = _dbg_panel_total_items(state->debug_session, di, state);
                                if (item_idx < total)
                                {
                                    state->debug_panel_cursor = item_idx;
                                    _dbg_panel_apply_item_action(state, cvs, 0, false);
                                }
                            }
                        }
                        state->render_dirty = true;
                        continue;
                    }

                    state->debug_panel_focus = false;
                    _dbg_search_close(state);

                    /* ---- menu bar & tab strip click (row 0 when menus present) ---- */
                    if (state->menu_bar.menu_count > 0)
                    {
                        u32 mgr = (u32)client_y / FONT_CELL_H;
                        u32 mgc = (u32)client_x / FONT_CELL_W;

                        if (mgr == 0 && btn == 0)
                        {
                            bool hit_tab = false;
                            for (u8 ti = 0; ti < state->tab_count; ti++)
                            {
                                if (state->tab_x1[ti] > state->tab_x0[ti]
                                    && mgc >= state->tab_x0[ti] && mgc < state->tab_x1[ti])
                                {
                                    _menu_close(state);
                                    _tab_switch(state, ti);
                                    buf = state->active_buf;
                                    vis_rows = _calc_vis_rows(state, cvs);
                                    state->render_dirty = true;
                                    hit_tab = true;
                                    break;
                                }
                            }
                            if (!hit_tab && state->tab_plus_x1 > state->tab_plus_x0
                                && mgc >= state->tab_plus_x0 && mgc < state->tab_plus_x1)
                            {
                                _menu_close(state);
                                _tab_open_new(state, (0));
                                buf = state->active_buf;
                                vis_rows = _calc_vis_rows(state, cvs);
                                state->render_dirty = true;
                                hit_tab = true;
                            }
                            if (hit_tab)
                            {
                                continue;
                            }
                        }

                        _editor_flush_render(state, buf, cvs);
                        if (menubar_click(&state->menu_bar, mgc, mgr))
                        {
                            buf = state->active_buf;
                            vis_rows = _calc_vis_rows(state, cvs);
                            state->render_dirty = true;
                            continue;
                        }
                    }

                    u32 click_col = (u32)client_x / FONT_CELL_W;
                    u32 click_grid = (u32)client_y / FONT_CELL_H;
                    u32 text_start_row = (state->menu_bar.menu_count > 0) ? 1 : 0;
                    vis_rows = _calc_vis_rows(state, cvs);

                    if (btn == 0 && _output_panel_handle_click(state, buf, cvs,
                                                                click_grid, click_col, vis_rows))
                    {
                        buf = state->active_buf;
                        vis_rows = _calc_vis_rows(state, cvs);
                        state->render_dirty = true;
                        continue;
                    }

                    if (click_grid >= text_start_row && click_grid < text_start_row + vis_rows)
                    {
                        u32 click_row = 0;
                        i32 subrow = -1;
                        _viewport_row_to_doc(state, buf, cvs, click_grid, &click_row, &subrow);

                        if (subrow >= 0)
                        {
                            _drawer_handle_mouse(state, buf, cvs, click_row, click_grid,
                                                 subrow, client_x, client_y,
                                                 btn, ev.mouse_button.modifiers);
                            state->assets_dirty = true;
                            state->render_dirty = true;
                            continue;
                        }

                        if (click_col < GUTTER_COLS && state->debug_session)
                        {
                            u32 bp_line = click_row + 1;  /* 1-based source line */
                            if (btn == 0)
                            {
                                /* left click: add/remove breakpoint */
                                _tab_bp_toggle(state, bp_line);
                            }
                            else if (btn == 1)
                            {
                                /* right click: disable/enable existing breakpoint */
                                _tab_bp_disable_toggle(state, bp_line);
                            }
                            /* gutter clicks don't move cursor -- just re-render */
                            state->render_dirty = true;
                        }
                        else if (btn == 0)
                        {
                            u32 text_col = click_col >= GUTTER_COLS ? click_col - GUTTER_COLS : 0;
                            ed_line_t *cln = (click_row < buf->line_count)
                                           ? buf->lines[click_row] : (0);

                            if (cln && cln->drawer_kind != ED_DRAWER_NONE
                                && text_col >= cln->len && text_col < cln->len + 5)
                            {
                                cln->drawer_collapsed = cln->drawer_collapsed ? 0 : 1;
                                state->render_dirty = true;
                                continue;
                            }

                            if (cln && doc_str_contains_lit(cln->text, cln->len,
                                                         "PARADISE_ASSETS_BEGIN")
                                && text_col >= cln->len)
                            {
                                state->asset_region_raw_open = !state->asset_region_raw_open;
                                state->assets_dirty = true;
                                state->render_dirty = true;
                                continue;
                            }

                            if (cln)
                            {
                                para_chip_t chips[8];
                                u32 cc_cnt = doc_scan_line_chips(cln, chips, 8);
                                bool ran_chip = false;
                                for (u32 ci = 0; ci < cc_cnt; ci++)
                                {
                                    if (text_col >= chips[ci].start_col
                                        && text_col < chips[ci].end_col)
                                    {
                                        _editor_flush_render(state, buf, cvs);
                                        _chip_execute(state, buf, cln, &chips[ci], vis_rows);
                                        ran_chip = true;
                                        break;
                                    }
                                }
                                if (ran_chip)
                                {
                                    buf = state->active_buf;
                                    vis_rows = _calc_vis_rows(state, cvs);
                                    state->assets_dirty = true;
                                    state->scroll_ensure_dirty = true;
                                    state->render_dirty = true;
                                    continue;
                                }
                            }

                            /* text area click: clear selection, reposition, start drag */
                            doc_sel_clear(buf);
                            buf->cursor_row = click_row;
                            buf->cursor_col = text_col;

                            if (cln && buf->cursor_col > cln->len)
                            {
                                buf->cursor_col = cln->len;
                            }

                            doc_sel_start(buf);
                            state->mouse_dragging = 1;

                            vis_rows = _calc_vis_rows(state, cvs);
                            state->scroll_ensure_dirty = true;
                            state->render_dirty = true;
                        }
                    }
                }
            }
            if (!ev.mouse_button.pressed)
            {
                state->drawer_drag_active = false;
                if (state->mouse_dragging)
                {
                    state->mouse_dragging = 0;
                    if (buf->sel_anchor_row == buf->cursor_row
                        && buf->sel_anchor_col == buf->cursor_col)
                    {
                        doc_sel_clear(buf);
                    }
                }
            }
        }
        else if (ev.type == EV_MOUSE_MOVE)
        {
            /* coalesce consecutive mouse_move events -- skip to last */
            {
                event_t next;
                while ((next = event_peek(&task_current()->events)).type == EV_MOUSE_MOVE)
                {
                    ev = event_poll(&task_current()->events);
                }
            }

            window_t *ewin = state->editor_window;
            i32 tb = (ewin->flags & WF_FULLSCREEN) ? 0 : TITLE_BAR_H;
            i32 client_x = (i32)ev.mouse_move.x - (i32)ewin->x;
            i32 client_y = (i32)ev.mouse_move.y - (i32)ewin->y - tb;
            state->last_mouse_x = client_x;
            state->last_mouse_y = client_y;

            /* menu hover tracking when dropdown is open */
            if (state->menu_bar.open_menu >= 0 && client_x >= 0 && client_y >= 0)
            {
                u32 grid_row = (u32)client_y / FONT_CELL_H;
                u32 grid_col = (u32)client_x / FONT_CELL_W;

                if (grid_row == 0)
                {
                    /* hovering over menu bar -- switch menus */
                    for (u8 mi = 0; mi < state->menu_bar.menu_count; mi++)
                    {
                        menu_t *mt = &state->menu_bar.menus[mi];
                        if (grid_col >= mt->x_offset
                            && grid_col < mt->x_offset + mt->label_width)
                        {
                            if ((i8)mi != state->menu_bar.open_menu)
                            {
                                state->menu_bar.open_menu = (i8)mi;
                                state->menu_bar.hover_entry = -1;
                            }
                            break;
                        }
                    }
                }
                else
                {
                    /* hovering over dropdown -- track entry */
                    menu_t *om = &state->menu_bar.menus[state->menu_bar.open_menu];
                    i8 entry = -1;
                    u32 dr = 1;
                    for (u8 i = 0; i < om->entry_count; i++)
                    {
                        if (dr == grid_row)
                        {
                            entry = (i8)i;
                            break;
                        }
                        dr++;
                        if (om->entries[i].separator)
                        {
                            dr++;
                        }
                    }
                    state->menu_bar.hover_entry = entry;
                }
                state->render_dirty = true;
            }
            else if (state->drawer_drag_active)
            {
                _drawer_handle_drag(state, buf, cvs, client_x, client_y);
                state->render_dirty = true;
            }
            else if (state->mouse_dragging)
            {
                if (client_x >= 0 && client_y >= 0)
                {
                    u32 click_col = (u32)client_x / FONT_CELL_W;
                    u32 drag_grid = (u32)client_y / FONT_CELL_H;
                    u32 click_row = 0;
                    i32 subrow = -1;
                    _viewport_row_to_doc(state, buf, cvs, drag_grid, &click_row, &subrow);

                    if (click_col >= GUTTER_COLS)
                    {
                        buf->cursor_col = click_col - GUTTER_COLS;
                    }
                    else
                    {
                        buf->cursor_col = 0;
                    }
                    buf->cursor_row = click_row;

                    ed_line_t *ln = buf->lines[buf->cursor_row];
                    if (buf->cursor_col > ln->len)
                    {
                        buf->cursor_col = ln->len;
                    }

                    state->render_dirty = true;
                }
            }
        }
    }

    /* cleanup */
    {
        task_t *rchip = task_find_child(task_current(), "RunChip");
        if (rchip)
        {
            task_kill(rchip->id);
        }
    }
    if (state->debug_session)
    {
        debug_session_t *ds = state->debug_session;
        dbg_session_reset_child(ds, ds->target_task_id != 0
                                && task_find(ds->target_task_id) != (0));
    }
    _kill_child();
    for (u8 ti = 0; ti < state->tab_count; ti++)
    {
        if (state->tabs[ti].buf)
        {
            doc_buffer_destroy(state->tabs[ti].buf);
            state->tabs[ti].buf = (0);
        }
    }

    if (!win_already_destroyed)
    {
        win_destroy(win);
    }

    if (state->globals_cache)
    {
        free(state->globals_cache);
        state->globals_cache = (0);
    }

    if (state->child_snapshot)
    {
        free(state->child_snapshot);
        state->child_snapshot = (0);
    }

    if (state->debug_session)
    {
        dbg_session_destroy(state->debug_session);
        state->debug_session = (0);
    }

    state->editor_window = (0);
    self->proc_data = (0);
    free(state);

    dbg_serial("PARADISE:EXIT\r\n");
}

/* Document adapter. Opening a collection only decodes data, never JITs the file. */
bool doc_append(doc_buffer_t *buf, const char *line)
{
    return doc_insert_line_at(0, buf, buf->line_count - 1, line);
}

/* ==================================================================== */
/* Built-In C Plug: "code_editor" (reuses Paradise's doc_buffer_t core) */
/* ==================================================================== */

typedef struct {
    doc_buffer_t *buf;
    plug_host_t   host;
    bool          has_host;
    jit_module_t *jit_mod;
    hash_table_t *ac_ht;
    bool          read_only;
    bool          mouse_dragging;
    u8            find_active;      /* 0=off, 1=find, 2=replace */
    u8            find_focus;       /* 0=find, 1=replace */
    char          find_text[FIND_MAX_LEN];
    u32           find_text_len;
    char          replace_text[FIND_MAX_LEN];
    u32           replace_text_len;
    u32           find_match_row;
    u32           find_match_col;
    bool          find_has_match;
    u8            ac_active;
    u8            ac_count;
    u8            ac_selected;
    u8            ac_plen;
    u32           ac_row;
    u32           ac_col;
    hash_entry_t *ac_matches[32];
    char          status_msg[128];
    u32           last_w;
    u32           last_h;
} code_ed_inst_t;

static void _ced_load_text(doc_buffer_t *buf, const char *text)
{
    if (!buf || !text)
    {
        return;
    }
    for (u32 i = 0; i < buf->line_count; i++)
    {
        ed_line_destroy(buf->lines[i]);
    }
    buf->line_count = 0;

    const char *p = text;
    for (;;)
    {
        const char *start = p;
        while (*p && *p != '\n' && *p != '\r')
        {
            p++;
        }
        u32 len = (u32)(p - start);
        _doc_ensure_lines_cap(buf, buf->line_count + 1);
        ed_line_t *ln = ed_line_create(len + 16);
        if (ln)
        {
            if (len > 0)
            {
                memcpy(ln->text, start, len);
                ln->len = len;
            }
            ln->text[len] = '\0';
            buf->lines[buf->line_count++] = ln;
        }
        if (*p == '\r' && p[1] == '\n')
        {
            p += 2;
        }
        else if (*p == '\n' || *p == '\r')
        {
            p++;
        }
        else
        {
            break;
        }
    }

    if (buf->line_count == 0)
    {
        _doc_append_blank_line(buf);
    }
    buf->cursor_row = 0;
    buf->cursor_col = 0;
    buf->scroll_top = 0;
    buf->modified = 0;
    buf->sel_active = 0;
}

static u32 _ced_vis_rows(const code_ed_inst_t *ed, u32 canvas_h)
{
    u32 ch = FONT_CELL_H ? FONT_CELL_H : 16;
    u32 total = canvas_h / ch;
    u32 reserve = 1u + (ed->find_active ? 1u : 0u);
    if (total <= reserve)
    {
        return 1u;
    }
    return total - reserve;
}

static void _ced_goto_line(code_ed_inst_t *ed, u32 line_1based)
{
    if (!ed || !ed->buf || ed->buf->line_count == 0)
    {
        return;
    }
    u32 target = (line_1based > 0u) ? (line_1based - 1u) : 0u;
    if (target >= ed->buf->line_count)
    {
        target = ed->buf->line_count - 1u;
    }
    ed->buf->cursor_row = target;
    ed->buf->cursor_col = 0u;
    ed->buf->sel_active = 0;
    u32 vr = _ced_vis_rows(ed, ed->last_h ? ed->last_h : 400u);
    if (target >= vr / 2u)
    {
        ed->buf->scroll_top = target - vr / 2u;
    }
    else
    {
        ed->buf->scroll_top = 0u;
    }
}

static bool _ced_find_next(code_ed_inst_t *ed, bool from_next_col)
{
    if (!ed || !ed->buf || ed->find_text_len == 0)
    {
        if (ed)
        {
            ed->find_has_match = false;
        }
        return false;
    }
    doc_buffer_t *buf = ed->buf;
    u32 start_r = buf->cursor_row;
    u32 start_c = buf->cursor_col + (from_next_col ? 1u : 0u);

    for (u32 pass = 0; pass < 2; pass++)
    {
        u32 r0 = (pass == 0) ? start_r : 0u;
        u32 r1 = (pass == 0) ? buf->line_count : (start_r + 1u);
        if (r1 > buf->line_count)
        {
            r1 = buf->line_count;
        }
        for (u32 r = r0; r < r1; r++)
        {
            ed_line_t *ln = buf->lines[r];
            u32 c0 = (pass == 0 && r == start_r) ? start_c : 0u;
            if (c0 + ed->find_text_len <= ln->len)
            {
                i32 hit = _str_find_ci(ln->text, ln->len, ed->find_text, ed->find_text_len, c0);
                if (hit >= 0)
                {
                    ed->find_match_row = r;
                    ed->find_match_col = (u32)hit;
                    ed->find_has_match = true;
                    buf->cursor_row = r;
                    buf->cursor_col = (u32)hit;
                    doc_scroll_ensure_visible(buf, _ced_vis_rows(ed, ed->last_h ? ed->last_h : 400u));
                    return true;
                }
            }
        }
    }
    ed->find_has_match = false;
    snprintf(ed->status_msg, sizeof(ed->status_msg), "Not found: %s", ed->find_text);
    return false;
}

static void _ced_ac_trigger(code_ed_inst_t *ed)
{
    if (!ed || !ed->buf || ed->read_only)
    {
        return;
    }
    doc_buffer_t *buf = ed->buf;
    ed_line_t *ln = buf->lines[buf->cursor_row];
    u32 end = (buf->cursor_col <= ln->len) ? buf->cursor_col : ln->len;
    u32 start = end;
    while (start > 0 && _is_ident_char(ln->text[start - 1]))
    {
        start--;
    }
    if (start == end)
    {
        return;
    }

    char prefix[64];
    u32 plen = end - start;
    if (plen >= sizeof(prefix))
    {
        plen = sizeof(prefix) - 1;
    }
    memcpy(prefix, &ln->text[start], plen);
    prefix[plen] = '\0';

    hash_table_t *ht = ed->jit_mod ? jit_module_get_ht(ed->jit_mod) : (0);
    if (!ht)
    {
        ht = ed->ac_ht ? ed->ac_ht : lang_get_task_ht();
    }
    if (!ht)
    {
        return;
    }

    hash_entry_t *matches[32];
    int n = hash_prefix_match(ht, prefix, matches, 32);
    if (n <= 0)
    {
        return;
    }
    if (n == 1)
    {
        const char *rep = matches[0]->str;
        u32 rlen = (u32)strlen(rep);
        if (end > start)
        {
            _undo_record(buf, UNDO_DELETE_TEXT, buf->cursor_row, start,
                         buf->cursor_row, end, &ln->text[start], end - start);
            _undo_delete_raw(buf, buf->cursor_row, start, end - start);
        }
        _undo_record(buf, UNDO_INSERT_TEXT, buf->cursor_row, start,
                     buf->cursor_row, start, rep, rlen);
        _undo_insert_raw(buf, buf->cursor_row, start, rep, rlen);
        buf->cursor_col = start + rlen;
        buf->modified = 1;
        return;
    }

    ed->ac_active = 1;
    ed->ac_count = (u8)n;
    ed->ac_selected = 0;
    ed->ac_row = buf->cursor_row;
    ed->ac_col = start;
    ed->ac_plen = (u8)plen;
    for (int i = 0; i < n; i++)
    {
        ed->ac_matches[i] = matches[i];
    }
}

static void _ced_ac_commit(code_ed_inst_t *ed)
{
    if (!ed || !ed->ac_active || ed->ac_selected >= ed->ac_count)
    {
        return;
    }
    doc_buffer_t *buf = ed->buf;
    ed_line_t *ln = buf->lines[ed->ac_row];
    const char *rep = ed->ac_matches[ed->ac_selected]->str;
    u32 rlen = (u32)strlen(rep);
    if (ed->ac_plen > 0 && ed->ac_col + ed->ac_plen <= ln->len)
    {
        _undo_record(buf, UNDO_DELETE_TEXT, ed->ac_row, ed->ac_col,
                     buf->cursor_row, buf->cursor_col, &ln->text[ed->ac_col], ed->ac_plen);
        _undo_delete_raw(buf, ed->ac_row, ed->ac_col, ed->ac_plen);
    }
    _undo_record(buf, UNDO_INSERT_TEXT, ed->ac_row, ed->ac_col,
                 ed->ac_row, ed->ac_col, rep, rlen);
    _undo_insert_raw(buf, ed->ac_row, ed->ac_col, rep, rlen);
    buf->cursor_row = ed->ac_row;
    buf->cursor_col = ed->ac_col + rlen;
    buf->modified = 1;
    ed->ac_active = 0;
}

static i32 _ced_save(code_ed_inst_t *ed)
{
    if (!ed || !ed->buf || !ed->buf->filename[0])
    {
        if (ed)
        {
            snprintf(ed->status_msg, sizeof(ed->status_msg), "No file path bound");
        }
        return -1;
    }
    char target_path[256];
    strncpy(target_path, ed->buf->filename, sizeof(target_path) - 1);
    target_path[sizeof(target_path) - 1] = '\0';
    u32 exp_mount = ed->buf->mount_id ? ed->buf->mount_id : fpfs_mount_generation();
    u32 exp_lba = ed->buf->file_lba;
    if (exp_lba == 0u)
    {
        ed->buf->filename[0] = '\0';
    }
    int rc = doc_save_fpfs(ed->buf, target_path, exp_mount, exp_lba);
    if (rc == 0)
    {
        snprintf(ed->status_msg, sizeof(ed->status_msg), "Saved %s", ed->buf->filename);
        if (ed->has_host)
        {
            plug_host_change(&ed->host);
        }
        return 0;
    }
    if (!ed->buf->filename[0])
    {
        strncpy(ed->buf->filename, target_path, sizeof(ed->buf->filename) - 1);
        ed->buf->filename[sizeof(ed->buf->filename) - 1] = '\0';
    }
    snprintf(ed->status_msg, sizeof(ed->status_msg), "Save failed (%d)", rc);
    return -1;
}

static i32 _ced_hotpatch(code_ed_inst_t *ed, jit_module_t *mod_override)
{
    if (!ed || !ed->buf || ed->buf->line_count == 0)
    {
        return -1;
    }
    jit_module_t *mod = mod_override ? mod_override : ed->jit_mod;
    if (!mod)
    {
        snprintf(ed->status_msg, sizeof(ed->status_msg),
                 "Hot-patch: no active jit_module bound");
        return -1;
    }

    u32 fn_start_row = 0;
    u32 fn_end_row = 0;
    u32 fn_end_col = 0;
    bool in_ns = false;
    char ns_name[NAMESPACE_MAX_LEN];
    u32 ns_open_row = 0;
    u32 ns_open_col = 0;

    if (!_hotpatch_find_item(ed->buf, ed->buf->cursor_row,
                             &fn_start_row, &fn_end_row, &fn_end_col,
                             &in_ns, ns_name, sizeof(ns_name),
                             &ns_open_row, &ns_open_col))
    {
        snprintf(ed->status_msg, sizeof(ed->status_msg),
                 "Hot-patch: cursor not inside a function");
        return -1;
    }

    char *slice = _hotpatch_build_slice(ed->buf, fn_start_row, fn_end_row, fn_end_col,
                                        in_ns, ns_name, ns_open_row, ns_open_col);
    if (!slice)
    {
        snprintf(ed->status_msg, sizeof(ed->status_msg), "Hot-patch: out of memory");
        return -1;
    }

    u32 start_line = in_ns ? fn_start_row : (fn_start_row + 1u);
    const char *fname = ed->buf->filename[0] ? ed->buf->filename : "<code_editor>";
    i32 rc = jit_module_hotpatch(mod, slice, fname, start_line);
    free(slice);

    if (rc == 0)
    {
        snprintf(ed->status_msg, sizeof(ed->status_msg), "Hot-patched OK (line %u)", start_line);
        if (ed->has_host)
        {
            plug_host_change(&ed->host);
        }
        return 0;
    }

    const char *err = jit_module_last_error(mod);
    snprintf(ed->status_msg, sizeof(ed->status_msg), "Hot-patch err: %s",
             (err && err[0]) ? err : "compile failed");
    return -1;
}

static void *_code_ed_open(void *target, uint32_t kind, plug_host_t *host, const plug_cfg_t *cfg)
{
    code_ed_inst_t *ed = (code_ed_inst_t *)calloc(1, sizeof(code_ed_inst_t));
    if (!ed)
    {
        return (0);
    }
    ed->buf = doc_buffer_create();
    if (!ed->buf)
    {
        free(ed);
        return (0);
    }

    if (host)
    {
        ed->host = *host;
        ed->has_host = true;
    }
    if (cfg && (cfg->flags & PLUG_F_READONLY))
    {
        ed->read_only = true;
    }

    u32 initial_line = 0;
    if (cfg && cfg->ext_magic == PLUG_EXT_CODE_CTX && cfg->ext)
    {
        const plug_code_ctx_t *ctx = (const plug_code_ctx_t *)cfg->ext;
        ed->jit_mod = (jit_module_t *)ctx->jit_mod;
        ed->ac_ht = (hash_table_t *)ctx->ht_override;
        initial_line = ctx->initial_line;
        if (ctx->flags & 1u)
        {
            ed->read_only = true;
        }
    }
    if (cfg && cfg->args)
    {
        char vbuf[32];
        if (plug_arg_str(cfg->args, "line", vbuf, sizeof(vbuf)))
        {
            u32 ln = 0;
            for (u32 i = 0; vbuf[i] >= '0' && vbuf[i] <= '9'; i++)
            {
                ln = ln * 10u + (u32)(vbuf[i] - '0');
            }
            if (ln > 0u)
            {
                initial_line = ln;
            }
        }
        if (plug_arg_str(cfg->args, "readonly", vbuf, sizeof(vbuf)) && vbuf[0] == '1')
        {
            ed->read_only = true;
        }
    }

    if (kind == PLUG_ASSET_PATH && target && ((const char *)target)[0])
    {
        const char *path = (const char *)target;
        if (!doc_load_fpfs(ed->buf, path))
        {
            strncpy(ed->buf->filename, path, sizeof(ed->buf->filename) - 1);
            ed->buf->filename[sizeof(ed->buf->filename) - 1] = '\0';
            snprintf(ed->status_msg, sizeof(ed->status_msg), "New file: %s", path);
        }
    }
    else if (kind == PLUG_ASSET_TEXT && target)
    {
        _ced_load_text(ed->buf, (const char *)target);
    }

    if (initial_line > 0u)
    {
        _ced_goto_line(ed, initial_line);
    }

    return ed;
}

static void _code_ed_close(void *inst)
{
    code_ed_inst_t *ed = (code_ed_inst_t *)inst;
    if (!ed)
    {
        return;
    }
    if (ed->buf)
    {
        doc_buffer_destroy(ed->buf);
        ed->buf = (0);
    }
    free(ed);
}

static void _code_ed_render(void *inst, canvas_t *sub)
{
    code_ed_inst_t *ed = (code_ed_inst_t *)inst;
    if (!ed || !ed->buf || !sub)
    {
        return;
    }
    ed->last_w = sub->w;
    ed->last_h = sub->h;

    doc_buffer_t *buf = ed->buf;
    u32 ch = FONT_CELL_H ? FONT_CELL_H : 16;
    u32 cw = FONT_CELL_W ? FONT_CELL_W : 8;
    u32 total_rows = (u32)(sub->h / ch);
    u32 vis_cols = (u32)(sub->w / cw);
    if (total_rows == 0 || vis_cols == 0)
    {
        return;
    }
    u32 vis_rows = _ced_vis_rows(ed, sub->h);
    u32 text_cols = (vis_cols > GUTTER_COLS) ? (vis_cols - GUTTER_COLS) : 0u;

    canvas_clear(sub, 0xFF14171F);

    u32 sel_sr = 0, sel_sc = 0, sel_er = 0, sel_ec = 0;
    if (buf->sel_active)
    {
        doc_sel_get_range(buf, &sel_sr, &sel_sc, &sel_er, &sel_ec);
    }

    for (u32 rel = 0; rel < vis_rows; rel++)
    {
        u32 doc_row = buf->scroll_top + rel;
        if (doc_row >= buf->line_count)
        {
            break;
        }
        ed_line_t *ln = buf->lines[doc_row];
        _gutter_draw_num(sub, rel, 0, doc_row + 1u, 0xFF606A80, 0xFF14171F);

        u8 fg_stack[512];
        u8 *fg_buf = (ln->len > sizeof(fg_stack)) ? (u8 *)malloc(ln->len) : fg_stack;
        if (fg_buf)
        {
            _editor_highlight_line(ln, fg_buf);
        }

        for (u32 col = 0; col < text_cols && col < ln->len; col++)
        {
            color_t fg = _fg_to_rgb(fg_buf ? fg_buf[col] : SYN_DEFAULT);
            color_t bg = 0xFF14171F;
            bool in_sel = false;
            if (buf->sel_active)
            {
                if (doc_row > sel_sr && doc_row < sel_er)
                {
                    in_sel = true;
                }
                else if (doc_row == sel_sr && doc_row == sel_er)
                {
                    in_sel = (col >= sel_sc && col < sel_ec);
                }
                else if (doc_row == sel_sr)
                {
                    in_sel = (col >= sel_sc);
                }
                else if (doc_row == sel_er)
                {
                    in_sel = (col < sel_ec);
                }
            }
            bool is_match = (ed->find_active && ed->find_has_match &&
                             doc_row == ed->find_match_row &&
                             col >= ed->find_match_col &&
                             col < ed->find_match_col + ed->find_text_len);
            if (in_sel)
            {
                canvas_glyph(sub, col + GUTTER_COLS, rel, (u8)ln->text[col], 0xFFFFFFFF, 0xFF2B4C7E);
            }
            else if (is_match)
            {
                canvas_glyph(sub, col + GUTTER_COLS, rel, (u8)ln->text[col], 0xFF111111, 0xFFFFAA33);
            }
            else
            {
                canvas_glyph(sub, col + GUTTER_COLS, rel, (u8)ln->text[col], fg, bg);
            }
        }
        if (fg_buf && fg_buf != fg_stack)
        {
            free(fg_buf);
        }

        if (doc_row == buf->cursor_row && buf->cursor_col < text_cols)
        {
            u8 cur_ch = (buf->cursor_col < ln->len) ? (u8)ln->text[buf->cursor_col] : (u8)' ';
            canvas_glyph(sub, buf->cursor_col + GUTTER_COLS, rel, cur_ch, COL_BLACK, COL_WHITE);
        }
    }

    /* Autocomplete popup overlay */
    if (ed->ac_active && ed->ac_count > 0 && ed->ac_row >= buf->scroll_top &&
        ed->ac_row < buf->scroll_top + vis_rows)
    {
        u32 show = (ed->ac_count > 8) ? 8u : (u32)ed->ac_count;
        u32 px_row = (ed->ac_row - buf->scroll_top) + 1u;
        if (px_row + show > vis_rows && (ed->ac_row - buf->scroll_top) >= show)
        {
            px_row = (ed->ac_row - buf->scroll_top) - show;
        }
        u32 px_col = ed->ac_col + GUTTER_COLS;
        if (px_col + 28u > vis_cols && vis_cols > 28u)
        {
            px_col = vis_cols - 28u;
        }
        for (u32 i = 0; i < show && px_row + i < vis_rows; i++)
        {
            color_t abg = (i == ed->ac_selected) ? 0xFF2E5C9A : 0xFF222836;
            color_t afg = (i == ed->ac_selected) ? 0xFFFFFFFF : 0xFFD0D8E8;
            const char *nm = ed->ac_matches[i]->str ? ed->ac_matches[i]->str : "";
            for (u32 c = 0; c < 28u && px_col + c < vis_cols; c++)
            {
                u8 g = (c < strlen(nm)) ? (u8)nm[c] : (u8)' ';
                canvas_glyph(sub, px_col + c, px_row + i, g, afg, abg);
            }
        }
    }

    /* Find/replace bar */
    if (ed->find_active && total_rows >= 2u)
    {
        u32 frow = total_rows - 2u;
        color_t fbg = 0xFF242B3D;
        for (u32 c = 0; c < vis_cols; c++)
        {
            canvas_glyph(sub, c, frow, ' ', 0xFFD8E0EE, fbg);
        }
        u32 col = 1u;
        _bar_emit(sub, &col, vis_cols, frow,
                  (ed->find_focus == 0) ? "[Find]: " : " Find : ",
                  0xFF88CCFF, fbg);
        _bar_emit(sub, &col, vis_cols, frow, ed->find_text, 0xFFFFFFFF, fbg);
        if (ed->find_active == 2)
        {
            col += 2u;
            _bar_emit(sub, &col, vis_cols, frow,
                      (ed->find_focus == 1) ? "[Repl]: " : " Repl : ",
                      0xFFFFCC66, fbg);
            _bar_emit(sub, &col, vis_cols, frow, ed->replace_text, 0xFFFFFFFF, fbg);
        }
    }

    /* Status bar */
    u32 bar_row = total_rows - 1u;
    color_t bar_bg = 0xFF1E2332;
    color_t bar_fg = 0xFFCCD4E0;
    color_t acc_fg = 0xFF88BBFF;
    for (u32 c = 0; c < vis_cols; c++)
    {
        canvas_glyph(sub, c, bar_row, ' ', bar_fg, bar_bg);
    }
    u32 col = 1u;
    const char *fname = buf->filename[0] ? buf->filename : "[buffer]";
    _bar_emit(sub, &col, vis_cols, bar_row, fname, bar_fg, bar_bg);
    if (buf->modified && col + 2u < vis_cols)
    {
        _bar_emit(sub, &col, vis_cols, bar_row, " *", 0xFFFF8888, bar_bg);
    }
    col += 2u;
    char pos_str[32];
    snprintf(pos_str, sizeof(pos_str), "Ln %u, Col %u",
             buf->cursor_row + 1u, buf->cursor_col + 1u);
    _bar_emit(sub, &col, vis_cols, bar_row, pos_str, acc_fg, bar_bg);
    col += 2u;
    const char *msg = ed->status_msg[0]
                    ? ed->status_msg
                    : (ed->jit_mod ? "^S Save | ^Enter HotPatch | ^Space AC | ^F Find"
                                   : "^S Save | ^Space AC | ^F Find");
    _bar_emit(sub, &col, vis_cols, bar_row, msg,
              ed->status_msg[0] ? 0xFF88EEAA : 0xFF7A859C, bar_bg);
}

static uint32_t _code_ed_event(void *inst, event_t *ev)
{
    code_ed_inst_t *ed = (code_ed_inst_t *)inst;
    if (!ed || !ed->buf || !ev)
    {
        return PLUG_EV_NONE;
    }

    doc_buffer_t *buf = ed->buf;
    u32 vis_rows = _ced_vis_rows(ed, ed->last_h ? ed->last_h : 400u);

    if (ev->type == EV_MOUSE_SCROLL)
    {
        i32 dy = (i32)ev->mouse_scroll.delta;
        if (dy > 0)
        {
            buf->scroll_top = (buf->scroll_top >= 3u) ? (buf->scroll_top - 3u) : 0u;
        }
        else if (dy < 0 && buf->line_count > 1u)
        {
            buf->scroll_top += 3u;
            if (buf->scroll_top >= buf->line_count)
            {
                buf->scroll_top = buf->line_count - 1u;
            }
        }
        return PLUG_EV_CONSUMED | PLUG_EV_DIRTY;
    }

    if (ev->type == EV_MOUSE_BUTTON)
    {
        u32 cw = FONT_CELL_W ? FONT_CELL_W : 8;
        u32 ch = FONT_CELL_H ? FONT_CELL_H : 16;
        if (ev->mouse_button.pressed && ev->mouse_button.button == 0)
        {
            i32 mx = (i32)ev->mouse_button.x;
            i32 my = (i32)ev->mouse_button.y;
            if (mx >= 0 && my >= 0)
            {
                u32 gr = (u32)my / ch;
                u32 gc = (u32)mx / cw;
                if (gr < vis_rows)
                {
                    u32 row = buf->scroll_top + gr;
                    if (row >= buf->line_count)
                    {
                        row = buf->line_count - 1u;
                    }
                    u32 col = (gc > GUTTER_COLS) ? (gc - GUTTER_COLS) : 0u;
                    if (col > buf->lines[row]->len)
                    {
                        col = buf->lines[row]->len;
                    }
                    doc_sel_clear(buf);
                    buf->cursor_row = row;
                    buf->cursor_col = col;
                    doc_sel_start(buf);
                    ed->mouse_dragging = true;
                    ed->ac_active = 0;
                    return PLUG_EV_CONSUMED | PLUG_EV_DIRTY;
                }
            }
        }
        else if (!ev->mouse_button.pressed && ed->mouse_dragging)
        {
            ed->mouse_dragging = false;
            if (buf->sel_anchor_row == buf->cursor_row &&
                buf->sel_anchor_col == buf->cursor_col)
            {
                doc_sel_clear(buf);
            }
            return PLUG_EV_CONSUMED | PLUG_EV_DIRTY;
        }
        return PLUG_EV_NONE;
    }

    if (ev->type == EV_MOUSE_MOVE && ed->mouse_dragging)
    {
        u32 cw = FONT_CELL_W ? FONT_CELL_W : 8;
        u32 ch = FONT_CELL_H ? FONT_CELL_H : 16;
        i32 mx = ev->mouse_move.x;
        i32 my = ev->mouse_move.y;
        if (mx < 0)
        {
            mx = 0;
        }
        if (my < 0)
        {
            my = 0;
        }
        u32 gr = (u32)my / ch;
        u32 gc = (u32)mx / cw;
        u32 row = buf->scroll_top + gr;
        if (row >= buf->line_count)
        {
            row = buf->line_count - 1u;
        }
        u32 col = (gc > GUTTER_COLS) ? (gc - GUTTER_COLS) : 0u;
        if (col > buf->lines[row]->len)
        {
            col = buf->lines[row]->len;
        }
        buf->cursor_row = row;
        buf->cursor_col = col;
        return PLUG_EV_CONSUMED | PLUG_EV_DIRTY;
    }

    if (ev->type != EV_KEY_PRESS)
    {
        return PLUG_EV_NONE;
    }

    u8 sc = ev->key.scancode;
    u8 mods = ev->key.modifiers;
    char ch = ev->key.ascii;
    if (sc == SC_LSHIFT || sc == SC_RSHIFT || sc == SC_LCTRL ||
        sc == SC_LALT || sc == SC_CAPSLOCK)
    {
        return PLUG_EV_NONE;
    }

    ed->status_msg[0] = '\0';

    if (sc == SC_ESCAPE)
    {
        if (ed->ac_active)
        {
            ed->ac_active = 0;
            return PLUG_EV_CONSUMED | PLUG_EV_DIRTY;
        }
        if (ed->find_active)
        {
            ed->find_active = 0;
            return PLUG_EV_CONSUMED | PLUG_EV_DIRTY;
        }
        return PLUG_EV_NONE;
    }

    /* Autocomplete popup navigation */
    if (ed->ac_active)
    {
        if (sc == SC_UP_ARROW)
        {
            if (ed->ac_selected > 0)
            {
                ed->ac_selected--;
            }
            return PLUG_EV_CONSUMED | PLUG_EV_DIRTY;
        }
        if (sc == SC_DOWN_ARROW)
        {
            if (ed->ac_selected + 1 < ed->ac_count)
            {
                ed->ac_selected++;
            }
            return PLUG_EV_CONSUMED | PLUG_EV_DIRTY;
        }
        if (sc == SC_ENTER || sc == SC_TAB)
        {
            _ced_ac_commit(ed);
            if (ed->has_host)
            {
                plug_host_change(&ed->host);
            }
            return PLUG_EV_CONSUMED | PLUG_EV_DIRTY | PLUG_EV_MODIFIED;
        }
        ed->ac_active = 0;
    }

    /* Find/replace bar input */
    if (ed->find_active && !(mods & MOD_CTRL))
    {
        if (sc == SC_TAB && ed->find_active == 2)
        {
            ed->find_focus = ed->find_focus ? 0 : 1;
            return PLUG_EV_CONSUMED | PLUG_EV_DIRTY;
        }
        if (sc == SC_ENTER)
        {
            if (ed->find_active == 2 && ed->find_focus == 1 && !ed->read_only && ed->find_has_match)
            {
                ed_line_t *ln = buf->lines[ed->find_match_row];
                if (ed->find_match_col + ed->find_text_len <= ln->len)
                {
                    _undo_record(buf, UNDO_DELETE_TEXT, ed->find_match_row, ed->find_match_col,
                                 buf->cursor_row, buf->cursor_col,
                                 &ln->text[ed->find_match_col], ed->find_text_len);
                    _undo_delete_raw(buf, ed->find_match_row, ed->find_match_col, ed->find_text_len);
                    _undo_record(buf, UNDO_INSERT_TEXT, ed->find_match_row, ed->find_match_col,
                                 ed->find_match_row, ed->find_match_col,
                                 ed->replace_text, ed->replace_text_len);
                    _undo_insert_raw(buf, ed->find_match_row, ed->find_match_col,
                                     ed->replace_text, ed->replace_text_len);
                    buf->cursor_col = ed->find_match_col + ed->replace_text_len;
                    buf->modified = 1;
                    _ced_find_next(ed, false);
                    return PLUG_EV_CONSUMED | PLUG_EV_DIRTY | PLUG_EV_MODIFIED;
                }
            }
            _ced_find_next(ed, true);
            return PLUG_EV_CONSUMED | PLUG_EV_DIRTY;
        }
        char *dst = (ed->find_focus == 0) ? ed->find_text : ed->replace_text;
        u32 *dlen = (ed->find_focus == 0) ? &ed->find_text_len : &ed->replace_text_len;
        if (sc == SC_BACKSPACE)
        {
            if (*dlen > 0)
            {
                (*dlen)--;
                dst[*dlen] = '\0';
                if (ed->find_focus == 0)
                {
                    _ced_find_next(ed, false);
                }
            }
            return PLUG_EV_CONSUMED | PLUG_EV_DIRTY;
        }
        if (ch >= 32 && ch < 127 && *dlen + 1 < FIND_MAX_LEN)
        {
            dst[*dlen] = ch;
            (*dlen)++;
            dst[*dlen] = '\0';
            if (ed->find_focus == 0)
            {
                _ced_find_next(ed, false);
            }
            return PLUG_EV_CONSUMED | PLUG_EV_DIRTY;
        }
    }

    bool modified = false;

    if (mods & MOD_CTRL)
    {
        if (sc == SC_HOME)
        {
            doc_sel_clear(buf);
            doc_cursor_ctrl_home(buf);
        }
        else if (sc == SC_END)
        {
            doc_sel_clear(buf);
            doc_cursor_ctrl_end(buf);
        }
        else if (sc == SC_ENTER)
        {
            _ced_hotpatch(ed, (0));
        }
        else if (sc == 0x39) /* Ctrl+Space */
        {
            _ced_ac_trigger(ed);
        }
        else if (sc == 0x1E) /* Ctrl+A */
        {
            buf->sel_active = 1;
            buf->sel_anchor_row = 0;
            buf->sel_anchor_col = 0;
            buf->cursor_row = buf->line_count - 1u;
            buf->cursor_col = buf->lines[buf->cursor_row]->len;
        }
        else if (sc == 0x1F) /* Ctrl+S */
        {
            _ced_save(ed);
        }
        else if (sc == 0x21) /* Ctrl+F */
        {
            ed->find_active = 1;
            ed->find_focus = 0;
        }
        else if (sc == 0x23) /* Ctrl+H */
        {
            ed->find_active = 2;
            ed->find_focus = 0;
        }
        else if (sc == 0x2E) /* Ctrl+C */
        {
            _clipboard_copy(buf);
        }
        else if (sc == 0x2D && !ed->read_only) /* Ctrl+X */
        {
            if (buf->sel_active)
            {
                _clipboard_copy(buf);
                _delete_sel_with_undo((0), buf);
                modified = true;
            }
        }
        else if (sc == 0x2F && !ed->read_only) /* Ctrl+V */
        {
            if (buf->sel_active)
            {
                _delete_sel_with_undo((0), buf);
            }
            if (g_clipboard_buf && g_clipboard_len > 0)
            {
                _undo_record(buf, UNDO_INSERT_TEXT, buf->cursor_row, buf->cursor_col,
                             buf->cursor_row, buf->cursor_col, g_clipboard_buf, g_clipboard_len);
                _clipboard_paste(buf);
                modified = true;
            }
        }
        else if (sc == 0x2C && !ed->read_only) /* Ctrl+Z */
        {
            undo_entry_t *ue = undo_pop(&buf->undo);
            if (ue)
            {
                doc_sel_clear(buf);
                _undo_apply(buf, ue, true);
                modified = true;
            }
        }
        else if (sc == 0x15 && !ed->read_only) /* Ctrl+Y */
        {
            undo_entry_t *ue = undo_pop_redo(&buf->undo);
            if (ue)
            {
                doc_sel_clear(buf);
                _undo_apply(buf, ue, false);
                modified = true;
            }
        }
        else
        {
            return PLUG_EV_NONE;
        }
    }
    else if (sc == SC_F3 && ed->find_text_len > 0)
    {
        _ced_find_next(ed, true);
    }
    else if (sc == SC_UP_ARROW || sc == SC_DOWN_ARROW ||
             sc == SC_LEFT_ARROW || sc == SC_RIGHT_ARROW ||
             sc == SC_HOME || sc == SC_END ||
             sc == SC_PGUP || sc == SC_PGDN)
    {
        if (mods & MOD_SHIFT)
        {
            if (!buf->sel_active)
            {
                doc_sel_start(buf);
            }
        }
        else
        {
            doc_sel_clear(buf);
        }
        if (sc == SC_UP_ARROW)
        {
            doc_cursor_up(buf);
        }
        else if (sc == SC_DOWN_ARROW)
        {
            doc_cursor_down(buf);
        }
        else if (sc == SC_LEFT_ARROW)
        {
            doc_cursor_left(buf);
        }
        else if (sc == SC_RIGHT_ARROW)
        {
            doc_cursor_right(buf);
        }
        else if (sc == SC_HOME)
        {
            doc_cursor_home(buf);
        }
        else if (sc == SC_END)
        {
            doc_cursor_end(buf);
        }
        else if (sc == SC_PGUP)
        {
            doc_cursor_page_up(buf, vis_rows);
        }
        else if (sc == SC_PGDN)
        {
            doc_cursor_page_down(buf, vis_rows);
        }
    }
    else if (!ed->read_only && sc == SC_ENTER)
    {
        if (buf->sel_active)
        {
            _delete_sel_with_undo((0), buf);
        }
        _undo_record(buf, UNDO_SPLIT_LINE, buf->cursor_row, buf->cursor_col,
                     buf->cursor_row, buf->cursor_col, (0), 0);
        doc_split_line(buf);
        modified = true;
    }
    else if (!ed->read_only && sc == SC_BACKSPACE)
    {
        if (buf->sel_active)
        {
            _delete_sel_with_undo((0), buf);
            modified = true;
        }
        else if (buf->cursor_col > 0)
        {
            char del_c = buf->lines[buf->cursor_row]->text[buf->cursor_col - 1];
            _undo_record(buf, UNDO_DELETE_CHAR, buf->cursor_row, buf->cursor_col - 1,
                         buf->cursor_row, buf->cursor_col, &del_c, 1);
            doc_backspace(buf);
            modified = true;
        }
        else if (buf->cursor_row > 0)
        {
            u32 prev_len = buf->lines[buf->cursor_row - 1]->len;
            _undo_record(buf, UNDO_JOIN_LINE, buf->cursor_row - 1, prev_len,
                         buf->cursor_row, buf->cursor_col, (0), 0);
            doc_backspace(buf);
            modified = true;
        }
    }
    else if (!ed->read_only && sc == SC_DELETE)
    {
        if (buf->sel_active)
        {
            _delete_sel_with_undo((0), buf);
            modified = true;
        }
        else
        {
            ed_line_t *ln = buf->lines[buf->cursor_row];
            if (buf->cursor_col < ln->len)
            {
                char del_c = ln->text[buf->cursor_col];
                _undo_record(buf, UNDO_DELETE_CHAR, buf->cursor_row, buf->cursor_col,
                             buf->cursor_row, buf->cursor_col, &del_c, 1);
                doc_delete(buf);
                modified = true;
            }
            else if (buf->cursor_row + 1 < buf->line_count)
            {
                _undo_record(buf, UNDO_JOIN_LINE, buf->cursor_row, buf->cursor_col,
                             buf->cursor_row, buf->cursor_col, (0), 0);
                doc_delete(buf);
                modified = true;
            }
        }
    }
    else if (!ed->read_only && sc == SC_TAB)
    {
        if (buf->sel_active)
        {
            _delete_sel_with_undo((0), buf);
        }
        _undo_record(buf, UNDO_INSERT_TEXT, buf->cursor_row, buf->cursor_col,
                     buf->cursor_row, buf->cursor_col, "    ", 4);
        doc_tab(buf, SYN_DEFAULT);
        modified = true;
    }
    else if (!ed->read_only && ch >= 32 && ch < 127)
    {
        if (buf->sel_active)
        {
            _delete_sel_with_undo((0), buf);
        }
        _undo_record(buf, UNDO_INSERT_CHAR, buf->cursor_row, buf->cursor_col,
                     buf->cursor_row, buf->cursor_col, &ch, 1);
        doc_insert_char(buf, ch, SYN_DEFAULT);
        modified = true;
    }
    else
    {
        return PLUG_EV_NONE;
    }

    doc_scroll_ensure_visible(buf, vis_rows);

    uint32_t ret = PLUG_EV_CONSUMED | PLUG_EV_DIRTY;
    if (modified)
    {
        ret |= PLUG_EV_MODIFIED;
        if (ed->has_host)
        {
            plug_host_change(&ed->host);
        }
    }
    return ret;
}

static int32_t _code_ed_cmd(void *inst, uint32_t op, void *arg)
{
    code_ed_inst_t *ed = (code_ed_inst_t *)inst;
    if (!ed || !ed->buf)
    {
        return -1;
    }

    if (op == PLUG_CMD_UNDO && !ed->read_only)
    {
        undo_entry_t *ue = undo_pop(&ed->buf->undo);
        if (!ue)
        {
            return 0;
        }
        doc_sel_clear(ed->buf);
        _undo_apply(ed->buf, ue, true);
        return 1;
    }
    if (op == PLUG_CMD_REDO && !ed->read_only)
    {
        undo_entry_t *ue = undo_pop_redo(&ed->buf->undo);
        if (!ue)
        {
            return 0;
        }
        doc_sel_clear(ed->buf);
        _undo_apply(ed->buf, ue, false);
        return 1;
    }
    if (op == PLUG_CMD_SAVE)
    {
        return _ced_save(ed);
    }
    if (op == PLUG_CMD_IS_DIRTY)
    {
        return ed->buf->modified ? 1 : 0;
    }
    if (op == PLUG_CMD_GET_TITLE && arg)
    {
        const char *fn = ed->buf->filename[0] ? ed->buf->filename : "Code Editor";
        snprintf((char *)arg, 64, "%s%s", fn, ed->buf->modified ? " *" : "");
        return 0;
    }
    if (op == PLUG_CMD_RESIZE && arg)
    {
        u32 *wh = (u32 *)arg;
        ed->last_w = wh[0];
        ed->last_h = wh[1];
        return 0;
    }
    if (op == PLUG_CMD_GOTO_LINE && arg)
    {
        u32 line_1 = *(u32 *)arg;
        _ced_goto_line(ed, line_1);
        if (ed->has_host)
        {
            plug_host_dirty(&ed->host);
        }
        return 0;
    }
    if (op == PLUG_CMD_OPEN_PATH && arg)
    {
        const char *path = (const char *)arg;
        if (!doc_load_fpfs(ed->buf, path))
        {
            _ced_load_text(ed->buf, "");
            strncpy(ed->buf->filename, path, sizeof(ed->buf->filename) - 1);
            ed->buf->filename[sizeof(ed->buf->filename) - 1] = '\0';
        }
        ed->status_msg[0] = '\0';
        if (ed->has_host)
        {
            plug_host_dirty(&ed->host);
        }
        return 0;
    }
    if (op == PLUG_CMD_RELOAD_DATA)
    {
        if (ed->buf->filename[0])
        {
            return doc_load_fpfs(ed->buf, ed->buf->filename) ? 0 : -1;
        }
        return -1;
    }
    if (op == PLUG_CMD_HOTPATCH)
    {
        if (arg)
        {
            ed->jit_mod = (jit_module_t *)arg;
        }
        return _ced_hotpatch(ed, ed->jit_mod);
    }
    return -1;
}

void paradise_register_code_editor_plug(void)
{
    plug_desc_t d;
    memset(&d, 0, sizeof(d));
    strncpy(d.name, "code_editor", sizeof(d.name) - 1);
    strncpy(d.label, "MOSL Code Editor", sizeof(d.label) - 1);
    strncpy(d.ext_list, ".mosl,.txt,.json,.seaproj,.seaworld,.scene,.prefab,.seabld",
            sizeof(d.ext_list) - 1);
    d.role = PLUG_ROLE_EDIT;
    d.asset_kinds = PLUG_KIND_BIT(PLUG_ASSET_TEXT) | PLUG_KIND_BIT(PLUG_ASSET_PATH);
    d.caps = PLUG_CAP_INLINE | PLUG_CAP_PANEL | PLUG_CAP_WINDOW |
             PLUG_CAP_MODAL | PLUG_CAP_LIVE_EDIT;
    d.version = 1;
    d.pref_w = 880;
    d.pref_h = 600;
    d.vt.open = _code_ed_open;
    d.vt.close = _code_ed_close;
    d.vt.event = _code_ed_event;
    d.vt.render = _code_ed_render;
    d.vt.cmd = _code_ed_cmd;
    plug_register(&d);
}
