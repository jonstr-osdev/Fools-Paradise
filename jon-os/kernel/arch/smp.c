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
#include "arch/asm.h"
#include "arch/mtrr.h"
#include "arch/pit.h"
#include "arch/vectors.h"
#include "task/task.h"
#include "stdlib/string.h"
#include "stdlib/stdlib.h"
#include "dbg.h"

/* ICR delivery mode */
#define ICR_INIT            0x00000500
#define ICR_STARTUP         0x00000600
#define ICR_LEVEL_ASSERT    0x00004000
#define ICR_LEVEL_DEASSERT  0x00000000
#define ICR_TRIGGER_LEVEL   0x00008000

/* IA32_GS_BASE MSR */
#define IA32_GS_BASE        0xC0000101

/* ---- AP trampoline symbols (from objcopy --binary) ---- */

extern uint8_t _binary_ap_trampoline_bin_start[];
extern uint8_t _binary_ap_trampoline_bin_end[];

/* AP trampoline lives at this fixed address (below 1MB, page-aligned) */
#define AP_TRAMPOLINE_ADDR  0x8000
#define AP_DATA_BASE        0x8F00

/* AP trampoline data block layout (must match ap_trampoline.asm) */
typedef struct
{
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) ap_desc_ptr_t;

typedef struct
{
    uint64_t      pml4t;    /* +0x00 */
    uint64_t      stack;    /* +0x08 */
    ap_desc_ptr_t gdtr;     /* +0x10 */
    uint64_t      entry;    /* +0x1A */
    uint64_t      cpu;      /* +0x22 */
    ap_desc_ptr_t idtr;     /* +0x2A */
} __attribute__((packed)) ap_trampoline_data_t;

_Static_assert(__builtin_offsetof(ap_trampoline_data_t, pml4t) == 0x00, "ap_trampoline_data_t.pml4t offset");
_Static_assert(__builtin_offsetof(ap_trampoline_data_t, stack) == 0x08, "ap_trampoline_data_t.stack offset");
_Static_assert(__builtin_offsetof(ap_trampoline_data_t, gdtr)  == 0x10, "ap_trampoline_data_t.gdtr offset");
_Static_assert(__builtin_offsetof(ap_trampoline_data_t, entry) == 0x1A, "ap_trampoline_data_t.entry offset");
_Static_assert(__builtin_offsetof(ap_trampoline_data_t, cpu)   == 0x22, "ap_trampoline_data_t.cpu offset");
_Static_assert(__builtin_offsetof(ap_trampoline_data_t, idtr)  == 0x2A, "ap_trampoline_data_t.idtr offset");
_Static_assert(sizeof(ap_trampoline_data_t) == 0x34, "ap_trampoline_data_t size");

/* per-AP stack size */
#define AP_STACK_SIZE   (64 * 1024)     /* 64KB per AP (idle loop only) */

/* AP startup timeout */
#define SMP_AP_TIMEOUT_MS   200


/* ---- per-CPU state ---- */

static cpu_t _cpus[ACPI_MAX_CPUS];
static uint8_t _cpu_count = 0;
static volatile uint8_t _aps_started = 0;
volatile uint8_t g_smp_ready = 0;

/* ---- CPU SIMD / XSAVE state ---- */
volatile uint8_t g_use_xsave = 0;
static uint8_t _feat_sse2  = 0;
static uint8_t _feat_sse41 = 0;
static uint8_t _feat_avx   = 0;
static uint8_t _feat_avx2  = 0;
static uint8_t _feat_fma   = 0;

static void _enable_xsave_avx(void)
{
    uint64_t cr4 = cpu_read_cr4();
    cr4 |= (1ULL << 18);    /* CR4.OSXSAVE */
    cpu_write_cr4(cr4);

    uint64_t xcr0 = cpu_xgetbv(0);
    xcr0 |= 7ULL;           /* x87 (bit 0) + SSE (bit 1) + AVX (bit 2) */
    cpu_xsetbv(0, xcr0);
}

