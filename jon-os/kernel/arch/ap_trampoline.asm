;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 2026
;;;     - AP (Application Processor) startup trampoline
;;;     - Copied to AP_TRAMPOLINE_ADDR (0x8000) at runtime
;;;     - APs begin in 16-bit real mode after INIT-SIPI-SIPI
;;;     - Transitions: real mode -> protected mode -> long mode -> C entry
;;;
;;; Memory layout at 0x8000:
;;;   0x8000  code start (real mode entry, CS:IP = 0x0800:0x0000)
;;;   0x8F00  per-AP data block (set by BSP before SIPI):
;;;     +0x00  PML4T physical address      (8 bytes)
;;;     +0x08  stack pointer for this AP    (8 bytes)
;;;     +0x10  BSP GDTR (limit+base)       (10 bytes)
;;;     +0x1A  AP C entry function ptr      (8 bytes)
;;;     +0x22  cpu_t pointer for this AP    (8 bytes)
;;;     +0x2A  BSP IDTR (limit+base)       (10 bytes)
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

[BITS 16]
[ORG 0x8000]

%define AP_DATA_BASE    0x8F00
%define AP_DATA_PML4T   (AP_DATA_BASE + 0x00)
%define AP_DATA_STACK   (AP_DATA_BASE + 0x08)
%define AP_DATA_GDTR    (AP_DATA_BASE + 0x10)
%define AP_DATA_ENTRY   (AP_DATA_BASE + 0x1A)
%define AP_DATA_CPU     (AP_DATA_BASE + 0x22)
%define AP_DATA_IDTR    (AP_DATA_BASE + 0x2A)

ap_trampoline_start:

    cli
    cld

    ; set up real-mode segments
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00              ; temporary real-mode stack (below trampoline)

    ; enable A20 via fast method (port 0x92)
    in al, 0x92
    cmp al, 0xFF
    je .ap_a20_done
    test al, 2
    jnz .ap_a20_done
    or al, 2
    and al, 0xFE                ; don't reset
    out 0x92, al
.ap_a20_done:

    ; load the LOCAL trampoline GDT (has both 32-bit and 64-bit segments)
    o32 lgdt [.ap_gdt_desc]

    ; enable protected mode (PE bit in CR0)
    mov eax, cr0
    or eax, 1
    mov cr0, eax

    ; far jump to 32-bit protected mode code
    ; 0x08 = 32-bit code segment in the local GDT
    jmp 0x08:.ap_pm32

[BITS 32]
.ap_pm32:
    ; set up data segments (0x10 = 32-bit data segment in local GDT)
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax

    ; enable PAE (CR4.PAE = bit 5)
    mov eax, cr4
    or eax, (1 << 5) | (1 << 4)
    mov cr4, eax

    ; load PML4T into CR3
    mov eax, [AP_DATA_PML4T]
    mov cr3, eax

    ; enable long mode via IA32_EFER MSR (bit 8 = LME)
    mov ecx, 0xC0000080         ; IA32_EFER
    rdmsr
    or eax, (1 << 8)           ; LME
    wrmsr

    ; enable paging (CR0.PG = bit 31)
    mov eax, cr0
    or eax, (1 << 31)
    mov cr0, eax

    ; far jump to 64-bit long mode code
    ; 0x18 = 64-bit code segment in the local GDT
    jmp 0x18:.ap_lm64

[BITS 64]
DEFAULT ABS
.ap_lm64:
    ; reload with BSP's GDT + IDT (the ones the kernel uses)
    lgdt [AP_DATA_GDTR]
    lidt [AP_DATA_IDTR]

    ; reload segments with BSP GDT selectors (0x08=code, 0x10=data)
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov ss, ax
    xor ax, ax
    mov gs, ax

    ; reload CS via a far return with BSP's code segment
    push 0x08                   ; BSP GDT code selector
    lea rax, [rel .ap_bsp_gdt]
    push rax
    retfq

.ap_bsp_gdt:
    ; load the AP's stack
    mov rsp, [AP_DATA_STACK]
    and rsp, -16

    mov rax, cr0
    and ax, ~((1 << 2) | (1 << 3))
    or ax, (1 << 1)
    mov cr0, rax
    mov rax, cr4
    or ax, (1 << 9) | (1 << 10)
    mov cr4, rax
    fninit
    mov dword [rsp - 8], 0x1F80
    ldmxcsr [rsp - 8]

    ; set GS-base to cpu_t pointer (IA32_GS_BASE = 0xC0000101)
    mov rax, [AP_DATA_CPU]
    mov rdx, rax
    shr rdx, 32
    mov ecx, 0xC0000101         ; IA32_GS_BASE
    wrmsr

    ; call the C entry function with cpu_t* as argument
    mov rdi, [AP_DATA_CPU]
    mov rax, [AP_DATA_ENTRY]
    call rax

    ; should not return -- halt
.ap_hang:
    cli
    hlt
    jmp .ap_hang


; ---- local GDT for AP 16->32->64 transition ----
; The BSP's GDT is 64-bit only (L=1, D=0 on code seg), which causes
; 16-bit default operand size in 32-bit protected mode. The AP needs
; a GDT with proper 32-bit descriptors for the intermediate step.

ALIGN 16
.ap_gdt_start:
    ; 0x00: null descriptor
    dq 0x0000000000000000

    ; 0x08: 32-bit code segment (base=0, limit=4GB, D=1, L=0)
    dw 0xFFFF                   ; limit low
    dw 0x0000                   ; base low
    db 0x00                     ; base middle
    db 10011010b                ; present, ring0, code, exec, readable
    db 11001111b                ; 4K gran, 32-bit, limit high=0xF
    db 0x00                     ; base high

    ; 0x10: 32-bit data segment (base=0, limit=4GB, D=1)
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 10010010b                ; present, ring0, data, writable
    db 11001111b                ; 4K gran, 32-bit, limit high=0xF
    db 0x00

    ; 0x18: 64-bit code segment (base=0, L=1, D=0)
    dw 0xFFFF                   ; limit (ignored in 64-bit)
    dw 0x0000                   ; base low
    db 0x00                     ; base middle
    db 10011010b                ; present, ring0, code, exec, readable
    db 10101111b                ; 4K gran, long mode, limit high=0xF
    db 0x00                     ; base high

    ; 0x20: 64-bit data segment (base=0)
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 10010010b                ; present, ring0, data, writable
    db 10001111b                ; 4K gran, limit high=0xF
    db 0x00
.ap_gdt_end:

.ap_gdt_desc:
    dw .ap_gdt_end - .ap_gdt_start - 1
    dd .ap_gdt_start            ; 32-bit base address (trampoline runs at ORG 0x8000)

ap_trampoline_end:
