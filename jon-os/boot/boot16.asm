;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 03-07-2026
;;;     - Stage 2: 16-bit real mode work
;;;     - A20 gate enable
;;;     - E820 memory map
;;;     - VBE mode enumeration
;;;     - Drive parameter detection
;;;     - Hands off to boot32
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

[BITS 16]
[org 0x7E00]

%include "inc/constants.asm"
%include "inc/macros.asm"

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; STAGE 2 ENTRY POINT ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

stage2_start:
    cli
    cld

    ; sane seg defaults
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, _16BIT_STACK_TOP           ; 0x7C00 -- stack grows down into free RAM below MBR

    ; save boot drive (DL from BIOS, preserved across MBR jmp)
    mov [_boot_drive], dl

    sti                                ; BIOS calls require interrupts enabled

    mov si, _msg_stage2
    call _print_string_16r

    ; DBG: checkpoint before A20
    mov si, _dbg_pre_a20
    call _dbg_serial_16r

    call _enable_a20_16r

    ; DBG: checkpoint after A20
    mov si, _dbg_post_a20
    call _dbg_serial_16r

    call _get_memory_map_16r

    ; DBG: checkpoint after E820
    mov si, _dbg_post_e820
    call _dbg_serial_16r

    call _get_vbe_info_16r

    ; DBG: checkpoint after VBE
    mov si, _dbg_post_vbe
    call _dbg_serial_16r

    call _get_drive_params_16r
    call _load_kernel_16r
    call _enable_a20_16r

    ; DBG: checkpoint after kernel load
    mov si, _dbg_post_kern
    call _dbg_serial_16r

    cli                                ; interrupts off before PM transition

    ; DBG: checkpoint before PM entry
    mov si, _dbg_pre_pm
    call _dbg_serial_16r

    ; hand off to protected mode setup
    jmp _enter_protected_mode


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; DATA ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

_msg_stage2    db 'STAGE2:16', 0
_msg_a20_fail  db 'ERR: A20 FAIL', 0
_msg_e820_fail db 'ERR: E820 FAIL', 0

_boot_drive db 0

; debug checkpoint strings (serial port 0xE9)
_dbg_pre_a20     db 'DBG:pre-a20', 0x0D, 0x0A, 0
_dbg_post_a20    db 'DBG:post-a20', 0x0D, 0x0A, 0
_dbg_post_e820   db 'DBG:post-e820', 0x0D, 0x0A, 0
_dbg_post_vbe    db 'DBG:post-vbe', 0x0D, 0x0A, 0
_dbg_post_kern   db 'DBG:post-kern', 0x0D, 0x0A, 0
_dbg_pre_pm      db 'DBG:pre-pm', 0x0D, 0x0A, 0
_dbg_sb_ok       db 'DBG:sb-ok', 0x0D, 0x0A, 0
_dbg_pre_bounce  db 'DBG:pre-bounce', 0x0D, 0x0A, 0
_dbg_chunk_ok    db 'DBG:chunk-ok', 0x0D, 0x0A, 0
_dbg_bounce_done db 'DBG:bounce-done', 0x0D, 0x0A, 0

; VBE tracking (scratch for mode enumeration)
_vbe_best_mode  dw VBE_MODE_LIST_END
_vbe_best_area  dd 0
_vbe_fb_addr    dd 0
_vbe_width      dw 0
_vbe_height     dw 0
_vbe_pitch      dw 0
_vbe_bpp        db 0
_vbe_exact      db 0                    ; 1 = found exact preferred mode

; drive params buffer for INT 13h AH=48h
_drive_params_buf:
    dw DRIVE_PARAMS_BUF_SIZE             ; buffer size (v1.x)
    times (DRIVE_PARAMS_BUF_SIZE - 2) db 0  ; rest of result buffer


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; A20 GATE ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
; _enable_a20_16r: enables the A20 address line
;   - tries BIOS method first (INT 15h, AX=2401)
;   - falls back to keyboard controller
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
_enable_a20_16r:
    call .a20_check
    jnc .a20_verified                   ; already enabled (some BIOSes do this)

    ; method 1: BIOS (INT 15h, AX=2401)
    mov ax, BIOS_A20_ENABLE
    int 0x15
    jc .a20_try_kbc                     ; CF set = BIOS method failed
    call .a20_check
    jnc .a20_verified

