/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Fool -- the bootstrap process
/  - First task spawned by the kernel after hardware init.
/  - Owns the interactive shell. Spawns Paradise on command.
/  - If Paradise crashes or isn't started, Fool keeps running --
/    you always have a shell to work from.
/  - Populates the root symbol table (like Adam in TempleOS).
/    All child tasks inherit these symbols via parent chain.
/
*//*************************************************************************************/

#include "proc/fool.h"
#include "proc/paradise.h"
#include "arch/asm.h"
#include "shell/shell.h"
#include "shell/commands.h"
#include "task/task.h"
#include "sym/sym.h"
#include "lang/lang.h"
#include "video/console.h"
#include "video/canvas.h"
#include "video/compositor.h"
#include "video/cursor.h"
#include "video/color.h"
#include "stdlib/stdio.h"
#include "stdlib/string.h"
#include "stdlib/stdlib.h"
#include "arch/idt.h"
#include "arch/pit.h"
#include "arch/rtc.h"
#include "arch/apic.h"
#include "arch/tss.h"
#include "drivers/keyboard.h"
#include "drivers/mouse.h"
#include "drivers/speaker.h"
#include "mm/pmm.h"
#include "video/topbar.h"
#include "video/wm.h"
#include "video/win_api.h"
#include "event/event.h"
#include "fs/fpfs.h"
#include "ui/ui.h"
#include "ui/ui_file_browser.h"
#include "dbg.h"
#include "panic.h"
#include "include/export.h"

extern uint32_t get_framebuffer(void);
extern void disasm(const char *name);

static bool g_fool_00_init_completed = false;
static compiler_ctx_t *_fool_cc = (0);
static u32  _init_seq_checkpoint = 0;

static void *_fool_get_mosl_function(hash_table_t *ht, const char *name)
{
    hash_fun_t *fn = (hash_fun_t *)hash_find(name, ht, HTT_FUN);

    if (!fn)
    {
        return (void *) 0;
    }

    return fn->exe_addr;
}

static void *_fool_get_mosl_global(hash_table_t *ht, const char *name)
{
    hash_glbl_var_t *gv = (hash_glbl_var_t *)hash_find(name, ht, HTT_GLBL_VAR);

    if (!gv)
    {
        return (void *) 0;
    }

    return gv->data_addr;
}

void *fool_get_mosl_interop(const char *name, u64 type)
{
    task_t *curr_task;

    if (!g_fool_00_init_completed || !name || !*name)
    {
        return (void *) 0;
    }

    curr_task = task_current();
    if (!curr_task || !curr_task->ht)
    {
        return (void *) 0;
    }

    switch (type)
    {
    case FOOL_MOSL_INTEROP_FUN:
        return _fool_get_mosl_function(curr_task->ht, name);

    case FOOL_MOSL_INTEROP_GLOBAL:
        return _fool_get_mosl_global(curr_task->ht, name);

    default:
        return (void *) 0;
    }
}

/* ---- convenience wrappers callable from Paradise ---- */

/* Non-inline serial debug wrappers -- callable from compiled MOSL code */
static void fool_serial_puts(const char *s)   
{ 
    dbg_serial(s); 
}

static void serial_hex64(uint64_t v)     
{ 
    dbg_hex64(v); 
}

/* Dual-output printf: writes to both console (printf) and serial (dbg) */
static void tprintf(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    (void)n;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    dbg_serial(buf);
}

/* List all symbols reachable from the current task (local + parent chain) */
static void sym_list(void)
{
    sym_dump_all(task_current()->sym);
}

/* Remove a named symbol from the current task's table.
 * After forget("x"), the next compilation will treat x as a fresh var. */
static void forget(const char *name)
{
    sym_forget(task_current()->sym, name);
}

/* Reset Fool's compiler state back to the post-init checkpoint.
 * Removes all user-defined symbols added after 00_sys_init.mosl,
 * re-initializes the compiler context in-place so the REPL continues. */
static void fool_reset(void)
{
    task_t *t = task_current();

    if (_init_seq_checkpoint == 0)
    {
        cprintf(COL_RED, "reset: no init checkpoint set\n");
        return;
    }

    /* Wipe user-defined symbols from hash table */
    hash_forget(t->ht, _init_seq_checkpoint);
    t->ht->next_seq = _init_seq_checkpoint;

    /* Reset the compiler context in-place */
    if (_fool_cc)
    {
        compiler_ctx_t *cc = _fool_cc;

        /* Free include stack */
        include_stk_t *stk = cc->include_stk;
        while (stk)
        {
            include_stk_t *next = stk->next;
            free(stk);
            stk = next;
        }
        cc->include_stk = (0);

        /* Free IC stack */
        ic_ctx_stk_t *ics = cc->ic_stk;
        while (ics)
        {
            ic_ctx_stk_t *next = ics->next;
            free(ics);
            ics = next;
        }
        cc->ic_stk = (0);

        /* Free IC nodes and reinit sentinel */
        ic_init(cc);

        /* Free local vars */
        member_lst_t *local = cc->local_vars;
        while (local)
        {
            member_lst_t *next = local->next;
            if (local->str)
            {
                free(local->str);
            }
            free(local);
            local = next;
        }
        cc->local_vars = (0);

        /* Free PMT buffer */
        if (cc->pmt_buf)
        {
            free(cc->pmt_buf);
            cc->pmt_buf = (0);
        }

        /* Reset lexer state -- empty string triggers PMT on next lex() */
        cc->src      = "";
        cc->pos      = cc->src;
        cc->filename = "<fool>";
        cc->line_num = 1;
        cc->token    = TOK_SEMICOLON;

        /* Clear compilation temporaries */
        cc->cur_fun         = (0);
        cc->frame_min_offset = 0;
        cc->lb_leave        = (0);
        cc->goto_labels     = (0);
        cc->lb_break        = (0);
        cc->lb_continue     = (0);
        cc->lock_cnt        = 0;
        cc->want_lvalue     = false;
        cc->last_expr_class = (0);
        cc->cur_deref_size  = 0;
        cc->cur_arr_dim_idx = 0;
        cc->cur_arr_elem_sz = 0;
        cc->last_was_expr   = false;
        cc->last_call_void  = false;
        cc->no_stmt_record  = false;

        /* Clear diagnostics */
        cc->error_cnt   = 0;
        cc->warning_cnt = 0;

        /* Clear namespace state */
        cc->current_namespace[0] = '\0';
        cc->using_namespace[0]   = '\0';
    }

    cprintf(COL_GREEN, "reset: OK (seq checkpoint %u)\n", _init_seq_checkpoint);
}

