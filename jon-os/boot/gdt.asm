;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 03-07-2026
;;;     - GDT structures
;;;     - 32-bit GDT for entering protected mode
;;;     - 64-bit GDT for entering long mode
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%ifndef __GDT_ASM__
%define __GDT_ASM__

%include "inc/constants.asm"


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; GDT CONSTANTS ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

; access byte bits
GDT_PRESENT     equ 1 << 7
GDT_DPL3        equ 3 << 5              ; ring 3 privilege level
GDT_NOT_SYS     equ 1 << 4
GDT_EXEC        equ 1 << 3
GDT_RW          equ 1 << 1
GDT_TSS64_AVAIL equ 0x09                ; 64-bit TSS (Available), system seg

; flags byte bits
GDT_GRAN_4K     equ 1 << 7
GDT_SZ_32       equ 1 << 6
GDT_LONG_MODE   equ 1 << 5

; limit bits [19:16] -- all set = full 4 GB with 4K granularity
GDT_LIMIT_HIGH  equ 0x0F

; TSS descriptor sizes
TSS64_LIMIT     equ 0x0067              ; sizeof(tss64_t) - 1 = 104 - 1 = 103


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; 32-BIT GDT ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%ifndef __MULTIBOOT__

gdt32_start:

gdt32_null:
    dq 0x0

gdt32_code:                                             ; code segment: base=0, limit=4GB, ring 0
    dw 0xFFFF                                           ; limit low
    dw 0x0000                                           ; base low
    db 0x00                                             ; base middle
    db GDT_PRESENT | GDT_NOT_SYS | GDT_EXEC | GDT_RW
    db GDT_GRAN_4K | GDT_SZ_32   | GDT_LIMIT_HIGH
    db 0x00                                             ; base high

gdt32_data:                                             ; data segment: base=0, limit=4GB, ring 0
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db GDT_PRESENT | GDT_NOT_SYS | GDT_RW
    db GDT_GRAN_4K | GDT_SZ_32   | GDT_LIMIT_HIGH
    db 0x00

gdt32_end:

gdt32_descriptor:
    dw gdt32_end - gdt32_start - 1                      ; size
    dd gdt32_start                                      ; base

GDT32_CODE_SEG equ gdt32_code - gdt32_start
GDT32_DATA_SEG equ gdt32_data - gdt32_start

%endif


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; 64-BIT GDT ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;


gdt64_start:

gdt64_null:
    dq 0x0

gdt64_code:                                             ; 64-bit code segment
    dd 0xFFFF                                           ; limit (ignored in 64-bit)
    db 0x00                                             ; base (ignored)
    db GDT_PRESENT | GDT_NOT_SYS   | GDT_EXEC | GDT_RW
    db GDT_GRAN_4K | GDT_LONG_MODE | GDT_LIMIT_HIGH
    db 0x00

gdt64_data:                                             ; 64-bit data segment
    dd 0xFFFF
    db 0x00
    db GDT_PRESENT | GDT_NOT_SYS | GDT_RW
    db GDT_GRAN_4K | GDT_LIMIT_HIGH                     ; D/B = 0 in long mode (no GDT_SZ_32)
    db 0x00

gdt64_ucode:                                            ; 64-bit user code segment (ring 3)
    dd 0xFFFF
    db 0x00
    db GDT_PRESENT | GDT_DPL3      | GDT_NOT_SYS | GDT_EXEC | GDT_RW
    db GDT_GRAN_4K | GDT_LONG_MODE | GDT_LIMIT_HIGH
    db 0x00

gdt64_udata:                                            ; 64-bit user data segment (ring 3)
    dd 0xFFFF
    db 0x00
    db GDT_PRESENT | GDT_DPL3 | GDT_NOT_SYS | GDT_RW
    db GDT_GRAN_4K | GDT_LIMIT_HIGH                     ; D/B = 0 in long mode (no GDT_SZ_32)
    db 0x00

gdt64_tss:                                              ; 64-bit TSS descriptor (16 bytes)
    ;                                                   ; kernel fills base + limit via ltr
    dw TSS64_LIMIT                                     ; limit low (104 bytes - 1)
    dw 0x0000                                           ; base low  (patched at runtime)
    db 0x00                                             ; base middle
    db GDT_PRESENT | GDT_TSS64_AVAIL                    ; access: present, type=9 (TSS avail)
    db 0x00                                             ; flags + limit high
    db 0x00                                             ; base high
    dd 0x00000000                                       ; base upper 32 bits (patched at runtime)
    dd 0x00000000                                       ; reserved

gdt64_end:

gdt64_descriptor:
    dw gdt64_end - gdt64_start - 1                      ; size
    dq gdt64_start                                      ; base (8 bytes for 64-bit)

GDT64_CODE_SEG  equ gdt64_code  - gdt64_start           ; 0x08
GDT64_DATA_SEG  equ gdt64_data  - gdt64_start           ; 0x10
GDT64_UCODE_SEG equ gdt64_ucode - gdt64_start           ; 0x18
GDT64_UDATA_SEG equ gdt64_udata - gdt64_start           ; 0x20
GDT64_TSS_SEG   equ gdt64_tss   - gdt64_start           ; 0x28

%endif ; __GDT_ASM__
