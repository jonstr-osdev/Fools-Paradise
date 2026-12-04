#ifndef VECTORS_H
#define VECTORS_H

/* ---- interrupt vector / IRQ layout ----
 *
 * Must match PIC remap in idt.c and IRQ_STUB table in isr_stubs.asm.
 *
 * Vectors  0-31   CPU exceptions
 * Vectors 32-47   PIC IRQs 0-15 (after remap)
 * Vector  48      APIC timer
 * Vector 255      APIC spurious
 */

#define IRQ_BASE_VECTOR         32
#define NUM_ISR_EXCEPTIONS      32      /* CPU exception vectors 0-31 */
#define NUM_PIC_IRQS            16
#define NUM_IRQ_STUBS           (NUM_PIC_IRQS + 3)  /* PIC + APIC timer + APIC spurious + SMP resched */
#define NUM_IRQ_HANDLERS        32      /* slots in irq_handlers[] */

#define PIC1_VECTOR_OFFSET      0x20    /* IRQ 0-7  → vectors 0x20-0x27 */
#define PIC2_VECTOR_OFFSET      0x28    /* IRQ 8-15 → vectors 0x28-0x2F */

#define APIC_TIMER_VECTOR       48
#define SMP_RESCHEDULE_VECTOR   0xFE    /* IPI: reschedule on target CPU */
#define APIC_SPURIOUS_VECTOR    255

/* PIC IRQ line assignments */
#define PIC_SLAVE_CASCADE_IRQ   2       /* master IRQ line wired to slave */

#endif /* VECTORS_H */
