/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - 64-bit IDT setup
/  - ISR exception dispatch (0-31)
/  - IRQ hardware dispatch (32-47)
/  - Ported from bootable-barebones (32-bit) → 64-bit
/
*//*************************************************************************************/

#include "arch/idt.h"
#include "arch/io.h"
#include "arch/asm.h"
#include "arch/gdt.h"
#include "arch/apic.h"
#include "arch/vectors.h"
#include "task/task.h"
#include "event/event.h"
#include "mm/pmm.h"
#include "stdlib/stdio.h"
#include "panic.h"
#include "dbg.h"

/* W-0003: debugger dispatch routing (avoid pulling in dbg/debugger.h) */
struct debug_session;
extern struct debug_session *g_dbg_session;
extern void dbg_bp_handler(registers_t *r);
extern void dbg_db_handler(registers_t *r);
extern void _ipi_reschedule_handler(registers_t *r);

#define PIC1_CMD  0x20
#define PIC1_DATA 0x21
#define PIC2_CMD  0xA0
#define PIC2_DATA 0xA1
#define PIC_EOI   0x20
#define PIC_READ_ISR 0x0B

#define MAX_IRQ_SHARES      4

/* PIC initialisation command words */
#define ICW1_INIT           0x11    /* init + expect ICW4 */
#define ICW3_SLAVE_IRQ2     0x04    /* slave on IRQ 2 (bitmask) */
#define ICW3_CASCADE_ID     0x02    /* slave's cascade identity */
#define ICW4_8086           0x01    /* 8086/88 mode */
#define PIC_MASK_ALL        0xFF    /* mask every IRQ line */


/* ---- IDT table + pointer ---- */

static idt_entry_t idt[IDT_ENTRIES];
static idt_ptr_t   idtp;


/* ---- gate setup ---- */

void idt_set_gate(uint8_t num, uint64_t handler, uint16_t selector, uint8_t flags)
{
    idt[num].base_lo  = (uint16_t)(handler & 0xFFFF);
    idt[num].base_mid = (uint16_t)((handler >> 16) & 0xFFFF);
    idt[num].base_hi  = (uint32_t)((handler >> 32) & 0xFFFFFFFF);
    idt[num].selector = selector;
    idt[num].ist      = 0;
    idt[num].flags    = flags;
    idt[num].reserved = 0;
}


/* ---- IDT load ---- */

void idt_init(void)
{
    idtp.limit = (uint16_t)(sizeof(idt) - 1);
    idtp.base  = (uint64_t)&idt;

    /* zero entire table */
    for (int i = 0; i < IDT_ENTRIES; i++) 
    {
        idt[i] = (idt_entry_t){0};
    }

    /* install ISR + IRQ gates */
    isr_init();
    irq_init();

    /* load the IDT register */
    __asm__ volatile("lidt %0" : : "m"(idtp));

    dbg_serial("IDT:OK\r\n");
}


/* ---- ISR + IRQ stub tables (defined in isr_stubs.asm) ---- */

typedef void (*isr_fn_t)(void);
extern isr_fn_t isr_stub_table[NUM_ISR_EXCEPTIONS];
extern isr_fn_t irq_stub_table[NUM_IRQ_STUBS];

static const char *exception_messages[] = {
    "Division By Zero",
    "Debug",
    "Non Maskable Interrupt",
    "Breakpoint",
    "Overflow",
    "Bound Range Exceeded",
    "Invalid Opcode",
    "No Coprocessor",
    "Double Fault",
    "Coprocessor Segment Overrun",
    "Invalid TSS",
    "Segment Not Present",
    "Stack Fault",
    "General Protection Fault",
    "Page Fault",
    "Reserved",
    "x87 FPU Error",
    "Alignment Check",
    "Machine Check",
    "SIMD Exception",
    "Virtualization Exception",
    "Reserved", "Reserved", "Reserved",
    "Reserved", "Reserved", "Reserved", "Reserved",
    "Reserved", "Reserved",
    "Security Exception",
    "Reserved"
};

const char *idt_exception_name(uint8_t vec)
{
    return (vec < 32) ? exception_messages[vec] : "Unknown";
}

void isr_init(void)
{
    for (int i = 0; i < NUM_ISR_EXCEPTIONS; i++)
    {
        idt_set_gate(i, (uint64_t)isr_stub_table[i], GDT64_CODE_SEG, IDT_GATE_INT64);
    }

    /* W-0001/W-0002: trap gates for #DB (1) and #BP (3) -- IF stays set (ADR-0001) */
    idt_set_gate(1, (uint64_t)isr_stub_table[1], GDT64_CODE_SEG, IDT_GATE_TRAP64);
    idt_set_gate(3, (uint64_t)isr_stub_table[3], GDT64_CODE_SEG, IDT_GATE_TRAP64);
    dbg_serial("ISR:TRAP1+3\r\n");
}

