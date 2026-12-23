/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - PIT (Programmable Interval Timer) -- channel 0, IRQ 0
/  - Software timer callbacks (16-slot pool, dispatched from handler)
/  - High-resolution timestamps via counter latch (~838 ns resolution)
/  - Tickless idle -- one-shot PIT mode when idle to reduce interrupts
/
*//*************************************************************************************/

#include "arch/pit.h"
#include "arch/idt.h"
#include "arch/io.h"
#include "arch/asm.h"
#include "dbg.h"
#include "video/cursor.h"
#include "stdlib/string.h"
#include "task/task.h"
#include "drivers/mouse.h"
#include "drivers/ps2.h"
#include "drivers/xhci.h"

#define PIT_CHANNEL0    0x40        /* data port for channel 0                  */
#define PIT_CMD         0x43        /* command / mode register                  */

/* Command bytes: channel 0, lobyte/hibyte, binary                              */
#define PIT_MODE2       0x34        /* mode 2 -- rate generator (periodic)       */
#define PIT_MODE0       0x30        /* mode 0 -- interrupt on terminal count     */
#define PIT_LATCH_CH0   0x00        /* latch channel 0 counter (read current)   */

#define PIT_MAX_HZ      5000        /* safety cap for pit_init()                */
#define PIT_MIN_HZ      19          /* minimum: PIT_BASE_FREQ/19 fits uint16_t  */
#define IDLE_TASK_ID    0           /* kernel idle loop is always task 0        */

#define PIC1_CMD_PORT   0x20


/* ---- PIT channel 0 programming helper ---- */

static void pit_program_channel0(uint8_t mode, uint16_t divisor)
{
    outb(PIT_CMD, mode);
    outb(PIT_CHANNEL0, (uint8_t)(divisor & 0xFF));
    outb(PIT_CHANNEL0, (uint8_t)((divisor >> 8) & 0xFF));
}


/* ---- core state ---- */

static volatile unsigned long pit_ticks = 0;
static unsigned long pit_hz = 100;
static uint16_t pit_divisor;


/* ---- CPU idle tracking ---- */

#define CPU_SAMPLE_WINDOW  100          /* ticks per window (1 sec at 100 Hz) */

static volatile uint32_t idle_tick_count = 0;
static volatile uint32_t total_tick_count = 0;
static volatile uint32_t cpu_usage_pct = 0;     /* 0-100, updated once per window */


/* ---- software timer pool ---- */

#define MAX_TIMERS PIT_MAX_TIMERS

typedef struct {
    timer_callback_t cb;
    void            *ctx;
    uint32_t         period;        /* reload value in ticks (0 = oneshot) */
    uint32_t         remaining;     /* ticks until next fire */
    uint32_t         owner_task_id;
    uint8_t          active;
} sw_timer_t;

static sw_timer_t sw_timers[MAX_TIMERS];

static void timer_tick(uint32_t elapsed)
{
    for (int i = 0; i < MAX_TIMERS; i++)
    {
        if (!sw_timers[i].active)
        {
            continue;
        }

        if (sw_timers[i].remaining <= elapsed)
        {
            timer_callback_t cb  = sw_timers[i].cb;
            void            *ctx = sw_timers[i].ctx;

            if (sw_timers[i].period > 0)
            {
                sw_timers[i].remaining = sw_timers[i].period;
            }
            else
            {
                sw_timers[i].active        = 0; /* oneshot -- done */
                sw_timers[i].owner_task_id = 0;
            }

            /* fire callback after updating slot state so cb can safely re-arm/remove */
            if (cb)
            {
                cb(ctx);
            }
        }
        else
        {
            sw_timers[i].remaining -= elapsed;
        }
    }
}

static uint32_t timer_nearest_ticks(void)
{
    uint32_t min = 0xFFFFFFFF;

    for (int i = 0; i < MAX_TIMERS; i++)
    {
        if (sw_timers[i].active && sw_timers[i].remaining < min)
        {
            min = sw_timers[i].remaining;
        }
    }

    return min;
}


/* ---- tickless idle state ---- */

static volatile int tickless_active   = 0;
static volatile int idle_engaged      = 0;
static uint32_t     idle_ticks_programmed;


/* ---- per-tick CPU accounting (called from APIC timer handler) ---- */

