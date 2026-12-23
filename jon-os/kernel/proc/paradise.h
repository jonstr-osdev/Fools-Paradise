/*************************************************************************************//*
/
/ JON-STR 03-10-2026
/  - Paradise v2 -- windowed editor + JIT compiler + runtime
/  - Full document buffer model (growable lines, virtual cursor)
/  - Renders to WM-managed window canvas
/
*//*************************************************************************************/

#ifndef PARADISE_H
#define PARADISE_H

#include "lang/lang.h"

/* ---- ed_line_t: single line in the document buffer ---- */

typedef enum {
    ED_DRAWER_NONE = 0,
    ED_DRAWER_SPRITE,
    ED_DRAWER_MESH3D,
    ED_DRAWER_WAVEFORM,
    ED_DRAWER_SEA_MESH,
    ED_DRAWER_ASSET,
} ed_drawer_kind_t;

typedef struct {
    char *text;             /* character data */
    u32   len;              /* current character count */
    u32   cap;              /* allocated capacity */
    u8    drawer_kind;      /* ed_drawer_kind_t on drawer anchor line */
    u8    drawer_rows;      /* visual height in text rows when expanded */
    u8    drawer_collapsed; /* 1 = drawer collapsed to summary line */
    u8    fold_hidden;      /* 1 = hidden inside folded asset region */
    u32   uid;              /* stable across insertion above this anchor */
    u32   asset_id;         /* asset block identifier (0 = none) */
} ed_line_t;

/* ---- undo types (T-012) ---- */

typedef enum {
    UNDO_INSERT_CHAR,
    UNDO_DELETE_CHAR,
    UNDO_INSERT_TEXT,
    UNDO_DELETE_TEXT,
    UNDO_SPLIT_LINE,
    UNDO_JOIN_LINE,
} undo_action_type_t;

#define UNDO_MAX_DEPTH    256
#define UNDO_TEXT_INLINE   64

typedef struct {
    undo_action_type_t type;
    u32   row;
    u32   col;
    u32   cursor_row;
    u32   cursor_col;
    u32   text_len;
    char  text_inline[UNDO_TEXT_INLINE];
    char *text_heap;
    u8    coalesce_seq;
} undo_entry_t;

typedef struct {
    undo_entry_t entries[UNDO_MAX_DEPTH];
    u32  head;
    u32  count;
    u32  redo_count;
} undo_stack_t;

/* ---- doc_buffer_t: growable document ---- */

typedef struct {
    ed_line_t **lines;  /* array of line pointers */
    u32   line_count;
    u32   line_cap;     /* allocated capacity of lines array */
    u32   cursor_row;
    u32   cursor_col;
    u32   scroll_top;
    u8    modified;
    char  filename[256];
    u32   mount_id, file_lba, saved_size;
    char *saved_bytes;
    bool  bom, crlf;
    /* ---- selection (P0) ---- */
    u8    sel_active;       /* 0 = no selection, 1 = active */
    u32   sel_anchor_row;   /* anchor row (fixed endpoint) */
    u32   sel_anchor_col;   /* anchor col (fixed endpoint) */
    /* ---- undo (T-012) ---- */
    undo_stack_t  undo;
} doc_buffer_t;

/* ---- editor lifecycle ---- */

doc_buffer_t *doc_buffer_create(void);
void          doc_buffer_destroy(doc_buffer_t *buf);

ed_line_t    *ed_line_create(u32 initial_cap);
void          ed_line_destroy(ed_line_t *line);
void          ed_line_ensure_cap(ed_line_t *line, u32 needed);

/* ---- cursor navigation (W-015) ---- */

void doc_cursor_up(doc_buffer_t *buf);
void doc_cursor_down(doc_buffer_t *buf);
void doc_cursor_left(doc_buffer_t *buf);
void doc_cursor_right(doc_buffer_t *buf);
void doc_cursor_home(doc_buffer_t *buf);
void doc_cursor_end(doc_buffer_t *buf);
void doc_cursor_page_up(doc_buffer_t *buf, u32 page_rows);
void doc_cursor_page_down(doc_buffer_t *buf, u32 page_rows);
void doc_cursor_ctrl_home(doc_buffer_t *buf);
void doc_cursor_ctrl_end(doc_buffer_t *buf);

/* ---- editing operations (W-016) ---- */

void doc_insert_char(doc_buffer_t *buf, char ch, u8 fg_color);
void doc_backspace(doc_buffer_t *buf);
void doc_delete(doc_buffer_t *buf);
void doc_split_line(doc_buffer_t *buf);
void doc_tab(doc_buffer_t *buf, u8 fg_color);

/* ---- viewport (W-017) ---- */

void doc_scroll_ensure_visible(doc_buffer_t *buf, u32 visible_rows);

/* ---- entry point ---- */

void paradise_entry(void);
void paradise_register_code_editor_plug(void);



#endif /* PARADISE_H */
