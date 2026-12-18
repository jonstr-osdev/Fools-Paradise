/*************************************************************************************//*
/
/ JON-STR 03-13-2026
/  - Compiler diagnostics -- error, warning, note
/  - Adapted from old lang_diag.c, takes compiler_ctx_t* for location
/
*//*************************************************************************************/

#include "lang/lang.h"
#include "stdlib/stdio.h"
#include "video/color.h"
#include "task/task.h"
#include "dbg.h"

extern void fool_diag_bind(compiler_ctx_t *cc);

void lang_error(compiler_ctx_t *cc, const char *fmt, ...)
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
    cprintf(COL_RED, "error: ");
    dbg_printf("error: ");
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    va_start(ap, fmt);
    dbg_vprintf(fmt, ap);
    va_end(ap);
    fool_diag_bind(cc);
    printf("\n");
    dbg_printf("\r\n");
    if (_t)
    {
        _t->active_chan = _saved_chan;
        _t->sink[TASK_CHAN_ERR].fg = _saved_fg;
    }
    if (cc)
    {
        cc->error_cnt++;
    }
}

void lang_warn(compiler_ctx_t *cc, const char *fmt, ...)
{
    task_t *_t = task_current();
    u8 _saved_chan = _t ? _t->active_chan : 0;
    u8 _saved_fg   = _t ? _t->sink[TASK_CHAN_ERR].fg : 0;
    if (_t)
    {
        _t->active_chan = TASK_CHAN_ERR;
        _t->sink[TASK_CHAN_ERR].fg = 0x04; /* COLOR_ERROR (red) -- warnings also red for now */
    }
    if (cc && cc->filename)
    {
        printf("%s:%d: ", cc->filename, cc->line_num);
        dbg_printf("%s:%d: ", cc->filename, cc->line_num);
    }
    cprintf(COL_YELLOW, "warning: ");
    dbg_printf("warning: ");
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    va_start(ap, fmt);
    dbg_vprintf(fmt, ap);
    va_end(ap);
    fool_diag_bind(cc);
    printf("\n");
    dbg_printf("\r\n");
    if (_t)
    {
        _t->active_chan = _saved_chan;
        _t->sink[TASK_CHAN_ERR].fg = _saved_fg;
    }
    if (cc)
    {
        cc->warning_cnt++;
    }
}
