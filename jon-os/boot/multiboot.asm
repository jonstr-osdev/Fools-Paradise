;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 06-2025
;;;     - Multiboot 2 compatibility shim
;;;     - GRUB enters in 32-bit protected mode -> sets up 64-bit -> _start
;;;     - BIOS MBR boot enters at 0x100000 -> jmp _start bypasses all of this
;;;     - Page table setup shared with boot64.asm via inc/paging.asm
;;;     - 64-bit GDT shared with BIOS path via gdt.asm
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

[BITS 32]

section .multiboot

;; First instruction at 0x100000: jump to _start (BIOS boot path)
;; MUST be before any data (%include gdt.asm emits tables)
extern _start
jmp _start

%define __MULTIBOOT__
%include "gdt.asm"

;; Page table setup (shared subroutine, called from _multiboot_entry below)
%include "inc/paging.asm"

;; Align to 8 bytes for Multiboot 2 header
align 8

;; Multiboot 2 header
MULTIBOOT2_MAGIC     equ 0xE85250D6
MULTIBOOT2_ARCH_X86  equ 0

mb2_header_start:
    dd MULTIBOOT2_MAGIC
    dd MULTIBOOT2_ARCH_X86
    dd mb2_header_end - mb2_header_start
    dd -(MULTIBOOT2_MAGIC + MULTIBOOT2_ARCH_X86 + (mb2_header_end - mb2_header_start))

    ;; framebuffer tag -- request 1920x1080x32
    align 8
    dw 5            ; type = framebuffer
    dw 0            ; flags (not optional)
    dd 20           ; size of this tag
    dd 1920         ; width
    dd 1080         ; height
    dd 32           ; depth

    ;; end tag
    align 8
    dw 0            ; type = end
    dw 0            ; flags
    dd 8            ; size
mb2_header_end:

align 16
_mb_stack_bottom:
    times 64 db 0
_mb_stack_top:


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; MULTIBOOT 2 ENTRY POINT (GRUB)
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

global _multiboot_entry
_multiboot_entry:
    cli
    cld
    mov esp, _mb_stack_top
    cmp eax, 0x36D76289
    jne .mb_halt
    ;; EAX = 0x36D76289 (magic), EBX = multiboot info pointer
    ;; Save in callee-saved registers for the mode switch
    mov esi, ebx            ; save MB2 info pointer
    mov edi, eax            ; save magic

    pushfd
    pop eax
    mov ecx, eax
    xor eax, 1 << CPU_ID_BIT
    push eax
    popfd
    pushfd
    pop eax
    push ecx
    popfd
    cmp eax, ecx
    je .mb_halt
    mov eax, CPUID_EXT_BASE
    cpuid
    cmp eax, CPUID_EXT_FEATURES
    jb .mb_halt
    mov eax, CPUID_EXT_FEATURES
    cpuid
    test edx, 1 << CPU_LM_BIT
    jz .mb_halt

    test esi, esi
    jz .mb_setup_pt
    mov ecx, [esi]
    cmp ecx, 8
    jb .mb_setup_pt
    cmp ecx, 0x8000
    jbe .mb_mbi_sz_ok
    mov ecx, 0x8000
.mb_mbi_sz_ok:
    lea edx, [esi + ecx]
    cmp esi, PAGE_TABLE_END
    jae .mb_chk_bi
    cmp edx, PAGE_PML4T
    ja .mb_reloc_mbi
.mb_chk_bi:
    cmp esi, LM_STACK_TOP
    jae .mb_setup_pt
    cmp edx, BOOT_INFO_BASE
    jbe .mb_setup_pt
.mb_reloc_mbi:
    push edi
    mov edi, 0x40000
    rep movsb
    sub edi, 0x40000
    mov [0x40000], edi
    pop edi
    mov esi, 0x40000

.mb_setup_pt:
    ;; set up page tables (shared subroutine -- clobbers EAX,EBX,ECX,EDX,EDI)
    push esi
    push edi
    call _setup_page_tables
    pop edi
    pop esi
    ;; point CR3 to PML4T
    mov eax, PAGE_PML4T
    mov cr3, eax

    ;; enable PAE + PSE
    mov eax, cr4
    or eax, (1 << PAE_BIT) | (1 << PSE_BIT)
    mov cr4, eax

    ;; set LM in IA32_EFER
    mov ecx, IA32_EFER
    rdmsr
    or eax, 1 << EFER_LM_BIT
    wrmsr

    ;; enable paging
    mov eax, cr0
    or eax, 1 << PAGING_BIT
    mov cr0, eax

    ;; load 64-bit GDT (shared with BIOS path via gdt.asm)
    lgdt [gdt64_descriptor]

    ;; far jump to 64-bit code
    jmp GDT64_CODE_SEG:mb_long_mode_start

