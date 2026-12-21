/*************************************************************************************//*
/
/ JON-STR 12-03-2026
/  - Top status bar -- clock, uptime and compositor stats canvas task
/
*//*************************************************************************************/

#include "video/topbar.h"
#include "video/canvas.h"
#include "video/compositor.h"
#include "video/console.h"
#include "video/color.h"
#include "video/font_scale.h"
#include "video/wm.h"
#include "arch/rtc.h"
#include "arch/pit.h"
#include "arch/asm.h"
#include "mm/pmm.h"
#include "stdlib/stdio.h"
#include "stdlib/string.h"
#include "task/task.h"

#define BAR_FG  COL_WHITE
#define BAR_BG  COLOR_RGB(0x22, 0x22, 0x44)  /* dark blue-grey */

#define SECS_PER_HOUR       3600
#define SECS_PER_MINUTE     60
#define TOPBAR_LINE_MAX     256

static canvas_t *_bar_canvas;
static char _prev_line[TOPBAR_LINE_MAX];
static int _bar_initialized;
static uint64_t _prev_comp_runs;

static void render_bar(void)
{
    if (!_bar_canvas)
    {
        return;
    }

    uint32_t cols = _bar_canvas->w / FONT_CELL_W;
    char line[TOPBAR_LINE_MAX];

    /* read RTC */
    rtc_time_t t;
    rtc_read(&t);

    /* free RAM in bytes */
    uint64_t free_bytes = pmm_free_pages() * (uint64_t)PAGE_SIZE;

    /* CPU% */
    uint32_t cpu = pit_cpu_usage();

    /* compositor runs/s (timer fires every 500ms, so multiply delta by 2) */
    uint64_t comp_runs = compositor_stat_runs();
    uint32_t comp_rps = (uint32_t)(comp_runs - _prev_comp_runs) * 2;
    _prev_comp_runs = comp_runs;

    /* uptime */
    unsigned long up = pit_get_uptime_secs();
    unsigned long h  = up / SECS_PER_HOUR;
    unsigned long m  = (up % SECS_PER_HOUR) / SECS_PER_MINUTE;
    unsigned long s  = up % SECS_PER_MINUTE;

    int len = snprintf(line, sizeof(line),
        " %04u-%02u-%02u %02u:%02u:%02u"
        "  |  %llu bytes free"
        "  |  CPU %u%%"
        "  |  comp %u/s"
        "  |  up %lu:%02lu:%02lu",
        t.year, t.month, t.day, t.hour, t.minute, t.second,
        (unsigned long long)free_bytes,
        cpu,
        comp_rps,
        h, m, s);

    /* pad to full width */
    while (len < (int)cols && len < (int)sizeof(line) - 1)
    {
        line[len++] = ' ';
    }
    line[len] = '\0';

    if (!_bar_initialized)
    {
        canvas_fill_rect(_bar_canvas, 0, 0, _bar_canvas->w, _bar_canvas->h, BAR_BG);
        _bar_initialized = 1;
    }

    int changed = 0;
    for (int i = 0; i < (int)cols && line[i]; i++)
    {
        if (_prev_line[i] == line[i])
        {
            continue;
        }

        canvas_glyph(_bar_canvas, (uint32_t)i, 0, (uint8_t)line[i], BAR_FG, BAR_BG);
        _prev_line[i] = line[i];
        changed = 1;
    }

    if (changed)
    {
        canvas_present(_bar_canvas);
    }
}

static task_t *_bar_task;

static void topbar_timer_cb(void *ctx)
{
    (void)ctx;
    if (_bar_task)
    {
        task_wake(_bar_task);
    }
}

void topbar_entry(void)
{
    _bar_task = task_current();

    uint16_t screen_w = con_get_screen_width();
    _bar_canvas = canvas_new(0, 0, screen_w, FONT_CELL_H, WM_TOPBAR_Z);

    timer_add(topbar_timer_cb, (0), 500, 0);

    for (;;)
    {
        render_bar();
        task_sleep();
    }
}
