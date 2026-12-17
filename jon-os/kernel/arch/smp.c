/*************************************************************************************//*
/
/ JON-STR 2026
/  - SMP subsystem: per-CPU state, AP startup, IPI
/  - BSP sets up its own cpu_t, then starts APs via INIT-SIPI-SIPI
/  - Each AP runs its own idle loop after initialization
/  - Per-CPU access via GS-base (IA32_GS_BASE MSR)
/
*//*************************************************************************************/

#include "arch/smp.h"
#include "arch/acpi.h"
#include "arch/apic.h"
#include "arch/idt.h"
#include "arch/gdt.h"
#include "arch/io.h"
#include "arch/asm.h"
#include "arch/mtrr.h"
#include "arch/pit.h"
#include "arch/vectors.h"
#include "task/task.h"
#include "stdlib/string.h"
#include "stdlib/stdlib.h"
#include "dbg.h"

/* ---- APIC register offsets for IPI ---- */

#define APIC_ICR_LO     0x300       /* Interrupt Command Register [31:0] */
#define APIC_ICR_HI     0x310       /* Interrupt Command Register [63:32] */

/* ICR delivery mode */
#define ICR_INIT            0x00000500
#define ICR_STARTUP          0x00000600
#define ICR_LEVEL_ASSERT    0x00004000
#define ICR_LEVEL_DEASSERT  0x00000000
#define ICR_TRIGGER_LEVEL   0x00008000

/* IA32_GS_BASE MSR */
#define IA32_GS_BASE    0xC0000101

/* ---- AP trampoline symbols (from objcopy --binary) ---- */

extern uint8_t _binary_ap_trampoline_bin_start[];
extern uint8_t _binary_ap_trampoline_bin_end[];

/* AP trampoline lives at this fixed address (below 1MB, page-aligned) */
#define AP_TRAMPOLINE_ADDR  0x8000
#define AP_DATA_BASE        0x8F00

/* Offsets into AP data block (must match ap_trampoline.asm) */
#define AP_DATA_PML4T   (AP_DATA_BASE + 0x00)
#define AP_DATA_STACK   (AP_DATA_BASE + 0x08)
#define AP_DATA_GDTR    (AP_DATA_BASE + 0x10)
#define AP_DATA_ENTRY   (AP_DATA_BASE + 0x1A)
#define AP_DATA_CPU     (AP_DATA_BASE + 0x22)
#define AP_DATA_IDTR    (AP_DATA_BASE + 0x2A)

/* per-AP stack size */
#define AP_STACK_SIZE   (64 * 1024)     /* 64KB per AP (idle loop only) */

/* AP startup timeout */
#define SMP_AP_TIMEOUT_MS   200


/* ---- per-CPU state ---- */

static cpu_t _cpus[ACPI_MAX_CPUS];
static uint8_t _cpu_count = 0;
static volatile uint8_t _aps_started = 0;
volatile uint8_t g_smp_ready = 0;


/* ---- APIC MMIO helpers (using base from ACPI) ---- */

static volatile uint32_t *_lapic_base = (0);

static uint32_t _lapic_read(uint32_t reg)
{
    return _lapic_base[reg / 4];
}

static void _lapic_write(uint32_t reg, uint32_t val)
{
    _lapic_base[reg / 4] = val;
}

static void _lapic_wait_icr_idle(void)
{
    while (_lapic_read(APIC_ICR_LO) & (1 << 12))
    {
        __asm__ volatile("pause");
    }
}


/* ---- IPI reschedule handler ---- */

void _ipi_reschedule_handler(registers_t *r)
{
    (void)r;
    /* The reschedule IPI just forces a return from HLT in the idle loop.
       The PIT handler or explicit yield will do the actual context switch.
       Just ACK the interrupt. */
}


/* ---- AP C entry point ---- */

static void _ap_idle_loop(void);

void smp_ap_entry(cpu_t *cpu)
{
    /* Mirror BSP's PAT / MTRR configuration on this AP. */
    mtrr_sync_ap();

    /* set up this AP's LAPIC */
    /* enable APIC via SIVR */
    _lapic_write(0x0F0, 0x100 | APIC_SPURIOUS_VECTOR);  /* SIVR: enable + spurious vec */

    /* mark started */
    __atomic_store_n(&cpu->started, 1, __ATOMIC_RELEASE);

    /* AP enters its idle loop */
    _ap_idle_loop();
}