.a20_try_kbc:
    ; method 2: keyboard controller
    cli
    call .a20_wait_input
    jc .a20_kbc_abort
    mov al, KBC_CMD_DISABLE_KB           ; disable keyboard
    out KBC_CMD_PORT, al

    call .a20_wait_input
    jc .a20_kbc_reenable
    mov al, KBC_CMD_READ_OUTPUT          ; read output port
    out KBC_CMD_PORT, al

    call .a20_wait_output
    jc .a20_kbc_reenable
    in al, KBC_DATA_PORT                 ; get output port data
    push ax

    call .a20_wait_input
    jc .a20_kbc_pop_abort
    mov al, KBC_CMD_WRITE_OUTPUT         ; write output port
    out KBC_CMD_PORT, al

    call .a20_wait_input
    jc .a20_kbc_pop_abort
    pop ax
    or al, 0x03                          ; set A20 bit
    out KBC_DATA_PORT, al
    jmp .a20_kbc_reenable

.a20_kbc_pop_abort:
    pop ax

.a20_kbc_reenable:
    call .a20_wait_input
    mov al, KBC_CMD_ENABLE_KB            ; enable keyboard
    out KBC_CMD_PORT, al

    call .a20_wait_input
    sti
    call .a20_check
    jnc .a20_verified
    jmp .a20_try_fast

.a20_kbc_abort:
    sti

.a20_try_fast:
    ; method 3: fast A20 gate (System Control Port A)
    in al, FAST_A20_PORT
    cmp al, 0xFF
    je .a20_fail
    test al, FAST_A20_ENABLE
    jnz .a20_fast_check
    or al, FAST_A20_ENABLE
    and al, FAST_A20_RESET_MASK          ; don't trigger reset (bit 0)
    out FAST_A20_PORT, al
.a20_fast_check:
    call .a20_check
    jnc .a20_verified

.a20_fail:

    ; all methods exhausted
    mov si, _msg_a20_fail
    call _print_string_16r
    jmp $

.a20_verified:
    ret

; .a20_check: tests whether A20 is enabled
;   - returns: CF clear = A20 on, CF set = A20 off
;   - trashes: ax
.a20_check:
    pushf
    cli
    push dx
    push ds
    push si
    push es
    push di

    mov ax, A20_TEST_LO_SEG
    mov ds, ax
    mov si, A20_TEST_LO_OFF             ; DS:SI = 0000:0500

    mov ax, A20_TEST_HI_SEG
    mov es, ax
    mov di, A20_TEST_HI_OFF             ; ES:DI = FFFF:0510 (wraps to 00500 if A20 off)

    ; save original bytes
    mov dl, [ds:si]
    mov dh, [es:di]

    ; write different values
    mov byte [ds:si], 0x00
    mov byte [es:di], 0xFF

    ; if they alias, A20 is off
    mov ah, [ds:si]

    ; restore original bytes
    mov [es:di], dh
    mov [ds:si], dl

    pop di
    pop es
    pop si
    pop ds
    pop dx
    popf

    ; ZF set = aliased = A20 off → set CF
    cmp ah, 0xFF
    je .a20_is_off
    clc
    ret
.a20_is_off:
    stc
    ret

.a20_wait_input:
    push cx
    mov cx, A20_KBC_TIMEOUT
.a20_wi_loop:
    in al, KBC_CMD_PORT
    test al, KBC_STATUS_IBF
    jz .a20_wi_done
    loop .a20_wi_loop
    pop cx
    stc
    ret
.a20_wi_done:
    pop cx
    clc
    ret

.a20_wait_output:
    push cx
    mov cx, A20_KBC_TIMEOUT
.a20_wo_loop:
    in al, KBC_CMD_PORT
    test al, KBC_STATUS_OBF
    jnz .a20_wo_done
    loop .a20_wo_loop
    pop cx
    stc
    ret
