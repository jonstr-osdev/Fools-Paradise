#ifndef GDT_H
#define GDT_H

/* GDT selectors -- must match boot/gdt.asm */
#define GDT64_CODE_SEG  0x08    /* 64-bit code segment */
#define GDT64_DATA_SEG  0x10    /* 64-bit data segment */
#define GDT64_TSS_SEG   0x28    /* TSS descriptor (16 bytes) */

#endif /* GDT_H */
