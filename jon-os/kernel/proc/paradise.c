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
#include "sym/sym.h"
#include "event/event.h"
#include "drivers/keyboard.h"
#include "fs/fpfs.h"
#include "video/compositor.h"
#include "ui/ui.h"
#include "ui/ui_file_browser.h"
#include "ui/ui_menubar.h"
#include "dbg.h"
#include "dbg/debugger.h"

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
#define DBG_SEARCH_MAX_LEN   64

/* ---- per-instance state (section 9.2 of TASK_OWNERSHIP spec) ---- */

#define GUTTER_COLS  6   /* 5 digits + 1 separator */

/* Forward declaration for menu callbacks */
struct paradise_state;

typedef struct paradise_state {
    char             *child_snapshot;    /* snapshot of editor buffer for F5 child */
    window_t         *editor_window;     /* this Paradise's editor window */
    debug_session_t  *debug_session;     /* active debug session (owned by Paradise) */
    bool              child_run_debug;   /* true = F5 debug run, false = F4 plain run */
    u32               debug_stopped_line; /* source line where child is stopped (0=none) */
    u32               last_stop_gen;      /* last seen stop_generation */
    bool              debug_panel_focus;  /* true when panel owns nav/scroll input */
    u32               debug_panel_scroll; /* first visible row in debug panel */
    u32               debug_panel_cursor; /* selected row in debug panel */
    bool              locals_collapsed;   /* true to hide local vars in panel */
    bool              globals_collapsed;  /* true to hide global vars in panel */
    /* ---- struct expand ---- */
    void             *expand_addrs[DBG_MAX_EXPAND_SLOTS]; /* expanded struct addresses */
    u32               expand_count;       /* number of expanded slots in use */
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
    /* ---- menu ---- */
    menu_bar_t    menu_bar;
    doc_buffer_t *active_buf;
    u8            mouse_dragging;
    /* ---- autocomplete ---- */
    symbol_t     *ac_matches[32];
    u8            ac_active;
    u8            ac_count;
    u8            ac_selected;
    u32           ac_col;            /* column where prefix starts */
    u32           ac_row;            /* row where triggered */
    u8            ac_plen;           /* typed prefix length */
} paradise_state_t;

typedef struct {
    u32 out_col;
    u32 out_row;
} child_state_t;

typedef struct {
    bool ok;
    bool cancel;
} goto_line_ctx_t;

/* forward decl -- needed by _find_replace_one */
static void _update_title(paradise_state_t *state, doc_buffer_t *buf);

/* ---- pending file path (set before task spawn) ---- */
static char _pending_path[256];

/* ---- global clipboard (T-006) ---- */
#define CLIPBOARD_MAX_SIZE  (64 * 1024)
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