.mb_halt:
    hlt
    jmp .mb_halt


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; 64-BIT ENTRY (after GRUB -> long mode)
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

[BITS 64]
DEFAULT ABS

mb_long_mode_start:
    cli
    cld

    ;; null out data segment registers
    xor ax, ax
    mov ss, ax
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax

    ;; enable SSE
    mov rax, cr0
    and ax, ~((1 << CR0_EM) | (1 << 3))
    or ax, (1 << CR0_MP)
    mov cr0, rax
    mov rax, cr4
    or ax, (1 << CR4_OSFXSR) | (1 << CR4_OSXMMEXCPT)
    mov cr4, rax
    fninit

    ;; set up stack
    mov rsp, LM_STACK_TOP
    mov dword [rsp - 8], 0x1F80
    ldmxcsr [rsp - 8]

    ;; debug: print sign of life to serial
    mov dx, DEBUG_SERIAL_PORT
    mov al, 'M'
    out dx, al
    mov al, 'B'
    out dx, al
    mov al, '2'
    out dx, al
    mov al, CHAR_CR
    out dx, al
    mov al, CHAR_LF
    out dx, al

    ;; ──────────────────────────────────────────────────────────────
    ;; Parse Multiboot 2 info tags → populate boot_info at 0x70000
    ;;
    ;; RSI = MB2 info struct pointer (GRUB EBX, saved as ESI in 32-bit,
    ;;        zero-extended to RSI on mode switch).
    ;; MB2 info layout: [total_size u32][reserved u32][tags @ +8 ...]
    ;; Each tag: [type u32][size u32][payload...], 8-byte aligned.
    ;; Type 0 = end, type 6 = memory map, type 8 = framebuffer.
    ;; ──────────────────────────────────────────────────────────────

    ;; zero e820_count so if no mmap tag is found, count stays 0
    mov dword [BOOT_INFO_E820_COUNT], 0
    mov rdi, BOOT_INFO_VBE_ADDR
    mov ecx, 13
    xor eax, eax
    rep stosb
    mov rdi, BOOT_INFO_DRIVE_ADDR
    mov ecx, DRIVE_PARAMS_BUF_SIZE
    rep stosb
    mov byte [BOOT_INFO_BOOT_DRIVE_ADDR], 0xFF
    mov byte [BOOT_INFO_BOOT_DRIVE_ADDR + 1], 0
    test rsi, rsi
    jz .mb2_tags_done
    mov ecx, [rsi]
    cmp ecx, 16
    jb .mb2_tags_done
    lea r11, [rsi + rcx]

    ;; walk tags starting at RSI + 8
    lea rbx, [rsi + 8]

.mb2_tag_loop:
    lea rax, [rbx + 8]
    cmp rax, r11
    ja .mb2_tags_done
    mov eax, [rbx]              ; tag type
    mov ecx, [rbx + 4]          ; tag size

    test eax, eax               ; type 0 = end tag
    jz .mb2_tags_done

    cmp ecx, 8
    jb .mb2_tags_done
    lea rdx, [rbx + rcx]
    cmp rdx, r11
    ja .mb2_tags_done

    cmp eax, 6
    je .mb2_parse_mmap

    cmp eax, 8
    je .mb2_parse_fb

.mb2_next_tag:
    ;; next tag = align_up(current + size, 8)
    add rbx, rcx
    add rbx, 7
    and rbx, -8
    jmp .mb2_tag_loop


    ;; ── MEMORY MAP (tag type 6) ─────────────────────────────────
    ;; +8:  entry_size (u32)   -- size of each entry (typically 24)
    ;; +12: entry_version (u32)
    ;; +16: entries start
    ;; Entry layout matches E820: base(u64) len(u64) type(u32) rsv(u32)
    ;; ────────────────────────────────────────────────────────────
.mb2_parse_mmap:
    cmp ecx, 16
    jb .mb2_next_tag
    mov edx, [rbx + 8]         ; entry_size from tag header
    cmp edx, E820_MIN_ENTRY_SIZE
    jb .mb2_next_tag
    mov eax, ecx               ; eax = total tag size
    sub eax, 16                ; subtract 16-byte tag header
    xor r8d, r8d               ; r8d = entry count
    lea rsi, [rbx + 16]        ; rsi = source entries
    mov rdi, BOOT_INFO_E820_ADDR