static void _ap_idle_loop(void)
{
    cpu_t *cpu = smp_this_cpu();

    for (;;)
    {
        cpu_cli();
        if (__atomic_load_n(&cpu->jobs.tail, __ATOMIC_RELAXED) ==
            __atomic_load_n(&cpu->jobs.head, __ATOMIC_ACQUIRE))
        {
            __asm__ volatile("sti\n\thlt" ::: "memory");
            continue;
        }
        cpu_sti();
        job_poll(cpu->cpu_index);
    }
}


/* ---- set GS-base for BSP ---- */

static void _set_gs_base(cpu_t *cpu)
{
    uint64_t addr = (uint64_t)(uintptr_t)cpu;
    wrmsr(IA32_GS_BASE, addr);
}


/* ---- start one AP ---- */

static void _start_ap(uint8_t apic_id, cpu_t *cpu)
{
    /* allocate AP stack */
    uint8_t *stack = (uint8_t *)malloc(AP_STACK_SIZE);

    if (!stack)
    {
        dbg_serial("SMP:AP stack alloc failed apic=");
        dbg_hex32(apic_id);
        dbg_serial("\r\n");
        return;
    }

    uint64_t stack_top = (uint64_t)(uintptr_t)stack + AP_STACK_SIZE;

    /* fill AP data block */
    uint64_t cr3;
    __asm__ volatile("mov %0, cr3" : "=r"(cr3));

    *(volatile uint64_t *)AP_DATA_PML4T = cr3;
    *(volatile uint64_t *)AP_DATA_STACK = stack_top;
    *(volatile uint64_t *)AP_DATA_ENTRY = (uint64_t)(uintptr_t)smp_ap_entry;
    *(volatile uint64_t *)AP_DATA_CPU   = (uint64_t)(uintptr_t)cpu;

    /* copy BSP's GDTR to AP data block */
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) gdtr;
    __asm__ volatile("sgdt %0" : "=m"(gdtr));
    memcpy((void *)AP_DATA_GDTR, &gdtr, sizeof(gdtr));

    /* copy BSP's IDTR to AP data block */
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) idtr;
    __asm__ volatile("sidt %0" : "=m"(idtr));
    memcpy((void *)AP_DATA_IDTR, &idtr, sizeof(idtr));

    /* INIT IPI */
    _lapic_wait_icr_idle();
    _lapic_write(APIC_ICR_HI, (uint32_t)apic_id << 24);
    _lapic_write(APIC_ICR_LO, ICR_INIT | ICR_LEVEL_ASSERT | ICR_TRIGGER_LEVEL);
    _lapic_wait_icr_idle();
    pit_sleep_ms(10);

    /* deassert INIT */
    _lapic_wait_icr_idle();
    _lapic_write(APIC_ICR_HI, (uint32_t)apic_id << 24);
    _lapic_write(APIC_ICR_LO, ICR_INIT | ICR_LEVEL_DEASSERT | ICR_TRIGGER_LEVEL);
    _lapic_wait_icr_idle();
    pit_sleep_ms(10);

    /* send SIPI x2 (startup IPI) -- vector = trampoline page (0x8000 / 4096 = 8) */
    uint8_t sipi_vector = (uint8_t)(AP_TRAMPOLINE_ADDR / 4096);

    for (int attempt = 0; attempt < 2; attempt++)
    {
        _lapic_wait_icr_idle();
        _lapic_write(APIC_ICR_HI, (uint32_t)apic_id << 24);
        _lapic_write(APIC_ICR_LO, ICR_STARTUP | sipi_vector);
        _lapic_wait_icr_idle();
        pit_sleep_ms(1);
    }
}


/* ---- install IPI reschedule stub ---- */

typedef void (*_ipi_stub_t)(void);
extern _ipi_stub_t irq_stub_table[NUM_IRQ_STUBS];

static void _install_ipi_vector(void)
{
    idt_set_gate(SMP_RESCHEDULE_VECTOR,
                 (uint64_t)irq_stub_table[NUM_PIC_IRQS + 2],
                 GDT64_CODE_SEG,
                 IDT_GATE_INT64);
}


/* ---- public API ---- */

