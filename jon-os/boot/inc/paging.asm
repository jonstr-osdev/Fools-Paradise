;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 03-23-2026
;;;     - Shared page table setup (32GB identity map)
;;;     - Included by boot64.asm (BIOS) and multiboot.asm (GRUB)
;;;     - Must be included in a [BITS 32] context
;;;     - Requires inc/constants.asm to be included first
;;;     - Clobbers: EAX, EBX, ECX, EDX, EDI
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%ifndef __PAGING_ASM__
%define __PAGING_ASM__


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
; _setup_page_tables: identity-maps 32 GB
;   - checks for 1GB page support (CPUID 80000001h)
;   - if supported: PML4T -> PDPT with 32 x 1GB entries
;   - else:         PML4T -> PDPT -> 32 PDs with 2MB entries
;   - page tables live at fixed addresses (PAGE_PML4T etc)
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
_setup_page_tables:
    ; zero all page table memory
    cld                                 ; ensure forward fill
    mov edi, PAGE_PML4T
    xor eax, eax
    mov ecx, PAGE_TABLE_BYTES / 4       ; dwords to clear
    rep stosd

    ; PML4T[0] -> PDPT  (present + writable)
    mov dword [PAGE_PML4T], PAGE_PDPT | PT_PRESENT_RW

    ; check for 1GB page support
    mov eax, CPUID_EXT_FEATURES
    cpuid
    test edx, 1 << CPU_1GB_PAGE_BIT
    jnz .use_1gb_pages

    ; ---- 2MB pages path ----
    ; PDPT[0..31] -> PD[0..31]
    mov ecx, IDENTITY_MAP_GB
    mov edi, PAGE_PDPT
    mov eax, PAGE_PDS | PT_PRESENT_RW    ; present + writable
.pdpt_fill_2mb:
    mov [edi], eax
    mov dword [edi + 4], 0              ; upper 32 bits = 0 (PDs < 4GB)
    add eax, PAGE_SIZE_4K               ; next PD
    add edi, PT_ENTRY_SIZE
    loop .pdpt_fill_2mb

    ; PD[i][j] = 2MB page at physical (i*512 + j) * 2MB
    mov ecx, IDENTITY_MAP_GB * 512      ; 16384 total PD entries
    mov edi, PAGE_PDS
    xor eax, eax                        ; phys addr low  = 0
    xor edx, edx                        ; phys addr high = 0
.pd_fill_2mb:
    mov ebx, eax
    or ebx, PT_PRESENT_RW_PS            ; present + writable + PS (2MB)
    mov [edi], ebx
    mov [edi + 4], edx
    add eax, PAGE_2MB                   ; + 2MB
    adc edx, 0                          ; carry into upper 32 bits
    add edi, PT_ENTRY_SIZE
    loop .pd_fill_2mb
    ret

.use_1gb_pages:
    ; ---- 1GB pages path ----
    ; PDPT[0..31] = 1GB page at physical i * 1GB
    mov ecx, IDENTITY_MAP_GB
    mov edi, PAGE_PDPT
    xor eax, eax                        ; phys addr low  = 0
    xor edx, edx                        ; phys addr high = 0
.pdpt_fill_1gb:
    mov ebx, eax
    or ebx, PT_PRESENT_RW_PS            ; present + writable + PS (1GB)
    mov [edi], ebx
    mov [edi + 4], edx
    add eax, PAGE_1GB                   ; + 1GB
    adc edx, 0                          ; carry into upper 32 bits
    add edi, PT_ENTRY_SIZE
    loop .pdpt_fill_1gb
    ret


%endif ; __PAGING_ASM__
