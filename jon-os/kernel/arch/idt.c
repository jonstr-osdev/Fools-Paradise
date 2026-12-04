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

    /* Dump 16 bytes at crash RIP for invalid opcode / GP fault diagnosis */
    if (r->rip >= 0x1000 && r->rip <= (32ULL * 1024 * 1024 * 1024) - 16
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
     * Tier 1: core tasks (kernel idle id=0, Fool id=1) -- always panic.
     * Tier 2: child tasks (id > 1) -- kill the task, keep the OS alive.
     */
    if (!t || t->id <= 1)
    {
        /* core task or no task -- fatal, halt */
        for (;;)
        {
            cpu_cli();
            cpu_hlt();
        }
    }

    /* non-core task: crash it gracefully */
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

static irq_handler_t irq_handlers[NUM_IRQ_HANDLERS][MAX_IRQ_SHARES] = {0};

void irq_install_handler(int irq, irq_handler_t handler)
{
    if (irq >= 0 && irq < NUM_IRQ_HANDLERS && handler)
    {
        uint64_t flags = cpu_save_cli();
        int free_slot = -1;
        for (int s = 0; s < MAX_IRQ_SHARES; s++)
        {
            if (irq_handlers[irq][s] == handler)
            {
                cpu_restore_flags(flags);
                return;
            }
            if (free_slot < 0 && !irq_handlers[irq][s])
            {
                free_slot = s;
            }
        }
        if (free_slot >= 0)
        {
            irq_handlers[irq][free_slot] = handler;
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
            irq_handlers[irq][s] = 0;
        }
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
                if (irq_handlers[irq][s])
                {
                    irq_handlers[irq][s](r);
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
            if (irq_handlers[irq][s])
            {
                irq_handlers[irq][s](r);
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