void smp_init(void)
{
    const acpi_info_t *info = acpi_get_info();

    if (!info || info->cpu_count == 0)
    {
        /* no ACPI or no CPUs found -- single-CPU fallback */
        dbg_serial("SMP:SINGLE CPU MODE\r\n");

        memset(&_cpus[0], 0, sizeof(cpu_t));
        _cpus[0].self = &_cpus[0];
        _cpus[0].cpu_index = 0;
        _cpus[0].started = 1;
        _cpus[0].current = task_current();
        _cpu_count = 1;

        _set_gs_base(&_cpus[0]);
        __atomic_store_n(&g_smp_ready, 1, __ATOMIC_RELEASE);
        return;
    }

    /* get LAPIC base from ACPI info */
    _lapic_base = (volatile uint32_t *)(uintptr_t)info->lapic_addr;

    /* sort CPUs: BSP first, then APs in APIC ID order */
    _cpu_count = 0;

    /* BSP first */
    for (uint8_t i = 0; i < info->cpu_count; i++)
    {
        if (info->cpus[i].is_bsp)
        {
            memset(&_cpus[0], 0, sizeof(cpu_t));
            _cpus[0].self = &_cpus[0];
            _cpus[0].apic_id = info->cpus[i].apic_id;
            _cpus[0].cpu_index = 0;
            _cpus[0].started = 1;
            _cpus[0].current = task_current();
            _cpu_count = 1;
            break;
        }
    }

    if (_cpu_count == 0)
    {
        /* no BSP found in MADT -- shouldn't happen */
        dbg_serial("SMP:NO BSP IN MADT\r\n");
        return;
    }

    /* set BSP GS-base */
    _set_gs_base(&_cpus[0]);
    __atomic_store_n(&g_smp_ready, 1, __ATOMIC_RELEASE);

    /* add APs */
    for (uint8_t i = 0; i < info->cpu_count && _cpu_count < ACPI_MAX_CPUS; i++)
    {
        if (info->cpus[i].is_bsp)
        {
            continue;
        }

        uint8_t idx = _cpu_count;
        memset(&_cpus[idx], 0, sizeof(cpu_t));
        _cpus[idx].self = &_cpus[idx];
        _cpus[idx].apic_id = info->cpus[i].apic_id;
        _cpus[idx].cpu_index = idx;
        _cpus[idx].started = 0;
        _cpu_count++;
    }

    /* install IPI reschedule vector */
    _install_ipi_vector();

    /* copy AP trampoline to low memory */
    uint32_t tramp_size = (uint32_t)((uintptr_t)_binary_ap_trampoline_bin_end - (uintptr_t)_binary_ap_trampoline_bin_start);

    if (tramp_size > 0x0F00)
    {
        dbg_serial("SMP:TRAMPOLINE TOO LARGE\r\n");
        return;
    }

    memcpy((void *)(uintptr_t)AP_TRAMPOLINE_ADDR, _binary_ap_trampoline_bin_start, tramp_size);

    /* start each AP */
    for (uint8_t i = 1; i < _cpu_count; i++)
    {
        _start_ap(_cpus[i].apic_id, &_cpus[i]);

        /* busy-wait for AP to set started flag */
        {
            unsigned long start = pit_get_uptime_ms();
            while (!pit_deadline_reached(start, SMP_AP_TIMEOUT_MS))
            {
                if (__atomic_load_n(&_cpus[i].started, __ATOMIC_ACQUIRE))
                {
                    break;
                }
                __asm__ volatile("pause");
            }
        }

        if (__atomic_load_n(&_cpus[i].started, __ATOMIC_ACQUIRE))
        {
            _aps_started++;
        }
        else
        {
            dbg_serial("SMP:AP TIMEOUT cpu_index=");
            dbg_hex32(i);
            dbg_serial("\r\n");
        }
    }

    dbg_serial("SMP:OK cpus=");
    dbg_hex32(1 + _aps_started);
    dbg_serial("/");
    dbg_hex32(_cpu_count);
    dbg_serial("\r\n");
}

cpu_t *smp_get_cpu(uint8_t index)
{
    if (index < _cpu_count)
    {
        return &_cpus[index];
    }

    return (0);
}

void smp_send_ipi(uint8_t target_apic_id, uint8_t vector)
{
    if (!_lapic_base)
    {
        return;
    }

    /* wait for ICR to be idle */
    _lapic_wait_icr_idle();

    _lapic_write(APIC_ICR_HI, (uint32_t)target_apic_id << 24);
    _lapic_write(APIC_ICR_LO, (uint32_t)vector);        /* fixed delivery mode */
}

void smp_reschedule(uint8_t cpu_index)
{
    if (cpu_index >= _cpu_count)
    {
        return;
    }

    /* don't IPI yourself -- just yield */
    cpu_t *self = smp_this_cpu();

    if (self && self->cpu_index == cpu_index)
    {
        task_yield();
        return;
    }

    smp_send_ipi(_cpus[cpu_index].apic_id, SMP_RESCHEDULE_VECTOR);
}