/* called from isr_common in isr_stubs.asm */
void isr_dispatch(registers_t *r)
{
    if (r->int_no >= IRQ_BASE_VECTOR)
    {
        return;
    }

    /* route #BP unconditionally (handler has no-session path for Fool abort) */
    if (r->int_no == 3)
    {
        dbg_bp_handler(r);
        return;
    }
    /* route #DB unconditionally -- handler clears stale TF even without a session */
    if (r->int_no == 1)
    {
        dbg_db_handler(r);
        return;
    }

    task_t *t = task_current();

    dbg_serial("EXCEPTION: ");
    dbg_serial(exception_messages[r->int_no]);
    dbg_serial(" (#");
    dbg_hex64(r->int_no);
    dbg_serial(") err=");
    dbg_hex64(r->err_code);
    dbg_serial(" rip=");
    dbg_hex64(r->rip);
    dbg_serial(" task=");
    dbg_serial(t ? t->name : "??");
    dbg_serial("\r\n");
    dbg_serial("  rdi="); dbg_hex64(r->rdi);
    dbg_serial(" rsi="); dbg_hex64(r->rsi);
    dbg_serial(" rdx="); dbg_hex64(r->rdx);
    dbg_serial(" rcx="); dbg_hex64(r->rcx);
    dbg_serial("\r\n");
    dbg_serial("  rax="); dbg_hex64(r->rax);
    dbg_serial(" rbx="); dbg_hex64(r->rbx);
    dbg_serial(" rbp="); dbg_hex64(r->rbp);
    dbg_serial(" rsp="); dbg_hex64(r->rsp);
    dbg_serial("\r\n");
    dbg_serial("  r8=");  dbg_hex64(r->r8);
    dbg_serial("  r9=");  dbg_hex64(r->r9);
    dbg_serial("  r10="); dbg_hex64(r->r10);
    dbg_serial(" r11="); dbg_hex64(r->r11);
    dbg_serial("\r\n");

    /* Dump 16 bytes at crash RIP only when RIP is in valid mapped RAM */
    if (pmm_is_ram_range(r->rip, 16)
        && !(r->int_no == 14 && (r->err_code & 0x10)))
    {
        uint8_t *ip = (uint8_t *)r->rip;
        dbg_serial("  CODE@RIP:");
        for (int ci = 0; ci < 16; ci++)
        {
            dbg_printf(" %02X", ip[ci]);
        }
        dbg_serial("\r\n");
    }

    /*
     * Tier 1: core tasks (kernel idle id=0, Fool id=1) -- always visible panic.
     * Tier 2: child tasks (id > 1) -- kill the task, keep the OS alive.
     */
    if (!t || t->id <= 1)
    {
        uint64_t cr2_val = 0;
        __asm__ volatile("mov %0, cr2" : "=r"(cr2_val));
        char msg[192];
        snprintf(msg, sizeof(msg),
                 "%s (#%llu) task=%s RIP=0x%llx ERR=0x%llx CR2=0x%llx",
                 (r->int_no < 32) ? exception_messages[r->int_no] : "Exception",
                 (unsigned long long)r->int_no,
                 t ? t->name : "none",
                 (unsigned long long)r->rip,
                 (unsigned long long)r->err_code,
                 (unsigned long long)cr2_val);
        panic(msg);
    }

    /* non-core task: crash it gracefully */
    if (t)
    {
        t->crash_vec = (uint8_t)r->int_no;
        t->crash_rip = r->rip;
    }
    task_crash();
}


/* ---- PIC remap ---- */
/* ported from bootable-barebones irq.c -- same ICW1-ICW4 sequence */

static void pic_remap(void)
{
    /* ICW1: begin init sequence, expect ICW4 */
    outb(PIC1_CMD,  ICW1_INIT);
    io_wait();
    outb(PIC2_CMD,  ICW1_INIT);
    io_wait();

    /* ICW2: vector offset -- IRQ 0-7 → 0x20-0x27, IRQ 8-15 → 0x28-0x2F */
    outb(PIC1_DATA, PIC1_VECTOR_OFFSET);
    io_wait();
    outb(PIC2_DATA, PIC2_VECTOR_OFFSET);
    io_wait();

    /* ICW3: tell master about slave on IRQ2, tell slave its cascade identity */
    outb(PIC1_DATA, ICW3_SLAVE_IRQ2);
    io_wait();
    outb(PIC2_DATA, ICW3_CASCADE_ID);
    io_wait();

    /* ICW4: 8086 mode */
    outb(PIC1_DATA, ICW4_8086);
    io_wait();
    outb(PIC2_DATA, ICW4_8086);
    io_wait();

    /* mask all IRQs -- drivers unmask what they need */
    outb(PIC1_DATA, PIC_MASK_ALL);
    outb(PIC2_DATA, PIC_MASK_ALL);
}


