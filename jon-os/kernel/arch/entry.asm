;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 03-08-2026
;;;     - Kernel entry stub
;;;     - Lives in .text.entry (after .multiboot in kernel.elf)
;;;     - Calls kmain (linker-resolved, position-independent)
;;;     - RDI already holds boot_info ptr from bootloader
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

[BITS 64]

section .text.entry

extern kmain
extern __bss_start
extern _kernel_end

global _start
_start:
    cld                                 ; ensure forward direction for C runtime
    mov r8, rdi
    mov rdi, __bss_start
    mov rcx, _kernel_end
    sub rcx, rdi
    xor eax, eax
    rep stosb
    mov rdi, r8
    call kmain

.hang:
    hlt
    jmp .hang