void cpu_simd_init_bsp(void)
{
    uint32_t max_leaf = 0;
    uint32_t eax1 = 0, ebx1 = 0, ecx1 = 0, edx1 = 0;

    cpu_cpuid(0, 0, &max_leaf, (0), (0), (0));
    if (max_leaf >= 1)
    {
        cpu_cpuid(1, 0, &eax1, &ebx1, &ecx1, &edx1);
    }

    _feat_sse2  = (uint8_t)((edx1 >> 26) & 1u);
    _feat_sse41 = (uint8_t)((ecx1 >> 19) & 1u);

    uint8_t has_xsave = (uint8_t)((ecx1 >> 26) & 1u);
    uint8_t has_avx   = (uint8_t)((ecx1 >> 28) & 1u);
    uint8_t has_fma   = (uint8_t)((ecx1 >> 12) & 1u);

    g_use_xsave = 0;
    _feat_avx   = 0;
    _feat_avx2  = 0;
    _feat_fma   = 0;

    if (has_xsave && has_avx && max_leaf >= 0x0Du)
    {
        uint32_t x_eax = 0, x_ebx = 0, x_ecx = 0, x_edx = 0;
        cpu_cpuid(0x0Du, 0, &x_eax, &x_ebx, &x_ecx, &x_edx);
        if ((x_eax & 7u) == 7u)
        {
            _enable_xsave_avx();

            /* Re-read active XSAVE area size for enabled XCR0 mask */
            cpu_cpuid(0x0Du, 0, &x_eax, &x_ebx, &x_ecx, &x_edx);
            if (x_ebx <= TASK_FPU_AREA_SIZE)
            {
                g_use_xsave = 1;
                _feat_avx   = 1;
                _feat_fma   = has_fma;
                if (max_leaf >= 7)
                {
                    uint32_t eax7 = 0, ebx7 = 0, ecx7 = 0, edx7 = 0;
                    cpu_cpuid(7, 0, &eax7, &ebx7, &ecx7, &edx7);
                    _feat_avx2 = (uint8_t)((ebx7 >> 5) & 1u);
                }
            }
        }
    }

    dbg_serial("SIMD: sse2=");
    dbg_hex32(_feat_sse2);
    dbg_serial(" sse41=");
    dbg_hex32(_feat_sse41);
    dbg_serial(" avx=");
    dbg_hex32(_feat_avx);
    dbg_serial(" avx2=");
    dbg_hex32(_feat_avx2);
    dbg_serial(" fma=");
    dbg_hex32(_feat_fma);
    dbg_serial(" xsave=");
    dbg_hex32(g_use_xsave);
    dbg_serial("\r\n");
}

void cpu_simd_init_ap(void)
{
    if (!g_use_xsave)
    {
        return;
    }

    _enable_xsave_avx();
}

/* ---- Intel HWP / Enhanced SpeedStep CPU P-state boost (bare metal only) ---- */

#define MSR_PLATFORM_INFO        0x000000CEu
#define MSR_IA32_PERF_STATUS     0x00000198u
#define MSR_IA32_PERF_CTL        0x00000199u
#define MSR_IA32_MISC_ENABLE     0x000001A0u
#define MSR_IA32_ENERGY_PERF_BIAS 0x000001B0u
#define MSR_IA32_PM_ENABLE       0x00000770u
#define MSR_IA32_HWP_CAPABILITIES 0x00000771u
#define MSR_IA32_HWP_REQUEST     0x00000774u

static uint8_t  _pstate_mode = 0;    /* 0 = none/VM, 1 = HWP, 2 = EST */
static uint64_t _pstate_req  = 0;
static uint8_t  _pstate_epb  = 0;

static void _hwp_enable_pm(void)
{
    if ((cpu_rdmsr(MSR_IA32_PM_ENABLE) & 1ULL) == 0)
    {
        cpu_wrmsr(MSR_IA32_PM_ENABLE, 1ULL);
    }
}

static void _pstate_apply_current_cpu(void)
{
    if (_pstate_mode == 1)
    {
        _hwp_enable_pm();
        cpu_wrmsr(MSR_IA32_HWP_REQUEST, _pstate_req);
    }
    else if (_pstate_mode == 2)
    {
        uint64_t misc = cpu_rdmsr(MSR_IA32_MISC_ENABLE);
        if ((misc & (1ULL << 16)) == 0)
        {
            cpu_wrmsr(MSR_IA32_MISC_ENABLE, misc | (1ULL << 16));
        }
        cpu_wrmsr(MSR_IA32_PERF_CTL, _pstate_req);
    }
    if (_pstate_epb)
    {
        cpu_wrmsr(MSR_IA32_ENERGY_PERF_BIAS, 0ULL);
    }
}