.mb2_mmap_copy:
    cmp eax, edx
    jb .mb2_mmap_done
    cmp r8d, E820_MAX_ENTRIES
    jge .mb2_mmap_done

    ;; copy one 24-byte e820 entry
    mov r9, [rsi + 8]           ; length
    test r9, r9
    jz .mb2_mmap_next
    mov r10, [rsi]              ; base
    mov [rdi], r10
    mov [rdi + 8], r9
    mov r10d, [rsi + 16]        ; type
    mov [rdi + 16], r10d
    mov r10d, 1                 ; reserved / ext_attr
    mov [rdi + 20], r10d

    add rdi, E820_ENTRY_SIZE    ; dst += 24
    inc r8d
.mb2_mmap_next:
    add rsi, rdx                ; src += entry_size (from tag)
    sub eax, edx                ; remaining -= entry_size
    jmp .mb2_mmap_copy

.mb2_mmap_done:
    mov [BOOT_INFO_E820_COUNT], r8d

    ;; debug: print "E8" + count digit
    push rdx
    mov dx, DEBUG_SERIAL_PORT
    mov al, 'E'
    out dx, al
    mov al, '8'
    out dx, al
    mov al, ':'
    out dx, al
    ;; print count as decimal (0-9 for single digit, else '!')
    cmp r8d, 9
    ja .mb2_mmap_big
    lea eax, [r8d + '0']
    jmp .mb2_mmap_print_count
.mb2_mmap_big:
    mov al, '!'                 ; more than 9 entries
.mb2_mmap_print_count:
    out dx, al
    mov al, ' '
    out dx, al
    pop rdx

    ;; reload ecx (tag size) for .mb2_next_tag
    mov ecx, [rbx + 4]
    jmp .mb2_next_tag


    ;; ── FRAMEBUFFER (tag type 8) ────────────────────────────────
    ;; +8:  fb_addr  (u64)     → vbe_info_t.fb_addr  (u32)
    ;; +16: fb_pitch (u32)     → vbe_info_t.pitch    (u16)
    ;; +20: fb_width (u32)     → vbe_info_t.width    (u16)
    ;; +24: fb_height(u32)     → vbe_info_t.height   (u16)
    ;; +28: fb_bpp   (u8)      → vbe_info_t.bpp      (u8)
    ;; ────────────────────────────────────────────────────────────
.mb2_parse_fb:
    cmp ecx, 38
    jb .mb2_next_tag
    cmp byte [rbx + 29], 1
    jne .mb2_next_tag
    cmp byte [rbx + 28], 32
    jne .mb2_next_tag
    cmp dword [rbx + 12], 0
    jne .mb2_next_tag
    cmp dword [rbx + 8], 0
    je .mb2_next_tag
    cmp byte [rbx + 32], 16
    jne .mb2_next_tag
    cmp byte [rbx + 33], 8
    jne .mb2_next_tag
    cmp byte [rbx + 34], 8
    jne .mb2_next_tag
    cmp byte [rbx + 35], 8
    jne .mb2_next_tag
    cmp byte [rbx + 36], 0
    jne .mb2_next_tag
    cmp byte [rbx + 37], 8
    jne .mb2_next_tag
    cmp dword [rbx + 16], 0xFFFF
    ja .mb2_next_tag
    cmp dword [rbx + 20], 0xFFFF
    ja .mb2_next_tag
    cmp dword [rbx + 24], 0xFFFF
    ja .mb2_next_tag
    mov eax, [rbx + 8]
    mov [BOOT_INFO_VBE_ADDR + VBE_BI_FB_OFF], eax

    mov eax, [rbx + 20]
    mov [BOOT_INFO_VBE_ADDR + VBE_BI_WIDTH_OFF], ax

    mov eax, [rbx + 24]
    mov [BOOT_INFO_VBE_ADDR + VBE_BI_HEIGHT_OFF], ax

    mov eax, [rbx + 16]
    mov [BOOT_INFO_VBE_ADDR + VBE_BI_PITCH_OFF], ax

    movzx eax, byte [rbx + 28]
    mov [BOOT_INFO_VBE_ADDR + VBE_BI_BPP_OFF], al

    mov word [BOOT_INFO_VBE_ADDR + VBE_BI_MODE_OFF], 0

    ;; debug: print "FB "
    push rdx
    mov dx, DEBUG_SERIAL_PORT
    mov al, 'F'
    out dx, al
    mov al, 'B'
    out dx, al
    mov al, ' '
    out dx, al
    pop rdx

    ;; reload ecx (tag size) for .mb2_next_tag
    mov ecx, [rbx + 4]
    jmp .mb2_next_tag


.mb2_tags_done:
    ;; debug: print newline after tag info
    mov dx, DEBUG_SERIAL_PORT
    mov al, CHAR_CR
    out dx, al
    mov al, CHAR_LF
    out dx, al

    ;; pass boot info base address in RDI (SysV AMD64 first arg)
    mov rdi, BOOT_INFO_BASE

    ;; jump to kernel entry
    jmp _start