/* ---- IRQ handler dispatch ---- */

typedef struct {
    irq_handler_t handler;
    uint32_t      owner_task_id;
} irq_slot_t;

typedef struct {
    uint32_t task_id;
    uint64_t status_addr;
    uint64_t mask_reg_addr;
    uint32_t mask_disable_val;
    uint8_t  ack_mode;
    uint8_t  active;
} irq_task_bind_t;

static irq_slot_t      irq_handlers[NUM_IRQ_HANDLERS][MAX_IRQ_SHARES] = {0};
static irq_task_bind_t irq_task_binds[NUM_IRQ_HANDLERS][MAX_IRQ_SHARES] = {0};

/* Non-zero if any task-owned (MOSL JIT) IRQ handler is installed.
   C kernel IRQ handlers are compiled -mno-sse/-mno-sse2 so irq_common
   can skip 512-byte fxsave/fxrstor whenever this flag is 0. */
volatile uint8_t g_irq_has_user_handler = 0;

static void _refresh_irq_user_flag(void)
{
    uint8_t found = 0;
    for (int irq = 0; irq < NUM_IRQ_HANDLERS && !found; irq++)
    {
        for (int s = 0; s < MAX_IRQ_SHARES; s++)
        {
            if (irq_handlers[irq][s].handler && irq_handlers[irq][s].owner_task_id != 0)
            {
                found = 1;
                break;
            }
        }
    }
    g_irq_has_user_handler = found;
}

static void _clear_task_bind(irq_task_bind_t *b)
{
    b->task_id          = 0;
    b->status_addr      = 0;
    b->mask_reg_addr    = 0;
    b->mask_disable_val = 0;
    b->ack_mode         = 0;
    b->active           = 0;
}

void irq_install_handler(int irq, irq_handler_t handler)
{
    if (irq >= 0 && irq < NUM_IRQ_HANDLERS && handler)
    {
        task_t *cur = task_current();
        uint32_t owner_id = cur ? cur->id : 0;
        uint64_t flags = cpu_save_cli();
        int free_slot = -1;
        for (int s = 0; s < MAX_IRQ_SHARES; s++)
        {
            if (irq_handlers[irq][s].handler == handler)
            {
                cpu_restore_flags(flags);
                return;
            }
            if (free_slot < 0 && !irq_handlers[irq][s].handler)
            {
                free_slot = s;
            }
        }
        if (free_slot >= 0)
        {
            irq_handlers[irq][free_slot].handler       = handler;
            irq_handlers[irq][free_slot].owner_task_id = owner_id;
            _refresh_irq_user_flag();
        }
        cpu_restore_flags(flags);
    }
}

void irq_uninstall_handler(int irq)
{
    if (irq >= 0 && irq < NUM_IRQ_HANDLERS)
    {
        uint64_t flags = cpu_save_cli();
        for (int s = 0; s < MAX_IRQ_SHARES; s++)
        {
            irq_handlers[irq][s].handler       = 0;
            irq_handlers[irq][s].owner_task_id = 0;
        }
        _refresh_irq_user_flag();
        cpu_restore_flags(flags);
    }
}

    /* unmask a specific IRQ line on the PIC */
static void pic_unmask(int irq)
{
    uint64_t flags = cpu_save_cli();
    uint16_t port;
    uint8_t val;

    if (irq < 8) 
    {
        port = PIC1_DATA;
    } 
    else 
    {
        /* slave PIC IRQ -- also unmask cascade (IRQ 2) on master */
        val = inb(PIC1_DATA) & ~(1 << PIC_SLAVE_CASCADE_IRQ);
        outb(PIC1_DATA, val);

        port = PIC2_DATA;
        irq -= 8;
    }

    val = inb(port) & ~(1 << irq);
    outb(port, val);
    cpu_restore_flags(flags);
}