/* Load and compile a source file from FPFS into the current task's symbol table.
   Returns 0 on success, -1 on error. Compiled symbols persist for future use. */
static int load(const char *path)
{
    if (!path || !path[0])
    {
        cprintf(COL_RED, "load: no path\n");
        return -1;
    }

    fpfs_dirent_t ent;
    uint32_t cwd_lba  = task_current()->cwd_lba;
    uint32_t cwd_secs = task_current()->cwd_secs;
    if (fpfs_resolve_path(path, cwd_lba, cwd_secs, &ent) < 0)
    {
        cprintf(COL_RED, "load: '%s' not found\n", path);
        return -1;
    }
    if (ent.size == 0 || ent.size > 64 * 1024)
    {
        cprintf(COL_RED, "load: bad size %u\n", ent.size);
        return -1;
    }

    char *buf = malloc(ent.size + 1);
    if (!buf)
    {
        cprintf(COL_RED, "load: OOM\n");
        return -1;
    }

    if (fpfs_read(&ent, buf, ent.size) < 0)
    {
        free(buf);
        cprintf(COL_RED, "load: read error\n");
        return -1;
    }

    buf[ent.size] = '\0';
    dbg_printf("LOAD: compiling '%s' (%u bytes)\r\n", path, ent.size);

    compiler_entry(task_current(), buf, (char *)path);
    free(buf);

    cprintf(COL_GREEN, "load: OK '%s'\n", path);
    return 0;
}

/* ---- MOSL-facing game loop primitives ---- */

/* Non-blocking event poll: copies next event into caller's 32-byte buffer.
   Returns event type (0 = EV_NONE = queue empty). */
static i32 ev_poll(void *buf)
{
    task_t *t = task_current();
    event_t ev = event_poll(&t->events);
    if (buf)
    {
        memcpy(buf, &ev, sizeof(event_t));
    }
    return (i32)ev.type;
}

/* Cooperative sleep: yields to other tasks until 'us' microseconds have elapsed. */
static void yield_sleep_us(u64 us)
{
    task_sleep_us((uint64_t)us);
}

static void frame_present(canvas_t *canvas)
{
    canvas_present(canvas);
}

static void frame_wait_until(u64 deadline_us)
{
    task_sleep_until((uint64_t)deadline_us);
}

/* ---- forward declarations for builtin wrappers ---- */
static void wrap_help(void);        static void wrap_clear(void);
static void wrap_echo(const char *); static void wrap_time(void);
static void wrap_uptime(void);      static void wrap_beep(i64, i64);
static void wrap_mem(void);         static void wrap_timers(void);
static void wrap_tasks(void);       static void wrap_spawn(const char *);
static void wrap_paradise(const char *); static void wrap_sym(const char *);
static void wrap_ls(const char *);  static void wrap_cat(const char *);
static void wrap_mkdir(const char *); static void wrap_tag(const char *, const char *);
static void wrap_untag(const char *, const char *);
static void wrap_tags(const char *); static void wrap_find(const char *);
static void wrap_write(const char *, const char *);
static void wrap_cd(const char *);  static void wrap_pwd(void);
static void wrap_rm(const char *);  static void wrap_mv(const char *, const char *);
static void wrap_browse(void);
/* static void wrap_run(const char *); */ static void wrap_usb(void);

/* ---- register all kernel exports from linker section ---- */

static void fool_register_exports(sym_table_t *tbl)
{
    const mosl_export_t *e = __mosl_exports_start;

    while (e < __mosl_exports_end)
    {
        sym_register(tbl, e->name, e->addr, (sym_type_t)e->type, 0);
        if (e->sig)
        {
            sym_set_sig(tbl, e->name, e->sig);
        }
        e++;
    }
}

/* ---- builtin command wrappers (MOSL-callable) ---- */

static void wrap_help(void)
{
    cmd_execute("help");
}

static void wrap_clear(void)
{
    cmd_execute("clear");
}

static void wrap_time(void)
{
    cmd_execute("time");
}

static void wrap_uptime(void)
{
    cmd_execute("uptime");
}

static void wrap_mem(void)
{
    cmd_execute("mem");
}

static void wrap_timers(void)
{
    cmd_execute("timers");
}

static void wrap_tasks(void)
{
    cmd_execute("tasks");
}

static void wrap_pwd(void)
{
    cmd_execute("pwd");
}

static void wrap_usb(void)
{
    cmd_execute("usb");
}

static void wrap_drive(const char *args)
{
    char buf[CMD_MAX_LEN];
    if (args && args[0])
    {
        snprintf(buf, sizeof(buf), "drive %s", args);
    }
    else
    {
        snprintf(buf, sizeof(buf), "drive");
    }
    cmd_execute(buf);
}

static void wrap_ro(void)
{
    cmd_execute("ro");
}

static void wrap_rw(void)
{
    cmd_execute("rw");
}

static void wrap_echo(const char *msg)
{
    char buf[CMD_MAX_LEN];
    snprintf(buf, sizeof(buf), "echo %s", msg ? msg : "");
    cmd_execute(buf);
}

static void wrap_ls(const char *path)
{
    char buf[CMD_MAX_LEN];
    if (path && *path)
    {
        snprintf(buf, sizeof(buf), "ls %s", path);
    }
    else
    {
        snprintf(buf, sizeof(buf), "ls");
    }
    cmd_execute(buf);
}

static void wrap_cat(const char *file)
{
    char buf[CMD_MAX_LEN];
    snprintf(buf, sizeof(buf), "cat %s", file ? file : "");
    cmd_execute(buf);
}

static void wrap_sym(const char *name)
{
    char buf[CMD_MAX_LEN];
    if (name && *name)
    {
        snprintf(buf, sizeof(buf), "sym %s", name);
    }
    else
    {
        snprintf(buf, sizeof(buf), "sym");
    }
    cmd_execute(buf);
}

static void wrap_cd(const char *path)
{
    char buf[CMD_MAX_LEN];
    snprintf(buf, sizeof(buf), "cd %s", path ? path : "");
    cmd_execute(buf);
}

static void wrap_mkdir(const char *name)
{
    char buf[CMD_MAX_LEN];
    snprintf(buf, sizeof(buf), "mkdir %s", name ? name : "");
    cmd_execute(buf);
}

static void wrap_rm(const char *file)
{
    char buf[CMD_MAX_LEN];
    snprintf(buf, sizeof(buf), "rm %s", file ? file : "");
    cmd_execute(buf);
}

static void wrap_find(const char *tag)
{
    char buf[CMD_MAX_LEN];
    snprintf(buf, sizeof(buf), "find %s", tag ? tag : "");
    cmd_execute(buf);
}