.a20_wo_done:
    pop cx
    clc
    ret


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; E820 MEMORY MAP ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
; _get_memory_map_16r: reads BIOS memory map via E820h
;   - stores 24-byte entries at BOOT_INFO_E820_ADDR
;   - stores entry count (u32) at BOOT_INFO_E820_COUNT
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
_get_memory_map_16r:
    push es
    push bp

    mov ax, BOOT_INFO_SEG
    mov es, ax                              ; ES = 0x7000
    xor di, di                              ; DI = 0  -> ES:DI = phys 0x70000
    xor ebx, ebx                            ; continuation value = 0 to start
    xor bp, bp                              ; entry count = 0

.e820_loop:
    mov eax, BIOS_E820_FUNC
    mov ecx, E820_ENTRY_SIZE                ; request 24-byte ACPI 3.0 entry
    mov edx, BIOS_E820_SMAP                 ; 'SMAP' magic
    int 0x15

    jc .e820_fail_or_end                    ; CF set = error or end of map
    cmp eax, BIOS_E820_SMAP                 ; BIOS must echo 'SMAP' in EAX
    jne .e820_fail_or_end   
    cmp ecx, E820_MIN_ENTRY_SIZE            ; valid entry is at least 20 bytes
    jb .e820_skip

    ; skip zero-length entries (base_len_lo and base_len_hi both 0)
    mov eax, [es:di + E820_OFF_LEN_LO]  ; length low
    or eax, [es:di + E820_OFF_LEN_HI]   ; length high
    jz .e820_skip                       ; zero-length → skip

    ; if 24-byte entry, check ACPI 3.0 extended attributes bit 0
    cmp ecx, E820_ENTRY_SIZE
    jb .e820_legacy                         ; 20-byte entry → always accept
    test byte [es:di + E820_OFF_EXT_ATTR], E820_EXT_ATTR_VALID
    jz .e820_skip                           ; bit clear → BIOS says ignore this entry
    jmp .e820_accept

.e820_legacy:
    mov dword [es:di + E820_OFF_EXT_ATTR], E820_EXT_ATTR_VALID

.e820_accept:
    add di, E820_ENTRY_SIZE              ; advance buffer by fixed stride
    inc bp                               ; count++
    cmp bp, E820_MAX_ENTRIES             ; guard: don't overflow boot_info_t.e820[]
    jge .e820_done

.e820_skip:
    test ebx, ebx                       ; EBX = 0 means last entry
    jz .e820_done
    jmp .e820_loop

.e820_fail_or_end:
    ; first call failed → fatal (bp == 0 means no entries at all)
    test bp, bp
    jnz .e820_done
    mov si, _msg_e820_fail
    call _print_string_16r
    jmp $

.e820_done:
    ; store entry count as u32
    movzx eax, bp
    mov [es:BOOT_INFO_E820_CNT_OFF], eax

    pop bp
    pop es
    ret


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; VBE ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
; _get_vbe_info_16r: enumerates VBE modes, picks the
;   preferred 32bpp LFB mode. Prefers VBE_PREF_W x VBE_PREF_H,
;   falls back to largest available if preferred not found.
;   Layout at BOOT_INFO_VBE_ADDR:
;     +0  u32  framebuffer physical address
;     +4  u16  width
;     +6  u16  height
;     +8  u16  pitch (bytes per scanline)
;     +10 u8   bpp
;     +11 u16  mode number
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

_get_vbe_info_16r:
    push es
    push fs

    ; request VBE 2.0+ controller info
    xor ax, ax
    mov es, ax                          ; ES = 0
    mov di, VBE_INFO_BUF                ; ES:DI = 0:0x2000
    mov dword [di], 'VBE2'             ; request VBE 2.0+ data
    mov ax, VBE_GET_INFO
    int 0x10
    cmp ax, VBE_SUCCESS
    jne .vbe_fail

    ; read mode list far pointer (VbeInfoBlock offset 14)
    mov si, [VBE_INFO_BUF + VIB_MODE_LIST_OFF]
    mov ax, [VBE_INFO_BUF + VIB_MODE_LIST_SEG]
    mov fs, ax                          ; FS:SI = mode list

    ; init tracking
    mov dword [_vbe_best_area], 0
    mov word [_vbe_best_mode], VBE_MODE_LIST_END
    mov byte [_vbe_exact], 0            ; 1 = found exact preferred match