void pit_cpu_tick(void)
{
    task_t *cur = task_current();
    total_tick_count++;

    if (cur)
    {
        cur->runtime_ticks++;
        if (cur->spinning)
        {
            cur->spin_ticks++;
        }
    }

    if (cur && (cur->id == IDLE_TASK_ID || cur->spinning))
    {
        idle_tick_count++;
    }

    if (total_tick_count >= CPU_SAMPLE_WINDOW)
    {
        cpu_usage_pct = 100 - (idle_tick_count * 100 / total_tick_count);
        idle_tick_count  = 0;
        total_tick_count = 0;
    }
}


/* ---- PIT handler (IRQ 0) ---- */

static unsigned long _pit_poll_acc = 0;
static unsigned long _pit_watchdog_acc = 0;

static void pit_handler(registers_t *r)
{
    (void) r;

    unsigned long elapsed = 1;
    if (tickless_active)
    {
        /* one-shot fired -- account for the programmed interval and restore periodic Mode 2 */
        elapsed = idle_ticks_programmed;
        pit_ticks += elapsed;
        timer_tick(elapsed);
        tickless_active = 0;
        idle_engaged = 0;
        if (pit_divisor)
        {
            pit_program_channel0(PIT_MODE2, pit_divisor);
        }
    }
    else
    {
        pit_ticks++;
        timer_tick(1);
    }

    task_check_sleepers();

    unsigned long poll_div = (pit_hz >= 100) ? (pit_hz / 100) : 1;
    _pit_poll_acc += elapsed;
    if (_pit_poll_acc >= poll_div)
    {
        _pit_poll_acc %= poll_div;
        xhci_poll();
        if (mouse_irq_ready() && !mouse_probing())
        {
            ps2_drain(false);
        }
        cursor_update();
    }

    /* xHCI timeout watchdog -- check every ~1 second */
    _pit_watchdog_acc += elapsed;
    if (_pit_watchdog_acc >= pit_hz)
    {
        _pit_watchdog_acc %= pit_hz;
        xhci_check_timeouts();
    }
}


/* ---- init ---- */

void pit_init(int hz)
{
    if (hz < PIT_MIN_HZ || hz > PIT_MAX_HZ)
    {
        return;
    }

    pit_hz      = (unsigned long) hz;
    pit_divisor = (uint16_t) (PIT_BASE_FREQ / hz);

    memset(sw_timers, 0, sizeof(sw_timers));

    /* program channel 0 in mode 2 (rate generator -- periodic) */
    pit_program_channel0(PIT_MODE2, pit_divisor);

    irq_install_and_unmask(0, pit_handler);

    dbg_serial("PIT:OK\r\n");
}


/* ---- basic time queries ---- */

unsigned long pit_get_ticks(void)       
{ 
    return pit_ticks; 
}

unsigned long pit_get_hz(void)          
{ 
    return pit_hz; 
}

unsigned long pit_get_uptime_secs(void) 
{ 
    return pit_ticks / pit_hz; 
}

unsigned long pit_get_uptime_ms(void)   
{ 
    return (pit_ticks * 1000) / pit_hz; 
}

uint32_t pit_cpu_usage(void)       
{ 
    return cpu_usage_pct; 
}


/* ---- blocking delays ---- */

void pit_wait(unsigned long ticks)
{
    unsigned long target = pit_ticks + ticks;

    while (pit_ticks < target)
    {
        cpu_hlt();
    }
}

static uint64_t _tsc_base    = 0;
static uint64_t _tsc_base_us = 0;
static uint64_t _tsc_per_ms  = 0;

void pit_sleep_ms(unsigned long ms)
{
    if (ms == 0)
    {
        return;
    }

    if (_tsc_per_ms)
    {
        uint64_t start = pit_timestamp_us();
        uint64_t wait_us = (uint64_t)ms * 1000ULL;
        while ((pit_timestamp_us() - start) < wait_us)
        {
            __asm__ volatile("pause");
        }
        return;
    }

    /* Pre-TSC fallback: polling PIT counter under cli per read. Works even if IRQ0 is masked. */
    uint64_t target_ticks = (uint64_t)ms * PIT_BASE_FREQ / 1000ULL;
    uint64_t accumulated  = 0;
    uint64_t flags        = cpu_save_cli();
    uint16_t last         = pit_read_counter();
    cpu_restore_flags(flags);

    while (accumulated < target_ticks)
    {
        flags = cpu_save_cli();
        uint16_t now = pit_read_counter();
        cpu_restore_flags(flags);

        if (now <= last)
        {
            accumulated += (uint64_t)(last - now);
        }
        else
        {
            uint32_t reload = pit_divisor ? (uint32_t)pit_divisor : 65536U;
            accumulated += (uint64_t)last + (uint64_t)(reload - now);
        }

        last = now;
        __asm__ volatile("pause");
    }
}