static void wrap_tags(const char *file)
{
    char buf[CMD_MAX_LEN];
    if (file && *file)
    {
        snprintf(buf, sizeof(buf), "tags %s", file);
    }
    else
    {
        snprintf(buf, sizeof(buf), "tags");
    }
    cmd_execute(buf);
}

static void wrap_spawn(const char *name)
{
    char buf[CMD_MAX_LEN];
    snprintf(buf, sizeof(buf), "spawn %s", name ? name : "");
    cmd_execute(buf);
}

static void wrap_paradise(const char *name)
{
    char buf[CMD_MAX_LEN];
    snprintf(buf, sizeof(buf), "paradise %s", name ? name : "");
    cmd_execute(buf);
}

static void wrap_beep(i64 freq, i64 ms)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "beep %lld %lld", freq, ms);
    cmd_execute(buf);
}

static void wrap_tag(const char *file, const char *tag)
{
    char buf[CMD_MAX_LEN];
    snprintf(buf, sizeof(buf), "tag %s %s", file ? file : "", tag ? tag : "");
    cmd_execute(buf);
}

static void wrap_untag(const char *file, const char *tag)
{
    char buf[CMD_MAX_LEN];
    snprintf(buf, sizeof(buf), "untag %s %s", file ? file : "", tag ? tag : "");
    cmd_execute(buf);
}

static void wrap_write(const char *file, const char *text)
{
    char buf[CMD_MAX_LEN];
    snprintf(buf, sizeof(buf), "write %s %s", file ? file : "", text ? text : "");
    cmd_execute(buf);
}

static void wrap_mv(const char *src, const char *dst)
{
    char buf[CMD_MAX_LEN];
    snprintf(buf, sizeof(buf), "mv %s %s", src ? src : "", dst ? dst : "");
    cmd_execute(buf);
}

typedef enum {
    FOOL_BROWSER_PENDING_NONE = 0,
    FOOL_BROWSER_PENDING_OPEN_PARADISE,
    FOOL_BROWSER_PENDING_INCLUDE,
    FOOL_BROWSER_PENDING_USE_IN_COMMAND
} fool_browser_pending_action_t;

typedef struct {
    fool_browser_pending_action_t pending_action;
    char                          path[FILE_BROWSER_PATH_MAX];
} fool_browser_action_state_t;

static int _fool_browser_set_pending(fool_browser_action_state_t *state,
                                     fool_browser_pending_action_t action,
                                     const char *path)
{
    if (!state || !path || !path[0])
    {
        return -1;
    }

    state->pending_action = action;
    strncpy(state->path, path, sizeof(state->path) - 1);
    state->path[sizeof(state->path) - 1] = '\0';
    return 0;
}

static void _browse_open_in_paradise(const char *path, u8 is_dir, void *ctx)
{
    fool_browser_action_state_t *state = (fool_browser_action_state_t *)ctx;

    if (is_dir || !path || !path[0])
    {
        return;
    }

    _fool_browser_set_pending(state, FOOL_BROWSER_PENDING_OPEN_PARADISE, path);
}

static void _browse_include_in_fool(const char *path, u8 is_dir, void *ctx)
{
    fool_browser_action_state_t *state = (fool_browser_action_state_t *)ctx;

    if (is_dir || !path || !path[0])
    {
        return;
    }

    _fool_browser_set_pending(state, FOOL_BROWSER_PENDING_INCLUDE, path);
}

static void _browse_use_in_command(const char *path, u8 is_dir, void *ctx)
{
    fool_browser_action_state_t *state = (fool_browser_action_state_t *)ctx;

    if (!path || !path[0])
    {
        return;
    }

    _fool_browser_set_pending(state, FOOL_BROWSER_PENDING_USE_IN_COMMAND, path);
}

/* ---- command compose modal ---- */

#define CMD_COMPOSE_INPUT_COLS  50

typedef struct {
    uint8_t     done;
    uint8_t     accepted;
    window_t   *modal;
    ui_widget_t *cb_parens;
    ui_widget_t *cb_quotes;
    ui_widget_t *cb_semi;
    ui_widget_t *input;
    const char  *path;
} cmd_compose_state_t;

static void _cc_on_run(ui_widget_t *w, void *ctx)
{
    cmd_compose_state_t *s = (cmd_compose_state_t *)ctx;

    (void)w;
    s->accepted = 1;
    s->done = 1;
    if (s->modal)
    {
        win_modal_result(s->modal, 1);
    }
}

static void _cc_on_cancel(ui_widget_t *w, void *ctx)
{
    cmd_compose_state_t *s = (cmd_compose_state_t *)ctx;

    (void)w;
    s->done = 1;
    if (s->modal)
    {
        win_modal_result(s->modal, 0);
    }
}

static void _cc_rebuild_text(cmd_compose_state_t *s)
{
    uint8_t want_p = ui_checkbox_is_checked(s->cb_parens);
    uint8_t want_q = ui_checkbox_is_checked(s->cb_quotes);
    uint8_t want_s = ui_checkbox_is_checked(s->cb_semi);

    const char *text = ui_textinput_get_text(s->input);
    uint16_t text_len = (uint16_t)strlen(text);
    uint16_t ro_start = s->input->textinput.readonly_start;
    uint16_t ro_end   = s->input->textinput.readonly_end;

    char prefix[128];
    char suffix[128];
    memset(prefix, 0, sizeof(prefix));
    memset(suffix, 0, sizeof(suffix));

    if (ro_start > 0)
    {
        memcpy(prefix, text, ro_start);
        prefix[ro_start] = '\0';
    }
    if (ro_end < text_len)
    {
        memcpy(suffix, text + ro_end, text_len - ro_end);
        suffix[text_len - ro_end] = '\0';
    }

    char wrapped[256];
    snprintf(wrapped, sizeof(wrapped), "%s%s%s%s%s%s%s%s",
             prefix,
             want_p ? "(" : "",
             want_q ? "\"" : "",
             s->path,
             want_q ? "\"" : "",
             want_p ? ")" : "",
             want_s ? ";" : "",
             suffix);

    uint16_t new_ro_start = (uint16_t)strlen(prefix);
    uint16_t wrap_core_len = (uint16_t)((want_p ? 1 : 0) + (want_q ? 1 : 0)
                              + strlen(s->path)
                              + (want_q ? 1 : 0) + (want_p ? 1 : 0)
                              + (want_s ? 1 : 0));
    uint16_t new_ro_end = (uint16_t)(new_ro_start + wrap_core_len);

    /* keep the caret where the user left it (set_text jumps it to the end) */
    uint16_t old_cursor = s->input->textinput.cursor;
    uint16_t new_cursor;
    if (old_cursor <= ro_start)
    {
        new_cursor = old_cursor;
    }
    else if (old_cursor >= ro_end)
    {
        new_cursor = (uint16_t)(new_ro_end + (old_cursor - ro_end));
    }
    else
    {
        new_cursor = new_ro_start;
    }

    ui_textinput_set_text(s->input, wrapped);
    ui_textinput_set_readonly_span(s->input, new_ro_start, new_ro_end);

    uint16_t new_len = (uint16_t)strlen(wrapped);
    s->input->textinput.cursor = (new_cursor > new_len) ? new_len : new_cursor;
}