.vbe_loop:
    mov cx, [fs:si]                     ; read mode number
    cmp cx, VBE_MODE_LIST_END            ; end of list sentinel
    je .vbe_done_enum

    push si                             ; save mode list position

    ; get mode info for this mode
    mov di, VBE_MODE_BUF                ; ES:DI = 0:0x2200
    push cx
    mov ax, VBE_GET_MODE_INFO
    int 0x10
    pop cx
    cmp ax, VBE_SUCCESS
    jne .vbe_skip

    ; check mode attributes (offset 0): bit 0 = supported, bit 7 = LFB
    mov ax, [VBE_MODE_BUF + VMI_ATTRIBUTES]
    test al, VBE_ATTR_SUPPORTED          ; mode supported?
    jz .vbe_skip
    test al, 0x10
    jz .vbe_skip
    test al, VBE_ATTR_LFB                ; linear framebuffer available?
    jz .vbe_skip

    ; check bpp (offset 25): want 32
    cmp byte [VBE_MODE_BUF + VMI_BPP], VBE_BPP_32
    jne .vbe_skip

    ; check memory model (offset 27): want 6 (direct color)
    cmp byte [VBE_MODE_BUF + VMI_MEMORY_MODEL], VBE_MODEL_DIRECT_COLOR
    jne .vbe_skip
    cmp byte [VBE_MODE_BUF + 31], 8
    jne .vbe_skip
    cmp byte [VBE_MODE_BUF + 32], 16
    jne .vbe_skip
    cmp byte [VBE_MODE_BUF + 33], 8
    jne .vbe_skip
    cmp byte [VBE_MODE_BUF + 34], 8
    jne .vbe_skip
    cmp byte [VBE_MODE_BUF + 35], 8
    jne .vbe_skip
    cmp byte [VBE_MODE_BUF + 36], 0
    jne .vbe_skip
    cmp dword [VBE_MODE_BUF + VMI_PHYS_BASE], 0
    je .vbe_skip

    ; ---- valid 32bpp LFB mode ----

    ; if we already found the exact preferred mode, skip everything else
    cmp byte [_vbe_exact], 1
    je .vbe_skip

    ; check if this IS the preferred mode
    cmp word [VBE_MODE_BUF + VMI_WIDTH], VBE_PREF_W
    jne .vbe_not_preferred
    cmp word [VBE_MODE_BUF + VMI_HEIGHT], VBE_PREF_H
    jne .vbe_not_preferred

    ; exact match -- take it unconditionally
    mov byte [_vbe_exact], 1
    jmp .vbe_save

.vbe_not_preferred:
    ; fallback: pick highest width
    mov ax, [VBE_MODE_BUF + VMI_WIDTH]  ; X resolution
    movzx eax, ax
    movzx edx, word [VBE_MODE_BUF + VMI_HEIGHT]
    imul eax, edx
    cmp eax, [_vbe_best_area]
    jbe .vbe_skip                       ; not better, skip

.vbe_save:
    movzx eax, word [VBE_MODE_BUF + VMI_WIDTH]
    movzx edx, word [VBE_MODE_BUF + VMI_HEIGHT]
    imul eax, edx
    mov [_vbe_best_area], eax
    mov [_vbe_best_mode], cx

    ; save mode info fields
    mov eax, [VBE_MODE_BUF + VMI_PHYS_BASE] ; PhysBasePtr (framebuffer)
    mov [_vbe_fb_addr], eax
    mov ax, [VBE_MODE_BUF + VMI_WIDTH]  ; X resolution
    mov [_vbe_width], ax
    mov ax, [VBE_MODE_BUF + VMI_HEIGHT] ; Y resolution
    mov [_vbe_height], ax
    mov ax, [VBE_MODE_BUF + VMI_PITCH]  ; bytes per scanline
    mov [_vbe_pitch], ax
    mov al, [VBE_MODE_BUF + VMI_BPP]    ; bpp
    mov [_vbe_bpp], al

.vbe_skip:
    pop si                              ; restore mode list position
    add si, 2                           ; advance to next mode
    jmp .vbe_loop