void irq_init(void)
{
    pic_remap();

    /* PIC IRQ 0-15 → vectors 32-47 (stubs 0-15) */
    for (int i = 0; i < NUM_PIC_IRQS; i++)
    {
        idt_set_gate(IRQ_BASE_VECTOR + i, (uint64_t)irq_stub_table[i], GDT64_CODE_SEG, IDT_GATE_INT64);
    }

    /* APIC timer (stub 16) + APIC spurious (stub 17) */
    idt_set_gate(APIC_TIMER_VECTOR,     (uint64_t)irq_stub_table[NUM_PIC_IRQS],     GDT64_CODE_SEG, IDT_GATE_INT64);
    idt_set_gate(APIC_SPURIOUS_VECTOR,  (uint64_t)irq_stub_table[NUM_PIC_IRQS + 1], GDT64_CODE_SEG, IDT_GATE_INT64);
    idt_set_gate(SMP_RESCHEDULE_VECTOR, (uint64_t)irq_stub_table[NUM_PIC_IRQS + 2], GDT64_CODE_SEG, IDT_GATE_INT64);

    dbg_serial("IRQ:OK\r\n");
}

/* called from irq_common in isr_stubs.asm */
void irq_dispatch(registers_t *r)
{
    /* APIC spurious -- no EOI needed */
    if (r->int_no == APIC_SPURIOUS_VECTOR)
    {
        return;
    }

    /* APIC-sourced vectors -- APIC EOI */
    if (r->int_no >= APIC_TIMER_VECTOR)
    {
        if (apic_available())
        {
            apic_eoi();
        }

        if (r->int_no == SMP_RESCHEDULE_VECTOR)
        {
            _ipi_reschedule_handler(r);
            return;
        }

        int irq = (int)(r->int_no - IRQ_BASE_VECTOR);
        if (irq >= 0 && irq < NUM_IRQ_HANDLERS)
        {
            for (int s = 0; s < MAX_IRQ_SHARES; s++)
            {
                if (irq_handlers[irq][s].handler)
                {
                    irq_handlers[irq][s].handler(r);
                }
            }
        }
        return;
    }

    int irq = (int)(r->int_no - IRQ_BASE_VECTOR);

    if (irq == 7)
    {
        outb(PIC1_CMD, PIC_READ_ISR);
        if (!(inb(PIC1_CMD) & 0x80))
        {
            return;
        }
    }
    else if (irq == 15)
    {
        outb(PIC2_CMD, PIC_READ_ISR);
        if (!(inb(PIC2_CMD) & 0x80))
        {
            outb(PIC1_CMD, PIC_EOI);
            return;
        }
    }

    /* call registered handler if any */
    if (irq >= 0 && irq < NUM_IRQ_HANDLERS)
    {
        for (int s = 0; s < MAX_IRQ_SHARES; s++)
        {
            if (irq_handlers[irq][s].handler)
            {
                irq_handlers[irq][s].handler(r);
            }
        }

        for (int s = 0; s < MAX_IRQ_SHARES; s++)
        {
            irq_task_bind_t *b = &irq_task_binds[irq][s];
            if (!b->active)
            {
                continue;
            }

            task_t *target = task_find(b->task_id);
            if (!target || target->state == TASK_CRASHED)
            {
                _clear_task_bind(b);
                continue;
            }

            uint32_t status = 0;
            if (b->status_addr != 0)
            {
                if (b->ack_mode == IRQ_ACK_MMIO32_READ || b->ack_mode == IRQ_ACK_MMIO32_W1C)
                {
                    status = *(volatile uint32_t *)(uintptr_t)b->status_addr;
                }
                else if (b->ack_mode == IRQ_ACK_MMIO16_W1C)
                {
                    status = (uint32_t)*(volatile uint16_t *)(uintptr_t)b->status_addr;
                }
                else if (b->ack_mode == IRQ_ACK_PIO16_W1C)
                {
                    status = (uint32_t)inw((uint16_t)b->status_addr);
                }
            }

            if (b->ack_mode != IRQ_ACK_NONE && status == 0)
            {
                continue;
            }

            if (b->status_addr != 0)
            {
                if (b->ack_mode == IRQ_ACK_MMIO32_W1C)
                {
                    *(volatile uint32_t *)(uintptr_t)b->status_addr = status;
                }
                else if (b->ack_mode == IRQ_ACK_MMIO16_W1C)
                {
                    *(volatile uint16_t *)(uintptr_t)b->status_addr = (uint16_t)status;
                }
                else if (b->ack_mode == IRQ_ACK_PIO16_W1C)
                {
                    outw((uint16_t)b->status_addr, (uint16_t)status);
                }
            }

            /* Mask at device level while keeping shared PIC IRQ line unmasked */
            if (b->mask_reg_addr != 0)
            {
                if (b->ack_mode == IRQ_ACK_PIO16_W1C)
                {
                    outw((uint16_t)b->mask_reg_addr, (uint16_t)b->mask_disable_val);
                }
                else if (b->ack_mode == IRQ_ACK_MMIO16_W1C)
                {
                    *(volatile uint16_t *)(uintptr_t)b->mask_reg_addr = (uint16_t)b->mask_disable_val;
                }
                else
                {
                    *(volatile uint32_t *)(uintptr_t)b->mask_reg_addr = b->mask_disable_val;
                }
            }

            event_post_irq_coalesced(&target->events, (uint8_t)irq, status);
            if (target->state == TASK_SLEEPING)
            {
                task_wake(target);
            }
        }
    }

    /* PIC-sourced IRQ 0-15 -- PIC EOI */
    if (irq >= 8)
    {
        outb(PIC2_CMD, PIC_EOI);
    }

    outb(PIC1_CMD, PIC_EOI);
}

