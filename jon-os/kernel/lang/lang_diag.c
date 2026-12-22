/*************************************************************************************//*
/
/ JON-STR 03-13-2026
/  - Compiler diagnostics -- error, warning, note
/  - Adapted from old lang_diag.c, takes compiler_ctx_t* for location
/
*//*************************************************************************************/

#include "lang/lang.h"
#include "sys/hook.h"
#include "stdlib/stdio.h"
#include "video/color.h"
#include "task/task.h"
#include "dbg.h"

static void _lang_diag(compiler_ctx_t *cc, bool is_warn, const char *fmt, va_list ap)
{
    task_t *_t = task_current();
    u8 _saved_chan = _t ? _t->active_chan : 0;
    u8 _saved_fg   = _t ? _t->sink[TASK_CHAN_ERR].fg : 0;
    if (_t)
    {
        _t->active_chan = TASK_CHAN_ERR;
        _t->sink[TASK_CHAN_ERR].fg = 0x04; /* COLOR_ERROR (red) */
    }
    if (cc && cc->filename)
    {
        printf("%s:%d: ", cc->filename, cc->line_num);
        dbg_printf("%s:%d: ", cc->filename, cc->line_num);
    }
    if (is_warn)
    {
        cprintf(COL_YELLOW, "warning: ");
        dbg_printf("warning: ");
    }
    else
    {
        cprintf(COL_RED, "error: ");
        dbg_printf("error: ");
    }
    char msg_buf[256];
    va_list ap2;
    va_copy(ap2, ap);
    vsnprintf(msg_buf, sizeof(msg_buf), fmt, ap2);
    va_end(ap2);
    printf("%s", msg_buf);
    dbg_serial(msg_buf);
    if (hook_active(HOOK_LANG_DIAG))
    {
        lang_diag_ev_t ev;
        ev.cc       = cc;
        ev.filename = (cc && cc->filename) ? cc->filename : "";
        ev.message  = msg_buf;
        ev.line_num = cc ? cc->line_num : 0u;
        ev.is_warn  = is_warn ? 1u : 0u;
        hook_emit(HOOK_LANG_DIAG, &ev);
    }
    printf("\n");
    dbg_printf("\r\n");
    if (_t)
    {
        _t->active_chan = _saved_chan;
        _t->sink[TASK_CHAN_ERR].fg = _saved_fg;
    }
    if (cc)
    {
        if (is_warn)
        {
            cc->warning_cnt++;
        }
        else
        {
            cc->error_cnt++;
        }
    }
}

void lang_error(compiler_ctx_t *cc, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    _lang_diag(cc, false, fmt, ap);
    va_end(ap);
}

void lang_warn(compiler_ctx_t *cc, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    _lang_diag(cc, true, fmt, ap);
    va_end(ap);
}
