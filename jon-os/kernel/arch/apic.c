/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Local APIC timer driver
/  - Detect APIC via CPUID, enable via MSR 0x1B
/  - Calibrate APIC timer against PIT (10ms sample)
/  - APIC timer fires on vector 48 (IRQ 16 in extended handler table)
/  - Owns preemptive scheduling (100 ms quantum) and per-task CPU accounting
/
*//*************************************************************************************/

#include "arch/apic.h"
#include "arch/io.h"
#include "arch/idt.h"
#include "arch/pit.h"
#include "arch/asm.h"
#include "arch/vectors.h"
#include "task/task.h"
#include "video/console.h"
#include "dbg.h"

#define IA32_APIC_BASE_MSR  0x1B

/* APIC register offsets (byte offsets from APIC base) */
#define APIC_ID             0x020
#define APIC_VER            0x030
#define APIC_TPR            0x080
#define APIC_EOI            0x0B0
#define APIC_SIVR           0x0F0
#define APIC_ICR_LO         0x300
#define APIC_ICR_HI         0x310
#define APIC_LVT_TIMER      0x320
#define APIC_TIMER_INIT     0x380
#define APIC_TIMER_CUR      0x390
#define APIC_TIMER_DIV      0x3E0

/* ICR bits */
#define APIC_ICR_PENDING    (1 << 12)

/* LVT timer bits */
#define LVT_MASKED          (1 << 16)
#define LVT_PERIODIC        (1 << 17)

/* CPUID feature detection */
#define CPUID_FEATURE_APIC      (1 << 9)    /* EDX bit 9 from leaf 1 */

/* MSR bits */
#define APIC_BASE_MASK          0xFFFFFFFFFFFFF000ULL
#define APIC_GLOBAL_ENABLE      (1 << 11)

/* SIVR = enable bit (bit 8) + spurious vector */
#define APIC_SIVR_ENABLE        (1 << 8)

/* Calibration */
#define APIC_CALIBRATION_MS     25

/* Divide configuration: divide by 16 */
#define DIV_16              0x03


static volatile uint32_t *apic_base;
static uint32_t ticks_per_ms;
static int apic_present = 0;
static uint32_t apic_tick_count;          /* monotonic 10 ms tick for preempt scheduling */
static uint32_t apic_period_ms = 10;      /* configured LAPIC periodic interval (ms) */
static uint32_t apic_sub_ms;              /* accumulated ms toward 10 ms cadence */

#define APIC_PREEMPT_TICKS  10            /* forced yield every 10 ticks (100 ms at 10 ms period) */


/* ---- MMIO helpers ---- */

static uint32_t apic_read(uint32_t reg)
{
    return apic_base[reg / 4];
}

static void apic_write(uint32_t reg, uint32_t val)
{
    apic_base[reg / 4] = val;
}

static void apic_wait_icr_idle(void)
{
    while (apic_read(APIC_ICR_LO) & APIC_ICR_PENDING)
    {
        __asm__ volatile("pause");
    }
}


/* ---- public API ---- */

int apic_available(void)
{
    return apic_present;
}

void apic_set_base(uint64_t phys_addr)
{
    if (phys_addr != 0)
    {
        apic_base = (volatile uint32_t *)(uintptr_t)phys_addr;
    }
}

void apic_enable_ap(void)
{
    if (apic_base)
    {
        apic_write(APIC_SIVR, APIC_SIVR_ENABLE | APIC_SPURIOUS_VECTOR);
    }
}

void apic_send_icr(uint32_t apic_id, uint32_t icr_lo, bool wait_delivery)
{
    if (!apic_base)
    {
        return;
    }

    apic_wait_icr_idle();
    apic_write(APIC_ICR_HI, apic_id << 24);
    apic_write(APIC_ICR_LO, icr_lo);
    if (wait_delivery)
    {
        apic_wait_icr_idle();
    }
}

void apic_eoi(void)
{
    if (apic_base)
    {
        apic_write(APIC_EOI, 0);
    }
}

uint32_t apic_timer_ticks_per_ms(void)
{
    return ticks_per_ms;
}

uint32_t apic_get_ticks(void)
{
    return apic_tick_count;
}


/* ---- APIC timer interrupt handler ---- */
/* Registered as IRQ 16 (vector 48).
   Handles per-task CPU accounting and preemptive scheduling. */

static void apic_timer_handler(registers_t *r)
{
    (void) r;

    /* Wake TSC-timed sleepers at full LAPIC cadence (2 ms) so 60 FPS sleeps
       stay exact even when WHPX suppresses legacy 8259A PIT IRQ 0. */
    task_check_sleepers();

    apic_sub_ms += apic_period_ms;
    if (apic_sub_ms >= 10)
    {
        apic_sub_ms -= 10;
        pit_cpu_tick();
        apic_tick_count++;
        con_tick();
        if (task_has_ready_other())
        {
            g_jit_resched = 1;
            task_set_jit_poll(1);
        }
    }
}


/* ---- init: detect, enable, calibrate ---- */

