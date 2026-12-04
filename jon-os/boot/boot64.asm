;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 03-07-2026
;;;     - Stage 2: 64-bit long mode
;;;     - Set up page tables (32GB identity map)
;;;     - Enable PAE, IA32_EFER.LME, paging
;;;     - Load 64-bit GDT, far jump to 64-bit
;;;     - Jump to kernel entry
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%include "inc/constants.asm"

[BITS 32]

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; ENTER LONG MODE ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

_enter_long_mode:
    PRINT_DBG_SERIAL _msg_paging

    call _setup_page_tables

    ; point CR3 to PML4T
    mov eax, PAGE_PML4T
    mov cr3, eax

    ; enable PAE + PSE
    mov eax, cr4
    or eax, (1 << PAE_BIT) | (1 << PSE_BIT)
    mov cr4, eax

    ; set LM bit in IA32_EFER MSR
    mov ecx, IA32_EFER
    rdmsr
    or eax, 1 << EFER_LM_BIT
    wrmsr

    ; enable paging
    mov eax, cr0
    or eax, 1 << PAGING_BIT
    mov cr0, eax

    ; load 64-bit GDT
    lgdt [gdt64_descriptor]

    ; far jump to 64-bit code
    jmp GDT64_CODE_SEG:_long_mode_start

    hlt


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; PAGE TABLE SETUP (shared with multiboot.asm) ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%include "inc/paging.asm"


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; 64-BIT ENTRY ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

[BITS 64]

_long_mode_start:
    cli
    cld                                                     ; ensure forward direction for all 64-bit code

    ; null out data segment registers
    xor ax, ax
    mov ss, ax
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax

    ; enable SSE (required by JIT codegen for f64)
    mov rax, cr0
    and ax, ~((1 << CR0_EM) | (1 << 3))                     ; clear CR0.EM (bit 2) and CR0.TS (bit 3)
    or ax, (1 << CR0_MP)                                    ; set CR0.MP   (bit 1)
    mov cr0, rax
    mov rax, cr4
    or ax, (1 << CR4_OSFXSR) | (1 << CR4_OSXMMEXCPT)        ; set CR4.OSFXSR (bit 9) + OSXMMEXCPT (bit 10)
    mov cr4, rax
    fninit

    ; set up 64-bit stack
    mov rsp, LM_STACK_TOP
    mov dword [rsp - 8], 0x1F80
    ldmxcsr [rsp - 8]

    ; debug: print sign of life to serial port
    mov rsi, _msg_lm
    mov dx, DEBUG_SERIAL_PORT
.lm_dbg:
    lodsb
    test al, al
    jz .lm_dbg_done
    out dx, al
    jmp .lm_dbg
.lm_dbg_done:

    ; pass boot info base address in RDI (SysV AMD64 first arg)
    mov rdi, BOOT_INFO_BASE

    ; jump to kernel entry point at 1 MB
    mov rax, KERNEL_LOAD_ADDR
    jmp rax

.hang:
    hlt
    jmp .hang


_msg_paging: MAKE_DEBUG_STRING "STAGE2:PAGING"
_msg_lm: MAKE_DEBUG_STRING "STAGE2:64"