static void _cc_on_parens_toggle(ui_widget_t *w, void *ctx)
{
    cmd_compose_state_t *s = (cmd_compose_state_t *)ctx;

    if (ui_checkbox_is_checked(w) && !ui_checkbox_is_checked(s->cb_quotes))
    {
        s->cb_quotes->checkbox.checked = 1;
    }
    _cc_rebuild_text(s);
}

static void _cc_on_quotes_toggle(ui_widget_t *w, void *ctx)
{
    cmd_compose_state_t *s = (cmd_compose_state_t *)ctx;

    if (!ui_checkbox_is_checked(w) && ui_checkbox_is_checked(s->cb_parens))
    {
        s->cb_parens->checkbox.checked = 0;
    }
    _cc_rebuild_text(s);
}

static void _cc_on_semi_toggle(ui_widget_t *w, void *ctx)
{
    cmd_compose_state_t *s = (cmd_compose_state_t *)ctx;

    (void)w;
    _cc_rebuild_text(s);
}

static int _command_compose_modal(const char *path, char *out, uint32_t out_cap)
{
    cmd_compose_state_t state;
    ui_panel_t panel;
    ui_widget_t label;
    ui_widget_t input;
    ui_widget_t cb_parens;
    ui_widget_t cb_quotes;
    ui_widget_t cb_semi;
    ui_widget_t run_btn;
    ui_widget_t cancel_btn;
    task_t *self = task_current();

    memset(&state, 0, sizeof(state));
    state.cb_parens = &cb_parens;
    state.cb_quotes = &cb_quotes;
    state.cb_semi   = &cb_semi;
    state.input     = &input;
    state.path      = path;

    uint16_t path_len = (uint16_t)strlen(path);

    uint16_t margin = UI_PAD * 2;
    uint16_t gap    = UI_PAD;
    uint16_t btn_h  = (uint16_t)(UI_GLYPH_H + 2 * UI_PAD + 2);
    uint16_t input_h = btn_h;
    uint16_t input_cols = CMD_COMPOSE_INPUT_COLS;
    uint16_t input_w = (uint16_t)(input_cols * UI_GLYPH_W + 2 * UI_PAD);

    ui_checkbox_init(&cb_parens, 0, 0, "Parens",    _cc_on_parens_toggle, &state);
    ui_checkbox_init(&cb_quotes, 0, 0, "Quotes",    _cc_on_quotes_toggle, &state);
    ui_checkbox_init(&cb_semi,   0, 0, "Semicolon", _cc_on_semi_toggle, &state);
    cb_parens.checkbox.checked = 1;
    cb_quotes.checkbox.checked = 1;
    cb_semi.checkbox.checked   = 1;

    uint16_t cb_gap = UI_PAD * 3;
    uint16_t cb_row_w = (uint16_t)(cb_parens.w + cb_gap
                                   + cb_quotes.w + cb_gap
                                   + cb_semi.w);

    uint16_t content_w = input_w;
    if (cb_row_w > content_w)
    {
        content_w = cb_row_w;
    }
    uint16_t modal_w = content_w + 2 * margin;
    uint16_t cb_h = (uint16_t)(UI_GLYPH_H + 2);
    uint16_t client_h = (uint16_t)(margin + UI_GLYPH_H + gap
                                   + input_h + gap
                                   + cb_h + gap
                                   + btn_h + margin);
    uint16_t modal_h = (uint16_t)(client_h + TITLE_BAR_H);

    state.modal = win_create_modal(modal_w, modal_h, "Use in command");
    if (!state.modal || !state.modal->canvas)
    {
        return 0;
    }

    ui_panel_init(&panel, state.modal->canvas, 0xFF2D2D2D);

    int16_t cur_y = (int16_t)margin;
    ui_label_init(&label, (int16_t)margin, cur_y,
                  "Type command around file path:", 0xFFCCCCCC);
    ui_panel_add(&panel, &label);

    cur_y += (int16_t)(UI_GLYPH_H + gap);
    ui_textinput_init(&input, (int16_t)margin, cur_y, input_w, 250);
    {
        char init_text[256];
        snprintf(init_text, sizeof(init_text), "(\"%s\");", path);
        ui_textinput_set_text(&input, init_text);
        input.textinput.cursor = 0;
        input.textinput.scroll = 0;
        uint16_t wrap_len = (uint16_t)(1 + 1 + path_len + 1 + 1 + 1);
        ui_textinput_set_readonly_span(&input, 0, wrap_len);
    }
    ui_panel_add(&panel, &input);

    cur_y += (int16_t)(input_h + gap);
    int16_t cb_x = (int16_t)margin;
    cb_parens.x = cb_x;
    cb_parens.y = cur_y;
    ui_panel_add(&panel, &cb_parens);

    cb_x += (int16_t)(cb_parens.w + cb_gap);
    cb_quotes.x = cb_x;
    cb_quotes.y = cur_y;
    ui_panel_add(&panel, &cb_quotes);

    cb_x += (int16_t)(cb_quotes.w + cb_gap);
    cb_semi.x = cb_x;
    cb_semi.y = cur_y;
    ui_panel_add(&panel, &cb_semi);

    int16_t btn_y = (int16_t)client_h - (int16_t)margin - (int16_t)btn_h;
    uint16_t run_w = (uint16_t)(3 * UI_GLYPH_W + 2 * UI_GLYPH_W + 2);
    uint16_t cancel_w = (uint16_t)(6 * UI_GLYPH_W + 2 * UI_GLYPH_W + 2);

    ui_button_init(&cancel_btn,
                   (int16_t)modal_w - (int16_t)margin - (int16_t)cancel_w,
                   btn_y, cancel_w, btn_h,
                   "Cancel", _cc_on_cancel, &state);
    ui_panel_add(&panel, &cancel_btn);

    ui_button_init(&run_btn,
                   cancel_btn.x - (int16_t)gap * 2 - (int16_t)run_w,
                   btn_y, run_w, btn_h,
                   "Run", _cc_on_run, &state);
    ui_panel_add(&panel, &run_btn);

    panel.focus = &input;
    input.focused = 1;

    ui_panel_draw(&panel);

    while (!state.done)
    {
        event_t ev;

        if (state.modal->modal_done)
        {
            break;
        }

        ev = event_poll(&self->events);
        if (ev.type == EV_NONE)
        {
            task_sleep();
            continue;
        }

        if (ev.type == EV_KEY_PRESS)
        {
            if (ev.key.scancode == SC_ESCAPE)
            {
                state.done = 1;
                win_modal_result(state.modal, 0);
                continue;
            }
            if (ev.key.scancode == SC_ENTER && panel.focus == &input)
            {
                state.accepted = 1;
                state.done = 1;
                win_modal_result(state.modal, 1);
                continue;
            }
        }

        if (ui_panel_handle_event(&panel, &ev))
        {
            if (ev.type == EV_MOUSE_BUTTON
                && (panel.focus == &cb_parens
                    || panel.focus == &cb_quotes
                    || panel.focus == &cb_semi))
            {
                panel.focus->focused = 0;
                panel.focus = &input;
                input.focused = 1;
            }
            ui_panel_draw(&panel);
            continue;
        }
    }

    if (state.accepted)
    {
        const char *text = ui_textinput_get_text(&input);
        strncpy(out, text, out_cap - 1);
        out[out_cap - 1] = '\0';
        return 1;
    }

    return 0;
}