/* ---- high-resolution timestamp ---- */

uint16_t pit_read_counter(void)
{
    /* latch channel 0: command bits = 00 00 00 00 (channel 0, latch) */
    outb(PIT_CMD, PIT_LATCH_CH0);
    uint8_t lo = inb(PIT_CHANNEL0);
    uint8_t hi = inb(PIT_CHANNEL0);

    return (uint16_t)((hi << 8) | lo);
}

uint16_t pit_get_divisor(void)
{
    return pit_divisor;
}

void pit_set_calibration_mode(void)
{
    /* Reload 0 = 65536 oscillator counts (~54.925 ms) so a 25 ms calibration wraps at most once */
    pit_program_channel0(PIT_MODE2, 0);
}

void pit_restore_periodic_mode(void)
{
    if (pit_divisor)
    {
        pit_program_channel0(PIT_MODE2, pit_divisor);
    }
}

static uint64_t _pit_timestamp_us_hw(void)
{
    /* disable interrupts for consistent tick + counter pair */
    uint64_t flags = cpu_save_cli();
    unsigned long ticks = pit_ticks;
    uint16_t counter = pit_read_counter();

    /* If IRQ0 is pending (PIC IRR bit 0) the PIT has already wrapped
       but pit_ticks hasn't been incremented yet.  Detect this by
       reading the PIC In-Service Register: send OCW3 "read IRR"
       command (0x0A) to PIC1, then read back.  Bit 0 = IRQ0 pending.
       Only compensate when the counter is near the reload value
       (i.e. just wrapped), to avoid double-counting a tick that
       is about to fire but hasn't wrapped yet. */
    outb(PIC1_CMD_PORT, 0x0A);  /* OCW3: read IRR */
    uint8_t irr = inb(PIC1_CMD_PORT);
    if ((irr & 0x01) && counter > (pit_divisor / 2))
    {
        ticks++;
    }

    cpu_restore_flags(flags);

    /* mode 2: counter counts down from (divisor - 1) to 0 */
    uint16_t div = pit_divisor ? pit_divisor : 65535;
    uint16_t elapsed_in_tick = (counter <= div) ? (div - counter) : 0;

    /* whole ticks -> us   +   sub-tick PIT counts -> us */
    uint64_t us = ((uint64_t)ticks * 1000000ULL) / pit_hz;
    us += ((uint64_t) elapsed_in_tick * 1000000ULL) / PIT_BASE_FREQ;

    return us;
}

void pit_set_tsc_calibration(uint64_t tsc_base, uint64_t tsc_per_ms)
{
    if (tsc_per_ms == 0)
    {
        return;
    }
    uint64_t flags = cpu_save_cli();
    _tsc_base_us = pit_ticks ? _pit_timestamp_us_hw() : 0;
    _tsc_base    = tsc_base;
    _tsc_per_ms  = tsc_per_ms;
    cpu_restore_flags(flags);
}

uint64_t pit_timestamp_us(void)
{
    if (_tsc_per_ms)
    {
        uint64_t delta    = cpu_rdtsc() - _tsc_base;
        uint64_t whole_ms = delta / _tsc_per_ms;
        uint64_t rem      = delta % _tsc_per_ms;
        return _tsc_base_us + whole_ms * 1000ULL + (rem * 1000ULL) / _tsc_per_ms;
    }

    return _pit_timestamp_us_hw();
}


/* ---- software timer API ---- */

