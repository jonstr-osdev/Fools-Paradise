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
#include "task/task.h"
#include "lang/lang.h"
#include "proc/document.h"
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

#define FOOL_PMT_MAX 256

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
    hash_dump_matching(task_current()->ht, "");
}

/* Remove a named symbol from the current task's table.
 * After forget("x"), the next compilation will treat x as a fresh var. */
static void forget(const char *name)
{
    lang_forget(name);
}

/* Reset Fool's compiler state back to the post-init checkpoint.
 * Removes all user-defined symbols added after 00_sys_init.mosl,
 * re-initializes the compiler context in-place so the REPL continues. */
static void fool_reset(void)
{
    task_t *t = task_current();

    if (!t || t->id != 1)
    {
        cprintf(COL_RED, "reset: only valid in Fool\n");
        return;
    }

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

        /* Free active owned include source and include stack */
        if (cc->own_src && cc->src)
        {
            free(cc->src);
            cc->src = (0);
        }
        include_stk_t *stk = cc->include_stk;
        while (stk)
        {
            include_stk_t *next = stk->next;
            if (stk->own_src && stk->src)
            {
                free(stk->src);
            }
            free(stk);
            stk = next;
        }
        cc->include_stk = (0);
        cc->own_src = false;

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
        cc->in_do_body      = 0;
        cc->brace_depth     = 0;
        cc->no_pmt          = 0;
        cc->pmt_eof         = false;
        cc->last_expr_class = (0);
        cc->cur_deref_size  = 0;
        cc->cur_arr_dim.cnt = 0;
        cc->cur_arr_dim_idx = 0;
        cc->cur_arr_elem_sz = 0;
        cc->doc_buf_len     = 0;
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

/* Read a source file from FPFS relative to the current task's CWD. */
static char *fool_read_file(const char *tag, const char *path, u32 *out_size)
{
    if (!path || !path[0])
    {
        cprintf(COL_RED, "%s: no path\n", tag);
        return (0);
    }

    fpfs_dirent_t ent;
    task_t *me = task_current();
    if (fpfs_resolve_path(path, me->cwd_lba, me->cwd_secs, &ent) < 0)
    {
        cprintf(COL_RED, "%s: '%s' not found\n", tag, path);
        return (0);
    }
    if ((ent.flags & FPFS_FLAG_DIR) || ent.size == 0)
    {
        cprintf(COL_RED, "%s: bad file or size %u\n", tag, ent.size);
        return (0);
    }

    char *buf = malloc(ent.size + 1);
    if (!buf)
    {
        cprintf(COL_RED, "%s: OOM\n", tag);
        return (0);
    }

    if (fpfs_read(&ent, buf, ent.size) < 0)
    {
        free(buf);
        cprintf(COL_RED, "%s: read error\n", tag);
        return (0);
    }

    buf[ent.size] = '\0';
    if (out_size)
    {
        *out_size = ent.size;
    }
    return buf;
}

/* Load and compile a source file from FPFS into the current task's symbol table.
   Returns 0 on success, -1 on error. Compiled symbols persist for future use. */
static int load(const char *path)
{
    u32 sz = 0;
    char *buf = fool_read_file("load", path, &sz);
    if (!buf)
    {
        return -1;
    }

    dbg_printf("LOAD: compiling '%s' (%u bytes)\r\n", path, sz);

    i32 rc = compiler_entry(task_current(), buf, (char *)path);
    free(buf);

    if (rc < 0)
    {
        cprintf(COL_RED, "load: FAILED '%s'\n", path);
        return -1;
    }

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

/* ---- forward declaration for browser builtin ---- */
static void wrap_browse(void);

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

    state.modal = win_create_modal(modal_w, client_h, "Use in command");
    if (!state.modal || !state.modal->canvas)
    {
        if (state.modal)
        {
            win_modal_result(state.modal, 0);
        }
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

    int16_t btn_y = (int16_t)state.modal->canvas->h - (int16_t)margin - (int16_t)btn_h;
    uint16_t run_w = (uint16_t)(3 * UI_GLYPH_W + 2 * UI_GLYPH_W + 2);
    uint16_t cancel_w = (uint16_t)(6 * UI_GLYPH_W + 2 * UI_GLYPH_W + 2);

    ui_button_init(&cancel_btn,
                   (int16_t)state.modal->canvas->w - (int16_t)margin - (int16_t)cancel_w,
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
        task_create_with_path("Paradise", paradise_entry, action_state.path);
        break;

    case FOOL_BROWSER_PENDING_INCLUDE:
        if (_fool_cc)
        {
            char include_line[FOOL_PMT_MAX];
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
        char cmd_buf[FOOL_PMT_MAX];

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

typedef struct {
    const char   *src;
    u32           src_len;
    const char   *path;
    const char   *args;
    volatile int  copied;
} fool_run_handoff_t;

static fool_run_handoff_t *volatile _run_handoff = (0);

static char *_dup_str(const char *s, size_t len)
{
    char *copy = (char *)malloc(len + 1);
    if (copy)
    {
        memcpy(copy, s, len);
        copy[len] = '\0';
    }
    return copy;
}

static void _run_task_entry(void)
{
    fool_run_handoff_t *h = _run_handoff;
    /* Copy handoff strings into THIS child's own heap before releasing Fool. */
    char *src  = (h && h->src) ? _dup_str(h->src, h->src_len) : (0);
    char *path = (h && h->path) ? _dup_str(h->path, strlen(h->path)) : (0);
    char *args = (h && h->args && h->args[0]) ? _dup_str(h->args, strlen(h->args)) : (0);
    _run_handoff = (0);
    if (h)
    {
        h->copied = 1;
    }

    if (src && path)
    {
        task_t *me = task_current();
        if (args && args[0])
        {
            task_set_cmdline(me, args);
        }
        dbg_printf("RUN: compiling '%s'\r\n", path);
        compiler_entry(me, src, path);
        me->argc = 0;
        me->cmdline[0] = '\0';
        dbg_serial("RUN: done\r\n");
    }

    if (src)  { free(src);  }
    if (path) { free(path); }
    if (args) { free(args); }
}

static void fool_run(const char *file, const char *args)
{
    if (!file || !file[0])
    {
        con_puts("Usage: run(\"file\") or run(\"file\", \"args\");\n");
        return;
    }

    u32 sz = 0;
    char *src = fool_read_file("run", file, &sz);
    if (!src)
    {
        return;
    }

    while (_run_handoff)
    {
        task_yield();
    }

    const char *base = file;
    for (const char *p = file; *p; p++)
    {
        if (*p == '/' && p[1])
        {
            base = p + 1;
        }
    }

    fool_run_handoff_t h = { src, sz, file, args, 0 };
    _run_handoff = &h;

    int tid = task_create(base, _run_task_entry);
    if (tid < 0)
    {
        _run_handoff = (0);
        free(src);
        cprintf(COL_RED, "run: failed to spawn '%s'\n", file);
        return;
    }

    while (!h.copied && task_is_alive((u32)tid))
    {
        task_yield();
    }
    if (_run_handoff == &h)
    {
        _run_handoff = (0);
    }
    /* Free Fool's own buffer on Fool's own heap (child owns its private copy). */
    free(src);

    if (!h.copied)
    {
        return;
    }

    /* Wait while child runs on console; yield prompt if it opens a GUI window. */
    while (task_is_alive((u32)tid))
    {
        if (g_jit_break)
        {
            g_jit_break = 0;
            task_kill((u32)tid);
            printf("\n*** run('%s') aborted (Ctrl+Shift+C) ***\n", file);
            break;
        }
        window_t *fw = wm_get_focused();
        if (fw && fw->owner_task_id == (u32)tid)
        {
            break;
        }
        task_yield();
    }
}

typedef struct {
    const char  *src;
    size_t       len;
    volatile int copied;
} popup_handoff_t;

static popup_handoff_t *volatile _popup_handoff = (0);

static void _popup_task_entry(void)
{
    popup_handoff_t *h = _popup_handoff;
    char *src = (h && h->src) ? _dup_str(h->src, h->len) : (0);
    _popup_handoff = (0);
    if (h)
    {
        h->copied = 1;
    }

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

    char local_src[512];
    size_t len = strlen(mosl_code);
    if (len >= sizeof(local_src) - 1)
    {
        len = sizeof(local_src) - 2;
    }
    memcpy(local_src, mosl_code, len);
    if (len == 0 || local_src[len - 1] != '\n')
    {
        local_src[len++] = '\n';
    }
    local_src[len] = '\0';

    popup_handoff_t h = { local_src, len, 0 };
    for (;;)
    {
        uint64_t fl = cpu_save_cli();
        if (!_popup_handoff)
        {
            _popup_handoff = &h;
            cpu_restore_flags(fl);
            break;
        }
        cpu_restore_flags(fl);
        task_yield();
    }

    int tid = task_create("PopUp", _popup_task_entry);
    if (tid < 0)
    {
        uint64_t fl = cpu_save_cli();
        if (_popup_handoff == &h)
        {
            _popup_handoff = (0);
        }
        cpu_restore_flags(fl);
        return -1;
    }

    while (!h.copied && task_is_alive((uint32_t)tid))
    {
        task_yield();
    }
    {
        uint64_t fl = cpu_save_cli();
        if (_popup_handoff == &h)
        {
            _popup_handoff = (0);
        }
        cpu_restore_flags(fl);
    }

    return (i32)tid;
}

/* ---- MOSL exports for fool-local static functions ---- */
MOSL_EXPORT_NAMED("serial_puts", fool_serial_puts, "(str s) -> U0");
MOSL_EXPORT_SIG(serial_hex64,       "(u64 v) -> U0");
MOSL_EXPORT_SIG(tprintf,            "(str fmt, ...) -> U0");
MOSL_EXPORT_SIG(sym_list,           "() -> U0");
MOSL_EXPORT_SIG(forget,             "(str name) -> U0");
MOSL_EXPORT_SIG(load,               "(str path) -> i32");
MOSL_EXPORT_NAMED("run", fool_run,  "(str file, str args = \"\") -> U0");
MOSL_EXPORT_SIG(fool_reset,         "() -> U0");
MOSL_EXPORT_SIG(ev_poll,            "(ptr buf) -> i32");
MOSL_EXPORT_SIG(yield_sleep_us,     "(u64 us) -> U0");
MOSL_EXPORT_SIG(frame_present,      "(ptr canvas) -> U0");
MOSL_EXPORT_SIG(frame_wait_until,   "(u64 deadline_us) -> U0");
MOSL_EXPORT_NAMED("browse", wrap_browse, "() -> U0");
MOSL_EXPORT_NAMED("popup",  wrap_popup,  "(str code) -> i32");

/* ---- PMT callback: blocking keyboard input for the JIT REPL ---- */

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

/* history ring (Ctrl+Up / Ctrl+Down) */
#define FOOL_HIST_MAX      672 /* at least scrollback plus visible rows */
#define FOOL_BLK_MAX_LINES 256
static doc_source_t _entries[FOOL_HIST_MAX];
static uint32_t _pmt_store_history(const char *text);
static bool _editing_note;
static uint32_t _hist_serial;
static char _draft[FOOL_PMT_MAX];
static size_t _draft_cursor;
static size_t _pmt_view_start(size_t plen);
static void _pmt_redraw(void);
void fool_diag_bind(compiler_ctx_t *cc)
{
    if (cc && cc == _fool_cc && cc->filename && !strcmp(cc->filename, "<fool>") && _hist_serial)
        con_bind_source(con_get_cy(), doc_position(_hist_serial, cc->line_num > 0 ? cc->line_num-1 : 0, 0, true));
}

static size_t   _hist_count = 0;
static size_t   _hist_write = 0;
static int32_t  _hist_browse = -1;
static char     _blk_lines[FOOL_BLK_MAX_LINES][FOOL_PMT_MAX];

typedef struct {
    int  depth;       /* net '{' - '}' count outside strings/comments */
    bool saw_open;    /* saw at least one '{' */
    int  close_line;  /* line of '}' that returned depth to 0 (-1 if none) */
    int  close_col;   /* column of that closing '}' */
    int  inner_line, inner_col; /* first depth-2 close */
} blk_scan_t;

static void _blk_scan(const char lines[][FOOL_PMT_MAX], int nlines, blk_scan_t *out)
{
    out->depth      = 0;
    out->saw_open   = false;
    out->close_line = -1;
    out->close_col  = -1;
    out->inner_line = -1;
    out->inner_col  = -1;

    bool in_bcmt = false;
    for (int li = 0; li < nlines; li++)
    {
        const char *s = lines[li];
        bool in_str = false;
        bool in_chr = false;
        bool esc    = false;

        for (int ci = 0; s[ci] != '\0'; ci++)
        {
            char c = s[ci];
            if (in_bcmt)
            {
                if (c == '*' && s[ci + 1] == '/')
                {
                    in_bcmt = false;
                    ci++;
                }
                continue;
            }
            if (in_str)
            {
                if (esc)
                {
                    esc = false;
                }
                else if (c == '\\')
                {
                    esc = true;
                }
                else if (c == '"')
                {
                    in_str = false;
                }
                continue;
            }
            if (in_chr)
            {
                if (esc)
                {
                    esc = false;
                }
                else if (c == '\\')
                {
                    esc = true;
                }
                else if (c == '\'')
                {
                    in_chr = false;
                }
                continue;
            }

            if (c == '/' && s[ci + 1] == '/')
            {
                break;
            }
            if (c == '/' && s[ci + 1] == '*')
            {
                in_bcmt = true;
                ci++;
                continue;
            }
            if (c == '"')
            {
                in_str = true;
                continue;
            }
            if (c == '\'')
            {
                in_chr = true;
                continue;
            }
            if (c == '{')
            {
                out->depth++;
                out->saw_open   = true;
                out->close_line = -1;
                out->close_col  = -1;
            }
            else if (c == '}' && out->depth > 0)
            {
                if (out->depth == 2 && out->inner_line < 0)
                {
                    out->inner_line = li;
                    out->inner_col = ci;
                }
                out->depth--;
                if (out->depth == 0)
                {
                    out->close_line = li;
                    out->close_col  = ci;
                }
            }
        }
    }
}

static void _pmt_prompt(void)
{
    con_puts_color(FOOL_PROMPT, THEME_PROMPT);
    con_set_fg(THEME_INPUT);
}

static void _pmt_set_cursor_clamped(uint32_t col, uint32_t row)
{
    uint32_t cols = con_get_cols();
    uint32_t rows = con_get_rows();
    if (cols > 0 && col >= cols)
    {
        col = cols - 1;
    }
    if (rows > 0 && row >= rows)
    {
        row = rows - 1;
    }
    con_set_cursor(col, row);
}

static void _pmt_next_event(event_t *out, bool pass_scroll)
{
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
            if (pass_scroll)
            {
                *out = ev;
                return;
            }
            if (ev.mouse_scroll.delta < 0)
            {
                con_scroll_fwd(3);
            }
            else if (ev.mouse_scroll.delta > 0)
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
        if (ev.type == EV_KEY_PRESS)
        {
            *out = ev;
            return;
        }
    }
}

static void _pmt_next_key(event_t *out)
{
    _pmt_next_event(out, false);
}

static bool _is_ctrl_c(uint8_t sc, char ch, uint8_t mods)
{
    return (mods & MOD_CTRL) && !(mods & MOD_SHIFT) &&
           (sc == SC_C || ch == 'c' || ch == 'C');
}

static char *_pmt_cancel_line(uint32_t row)
{
    if (_fool_cc)
    {
        _fool_cc->pmt_cancelled = true;
    }
    _pmt_set_cursor_clamped(0, row);
    con_putchar('\n');
    con_puts("^C\n");
    char *empty = (char *)malloc(2);
    if (!empty)
    {
        return (0);
    }
    empty[0] = '\n';
    empty[1] = '\0';
    return empty;
}

static size_t _block_prefix(int line)
{
    return line == 0 && !_editing_note ? strlen(FOOL_PROMPT) : 0;
}

static void _blk_draw_line(int top_row, int view_top, int line_idx)
{
    int r = top_row + (line_idx - view_top);
    if (r < 0 || r >= (int)con_get_rows())
    {
        return;
    }
    con_set_fg(THEME_INPUT);
    con_set_bg(THEME_BG);
    con_clear_row((uint32_t)r);
    size_t plen = _block_prefix(line_idx);
    if (plen)
    {
        con_set_fg(THEME_PROMPT);
        con_draw_row_at((uint32_t)r, 0, FOOL_PROMPT, (uint32_t)plen);
        con_set_fg(THEME_INPUT);
    }
    con_draw_row_at((uint32_t)r, (uint32_t)plen, _blk_lines[line_idx],
                    (uint32_t)strlen(_blk_lines[line_idx]));
}

static void _blk_place_cursor(int top_row, int view_top, int cur_line, size_t cur_col)
{
    int row = top_row + cur_line - view_top;
    if (cur_line < view_top || row >= (int)con_get_rows())
    {
        /* Hide the caret while inspecting a different page. */
        con_hide_cursor();
        compositor_wake();
        return;
    }
    size_t plen = _block_prefix(cur_line);
    size_t cols = con_get_cols();
    size_t width = cols > plen ? cols - plen : 1;
    size_t left = cur_col >= width ? cur_col - width + 1 : 0;
    if (strlen(_blk_lines[cur_line]) >= width)
    {
        _blk_draw_line(top_row, view_top, cur_line);
        size_t visible = strlen(_blk_lines[cur_line]) - left;
        con_draw_row_at((uint32_t)row, (uint32_t)plen, _blk_lines[cur_line] + left,
                        (uint32_t)visible);
        if (visible < width)
        {
            con_draw_row_at((uint32_t)row, (uint32_t)(plen + visible), " ", 1);
        }
    }
    _pmt_set_cursor_clamped((uint32_t)(plen + cur_col - left), (uint32_t)row);
    compositor_wake();
}

static bool _blk_ensure_visible(int *top_row, int *view_top, int nlines, int cur_line)
{
    int rows = (int)con_get_rows();
    bool changed = false;

    while (*top_row > 0 && *top_row + (nlines - *view_top) > rows)
    {
        con_set_cursor(0, (uint32_t)(rows - 1));
        con_putchar('\n');
        (*top_row)--;
        changed = true;
    }

    int vis_cap = rows - *top_row;
    if (vis_cap < 1)
    {
        vis_cap = 1;
    }
    if (cur_line < *view_top)
    {
        *view_top = cur_line;
        changed = true;
    }
    else if (cur_line >= *view_top + vis_cap)
    {
        *view_top = cur_line - vis_cap + 1;
        changed = true;
    }
    int max_vt = (nlines > vis_cap) ? (nlines - vis_cap) : 0;
    if (*view_top > max_vt)
    {
        *view_top = max_vt;
        changed = true;
    }
    return changed;
}

static void _blk_redraw(int top_row, int view_top, int nlines, int prev_nlines,
                        int cur_line, size_t cur_col)
{
    int rows = (int)con_get_rows();
    int vis_end = view_top + (rows - top_row);
    int limit = (nlines < vis_end) ? nlines : vis_end;

    for (int i = view_top; i < limit; i++)
    {
        _blk_draw_line(top_row, view_top, i);
    }

    int clear_end = (prev_nlines < vis_end) ? prev_nlines : vis_end;
    for (int i = nlines; i < clear_end; i++)
    {
        int r = top_row + (i - view_top);
        if (r >= 0 && r < rows)
        {
            con_set_fg(THEME_INPUT);
            con_set_bg(THEME_BG);
            con_clear_row((uint32_t)r);
        }
    }

    _blk_place_cursor(top_row, view_top, cur_line, cur_col);
}

static uint32_t _blk_last_visible_row(int top_row, int view_top, int nlines)
{
    int rows = (int)con_get_rows();
    int vis = nlines - view_top;
    if (vis < 1)
    {
        vis = 1;
    }
    int last_row = top_row + vis - 1;
    if (last_row < 0)
    {
        last_row = 0;
    }
    if (last_row >= rows)
    {
        last_row = rows - 1;
    }
    return (uint32_t)last_row;
}

static bool _blk_join_lines(int dst, int *nlines)
{
    size_t a = strlen(_blk_lines[dst]);
    size_t b = strlen(_blk_lines[dst + 1]);
    if (a + b >= FOOL_PMT_MAX)
    {
        return false;
    }
    memcpy(&_blk_lines[dst][a], _blk_lines[dst + 1], b + 1);
    for (int i = dst + 1; i + 1 < *nlines; i++)
    {
        memcpy(_blk_lines[i], _blk_lines[i + 1], FOOL_PMT_MAX);
    }
    (*nlines)--;
    return true;
}

static const char *_blk_newline(const char *s)
{
    while (*s && *s != '\n') { s++; }
    return *s ? s : (0);
}

/* History is chronological even across ring wrap. Moving past the newest
 * entry returns to the unsent draft, never another executable command. */
static void _history_step(int older)
{
    if (_hist_browse < 0)
    {
        if (!older || !_hist_count) { return; }
        strcpy(_draft, _pmt_buf);
        _draft_cursor = _pmt_idx;
        _hist_browse = (_hist_write + FOOL_HIST_MAX - 1) % FOOL_HIST_MAX;
        return;
    }
    int oldest = (_hist_write + FOOL_HIST_MAX - _hist_count) % FOOL_HIST_MAX;
    if (older)
    {
        if (_hist_browse != oldest) { _hist_browse = (_hist_browse + FOOL_HIST_MAX - 1) % FOOL_HIST_MAX; }
    }
    else
    {
        _hist_browse = (_hist_browse + 1) % FOOL_HIST_MAX;
        if ((size_t)_hist_browse == _hist_write) { _hist_browse = -1; }
    }
}

static u32 _history_lines(const char *s)
{
    u32 count = 1;
    for (; *s; ++s) if (*s=='\n' && s[1]) ++count;
    return count;
}

static char *_fool_block_edit(int top_row, const char *first_line, size_t split_idx,
                              int source_line, const event_t *initial)
{
    int nlines      = 2;
    int prev_nlines = 1;
    int view_top    = 0;
    bool limit_shown = false;
    size_t goal_col = 0;
    int cur_line    = 1;
    size_t cur_col  = 0;

    static char block_draft[FOOL_BLK_MAX_LINES][FOOL_PMT_MAX];
    int draft_lines = 0, draft_line = 0;
    size_t draft_col = 0;
    int anchor = -1;
    bool draft_note = _editing_note;
    bool wrapper_typed = false, draft_wrapper = false;
    bool dirty = false;
    bool recalled = source_line >= 0 || _blk_newline(first_line) != (0);

load_entry:
    anchor = -1;
    dirty = false;
    if (recalled)
    {
        nlines = 0;
        while (*first_line && nlines < FOOL_BLK_MAX_LINES)
        {
            const char *end = _blk_newline(first_line);
            size_t len = end ? (size_t)(end - first_line) : strlen(first_line);
            memcpy(_blk_lines[nlines], first_line, len);
            _blk_lines[nlines++][len] = 0;
            if (!end) { break; }
            first_line = end + 1;
        }
        if (!nlines) { _blk_lines[nlines++][0] = 0; }
        cur_line = (source_line >= 0 && source_line < nlines) ? source_line : nlines - 1;
        cur_col = strlen(_blk_lines[cur_line]);
        if (source_line >= 0 && split_idx < cur_col) { cur_col = split_idx; }
        source_line = -1;
        goal_col = cur_col;
    }
    else
    {
        size_t flen = strlen(first_line);
        if (split_idx > flen) { split_idx = flen; }
        memcpy(_blk_lines[0], first_line, split_idx);
        _blk_lines[0][split_idx] = '\0';
        memcpy(_blk_lines[1], first_line + split_idx, flen - split_idx + 1);
    }
redraw_entry:
    _blk_ensure_visible(&top_row, &view_top, nlines, cur_line);
    _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
    prev_nlines = nlines;

    for (;;)
    {
        event_t ev;
        if (initial) { ev = *initial; initial = (0); }
        else { _pmt_next_event(&ev, true); }

        if (ev.type == EV_MOUSE_SCROLL)
        {
            int rows = (int)con_get_rows();
            int vis_cap = rows - top_row;
            if (vis_cap < 1)
            {
                vis_cap = 1;
            }
            int max_vt = (nlines > vis_cap) ? (nlines - vis_cap) : 0;

            if (ev.mouse_scroll.delta > 0)
            {
                int step = (int)ev.mouse_scroll.delta * 3;
                if (con_get_sb_offset() > 0)
                {
                    con_scroll_back((uint32_t)step);
                }
                else if (view_top > 0)
                {
                    view_top = (view_top > step) ? (view_top - step) : 0;
                    _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
                }
                else
                {
                    con_scroll_back((uint32_t)step);
                }
            }
            else if (ev.mouse_scroll.delta < 0)
            {
                int step = (int)(-ev.mouse_scroll.delta) * 3;
                if (con_get_sb_offset() > 0)
                {
                    con_scroll_fwd((uint32_t)step);
                }
                else if (view_top < max_vt)
                {
                    view_top += step;
                    if (view_top > max_vt)
                    {
                        view_top = max_vt;
                    }
                    _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
                }
            }
            continue;
        }

        con_scroll_fwd(0xFFFFFFFFu);

        uint8_t sc   = ev.key.scancode;
        char    ch   = ev.key.ascii;
        uint8_t mods = ev.key.modifiers;

        if (_blk_ensure_visible(&top_row, &view_top, nlines, cur_line) || limit_shown)
        {
            _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
            limit_shown = false;
        }
        /* Stay in the same editor when crossing a multiline history entry.
         * An ordinary arrow still moves within the current document. */
        if ((mods & MOD_CTRL) && (sc == SC_UP_ARROW || sc == SC_DOWN_ARROW))
        {
            if (_hist_browse < 0 && (!_hist_count || sc == SC_DOWN_ARROW))
            {
                continue;
            }
            int prev_browse = _hist_browse;
            _history_step(sc == SC_UP_ARROW);
            if (_hist_browse == prev_browse)
            {
                continue;
            }
            if (prev_browse < 0 || (dirty && !draft_lines))
            {
                memcpy(block_draft, _blk_lines, nlines * sizeof(_blk_lines[0]));
                draft_lines = nlines;
                draft_line = cur_line;
                draft_col = cur_col;
                draft_wrapper = wrapper_typed;
                draft_note = _editing_note;
            }
            recalled = true;
            if (_hist_browse >= 0)
            {
                const char *text = _entries[_hist_browse].text;
                bool is_note = _entries[_hist_browse].kind == DOC_TEXT;
                if (!draft_lines && !is_note && !_blk_newline(text) && strlen(text) < FOOL_PMT_MAX)
                {
                    for (int i = top_row; i < (int)con_get_rows() && i < top_row + nlines; ++i)
                    {
                        con_clear_row(i);
                    }
                    con_set_cursor(0, top_row);
                    strcpy(_pmt_buf, text);
                    _pmt_idx = strlen(_pmt_buf);
                    _editing_note = false;
                    _pmt_redraw();
                    return (0);
                }
                _editing_note = is_note;
                wrapper_typed = false;
                first_line = text;
                view_top = 0;
                goto load_entry;
            }
            sc = SC_ESCAPE;
        }
        if (sc == SC_ESCAPE && recalled)
        {
            _hist_browse = -1;
            if (draft_lines)
            {
                memcpy(_blk_lines, block_draft, draft_lines * sizeof(_blk_lines[0]));
                nlines = draft_lines;
                cur_line = draft_line;
                cur_col = goal_col = draft_col;
                draft_lines = view_top = 0;
                _editing_note = draft_note;
                wrapper_typed = draft_wrapper;
                anchor = -1;
                dirty = true;
                recalled = draft_note;
                goto redraw_entry;
            }
            for (int i = top_row; i < (int)con_get_rows() && i < top_row + nlines; ++i)
            {
                con_clear_row(i);
            }
            con_set_cursor(0, top_row);
            strcpy(_pmt_buf, _draft);
            _pmt_idx = _draft_cursor;
            _editing_note = false;
            _pmt_redraw();
            return (0);
        }
        if (sc == SC_ESCAPE || _is_ctrl_c(sc, ch, mods))
        {
            return _pmt_cancel_line(_blk_last_visible_row(top_row, view_top, nlines));
        }

        /* A selection is an explicit execution range. Never reconstruct it
         * from screen cells or include adjacent prose in the compiler input. */
        bool extend = (mods & MOD_SHIFT) && (sc == SC_LEFT_ARROW || sc == SC_RIGHT_ARROW ||
            sc == SC_UP_ARROW || sc == SC_DOWN_ARROW || sc == SC_HOME || sc == SC_END);
        int cursor = cur_line * FOOL_PMT_MAX + (int)cur_col;
        if (extend && anchor < 0) anchor = cursor;
        if (!extend && anchor >= 0)
        {
            int lo = cursor < anchor ? cursor : anchor;
            int hi = cursor > anchor ? cursor : anchor;
            int first = lo / FOOL_PMT_MAX, last = hi / FOOL_PMT_MAX;
            if (sc == SC_ENTER && (mods & MOD_CTRL) && !(mods & MOD_SHIFT) && cursor != anchor)
            {
                /* Preserve the complete draft before narrowing to the range.
                 * Keep it inert even if the selected snippet fails to compile. */
                char *original = malloc((size_t)nlines * FOOL_PMT_MAX + 1);
                if (!original) continue;
                char *pos = original;
                for (int i=0; i<nlines; ++i)
                {
                    size_t n = strlen(_blk_lines[i]);
                    memcpy(pos, _blk_lines[i], n);
                    pos += n;
                    *pos++ = '\n';
                }
                *pos = 0;
                bool was_note = _editing_note;
                _editing_note = true;
                u32 saved = _pmt_store_history(original);
                free(original);
                _editing_note = was_note;
                if (!saved) continue;
                _blk_lines[last][hi % FOOL_PMT_MAX] = 0;
                int start = lo % FOOL_PMT_MAX;
                memmove(_blk_lines[first], _blk_lines[first]+start, strlen(_blk_lines[first]+start)+1);
                nlines = last-first+1;
                memmove(_blk_lines, _blk_lines+first, nlines*sizeof(_blk_lines[0]));
                view_top = cur_line = 0;
                cur_col = 0;
                _editing_note = false;
            }
            else if (cursor != anchor && (sc == SC_DELETE || sc == SC_BACKSPACE ||
                     sc == SC_ENTER || sc == SC_TAB || (ch >= ' ' && !(mods & (MOD_CTRL | MOD_ALT)))))
            {
                int start = lo % FOOL_PMT_MAX;
                char *suffix = _blk_lines[last] + hi % FOOL_PMT_MAX;
                size_t tail = strlen(suffix);
                size_t add = sc == SC_TAB ? 4 : (ch >= ' ' ? 1 : 0);
                if (start + tail + add >= FOOL_PMT_MAX) { limit_shown = true; continue; }
                memmove(_blk_lines[first]+start, suffix, tail+1);
                if (last>first)
                    memmove(_blk_lines+first+1, _blk_lines+last+1,
                            (nlines-last-1)*sizeof(_blk_lines[0]));
                nlines -= last-first;
                cur_line = first;
                goal_col = cur_col = start;
                anchor = -1;
                dirty = true;
                _blk_ensure_visible(&top_row, &view_top, nlines, cur_line);
                _blk_redraw(top_row,view_top,nlines,prev_nlines,cur_line,cur_col);
                prev_nlines = nlines;
                if (sc == SC_DELETE || sc == SC_BACKSPACE) continue;
                if (sc == SC_ENTER) mods |= MOD_SHIFT;
            }
            anchor = -1;
            _blk_redraw(top_row,view_top,nlines,prev_nlines,cur_line,cur_col);
        }
        if (ch == '}' && !(mods & (MOD_CTRL | MOD_ALT))) { wrapper_typed = true; }
        bool keep_note = sc == SC_F2;
        if (keep_note) { sc = SC_ENTER; }
        switch (sc)
        {
        case SC_ENTER:
        {
            blk_scan_t scan;
            _blk_scan(_blk_lines, nlines, &scan);

            bool single = nlines == 1 && !scan.saw_open;
            bool at_end = cur_line == nlines - 1 && cur_col == strlen(_blk_lines[cur_line]);
            bool complete = scan.depth == 0 && (!scan.saw_open ||
                (scan.close_line >= 0 && (cur_line > scan.close_line ||
                 (cur_line == scan.close_line && (int)cur_col > scan.close_col))));
            const char *first = _blk_lines[0];
            while (*first == ' ' || *first == '\t') { first++; }
            bool wrapped = *first == '{' && scan.close_line == nlines - 1;
            bool explicit_run = (mods & MOD_CTRL) && !scan.depth && (!_editing_note || wrapped);
            if (!keep_note && (mods & MOD_CTRL) && !(mods & MOD_SHIFT) && !explicit_run) continue;
            if (keep_note || (!(mods & MOD_SHIFT) && (explicit_run ||
                ((!_editing_note || (wrapper_typed && wrapped)) && complete && (single || at_end)))))
            {
                size_t total = 0;
                for (int i = 0; i < nlines; i++)
                {
                    total += strlen(_blk_lines[i]) + 1;
                }
                char *out = (char *)malloc(total + 1);
                if (!out)
                {
                    return (0);
                }
                size_t pos = 0;
                for (int i = 0; i < nlines; i++)
                {
                    size_t l = strlen(_blk_lines[i]);
                    memcpy(out + pos, _blk_lines[i], l);
                    pos += l;
                    out[pos++] = '\n';
                }
                out[pos] = '\0';
                if (_editing_note != keep_note)
                {
                    _editing_note = keep_note;
                    _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
                }
                uint32_t id = _pmt_store_history(single ? _blk_lines[0] : out);
                for (int j = view_top; j < nlines && top_row + j - view_top < (int)con_get_rows(); j++)
                {
                    size_t left = 0;
                    if (j == cur_line)
                    {
                        size_t cols = con_get_cols(), plen = _block_prefix(j);
                        size_t width = cols > plen ? cols - plen : 1;
                        left = cur_col >= width ? cur_col - width + 1 : 0;
                    }
                    con_bind_source(top_row + j - view_top, doc_position(id, j, left, false));
                }
                _pmt_set_cursor_clamped(0, _blk_last_visible_row(top_row, view_top, nlines));
                con_putchar('\n');
                if (keep_note) { out[0] = '\n'; out[1] = 0; dbg_printf("FOOL:NOTE\r\n"); }
                return out;
            }

            if (nlines < FOOL_BLK_MAX_LINES)
            {
                for (int i = nlines; i > cur_line + 1; i--)
                {
                    memcpy(_blk_lines[i], _blk_lines[i - 1], FOOL_PMT_MAX);
                }
                size_t tail = strlen(_blk_lines[cur_line]) - cur_col;
                memcpy(_blk_lines[cur_line + 1], &_blk_lines[cur_line][cur_col], tail + 1);
                _blk_lines[cur_line][cur_col] = '\0';
                nlines++;
                cur_line++;
                cur_col = 0;
                dirty = true;

                _blk_ensure_visible(&top_row, &view_top, nlines, cur_line);
                _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
                prev_nlines = nlines;
            }
            else
            {
                limit_shown = true;
            }
            break;
        }

        case SC_UP_ARROW:
        case SC_DOWN_ARROW:
        {
            int next_line = (sc == SC_UP_ARROW) ? (cur_line - 1) : (cur_line + 1);
            if (next_line >= 0 && next_line < nlines)
            {
                _blk_draw_line(top_row, view_top, cur_line);
                cur_line = next_line;
                cur_col = goal_col;
                size_t len = strlen(_blk_lines[cur_line]);
                if (cur_col > len)
                {
                    cur_col = len;
                }
                if (_blk_ensure_visible(&top_row, &view_top, nlines, cur_line))
                {
                    _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
                }
                else
                {
                    _blk_place_cursor(top_row, view_top, cur_line, cur_col);
                }
            }
            break;
        }

        case SC_LEFT_ARROW:
            if (cur_col > 0)
            {
                cur_col--;
                _blk_place_cursor(top_row, view_top, cur_line, cur_col);
            }
            else if (cur_line > 0)
            {
                cur_line--;
                cur_col = strlen(_blk_lines[cur_line]);
                if (_blk_ensure_visible(&top_row, &view_top, nlines, cur_line))
                {
                    _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
                }
                else
                {
                    _blk_place_cursor(top_row, view_top, cur_line, cur_col);
                }
            }
            break;

        case SC_RIGHT_ARROW:
        {
            size_t len = strlen(_blk_lines[cur_line]);
            if (cur_col < len)
            {
                cur_col++;
                _blk_place_cursor(top_row, view_top, cur_line, cur_col);
            }
            else if (cur_line + 1 < nlines)
            {
                cur_line++;
                cur_col = 0;
                if (_blk_ensure_visible(&top_row, &view_top, nlines, cur_line))
                {
                    _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
                }
                else
                {
                    _blk_place_cursor(top_row, view_top, cur_line, cur_col);
                }
            }
            break;
        }

        case SC_PGUP:
        case SC_PGDN:
        {
            int rows = (int)con_get_rows();
            int vis_cap = rows - top_row;
            int step = (vis_cap > 1) ? (vis_cap - 1) : 1;
            int max_vt = (nlines > vis_cap) ? (nlines - vis_cap) : 0;
            int old_vt = view_top;
            int next_vt = (sc == SC_PGUP) ? (view_top - step) : (view_top + step);
            if (next_vt < 0)
            {
                next_vt = 0;
            }
            if (next_vt > max_vt)
            {
                next_vt = max_vt;
            }
            view_top = next_vt;

            int next_line = (sc == SC_PGUP) ? (cur_line - step) : (cur_line + step);
            if (next_line < 0)
            {
                next_line = 0;
            }
            if (next_line >= nlines)
            {
                next_line = nlines - 1;
            }
            if (next_line < view_top)
            {
                next_line = view_top;
            }
            if (next_line >= view_top + vis_cap)
            {
                next_line = view_top + vis_cap - 1;
            }
            if (next_line != cur_line || view_top != old_vt)
            {
                _blk_draw_line(top_row, view_top, cur_line);
                cur_line = next_line;
                cur_col = goal_col;
                size_t len = strlen(_blk_lines[cur_line]);
                if (cur_col > len)
                {
                    cur_col = len;
                }
                if (view_top != old_vt || _blk_ensure_visible(&top_row, &view_top, nlines, cur_line))
                {
                    _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
                }
                else
                {
                    _blk_place_cursor(top_row, view_top, cur_line, cur_col);
                }
            }
            break;
        }

        case SC_HOME:
            if (mods & MOD_CTRL)
            {
                cur_line = 0;
                cur_col = 0;
                if (_blk_ensure_visible(&top_row, &view_top, nlines, cur_line))
                {
                    _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
                }
                else
                {
                    _blk_place_cursor(top_row, view_top, cur_line, cur_col);
                }
            }
            else
            {
                cur_col = 0;
                _blk_place_cursor(top_row, view_top, cur_line, cur_col);
            }
            break;

        case SC_END:
            if (mods & MOD_CTRL)
            {
                cur_line = nlines - 1;
                cur_col = strlen(_blk_lines[cur_line]);
                if (_blk_ensure_visible(&top_row, &view_top, nlines, cur_line))
                {
                    _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
                }
                else
                {
                    _blk_place_cursor(top_row, view_top, cur_line, cur_col);
                }
            }
            else
            {
                cur_col = strlen(_blk_lines[cur_line]);
                _blk_place_cursor(top_row, view_top, cur_line, cur_col);
            }
            break;

        case SC_BACKSPACE:
            if (cur_col > 0)
            {
                size_t len = strlen(_blk_lines[cur_line]);
                cur_col--;
                memmove(&_blk_lines[cur_line][cur_col],
                        &_blk_lines[cur_line][cur_col + 1], len - cur_col);
                dirty = true;
                _blk_draw_line(top_row, view_top, cur_line);
                _blk_place_cursor(top_row, view_top, cur_line, cur_col);
            }
            else if (cur_line > 0)
            {
                size_t prev_len = strlen(_blk_lines[cur_line - 1]);
                if (_blk_join_lines(cur_line - 1, &nlines))
                {
                    cur_line--;
                    cur_col = prev_len;
                    dirty = true;
                    _blk_ensure_visible(&top_row, &view_top, nlines, cur_line);
                    _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
                    prev_nlines = nlines;
                }
            }
            break;

        case SC_DELETE:
        {
            size_t len = strlen(_blk_lines[cur_line]);
            if (cur_col < len)
            {
                memmove(&_blk_lines[cur_line][cur_col],
                        &_blk_lines[cur_line][cur_col + 1], len - cur_col);
                dirty = true;
                _blk_draw_line(top_row, view_top, cur_line);
                _blk_place_cursor(top_row, view_top, cur_line, cur_col);
            }
            else if (cur_line + 1 < nlines && _blk_join_lines(cur_line, &nlines))
            {
                dirty = true;
                _blk_ensure_visible(&top_row, &view_top, nlines, cur_line);
                _blk_redraw(top_row, view_top, nlines, prev_nlines, cur_line, cur_col);
                prev_nlines = nlines;
            }
            break;
        }

        case SC_TAB:
        {
            size_t len = strlen(_blk_lines[cur_line]);
            size_t add = (FOOL_PMT_MAX - 1 > len) ? (FOOL_PMT_MAX - 1 - len) : 0;
            if (add > 4)
            {
                add = 4;
            }
            if (add > 0)
            {
                memmove(&_blk_lines[cur_line][cur_col + add],
                        &_blk_lines[cur_line][cur_col], len - cur_col + 1);
                memset(&_blk_lines[cur_line][cur_col], ' ', add);
                cur_col += add;
                dirty = true;
                _blk_draw_line(top_row, view_top, cur_line);
                _blk_place_cursor(top_row, view_top, cur_line, cur_col);
            }
            else
            {
                limit_shown = true;
            }
            break;
        }

        default:
            if (ch >= ' ' && !(mods & (MOD_CTRL | MOD_ALT)))
            {
                size_t len = strlen(_blk_lines[cur_line]);
                if (len < FOOL_PMT_MAX - 1)
                {
                    memmove(&_blk_lines[cur_line][cur_col + 1],
                            &_blk_lines[cur_line][cur_col], len - cur_col + 1);
                    _blk_lines[cur_line][cur_col] = ch;
                    cur_col++;
                    dirty = true;
                    _blk_draw_line(top_row, view_top, cur_line);
                    _blk_place_cursor(top_row, view_top, cur_line, cur_col);
                }
                else
                {
                    limit_shown = true;
                }
            }
            break;
        }
        if (extend)
        {
            int end = cur_line*FOOL_PMT_MAX + (int)cur_col;
            int a = end < anchor ? end : anchor, b = end > anchor ? end : anchor;
            _blk_redraw(top_row,view_top,nlines,prev_nlines,cur_line,cur_col);
            con_set_fg(THEME_BG);
            con_set_bg(THEME_INPUT);
            for (int i=a/FOOL_PMT_MAX; i<=b/FOOL_PMT_MAX; ++i)
            {
                if (i<view_top || top_row+i-view_top >= (int)con_get_rows()) continue;
                int left = i==a/FOOL_PMT_MAX ? a%FOOL_PMT_MAX : 0;
                int right = i==b/FOOL_PMT_MAX ? b%FOOL_PMT_MAX : (int)strlen(_blk_lines[i]);
                con_draw_row_at(top_row+i-view_top, left+_block_prefix(i),
                                _blk_lines[i]+left, right-left);
            }
            con_set_fg(THEME_INPUT);
            con_set_bg(THEME_BG);
        }
        if (limit_shown)
        {
            const char *msg = sc == SC_ENTER ? "[256 line limit]" : "[255 character limit]";
            con_set_fg(COL_RED);
            con_draw_row_at((uint32_t)top_row, 0, msg, (uint32_t)strlen(msg));
            con_set_fg(THEME_INPUT);
            compositor_wake();
        }
        if (sc != SC_UP_ARROW && sc != SC_DOWN_ARROW && sc != SC_PGUP && sc != SC_PGDN)
        {
            goal_col = cur_col;
        }
    }
}

static size_t _pmt_view_start(size_t plen)
{
    size_t cols = con_get_cols();
    size_t last = cols > plen ? cols - plen - 1 : 0;
    return _pmt_idx > last ? _pmt_idx - last : 0;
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

        size_t start = _pmt_view_start(plen);
        if (lo < start) lo = start;
        if (hi > len) hi = len;
        con_set_fg(THEME_INPUT);
        con_redraw_row_from(plen, _pmt_buf + start, lo - start);
        con_set_fg(THEME_BG);
        con_set_bg(THEME_INPUT);
        con_redraw_row_from(plen + lo - start, _pmt_buf + lo, hi - lo);
        con_set_bg(THEME_BG);
        con_set_fg(THEME_INPUT);
        con_redraw_row_from(plen + hi - start, _pmt_buf + hi, len - hi);
    }
    else
    {
        size_t start = _pmt_view_start(plen);
        con_set_fg(THEME_INPUT);
        con_redraw_row_from(plen, _pmt_buf + start, len - start);
    }

    _pmt_set_cursor_clamped((uint32_t)(plen + _pmt_idx - _pmt_view_start(plen)), con_get_cy());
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

static void _pmt_clear_sel(bool redraw)
{
    if (_pmt_sel_anchor >= 0)
    {
        _pmt_sel_anchor = -1;
        if (redraw)
        {
            _pmt_redraw();
        }
    }
}

static uint32_t _pmt_store_history(const char *text)
{
    if (!text[0]) { return 0; }
    if (!doc_submission(&_entries[_hist_write],text,_hist_serial+1,_editing_note)) return 0;
    ++_hist_serial;
    _hist_write = (_hist_write + 1) % FOOL_HIST_MAX;
    if (_hist_count < FOOL_HIST_MAX)
    {
        _hist_count++;
    }
    return _hist_serial;
}

static char _screen_draft[FOOL_PMT_MAX];
static size_t _screen_cursor;

static const char *_strip_prompt_prefix(const char *s)
{
    const char *p = s;
    while (*p == ' ')
    {
        p++;
    }
    if (p[0] == '-' && p[1] == '>' && p[2] == ':')
    {
        return p + 3;
    }
    return s;
}

static uint32_t _screen_store_history(const char *out)
{
    const char *nl = _blk_newline(out);
    if (!nl || nl[1] == '\0')
    {
        size_t slen = strlen(out);
        while (slen > 0 && out[slen - 1] == '\n')
        {
            slen--;
        }
        char tmp[FOOL_PMT_MAX];
        if (slen < sizeof(tmp))
        {
            memcpy(tmp, out, slen);
            tmp[slen] = '\0';
            return _pmt_store_history(tmp);
        }
    }
    return _pmt_store_history(out);
}

/* Execute a bound command or multiline block directly off the screen (with any
 * in-place edits preserved) without cloning it down onto the prompt line. */
static char *_screen_exec_source(uint32_t vis_row, uint32_t pmt_row)
{
    uint64_t tag = con_source_at(vis_row);
    uint32_t id = (uint32_t)(tag >> 32);
    if (!id || (tag & 0x80000000u))
    {
        return (0);
    }

    int slot = (int)((id - 1) % FOOL_HIST_MAX);
    bool have_entry = (_entries[slot].id == id && _entries[slot].text != (0));
    if (have_entry && _entries[slot].kind == DOC_TEXT)
    {
        return (0);
    }

    int total = con_abs_row_count();
    int cur_abs = con_vis_to_abs(vis_row);
    if (cur_abs < 0 || cur_abs >= total)
    {
        return (0);
    }

    char line[FOOL_PMT_MAX + 1];
    uint64_t rsrc = 0;
    bool redited = false;
    int start = cur_abs;
    while (start > 0)
    {
        con_read_abs_row(start - 1, line, sizeof(line), &rsrc, &redited);
        if ((uint32_t)(rsrc >> 32) != id || (rsrc & 0x80000000u))
        {
            break;
        }
        start--;
    }

    int end = cur_abs;
    while (end + 1 < total)
    {
        con_read_abs_row(end + 1, line, sizeof(line), &rsrc, &redited);
        if ((uint32_t)(rsrc >> 32) != id || (rsrc & 0x80000000u))
        {
            break;
        }
        end++;
    }

    bool any_edited = false;
    size_t out_len = 0;
    for (int r = start; r <= end; r++)
    {
        con_read_abs_row(r, line, sizeof(line), &rsrc, &redited);
        if (redited)
        {
            any_edited = true;
        }
        const char *text = (r == start) ? _strip_prompt_prefix(line) : line;
        out_len += strlen(text) + 1;
    }

    char *out = (0);
    if (!any_edited && have_entry)
    {
        size_t elen = strlen(_entries[slot].text);
        bool has_nl = (elen > 0 && _entries[slot].text[elen - 1] == '\n');
        out = (char *)malloc(elen + (has_nl ? 1 : 2));
        if (!out)
        {
            return (0);
        }
        memcpy(out, _entries[slot].text, elen);
        if (!has_nl)
        {
            out[elen++] = '\n';
        }
        out[elen] = '\0';
    }
    else
    {
        out = (char *)malloc(out_len + 1);
        if (!out)
        {
            return (0);
        }
        char *dst = out;
        for (int r = start; r <= end; r++)
        {
            con_read_abs_row(r, line, sizeof(line), &rsrc, &redited);
            const char *text = (r == start) ? _strip_prompt_prefix(line) : line;
            size_t n = strlen(text);
            memcpy(dst, text, n);
            dst += n;
            *dst++ = '\n';
        }
        *dst = '\0';
    }

    strcpy(_screen_draft, _pmt_buf);
    _screen_cursor = _pmt_idx;
    _editing_note = false;
    uint32_t new_id = _screen_store_history(out);
    if (new_id)
    {
        con_rebind_abs_source(start, end, new_id);
    }
    con_scroll_fwd(0xffffffffu);
    con_set_cursor(0, pmt_row);
    con_clear_row_from(0);
    return out;
}

/* Execute a single unbound screen row that the user edited in place. */
static char *_screen_exec_edited_line(uint32_t vis_row, uint32_t pmt_row)
{
    if (!con_row_edited_at(vis_row))
    {
        return (0);
    }
    char line[FOOL_PMT_MAX + 1];
    if (con_read_row(vis_row, line, sizeof(line)) >= FOOL_PMT_MAX)
    {
        return (0);
    }
    const char *text = _strip_prompt_prefix(line);
    while (*text == ' ' || *text == '\t')
    {
        text++;
    }
    if (!*text)
    {
        return (0);
    }

    char one[1][FOOL_PMT_MAX];
    blk_scan_t scan;
    strncpy(one[0], text, FOOL_PMT_MAX - 1);
    one[0][FOOL_PMT_MAX - 1] = '\0';
    _blk_scan(one, 1, &scan);
    if (scan.depth > 0)
    {
        return (0);
    }

    size_t n = strlen(text);
    char *out = (char *)malloc(n + 2);
    if (!out)
    {
        return (0);
    }
    memcpy(out, text, n);
    out[n] = '\n';
    out[n + 1] = '\0';

    int abs_row = con_vis_to_abs(vis_row);
    strcpy(_screen_draft, _pmt_buf);
    _screen_cursor = _pmt_idx;
    _editing_note = false;
    uint32_t new_id = _screen_store_history(out);
    if (new_id)
    {
        con_rebind_abs_source(abs_row, abs_row, new_id);
    }
    con_scroll_fwd(0xffffffffu);
    con_set_cursor(0, pmt_row);
    con_clear_row_from(0);
    return out;
}

static bool _screen_name_char(char c)
{
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9');
}

/* Only a lone TYPE [*] name(params) { body } needs top-level parsing.
 * Keep ordinary scopes intact. Blank the delimiters in the submission
 * copy so screen text and diagnostic line numbers stay unchanged. */
static void _screen_function(char *open, char *body_end, char *close)
{
    if (!body_end || !_fool_cc) return;
    char *p = body_end + 1;
    while (isspace(*p)) ++p;
    if (p != close) return;

    p = open + 1;
    while (isspace(*p)) ++p;
    char *type = p;
    while (_screen_name_char(*p)) ++p;
    if (p == type) return;
    char saved = *p;
    *p = 0;
    hash_entry_t *kw = hash_find(type, _fool_cc->global_syms, HTT_KEYWORD);
    bool known = kw ? (kw->type >> 16) >= TOK_KW_VOID && (kw->type >> 16) <= TOK_KW_BOOL
                    : _ns_find(_fool_cc, type, HTT_CLASS | HTT_INTERNAL_TYPE) != 0;
    *p = saved;
    if (!known) return;
    while (isspace(*p) || *p == '*') ++p;
    if (!_screen_name_char(*p) || (*p >= '0' && *p <= '9')) return;
    while (_screen_name_char(*p)) ++p;
    while (isspace(*p)) ++p;
    if (*p != '(') return;
    int depth = 1;
    while (depth)
    {
        ++p;
        if (p >= body_end || *p == ';' || *p == '{' || *p == '}' ||
            *p == '/' || *p == '"' || *p == '\'') return;
        if (*p == '(') ++depth;
        if (*p == ')') --depth;
    }
    do { ++p; } while (isspace(*p));
    if (*p == '{') *open = *close = ' ';
}

/* Only a pair of explicitly typed delimiters promotes screen text.
 * Keep the screen rows editable and store the compiled copy in history. */

static char *_screen_block(int row, int bottom, int column, bool ctrl, int prompt)
{
    char line[FOOL_PMT_MAX+1];
    /* Resolve the outer wrapper first. A nested close must never run
     * the inner statements while the enclosing block is unfinished. */
    int top=row;
    while (top>0 && !con_source_at(top-1)) --top;
    for (int start=top; start<=row; ++start)
    {
        if (con_read_row(start,line,sizeof(line)) >= FOOL_PMT_MAX) continue;
        int first=0;
        while (line[first]==' ') ++first;
        if (line[first]!='{' || !con_typed_at(start,first)) continue;
        size_t total=0;
        for (int r=start; r<bottom && r-start<FOOL_BLK_MAX_LINES; ++r)
        {
            if (con_source_at(r)) return 0;
            size_t len=con_read_row(r,line,sizeof(line));
            if (len>=FOOL_PMT_MAX) return 0;
            strcpy(_blk_lines[r-start],line);
            total+=len+1;
            blk_scan_t scan;
            _blk_scan(_blk_lines,r-start+1,&scan);
            if (scan.depth || scan.close_line<0)
            {
                if (r+1==bottom) return 0;
                continue;
            }
            if (r<row) { start=r; break; }
            if (!ctrl && (row!=r || column<=scan.close_col)) return 0;
            if (!con_typed_at(r,scan.close_col)) return 0;
            const char *tail=line+scan.close_col+1;
            while (*tail==' ') ++tail;
            if (*tail==';') ++tail;
            while (*tail==' ') ++tail;
            if (*tail && strncmp(tail,"//",2)) return 0;
            char *out=malloc(total+1);
            if (!out) return 0;
            char *dst=out;
            char *body_end=0;
            for (int i=0; i<=r-start; ++i)
            {
                if (i==scan.inner_line) body_end=dst+scan.inner_col;
                size_t n=strlen(_blk_lines[i]);
                memcpy(dst,_blk_lines[i],n);
                dst+=n;
                *dst++='\n';
            }
            *dst=0;
            _screen_function(out+first,body_end,dst-len-1+scan.close_col);
            strcpy(_screen_draft,_pmt_buf);
            _screen_cursor=_pmt_idx;
            _pmt_store_history(out);
            con_scroll_fwd(0xffffffffu);
            con_set_cursor(0,prompt);
            con_clear_row_from(0);
            dbg_printf("FOOL:SCREEN_BLOCK lines=%d\r\n",r-start+1);
            return out;
        }
    }
    return 0;
}

static char *fool_pmt(void *userdata)
{
    (void)userdata;

    doc_prompt();
    _editing_note = false;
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

    if (event_get_focused() == task_current())
    {
        keyboard_flush_state();
    }
    if (con_get_cx() != 0)
    {
        con_putchar('\n');
    }
    _pmt_prompt();
    uint32_t pmt_row = con_get_cy();
    size_t   plen    = strlen(FOOL_PROMPT);

    memset(_pmt_buf, 0, FOOL_PMT_MAX);
    _pmt_idx = 0;
    _pmt_sel_anchor = -1;
    _hist_browse = -1;
    if (_screen_draft[0])
    {
        strcpy(_pmt_buf,_screen_draft);
        _screen_draft[0]=0;
        _pmt_idx=_screen_cursor;
        _pmt_redraw();
    }

    for (;;)
    {
        event_t ev;
        _pmt_next_key(&ev);

        uint8_t  sc      = ev.key.scancode;
        char     ch      = ev.key.ascii;
        uint8_t  mods    = ev.key.modifiers;
        uint32_t cur_cy  = con_get_cy();
        uint32_t cur_cx  = con_get_cx();
        /* Wheel scrolling alone does not move the editing cursor. */
        bool roaming = cur_cy < pmt_row;
        bool ctrl_enter = (sc == SC_ENTER && (mods & MOD_CTRL) && !(mods & MOD_SHIFT));

        /* Free-text execution (Ctrl+Enter while roaming or on a scrolled row):
         * runs edited screen commands, enclosing { ... } blocks, or edited
         * unbound lines right off the screen without cloning to the prompt. */
        if ((roaming || con_get_sb_offset()) && ctrl_enter)
        {
            uint64_t tag = con_source_at(cur_cy);
            if (!tag)
            {
                int bottom = (int)pmt_row + (int)con_get_sb_offset();
                if (bottom > (int)con_get_rows())
                {
                    bottom = (int)con_get_rows();
                }
                char *block = _screen_block((int)cur_cy, bottom, (int)cur_cx, true, (int)pmt_row);
                if (block)
                {
                    return block;
                }
                char *edited = _screen_exec_edited_line(cur_cy, pmt_row);
                if (edited)
                {
                    return edited;
                }
                continue;
            }
            if ((tag >> 16) == 0x4000)
            {
                con_scroll_fwd(0xffffffffu);
                con_set_cursor(0, pmt_row);
                con_clear_row_from(0);
                if (!doc_follow(tag))
                {
                    printf("[unresolved document reference]\n");
                }
                pmt_row = con_get_cy();
                _pmt_redraw();
                continue;
            }
            char *src_out = _screen_exec_source(cur_cy, pmt_row);
            if (src_out)
            {
                return src_out;
            }
            continue;
        }

        /* The bottom screen row is also history while scrolled. Never
         * execute a hidden draft on plain Enter: reveal the prompt instead. */
        if (!roaming && con_get_sb_offset() && sc == SC_ENTER)
        {
            con_scroll_fwd(0xffffffffu);
            _pmt_redraw();
            continue;
        }
        if (!roaming && con_get_sb_offset() && (sc == SC_BACKSPACE || sc == SC_DELETE ||
            (ch >= ' ' && !(mods & (MOD_CTRL | MOD_ALT)))))
        {
            con_scroll_fwd(0xffffffffu);
        }

        /* F2 explicitly opens note mode (kept out of the way of normal roaming). */
        if (sc == SC_F2 && !roaming)
        {
            strcpy(_draft, _pmt_buf);
            _draft_cursor = _pmt_idx;
            con_scroll_fwd(0xffffffffu);
            _editing_note = true;
            char *result = _fool_block_edit(pmt_row, _pmt_buf, _pmt_idx, 0, (0));
            if (result)
            {
                return result;
            }
            pmt_row = con_get_cy();
            continue;
        }

        /* Roaming plain Enter / F2:
         * - Typing, Backspace, and Delete ALWAYS edit screen cells in place.
         * - Plain Enter follows inline assets, jumps up to diagnostic lines in
         *   place, reopens saved F2 notes, or otherwise moves cursor down. */
        if (roaming && (sc == SC_ENTER || sc == SC_F2))
        {
            uint64_t tag = con_source_at(cur_cy);
            if ((tag >> 16) == 0x4000 && sc == SC_ENTER)
            {
                con_scroll_fwd(0xffffffffu);
                con_set_cursor(0, pmt_row);
                con_clear_row_from(0);
                if (!doc_follow(tag))
                {
                    printf("[unresolved document reference]\n");
                }
                pmt_row = con_get_cy();
                _pmt_redraw();
                continue;
            }
            uint32_t id = (uint32_t)(tag >> 32);
            if (id)
            {
                bool diagnostic = (tag & 0x80000000u) != 0;
                int slot = (int)((id - 1) % FOOL_HIST_MAX);
                if (_entries[slot].id != id)
                {
                    continue;
                }
                int line = (int)(tag & 0xffff);
                if (diagnostic)
                {
                    dbg_printf("FOOL:DIAGNOSTIC line=%d\r\n", line + 1);
                    if (sc == SC_ENTER && con_jump_to_source(id, (uint32_t)line, line == 0 ? (uint32_t)plen : 0))
                    {
                        compositor_wake();
                        continue;
                    }
                }
                if (sc == SC_F2 || diagnostic || _entries[slot].kind == DOC_TEXT)
                {
                    if (_hist_browse < 0)
                    {
                        strcpy(_draft, _pmt_buf);
                        _draft_cursor = _pmt_idx;
                    }
                    _hist_browse = slot;
                    _pmt_sel_anchor = -1;
                    size_t prefix = (line || _entries[slot].kind == DOC_TEXT) ? 0 : plen;
                    size_t offset = diagnostic ? 0 :
                        (((tag >> 16) & 0xffff) + (cur_cx > prefix ? cur_cx - prefix : 0));
                    con_scroll_fwd(0xffffffffu);
                    _editing_note = (_entries[slot].kind == DOC_TEXT || sc == SC_F2);
                    char *result = _fool_block_edit(pmt_row, _entries[slot].text, offset, line, (0));
                    if (result)
                    {
                        return result;
                    }
                    pmt_row = con_get_cy();
                    continue;
                }
            }
            if (sc == SC_F2)
            {
                char row[FOOL_PMT_MAX + 1];
                if (con_read_row(cur_cy, row, sizeof(row)) >= FOOL_PMT_MAX)
                {
                    continue;
                }
                con_scroll_fwd(0xffffffffu);
                strcpy(_draft, _pmt_buf);
                _draft_cursor = _pmt_idx;
                _pmt_sel_anchor = -1;
                _editing_note = true;
                char *result = _fool_block_edit(pmt_row, row, cur_cx, 0, (0));
                if (result)
                {
                    return result;
                }
                pmt_row = con_get_cy();
                continue;
            }
            /* Plain Enter while roaming moves cursor down (never executes/clones). */
            if (!(mods & MOD_SHIFT))
            {
                if (cur_cy + 1 == pmt_row && !con_get_sb_offset())
                {
                    con_set_cursor(0, pmt_row);
                    _pmt_redraw();
                }
                else
                {
                    con_set_cursor(0, cur_cy + 1);
                }
                compositor_wake();
            }
            continue;
        }

        if ((mods & MOD_CTRL) && (sc == SC_UP_ARROW || sc == SC_DOWN_ARROW))
        {
            if (!_hist_count || (sc == SC_DOWN_ARROW && _hist_browse < 0))
            {
                continue;
            }
            int prev_browse = _hist_browse;
            _history_step(sc == SC_UP_ARROW);
            if (_hist_browse == prev_browse)
            {
                continue;
            }
            _pmt_sel_anchor = -1;
            con_scroll_fwd(0xffffffffu);
            con_set_cursor(0, pmt_row);
            const char *text = _hist_browse < 0 ? _draft : _entries[_hist_browse].text;
            _editing_note = _hist_browse >= 0 && _entries[_hist_browse].kind == DOC_TEXT;
            if (_blk_newline(text) || _editing_note)
            {
                char *result = _fool_block_edit(pmt_row, text, strlen(text), _blk_newline(text) ? -1 : 0, (0));
                if (result) { return result; }
                pmt_row = con_get_cy();
            }
            else
            {
                strcpy(_pmt_buf, text);
                _pmt_idx = _hist_browse < 0 ? _draft_cursor : strlen(text);
                _pmt_redraw();
            }
            continue;
        }

        if (_is_ctrl_c(sc, ch, mods))
        {
            con_scroll_fwd(0xFFFFFFFFu);
            _pmt_clear_sel(!roaming);
            return _pmt_cancel_line(pmt_row);
        }

        switch (sc)
        {

        case SC_ENTER:
        {
            if (!roaming && (mods & MOD_CTRL) && !(mods & MOD_SHIFT) && _pmt_sel_anchor >= 0 && (size_t)_pmt_sel_anchor != _pmt_idx)
            {
                size_t a = _pmt_sel_anchor, b = _pmt_idx;
                if (a > b) { size_t t = a; a = b; b = t; }
                _editing_note = true;
                u32 saved = _pmt_store_history(_pmt_buf);
                _editing_note = false;
                if (!saved) continue;
                memmove(_pmt_buf, _pmt_buf + a, b-a);
                _pmt_buf[_pmt_idx = b-a] = 0;
            }
            _pmt_clear_sel(!roaming);
            con_scroll_fwd(0xffffffffu);
            if (roaming) { _pmt_redraw(); continue; }

            if ((mods & MOD_CTRL) && !(mods & MOD_SHIFT) && !_pmt_buf[0]) continue;
            if ((mods & MOD_SHIFT) || !_fool_cc || (!_fool_cc->brace_depth && !_fool_cc->cur_fun))
            {
                char one[1][FOOL_PMT_MAX];
                blk_scan_t scan;
                memcpy(one[0], _pmt_buf, FOOL_PMT_MAX);
                _blk_scan(one, 1, &scan);
                if ((mods & MOD_SHIFT) || scan.depth > 0)
                {
                    char *result = _fool_block_edit((int)pmt_row, _pmt_buf, _pmt_idx, -1, (0));
                    if (result) { return result; }
                    pmt_row = con_get_cy();
                    continue;
                }
            }

            uint32_t id = _pmt_store_history(_pmt_buf);
            con_bind_source(pmt_row, doc_position(id, 0, _pmt_view_start(plen), false));
            con_putchar('\n');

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
            if (roaming)
            {
                if (cur_cx > 0)
                {
                    con_row_delete_char(cur_cy, cur_cx - 1);
                    con_set_cursor(cur_cx - 1, cur_cy);
                    compositor_wake();
                }
            }
            else if (_pmt_delete_selection())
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
            if (roaming)
            {
                con_row_delete_char(cur_cy, cur_cx);
                compositor_wake();
            }
            else if (_pmt_delete_selection())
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

        case SC_PGUP:
            con_scroll_back(con_get_rows() > 2 ? con_get_rows() / 2 : 1);
            break;

        case SC_PGDN:
            con_scroll_fwd(con_get_rows() > 2 ? con_get_rows() / 2 : 1);
            break;

        case SC_UP_ARROW:
            {
                _pmt_clear_sel(!roaming && !con_get_sb_offset());
                if (cur_cy > 0)
                {
                    con_set_cursor(cur_cx, cur_cy - 1);
                    compositor_wake();
                }
                else
                {
                    con_scroll_back(1);
                }
            }
            break;

        case SC_DOWN_ARROW:
            {
                _pmt_clear_sel(!roaming && !con_get_sb_offset());
                if (cur_cy < pmt_row)
                {
                    uint32_t ny = cur_cy + 1;
                    if (ny == pmt_row && !con_get_sb_offset())
                    {
                        size_t len = strlen(_pmt_buf);
                        uint32_t nx = cur_cx;
                        if (nx < plen)
                        {
                            nx = (uint32_t)plen;
                        }
                        nx += _pmt_view_start(plen);
                        if (nx > plen + len)
                        {
                            nx = (uint32_t)(plen + len);
                        }
                        _pmt_idx = nx - plen;
                        con_set_cursor(0, pmt_row);
                        _pmt_redraw();
                    }
                    else
                    {
                        con_set_cursor(cur_cx, ny);
                    }
                    compositor_wake();
                }
                else if (con_get_sb_offset() > 0)
                {
                    con_scroll_fwd(1);
                    if (!con_get_sb_offset())
                    {
                        size_t len = strlen(_pmt_buf);
                        uint32_t nx = cur_cx;
                        if (nx < plen)
                        {
                            nx = (uint32_t)plen;
                        }
                        nx += _pmt_view_start(plen);
                        if (nx > plen + len)
                        {
                            nx = (uint32_t)(plen + len);
                        }
                        _pmt_idx = nx - plen;
                        con_set_cursor(0, pmt_row);
                        _pmt_redraw();
                        compositor_wake();
                    }
                }
            }
            break;

        case SC_LEFT_ARROW:
            if (roaming || con_get_sb_offset() > 0)
            {
                if (cur_cx > 0)
                {
                    con_set_cursor(cur_cx - 1, cur_cy);
                    compositor_wake();
                }
            }
            else if (mods & MOD_SHIFT)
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
                    _pmt_redraw();
                    compositor_wake();
                }
            }
            break;

        case SC_RIGHT_ARROW:
            if (roaming || con_get_sb_offset() > 0)
            {
                if (cur_cx + 1 < con_get_cols())
                {
                    con_set_cursor(cur_cx + 1, cur_cy);
                    compositor_wake();
                }
            }
            else if (mods & MOD_SHIFT)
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
                    _pmt_redraw();
                    compositor_wake();
                }
            }
            break;

        case SC_ESCAPE:
        {
            bool scrolled = con_get_sb_offset() > 0;
            if (_hist_browse >= 0)
            {
                _hist_browse = -1;
                strcpy(_pmt_buf, _draft);
                _pmt_idx = _draft_cursor;
                roaming = true;
            }
            con_scroll_fwd(0xffffffffu);
            _pmt_clear_sel(!roaming && !scrolled);
            if (roaming || scrolled)
            {
                con_set_cursor(0, pmt_row);
                _pmt_redraw();
                compositor_wake();
            }
            break;
        }

        case SC_HOME:
            if (roaming || con_get_sb_offset() > 0)
            {
                _pmt_sel_anchor = -1;
                con_set_cursor(0, cur_cy);
                compositor_wake();
            }
            else if (_pmt_idx > 0 || _pmt_sel_anchor >= 0)
            {
                if (!(mods & MOD_SHIFT)) _pmt_sel_anchor = -1;
                else if (_pmt_sel_anchor < 0) _pmt_sel_anchor = _pmt_idx;
                _pmt_idx = 0;
                _pmt_redraw();
            }
            break;

        case SC_END:
        {
            if (roaming || con_get_sb_offset() > 0)
            {
                _pmt_sel_anchor = -1;
                char row_buf[FOOL_PMT_MAX];
                uint32_t rlen = con_read_row(cur_cy, row_buf, sizeof(row_buf));
                if (rlen >= con_get_cols() && con_get_cols() > 0)
                {
                    rlen = con_get_cols() - 1;
                }
                con_set_cursor(rlen, cur_cy);
                compositor_wake();
            }
            else
            {
                size_t len = strlen(_pmt_buf);
                if (_pmt_idx < len || _pmt_sel_anchor >= 0)
                {
                    if (!(mods & MOD_SHIFT)) _pmt_sel_anchor = -1;
                    else if (_pmt_sel_anchor < 0) _pmt_sel_anchor = _pmt_idx;
                    _pmt_idx = len;
                    _pmt_redraw();
                }
            }
            break;
        }

        case SC_TAB:
        {
            if (roaming)
            {
                break;
            }
            _pmt_clear_sel(true);
            /* extract identifier prefix ending at cursor (including ns::) */
            size_t end = _pmt_idx;
            size_t start = end;
            while (start > 0)
            {
                char c = _pmt_buf[start - 1];
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == ':')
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

            char prefix[64];
            size_t pflen = end - start;
            if (pflen >= sizeof(prefix))
            {
                pflen = sizeof(prefix) - 1;
            }
            memcpy(prefix, &_pmt_buf[start], pflen);
            prefix[pflen] = '\0';

            hash_entry_t *matches[32];
            int nmatches = hash_prefix_match(task_current()->ht, prefix,
                                             matches, 32);
            if (nmatches == 0)
            {
                break;
            }

            if (nmatches == 1)
            {
                /* single match -- complete in-place */
                const char *name = matches[0]->str;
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
                size_t common = strlen(matches[0]->str);
                for (int m = 1; m < nmatches; m++)
                {
                    size_t j = 0;
                    while (j < common && matches[m]->str[j] == matches[0]->str[j])
                    {
                        j++;
                    }
                    common = j;
                }

                /* extend to common prefix if longer than typed prefix */
                if (common > pflen)
                {
                    size_t tail = strlen(_pmt_buf) - end;
                    if (common + tail + start < FOOL_PMT_MAX)
                    {
                        memmove(&_pmt_buf[start + common], &_pmt_buf[end], tail + 1);
                        memcpy(&_pmt_buf[start], matches[0]->str, common);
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
                        con_puts_color(matches[m]->str, THEME_FG);
                        con_puts("  ");
                    }
                    con_putchar('\n');
                    _pmt_prompt();
                    pmt_row = con_get_cy();
                    _pmt_redraw();
                }
            }
            break;
        }

        default:
            if (ch >= ' ' && !(mods & (MOD_CTRL | MOD_ALT)))
            {
                if (roaming)
                {
                    con_row_insert_char(cur_cy, cur_cx, ch, THEME_INPUT, THEME_BG);
                    if (cur_cx + 1 < con_get_cols())
                    {
                        con_set_cursor(cur_cx + 1, cur_cy);
                    }
                    compositor_wake();
                }
                else if (strlen(_pmt_buf) < FOOL_PMT_MAX - 1 ||
                         (_pmt_sel_anchor >= 0 && (size_t)_pmt_sel_anchor != _pmt_idx))
                {
                    con_scroll_fwd(0xFFFFFFFFu);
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
            }
            break;
        }
    }
}

/* ---- Fool's main loop ---- */

void fool_entry(void)
{
    dbg_serial("FOOL:ALIVE\r\n");

    /* Import C exports once into Fool's compiler hash table.
       task_init() wired kernel_task.ht -> _root_ht, so Fool -> _root_ht
       and all children inherit everything via ht->parent. */
    u32 exp_cnt = hash_import_exports(task_current()->ht);
    dbg_serial("SYM:OK count=");
    dbg_hex32(exp_cnt);
    dbg_serial("\r\n");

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