static void wrap_browse(void)
{
    file_browser_action_t actions[3];
    fool_browser_action_state_t action_state;
    file_browser_config_t cfg;
    file_browser_result_t result;

    memset(&action_state, 0, sizeof(action_state));
    memset(actions, 0, sizeof(actions));
    actions[0].label = "Open in Paradise";
    actions[0].action = _browse_open_in_paradise;
    actions[0].ctx = &action_state;
    actions[0].allow_files = 1;

    actions[1].label = "Include in Fool";
    actions[1].action = _browse_include_in_fool;
    actions[1].ctx = &action_state;
    actions[1].allow_files = 1;

    actions[2].label = "Use in command";
    actions[2].action = _browse_use_in_command;
    actions[2].ctx = &action_state;
    actions[2].allow_files = 1;
    actions[2].allow_dirs = 1;

    memset(&cfg, 0, sizeof(cfg));
    cfg.title = "Browse Files";
    cfg.initial_path = "";
    cfg.mode = FILE_BROWSER_MODE_OPEN;
    cfg.context_actions = actions;
    cfg.context_action_count = 3;

    if (ui_file_browser_modal(&cfg, &result) && result.accepted && result.path[0])
    {
        cprintf(COL_CYAN, "browse: %s\n", result.path);
    }

    switch (action_state.pending_action)
    {
    case FOOL_BROWSER_PENDING_OPEN_PARADISE:
        paradise_set_path(action_state.path);
        task_create("Paradise", paradise_entry);
        break;

    case FOOL_BROWSER_PENDING_INCLUDE:
        if (_fool_cc)
        {
            char include_line[CMD_MAX_LEN];
            int n = snprintf(include_line, sizeof(include_line),
                             "#include \"%s\"\n", action_state.path);

            if (n <= 0 || n >= (int)sizeof(include_line))
            {
                cprintf(COL_RED, "browse: include path too long\n");
                break;
            }

            if (fool_queue_repl_line(include_line) < 0)
            {
                cprintf(COL_RED, "browse: Fool REPL already has queued input\n");
                break;
            }
        }
        else
        {
            cprintf(COL_RED, "browse: Fool compiler context unavailable\n");
        }
        break;

    case FOOL_BROWSER_PENDING_USE_IN_COMMAND:
    {
        char cmd_buf[CMD_MAX_LEN];

        if (_command_compose_modal(action_state.path, cmd_buf, sizeof(cmd_buf)))
        {
            if (!_fool_cc)
            {
                cprintf(COL_RED, "browse: Fool compiler context unavailable\n");
                break;
            }

            size_t len = strlen(cmd_buf);
            if (len > 0 && cmd_buf[len - 1] != '\n')
            {
                if (len + 1 < sizeof(cmd_buf))
                {
                    cmd_buf[len] = '\n';
                    cmd_buf[len + 1] = '\0';
                }
            }

            if (fool_queue_repl_line(cmd_buf) < 0)
            {
                cprintf(COL_RED, "browse: Fool REPL already has queued input\n");
            }
        }
        break;
    }

    case FOOL_BROWSER_PENDING_NONE:
    default:
        break;
    }
}

/* run() disabled -- exec_file is reentrant-unsafe, kills Fool's REPL
static void wrap_run(const char *file)
{
    if (!file || !*file)
    {
        cprintf(COL_RED, "run: no filename\n");
        return;
    }
    if (_fool_cc)
    {
        exec_file(_fool_cc, (char *)file);
    }
    else
    {
        char buf[CMD_MAX_LEN];
        snprintf(buf, sizeof(buf), "run %s", file);
        cmd_execute(buf);
    }
}
*/

static char _popup_src[512];
static volatile int _popup_handoff = 0;

static void _popup_task_entry(void)
{
    size_t len = strlen(_popup_src);
    char *src = (char *)malloc(len + 1);
    if (src)
    {
        memcpy(src, _popup_src, len + 1);
    }
    _popup_handoff = 0;

    if (!src)
    {
        return;
    }

    task_detach_console();

    compiler_ctx_t *cc = compiler_ctx_new(src, 0, "<popup>");
    if (cc)
    {
        exec_cmd_line(cc);
        compiler_ctx_del(cc);
    }

    free(src);
}

static i32 wrap_popup(const char *mosl_code)
{
    if (!mosl_code || !mosl_code[0])
    {
        return -1;
    }

    size_t len = strlen(mosl_code);
    if (len >= sizeof(_popup_src) - 1)
    {
        len = sizeof(_popup_src) - 2;
    }
    memcpy(_popup_src, mosl_code, len);
    if (len == 0 || _popup_src[len - 1] != '\n')
    {
        _popup_src[len] = '\n';
        len++;
    }
    _popup_src[len] = '\0';

    _popup_handoff = 1;
    int tid = task_create("PopUp", _popup_task_entry);
    if (tid < 0)
    {
        _popup_handoff = 0;
        return -1;
    }

    while (_popup_handoff && task_is_alive((uint32_t)tid))
    {
        task_yield();
    }
    _popup_handoff = 0;

    return (i32)tid;
}

