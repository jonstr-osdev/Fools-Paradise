;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 03-07-2026
;;;     - Stage 1 MBR
;;;     - 512 bytes, loaded by BIOS to 0x7C00
;;;     - Loads Stage 2 from disk via LBA
;;;     - Jumps to Stage 2
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

[BITS 16]
[org 0x7C00]

%include "inc/constants.asm"
%include "inc/macros.asm"

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; ENTRY POINT ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

_start:
    cli
    cld

    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, _16BIT_STACK_TOP

    mov [BOOT_DRIVE], dl                ; BIOS passes boot drive in dl

    sti                                 ; re-enable interrupts after stack setup

    ; sign of life
    mov si, _msg_boot
    call _print_string_16r

    ; load stage 2 from disk
    call _lba_read_16r

    ; jump to stage 2
    jmp STAGE2_LOAD_SEG:STAGE2_LOAD_OFF

    jmp $                               ; should never reach here


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; DATA ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

_msg_boot db 'MBR', 0

BOOT_DRIVE db 0


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; 16-BIT SUBROUTINES ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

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


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
; _lba_read_16r: reads sectors from disk using LBA
;   - uses DAP at dap_packet
;   - uses BOOT_DRIVE for drive number
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
_lba_read_16r:
    pusha

    ; verify INT 13h extensions are available
    mov ah, INT13_CHECK_EXT
    mov bx, INT13_EXT_SIG_IN
    mov dl, [BOOT_DRIVE]
    int 0x13
    jc .lba_no_ext
    cmp bx, INT13_EXT_SIG_OUT
    jne .lba_no_ext
    test cl, 1
    jz .lba_no_ext

    ; read with retries
    mov cx, DISK_READ_RETRIES
.lba_retry:
    push cx
    mov word [dap_packet + DAP_SECTORS], STAGE2_SECTORS
    mov si, dap_packet
    mov ah, INT13_EXT_READ
    mov dl, [BOOT_DRIVE]
    int 0x13
    pop cx
    jnc .lba_read_ok

    ; reset disk and retry
    push cx
    xor ah, ah
    mov dl, [BOOT_DRIVE]
    int 0x13
    pop cx
    dec cx
    jnz .lba_retry

    ; all retries exhausted
    mov si, _msg_disk_err
    call _print_string_16r
    jmp $

.lba_no_ext:
    mov si, _msg_no_lba
    call _print_string_16r
    jmp $

.lba_read_ok:
    popa
    ret

_msg_disk_err db 'DISK ERR', 0
_msg_no_lba   db 'NO LBA', 0


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; DISK ADDRESS PACKET ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

dap_packet:
    db DAP_SIZE                         ; size of DAP (16 bytes)
    db 0                                ; reserved
    dw STAGE2_SECTORS                   ; number of sectors to read
    dw STAGE2_LOAD_OFF                  ; offset of buffer
    dw STAGE2_LOAD_SEG                  ; segment of buffer
    dq STAGE2_LBA_START                 ; starting LBA


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; BOOT SIGNATURE ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

    times 446-($-$$) db 0               ; pad to partition table
    db 0x80, 0x00, 0x22, 0x00, 0x7F, 0xFE, 0xFF, 0xFF
    dd FPFS_PARTITION_LBA, 0x00020000
    times 48 db 0
    dw MBR_BOOT_SIG_MAGIC               ; MBR boot signature
