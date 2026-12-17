/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - 64-bit Interrupt Descriptor Table
/
*//*************************************************************************************/

#ifndef IDT_H
#define IDT_H

#include <stdint.h>

#define IDT_ENTRIES 256

/* 64-bit IDT gate descriptor (16 bytes) */
typedef struct {
    uint16_t base_lo;                   /* handler addr bits 15:0  */
    uint16_t selector;                  /* code segment selector   */
    uint8_t  ist;                       /* IST index (0 = none)    */
    uint8_t  flags;                     /* type + DPL + present    */
    uint16_t base_mid;                  /* handler addr bits 31:16 */
    uint32_t base_hi;                   /* handler addr bits 63:32 */
    uint32_t reserved;
} __attribute__((packed)) idt_entry_t;

/* IDTR register layout */
typedef struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) idt_ptr_t;

/* 64-bit register state pushed by ISR/IRQ stubs */
typedef struct {
    /* pushed by common stub (reverse order) */
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    /* pushed by macro */
    uint64_t int_no, err_code;
    /* pushed by CPU */
    uint64_t rip, cs, rflags, rsp, ss;
} __attribute__((packed)) registers_t;
_Static_assert(sizeof(registers_t) == 176, "registers_t must match the isr_stubs frame");

/* interrupt handler function pointer */
typedef void (*irq_handler_t)(registers_t *r);

/* IDT gate flags */
#define IDT_GATE_INT64  0x8E            /* present, DPL=0, 64-bit interrupt gate */
#define IDT_GATE_TRAP64 0x8F            /* present, DPL=0, 64-bit trap gate      */

void idt_init(void);
void idt_set_gate(uint8_t num, uint64_t handler, uint16_t selector, uint8_t flags);
const char *idt_exception_name(uint8_t vec);

/* user-task IRQ acknowledgement modes (irq_bind_task) */
#define IRQ_ACK_NONE        0
#define IRQ_ACK_MMIO32_READ 1
#define IRQ_ACK_MMIO32_W1C  2
#define IRQ_ACK_MMIO16_W1C  3
#define IRQ_ACK_PIO16_W1C   4

/* ISR + IRQ subsystem */
void isr_init(void);
void irq_init(void);
void irq_install_handler(int irq, irq_handler_t handler);
void irq_uninstall_handler(int irq);
void irq_install_and_unmask(int irq, irq_handler_t handler);
int  irq_bind_task(int irq, uint32_t task_id, uint8_t ack_mode,
                   uint64_t status_addr, uint64_t mask_reg_addr,
                   uint32_t mask_disable_val);
void irq_unbind_task(int irq, uint32_t task_id);
void irq_detach_for_task(uint32_t task_id);
void irq_unmask_line(int irq);

#endif /* IDT_H */