.vbe_done_enum:
    ; did we find anything?
    cmp word [_vbe_best_mode], VBE_MODE_LIST_END
    je .vbe_fail

    ; set the selected mode (bit 14 = use linear framebuffer)
    mov bx, [_vbe_best_mode]
    or bx, VBE_LFB_FLAG
    mov ax, VBE_SET_MODE
    int 0x10
    cmp ax, VBE_SUCCESS
    jne .vbe_fail

    ; copy results to boot info area
    mov ax, BOOT_INFO_SEG
    mov es, ax                          ; ES = 0x7000

    mov eax, [_vbe_fb_addr]
    mov [es:BOOT_INFO_VBE_OFF + VBE_BI_FB_OFF], eax
    mov ax, [_vbe_width]
    mov [es:BOOT_INFO_VBE_OFF + VBE_BI_WIDTH_OFF], ax
    mov ax, [_vbe_height]
    mov [es:BOOT_INFO_VBE_OFF + VBE_BI_HEIGHT_OFF], ax
    mov ax, [_vbe_pitch]
    mov [es:BOOT_INFO_VBE_OFF + VBE_BI_PITCH_OFF], ax
    mov al, [_vbe_bpp]
    mov [es:BOOT_INFO_VBE_OFF + VBE_BI_BPP_OFF], al
    mov ax, [_vbe_best_mode]
    mov [es:BOOT_INFO_VBE_OFF + VBE_BI_MODE_OFF], ax

    jmp .vbe_done                       ; skip sentinel -- success

.vbe_fail:
    ; write sentinel so kernel knows VBE is unavailable
    ; fb_addr = 0 signals "no framebuffer"
    mov ax, BOOT_INFO_SEG
    mov es, ax
    mov dword [es:BOOT_INFO_VBE_OFF + VBE_BI_FB_OFF], 0
    mov word  [es:BOOT_INFO_VBE_OFF + VBE_BI_WIDTH_OFF], 0
    mov word  [es:BOOT_INFO_VBE_OFF + VBE_BI_HEIGHT_OFF], 0
    mov word  [es:BOOT_INFO_VBE_OFF + VBE_BI_PITCH_OFF], 0
    mov byte  [es:BOOT_INFO_VBE_OFF + VBE_BI_BPP_OFF], 0
    mov word  [es:BOOT_INFO_VBE_OFF + VBE_BI_MODE_OFF], 0

.vbe_done:
    pop fs
    pop es
    ret


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; DRIVE PARAMS ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
; _get_drive_params_16r: gets extended drive parameters
;   - checks INT 13h extension support (AH=41h)
;   - reads extended params (AH=48h)
;   - copies 30 bytes to BOOT_INFO_DRIVE_ADDR
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
_get_drive_params_16r:
    push es
    push ds
    pusha

    mov ax, BOOT_INFO_SEG
    mov es, ax
    mov al, [_boot_drive]
    mov [es:BOOT_INFO_BOOT_DRIVE_OFF], al
    mov byte [es:BOOT_INFO_BOOT_DRIVE_OFF + 1], 0
    mov di, BOOT_INFO_DRIVE_OFF
    mov cx, DRIVE_PARAMS_BUF_SIZE
    xor al, al
    rep stosb

    ; check INT 13h extensions support
    mov dl, [_boot_drive]
    call _check_lba_support_16r
    jc .drive_done                      ; CF = not supported

    ; get extended drive parameters
    mov si, _drive_params_buf
    mov word [si], DRIVE_PARAMS_BUF_SIZE ; reset buffer size field
    mov ah, INT13_GET_PARAMS
    mov dl, [_boot_drive]
    int 0x13
    jc .drive_done

    ; copy result to boot info area
    mov ax, BOOT_INFO_SEG
    mov es, ax                          ; ES = 0x7000
    xor ax, ax
    mov ds, ax                          ; DS = 0
    mov si, _drive_params_buf           ; DS:SI = source
    mov di, BOOT_INFO_DRIVE_OFF         ; ES:DI = dest
    mov cx, DRIVE_PARAMS_BUF_SIZE
    rep movsb
    mov ax, BOOT_INFO_SEG
    mov es, ax
    mov byte [es:BOOT_INFO_BOOT_DRIVE_OFF + 1], 1