/* ---- MOSL exports for fool-local static functions ---- */
MOSL_EXPORT_NAMED("serial_puts", fool_serial_puts, "(str s) -> U0");
MOSL_EXPORT_SIG(serial_hex64,       "(u64 v) -> U0");
MOSL_EXPORT_SIG(tprintf,            "(str fmt, ...) -> U0");
MOSL_EXPORT_SIG(sym_list,           "() -> U0");
MOSL_EXPORT_SIG(forget,             "(str name) -> U0");
MOSL_EXPORT_SIG(load,               "(str path) -> i32");
MOSL_EXPORT_SIG(fool_reset,         "() -> U0");
MOSL_EXPORT_SIG(ev_poll,            "(ptr buf) -> i32");
MOSL_EXPORT_SIG(yield_sleep_us,     "(u64 us) -> U0");
MOSL_EXPORT_SIG(frame_present,      "(ptr canvas) -> U0");
MOSL_EXPORT_SIG(frame_wait_until,   "(u64 deadline_us) -> U0");

/* ---- MOSL exports for shell builtin wrappers ---- */
MOSL_EXPORT_NAMED("help",     wrap_help,     "() -> U0");
MOSL_EXPORT_NAMED("clear",    wrap_clear,    "() -> U0");
MOSL_EXPORT_NAMED("echo",     wrap_echo,     "(str msg = \"\") -> U0");
MOSL_EXPORT_NAMED("time",     wrap_time,     "() -> U0");
MOSL_EXPORT_NAMED("uptime",   wrap_uptime,   "() -> U0");
MOSL_EXPORT_NAMED("beep",     wrap_beep,     "(i64 freq, i64 ms) -> U0");
MOSL_EXPORT_NAMED("mem",      wrap_mem,      "() -> U0");
MOSL_EXPORT_NAMED("timers",   wrap_timers,   "() -> U0");
MOSL_EXPORT_NAMED("tasks",    wrap_tasks,    "() -> U0");
MOSL_EXPORT_NAMED("spawn",    wrap_spawn,    "(str name) -> U0");
MOSL_EXPORT_NAMED("paradise", wrap_paradise, "(str name = \"\") -> U0");
MOSL_EXPORT_NAMED("sym",      wrap_sym,      "(str name = \"\") -> U0");
MOSL_EXPORT_NAMED("ls",       wrap_ls,       "(str path = \"\") -> U0");
MOSL_EXPORT_NAMED("cat",      wrap_cat,      "(str file) -> U0");
MOSL_EXPORT_NAMED("mkdir",    wrap_mkdir,    "(str name) -> U0");
MOSL_EXPORT_NAMED("tag",      wrap_tag,      "(str file, str tag) -> U0");
MOSL_EXPORT_NAMED("untag",    wrap_untag,    "(str file, str tag) -> U0");
MOSL_EXPORT_NAMED("tags",     wrap_tags,     "(str file = \"\") -> U0");
MOSL_EXPORT_NAMED("find",     wrap_find,     "(str tag) -> U0");
MOSL_EXPORT_NAMED("write",    wrap_write,    "(str file, str text) -> U0");
MOSL_EXPORT_NAMED("cd",       wrap_cd,       "(str path) -> U0");
MOSL_EXPORT_NAMED("pwd",      wrap_pwd,      "() -> U0");
MOSL_EXPORT_NAMED("rm",       wrap_rm,       "(str file) -> U0");
MOSL_EXPORT_NAMED("mv",       wrap_mv,       "(str src, str dst) -> U0");
MOSL_EXPORT_NAMED("browse",   wrap_browse,   "() -> U0");
MOSL_EXPORT_NAMED("usb",      wrap_usb,      "() -> U0");
MOSL_EXPORT_NAMED("drive",    wrap_drive,    "(str args = \"\") -> U0");
MOSL_EXPORT_NAMED("ro",       wrap_ro,       "() -> U0");
MOSL_EXPORT_NAMED("rw",       wrap_rw,       "() -> U0");
MOSL_EXPORT_NAMED("popup",    wrap_popup,    "(str code) -> i32");

/* ---- PMT callback: blocking keyboard input for the JIT REPL ---- */

#define FOOL_PMT_MAX  CMD_MAX_LEN
#define FOOL_PROMPT   "  ->:"

static char     _pmt_buf[FOOL_PMT_MAX];
static size_t   _pmt_idx = 0;
static int32_t  _pmt_sel_anchor = -1;   /* -1 = no selection active */
static char     _fool_injected_line[FOOL_PMT_MAX];
static u8       _fool_injected_ready = 0;

int fool_queue_repl_line(const char *line)
{
    if (!line || !line[0] || _fool_injected_ready)
    {
        return -1;
    }

    strncpy(_fool_injected_line, line, sizeof(_fool_injected_line) - 1);
    _fool_injected_line[sizeof(_fool_injected_line) - 1] = '\0';
    _fool_injected_ready = 1;
    return 0;
}

/* history ring (shared with the old shell -- same shape) */
#define FOOL_HIST_MAX 5
static char     _hist[FOOL_HIST_MAX][FOOL_PMT_MAX];
static size_t   _hist_count = 0;
static size_t   _hist_write = 0;
static int32_t  _hist_browse = -1;

static void _pmt_prompt(void)
{
    con_puts_color(FOOL_PROMPT, THEME_PROMPT);
    con_set_fg(THEME_INPUT);
}

static void _pmt_redraw(void)
{
    size_t plen = strlen(FOOL_PROMPT);
    size_t len  = strlen(_pmt_buf);

    con_set_cursor(0, con_get_cy());
    con_clear_row_from(0);
    con_set_cursor(0, con_get_cy());
    _pmt_prompt();

    if (_pmt_sel_anchor >= 0 && (size_t)_pmt_sel_anchor != _pmt_idx)
    {
        size_t lo = (_pmt_sel_anchor < (int32_t)_pmt_idx)
                    ? (size_t)_pmt_sel_anchor : _pmt_idx;
        size_t hi = (_pmt_sel_anchor < (int32_t)_pmt_idx)
                    ? _pmt_idx : (size_t)_pmt_sel_anchor;

        /* pre-selection */
        if (lo > 0)
        {
            con_set_fg(THEME_INPUT);
            con_redraw_row_from(plen, _pmt_buf, lo);
        }

        /* selected region -- inverse colors */
        con_set_fg(THEME_BG);
        con_set_bg(THEME_INPUT);
        con_redraw_row_from(plen + lo, _pmt_buf + lo, hi - lo);
        con_set_bg(THEME_BG);

        /* post-selection */
        if (hi < len)
        {
            con_set_fg(THEME_INPUT);
            con_redraw_row_from(plen + hi, _pmt_buf + hi, len - hi);
        }
    }
    else
    {
        con_set_fg(THEME_INPUT);
        con_redraw_row_from(plen, _pmt_buf, len);
    }

    con_set_cursor(plen + _pmt_idx, con_get_cy());
}