void paradise_set_path(const char *path)
{
    if (path && path[0])
    {
        strncpy(_pending_path, path, sizeof(_pending_path) - 1);
        _pending_path[sizeof(_pending_path) - 1] = '\0';
    }
    else
    {
        _pending_path[0] = '\0';
    }
}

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
    ln->text = (char *)calloc(initial_cap, 1);
    ln->fg   = (u8 *)calloc(initial_cap, 1);
    if (!ln->text || !ln->fg)
    {
        free(ln->text);
        free(ln->fg);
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
    free(line->fg);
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
    u8   *new_fg   = (u8 *)calloc(new_cap, 1);
    if (!new_text || !new_fg)
    {
        free(new_text);
        free(new_fg);
        return;
    }
    memcpy(new_text, line->text, line->len);
    memcpy(new_fg, line->fg, line->len);
    free(line->text);
    free(line->fg);
    line->text = new_text;
    line->fg   = new_fg;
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
/*  Cursor navigation (W-015)                                           */
/* ==================================================================== */

void doc_cursor_up(doc_buffer_t *buf)
{
    if (buf->cursor_row > 0)
    {
        buf->cursor_row--;
    }
}

void doc_cursor_down(doc_buffer_t *buf)
{
    if (buf->cursor_row >= buf->line_count - 1)
    {
        /* auto-extend: append blank line */
        _doc_append_blank_line(buf);
    }
    buf->cursor_row++;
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
    if (buf->cursor_row < page_rows)
    {
        buf->cursor_row = 0;
    }
    else
    {
        buf->cursor_row -= page_rows;
    }
}

void doc_cursor_page_down(doc_buffer_t *buf, u32 page_rows)
{
    buf->cursor_row += page_rows;
    /* auto-extend if past end */
    while (buf->cursor_row >= buf->line_count)
    {
        _doc_append_blank_line(buf);
    }
}

void doc_cursor_ctrl_home(doc_buffer_t *buf)
{
    buf->cursor_row = 0;
    buf->cursor_col = 0;
}

void doc_cursor_ctrl_end(doc_buffer_t *buf)
{
    buf->cursor_row = buf->line_count - 1;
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
static void _fill_virtual_space(ed_line_t *ln, u32 col, u8 fg_color)
{
    if (col > ln->len)
    {
        ed_line_ensure_cap(ln, col + 1);
        for (u32 i = ln->len; i < col; i++)
        {
            ln->text[i] = ' ';
            ln->fg[i]   = fg_color;
        }
        ln->len = col;
    }
}

void doc_insert_char(doc_buffer_t *buf, char ch, u8 fg_color)
{
    ed_line_t *ln = buf->lines[buf->cursor_row];

    /* fill virtual space if cursor past EOL */
    _fill_virtual_space(ln, buf->cursor_col, fg_color);

    ed_line_ensure_cap(ln, ln->len + 2);
    u32 pos = buf->cursor_col;

    /* shift right */
    if (pos < ln->len)
    {
        memmove(&ln->text[pos + 1], &ln->text[pos], ln->len - pos);
        memmove(&ln->fg[pos + 1], &ln->fg[pos], ln->len - pos);
    }
    ln->text[pos] = ch;
    ln->fg[pos]   = fg_color;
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
        memcpy(&prev->fg[prev->len], cur->fg, cur->len);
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
                memmove(&ln->fg[pos - 1], &ln->fg[pos], ln->len - pos);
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
            memmove(&ln->fg[pos], &ln->fg[pos + 1], ln->len - pos - 1);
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
        memcpy(&ln->fg[ln->len], next->fg, next->len);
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
        memcpy(new_ln->fg, &ln->fg[pos], tail_len);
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
    if (visible_rows == 0)
    {
        return;
    }
    if (buf->cursor_row < buf->scroll_top)
    {
        buf->scroll_top = buf->cursor_row;
    }
    else if (buf->cursor_row >= buf->scroll_top + visible_rows)
    {
        buf->scroll_top = buf->cursor_row - visible_rows + 1;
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

static void _editor_highlight_line(ed_line_t *ln)
{
    char *text = ln->text;
    u32 len = ln->len;
    u32 i = 0;

    memset(ln->fg, SYN_DEFAULT, len);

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
            memset(ln->fg + hash_pos, SYN_PREPROC, j - hash_pos);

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
                memset(ln->fg + name_start, SYN_IDENT, j - name_start);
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
            memset(ln->fg + i, SYN_COMMENT, len - i);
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
            memset(ln->fg + start, SYN_STRING, i - start);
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
            memset(ln->fg + start, SYN_NUMBER, i - start);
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
                memset(ln->fg + start, SYN_KEYWORD, word_len);
            }
            else if (_word_in_list(text + start, word_len, _type_list))
            {
                memset(ln->fg + start, SYN_TYPE, word_len);
            }
            else
            {
                memset(ln->fg + start, SYN_IDENT, word_len);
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
            ln->fg[i] = SYN_OPERATOR;
            i++;
            continue;
        }

        /* punctuation */
        if (text[i] == '(' || text[i] == ')' || text[i] == '{' ||
            text[i] == '}' || text[i] == '[' || text[i] == ']' ||
            text[i] == ';' || text[i] == ',' || text[i] == '.' ||
            text[i] == ':')
        {
            ln->fg[i] = SYN_PUNC;
            i++;
            continue;
        }

        i++;
    }
}

/* ==================================================================== */
/*  FPFS file I/O (W-030)                                               */
/* ==================================================================== */

static void doc_load_fpfs(doc_buffer_t *buf, const char *filename)
{
    task_t *me = task_current();
    fpfs_dirent_t ent;
    if (fpfs_resolve_path(filename, me->cwd_lba, me->cwd_secs, &ent) < 0)
    {
        return;
    }

    u32 size = ent.size;
    if (size == 0)
    {
        return;
    }

    char *tmp = (char *)malloc(size + 1);
    if (!tmp)
    {
        return;
    }

    int rb = fpfs_read(&ent, tmp, size);
    if (rb <= 0)
    {
        free(tmp);
        return;
    }
    tmp[rb] = '\0';

    /* clear existing buffer */
    for (u32 i = 0; i < buf->line_count; i++)
    {
        ed_line_destroy(buf->lines[i]);
    }
    buf->line_count = 0;
    buf->cursor_row = 0;
    buf->cursor_col = 0;
    buf->scroll_top = 0;

    /* parse by newlines into ed_line_t entries */
    char *p = tmp;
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

        u32 len = nl ? (u32)(nl - p) : (u32)strlen(p);
        _doc_ensure_lines_cap(buf, buf->line_count + 1);
        ed_line_t *ln = ed_line_create(len < ED_LINE_INIT_CAP ? ED_LINE_INIT_CAP : len + 1);
        if (!ln)
        {
            break;
        }
        memcpy(ln->text, p, len);
        memset(ln->fg, COLOR_INPUT, len);
        ln->len = len;
        buf->lines[buf->line_count++] = ln;

        if (!nl)
        {
            break;
        }
        p = nl + 1;
        if (*p == '\0')
        {
            break;
        }
    }

    /* ensure at least one line */
    if (buf->line_count == 0)
    {
        _doc_ensure_lines_cap(buf, 1);
        buf->lines[0] = ed_line_create(ED_LINE_INIT_CAP);
        if (buf->lines[0])
        {
            buf->line_count = 1;
        }
    }

    buf->modified = 0;
    free(tmp);
}

static int doc_save_fpfs(doc_buffer_t *buf, const char *filename)
{
    dbg_printf("PARADISE:SAVE: filename='%s' lines=%u\r\n",
              filename ? filename : "(null)", buf->line_count);

    /* calculate total size */
    u32 total = 0;
    for (u32 i = 0; i < buf->line_count; i++)
    {
        total += buf->lines[i]->len;
        if (i + 1 < buf->line_count)
        {
            total++;
        }
    }

    char *flat = (char *)malloc(total + 1);
    if (!flat)
    {
        return -1;
    }

    u32 pos = 0;
    for (u32 i = 0; i < buf->line_count; i++)
    {
        memcpy(flat + pos, buf->lines[i]->text, buf->lines[i]->len);
        pos += buf->lines[i]->len;
        if (i + 1 < buf->line_count)
        {
            flat[pos++] = '\n';
        }
    }
    flat[pos] = '\0';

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
        dir_secs = 3;
    }

    dbg_printf("PARADISE:SAVE: dir_lba=%u dir_secs=%u basename='%s' size=%u\r\n",
              dir_lba, dir_secs, basename, pos);
    int rc = fpfs_write(dir_lba, dir_secs, basename, flat, pos);
    free(flat);

    dbg_printf("PARADISE:SAVE: fpfs_write rc=%d\r\n", rc);
    if (rc == 0)
    {
        buf->modified = 0;
    }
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
                memmove(ln->fg + del_start, ln->fg + del_end, tail);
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
            memcpy(first->fg + first->len, last->fg + ec, last_tail);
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

static void _clipboard_copy(doc_buffer_t *buf)
{
    if (!buf->sel_active)
    {
        return;
    }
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
        free(g_clipboard_buf);
    }
    g_clipboard_buf = text;
    g_clipboard_len = len;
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

static void _undo_apply_inverse(doc_buffer_t *buf, undo_entry_t *e)
{
    if (!e)
    {
        return;
    }
    _undo_in_progress = 1;

    switch (e->type)
    {
        case UNDO_INSERT_CHAR:
        case UNDO_INSERT_TEXT:
        {
            buf->cursor_row = e->row;
            buf->cursor_col = e->col;
            for (u32 i = 0; i < e->text_len; i++)
            {
                doc_delete(buf);
            }
            break;
        }
        case UNDO_DELETE_CHAR:
        case UNDO_DELETE_TEXT:
        {
            buf->cursor_row = e->row;
            buf->cursor_col = e->col;
            char *text = undo_entry_text(e);
            for (u32 i = 0; i < e->text_len; i++)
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
            break;
        }
        case UNDO_SPLIT_LINE:
        {
            buf->cursor_row = e->row + 1;
            buf->cursor_col = 0;
            doc_backspace(buf);
            break;
        }
        case UNDO_JOIN_LINE:
        {
            buf->cursor_row = e->row;
            buf->cursor_col = e->col;
            doc_split_line(buf);
            break;
        }
    }

    buf->cursor_row = e->cursor_row;
    buf->cursor_col = e->cursor_col;
    buf->modified = 1;
    _undo_in_progress = 0;
}

static void _redo_apply(doc_buffer_t *buf, undo_entry_t *e)
{
    if (!e)
    {
        return;
    }
    _undo_in_progress = 1;

    switch (e->type)
    {
        case UNDO_INSERT_CHAR:
        case UNDO_INSERT_TEXT:
        {
            buf->cursor_row = e->row;
            buf->cursor_col = e->col;
            char *text = undo_entry_text(e);
            for (u32 i = 0; i < e->text_len; i++)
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
            break;
        }
        case UNDO_DELETE_CHAR:
        case UNDO_DELETE_TEXT:
        {
            buf->cursor_row = e->row;
            buf->cursor_col = e->col;
            for (u32 i = 0; i < e->text_len; i++)
            {
                doc_delete(buf);
            }
            break;
        }
        case UNDO_SPLIT_LINE:
        {
            buf->cursor_row = e->row;
            buf->cursor_col = e->col;
            doc_split_line(buf);
            break;
        }
        case UNDO_JOIN_LINE:
        {
            buf->cursor_row = e->row + 1;
            buf->cursor_col = 0;
            doc_backspace(buf);
            break;
        }
    }

    buf->modified = 1;
    _undo_in_progress = 0;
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

    if (!_undo_in_progress)
    {
        undo_entry_t ue;
        memset(&ue, 0, sizeof(ue));
        ue.type = UNDO_DELETE_TEXT;
        ue.row = buf->cursor_row;
        ue.col = buf->cursor_col;
        ue.cursor_row = buf->cursor_row;
        ue.cursor_col = buf->cursor_col;
        ue.text_len = s->find_text_len;
        if (s->find_text_len <= UNDO_TEXT_INLINE)
        {
            memcpy(ue.text_inline, ln->text + buf->cursor_col, s->find_text_len);
        }
        else
        {
            ue.text_heap = (char *)malloc(s->find_text_len);
            if (ue.text_heap)
            {
                memcpy(ue.text_heap, ln->text + buf->cursor_col, s->find_text_len);
            }
        }
        undo_push(&buf->undo, &ue);
    }

    for (u32 i = 0; i < s->find_text_len; i++)
    {
        doc_delete(buf);
    }

    if (!_undo_in_progress && s->replace_text_len > 0)
    {
        undo_entry_t ue;
        memset(&ue, 0, sizeof(ue));
        ue.type = UNDO_INSERT_TEXT;
        ue.row = buf->cursor_row;
        ue.col = buf->cursor_col;
        ue.cursor_row = buf->cursor_row;
        ue.cursor_col = buf->cursor_col;
        ue.text_len = s->replace_text_len;
        if (s->replace_text_len <= UNDO_TEXT_INLINE)
        {
            memcpy(ue.text_inline, s->replace_text, s->replace_text_len);
        }
        else
        {
            ue.text_heap = (char *)malloc(s->replace_text_len);
            if (ue.text_heap)
            {
                memcpy(ue.text_heap, s->replace_text, s->replace_text_len);
            }
        }
        undo_push(&buf->undo, &ue);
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

static void _find_bar_render(paradise_state_t *s, canvas_t *cvs,
                             u32 bar_y, u32 width)
{
    color_t bar_bg = 0xFF3C3C3C;
    color_t text_fg = COL_WHITE;
    color_t label_fg = 0xFFCCCCCC;

    /* clear find bar row(s) */
    for (u32 c = 0; c < width; c++)
    {
        canvas_glyph(cvs, c, bar_y, ' ', text_fg, bar_bg);
    }

    if (s->find_active == 2)
    {
        for (u32 c = 0; c < width; c++)
        {
            canvas_glyph(cvs, c, bar_y + 1, ' ', text_fg, bar_bg);
        }
    }

    /* "Find: " label + text */
    const char *fl = "Find: ";
    u32 col = 1;
    while (*fl && col < width)
    {
        canvas_glyph(cvs, col++, bar_y, (u8)*fl, label_fg, bar_bg);
        fl++;
    }
    u32 find_field_start = col;

    for (u32 i = 0; i < s->find_text_len && col < width; i++)
    {
        canvas_glyph(cvs, col++, bar_y, (u8)s->find_text[i], text_fg, bar_bg);
    }

    /* cursor in find field */
    if (s->find_focus == 0)
    {
        u32 cur_col = find_field_start + s->find_cursor;
        if (cur_col < width)
        {
            u8 ch = (s->find_cursor < s->find_text_len)
                   ? (u8)s->find_text[s->find_cursor] : ' ';
            canvas_glyph(cvs, cur_col, bar_y, ch, bar_bg, text_fg);
        }
    }

    /* replace row */
    if (s->find_active == 2)
    {
        const char *rl = "Repl: ";
        col = 1;
        while (*rl && col < width)
        {
            canvas_glyph(cvs, col++, bar_y + 1, (u8)*rl, label_fg, bar_bg);
            rl++;
        }
        u32 repl_field_start = col;

        for (u32 i = 0; i < s->replace_text_len && col < width; i++)
        {
            canvas_glyph(cvs, col++, bar_y + 1,
                         (u8)s->replace_text[i], text_fg, bar_bg);
        }

        if (s->find_focus == 1)
        {
            u32 cur_col = repl_field_start + s->replace_cursor;
            if (cur_col < width)
            {
                u8 ch = (s->replace_cursor < s->replace_text_len)
                       ? (u8)s->replace_text[s->replace_cursor] : ' ';
                canvas_glyph(cvs, cur_col, bar_y + 1, ch, bar_bg, text_fg);
            }
        }
    }
}

/* ==================================================================== */
/*  Editor rendering (W-018)                                            */
/* ==================================================================== */

/* helper: render a decimal number right-aligned in a column range */
static void _gutter_draw_num(canvas_t *canvas, u32 row, u32 num, color_t fg, color_t bg)
{
    char digits[6];
    i32 pos = 4;  /* max 5 digits: columns 0-4 */
    digits[5] = '\0';
    for (i32 i = 0; i < 5; i++)
    {
        digits[i] = ' ';
    }
    if (num == 0)
    {
        digits[4] = '0';
    }
    else
    {
        while (num > 0 && pos >= 0)
        {
            digits[pos--] = (char)('0' + (num % 10));
            num /= 10;
        }
    }
    for (u32 c = 0; c < 5; c++)
    {
        canvas_glyph(canvas, c, row, (u8)digits[c], fg, bg);
    }
    /* separator column */
    canvas_glyph(canvas, 5, row, ' ', fg, bg);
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

static void _update_title(paradise_state_t *state, doc_buffer_t *buf)
{
    char title[72];
    if (buf->modified)
    {
        title[0] = '*';
        title[1] = ' ';
        u32 i = 0;
        while (buf->filename[i] && i < 68)
        {
            title[i + 2] = buf->filename[i];
            i++;
        }
        title[i + 2] = '\0';
    }
    else
    {
        u32 i = 0;
        while (buf->filename[i] && i < 70)
        {
            title[i] = buf->filename[i];
            i++;
        }
        title[i] = '\0';
    }
    win_set_title(state->editor_window, title);
}

/* ==================================================================== */
/*  Autocomplete popup                                                  */
/* ==================================================================== */

static int _ac_is_ident_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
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
    while (start > 0 && _ac_is_ident_char(ln->text[start - 1]))
    {
        start--;
    }
    if (start == end)
    {
        return;
    }

    char prefix[SYM_NAME_MAX];
    u32 plen = end - start;
    if (plen >= SYM_NAME_MAX)
    {
        plen = SYM_NAME_MAX - 1;
    }
    memcpy(prefix, &ln->text[start], plen);
    prefix[plen] = '\0';

    symbol_t *matches[32];
    int n = sym_prefix_match(task_current()->sym, prefix, matches, 32);
    if (n == 0)
    {
        return;
    }

    if (n == 1)
    {
        /* single match -- complete inline */
        const char *name = matches[0]->name;
        u32 nlen = (u32)strlen(name);
        u32 tail = ln->len - end;
        ed_line_ensure_cap(ln, start + nlen + tail + 1);
        memmove(&ln->text[start + nlen], &ln->text[end], tail);
        memmove(&ln->fg[start + nlen], &ln->fg[end], tail);
        memcpy(&ln->text[start], name, nlen);
        memset(&ln->fg[start], COLOR_INPUT, nlen);
        ln->len = start + nlen + tail;
        buf->cursor_col = start + nlen;
        buf->modified = 1;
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

    ed_line_t *ln = buf->lines[s->ac_row];
    const char *name = s->ac_matches[s->ac_selected]->name;
    u32 nlen = (u32)strlen(name);
    u32 old_end = s->ac_col + s->ac_plen;
    if (old_end > ln->len)
    {
        old_end = ln->len;
    }
    u32 tail = ln->len - old_end;
    ed_line_ensure_cap(ln, s->ac_col + nlen + tail + 1);
    memmove(&ln->text[s->ac_col + nlen], &ln->text[old_end], tail);
    memmove(&ln->fg[s->ac_col + nlen], &ln->fg[old_end], tail);
    memcpy(&ln->text[s->ac_col], name, nlen);
    memset(&ln->fg[s->ac_col], COLOR_INPUT, nlen);
    ln->len = s->ac_col + nlen + tail;
    buf->cursor_col = s->ac_col + nlen;
    buf->modified = 1;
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
    u32 gutter_px = GUTTER_COLS * FONT_CELL_W;
    u32 cursor_screen_row = s->ac_row - buf->scroll_top + menu_rows;
    u32 popup_x = gutter_px + s->ac_col * FONT_CELL_W;
    u32 popup_y = (cursor_screen_row + 1) * FONT_CELL_H;

    /* determine popup dimensions */
    u32 max_show = s->ac_count;
    if (max_show > 10)
    {
        max_show = 10;
    }
    u32 max_name_len = 0;
    for (u32 i = 0; i < max_show; i++)
    {
        u32 nlen = (u32)strlen(s->ac_matches[i]->name);
        if (nlen > max_name_len)
        {
            max_name_len = nlen;
        }
    }
    u32 popup_w = (max_name_len + 2) * UI_GLYPH_W;
    u32 popup_h = max_show * UI_ROW_H;

    /* clamp to canvas bounds */
    if (popup_x + popup_w > cvs->w)
    {
        popup_x = cvs->w > popup_w ? cvs->w - popup_w : 0;
    }
    if (popup_y + popup_h > cvs->h)
    {
        /* show above cursor instead */
        if (cursor_screen_row * FONT_CELL_H > popup_h)
        {
            popup_y = cursor_screen_row * FONT_CELL_H - popup_h;
        }
    }

    /* draw background */
    color_t bg_norm = 0xFF2D2D2D;
    color_t bg_sel  = 0xFF264F78;
    color_t fg_norm = 0xFFCCCCCC;
    color_t fg_sel  = 0xFFFFFFFF;

    for (u32 i = 0; i < max_show; i++)
    {
        u32 ry = popup_y + i * UI_ROW_H;
        color_t bg = (i == (u32)s->ac_selected) ? bg_sel : bg_norm;
        color_t fg = (i == (u32)s->ac_selected) ? fg_sel : fg_norm;

        /* fill row background */
        for (u32 py = ry; py < ry + UI_ROW_H && py < cvs->h; py++)
        {
            canvas_hline(cvs, popup_x, py, popup_w, bg);
        }

        /* draw name */
        canvas_text_px(cvs, popup_x + UI_GLYPH_W, ry + UI_PAD / 2,
                   s->ac_matches[i]->name, fg, bg);
    }

    /* border */
    canvas_rect(cvs, popup_x, popup_y, popup_w, popup_h, 0xFF555555);
    canvas_present(cvs);
}

/* ==================================================================== */
/*  Go-to-definition (F12)                                              */
/* ==================================================================== */

static void _goto_definition(paradise_state_t *s, doc_buffer_t *buf, u32 vis_rows)
{
    if (!buf || buf->line_count == 0)
    {
        return;
    }

    /* extract identifier at/before cursor */
    ed_line_t *ln = buf->lines[buf->cursor_row];
    u32 pos = buf->cursor_col;
    if (pos > ln->len)
    {
        pos = ln->len;
    }

    /* expand to cover the identifier the cursor is on or just after */
    u32 start = pos;
    u32 end = pos;

    /* move start left while on ident chars */
    while (start > 0 && _ac_is_ident_char(ln->text[start - 1]))
    {
        start--;
    }
    /* if cursor is ON an ident char, also expand right */
    while (end < ln->len && _ac_is_ident_char(ln->text[end]))
    {
        end++;
    }
    if (start == end)
    {
        return;
    }

    char name[SYM_NAME_MAX];
    u32 nlen = end - start;
    if (nlen >= SYM_NAME_MAX)
    {
        nlen = SYM_NAME_MAX - 1;
    }
    memcpy(name, &ln->text[start], nlen);
    name[nlen] = '\0';

    /* try compiler hash table first (works after F5 compilation) */
    task_t *t = task_current();
    if (t && t->ht)
    {
        hash_entry_t *he = (hash_entry_t *)hash_find(name, t->ht,
                            HTT_FUN | HTT_GLBL_VAR | HTT_CLASS);
        if (he && he->src_line > 0)
        {
            u32 target = he->src_line - 1;  /* src_line is 1-based, cursor_row is 0-based */
            if (target < buf->line_count)
            {
                buf->cursor_row = target;
                buf->cursor_col = 0;
                doc_scroll_ensure_visible(buf, vis_rows);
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
            if (c > 0 && _ac_is_ident_char(scan->text[c - 1]))
            {
                continue;
            }
            if (c + nlen < scan->len && _ac_is_ident_char(scan->text[c + nlen]))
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
                    if (_ac_is_ident_char(scan->text[before]) || scan->text[before] == '*')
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
                if (_ac_is_ident_char(scan->text[before]))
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

static int _browser_path_exists(const char *path)
{
    task_t *me = task_current();
    fpfs_dirent_t existing;

    if (!path || !path[0])
    {
        return 0;
    }

    return fpfs_resolve_path(path, me->cwd_lba, me->cwd_secs, &existing) == 0;
}

static void _open_dialog(paradise_state_t *s)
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
    cfg.title = "Open File";
    cfg.initial_path = dir_seed;
    cfg.mode = FILE_BROWSER_MODE_OPEN;

    if (!ui_file_browser_modal(&cfg, &result) || !result.accepted)
    {
        return;
    }

    doc_load_fpfs(buf, result.path);
    _update_title(s, buf);
}

static void _save_as_dialog(paradise_state_t *s)
{
    doc_buffer_t *buf = s->active_buf;
    file_browser_config_t cfg;
    file_browser_result_t result;
    char dir_seed[FILE_BROWSER_PATH_MAX];
    char name_seed[FILE_BROWSER_NAME_MAX];
    int do_save;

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

    do_save = 1;
    if (_browser_path_exists(result.path))
    {
        do_save = win_confirm("Overwrite?",
                              "File already exists. Overwrite?");
    }
    if (!do_save)
    {
        return;
    }

    strncpy(buf->filename, result.path, 63);
    buf->filename[63] = '\0';
    doc_save_fpfs(buf, buf->filename);
    _update_title(s, buf);
}

/* ---- menu action callbacks ---- */

static void _menu_action_open(void *ctx)
{
    struct paradise_state *s = (struct paradise_state *)ctx;
    _open_dialog(s);
}

static void _menu_action_save(void *ctx)
{
    struct paradise_state *s = (struct paradise_state *)ctx;
    doc_buffer_t *buf = s->active_buf;
    dbg_printf("PARADISE:MENU_SAVE: buf=%p filename='%s'\r\n",
              (void *)buf, (buf && buf->filename[0]) ? buf->filename : "(empty)");
    if (buf && buf->filename[0])
    {
        doc_save_fpfs(buf, buf->filename);
        _update_title(s, buf);
    }
    else if (buf)
    {
        _save_as_dialog(s);
    }
}

static void _menu_action_save_as(void *ctx)
{
    struct paradise_state *s = (struct paradise_state *)ctx;
    _save_as_dialog(s);
}

static void _menu_action_undo(void *ctx)
{
    struct paradise_state *s = (struct paradise_state *)ctx;
    doc_buffer_t *buf = s->active_buf;
    if (!buf)
    {
        return;
    }
    undo_entry_t *ue = undo_pop(&buf->undo);
    if (ue)
    {
        _undo_apply_inverse(buf, ue);
        _update_title(s, buf);
    }
}

static void _menu_action_redo(void *ctx)
{
    struct paradise_state *s = (struct paradise_state *)ctx;
    doc_buffer_t *buf = s->active_buf;
    if (!buf)
    {
        return;
    }
    undo_entry_t *ue = undo_pop_redo(&buf->undo);
    if (ue)
    {
        _redo_apply(buf, ue);
        _update_title(s, buf);
    }
}

static void _menu_action_cut(void *ctx)
{
    struct paradise_state *s = (struct paradise_state *)ctx;
    doc_buffer_t *buf = s->active_buf;
    if (!buf)
    {
        return;
    }
    if (!_undo_in_progress && buf->sel_active)
    {
        u32 slen = 0;
        char *stxt = doc_sel_to_text(buf, &slen);
        if (stxt && slen > 0)
        {
            u32 s_sr, s_sc, s_er, s_ec;
            doc_sel_get_range(buf, &s_sr, &s_sc, &s_er, &s_ec);
            undo_entry_t ue;
            memset(&ue, 0, sizeof(ue));
            ue.type = UNDO_DELETE_TEXT;
            ue.row = s_sr;
            ue.col = s_sc;
            ue.cursor_row = buf->cursor_row;
            ue.cursor_col = buf->cursor_col;
            ue.text_len = slen;
            if (slen <= UNDO_TEXT_INLINE)
            {
                memcpy(ue.text_inline, stxt, slen);
                free(stxt);
            }
            else
            {
                ue.text_heap = stxt;
            }
            undo_push(&buf->undo, &ue);
        }
        else if (stxt)
        {
            free(stxt);
        }
    }
    _clipboard_cut(buf);
    _update_title(s, buf);
}

static void _menu_action_copy(void *ctx)
{
    struct paradise_state *s = (struct paradise_state *)ctx;
    if (s->active_buf)
    {
        _clipboard_copy(s->active_buf);
    }
}

static void _menu_action_paste(void *ctx)
{
    struct paradise_state *s = (struct paradise_state *)ctx;
    doc_buffer_t *buf = s->active_buf;
    if (!buf)
    {
        return;
    }
    if (!_undo_in_progress)
    {
        if (buf->sel_active)
        {
            u32 slen = 0;
            char *stxt = doc_sel_to_text(buf, &slen);
            if (stxt && slen > 0)
            {
                u32 s_sr, s_sc, s_er, s_ec;
                doc_sel_get_range(buf, &s_sr, &s_sc, &s_er, &s_ec);
                undo_entry_t ue;
                memset(&ue, 0, sizeof(ue));
                ue.type = UNDO_DELETE_TEXT;
                ue.row = s_sr;
                ue.col = s_sc;
                ue.cursor_row = buf->cursor_row;
                ue.cursor_col = buf->cursor_col;
                ue.text_len = slen;
                if (slen <= UNDO_TEXT_INLINE)
                {
                    memcpy(ue.text_inline, stxt, slen);
                    free(stxt);
                }
                else
                {
                    ue.text_heap = stxt;
                }
                undo_push(&buf->undo, &ue);
            }
            else if (stxt)
            {
                free(stxt);
            }
        }
        if (g_clipboard_buf && g_clipboard_len > 0)
        {
            u32 pr = buf->cursor_row;
            u32 pc = buf->cursor_col;
            if (buf->sel_active)
            {
                u32 s_sr, s_sc, s_er, s_ec;
                doc_sel_get_range(buf, &s_sr, &s_sc, &s_er, &s_ec);
                pr = s_sr;
                pc = s_sc;
            }
            undo_entry_t ue;
            memset(&ue, 0, sizeof(ue));
            ue.type = UNDO_INSERT_TEXT;
            ue.row = pr;
            ue.col = pc;
            ue.cursor_row = buf->cursor_row;
            ue.cursor_col = buf->cursor_col;
            ue.text_len = g_clipboard_len;
            if (g_clipboard_len <= UNDO_TEXT_INLINE)
            {
                memcpy(ue.text_inline, g_clipboard_buf, g_clipboard_len);
            }
            else
            {
                ue.text_heap = (char *)malloc(g_clipboard_len);
                if (ue.text_heap)
                {
                    memcpy(ue.text_heap, g_clipboard_buf, g_clipboard_len);
                }
            }
            undo_push(&buf->undo, &ue);
        }
    }
    _clipboard_paste(buf);
    _update_title(s, buf);
}

static void _menu_action_find(void *ctx)
{
    struct paradise_state *s = (struct paradise_state *)ctx;
    _find_open(s);
}

static void _menu_action_replace(void *ctx)
{
    struct paradise_state *s = (struct paradise_state *)ctx;
    _find_open(s);
    s->find_active = 2;
}

static void _gl_ok_click(ui_widget_t *w, void *ctx)
{
    goto_line_ctx_t *gctx = (goto_line_ctx_t *)ctx;
    if (gctx)
    {
        gctx->ok = true;
    }
}

static void _gl_cancel_click(ui_widget_t *w, void *ctx)
{
    goto_line_ctx_t *gctx = (goto_line_ctx_t *)ctx;
    if (gctx)
    {
        gctx->cancel = true;
    }
}

static u32 _parse_u32_decimal(const char *text)
{
    u32 value = 0;

    if (!text || !text[0])
    {
        return 0;
    }

    for (u32 i = 0; text[i]; i++)
    {
        char ch = text[i];
        if (ch < '0' || ch > '9')
        {
            return 0;
        }

        value = (value * 10) + (u32)(ch - '0');
    }

    return value;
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
    uint16_t modal_h  = (uint16_t)(client_h + TITLE_BAR_H);

    window_t *modal = win_create_modal(modal_w, modal_h, "Go To Line");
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
    ctx.ok = false;
    ctx.cancel = false;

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

    uint16_t input_w = inner_w;
    ui_textinput_init(&input, (int16_t)margin, cur_y, input_w, 15);
    ui_panel_add(&panel, &input);

    int16_t btn_y = (int16_t)(client_h - margin) - (int16_t)btn_h;
    int16_t btn_cancel_x = (int16_t)(modal_w - margin) - (int16_t)btn_cancel_w;
    int16_t btn_ok_x = btn_cancel_x - (int16_t)gap - (int16_t)btn_ok_w;

    ui_button_init(&btn_ok, btn_ok_x, btn_y, btn_ok_w, btn_h,
                   "OK", _gl_ok_click, &ctx);
    ui_panel_add(&panel, &btn_ok);

    ui_button_init(&btn_cancel, btn_cancel_x, btn_y, btn_cancel_w, btn_h,
                   "Cancel", _gl_cancel_click, &ctx);
    ui_panel_add(&panel, &btn_cancel);

    ui_panel_draw(&panel);

    task_t *self = task_current();
    bool done = false;

    while (!done)
    {
        if (modal->modal_done)
        {
            done = true;
            continue;
        }

        event_t ev = event_poll(&self->events);
        if (ev.type == EV_NONE)
        {
            task_yield();
            continue;
        }

        if (ev.type == EV_KEY_PRESS)
        {
            if (ev.key.scancode == SC_ESCAPE)
            {
                done = true;
                continue;
            }
            if (ev.key.scancode == SC_ENTER)
            {
                ctx.ok = true;
                done = true;
                continue;
            }
        }

        ui_panel_handle_event(&panel, &ev);
        ui_panel_draw(&panel);

        if (ctx.ok || ctx.cancel)
        {
            done = true;
        }
    }

    if (ctx.ok)
    {
        const char *text = ui_textinput_get_text(&input);
        u32 line_number = _parse_u32_decimal(text);
        u32 total_rows = (u32)(s->editor_window->canvas->h / FONT_CELL_H);
        u32 visible_rows = total_rows > 1 ? total_rows - 1 : 1;

        if (line_number > 0)
        {
            doc_sel_clear(buf);
            doc_cursor_goto_line(buf, line_number, visible_rows);
        }
    }

    win_modal_result(modal, ctx.ok ? 1 : 0);
}

/* ---- symbol info modal (Ctrl+H) ---- */

static void _symbol_info(paradise_state_t *s, doc_buffer_t *buf)
{
    if (!s || !buf || !s->editor_window || !s->editor_window->canvas)
    {
        return;
    }

    /* Extract word under cursor */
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
    while (start > 0 && _ac_is_ident_char(ln->text[start - 1]))
    {
        start--;
    }
    u32 end = pos;
    while (end < ln->len && _ac_is_ident_char(ln->text[end]))
    {
        end++;
    }
    if (start == end)
    {
        return;  /* no identifier under cursor */
    }

    /* Extend backwards past :: namespace prefix (e.g. c::canvas_glyph) */
    u32 ns_start = start;
    if (ns_start >= 2 && ln->text[ns_start - 1] == ':' && ln->text[ns_start - 2] == ':')
    {
        u32 ns = ns_start - 2;
        while (ns > 0 && _ac_is_ident_char(ln->text[ns - 1]))
        {
            ns--;
        }
        if (ns < ns_start - 2)
        {
            ns_start = ns;
        }
    }

    char word[256];
    u32 wlen = end - ns_start;
    if (wlen >= sizeof(word))
    {
        wlen = sizeof(word) - 1;
    }
    memcpy(word, ln->text + ns_start, wlen);
    word[wlen] = '\0';

    /* Look up in hash table */
    hash_table_t *ht = task_current()->ht;
    if (!ht)
    {
        return;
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
        return;  /* symbol not found */
    }

    /* Build display text */
    char info[2048];
    u32 ipos = 0;

    if (hf)
    {
        /* Function: render signature */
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
        if (gv->doc)
        {
            ipos += (u32)snprintf(info + ipos, sizeof(info) - ipos,
                                  "\n%s", gv->doc);
        }
    }

    /* Create modal with textarea */
    uint16_t si_cols = 45;
    uint16_t si_rows = 18;
    uint16_t si_w = si_cols * UI_GLYPH_W + 2 * UI_PAD;
    uint16_t si_h = si_rows * UI_ROW_H + 2 * UI_PAD;
    window_t *modal = win_create_modal(si_w, si_h, "Symbol Info");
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

    ui_panel_t panel;
    ui_widget_t textarea;

    ui_panel_init(&panel, cvs, 0xFF2D2D2D);

    ui_textarea_init(&textarea, UI_PAD, UI_PAD,
                      cvs->w - 2 * UI_PAD, cvs->h - 2 * UI_PAD);
    ui_textarea_set_text(&textarea, info);
    ui_panel_add(&panel, &textarea);

    ui_panel_draw(&panel);

    task_t *self = task_current();
    bool done = false;

    while (!done)
    {
        if (modal->modal_done)
        {
            done = true;
            continue;
        }

        event_t ev = event_poll(&self->events);
        if (ev.type == EV_NONE)
        {
            task_yield();
            continue;
        }

        if (ev.type == EV_KEY_PRESS)
        {
            if (ev.key.scancode == SC_ESCAPE)
            {
                done = true;
                continue;
            }
        }

        ui_panel_handle_event(&panel, &ev);
        ui_panel_draw(&panel);
    }

    win_modal_result(modal, 0);
}

static void _menu_action_symbol_info(void *ctx)
{
    struct paradise_state *s = (struct paradise_state *)ctx;
    if (!s)
    {
        return;
    }

    _symbol_info(s, s->active_buf);
}

static void _menu_action_goto_line(void *ctx)
{
    struct paradise_state *s = (struct paradise_state *)ctx;
    if (!s)
    {
        return;
    }

    _goto_line_dialog(s, s->active_buf);
}

/* ---- help keyboard shortcuts modal (W-0021/W-0022/W-0023) ---- */

static void _help_keyboard_shortcuts(paradise_state_t *s)
{
    uint16_t kb_cols = 45;
    uint16_t kb_rows = 28;
    uint16_t modal_w = kb_cols * UI_GLYPH_W + 2 * UI_PAD;
    uint16_t modal_h = kb_rows * UI_ROW_H + 2 * UI_PAD;
    window_t *modal = win_create_modal(modal_w, modal_h, "Keyboard Shortcuts");
    if (!modal)
    {
        return;
    }

    canvas_t *cvs = modal->canvas;
    if (!cvs)
    {
        return;
    }

    color_t bg      = 0xFF2D2D2D;
    color_t text_fg = 0xFFCCCCCC;
    color_t key_fg  = 0xFF4EC9B0;
    color_t hdr_fg  = 0xFFDCDCAA;

    canvas_clear(cvs, bg);

    static const char *shortcuts[][2] = {
        {"F1",       "This help dialog"},
        {"F4",       "New file"},
        {"F5",       "Run / Continue"},
        {"F6",       "Stop debugging"},
        {"F7",       "Step into"},
        {"F8",       "Step over"},
        {"F9",       "Toggle breakpoint"},
        {"F10",      "Step out"},
        {"F12",      "Go to definition"},
        {"Ctrl+S",   "Save"},
        {"Ctrl+Shift+S", "Save As"},
        {"Ctrl+Space", "Autocomplete"},
        {"Ctrl+Z",   "Undo"},
        {"Ctrl+Y",   "Redo"},
        {"Ctrl+X",   "Cut"},
        {"Ctrl+C",   "Copy"},
        {"Ctrl+V",   "Paste"},
        {"Ctrl+F",   "Find"},
        {"Ctrl+G",   "Go To Line"},
        {"Ctrl+H",   "Symbol Info"},
        {"Ctrl+Shift+H", "Replace"},
        {"Esc",      "Exit Paradise"},
    };

    u32 row = 1;

    /* header */
    const char *hdr = "Keyboard Shortcuts";
    u32 col = 1;
    for (u32 i = 0; hdr[i]; i++)
    {
        canvas_glyph(cvs, col + i, row, hdr[i], hdr_fg, bg);
    }
    row += 2;

    u32 count = sizeof(shortcuts) / sizeof(shortcuts[0]);
    for (u32 i = 0; i < count; i++)
    {
        const char *key  = shortcuts[i][0];
        const char *desc = shortcuts[i][1];

        col = 1;
        for (u32 j = 0; key[j]; j++)
        {
            canvas_glyph(cvs, col + j, row, key[j], key_fg, bg);
        }

        col = 10;
        for (u32 j = 0; desc[j]; j++)
        {
            canvas_glyph(cvs, col + j, row, desc[j], text_fg, bg);
        }

        row++;
    }

    canvas_present(cvs);
}

static void _menu_action_help_shortcuts(void *ctx)
{
    struct paradise_state *s = (struct paradise_state *)ctx;
    _help_keyboard_shortcuts(s);
}

/* ---- menu population ---- */

static void _menu_bar_populate(paradise_state_t *s)
{
    menu_t *file = menubar_add_menu(&s->menu_bar, "File");
    menu_add_entry(file, "Open",    "Ctrl+O",       _menu_action_open,    s);
    menu_add_entry(file, "Save",    "Ctrl+S",       _menu_action_save,    s);
    menu_add_entry(file, "Save As", "Ctrl+Shift+S", _menu_action_save_as, s);

    menu_t *edit = menubar_add_menu(&s->menu_bar, "Edit");
    menu_add_entry(edit, "Undo",    "Ctrl+Z", _menu_action_undo, s);
    menu_add_entry(edit, "Redo",    "Ctrl+Y", _menu_action_redo, s);
    menu_add_separator(edit);
    menu_add_entry(edit, "Cut",     "Ctrl+X", _menu_action_cut,   s);
    menu_add_entry(edit, "Copy",    "Ctrl+C", _menu_action_copy,  s);
    menu_add_entry(edit, "Paste",   "Ctrl+V", _menu_action_paste, s);
    menu_add_separator(edit);
    menu_add_entry(edit, "Find",    "Ctrl+F", _menu_action_find,    s);
    menu_add_entry(edit, "Go To Line", "Ctrl+G", _menu_action_goto_line, s);
    menu_add_entry(edit, "Replace", "Ctrl+Shift+H", _menu_action_replace, s);
    menu_add_entry(edit, "Symbol Info", "Ctrl+H", _menu_action_symbol_info, s);

    menu_t *help = menubar_add_menu(&s->menu_bar, "Help");
    menu_add_entry(help, "Keyboard Shortcuts", "F1", _menu_action_help_shortcuts, s);

    menubar_layout(&s->menu_bar);
}

static void _editor_render(doc_buffer_t *buf, canvas_t *canvas)
{
    u32 total_rows = (u32)(canvas->h / FONT_CELL_H);
    u32 vis_rows = total_rows > 1 ? total_rows - 1 : 1;  /* reserve last row for status bar */

    /* shrink editor area when debug panel is active */
    paradise_state_t *state = (paradise_state_t *)task_current()->proc_data;
    debug_session_t *ds = state ? state->debug_session : (0);
    u32 stop_line = state ? state->debug_stopped_line : 0;
    if (stop_line > 0)
    {
        u32 panel_h = _dbg_panel_height(canvas);
        if (vis_rows > panel_h)
        {
            vis_rows -= panel_h;
        }
    }

    /* reserve rows for find/replace bar */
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

    /* reserve row for menu bar */
    u32 text_start_row = 0;
    if (state && state->menu_bar.menu_count > 0)
    {
        text_start_row = 1;
        if (vis_rows > 1)
        {
            vis_rows--;
        }
    }

    u32 vis_cols = (u32)(canvas->w / FONT_CELL_W);
    u32 text_cols = vis_cols > GUTTER_COLS ? vis_cols - GUTTER_COLS : 0;

    canvas_clear(canvas, COL_BLACK);

    /* menu bar */
    if (text_start_row > 0)
    {
        /* Save is only enabled when buffer has a filename and is modified */
        state->menu_bar.menus[0].entries[1].enabled =
            (buf->filename[0] && buf->modified) ? 1 : 0;
        menubar_render(&state->menu_bar, canvas, vis_cols);
    }

    /* selection range (normalized) */
    u32 sel_sr = 0, sel_sc = 0, sel_er = 0, sel_ec = 0;
    if (buf->sel_active)
    {
        doc_sel_get_range(buf, &sel_sr, &sel_sc, &sel_er, &sel_ec);
    }

    for (u32 row = text_start_row; row < text_start_row + vis_rows; row++)
    {
        u32 doc_row = buf->scroll_top + row - text_start_row;
        if (doc_row >= buf->line_count)
        {
            break;
        }

        u32 line_num_1 = doc_row + 1;   /* 1-based */

        /* gutter: breakpoint marker or line number */
        bool is_bp = dbg_has_breakpoint(ds, line_num_1);
        bool is_bp_disabled = dbg_has_breakpoint_disabled(ds, line_num_1);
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
            canvas_glyph(canvas, 0, row, '*', bp_col, COL_BLACK);
            /* draw line number in columns 1-4 */
            char digits[5];
            for (i32 i = 0; i < 4; i++)
            {
                digits[i] = ' ';
            }
            u32 n = line_num_1;
            i32 pos = 3;
            if (n == 0)
            {
                digits[3] = '0';
            }
            else
            {
                while (n > 0 && pos >= 0)
                {
                    digits[pos--] = (char)('0' + (n % 10));
                    n /= 10;
                }
            }
            for (u32 c = 0; c < 4; c++)
            {
                canvas_glyph(canvas, c + 1, row, (u8)digits[c], bp_col, COL_BLACK);
            }
            canvas_glyph(canvas, 5, row, ' ', bp_col, COL_BLACK);
        }
        else
        {
            /* normal line number */
            color_t gutter_fg = 0xFF555555;  /* dim grey */
            _gutter_draw_num(canvas, row, line_num_1, gutter_fg, COL_BLACK);
        }

        ed_line_t *ln = buf->lines[doc_row];

        /* syntax highlight before drawing */
        _editor_highlight_line(ln);

        /* pre-scan find matches on this line */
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

        /* draw text shifted right by gutter */
        color_t line_bg = is_stop ? 0xFF333300 : COL_BLACK;   /* subtle yellow bg for stopped line */
        for (u32 col = 0; col < text_cols && col < ln->len; col++)
        {
            color_t fg = _fg_to_rgb(ln->fg[col]);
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
            else
            {
                canvas_glyph(canvas, col + GUTTER_COLS, row, (u8)ln->text[col], fg, line_bg);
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
    }

    /* cursor on empty row past document end */
    if (buf->cursor_row >= buf->line_count)
    {
        u32 screen_row = buf->cursor_row - buf->scroll_top + text_start_row;
        if (screen_row < text_start_row + vis_rows && buf->cursor_col < text_cols)
        {
            canvas_glyph(canvas, buf->cursor_col + GUTTER_COLS, screen_row, ' ', COL_BLACK, COL_WHITE);
        }
    }

    /* find bar */
    if (state && state->find_active != 0)
    {
        _find_bar_render(state, canvas, vis_rows + text_start_row, vis_cols);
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

        /* filename or [untitled] */
        const char *fname = buf->filename[0] ? buf->filename : "[untitled]";
        while (*fname && col < vis_cols - 1)
        {
            canvas_glyph(canvas, col++, bar_row, (u8)*fname, bar_fg, bar_bg);
            fname++;
        }

        /* modified indicator */
        if (buf->modified)
        {
            if (col + 2 < vis_cols)
            {
                canvas_glyph(canvas, col++, bar_row, ' ', bar_fg, bar_bg);
                canvas_glyph(canvas, col++, bar_row, '*', 0xFFFF8888, bar_bg);
            }
        }

        /* spacer */
        col += 2;

        /* Ln X, Col Y */
        const char *ln_label = "Ln ";
        while (*ln_label && col < vis_cols)
        {
            canvas_glyph(canvas, col++, bar_row, (u8)*ln_label, bar_fg, bar_bg);
            ln_label++;
        }
        /* render cursor line (1-based) */
        {
            char num[12];
            u32 n = buf->cursor_row + 1;
            i32 p = 0;
            char tmp[12];
            i32 tp = 0;
            if (n == 0)
            {
                tmp[tp++] = '0';
            }
            while (n > 0)
            {
                tmp[tp++] = (char)('0' + (n % 10));
                n /= 10;
            }
            for (i32 i = tp - 1; i >= 0; i--)
            {
                num[p++] = tmp[i];
            }
            num[p] = '\0';
            for (i32 i = 0; i < p && col < vis_cols; i++)
            {
                canvas_glyph(canvas, col++, bar_row, (u8)num[i], acc_fg, bar_bg);
            }
        }

        if (col + 6 < vis_cols)
        {
            canvas_glyph(canvas, col++, bar_row, ',', bar_fg, bar_bg);
            canvas_glyph(canvas, col++, bar_row, ' ', bar_fg, bar_bg);
            canvas_glyph(canvas, col++, bar_row, 'C', bar_fg, bar_bg);
            canvas_glyph(canvas, col++, bar_row, 'o', bar_fg, bar_bg);
            canvas_glyph(canvas, col++, bar_row, 'l', bar_fg, bar_bg);
            canvas_glyph(canvas, col++, bar_row, ' ', bar_fg, bar_bg);
        }
        /* render cursor col (1-based) */
        {
            char num[12];
            u32 n = buf->cursor_col + 1;
            i32 p = 0;
            char tmp[12];
            i32 tp = 0;
            if (n == 0)
            {
                tmp[tp++] = '0';
            }
            while (n > 0)
            {
                tmp[tp++] = (char)('0' + (n % 10));
                n /= 10;
            }
            for (i32 i = tp - 1; i >= 0; i--)
            {
                num[p++] = tmp[i];
            }
            num[p] = '\0';
            for (i32 i = 0; i < p && col < vis_cols; i++)
            {
                canvas_glyph(canvas, col++, bar_row, (u8)num[i], acc_fg, bar_bg);
            }
        }

        /* F-key hints (center of bar) */
        {
            const char *hints = "F4 Run | F5 Debug | F9 BP | ^+C Break";
            col += 3;
            color_t hint_fg = 0xFF666666;
            while (*hints && col < vis_cols - 15)
            {
                canvas_glyph(canvas, col++, bar_row, (u8)*hints, hint_fg, bar_bg);
                hints++;
            }
        }

        /* right-aligned: line count */
        {
            char cnt[16];
            u32 n = buf->line_count;
            i32 p = 0;
            char tmp[12];
            i32 tp = 0;
            if (n == 0)
            {
                tmp[tp++] = '0';
            }
            while (n > 0)
            {
                tmp[tp++] = (char)('0' + (n % 10));
                n /= 10;
            }
            for (i32 i = tp - 1; i >= 0; i--)
            {
                cnt[p++] = tmp[i];
            }
            cnt[p] = '\0';

            const char *suffix = " lines";
            i32 slen = 6;
            i32 total_len = p + slen;
            i32 start_col = (i32)vis_cols - total_len - 1;
            if (start_col > (i32)col)
            {
                u32 sc = (u32)start_col;
                for (i32 i = 0; i < p && sc < vis_cols; i++)
                {
                    canvas_glyph(canvas, sc++, bar_row, (u8)cnt[i], acc_fg, bar_bg);
                }
                for (i32 i = 0; i < slen && sc < vis_cols; i++)
                {
                    canvas_glyph(canvas, sc++, bar_row, (u8)suffix[i], bar_fg, bar_bg);
                }
            }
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
    i32 pos = 0;
    u64 uv;
    if (val < 0)
    {
        buf[pos++] = '-';
        uv = (u64)(-val);
    }
    else
    {
        uv = (u64)val;
    }
    /* convert to string (reversed) */
    char tmp[20];
    i32 tpos = 0;
    if (uv == 0)
    {
        tmp[tpos++] = '0';
    }
    else
    {
        while (uv > 0)
        {
            tmp[tpos++] = (char)('0' + (uv % 10));
            uv /= 10;
        }
    }
    for (i32 i = tpos - 1; i >= 0; i--)
    {
        buf[pos++] = tmp[i];
    }
    buf[pos] = '\0';
    _dbg_draw_str(cvs, *col, row, buf, fg, bg);
    *col += (u32)pos;
}

static void _dbg_draw_hex64(canvas_t *cvs, u32 *col, u32 row, u64 val, color_t fg, color_t bg)
{
    char buf[19];
    buf[0] = '0';
    buf[1] = 'x';
    const char *hex = "0123456789ABCDEF";
    for (i32 i = 15; i >= 0; i--)
    {
        buf[2 + (15 - i)] = hex[(val >> (i * 4)) & 0xF];
    }
    buf[18] = '\0';
    _dbg_draw_str(cvs, *col, row, buf, fg, bg);
    *col += 18;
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

static i64 _dbg_read_scalar_mem(void *addr, hash_class_t *cls)
{
    if (!addr || !cls)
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
    if (!addr)
    {
        return 0;
    }
    return *(u64 *)addr;
}

/* forward declarations for walker */
static u32 _dbg_global_count(debug_session_t *ds);
static hash_glbl_var_t *_dbg_global_at(debug_session_t *ds, u32 want_idx);

/* ---- struct expand set helpers ---- */

static bool _dbg_is_expanded(paradise_state_t *ps, void *addr)
{
    if (!ps || !addr)
    {
        return false;
    }
    for (u32 i = 0; i < ps->expand_count; i++)
    {
        if (ps->expand_addrs[i] == addr)
        {
            return true;
        }
    }
    return false;
}

static void _dbg_toggle_expanded(paradise_state_t *ps, void *addr)
{
    if (!ps || !addr)
    {
        return;
    }
    for (u32 i = 0; i < ps->expand_count; i++)
    {
        if (ps->expand_addrs[i] == addr)
        {
            ps->expand_addrs[i] = ps->expand_addrs[ps->expand_count - 1];
            ps->expand_count--;
            return;
        }
    }
    if (ps->expand_count < DBG_MAX_EXPAND_SLOTS)
    {
        ps->expand_addrs[ps->expand_count++] = addr;
    }
}

static void _dbg_clear_all_expanded(paradise_state_t *ps)
{
    if (!ps)
    {
        return;
    }
    ps->expand_count = 0;
}

/* ---- struct-aware item model ---- */

/*
 * _dbg_is_expandable -- returns true if the type is a struct (by value or
 * pointer-to-struct with non-null value) that can be drilled into.
 */
static bool _dbg_is_expandable(hash_class_t *cls, void *addr)
{
    if (!cls || !addr)
    {
        return false;
    }
    /* struct by value */
    if (cls->member_lst && cls->ptr_stars_cnt == 0)
    {
        return true;
    }
    /* pointer to struct: dereferenceable if non-null */
    if (cls->ptr_stars_cnt == 1 && cls->base_class
        && cls->base_class->member_lst)
    {
        u64 pval = *(u64 *)addr;
        return pval != 0;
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
 * parent_addr: base address of the struct instance in target memory.
 * m: the member descriptor.
 * For MLF_STATIC members, returns m->static_data.
 * For normal members, returns parent_addr + m->offset.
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
 * pointed-to struct's base address. For by-value struct, return addr as-is.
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
        u64 pval = *(u64 *)addr;
        if (pval == 0)
        {
            return (0);
        }
        return (void *)(uintptr_t)pval;
    }
    return addr;
}

/*
 * Walk info for a single item in the debug panel virtual tree.
 */
typedef struct {
    const char    *name;       /* variable or member name */
    hash_class_t  *cls;        /* type of this item */
    void          *addr;       /* memory address of the data */
    u32            depth;      /* nesting depth (0 = top-level variable) */
    bool           is_header;  /* true for "Locals"/"Globals" section headers */
    u8             scope;      /* 'P' param, 'L' local, 'G' global, 'M' member */
} dbg_walk_item_t;

/*
 * _dbg_count_struct_items -- recursively count how many items an expanded struct
 * contributes (its members, plus recursively expanded sub-structs).
 */
static u32 _dbg_count_struct_items(paradise_state_t *ps, hash_class_t *cls,
                                   void *addr, u32 depth)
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

    u32 count = 0;
    member_lst_t *m = sc->member_lst;
    while (m)
    {
        if (m->flags & MLF_FUN)
        {
            m = m->next;
            continue;
        }
        count++;
        void *maddr = _dbg_member_data_addr(struct_addr, m);
        if (maddr && _dbg_is_expandable(m->member_class, maddr)
            && _dbg_is_expanded(ps, maddr))
        {
            count += _dbg_count_struct_items(ps, m->member_class, maddr, depth + 1);
        }
        m = m->next;
    }
    return count;
}

/*
 * _dbg_count_var_items -- count items for one variable: 1 for the variable itself,
 * plus recursively expanded struct members.
 */
static u32 _dbg_count_var_items(paradise_state_t *ps, hash_class_t *cls, void *addr)
{
    u32 count = 1;
    if (cls && addr && _dbg_is_expandable(cls, addr) && _dbg_is_expanded(ps, addr))
    {
        count += _dbg_count_struct_items(ps, cls, addr, 0);
    }
    return count;
}

/*
 * _dbg_walk_struct -- walk expanded struct members, calling the visitor for each.
 * Returns the number of items visited (for advancing the flat index).
 * If target_idx >= 0, stops early when an item matches target_idx and fills *out.
 * flat_idx is the current running flat index (mutated).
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

        if (target_idx >= 0 && (i32)*flat_idx == target_idx && out)
        {
            out->name = m->str;
            out->cls = m->member_class;
            out->addr = maddr;
            out->depth = depth;
            out->is_header = false;
            out->scope = 'M';
            return visited;
        }
        (*flat_idx)++;
        visited++;

        if (maddr && _dbg_is_expandable(m->member_class, maddr)
            && _dbg_is_expanded(ps, maddr))
        {
            u32 sub = _dbg_walk_struct(ps, m->member_class, maddr, depth + 1,
                                       flat_idx, target_idx, out);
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

/*
 * _dbg_walk_item -- resolve flat item_idx to a walk info struct.
 * The virtual item list is: [Locals header] [local 0 + expansion] ... [Globals header] [global 0 + expansion] ...
 * Returns true if item_idx is valid and *out is filled.
 */
static bool _dbg_walk_item(paradise_state_t *ps, debug_session_t *ds,
                           debug_info_t *di, u32 item_idx, dbg_walk_item_t *out)
{
    if (!out)
    {
        return false;
    }
    memset(out, 0, sizeof(*out));

    u32 fidx = 0;

    /* Locals header at position 0 */
    if (item_idx == fidx)
    {
        out->name = "Locals";
        out->is_header = true;
        out->scope = 'L';
        return true;
    }
    fidx++;

    /* Local variables (if not collapsed) */
    u32 local_count = di ? di->var_count : 0;
    if (!ps || !ps->locals_collapsed)
    {
        for (u32 li = 0; li < local_count; li++)
        {
            debug_var_t *dv = &di->vars[li];
            void *vaddr = (void *)(uintptr_t)(
                (ds && (ds->trap_frame ? ds->trap_frame->rbp : ds->stopped_rbp))
                + dv->rbp_offset);

            if (item_idx == fidx)
            {
                out->name = dv->name;
                out->cls = dv->var_class;
                out->addr = vaddr;
                out->depth = 0;
                out->is_header = false;
                out->scope = (dv->flags & MLF_PARAM) ? 'P' : 'L';
                return true;
            }
            fidx++;

            if (dv->var_class && vaddr
                && _dbg_is_expandable(dv->var_class, vaddr)
                && _dbg_is_expanded(ps, vaddr))
            {
                _dbg_walk_struct(ps, dv->var_class, vaddr, 1, &fidx,
                                 (i32)item_idx, out);
                if (out->name)
                {
                    return true;
                }
            }
        }
    }

    /* Globals header */
    if (item_idx == fidx)
    {
        out->name = "Globals";
        out->is_header = true;
        out->scope = 'G';
        return true;
    }
    fidx++;

    /* Global variables (if not collapsed) */
    if (!ps || !ps->globals_collapsed)
    {
        u32 gcnt = _dbg_global_count(ds);
        for (u32 gi = 0; gi < gcnt; gi++)
        {
            hash_glbl_var_t *gv = _dbg_global_at(ds, gi);
            if (!gv)
            {
                continue;
            }
            void *vaddr = gv->data_addr;

            if (item_idx == fidx)
            {
                out->name = gv->str;
                out->cls = gv->var_class;
                out->addr = vaddr;
                out->depth = 0;
                out->is_header = false;
                out->scope = 'G';
                return true;
            }
            fidx++;

            if (gv->var_class && vaddr
                && _dbg_is_expandable(gv->var_class, vaddr)
                && _dbg_is_expanded(ps, vaddr))
            {
                _dbg_walk_struct(ps, gv->var_class, vaddr, 1, &fidx,
                                 (i32)item_idx, out);
                if (out->name)
                {
                    return true;
                }
            }
        }
    }

    return false;
}

static u32 _dbg_global_count(debug_session_t *ds)
{
    if (!ds)
    {
        return 0;
    }

    task_t *target = task_find(ds->target_task_id);
    if (!target || !target->ht)
    {
        return 0;
    }

    u32 count = 0;
    hash_table_t *ht = target->ht;
    while (ht)
    {
        for (u64 i = 0; i <= ht->mask; i++)
        {
            hash_entry_t *e = ht->buckets[i];
            while (e)
            {
                if (e->type & HTT_GLBL_VAR)
                {
                    count++;
                }
                e = e->next;
            }
        }
        ht = ht->parent;
    }

    return count;
}

static hash_glbl_var_t *_dbg_global_at(debug_session_t *ds, u32 want_idx)
{
    if (!ds)
    {
        return (0);
    }

    task_t *target = task_find(ds->target_task_id);
    if (!target || !target->ht)
    {
        return (0);
    }

    u32 idx = 0;
    hash_table_t *ht = target->ht;
    while (ht)
    {
        for (u64 i = 0; i <= ht->mask; i++)
        {
            hash_entry_t *e = ht->buckets[i];
            while (e)
            {
                if (e->type & HTT_GLBL_VAR)
                {
                    if (idx == want_idx)
                    {
                        return (hash_glbl_var_t *)e;
                    }
                    idx++;
                }
                e = e->next;
            }
        }
        ht = ht->parent;
    }

    return (0);
}

static u32 _dbg_panel_total_items(debug_session_t *ds, debug_info_t *di,
                                  paradise_state_t *ps)
{
    u32 total = 1; /* Locals header */

    u32 local_count = di ? di->var_count : 0;
    if (!ps || !ps->locals_collapsed)
    {
        for (u32 li = 0; li < local_count; li++)
        {
            debug_var_t *dv = &di->vars[li];
            void *vaddr = (void *)(uintptr_t)(
                (ds && (ds->trap_frame ? ds->trap_frame->rbp : ds->stopped_rbp))
                + dv->rbp_offset);
            total += _dbg_count_var_items(ps, dv->var_class, vaddr);
        }
    }

    total++; /* Globals header */

    if (!ps || !ps->globals_collapsed)
    {
        u32 gcnt = _dbg_global_count(ds);
        for (u32 gi = 0; gi < gcnt; gi++)
        {
            hash_glbl_var_t *gv = _dbg_global_at(ds, gi);
            if (!gv)
            {
                continue;
            }
            total += _dbg_count_var_items(ps, gv->var_class, gv->data_addr);
        }
    }

    return total;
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

static void _dbg_panel_draw_value(canvas_t *cvs, u32 *col, u32 row,
                                  hash_class_t *cls, void *addr,
                                  color_t type_fg, color_t val_fg, color_t bg)
{
    if (!cls)
    {
        return;
    }

    if (cls->raw_type == RT_F64)
    {
        _dbg_draw_str(cvs, *col, row, "(f64) ", type_fg, bg);
        *col += 6;
        _dbg_draw_hex64(cvs, col, row, _dbg_read_f64_bits_mem(addr), val_fg, bg);
        return;
    }

    if (cls->ptr_stars_cnt > 0)
    {
        u64 pval = addr ? (u64)(uintptr_t)(*(void **)addr) : 0;
        _dbg_draw_hex64(cvs, col, row, pval, val_fg, bg);
        /* u8* / i8*: also show string content after the hex address */
        if (pval && cls->ptr_stars_cnt == 1
            && (cls->raw_type == RT_U8 || cls->raw_type == RT_I8))
        {
            _dbg_draw_str(cvs, *col, row, " \"", val_fg, bg);
            *col += 2;
            u32 cols = cvs->w / FONT_CELL_W;
            u32 max_chars = (cols > *col + 2) ? cols - *col - 2 : 0;
            if (max_chars > 48)
            {
                max_chars = 48;
            }
            u8 *sp = (u8 *)(uintptr_t)pval;
            u32 si = 0;
            while (si < max_chars && sp[si] != 0)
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
            *col += 1;
        }
        return;
    }

    if (cls->member_lst)
    {
        _dbg_draw_str(cvs, *col, row, "struct@", type_fg, bg);
        *col += 7;
        _dbg_draw_hex64(cvs, col, row, (u64)(uintptr_t)addr, val_fg, bg);
        return;
    }

    _dbg_draw_i64(cvs, col, row, _dbg_read_scalar_mem(addr, cls), val_fg, bg);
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
 * _dbg_search_ci -- case-insensitive substring match.
 */
static bool _dbg_search_ci(const char *hay, const char *needle, u32 needle_len)
{
    if (!hay || !needle || needle_len == 0)
    {
        return false;
    }
    u32 hlen = strlen(hay);
    if (hlen < needle_len)
    {
        return false;
    }
    for (u32 i = 0; i + needle_len <= hlen; i++)
    {
        u32 j;
        for (j = 0; j < needle_len; j++)
        {
            char a = hay[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z')
            {
                a += 32;
            }
            if (b >= 'A' && b <= 'Z')
            {
                b += 32;
            }
            if (a != b)
            {
                break;
            }
        }
        if (j == needle_len)
        {
            return true;
        }
    }
    return false;
}

/*
 * _dbg_search_update -- search-as-you-type: walk all items, find first match,
 * set cursor to it. A match is any item whose name contains the query (CI).
 */
static void _dbg_search_update(paradise_state_t *s, debug_session_t *ds,
                                canvas_t *cvs)
{
    s->dbg_search_match = ~0u;
    if (s->dbg_search_len == 0)
    {
        return;
    }
    debug_info_t *di = dbg_get_func_debug_info(ds);
    u32 total = _dbg_panel_total_items(ds, di, s);
    for (u32 idx = 0; idx < total; idx++)
    {
        dbg_walk_item_t wi;
        if (!_dbg_walk_item(s, ds, di, idx, &wi))
        {
            continue;
        }
        if (wi.is_header)
        {
            continue;
        }
        if (_dbg_search_ci(wi.name, s->dbg_search_text, s->dbg_search_len))
        {
            s->dbg_search_match = idx;
            s->debug_panel_cursor = idx;
            /* scroll to make it visible */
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

/*
 * _dbg_search_next -- find next match after current cursor position.
 * dir: +1 forward, -1 backward.
 */
static void _dbg_search_next(paradise_state_t *s, debug_session_t *ds,
                              canvas_t *cvs, i32 dir)
{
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
    u32 start = s->debug_panel_cursor;
    u32 idx = start;
    for (u32 i = 0; i < total; i++)
    {
        if (dir > 0)
        {
            idx = (idx + 1) % total;
        }
        else
        {
            idx = (idx == 0) ? total - 1 : idx - 1;
        }
        dbg_walk_item_t wi;
        if (!_dbg_walk_item(s, ds, di, idx, &wi))
        {
            continue;
        }
        if (wi.is_header)
        {
            continue;
        }
        if (_dbg_search_ci(wi.name, s->dbg_search_text, s->dbg_search_len))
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

static void _debug_panel_render(canvas_t *cvs, debug_session_t *ds)
{
    paradise_state_t *state = (paradise_state_t *)task_current()->proc_data;
    if (!ds || ds->stop_reason == DBG_STOP_NONE)
    {
        return;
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
    u32 local_count = di ? di->var_count : 0;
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
                count = _dbg_global_count(ds);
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
        else if (wi.scope == 'M')
        {
            /* Struct member row -- indented by depth */
            u32 indent = 2 + wi.depth * 2;
            for (u32 s = 0; s < indent && col < vis_cols - 1; s++)
            {
                col++;
            }

            /* expand/collapse indicator for nested expandable structs */
            bool expandable = wi.cls && wi.addr
                              && _dbg_is_expandable(wi.cls, wi.addr);
            if (expandable)
            {
                bool exp = _dbg_is_expanded(state, wi.addr);
                const char *arrow = exp ? "v" : ">";
                _dbg_draw_str(cvs, col, panel_row, arrow, expand_fg, row_bg);
                col += 1;
            }
            else
            {
                col += 1;
            }

            _dbg_draw_str(cvs, col, panel_row, ".", member_fg, row_bg);
            col += 1;
            if (wi.name)
            {
                _dbg_draw_str(cvs, col, panel_row, wi.name, member_fg, row_bg);
                col += strlen(wi.name);
            }
            _dbg_draw_str(cvs, col, panel_row, " : ", type_fg, row_bg);
            col += 3;
            if (wi.cls && wi.cls->str)
            {
                _dbg_draw_str(cvs, col, panel_row, wi.cls->str, type_fg, row_bg);
                col += strlen(wi.cls->str);
            }

            if (expandable && !_dbg_is_expanded(state, wi.addr))
            {
                /* collapsed struct member: show field count */
                hash_class_t *sc = _dbg_struct_class(wi.cls);
                if (sc)
                {
                    _dbg_draw_str(cvs, col, panel_row, " {", type_fg, row_bg);
                    col += 2;
                    _dbg_draw_i64(cvs, &col, panel_row, (i64)sc->member_cnt,
                                  type_fg, row_bg);
                    _dbg_draw_str(cvs, col, panel_row, " fields}", type_fg, row_bg);
                }
            }
            else if (!expandable)
            {
                /* leaf member: show value */
                _dbg_draw_str(cvs, col, panel_row, " = ", val_fg, row_bg);
                col += 3;
                _dbg_panel_draw_value(cvs, &col, panel_row, wi.cls, wi.addr,
                                      type_fg, val_fg, row_bg);
            }
        }
        else
        {
            /* Top-level variable (P, L, G) */
            bool expandable = wi.cls && wi.addr
                              && _dbg_is_expandable(wi.cls, wi.addr);
            if (expandable)
            {
                bool exp = _dbg_is_expanded(state, wi.addr);
                const char *arrow = exp ? "v " : "> ";
                _dbg_draw_str(cvs, col, panel_row, arrow, expand_fg, row_bg);
                col += 2;
            }
            else
            {
                _dbg_draw_str(cvs, col, panel_row, "  ", row_bg, row_bg);
                col += 2;
            }

            const char *scope_str = "  ";
            if (wi.scope == 'P')
            {
                scope_str = "P ";
            }
            else if (wi.scope == 'L')
            {
                scope_str = "L ";
            }
            else if (wi.scope == 'G')
            {
                scope_str = "G ";
            }
            _dbg_draw_str(cvs, col, panel_row, scope_str, scope_fg, row_bg);
            col += 2;

            if (wi.name)
            {
                _dbg_draw_str(cvs, col, panel_row, wi.name, name_fg, row_bg);
                col += strlen(wi.name);
            }
            _dbg_draw_str(cvs, col, panel_row, " : ", type_fg, row_bg);
            col += 3;
            if (wi.cls && wi.cls->str)
            {
                _dbg_draw_str(cvs, col, panel_row, wi.cls->str, type_fg, row_bg);
                col += strlen(wi.cls->str);
            }

            if (expandable && !_dbg_is_expanded(state, wi.addr))
            {
                /* collapsed struct: show field count */
                hash_class_t *sc = _dbg_struct_class(wi.cls);
                if (sc)
                {
                    _dbg_draw_str(cvs, col, panel_row, " {", type_fg, row_bg);
                    col += 2;
                    _dbg_draw_i64(cvs, &col, panel_row, (i64)sc->member_cnt,
                                  type_fg, row_bg);
                    _dbg_draw_str(cvs, col, panel_row, " fields}", type_fg, row_bg);
                }
            }
            else if (!expandable || _dbg_is_expanded(state, wi.addr))
            {
                /* non-struct or expanded struct: show value */
                _dbg_draw_str(cvs, col, panel_row, " = ", val_fg, row_bg);
                col += 3;
                _dbg_panel_draw_value(cvs, &col, panel_row, wi.cls, wi.addr,
                                      type_fg, val_fg, row_bg);
            }
        }
    }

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
                "F5 Cont | F6 Stop | F7 Into | F8 Over | F10 Out | F9 BP | Enter Toggle",
                0xFF666666, panel_bg);
        }
    }

    canvas_present(cvs);
}

/* ==================================================================== */
/*  F5 child execution (W-021..W-026)                                   */
/* ==================================================================== */

static void _child_scroll_up(canvas_t *cvs)
{
    u32 row_px = FONT_CELL_H;
    u32 stride = cvs->w;
    u32 total  = stride * cvs->h;
    u32 shift  = stride * row_px;

    if (shift >= total)
    {
        canvas_clear(cvs, COL_BLACK);
        return;
    }

    /* shift pixel rows up */
    memmove(cvs->buf, cvs->buf + shift, (total - shift) * sizeof(uint32_t));
    /* clear last row */
    memset(cvs->buf + (total - shift), 0, shift * sizeof(uint32_t));
}

static void _child_put_char(char c)
{
    child_state_t *cs = (child_state_t *)task_current()->proc_data;
    canvas_t *cvs = win_canvas(win_current());
    if (!cvs || !cs)
    {
        return;
    }

    u32 cols = cvs->w / FONT_CELL_W;
    u32 rows = cvs->h / FONT_CELL_H;

    if (c == '\n')
    {
        cs->out_col = 0;
        cs->out_row++;
    }
    else if (c == '\r')
    {
        cs->out_col = 0;
    }
    else if (c == '\t')
    {
        cs->out_col = (cs->out_col + 4) & ~3u;
    }
    else
    {
        if (cs->out_col >= cols)
        {
            cs->out_col = 0;
            cs->out_row++;
        }

        while (cs->out_row >= rows)
        {
            _child_scroll_up(cvs);
            cs->out_row--;
        }

        task_t *t = task_current();
        u8 fg_idx = t ? t->sink[t->active_chan].fg : COLOR_INPUT;
        color_t fg = COL_WHITE;
        switch (fg_idx)
        {
            case 0x04: fg = COL_RED;         break;   /* errors */
            case 0x0A: fg = COL_LIGHT_GREEN; break;   /* output green */
            default:   fg = COL_WHITE;       break;
        }
        canvas_glyph(cvs, cs->out_col, cs->out_row, (u8)c, fg, COL_BLACK);
        cs->out_col++;
    }

    /* scroll if needed */
    while (cs->out_row >= rows)
    {
        _child_scroll_up(cvs);
        cs->out_row--;
    }

    canvas_present(cvs);
}

static void _pre_exec_plant_bps(compiler_ctx_t *cc, void *userdata)
{
    debug_session_t *ds = (debug_session_t *)userdata;
    if (!ds || !cc->stmt_map)
    {
        return;
    }

    /* merge new stmt_map entries into debug session's existing map.
       Both arrays are sorted by code_addr within each compilation.
       We append new entries and re-sort so binary search works. */
    if (!ds->stmt_map)
    {
        ds->stmt_map = cc->stmt_map;
        cc->stmt_map = (0);
    }
    else
    {
        stmt_map_t *nw = cc->stmt_map;
        stmt_map_t *old = ds->stmt_map;
        u32 total = old->count + nw->count;
        u32 need_cap = total;
        if (need_cap > old->capacity)
        {
            stmt_entry_t *merged = (stmt_entry_t *)malloc(sizeof(stmt_entry_t) * need_cap);
            if (merged)
            {
                if (old->entries)
                {
                    memcpy(merged, old->entries, sizeof(stmt_entry_t) * old->count);
                    free(old->entries);
                }
                old->entries = merged;
                old->capacity = need_cap;
            }
        }
        if (old->entries && nw->entries)
        {
            memcpy(&old->entries[old->count], nw->entries,
                   sizeof(stmt_entry_t) * nw->count);
            old->count = total;
            /* insertion sort by code_addr -- both halves are already sorted */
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
        free(nw->entries);
        free(nw);
        cc->stmt_map = (0);
    }

    /* snapshot top-level locals (func_seq == 0) for debug panel */
    if (cc->flags & CCF_DEBUG)
    {
        u32 var_count = 0;
        member_lst_t *lv = cc->local_vars;
        while (lv)
        {
            var_count++;
            lv = lv->next;
        }

        /* free previous snapshot */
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

        if (var_count > 0)
        {
            debug_info_t *di = (debug_info_t *)malloc(sizeof(debug_info_t));
            if (di)
            {
                di->vars = (debug_var_t *)malloc(sizeof(debug_var_t) * var_count);
                di->var_count = var_count;
                di->first_line = 1;
                di->last_line  = cc->line_num;

                if (di->vars)
                {
                    u32 idx = 0;
                    lv = cc->local_vars;
                    while (lv)
                    {
                        debug_var_t *dv = &di->vars[idx];
                        if (lv->str)
                        {
                            size_t nlen = strlen(lv->str) + 1;
                            dv->name = (char *)malloc(nlen);
                            if (dv->name)
                            {
                                memcpy(dv->name, lv->str, nlen);
                            }
                        }
                        else
                        {
                            dv->name = (0);
                        }
                        dv->var_class  = lv->member_class;
                        dv->rbp_offset = lv->offset;
                        dv->size       = lv->size;
                        dv->flags      = lv->flags;
                        idx++;
                        lv = lv->next;
                    }
                }
                ds->top_level_dbg = di;
                dbg_printf("DBG:TOP_LEVEL_LOCALS count=%u\n", var_count);
            }
        }
        else
        {
            dbg_printf("DBG:TOP_LEVEL_LOCALS count=0\n");
        }
    }

    /* plant breakpoints that were set before F5 */
    dbg_printf("DBG:BP_PLANT_LOOP bp_count=%u stmt_count=%u\n",
               ds->bp_count, ds->stmt_map->count);
    for (u32 bi = 0; bi < ds->bp_count; bi++)
    {
        dbg_breakpoint_t *bp = &ds->breakpoints[bi];
        if (bp->enabled && !bp->planted_addr)
        {
            /* snap-forward: find exact match first, then nearest line >= bp->line */
            stmt_entry_t *se = (0);
            stmt_entry_t *snap = (0);
            for (u32 si = 0; si < ds->stmt_map->count; si++)
            {
                u32 sl = ds->stmt_map->entries[si].source_line;
                if (sl == bp->line)
                {
                    se = &ds->stmt_map->entries[si];
                    break;
                }
                if (sl > bp->line)
                {
                    if (!snap || sl < snap->source_line)
                    {
                        snap = &ds->stmt_map->entries[si];
                    }
                }
            }
            if (!se)
            {
                se = snap;
            }
            if (se)
            {
                bp->planted_addr = se->code_addr;
                dbg_bp_plant(bp);
                dbg_printf("DBG:BP_PLANTED line=%u->%u addr=0x%llx\n",
                           bp->line, se->source_line,
                           (unsigned long long)bp->planted_addr);
            }
            else
            {
                dbg_printf("DBG:BP_NO_MATCH line=%u\n", bp->line);
            }
        }
    }

    /* stop-at-first-line: plant temporary BP at first stmt_map entry */
    if (ds->stop_at_first && ds->stmt_map->count > 0)
    {
        u64 addr = ds->stmt_map->entries[0].code_addr;
        ds->first_stop_addr = addr;
        ds->first_stop_byte = *(u8 *)addr;
        *(volatile u8 *)addr = 0xCC;
        ds->stop_at_first = false;
        dbg_printf("DBG:FIRST_STOP planted at 0x%llx line=%u\n",
                   (unsigned long long)addr,
                   ds->stmt_map->entries[0].source_line);
    }
}

static void _child_entry(void)
{
    dbg_serial("CHILD:ALIVE\r\n");
    task_t *self = task_current();
    dbg_serial("CHILD:SELF-OK\r\n");

    /* allocate per-child state and wire proc_data */
    child_state_t *cs = (child_state_t *)malloc(sizeof(child_state_t));
    if (cs)
    {
        cs->out_col = 0;
        cs->out_row = 0;
    }
    self->proc_data = cs;
    dbg_serial("CHILD:CS-OK\r\n");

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
    canvas_t *child_cvs = win_canvas(win);
    dbg_serial("CHILD:WIN-OK\r\n");

    /* position child window in the right half of the screen */
    if (win)
    {
        u16 right_x = scr_w / 2;
        u16 top_y = FONT_CELL_H;
        wm_move(win, right_x, top_y);
        wm_set_always_on_top(win, 1);
    }

    /* wire output */
    self->sink[TASK_CHAN_OUT].emit = _child_put_char;
    self->sink[TASK_CHAN_ERR].emit = _child_put_char;

    if (child_cvs)
    {
        canvas_clear(child_cvs, COL_BLACK);
        canvas_present(child_cvs);
    }
    dbg_serial("CHILD:CVS-OK\r\n");

    /* read snapshot from parent's proc_data */
    paradise_state_t *parent_state = (paradise_state_t *)self->parent->proc_data;
    char *snap = parent_state ? parent_state->child_snapshot : (0);

    /* check if parent requested a debug run (F5, not F4) */
    debug_session_t *ds = parent_state ? parent_state->debug_session : (0);
    u32 dbg_flags = 0;
    if (ds && parent_state->child_run_debug)
    {
        dbg_flags = CCF_DEBUG;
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
        compiler_ctx_t *cc = compiler_ctx_new(snap, dbg_flags, "F5");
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
            if (dbg_flags & CCF_DEBUG)
            {
                cc->pre_exec = _pre_exec_plant_bps;
                cc->pre_exec_data = ds;
            }
            dbg_serial("CHILD:PRE-EXEC\r\n");
            exec_cmd_line(cc);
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

            compiler_ctx_del(cc);
            dbg_serial("CHILD:CTX-DEL\r\n");
        }
    }

    /* signal program exit to debugger */
    if (ds && (dbg_flags & CCF_DEBUG))
    {
        ds->stop_reason = DBG_STOP_EXIT;
        ds->stopped_line = 0;
        ds->stop_generation++;
        g_dbg_session = (0);
    }

    if (win && wm_should_close(win))
    {
        dbg_serial("CHILD:CLOSE-REQUESTED\r\n");
        return;
    }

    dbg_serial("CHILD:DONE\r\n");

    /* stay alive (ADR-B01b) -- idle loop until WM destroys our window */
    for (;;)
    {
        event_t ev = event_poll(&self->events);
        if (ev.type == EV_MSG && ev.msg.code == MSG_WM_WINDOW_DESTROYED)
        {
            break;
        }
        task_yield();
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

static void _f5_spawn(doc_buffer_t *buf)
{
    paradise_state_t *state = (paradise_state_t *)task_current()->proc_data;

    /* kill existing child if alive */
    _kill_child();

    /* reset debug session stop state for fresh run */
    if (state->debug_session)
    {
        state->debug_session->stop_reason = DBG_STOP_NONE;
        state->debug_session->stopped_line = 0;
        state->debug_session->stopped_probe = 0;
        state->debug_session->stopped_addr = 0;
        state->debug_session->stopped_rbp = 0;
        state->debug_session->frame_depth = 0;
        state->debug_session->step_mode = DBG_STEP_NONE;
        state->debug_session->probe_map = (0);
        state->debug_session->trap_frame = (0);

        /* free old stmt_map (owned by session from previous run) */
        if (state->debug_session->stmt_map)
        {
            if (state->debug_session->stmt_map->entries)
            {
                free(state->debug_session->stmt_map->entries);
            }
            free(state->debug_session->stmt_map);
            state->debug_session->stmt_map = (0);
        }

        /* unplant all breakpoints but keep the line numbers */
        for (u32 i = 0; i < state->debug_session->bp_count; i++)
        {
            if (state->debug_session->breakpoints[i].is_planted)
            {
                dbg_bp_unplant(&state->debug_session->breakpoints[i]);
            }
            state->debug_session->breakpoints[i].planted_addr = 0;
            state->debug_session->breakpoints[i].is_planted = false;
            state->debug_session->breakpoints[i].needs_replant = false;
        }

        /* clear stale first-stop state (don't write to the address --
           child's JIT code was already freed by _kill_child above) */
        state->debug_session->first_stop_addr = 0;
        state->debug_session->first_stop_byte = 0;

        /* detach global session pointer (child cleanup may have been skipped on crash) */
        if (g_dbg_session == state->debug_session)
        {
            g_dbg_session = (0);
        }

        state->debug_stopped_line = 0;
        state->last_stop_gen = 0;
        state->debug_session->stop_at_first = (state->debug_session->bp_count > 0);
    }

    state->child_run_debug = true;

    /* snapshot buffer */
    char *snap = _doc_snapshot(buf);
    if (!snap)
    {
        return;
    }

    /* stash snapshot for child to pick up via parent->proc_data */
    if (state->child_snapshot)
    {
        free(state->child_snapshot);
    }
    state->child_snapshot = snap;

    /* create child task -- it will create its own window in _child_entry */
    int child_id = task_create("F5-child", _child_entry);
    if (child_id < 0)
    {
        free(state->child_snapshot);
        state->child_snapshot = (0);
        return;
    }
}

/* ==================================================================== */
/*  _bp_adjust_lines -- shift BP line numbers after editor line changes  */
/* ==================================================================== */

static void _bp_adjust_lines(paradise_state_t *state, u32 after_row, i32 delta)
{
    if (!state->debug_session)
    {
        return;
    }
    u32 threshold = after_row + 1;   /* BPs are 1-based, after_row is 0-based */
    for (u32 i = 0; i < state->debug_session->bp_count; i++)
    {
        dbg_breakpoint_t *bp = &state->debug_session->breakpoints[i];
        if (bp->line > threshold)
        {
            bp->line = (u32)((i32)bp->line + delta);
        }
    }
}

/* ==================================================================== */
/*  _f4_spawn -- run without debugger (spawn child, ignore breakpoints) */
/* ==================================================================== */

static void _f4_spawn(doc_buffer_t *buf)
{
    paradise_state_t *state = (paradise_state_t *)task_current()->proc_data;

    _kill_child();
    state->child_run_debug = false;

    char *snap = _doc_snapshot(buf);
    if (!snap)
    {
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
    }
}

/* ==================================================================== */
/*  Entry point -- v2 windowed editor (W-019)                           */
/* ==================================================================== */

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
    self->proc_data = state;

    /* request a window from the WM via IPC */
    if (!event_get_wm_task())
    {
        dbg_serial("PARADISE: no WM task\r\n");
        self->proc_data = (0);
        free(state);
        return;
    }

    /* create a small initial window, then maximize to fill below topbar */
    window_t *win = win_create(640, 400);
    if (!win || !win->canvas)
    {
        dbg_serial("PARADISE: window creation failed\r\n");
        self->proc_data = (0);
        free(state);
        return;
    }
    canvas_t *cvs = win->canvas;
    i64 win_id = (i64)(u64)win;

    /* maximize: fill screen below topbar */
    state->editor_window = win;
    win_maximize(win);
    cvs = win->canvas;

    /* create the document buffer */
    doc_buffer_t *buf = doc_buffer_create();
    if (!buf)
    {
        task_t *wm = (task_t *)event_get_wm_task();

        dbg_serial("PARADISE: doc_buffer_create failed\r\n");
        if (wm)
        {
            msg_post(wm, MSG_WM_DESTROY_WINDOW, win_id, 0);
        }
        self->proc_data = (0);
        free(state);
        return;
    }

    /* load pending file if any */
    if (_pending_path[0] != '\0')
    {
        strncpy(buf->filename, _pending_path, 63);
        buf->filename[63] = '\0';
        _pending_path[0] = '\0';
        doc_load_fpfs(buf, buf->filename);
    }

    /* create debug session eagerly so breakpoints can be set before F5 */
    state->debug_session = dbg_session_create(0, (0));

    /* wire menu system */
    state->active_buf = buf;
    _menu_bar_init(state);
    _menu_bar_populate(state);

    /* initial render */
    u32 vis_rows = cvs->h / FONT_CELL_H;
    if (vis_rows > 1)
    {
        vis_rows--;
    }
    if (state->menu_bar.menu_count > 0 && vis_rows > 1)
    {
        vis_rows--;
    }
    doc_scroll_ensure_visible(buf, vis_rows);
    _editor_render(buf, cvs);
    _update_title(state, buf);

    /* main editor loop -- event-driven */
    int win_already_destroyed = 0;
    for (;;)
    {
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
                    /* child finished -- clear debug UI */
                    ds->stop_reason = DBG_STOP_NONE;
                    ds->stopped_line = 0;
                    ds->trap_frame = (0);
                    state->debug_stopped_line = 0;
                    state->debug_panel_focus = false;
                    _dbg_clear_all_expanded(state);
                    _dbg_search_close(state);

                    vis_rows = cvs->h / FONT_CELL_H;
                    if (vis_rows > 1)
                    {
                        vis_rows--;
                    }
                    doc_scroll_ensure_visible(buf, vis_rows);
                    _editor_render(buf, cvs);
                }
                else
                {
                    state->debug_stopped_line = ds->stopped_line;
                    state->debug_panel_focus = false;
                    state->debug_panel_scroll = 0;
                    state->debug_panel_cursor = 0;
                    _dbg_clear_all_expanded(state);
                    _dbg_search_close(state);

                    /* recalculate vis_rows accounting for debug panel */
                    vis_rows = cvs->h / FONT_CELL_H;
                    if (vis_rows > 1)
                    {
                        vis_rows--;
                    }
                    u32 ph = _dbg_panel_height(cvs);
                    if (vis_rows > ph)
                    {
                        vis_rows -= ph;
                    }

                    /* move cursor to stopped line and scroll into view */
                    if (ds->stopped_line > 0 && ds->stopped_line <= buf->line_count)
                    {
                        buf->cursor_row = ds->stopped_line - 1;
                        buf->cursor_col = 0;
                        doc_scroll_ensure_visible(buf, vis_rows);
                    }

                    _editor_render(buf, cvs);
                    _debug_panel_render(cvs, ds);
                }
            }

            task_yield();
            continue;
        }

        if (ev.type == EV_KEY_PRESS)
        {
            u8 sc   = ev.key.scancode;
            u8 mods = ev.key.modifiers;
            char ch  = ev.key.ascii;

            if (sc == SC_ESCAPE)
            {
                if (state->menu_bar.open_menu >= 0)
                {
                    _menu_close(state);
                    goto after_key;
                }
                if (state->find_active != 0)
                {
                    _find_close(state);
                    goto after_key;
                }
                break;
            }

            /* autocomplete popup key dispatch */
            if (state->ac_active)
            {
                if (sc == SC_ESCAPE)
                {
                    state->ac_active = 0;
                    goto after_key;
                }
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
                else if (sc == 0x1F)  /* Ctrl+S / Ctrl+Shift+S */
                {
                    if (ev.key.modifiers & MOD_SHIFT)
                    {
                        _save_as_dialog(state);
                    }
                    else if (buf->filename[0])
                    {
                        doc_save_fpfs(buf, buf->filename);
                        _update_title(state, buf);
                    }
                    else
                    {
                        _save_as_dialog(state);
                    }
                }
                else if (sc == 0x18)  /* Ctrl+O */
                {
                    _open_dialog(state);
                }
                else if (sc == 0x2E)  /* Ctrl+C */
                {
                    _clipboard_copy(buf);
                }
                else if (sc == 0x2D)  /* Ctrl+X */
                {
                    if (!_undo_in_progress && buf->sel_active)
                    {
                        u32 slen = 0;
                        char *stxt = doc_sel_to_text(buf, &slen);
                        if (stxt && slen > 0)
                        {
                            u32 s_sr, s_sc, s_er, s_ec;
                            doc_sel_get_range(buf, &s_sr, &s_sc, &s_er, &s_ec);
                            undo_entry_t ue;
                            memset(&ue, 0, sizeof(ue));
                            ue.type = UNDO_DELETE_TEXT;
                            ue.row = s_sr;
                            ue.col = s_sc;
                            ue.cursor_row = buf->cursor_row;
                            ue.cursor_col = buf->cursor_col;
                            ue.text_len = slen;
                            if (slen <= UNDO_TEXT_INLINE)
                            {
                                memcpy(ue.text_inline, stxt, slen);
                                free(stxt);
                            }
                            else
                            {
                                ue.text_heap = stxt;
                            }
                            undo_push(&buf->undo, &ue);
                        }
                        else if (stxt)
                        {
                            free(stxt);
                        }
                    }
                    _clipboard_cut(buf);
                    _update_title(state, buf);
                }
                else if (sc == 0x2F)  /* Ctrl+V */
                {
                    if (!_undo_in_progress)
                    {
                        if (buf->sel_active)
                        {
                            u32 slen = 0;
                            char *stxt = doc_sel_to_text(buf, &slen);
                            if (stxt && slen > 0)
                            {
                                u32 s_sr, s_sc, s_er, s_ec;
                                doc_sel_get_range(buf, &s_sr, &s_sc, &s_er, &s_ec);
                                undo_entry_t ue;
                                memset(&ue, 0, sizeof(ue));
                                ue.type = UNDO_DELETE_TEXT;
                                ue.row = s_sr;
                                ue.col = s_sc;
                                ue.cursor_row = buf->cursor_row;
                                ue.cursor_col = buf->cursor_col;
                                ue.text_len = slen;
                                if (slen <= UNDO_TEXT_INLINE)
                                {
                                    memcpy(ue.text_inline, stxt, slen);
                                    free(stxt);
                                }
                                else
                                {
                                    ue.text_heap = stxt;
                                }
                                undo_push(&buf->undo, &ue);
                            }
                            else if (stxt)
                            {
                                free(stxt);
                            }
                        }
                        if (g_clipboard_buf && g_clipboard_len > 0)
                        {
                            u32 pr = buf->cursor_row;
                            u32 pc = buf->cursor_col;
                            if (buf->sel_active)
                            {
                                u32 s_sr, s_sc, s_er, s_ec;
                                doc_sel_get_range(buf, &s_sr, &s_sc, &s_er, &s_ec);
                                pr = s_sr;
                                pc = s_sc;
                            }
                            undo_entry_t ue;
                            memset(&ue, 0, sizeof(ue));
                            ue.type = UNDO_INSERT_TEXT;
                            ue.row = pr;
                            ue.col = pc;
                            ue.cursor_row = buf->cursor_row;
                            ue.cursor_col = buf->cursor_col;
                            ue.text_len = g_clipboard_len;
                            if (g_clipboard_len <= UNDO_TEXT_INLINE)
                            {
                                memcpy(ue.text_inline, g_clipboard_buf, g_clipboard_len);
                            }
                            else
                            {
                                ue.text_heap = (char *)malloc(g_clipboard_len);
                                if (ue.text_heap)
                                {
                                    memcpy(ue.text_heap, g_clipboard_buf, g_clipboard_len);
                                }
                            }
                            undo_push(&buf->undo, &ue);
                        }
                    }
                    _clipboard_paste(buf);
                    _update_title(state, buf);
                }
                else if (sc == 0x20)  /* Ctrl+D: delete current line */
                {
                    doc_sel_clear(buf);
                    u8 was_modified = buf->modified;
                    if (buf->line_count > 1)
                    {
                        ed_line_destroy(buf->lines[buf->cursor_row]);
                        for (u32 i = buf->cursor_row; i < buf->line_count - 1; i++)
                        {
                            buf->lines[i] = buf->lines[i + 1];
                        }
                        buf->line_count--;
                        buf->lines[buf->line_count] = (0);
                        if (buf->cursor_row >= buf->line_count)
                        {
                            buf->cursor_row = buf->line_count - 1;
                        }
                    }
                    else
                    {
                        ed_line_t *ln = buf->lines[0];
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
                        _symbol_info(state, buf);
                    }
                }
                else if (sc == 0x2C)  /* Ctrl+Z */
                {
                    undo_entry_t *ue = undo_pop(&buf->undo);
                    if (ue)
                    {
                        _undo_apply_inverse(buf, ue);
                        _update_title(state, buf);
                    }
                }
                else if (sc == 0x15)  /* Ctrl+Y */
                {
                    undo_entry_t *ue = undo_pop_redo(&buf->undo);
                    if (ue)
                    {
                        _redo_apply(buf, ue);
                        _update_title(state, buf);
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
                        _editor_render(buf, cvs);
                        _debug_panel_render(cvs, state->debug_session);
                    }
                }
                else if (sc == 0x39)  /* Ctrl+Space -- autocomplete */
                {
                    _ac_trigger(state);
                }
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
                    _dbg_search_next(state, state->debug_session, cvs, +1);
                }
                else if (sc == SC_BACKSPACE)
                {
                    if (state->dbg_search_len > 0)
                    {
                        state->dbg_search_len--;
                        state->dbg_search_text[state->dbg_search_len] = '\0';
                        state->dbg_search_cursor = state->dbg_search_len;
                        _dbg_search_update(state, state->debug_session, cvs);
                    }
                }
                else if (sc == SC_F3)
                {
                    if (mods & MOD_SHIFT)
                    {
                        _dbg_search_next(state, state->debug_session, cvs, -1);
                    }
                    else
                    {
                        _dbg_search_next(state, state->debug_session, cvs, +1);
                    }
                }
                else if (ch >= 0x20 && ch < 0x7F
                         && state->dbg_search_len < DBG_SEARCH_MAX_LEN - 1)
                {
                    state->dbg_search_text[state->dbg_search_len] = (char)ch;
                    state->dbg_search_len++;
                    state->dbg_search_text[state->dbg_search_len] = '\0';
                    state->dbg_search_cursor = state->dbg_search_len;
                    _dbg_search_update(state, state->debug_session, cvs);
                }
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
                    if (!(state->debug_stopped_line > 0 && state->debug_panel_focus))
                    {
                        doc_sel_clear(buf);
                        doc_cursor_left(buf);
                    }
                    break;
                case SC_RIGHT_ARROW:
                    if (!(state->debug_stopped_line > 0 && state->debug_panel_focus))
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
                        u8 was_modified = buf->modified;
                        doc_sel_clear(buf);
                        bool was_line_join = (buf->cursor_col == 0 && buf->cursor_row > 0);
                        u32 join_row = buf->cursor_row;
                        if (!_undo_in_progress)
                        {
                            if (was_line_join)
                            {
                                undo_entry_t ue;
                                memset(&ue, 0, sizeof(ue));
                                ue.type = UNDO_JOIN_LINE;
                                ue.row = buf->cursor_row - 1;
                                ue.col = buf->lines[buf->cursor_row - 1]->len;
                                ue.cursor_row = buf->cursor_row;
                                ue.cursor_col = buf->cursor_col;
                                undo_push(&buf->undo, &ue);
                            }
                            else if (buf->cursor_col > 0)
                            {
                                ed_line_t *bln = buf->lines[buf->cursor_row];
                                undo_entry_t ue;
                                memset(&ue, 0, sizeof(ue));
                                ue.type = UNDO_DELETE_CHAR;
                                ue.row = buf->cursor_row;
                                ue.col = buf->cursor_col - 1;
                                ue.cursor_row = buf->cursor_row;
                                ue.cursor_col = buf->cursor_col;
                                ue.text_len = 1;
                                if (buf->cursor_col - 1 < bln->len)
                                {
                                    ue.text_inline[0] = bln->text[buf->cursor_col - 1];
                                }
                                if (!undo_try_coalesce(&buf->undo, &ue))
                                {
                                    undo_push(&buf->undo, &ue);
                                }
                            }
                        }
                        doc_backspace(buf);
                        if (was_line_join)
                        {
                            _bp_adjust_lines(state, join_row - 1, -1);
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
                        u8 was_modified = buf->modified;
                        doc_sel_clear(buf);
                        bool was_eol_join = (buf->cursor_col >= buf->lines[buf->cursor_row]->len
                                             && buf->cursor_row < buf->line_count - 1);
                        u32 del_row = buf->cursor_row;
                        if (!_undo_in_progress)
                        {
                            if (was_eol_join)
                            {
                                undo_entry_t ue;
                                memset(&ue, 0, sizeof(ue));
                                ue.type = UNDO_JOIN_LINE;
                                ue.row = buf->cursor_row;
                                ue.col = buf->lines[buf->cursor_row]->len;
                                ue.cursor_row = buf->cursor_row;
                                ue.cursor_col = buf->cursor_col;
                                undo_push(&buf->undo, &ue);
                            }
                            else if (buf->cursor_col < buf->lines[buf->cursor_row]->len)
                            {
                                ed_line_t *dln = buf->lines[buf->cursor_row];
                                undo_entry_t ue;
                                memset(&ue, 0, sizeof(ue));
                                ue.type = UNDO_DELETE_CHAR;
                                ue.row = buf->cursor_row;
                                ue.col = buf->cursor_col;
                                ue.cursor_row = buf->cursor_row;
                                ue.cursor_col = buf->cursor_col;
                                ue.text_len = 1;
                                ue.text_inline[0] = dln->text[buf->cursor_col];
                                undo_push(&buf->undo, &ue);
                            }
                        }
                        doc_delete(buf);
                        if (was_eol_join)
                        {
                            _bp_adjust_lines(state, del_row, -1);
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
                        debug_info_t *edi = dbg_get_func_debug_info(state->debug_session);
                        dbg_walk_item_t ewi;
                        if (_dbg_walk_item(state, state->debug_session, edi,
                                           state->debug_panel_cursor, &ewi))
                        {
                            if (ewi.is_header && ewi.scope == 'L')
                            {
                                state->locals_collapsed = !state->locals_collapsed;
                            }
                            else if (ewi.is_header && ewi.scope == 'G')
                            {
                                state->globals_collapsed = !state->globals_collapsed;
                            }
                            else if (!ewi.is_header && ewi.cls && ewi.addr
                                     && _dbg_is_expandable(ewi.cls, ewi.addr))
                            {
                                _dbg_toggle_expanded(state, ewi.addr);
                            }
                            _dbg_panel_clamp(state, cvs, state->debug_session, edi);
                        }
                    }
                    else
                    {
                        u8 was_modified = buf->modified;
                        doc_sel_clear(buf);
                        if (!_undo_in_progress)
                        {
                            undo_entry_t ue;
                            memset(&ue, 0, sizeof(ue));
                            ue.type = UNDO_SPLIT_LINE;
                            ue.row = buf->cursor_row;
                            ue.col = buf->cursor_col;
                            ue.cursor_row = buf->cursor_row;
                            ue.cursor_col = buf->cursor_col;
                            undo_push(&buf->undo, &ue);
                        }
                        u32 split_row = buf->cursor_row;
                        doc_split_line(buf);
                        _bp_adjust_lines(state, split_row, +1);
                        if (!was_modified && buf->modified)
                        {
                            _update_title(state, buf);
                        }
                    }
                    break;
                case SC_TAB:
                    if (!(state->debug_stopped_line > 0 && state->debug_panel_focus))
                    {
                        u8 was_modified = buf->modified;
                        doc_sel_clear(buf);
                        if (!_undo_in_progress)
                        {
                            u32 tab_spaces = 4 - (buf->cursor_col % 4);
                            undo_entry_t ue;
                            memset(&ue, 0, sizeof(ue));
                            ue.type = UNDO_INSERT_TEXT;
                            ue.row = buf->cursor_row;
                            ue.col = buf->cursor_col;
                            ue.cursor_row = buf->cursor_row;
                            ue.cursor_col = buf->cursor_col;
                            ue.text_len = tab_spaces;
                            memset(ue.text_inline, ' ', tab_spaces);
                            undo_push(&buf->undo, &ue);
                        }
                        doc_tab(buf, COLOR_INPUT);
                        if (!was_modified && buf->modified)
                        {
                            _update_title(state, buf);
                        }
                    }
                    break;
                case SC_F1: _help_keyboard_shortcuts(state); break;
                case SC_F4:          _f4_spawn(buf);                      break;
                case SC_F5:
                {
                    debug_session_t *ds = state->debug_session;
                    if (ds && ds->stop_reason != DBG_STOP_NONE)
                    {
                        state->debug_stopped_line = 0;
                        state->debug_panel_focus = false;
                        _dbg_search_close(state);
                        dbg_continue(ds);
                    }
                    else
                    {
                        _f5_spawn(buf);
                    }
                    break;
                }
                case SC_F6:  /* stop debugging -- kill child */
                {
                    debug_session_t *ds = state->debug_session;
                    if (ds && ds->stop_reason != DBG_STOP_NONE)
                    {
                        ds->stop_reason = DBG_STOP_NONE;
                        ds->stopped_line = 0;
                        ds->trap_frame = (0);
                        state->debug_stopped_line = 0;
                        state->debug_panel_focus = false;
                        _dbg_clear_all_expanded(state);
                        _dbg_search_close(state);
                        state->last_stop_gen = ds->stop_generation;
                        g_dbg_session = (0);
                    }
                    _kill_child();
                    break;
                }
                case SC_F7:  /* step into */
                {
                    debug_session_t *ds = state->debug_session;
                    if (ds && ds->stop_reason != DBG_STOP_NONE)
                    {
                        dbg_step_into(ds);
                    }
                    break;
                }
                case SC_F8:  /* step over */
                {
                    debug_session_t *ds = state->debug_session;
                    if (ds && ds->stop_reason != DBG_STOP_NONE)
                    {
                        dbg_step_over(ds);
                    }
                    break;
                }
                case SC_F9:  /* toggle breakpoint */
                {
                    debug_session_t *ds = state->debug_session;
                    if (ds)
                    {
                        u32 bp_line = buf->cursor_row + 1;  /* 1-based */
                        dbg_toggle_breakpoint(ds, bp_line);
                        _editor_render(buf, cvs);
                    }
                    break;
                }
                case SC_F10:  /* step out */
                {
                    debug_session_t *ds = state->debug_session;
                    if (ds && ds->stop_reason != DBG_STOP_NONE)
                    {
                        dbg_step_out(ds);
                    }
                    break;
                }
                case SC_F12:  /* go-to-definition */
                    _goto_definition(state, buf, vis_rows);
                    break;
                default:
                    if (!(state->debug_stopped_line > 0 && state->debug_panel_focus)
                        && ch >= 0x20 && ch <= 0x7E)
                    {
                        u8 was_modified = buf->modified;
                        if (buf->sel_active)
                        {
                            if (!_undo_in_progress)
                            {
                                u32 slen = 0;
                                char *stxt = doc_sel_to_text(buf, &slen);
                                if (stxt && slen > 0)
                                {
                                    u32 s_sr, s_sc, s_er, s_ec;
                                    doc_sel_get_range(buf, &s_sr, &s_sc, &s_er, &s_ec);
                                    undo_entry_t ue;
                                    memset(&ue, 0, sizeof(ue));
                                    ue.type = UNDO_DELETE_TEXT;
                                    ue.row = s_sr;
                                    ue.col = s_sc;
                                    ue.cursor_row = buf->cursor_row;
                                    ue.cursor_col = buf->cursor_col;
                                    ue.text_len = slen;
                                    if (slen <= UNDO_TEXT_INLINE)
                                    {
                                        memcpy(ue.text_inline, stxt, slen);
                                        free(stxt);
                                    }
                                    else
                                    {
                                        ue.text_heap = stxt;
                                    }
                                    undo_push(&buf->undo, &ue);
                                }
                                else if (stxt)
                                {
                                    free(stxt);
                                }
                            }
                            doc_sel_delete(buf);
                        }
                        doc_sel_clear(buf);
                        if (!_undo_in_progress)
                        {
                            undo_entry_t ue;
                            memset(&ue, 0, sizeof(ue));
                            ue.type = UNDO_INSERT_CHAR;
                            ue.row = buf->cursor_row;
                            ue.col = buf->cursor_col;
                            ue.cursor_row = buf->cursor_row;
                            ue.cursor_col = buf->cursor_col;
                            ue.text_inline[0] = ch;
                            ue.text_len = 1;
                            if (!undo_try_coalesce(&buf->undo, &ue))
                            {
                                undo_push(&buf->undo, &ue);
                            }
                        }
                        doc_insert_char(buf, ch, COLOR_INPUT);
                        if (!was_modified && buf->modified)
                        {
                            _update_title(state, buf);
                        }
                    }
                    break;
            }

after_key:
            vis_rows = cvs->h / FONT_CELL_H;
            if (vis_rows > 1)
            {
                vis_rows--;
            }
            if (state->menu_bar.menu_count > 0 && vis_rows > 1)
            {
                vis_rows--;
            }
            if (state->debug_stopped_line > 0)
            {
                u32 ph = _dbg_panel_height(cvs);
                if (vis_rows > ph)
                {
                    vis_rows -= ph;
                }
            }
            if (state->find_active == 1 && vis_rows > 1)
            {
                vis_rows--;
            }
            else if (state->find_active == 2 && vis_rows > 2)
            {
                vis_rows -= 2;
            }
            doc_scroll_ensure_visible(buf, vis_rows);
            _editor_render(buf, cvs);
            if (state->debug_stopped_line > 0)
            {
                _debug_panel_render(cvs, state->debug_session);
            }
            if (state->ac_active)
            {
                _ac_render_popup(state, buf, cvs);
            }
        }
        else if (ev.type == EV_MSG)
        {
            if (ev.msg.code == MSG_WM_WINDOW_RESIZED)
            {
                vis_rows = cvs->h / FONT_CELL_H;
                if (vis_rows > 1)
                {
                    vis_rows--;
                }
                if (state->menu_bar.menu_count > 0 && vis_rows > 1)
                {
                    vis_rows--;
                }
                if (state->debug_stopped_line > 0)
                {
                    u32 ph = _dbg_panel_height(cvs);
                    if (vis_rows > ph)
                    {
                        vis_rows -= ph;
                    }
                }
                if (state->find_active == 1 && vis_rows > 1)
                {
                    vis_rows--;
                }
                else if (state->find_active == 2 && vis_rows > 2)
                {
                    vis_rows -= 2;
                }
                doc_scroll_ensure_visible(buf, vis_rows);
                _editor_render(buf, cvs);
                if (state->debug_stopped_line > 0)
                {
                    _debug_panel_render(cvs, state->debug_session);
                }
            }
            else if (ev.msg.code == MSG_WM_WINDOW_DESTROYED)
            {
                win_already_destroyed = 1;
                break;
            }
            else if (ev.msg.code == MSG_TASK_CRASHED)
            {
                /* child crashed -- update debug state */
                debug_session_t *ds = state->debug_session;
                if (ds)
                {
                    ds->stop_reason = DBG_STOP_EXCEPTION;
                    state->debug_stopped_line = ds->stopped_line;
                }
                _editor_render(buf, cvs);
                _debug_panel_render(cvs, state->debug_session);
            }
        }
        else if (ev.type == EV_MOUSE_SCROLL)
        {
            i32 delta = (i32)ev.mouse_scroll.delta * 3;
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
                buf->scroll_top += (u32)(-delta);
                if (buf->scroll_top + vis_rows > buf->line_count)
                {
                    buf->scroll_top = (buf->line_count > vis_rows)
                                    ? buf->line_count - vis_rows : 0;
                }
            }
            _editor_render(buf, cvs);
            if (state->debug_stopped_line > 0)
            {
                _debug_panel_render(cvs, state->debug_session);
            }
        }
        else if (ev.type == EV_MOUSE_BUTTON)
        {
            if (ev.mouse_button.pressed)
            {
                u8 btn = ev.mouse_button.button;
                window_t *ewin = state->editor_window;
                i32 client_x = (i32)ev.mouse_button.x - (i32)ewin->x;
                i32 client_y = (i32)ev.mouse_button.y - (i32)ewin->y - TITLE_BAR_H;

                if (client_x >= 0 && client_y >= 0)
                {
                    u32 panel_start = (cvs->h / FONT_CELL_H) - _dbg_panel_height(cvs);
                    u32 panel_row = (u32)client_y / FONT_CELL_H;
                    if (state->debug_stopped_line > 0 && panel_row >= panel_start)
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
                                    dbg_walk_item_t mwi;
                                    if (_dbg_walk_item(state, state->debug_session,
                                                       di, item_idx, &mwi))
                                    {
                                        if (mwi.is_header && mwi.scope == 'L')
                                        {
                                            state->locals_collapsed = !state->locals_collapsed;
                                        }
                                        else if (mwi.is_header && mwi.scope == 'G')
                                        {
                                            state->globals_collapsed = !state->globals_collapsed;
                                        }
                                        else if (!mwi.is_header && mwi.cls && mwi.addr
                                                 && _dbg_is_expandable(mwi.cls, mwi.addr))
                                        {
                                            _dbg_toggle_expanded(state, mwi.addr);
                                        }
                                    }
                                    _dbg_panel_clamp(state, cvs, state->debug_session, di);
                                }
                            }
                        }
                        _editor_render(buf, cvs);
                        _debug_panel_render(cvs, state->debug_session);
                        continue;
                    }

                    state->debug_panel_focus = false;
                    _dbg_search_close(state);

                    /* ---- menu bar click (row 0 when menus present) ---- */
                    if (state->menu_bar.menu_count > 0)
                    {
                        u32 mgr = (u32)client_y / FONT_CELL_H;
                        u32 mgc = (u32)client_x / FONT_CELL_W;

                        if (menubar_click(&state->menu_bar, mgc, mgr))
                        {
                            _editor_render(buf, cvs);
                            if (state->debug_stopped_line > 0)
                            {
                                _debug_panel_render(cvs, state->debug_session);
                            }
                            continue;
                        }
                    }

                    u32 click_col = (u32)client_x / FONT_CELL_W;
                    u32 click_grid = (u32)client_y / FONT_CELL_H;
                    if (state->menu_bar.menu_count > 0 && click_grid > 0)
                    {
                        click_grid--;
                    }
                    u32 click_row = buf->scroll_top + click_grid;

                    if (click_row >= buf->line_count)
                    {
                        click_row = buf->line_count - 1;
                    }

                    if (click_col < GUTTER_COLS && state->debug_session)
                    {
                        u32 bp_line = click_row + 1;  /* 1-based source line */
                        if (btn == 0)
                        {
                            /* left click: add/remove breakpoint */
                            dbg_toggle_breakpoint(state->debug_session, bp_line);
                        }
                        else if (btn == 1)
                        {
                            /* right click: disable/enable existing breakpoint */
                            dbg_disable_toggle(state->debug_session, bp_line);
                        }
                        /* gutter clicks don't move cursor -- just re-render */
                        _editor_render(buf, cvs);
                        if (state->debug_stopped_line > 0)
                        {
                            _debug_panel_render(cvs, state->debug_session);
                        }
                    }
                    else if (btn == 0)
                    {
                        /* text area click: clear selection, reposition, start drag */
                        doc_sel_clear(buf);
                        buf->cursor_row = click_row;
                        buf->cursor_col = click_col >= GUTTER_COLS ? click_col - GUTTER_COLS : 0;

                        ed_line_t *ln = buf->lines[buf->cursor_row];
                        if (buf->cursor_col > ln->len)
                        {
                            buf->cursor_col = ln->len;
                        }

                        doc_sel_start(buf);
                        state->mouse_dragging = 1;

                        vis_rows = cvs->h / FONT_CELL_H;
                        if (vis_rows > 1)
                        {
                            vis_rows--;
                        }
                        if (state->menu_bar.menu_count > 0 && vis_rows > 1)
                        {
                            vis_rows--;
                        }
                        if (state->debug_stopped_line > 0)
                        {
                            u32 ph = _dbg_panel_height(cvs);
                            if (vis_rows > ph)
                            {
                                vis_rows -= ph;
                            }
                        }
                        doc_scroll_ensure_visible(buf, vis_rows);
                        _editor_render(buf, cvs);
                        if (state->debug_stopped_line > 0)
                        {
                            _debug_panel_render(cvs, state->debug_session);
                        }
                    }
                }
            }
            if (!ev.mouse_button.pressed)
            {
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
            i32 client_x = (i32)ev.mouse_move.x - (i32)ewin->x;
            i32 client_y = (i32)ev.mouse_move.y - (i32)ewin->y - TITLE_BAR_H;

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
                _editor_render(buf, cvs);
                if (state->debug_stopped_line > 0)
                {
                    _debug_panel_render(cvs, state->debug_session);
                }
            }
            else if (state->mouse_dragging)
            {
                if (client_x >= 0 && client_y >= 0)
                {
                    u32 click_col = (u32)client_x / FONT_CELL_W;
                    u32 drag_grid = (u32)client_y / FONT_CELL_H;
                    if (state->menu_bar.menu_count > 0 && drag_grid > 0)
                    {
                        drag_grid--;
                    }
                    u32 click_row = buf->scroll_top + drag_grid;

                    if (click_row >= buf->line_count)
                    {
                        click_row = buf->line_count - 1;
                    }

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

                    _editor_render(buf, cvs);
                    if (state->debug_stopped_line > 0)
                    {
                        _debug_panel_render(cvs, state->debug_session);
                    }
                }
            }
        }
    }

    /* cleanup */
    _kill_child();
    doc_buffer_destroy(buf);

    if (!win_already_destroyed)
    {
        task_t *wm = (task_t *)event_get_wm_task();
        if (wm)
        {
            msg_post(wm, MSG_WM_DESTROY_WINDOW, win_id, 0);
        }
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

    dbg_serial("PARADISE:EXIT\r\n");
}
