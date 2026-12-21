;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 03-08-2026
;;;     - 64-bit ISR + IRQ entry stubs
;;;     - pushes registers into registers_t layout
;;;     - calls C handlers: isr_dispatch / irq_dispatch
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

[BITS 64]

extern isr_dispatch
extern irq_dispatch
extern g_irq_has_user_handler
extern g_use_xsave


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; ISR STUBS (exceptions 0-31) ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;
; CPU exceptions 0-31 are divided into two classes:
;
;   ISR_NOERR -- CPU does NOT push an error code.  The macro pushes
;               a dummy 0 so that every ISR frame has the same
;               layout: [error_code][int_no] followed by general-
;               purpose registers, matching the C registers_t struct.
;
;   ISR_ERR   -- CPU pushes a 64-bit error code automatically before
;               transferring control.  The macro only pushes int_no.
;
; Exceptions that push an error code (Intel SDM Vol. 3, Table 6-1):
;
;   #  Mnemonic   Error code meaning
;   ── ────────   ──────────────────────────────────────────────
;    8  #DF        Always 0 (double fault)
;   10  #TS        Selector index of the faulting TSS segment
;   11  #NP        Selector index of the missing segment
;   12  #SS        Selector index   (0 if caused by stack limit)
;   13  #GP        Selector index   (0 for non-selector causes)
;   14  #PF        Page-fault linear address in CR2; error code
;                  bits: [P][W/R][U/S][RSVD][I/D]
;   17  #AC        Always 0 (alignment check)
;
; All other exceptions (0-7, 9, 15-16, 18-31) do NOT push a code.
; The dummy-zero trick keeps the stack frame uniform so isr_common
; can always pop [int_no + error_code] with a single ADD RSP,16.
;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

; ISR without error code -- push dummy 0
%macro ISR_NOERR 1
global isr_stub_%1
isr_stub_%1:
    push 0                              ; dummy error code
    push %1                             ; interrupt number
    jmp isr_common
%endmacro

; ISR with error code already on stack
%macro ISR_ERR 1
global isr_stub_%1
isr_stub_%1:
    push %1                             ; interrupt number (error code already pushed by CPU)
    jmp isr_common
%endmacro

; exceptions 0-31
ISR_NOERR 0                             ; #DE divide error
ISR_NOERR 1                             ; #DB debug
ISR_NOERR 2                             ; NMI
ISR_NOERR 3                             ; #BP breakpoint
ISR_NOERR 4                             ; #OF overflow
ISR_NOERR 5                             ; #BR bound range
ISR_NOERR 6                             ; #UD invalid opcode
ISR_NOERR 7                             ; #NM no coprocessor
ISR_ERR   8                             ; #DF double fault
ISR_NOERR 9                             ; coprocessor segment overrun
ISR_ERR   10                            ; #TS invalid TSS
ISR_ERR   11                            ; #NP segment not present
ISR_ERR   12                            ; #SS stack fault
ISR_ERR   13                            ; #GP general protection
ISR_ERR   14                            ; #PF page fault
ISR_NOERR 15                            ; reserved
ISR_NOERR 16                            ; #MF x87 FPU error
ISR_ERR 17                              ; #AC alignment check
ISR_NOERR 18                            ; #MC machine check
ISR_NOERR 19                            ; #XM SIMD exception
ISR_NOERR 20                            ; #VE virtualization
ISR_NOERR 21                            ; reserved
ISR_NOERR 22                            ; reserved
ISR_NOERR 23                            ; reserved
ISR_NOERR 24                            ; reserved
ISR_NOERR 25                            ; reserved
ISR_NOERR 26                            ; reserved
ISR_NOERR 27                            ; reserved
ISR_NOERR 28                            ; reserved
ISR_NOERR 29                            ; reserved
ISR_ERR   30                            ; #SX security exception (pushes error code)
ISR_NOERR 31                            ; reserved


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; IRQ STUBS (hardware interrupts 0-15) ;;;
;;; mapped to vectors 32-47 after PIC remap ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%macro IRQ_STUB 2
global irq_stub_%1
irq_stub_%1:
    push 0                              ; dummy error code
    push %2                             ; vector number (32+)
    jmp irq_common
%endmacro