.drive_done:
    popa
    pop ds
    pop es
    ret


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; KERNEL LOAD ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
; _load_kernel_16r: reads FPFS superblock, extracts
;   kernel_lba + kernel_size, loads kernel dynamically.
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
_load_kernel_16r:
    pusha

    mov dl, [_boot_drive]
    call _check_lba_support_16r
    jc .load_kern_err

    ; --- Step 1: read FPFS superblock (1 sector at FPFS_PARTITION_LBA) ---
    ; Load into a temporary buffer at KERNEL_TEMP_SEG:KERNEL_TEMP_OFF
    mov word [_kernel_dap + DAP_SECTORS], 1
    mov dword [_kernel_dap + DAP_LBA_LO], FPFS_PARTITION_LBA
    mov dword [_kernel_dap + DAP_LBA_HI], 0
    mov word [_kernel_dap + DAP_BUF_OFF], KERNEL_TEMP_OFF
    mov word [_kernel_dap + DAP_BUF_SEG], KERNEL_TEMP_SEG

    mov si, _kernel_dap
    mov dl, [_boot_drive]
    call _lba_read_dap_16r
    jc .load_kern_err

    ; --- Step 2: validate FPFS magic ---
    mov ax, KERNEL_TEMP_SEG
    mov es, ax
    mov eax, [es:KERNEL_TEMP_OFF]          ; first dword = magic
    cmp eax, FPFS_MAGIC
    jne .load_kern_bad_magic

    ; DBG: superblock validated
    mov si, _dbg_sb_ok
    call _dbg_serial_16r

    ; --- Step 3: extract kernel_lba (partition-relative) and kernel_size ---
    mov eax, [es:KERNEL_TEMP_OFF + FPFS_SUPER_KERN_LBA_OFF]  ; kernel_lba (relative)
    add eax, FPFS_PARTITION_LBA                                ; make absolute
    mov [_kern_abs_lba], eax

    mov eax, [es:KERNEL_TEMP_OFF + FPFS_SUPER_KERN_SZ_OFF]   ; kernel_size (bytes)
    test eax, eax
    jz .load_kern_err
    ; convert to sectors: (size + 511) / 512
    add eax, SECTOR_SIZE - 1
    shr eax, 9                              ; divide by 512
    mov [_kern_remaining], eax              ; store sector count

    ; --- Step 4: bounce-copy kernel to high memory via BIOS AH=87h ---
    ; Each iteration: INT 13h reads into bounce buffer at 0x32000,
    ; then INT 15h/AH=87h copies to final address (0x100000+).
    ; The BIOS handles PM transitions internally -- no manual mode switch.

    ; Set up source descriptor once (GDT offset 16): base = 0x32000
    mov word [_bios_gdt + 16], 0xFFFF          ; limit
    mov byte [_bios_gdt + 18], 0x00            ; base [7:0]   (0x032000)
    mov byte [_bios_gdt + 19], 0x20            ; base [15:8]
    mov byte [_bios_gdt + 20], 0x03            ; base [23:16]
    mov byte [_bios_gdt + 21], 0x93            ; access: present, DPL0, data, writable
    mov word [_bios_gdt + 22], 0x0000          ; limit hi + base [31:24]

    mov eax, [_kern_abs_lba]
    mov dword [_kernel_dap + DAP_LBA_LO], eax
    mov dword [_kernel_dap + DAP_LBA_HI], 0
    mov dword [_kern_dest_ptr], KERNEL_LOAD_ADDR  ; 0x100000

    ; DBG: about to start bounce loop
    mov si, _dbg_pre_bounce
    call _dbg_serial_16r

.kern_read_loop:
    mov eax, [_kern_remaining]
    test eax, eax
    jz .kern_read_done

    ; clamp to max per read
    cmp eax, KERNEL_SECTORS_PER_READ
    jbe .kern_chunk_ok
    mov eax, KERNEL_SECTORS_PER_READ