int timer_add(timer_callback_t cb, void *ctx, uint32_t interval_ms, int oneshot)
{
    if (!cb)
    {
        return -1;
    }

    uint64_t flags = cpu_save_cli();

    for (int i = 0; i < MAX_TIMERS; i++)
    {
        if (!sw_timers[i].active)
        {
            uint32_t t = (uint32_t)(((uint64_t)interval_ms * (uint64_t)pit_hz) / 1000ULL);
            if (t == 0) 
            {
                t = 1;
            }

            task_t *cur = task_current();
            /* _sleep_timer_cb (called from task_sleep_us while sleep_deadline_us != 0) uses owner 0 */
            uint32_t owner_id = (cur && !(oneshot && cur->sleep_deadline_us != 0))
                              ? (uint32_t)cur->id
                              : 0;

            sw_timers[i].cb            = cb;
            sw_timers[i].ctx           = ctx;
            sw_timers[i].period        = oneshot ? 0 : t;
            sw_timers[i].remaining     = t;
            sw_timers[i].owner_task_id = owner_id;
            sw_timers[i].active        = 1;

            cpu_restore_flags(flags);
            return i;
        }
    }

    cpu_restore_flags(flags);
    return -1;      /* no free slot */
}

void timer_remove(int id)
{
    uint64_t flags = cpu_save_cli();

    if (id >= 0 && id < MAX_TIMERS)
    {
        sw_timers[id].active        = 0;
        sw_timers[id].owner_task_id = 0;
    }

    cpu_restore_flags(flags);
}

void timer_remove_ctx(timer_callback_t cb, void *ctx)
{
    uint64_t flags = cpu_save_cli();

    for (int i = 0; i < MAX_TIMERS; i++)
    {
        if (sw_timers[i].active && sw_timers[i].cb == cb && sw_timers[i].ctx == ctx)
        {
            sw_timers[i].active        = 0;
            sw_timers[i].owner_task_id = 0;
        }
    }

    cpu_restore_flags(flags);
}

void timer_remove_for_task(uint32_t task_id)
{
    if (task_id == 0)
    {
        return;
    }

    uint64_t flags = cpu_save_cli();

    for (int i = 0; i < MAX_TIMERS; i++)
    {
        if (sw_timers[i].active && sw_timers[i].owner_task_id == task_id)
        {
            sw_timers[i].active        = 0;
            sw_timers[i].owner_task_id = 0;
        }
    }

    cpu_restore_flags(flags);
}

int timer_active_count(void)
{
    int n = 0;

    for (int i = 0; i < MAX_TIMERS; i++)
    {
        if (sw_timers[i].active)
        {
            n++;
        }
    }

    return n;
}

unsigned long timer_nearest_ms(void)
{
    uint32_t t = timer_nearest_ticks();

    if (t == 0xFFFFFFFF)
    {
        return 0;
    }

    return (unsigned long)t * 1000 / pit_hz;
}


/* ---- tickless idle ---- */

void pit_enter_idle(void)
{
    uint64_t flags = cpu_save_cli();

    if (idle_engaged || pit_divisor == 0)
    {
        cpu_restore_flags(flags);
        return;
    }

    uint32_t nearest = timer_nearest_ticks();
    uint32_t max_ticks = 65535U / (uint32_t)pit_divisor;
    uint32_t target = (nearest > max_ticks) ? max_ticks : nearest;

    /* not worth the mode switch for ≤ 1 tick */
    if (target <= 1)
    {
        cpu_restore_flags(flags);
        return;
    }

    /* PIT countdown in oscillator ticks */
    uint32_t counts = target * (uint32_t)pit_divisor;

    idle_ticks_programmed = target;
    tickless_active       = 1;
    idle_engaged          = 1;

    /* switch to one-shot mode */
    pit_program_channel0(PIT_MODE0, (uint16_t)counts);
    cpu_restore_flags(flags);
}

void pit_exit_idle(void)
{
    uint64_t flags = cpu_save_cli();

    if (!idle_engaged)
    {
        cpu_restore_flags(flags);
        return;
    }

    if (tickless_active)
    {
        /* woken by non-timer interrupt -- account for partial elapsed time */
        uint16_t remaining    = pit_read_counter();
        uint32_t total_counts = idle_ticks_programmed * (uint32_t)pit_divisor;
        uint32_t elapsed      = (remaining <= total_counts) ? (total_counts - remaining) : 0;
        uint32_t elapsed_ticks = elapsed / (uint32_t)pit_divisor;

        pit_ticks += elapsed_ticks;
        timer_tick(elapsed_ticks);
        tickless_active = 0;
    }

    idle_engaged = 0;

    /* restore periodic mode 2 */
    pit_program_channel0(PIT_MODE2, pit_divisor);
    cpu_restore_flags(flags);
}
