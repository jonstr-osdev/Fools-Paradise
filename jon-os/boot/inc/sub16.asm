;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 03-07-2026
;;;     - Shared 16-bit subroutines (included by parent)
;;;     - Requires: constants.asm, [BITS 16] set by parent
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%ifndef __SUB16_ASM__
%define __SUB16_ASM__


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
; _print_string_16r: prints a zero-terminated string
;   - param: si = base addr of string
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
_print_string_16r:
    pusha
    xor bx, bx                          ; page 0 for BIOS teletype
.ps16r_next_char:
    lodsb                               ; load byte at si into al, inc si
    or al, al                           ; check for zero termination
    jz .ps16r_done
    mov ah, BIOS_TTY_OUTPUT             ; BIOS teletype output
    int 0x10
    jmp .ps16r_next_char
.ps16r_done:
    popa
    ret

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; DAP STRUCTURE ;;;
;;;
;;; Offset  Size  Description
;;; 0x00    1     Size of DAP (0x10)
;;; 0x01    1     Reserved (0)
;;; 0x02    2     Number of sectors to read
;;; 0x04    2     Offset of target buffer
;;; 0x06    2     Segment of target buffer
;;; 0x08    8     Starting LBA (absolute sector)
;;;
;;; NOTE: DAP is inlined in mbr.asm to keep stage 1
;;;       self-contained. This file is for reference
;;;       and for stage 2 disk operations if needed.
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
; _lba_read_dap_16r: reads sectors via LBA with 3 retries
;   - param: si = pointer to filled DAP
;   - param: dl = drive number
;   - return: CF set on error (all retries exhausted)
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
_lba_read_dap_16r:
    pusha
    mov bp, si                          ; save DAP pointer
    mov bx, [si + DAP_SECTORS]
    mov dh, dl
    mov cx, DISK_READ_RETRIES           ; retry attempts

.lba_read_retry:
    push cx
    mov si, bp                          ; restore DAP pointer
    mov [si + DAP_SECTORS], bx
    mov dl, dh
    mov ah, INT13_EXT_READ              ; extended read sectors
    int 0x13
    pop cx
    jnc .lba_read_ok

    ; reset disk and retry
    push cx
    xor ah, ah
    mov dl, dh
    int 0x13                            ; dl still has drive number
    pop cx
    dec cx
    jnz .lba_read_retry

    ; all retries exhausted
    popa
    stc                                 ; ensure CF is set
    ret

.lba_read_ok:
    popa
    clc
    ret


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
; _check_lba_support_16r: checks INT 13h extension support
;   - param: dl = drive number
;   - return: CF set if not supported
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
_check_lba_support_16r:
    pusha

    mov ah, INT13_CHECK_EXT
    mov bx, INT13_EXT_SIG_IN
    int 0x13                            ; CF clear if extensions present
    jc .lba_no_support

    cmp bx, INT13_EXT_SIG_OUT           ; BIOS must flip signature
    jne .lba_no_support
    test cl, 1
    jz .lba_no_support

    popa
    clc                                 ; supported
    ret

.lba_no_support:
    popa
    stc                                 ; not supported
    ret


%endif ; __SUB16_ASM__