.kern_chunk_ok:
    mov [_kern_chunk], ax
    mov [_kernel_dap + DAP_SECTORS], ax ; sectors this chunk

    ; always read into the same bounce buffer
    mov word [_kernel_dap + DAP_BUF_OFF], KERNEL_TEMP_OFF
    mov word [_kernel_dap + DAP_BUF_SEG], KERNEL_TEMP_SEG

    mov si, _kernel_dap
    mov dl, [_boot_drive]
    call _lba_read_dap_16r
    jc .load_kern_err

    ; DBG: chunk read OK
    mov si, _dbg_chunk_ok
    call _dbg_serial_16r

    ; bookkeeping: advance LBA and remaining count
    movzx ecx, word [_kern_chunk]
    sub [_kern_remaining], ecx
    add [_kernel_dap + DAP_LBA_LO], ecx
    adc dword [_kernel_dap + DAP_LBA_HI], 0

    ; Set up dest descriptor (GDT offset 24): base = _kern_dest_ptr
    mov eax, [_kern_dest_ptr]
    mov word [_bios_gdt + 24], 0xFFFF          ; limit
    mov [_bios_gdt + 26], al                   ; base [7:0]
    mov [_bios_gdt + 27], ah                   ; base [15:8]
    shr eax, 16
    mov [_bios_gdt + 28], al                   ; base [23:16]
    mov byte [_bios_gdt + 29], 0x93            ; access
    mov byte [_bios_gdt + 30], 0x00            ; limit hi / flags
    mov [_bios_gdt + 31], ah                   ; base [31:24]

    ; CX = number of 16-bit words to copy (sectors * 256)
    mov cx, [_kern_chunk]
    shl cx, 8

    ; INT 15h / AH=87h -- block move to extended memory
    push ds
    push es
    xor ax, ax
    mov es, ax                                 ; ES = 0
    mov ds, ax                                 ; DS = 0
    mov si, _bios_gdt
    mov ah, 0x87
    int 0x15
    pop es
    pop ds
    jc .load_kern_err

    ; DBG: copy OK
    mov dx, DEBUG_SERIAL_PORT
    mov al, 'C'
    out dx, al

    ; advance destination pointer: sectors * 512
    movzx eax, word [_kern_chunk]
    shl eax, 9
    add [_kern_dest_ptr], eax

    jmp .kern_read_loop

.kern_read_done:
    ; DBG: bounce loop finished
    mov si, _dbg_bounce_done
    call _dbg_serial_16r

    popa
    ret

.load_kern_bad_magic:
    mov si, _msg_kern_magic_err
    call _print_string_16r
    jmp $

.load_kern_err:
    mov si, _msg_kern_err
    call _print_string_16r
    jmp $

_msg_kern_err db 'KERN LOAD ERR', 0
_msg_kern_magic_err db 'FPFS BAD MAGIC', 0

_kern_remaining dd 0
_kern_abs_lba   dd 0
_kern_dest_ptr  dd 0                    ; destination pointer (high memory)
_kern_chunk     dw 0

; 48-byte GDT for INT 15h AH=87h block move
; entries 0,1,4,5 must be zero; 2=source, 3=destination
_bios_gdt:
    times 48 db 0

_kernel_dap:
    db DAP_SIZE                         ; DAP size
    db 0                                ; reserved
    dw 0                                ; sectors to read (filled per chunk)
    dw KERNEL_TEMP_OFF                  ; buffer offset
    dw KERNEL_TEMP_SEG                  ; buffer segment
    dq FPFS_PARTITION_LBA               ; starting LBA (overwritten dynamically)


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; 16-BIT SERIAL DEBUG OUTPUT
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
; _dbg_serial_16r: prints a zero-terminated string
;   to the QEMU debug serial port (0xE9)
;   - param: si = pointer to string
;   - trashes: nothing (all regs saved)
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
_dbg_serial_16r:
    pusha
    mov dx, DEBUG_SERIAL_PORT
.dbg_s16_loop:
    lodsb
    test al, al
    jz .dbg_s16_done
    out dx, al
    jmp .dbg_s16_loop
.dbg_s16_done:
    popa
    ret


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; SHARED 16-BIT SUBROUTINES ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%include "inc/sub16.asm"


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; STAGE 2 FILE INCLUDES ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%include "gdt.asm"
%include "boot32.asm"
%include "boot64.asm"