void apic_init(void)
{
    /* CPUID leaf 1 -- check EDX bit 9 (APIC on-chip) */
    uint32_t edx = 0;
    cpu_cpuid(1, 0, (0), (0), (0), &edx);

    if (!(edx & CPUID_FEATURE_APIC))
    {
        dbg_serial("APIC:NOT PRESENT\r\n");
        return;
    }

    /* Read APIC base address from MSR */
    uint64_t msr = rdmsr(IA32_APIC_BASE_MSR);
    uint64_t phys = msr & APIC_BASE_MASK;

    /* Enable APIC globally if not already */
    if (!(msr & APIC_GLOBAL_ENABLE))
    {
        wrmsr(IA32_APIC_BASE_MSR, msr | APIC_GLOBAL_ENABLE);
    }

    apic_base = (volatile uint32_t *)(uintptr_t)phys;

    /* ---- Calibrate APIC timer against PIT ----
       Use a polling loop that reads the PIT counter directly via port I/O.
       This avoids depending on PIT IRQ 0 delivery, which fails under WHPX
       because the hypervisor's LAPIC suppresses 8259A PIC interrupts. */

    /* Set divide = 16, mask LVT, calibrate with IF=0 and PIT reload 65536 (Mode 2)
       against 1.19318 MHz oscillator ticks -- zero dependence on PIC IRQ0 (WHPX-safe). */
    apic_write(APIC_TIMER_DIV, DIV_16);
    apic_write(APIC_LVT_TIMER, LVT_MASKED | APIC_TIMER_VECTOR);

    uint64_t cal_flags = cpu_save_cli();
    pit_set_calibration_mode();

    uint32_t target_pit_ticks = (uint32_t)((uint64_t)PIT_BASE_FREQ * APIC_CALIBRATION_MS / 1000ULL);
    uint32_t accumulated = 0;
    uint16_t prev = pit_read_counter();
    apic_write(APIC_TIMER_INIT, 0xFFFFFFFF);
    uint64_t tsc_start = cpu_rdtsc();

    while (accumulated < target_pit_ticks)
    {
        __asm__ volatile("pause");
        uint16_t cur = pit_read_counter();
        if (cur <= prev)
        {
            accumulated += (uint32_t)(prev - cur);
        }
        else
        {
            accumulated += (uint32_t)prev + (65536U - (uint32_t)cur);
        }
        prev = cur;
    }

    uint64_t tsc_end = cpu_rdtsc();
    uint32_t cur_apic = apic_read(APIC_TIMER_CUR);
    uint32_t elapsed = 0xFFFFFFFFU - cur_apic;

    /* Stop the timer */
    apic_write(APIC_LVT_TIMER, LVT_MASKED | APIC_TIMER_VECTOR);

    pit_restore_periodic_mode();
    cpu_restore_flags(cal_flags);

    uint64_t tsc_per_ms = accumulated
        ? ((tsc_end - tsc_start) * (uint64_t)PIT_BASE_FREQ) / ((uint64_t)accumulated * 1000ULL)
        : 0;
    if (tsc_per_ms > 0)
    {
        pit_set_tsc_calibration(tsc_end, tsc_per_ms);
    }

    ticks_per_ms = accumulated
        ? (uint32_t)(((uint64_t)elapsed * (uint64_t)PIT_BASE_FREQ) / ((uint64_t)accumulated * 1000ULL))
        : (elapsed / APIC_CALIBRATION_MS);
    if (ticks_per_ms == 0)
    {
        ticks_per_ms = 1;
    }
    apic_present = 1;

    /* NOW enable APIC via Spurious Interrupt Vector Register:
       bit 8 = APIC enable, bits 0-7 = spurious vector (0xFF) */
    apic_write(APIC_SIVR, APIC_SIVR_ENABLE | APIC_SPURIOUS_VECTOR);

    /* Install APIC timer handler at IRQ 16 (vector 48) */
    irq_install_handler(16, apic_timer_handler);

    dbg_serial("APIC:OK ticks/ms=");
    dbg_hex32(ticks_per_ms);
    dbg_serial(" base=");
    dbg_hex32((uint32_t)phys);
    dbg_serial("\r\n");
}


/* ---- start / stop APIC timer ---- */

void apic_timer_start(uint32_t ms, int periodic)
{
    if (!apic_present)
    {
        return;
    }

    apic_period_ms = (ms > 0) ? ms : 1;
    apic_sub_ms    = 0;

    uint32_t count = ticks_per_ms * apic_period_ms;
    uint32_t lvt   = APIC_TIMER_VECTOR;

    if (periodic)
    {
        lvt |= LVT_PERIODIC;
    }

    apic_write(APIC_TIMER_DIV, DIV_16);
    apic_write(APIC_LVT_TIMER, lvt);
    apic_write(APIC_TIMER_INIT, count);
}

void apic_timer_stop(void)
{
    if (!apic_present)
    {
        return;
    }

    apic_write(APIC_LVT_TIMER, LVT_MASKED);
}