void cpu_pstate_init_bsp(void)
{
    _pstate_mode = 0;
    _pstate_req  = 0;
    _pstate_epb  = 0;

    uint32_t max_leaf = 0, ebx0 = 0, ecx0 = 0, edx0 = 0;
    cpu_cpuid(0, 0, &max_leaf, &ebx0, &ecx0, &edx0);
    if (ebx0 != 0x756E6547u || edx0 != 0x49656E69u || ecx0 != 0x6C65746Eu)
    {
        return; /* non-Intel CPU */
    }
    if (max_leaf < 1)
    {
        return;
    }

    uint32_t eax1 = 0, ebx1 = 0, ecx1 = 0, edx1 = 0;
    cpu_cpuid(1, 0, &eax1, &ebx1, &ecx1, &edx1);
    if ((ecx1 & (1u << 31)) != 0)
    {
        return; /* running under a hypervisor (QEMU/KVM/WHPX) -- skip P-state MSRs */
    }

    uint32_t eax6 = 0, ebx6 = 0, ecx6 = 0, edx6 = 0;
    if (max_leaf >= 6)
    {
        cpu_cpuid(6, 0, &eax6, &ebx6, &ecx6, &edx6);
    }

    if (max_leaf >= 6 && (ecx6 & (1u << 3)) != 0)
    {
        _pstate_epb = 1;
    }

    /* Prefer Intel Hardware P-States (HWP, Skylake+) */
    if (max_leaf >= 6 && (eax6 & (1u << 7)) != 0)
    {
        _hwp_enable_pm();
        uint64_t caps    = cpu_rdmsr(MSR_IA32_HWP_CAPABILITIES);
        uint8_t  highest = (uint8_t)(caps & 0xFFu);
        uint8_t  guar    = (uint8_t)((caps >> 8) & 0xFFu);
        uint8_t  lowest  = (uint8_t)((caps >> 24) & 0xFFu);
        if (highest > 0 && highest >= lowest)
        {
            uint8_t min_p = (guar >= lowest && guar <= highest) ? guar : lowest;
            /* min=guaranteed, max=highest turbo, desired=0 (autonomous), EPP=0 (performance) */
            _pstate_mode = 1;
            _pstate_req  = (uint64_t)min_p | ((uint64_t)highest << 8);
            _pstate_apply_current_cpu();

            uint32_t cur_mhz = (uint32_t)((cpu_rdmsr(MSR_IA32_PERF_STATUS) >> 8) & 0xFFu) * 100u;
            dbg_serial("CPU:PSTATE HWP min=");
            dbg_hex32(min_p);
            dbg_serial(" max=");
            dbg_hex32(highest);
            dbg_serial(" mhz=");
            dbg_hex32(cur_mhz);
            dbg_serial("\r\n");
            return;
        }
    }

    /* Fallback: Enhanced Intel SpeedStep (EST) */
    if ((ecx1 & (1u << 7)) != 0)
    {
        uint8_t max_ratio = (uint8_t)((cpu_rdmsr(MSR_PLATFORM_INFO) >> 8) & 0xFFu);
        if (max_ratio >= 8 && max_ratio <= 60)
        {
            _pstate_mode = 2;
            _pstate_req  = (uint64_t)max_ratio << 8;
            _pstate_apply_current_cpu();

            uint32_t cur_mhz = (uint32_t)((cpu_rdmsr(MSR_IA32_PERF_STATUS) >> 8) & 0xFFu) * 100u;
            dbg_serial("CPU:PSTATE EST ratio=");
            dbg_hex32(max_ratio);
            dbg_serial(" mhz=");
            dbg_hex32(cur_mhz);
            dbg_serial("\r\n");
        }
    }
}

void cpu_pstate_init_ap(void)
{
    if (_pstate_mode != 0 || _pstate_epb != 0)
    {
        _pstate_apply_current_cpu();
    }
}

int cpu_has_sse2(void)
{
    return (int)_feat_sse2;
}

int cpu_has_sse41(void)
{
    return (int)_feat_sse41;
}

int cpu_has_avx(void)
{
    return (int)_feat_avx;
}

int cpu_has_avx2(void)
{
    return (int)_feat_avx2;
}