/* helper: unmask IRQ and install handler in one call */
void irq_install_and_unmask(int irq, irq_handler_t handler)
{
    irq_install_handler(irq, handler);

    if (irq >= 0 && irq < NUM_PIC_IRQS)
    {
        pic_unmask(irq);
    }
}

int irq_bind_task(int irq, uint32_t task_id, uint8_t ack_mode,
                  uint64_t status_addr, uint64_t mask_reg_addr,
                  uint32_t mask_disable_val)
{
    if (irq < 0 || irq >= NUM_PIC_IRQS || task_id == 0 || ack_mode > IRQ_ACK_PIO16_W1C)
    {
        return -1;
    }

    uint64_t flags = cpu_save_cli();

    if (!task_find(task_id))
    {
        cpu_restore_flags(flags);
        return -1;
    }

    int free_slot = -1;
    for (int s = 0; s < MAX_IRQ_SHARES; s++)
    {
        irq_task_bind_t *b = &irq_task_binds[irq][s];
        if (b->active && b->task_id == task_id)
        {
            b->ack_mode         = ack_mode;
            b->status_addr      = status_addr;
            b->mask_reg_addr    = mask_reg_addr;
            b->mask_disable_val = mask_disable_val;
            cpu_restore_flags(flags);
            pic_unmask(irq);
            return 0;
        }
        if (free_slot < 0 && !b->active)
        {
            free_slot = s;
        }
    }

    if (free_slot < 0)
    {
        cpu_restore_flags(flags);
        return -1;
    }

    irq_task_bind_t *slot = &irq_task_binds[irq][free_slot];
    slot->task_id          = task_id;
    slot->status_addr      = status_addr;
    slot->mask_reg_addr    = mask_reg_addr;
    slot->mask_disable_val = mask_disable_val;
    slot->ack_mode         = ack_mode;
    slot->active           = 1;

    cpu_restore_flags(flags);
    pic_unmask(irq);
    return 0;
}

void irq_unbind_task(int irq, uint32_t task_id)
{
    if (irq < 0 || irq >= NUM_PIC_IRQS || task_id == 0)
    {
        return;
    }

    uint64_t flags = cpu_save_cli();
    for (int s = 0; s < MAX_IRQ_SHARES; s++)
    {
        irq_task_bind_t *b = &irq_task_binds[irq][s];
        if (b->active && b->task_id == task_id)
        {
            _clear_task_bind(b);
        }
    }
    cpu_restore_flags(flags);
}

void irq_detach_for_task(uint32_t task_id)
{
    if (task_id == 0)
    {
        return;
    }

    uint64_t flags = cpu_save_cli();
    for (int irq = 0; irq < NUM_IRQ_HANDLERS; irq++)
    {
        for (int s = 0; s < MAX_IRQ_SHARES; s++)
        {
            if (irq_handlers[irq][s].handler && irq_handlers[irq][s].owner_task_id == task_id)
            {
                irq_handlers[irq][s].handler       = 0;
                irq_handlers[irq][s].owner_task_id = 0;
            }
            if (irq_task_binds[irq][s].active && irq_task_binds[irq][s].task_id == task_id)
            {
                _clear_task_bind(&irq_task_binds[irq][s]);
            }
        }
    }
    _refresh_irq_user_flag();
    cpu_restore_flags(flags);
}

void irq_unmask_line(int irq)
{
    if (irq >= 0 && irq < NUM_PIC_IRQS)
    {
        pic_unmask(irq);
    }
}