static int _pmt_delete_selection(void)
{
    if (_pmt_sel_anchor < 0 || (size_t)_pmt_sel_anchor == _pmt_idx)
    {
        _pmt_sel_anchor = -1;
        return 0;
    }

    size_t lo = (_pmt_sel_anchor < (int32_t)_pmt_idx)
                ? (size_t)_pmt_sel_anchor : _pmt_idx;
    size_t hi = (_pmt_sel_anchor < (int32_t)_pmt_idx)
                ? _pmt_idx : (size_t)_pmt_sel_anchor;

    memmove(&_pmt_buf[lo], &_pmt_buf[hi], strlen(_pmt_buf) - hi + 1);
    _pmt_idx = lo;
    _pmt_sel_anchor = -1;
    return 1;
}

static void _pmt_store_history(void)
{
    if (_pmt_buf[0] == '\0')
    {
        return;
    }
    memcpy(_hist[_hist_write], _pmt_buf, FOOL_PMT_MAX);
    _hist_write = (_hist_write + 1) % FOOL_HIST_MAX;
    if (_hist_count < FOOL_HIST_MAX)
    {
        _hist_count++;
    }
}

static char *fool_pmt(void *userdata)
{
    (void)userdata;

    if (_fool_injected_ready)
    {
        size_t len = strlen(_fool_injected_line);
        char *out = (char *)malloc(len + 1);

        if (!out)
        {
            return (0);
        }

        memcpy(out, _fool_injected_line, len + 1);
        _fool_injected_line[0] = '\0';
        _fool_injected_ready = 0;
        return out;
    }

    keyboard_flush_state();
    _pmt_prompt();

    memset(_pmt_buf, 0, FOOL_PMT_MAX);
    _pmt_idx = 0;
    _hist_browse = -1;

    for (;;)
    {
        event_t ev = event_poll(&task_current()->events);

        if (ev.type == EV_NONE)
        {
            task_sleep();
            continue;
        }

        if (ev.type == EV_MOUSE_SCROLL)
        {
            int8_t delta = ev.mouse_scroll.delta;
            if (delta < 0)
            {
                con_scroll_fwd(3);
            }
            else if (delta > 0)
            {
                con_scroll_back(3);
            }
            continue;
        }

        if (ev.type == EV_MSG)
        {
            if (ev.msg.code == MSG_WM_WINDOW_DESTROYED && ev.msg.arg1 != 0)
            {
                win_destroy_id((uint32_t)ev.msg.arg1);
            }
            continue;
        }

        if (ev.type != EV_KEY_PRESS)
        {
            continue;
        }

        uint8_t sc = ev.key.scancode;
        char    ch = ev.key.ascii;

        switch (sc)
        {

        case SC_ENTER:
        {
            _pmt_sel_anchor = -1;
            con_putchar('\n');
            _pmt_store_history();

            size_t len = strlen(_pmt_buf);
            char *out = (char *)malloc(len + 2);
            if (!out)
            {
                return (0);
            }
            memcpy(out, _pmt_buf, len);
            out[len]     = '\n';
            out[len + 1] = '\0';
            return out;
        }

        case SC_BACKSPACE:
            if (_pmt_delete_selection())
            {
                _pmt_redraw();
            }
            else if (_pmt_idx > 0)
            {
                _pmt_idx--;
                memmove(&_pmt_buf[_pmt_idx],
                        &_pmt_buf[_pmt_idx + 1],
                        strlen(_pmt_buf) - _pmt_idx);
                _pmt_redraw();
            }
            break;

        case SC_DELETE:
            if (_pmt_delete_selection())
            {
                _pmt_redraw();
            }
            else if (_pmt_idx < strlen(_pmt_buf))
            {
                memmove(&_pmt_buf[_pmt_idx],
                        &_pmt_buf[_pmt_idx + 1],
                        strlen(_pmt_buf) - _pmt_idx);
                _pmt_redraw();
            }
            break;

        case SC_UP_ARROW:
            _pmt_sel_anchor = -1;
            if (_hist_count > 0)
            {
                if (_hist_browse == -1)
                {
                    _hist_browse = (int)_hist_write - 1;
                }
                else
                {
                    _hist_browse--;
                }
                if (_hist_browse < 0)
                {
                    _hist_browse = (int)_hist_count - 1;
                }
                memset(_pmt_buf, 0, FOOL_PMT_MAX);
                strcpy(_pmt_buf, _hist[_hist_browse]);
                _pmt_idx = strlen(_pmt_buf);
                _pmt_redraw();
            }
            break;

        case SC_DOWN_ARROW:
            _pmt_sel_anchor = -1;
            if (_hist_count > 0 && _hist_browse != -1)
            {
                _hist_browse++;
                if (_hist_browse >= (int)_hist_count)
                {
                    _hist_browse = 0;
                }
                memset(_pmt_buf, 0, FOOL_PMT_MAX);
                strcpy(_pmt_buf, _hist[_hist_browse]);
                _pmt_idx = strlen(_pmt_buf);
                _pmt_redraw();
            }
            break;

        case SC_LEFT_ARROW:
            if (ev.key.modifiers & MOD_SHIFT)
            {
                if (_pmt_sel_anchor < 0)
                {
                    _pmt_sel_anchor = (int32_t)_pmt_idx;
                }
                if (_pmt_idx > 0)
                {
                    _pmt_idx--;
                    _pmt_redraw();
                }
            }
            else
            {
                if (_pmt_sel_anchor >= 0)
                {
                    size_t lo = (_pmt_sel_anchor < (int32_t)_pmt_idx)
                                ? (size_t)_pmt_sel_anchor : _pmt_idx;
                    _pmt_idx = lo;
                    _pmt_sel_anchor = -1;
                    _pmt_redraw();
                }
                else if (_pmt_idx > 0)
                {
                    _pmt_idx--;
                    con_set_cursor(strlen(FOOL_PROMPT) + _pmt_idx, con_get_cy());
                    compositor_wake();
                }
            }
            break;

        case SC_RIGHT_ARROW:
            if (ev.key.modifiers & MOD_SHIFT)
            {
                if (_pmt_sel_anchor < 0)
                {
                    _pmt_sel_anchor = (int32_t)_pmt_idx;
                }
                if (_pmt_idx < strlen(_pmt_buf))
                {
                    _pmt_idx++;
                    _pmt_redraw();
                }
            }
            else
            {
                if (_pmt_sel_anchor >= 0)
                {
                    size_t hi = (_pmt_sel_anchor > (int32_t)_pmt_idx)
                                ? (size_t)_pmt_sel_anchor : _pmt_idx;
                    _pmt_idx = hi;
                    _pmt_sel_anchor = -1;
                    _pmt_redraw();
                }
                else if (_pmt_idx < strlen(_pmt_buf))
                {
                    _pmt_idx++;
                    con_set_cursor(strlen(FOOL_PROMPT) + _pmt_idx, con_get_cy());
                    compositor_wake();
                }
            }
            break;

        case SC_ESCAPE:
            _pmt_sel_anchor = -1;
            break;

        case SC_HOME:
            _pmt_sel_anchor = -1;
            if (_pmt_idx > 0)
            {
                _pmt_idx = 0;
                _pmt_redraw();
            }
            break;

        case SC_END:
        {
            _pmt_sel_anchor = -1;
            size_t len = strlen(_pmt_buf);
            if (_pmt_idx < len)
            {
                _pmt_idx = len;
                _pmt_redraw();
            }
            break;
        }

        case SC_TAB:
        {
            _pmt_sel_anchor = -1;
            /* extract identifier prefix ending at cursor */
            size_t end = _pmt_idx;
            size_t start = end;
            while (start > 0)
            {
                char c = _pmt_buf[start - 1];
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_')
                {
                    start--;
                }
                else
                {
                    break;
                }
            }
            if (start == end)
            {
                break;
            }

            char prefix[SYM_NAME_MAX];
            size_t plen = end - start;
            if (plen >= SYM_NAME_MAX)
            {
                plen = SYM_NAME_MAX - 1;
            }
            memcpy(prefix, &_pmt_buf[start], plen);
            prefix[plen] = '\0';

            symbol_t *matches[32];
            int nmatches = sym_prefix_match(task_current()->sym, prefix,
                                            matches, 32);
            if (nmatches == 0)
            {
                break;
            }

            if (nmatches == 1)
            {
                /* single match -- complete in-place */
                const char *name = matches[0]->name;
                size_t nlen = strlen(name);
                size_t tail = strlen(_pmt_buf) - end;
                if (nlen + tail + start < FOOL_PMT_MAX)
                {
                    memmove(&_pmt_buf[start + nlen], &_pmt_buf[end], tail + 1);
                    memcpy(&_pmt_buf[start], name, nlen);
                    _pmt_idx = start + nlen;
                    _pmt_redraw();
                }
            }
            else
            {
                /* find longest common prefix among matches */
                size_t common = strlen(matches[0]->name);
                for (int m = 1; m < nmatches; m++)
                {
                    size_t j = 0;
                    while (j < common && matches[m]->name[j] == matches[0]->name[j])
                    {
                        j++;
                    }
                    common = j;
                }

                /* extend to common prefix if longer than typed prefix */
                if (common > plen)
                {
                    size_t tail = strlen(_pmt_buf) - end;
                    if (common + tail + start < FOOL_PMT_MAX)
                    {
                        memmove(&_pmt_buf[start + common], &_pmt_buf[end], tail + 1);
                        memcpy(&_pmt_buf[start], matches[0]->name, common);
                        _pmt_idx = start + common;
                        _pmt_redraw();
                    }
                }
                else
                {
                    /* print match list */
                    con_putchar('\n');
                    for (int m = 0; m < nmatches; m++)
                    {
                        con_puts_color(matches[m]->name, THEME_FG);
                        con_puts("  ");
                    }
                    con_putchar('\n');
                    _pmt_prompt();
                    con_set_fg(THEME_INPUT);
                    con_puts(_pmt_buf);
                    con_set_cursor(strlen(FOOL_PROMPT) + _pmt_idx, con_get_cy());
                }
            }
            break;
        }

        default:
            if (ch != 0 && strlen(_pmt_buf) < FOOL_PMT_MAX - 1)
            {
                _pmt_delete_selection();
                size_t len = strlen(_pmt_buf);
                for (size_t i = len + 1; i > _pmt_idx; i--)
                {
                    _pmt_buf[i] = _pmt_buf[i - 1];
                }
                _pmt_buf[_pmt_idx] = ch;
                _pmt_idx++;
                _pmt_redraw();
            }
            break;
        }
    }
}

