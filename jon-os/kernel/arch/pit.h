#ifndef PIT_H
#define PIT_H

#include <stdint.h>

/* PIT crystal oscillator frequency (Hz) -- shared with speaker.c */
#define PIT_BASE_FREQ   1193180

/* Maximum number of concurrent software timers */
#define PIT_MAX_TIMERS  16

/* ---- basic PIT ---- */

void          pit_init(int hz);
unsigned long pit_get_ticks(void);
unsigned long pit_get_hz(void);
unsigned long pit_get_uptime_secs(void);
unsigned long pit_get_uptime_ms(void);
void          pit_wait(unsigned long ticks);
void          pit_sleep_ms(unsigned long ms);

/* ---- CPU usage ---- */

uint32_t      pit_cpu_usage(void);       /* 0-100%, sampled once per second */
void          pit_cpu_tick(void);        /* per-tick accounting, called from APIC timer */

/* ---- high-resolution timestamp ---- */

uint16_t      pit_read_counter(void);
uint16_t      pit_get_divisor(void);
void          pit_set_calibration_mode(void);
void          pit_restore_periodic_mode(void);
uint64_t      pit_timestamp_us(void);
void          pit_set_tsc_calibration(uint64_t tsc_base, uint64_t tsc_per_ms);

/* ---- software timers ---- */

typedef void (*timer_callback_t)(void *ctx);

int           timer_add(timer_callback_t cb, void *ctx, uint32_t interval_ms, int oneshot);
void          timer_remove(int id);
void          timer_remove_ctx(timer_callback_t cb, void *ctx);
void          timer_remove_for_task(uint32_t task_id);
int           timer_active_count(void);
unsigned long timer_nearest_ms(void);

/* ---- tickless idle ---- */

void          pit_enter_idle(void);
void          pit_exit_idle(void);

/* ---- deadline helper for busy-wait loops ---- */

static inline int pit_deadline_reached(unsigned long start_ms, unsigned long timeout_ms)
{
    return (pit_get_uptime_ms() - start_ms) >= timeout_ms;
}

#endif /* PIT_H */