int cpu_has_fma(void)
{
    return (int)_feat_fma;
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
    /* Mirror BSP's XSAVE/AVX, P-state turbo, and PAT/MTRR configuration on this AP. */
    cpu_simd_init_ap();
    cpu_pstate_init_ap();
    mtrr_sync_ap();

    /* enable this AP's LAPIC via SIVR */
    apic_enable_ap();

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
    cpu_wrmsr(IA32_GS_BASE, addr);
}

static void _init_bsp(uint8_t apic_id)
{
    memset(&_cpus[0], 0, sizeof(cpu_t));
    _cpus[0].self      = &_cpus[0];
    _cpus[0].apic_id   = apic_id;
    _cpus[0].cpu_index = 0;
    _cpus[0].started   = 1;
    _cpus[0].current   = task_current();
    _cpu_count         = 1;

    _set_gs_base(&_cpus[0]);
    __atomic_store_n(&g_smp_ready, 1, __ATOMIC_RELEASE);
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
    volatile ap_trampoline_data_t *data =
        (volatile ap_trampoline_data_t *)(uintptr_t)AP_DATA_BASE;
    uint64_t cr3;
    __asm__ volatile("mov %0, cr3" : "=r"(cr3));

    data->pml4t = cr3;
    data->stack = stack_top;
    data->entry = (uint64_t)(uintptr_t)smp_ap_entry;
    data->cpu   = (uint64_t)(uintptr_t)cpu;

    /* copy BSP's GDTR and IDTR to AP data block */
    ap_desc_ptr_t gdtr;
    ap_desc_ptr_t idtr;
    __asm__ volatile("sgdt %0" : "=m"(gdtr));
    __asm__ volatile("sidt %0" : "=m"(idtr));
    memcpy((void *)&data->gdtr, &gdtr, sizeof(gdtr));
    memcpy((void *)&data->idtr, &idtr, sizeof(idtr));

    /* INIT IPI */
    apic_send_icr(apic_id, ICR_INIT | ICR_LEVEL_ASSERT | ICR_TRIGGER_LEVEL, true);
    pit_sleep_ms(10);

    /* deassert INIT */
    apic_send_icr(apic_id, ICR_INIT | ICR_LEVEL_DEASSERT | ICR_TRIGGER_LEVEL, true);
    pit_sleep_ms(10);

    /* send SIPI x2 (startup IPI) -- vector = trampoline page (0x8000 / 4096 = 8) */
    uint8_t sipi_vector = (uint8_t)(AP_TRAMPOLINE_ADDR / 4096);

    for (int attempt = 0; attempt < 2; attempt++)
    {
        apic_send_icr(apic_id, ICR_STARTUP | sipi_vector, true);
        pit_sleep_ms(1);
    }
}


/* ---- public API ---- */

void smp_init(void)
{
    const acpi_info_t *info = acpi_get_info();

    if (!info || info->cpu_count == 0)
    {
        /* no ACPI or no CPUs found -- single-CPU fallback */
        dbg_serial("SMP:SINGLE CPU MODE\r\n");
        _init_bsp(0);
        return;
    }

    /* apply LAPIC base from ACPI MADT (handles address override if present) */
    apic_set_base(info->lapic_addr);

    /* sort CPUs: BSP first, then APs in APIC ID order */
    int bsp_found = 0;
    for (uint8_t i = 0; i < info->cpu_count; i++)
    {
        if (info->cpus[i].is_bsp)
        {
            _init_bsp(info->cpus[i].apic_id);
            bsp_found = 1;
            break;
        }
    }

    if (!bsp_found)
    {
        /* no BSP found in MADT -- shouldn't happen; fall back to single-CPU BSP */
        dbg_serial("SMP:NO BSP IN MADT\r\n");
        _init_bsp(0);
        return;
    }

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

uint32_t smp_cpu_count(void)
{
    return (uint32_t)_cpu_count;
}

uint32_t smp_online_cpus(void)
{
    if (_cpu_count == 0)
    {
        return 0;
    }
    return 1u + (uint32_t)_aps_started;
}

void smp_set_bsp_jit_poll(uint32_t val)
{
    __atomic_store_n(&_cpus[0].jit_poll, val, __ATOMIC_RELAXED);
}

void smp_send_ipi(uint8_t target_apic_id, uint8_t vector)
{
    apic_send_icr((uint32_t)target_apic_id, (uint32_t)vector, false);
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