/* ---- Fool's main loop ---- */

void fool_entry(void)
{
    dbg_serial("FOOL:ALIVE\r\n");

    /* populate root symbol table -- all children inherit via parent chain */
    sym_table_t *tbl = task_current()->sym;
    fool_register_exports(tbl);
    dbg_serial("SYM:OK count=");
    dbg_hex32(tbl->count);
    dbg_serial("\r\n");

    /* Wire Fool's compiler hash table into the parent chain.
       lang_init() (called from kmain) created the root ht with types + keywords.
       Fool's ht was created by task_create with parent = NULL (boot task has none).
       Chain it: Fool's ht -> root ht.  Then import C symbols ONCE. */
    task_current()->ht->parent = lang_get_root_ht();
    hash_import_sym_table(task_current()->ht, tbl);

    con_puts_color(" Fool ", THEME_ACCENT);
    con_puts_color("ready\n\n", THEME_FG);

    /* set CWD to FPFS root directory */
    {
        const fpfs_super_t *sb = fpfs_get_super();
        if (sb)
        {
            task_current()->cwd_lba  = sb->root_dir_lba;
            task_current()->cwd_secs = sb->root_dir_secs;
            strncpy(task_current()->cwd_path, "/", sizeof(task_current()->cwd_path) - 1);
        }
    }

    load("init/00_sys_init.mosl");
    _init_seq_checkpoint = task_current()->ht->next_seq;

    g_fool_00_init_completed = true;

    /* Fool owns the shell -- set as focused task for input routing */
    event_set_focused(task_current());

    /* spawn Fool's children */
    task_create("Compositor", compositor_entry);
    task_create("TopBar", topbar_entry);
    task_create("WM", wm_entry);

    //bad idea
    //load("t.m");

    /* Create persistent JIT context for the REPL.
       The hash table is already wired: Fool's ht -> root ht,
       and all C symbols are imported. */
    compiler_ctx_t *cc = compiler_ctx_new("", 0, "<fool>");
    if (!cc)
    {
        cprintf(COL_RED, "fool: failed to create compiler context\n");
        return;
    }
    cc->pmt_fn = fool_pmt;
    cc->pmt_userdata = (0);
    _fool_cc = cc;

    dbg_serial("FOOL:REPL\r\n");
    exec_cmd_line(cc);

    _fool_cc = (0);
    compiler_ctx_del(cc);
}