IRQ_STUB 0,  32                         ; PIT timer
IRQ_STUB 1,  33                         ; keyboard
IRQ_STUB 2,  34                         ; cascade
IRQ_STUB 3,  35                         ; COM2
IRQ_STUB 4,  36                         ; COM1
IRQ_STUB 5,  37                         ; LPT2
IRQ_STUB 6,  38                         ; floppy
IRQ_STUB 7,  39                         ; LPT1 / spurious
IRQ_STUB 8,  40                         ; RTC
IRQ_STUB 9,  41                         ; free
IRQ_STUB 10, 42                         ; free
IRQ_STUB 11, 43                         ; free
IRQ_STUB 12, 44                         ; PS/2 mouse
IRQ_STUB 13, 45                         ; FPU
IRQ_STUB 14, 46                         ; primary ATA
IRQ_STUB 15, 47                         ; secondary ATA
IRQ_STUB 16, 48                         ; APIC timer
IRQ_STUB 17, 255                        ; APIC spurious
IRQ_STUB 18, 254                        ; SMP reschedule IPI


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; INT_COMMON -- shared interrupt preamble/epilogue ;;;
;;; builds registers_t on stack, calls C dispatcher ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%macro INT_COMMON 1
    ; CPU already pushed: SS, RSP, RFLAGS, CS, RIP
    ; stub macro pushed: error_code, int_no
    ; now save all general-purpose regs
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    cld                                 ; SysV ABI requires DF=0
    mov rdi, rsp                        ; arg1 = pointer to registers_t on stack
    mov rbx, rsp
    cmp byte [rel g_use_xsave], 0
    jne %%use_xsave
    sub rsp, 512
    and rsp, -16
    fxsave [rsp]
    call %1
    fxrstor [rsp]
    mov rsp, rbx
    jmp %%fpu_done
%%use_xsave:
    sub rsp, 1024
    and rsp, -64
    xor eax, eax
    mov [rsp + 512], rax
    mov [rsp + 520], rax
    mov [rsp + 528], rax
    mov [rsp + 536], rax
    mov [rsp + 544], rax
    mov [rsp + 552], rax
    mov [rsp + 560], rax
    mov [rsp + 568], rax
    mov eax, 7
    xor edx, edx
    xsave [rsp]
    mov rdi, rbx
    call %1
    mov eax, 7
    xor edx, edx
    xrstor [rsp]
    mov rsp, rbx
%%fpu_done:

    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax

    add rsp, 16                         ; pop int_no + error_code
    iretq
%endmacro

isr_common:
    INT_COMMON isr_dispatch

irq_common:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    cld                                 ; SysV ABI requires DF=0
    mov rdi, rsp                        ; arg1 = pointer to registers_t on stack
    mov rbx, rsp
    cmp byte [rel g_irq_has_user_handler], 0
    jne .irq_with_fpu
    and rsp, -16
    call irq_dispatch
    mov rsp, rbx
    jmp .irq_done
.irq_with_fpu:
    cmp byte [rel g_use_xsave], 0
    jne .irq_with_xsave
    sub rsp, 512
    and rsp, -16
    fxsave [rsp]
    call irq_dispatch
    fxrstor [rsp]
    mov rsp, rbx
    jmp .irq_done
.irq_with_xsave:
    sub rsp, 1024
    and rsp, -64
    xor eax, eax
    mov [rsp + 512], rax
    mov [rsp + 520], rax
    mov [rsp + 528], rax
    mov [rsp + 536], rax
    mov [rsp + 544], rax
    mov [rsp + 552], rax
    mov [rsp + 560], rax
    mov [rsp + 568], rax
    mov eax, 7
    xor edx, edx
    xsave [rsp]
    mov rdi, rbx
    call irq_dispatch
    mov eax, 7
    xor edx, edx
    xrstor [rsp]
    mov rsp, rbx
.irq_done:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax

    add rsp, 16                         ; pop int_no + error_code
    iretq


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; STUB TABLES -- used by idt.c loop init ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

section .data

global isr_stub_table
isr_stub_table:
%assign i 0
%rep 32
    dq isr_stub_ %+ i
%assign i i+1
%endrep

global irq_stub_table
irq_stub_table:
%assign i 0
%rep 19
    dq irq_stub_ %+ i
%assign i i+1
%endrep
