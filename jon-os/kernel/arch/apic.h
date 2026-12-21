/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Local APIC timer driver
/  - Detection via CPUID + MSR, calibration against PIT
/  - Per-core, high-precision timer -- ready for SMP scheduler
/
*//*************************************************************************************/

#ifndef APIC_H
#define APIC_H

#include <stdbool.h>
#include <stdint.h>

int      apic_available(void);
void     apic_init(void);
void     apic_set_base(uint64_t phys_addr);
void     apic_enable_ap(void);
void     apic_send_icr(uint32_t apic_id, uint32_t icr_lo, bool wait_delivery);
void     apic_eoi(void);
uint32_t apic_timer_ticks_per_ms(void);
uint32_t apic_get_ticks(void);
void     apic_timer_start(uint32_t ms, int periodic);
void     apic_timer_stop(void);

#endif /* APIC_H */
