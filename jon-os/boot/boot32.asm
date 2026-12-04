;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 03-07-2026
;;;     - Stage 2: 32-bit protected mode
;;;     - Load GDT, enter protected mode
;;;     - CPUID / PAE / long mode checks
;;;     - Hands off to boot64
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%include "inc/constants.asm"

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; ENTER PROTECTED MODE ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

[BITS 16]

_enter_protected_mode:
    cli

    o32 lgdt [gdt32_descriptor]

    mov eax, cr0
    or eax, CR0_PE                      ; set PE bit
    mov cr0, eax

    jmp GDT32_CODE_SEG:.init_pm         ; far jump to flush pipeline


[BITS 32]

.init_pm:
    mov ax, GDT32_DATA_SEG
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, PM_STACK_TOP

    PRINT_DBG_SERIAL _msg_pm

    ; kernel already at KERNEL_LOAD_ADDR (0x100000) -- loaded via
    ; INT 15h AH=87h bounce-copy in boot16. No relocation needed.

    ; check CPU capabilities before going further
    call _check_cpuid
    call _check_long_mode

    jmp _enter_long_mode


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; DATA ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

_msg_pm: MAKE_DEBUG_STRING "STAGE2:32"

_msg_no_cpuid: MAKE_DEBUG_STRING "ERR: CPUID not supported"
_msg_no_long_mode: MAKE_DEBUG_STRING "ERR: Long mode not supported"


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; CPUID CHECK ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

_check_cpuid:
    pushfd
    pop eax
    mov ecx, eax
    xor eax, 1 << CPU_ID_BIT           ; flip ID bit
    push eax
    popfd
    pushfd
    pop eax
    push ecx
    popfd                               ; restore original flags
    cmp eax, ecx
    je .no_cpuid
    ret

.no_cpuid:
    PRINT_DBG_SERIAL _msg_no_cpuid
.no_cpuid_halt:
    hlt
    jmp .no_cpuid_halt


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; LONG MODE CHECK ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

_check_long_mode:
    mov eax, CPUID_EXT_BASE
    cpuid
    cmp eax, CPUID_EXT_FEATURES
    jb .no_long_mode                    ; extended functions not supported

    mov eax, CPUID_EXT_FEATURES
    cpuid
    test edx, 1 << CPU_LM_BIT
    jz .no_long_mode
    ret

.no_long_mode:
    PRINT_DBG_SERIAL _msg_no_long_mode
.no_long_mode_halt:
    hlt
    jmp .no_long_mode_halt


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; DEBUG SERIAL OUTPUT ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
; i_print_dbg_serial: prints a C string to debug port
;   - param: esi = pointer to zero-terminated string
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
i_print_dbg_serial:
    push eax
    push edx
    push esi

    cld
    mov dx, DEBUG_SERIAL_PORT

.loop:
    lodsb
    test al, al
    jz .done
    out dx, al
    jmp .loop

.done:
    pop esi
    pop edx
    pop eax
    ret
