/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - x86-64 Task State Segment
/  - Required by long mode for interrupt stack handling
/
*//*************************************************************************************/

#ifndef TSS_H
#define TSS_H

#include <stdint.h>

/* x86-64 TSS (104 bytes) */
typedef struct {
    uint32_t reserved0;
    uint64_t rsp0;                      /* Ring 0 stack pointer              */
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist1;                      /* Interrupt Stack Table entries 1-7 */
    uint64_t ist2;
    uint64_t ist3;
    uint64_t ist4;
    uint64_t ist5;
    uint64_t ist6;
    uint64_t ist7;
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iopb_offset;               /* I/O Permission Bitmap offset      */
} __attribute__((packed)) tss64_t;

void tss_init(void);
void tss_set_rsp0(uint64_t rsp0);

#endif /* TSS_H */
