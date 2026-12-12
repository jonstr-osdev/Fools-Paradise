;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 03-07-2026
;;;     - Shared constants
;;;     - Memory addresses, ports, bit positions
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%ifndef __CONSTANTS_ASM__
%define __CONSTANTS_ASM__


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; CHARACTERS ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%define CHAR_CR                 0x0D
%define CHAR_LF                 0x0A


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; MEMORY LAYOUT ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

MBR_BOOT_SIG_MAGIC      equ 0xAA55

_16BIT_STACK_TOP        equ 0x7C00      ; stack grows down below MBR

STAGE2_LOAD_SEG         equ 0x0000      ; segment for stage 2 load
STAGE2_LOAD_OFF         equ 0x7E00      ; offset for stage 2 load (right after MBR)
STAGE2_LBA_START        equ 1           ; LBA sector 1 (sector after MBR)
STAGE2_SECTORS          equ 32          ; number of sectors to load (16 KB)

PM_STACK_TOP            equ 0x80000     ; protected mode stack
LM_STACK_TOP            equ 0x80000     ; long mode stack

KERNEL_LOAD_ADDR        equ 0x100000    ; 1 MB

;; FPFS partition starts right after stage2
FPFS_PARTITION_LBA      equ 33          ; superblock disk LBA
FPFS_MAGIC              equ 0x53465046  ; 'FPFS' little-endian
FPFS_SUPER_KERN_LBA_OFF equ 48          ; offset of kernel_lba in superblock
FPFS_SUPER_KERN_SZ_OFF  equ 52          ; offset of kernel_size in superblock

KERNEL_TEMP_SEG         equ 0x3200      ; real-mode segment for bounce buffer
KERNEL_TEMP_OFF         equ 0x0000      ; real-mode offset for bounce buffer
KERNEL_TEMP_ADDR        equ 0x32000     ; flat address (right after page tables)
                                        ; used as bounce buffer for INT 15h
                                        ; AH=87h kernel load


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; PAGE TABLES (fixed addresses, below stage 2)
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

PAGE_PML4T              equ 0x10000     ; PML4T                  (4 KB)
PAGE_PDPT               equ 0x11000     ; PDPT                   (4 KB)
PAGE_PDS                equ 0x12000     ; page directories start (32 x 4 KB)
PAGE_TABLE_END          equ 0x32000     ; end of page table area
PAGE_TABLE_BYTES        equ (PAGE_TABLE_END - PAGE_PML4T)


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; SCRATCH BUFFERS (16-BIT PHASE)
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

VBE_INFO_BUF            equ 0x2000      ; 512 bytes: VbeInfoBlock
VBE_MODE_BUF            equ 0x2200      ; 256 bytes: VbeModeInfoBlock


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; BOOT INFO SEGMENT / OFFSETS
;;; (for 16-bit seg:off access via ES = BOOT_INFO_SEG)
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

BOOT_INFO_SEG           equ 0x7000
BOOT_INFO_E820_OFF      equ 0x0000      ; E820 entries      -> phys 0x70000
BOOT_INFO_E820_CNT_OFF  equ 0x1000      ; entry count (u32) -> phys 0x71000
BOOT_INFO_VBE_OFF       equ 0x1010      ; VBE mode info     -> phys 0x71010
BOOT_INFO_BOOT_DRIVE_OFF equ 0x101D      ; BIOS DL + valid flag -> phys 0x7101D
BOOT_INFO_DRIVE_OFF     equ 0x2000      ; drive params      -> phys 0x72000

; vbe_info_t field offsets within BOOT_INFO_VBE_OFF
VBE_BI_FB_OFF           equ 0           ; framebuffer addr (u32)
VBE_BI_WIDTH_OFF        equ 4           ; width (u16)
VBE_BI_HEIGHT_OFF       equ 6           ; height (u16)
VBE_BI_PITCH_OFF        equ 8           ; pitch (u16)
VBE_BI_BPP_OFF          equ 10          ; bpp (u8)
VBE_BI_MODE_OFF         equ 11          ; mode number (u16)


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; BOOT INFO ADDRESSES ;;;
;;; (stage 2 stores data here for the kernel)
;;; access from 16-bit: ES = BOOT_INFO_SEG, offset = *_OFF
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

BOOT_INFO_BASE          equ 0x70000

BOOT_INFO_E820_ADDR     equ 0x70000     ; E820 memory map entries
BOOT_INFO_E820_COUNT    equ 0x71000     ; entry count (u32)
BOOT_INFO_VBE_ADDR      equ 0x71010     ; VBE mode info
BOOT_INFO_BOOT_DRIVE_ADDR equ 0x7101D    ; BIOS DL and valid flag
BOOT_INFO_DRIVE_ADDR    equ 0x72000     ; drive parameters


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; DEBUG ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

DEBUG_SERIAL_PORT       equ 0xE9


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; CPU BITS ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

CPU_ID_BIT              equ 21
CPU_LM_BIT              equ 29          ; long mode bit in CPUID ext
CPU_1GB_PAGE_BIT        equ 26          ; 1GB page support in CPUID ext

PAE_BIT                 equ 5
PSE_BIT                 equ 4
PAGING_BIT              equ 31

IA32_EFER               equ 0xC0000080
EFER_LM_BIT             equ 8


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; A20 VERIFICATION
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

A20_TEST_LO_SEG         equ 0x0000
A20_TEST_LO_OFF         equ 0x0500      ; safe scratch byte (BIOS data area end)
A20_TEST_HI_SEG         equ 0xFFFF
A20_TEST_HI_OFF         equ 0x0510      ; wraps to 0x0500 if A20 is off

A20_KBC_TIMEOUT         equ 0xFFFF      ; max iterations for KBC wait loops

KERNEL_SECTORS_PER_READ equ 64          ; max sectors per INT 13h read


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; KBC (i8042) PORTS & COMMANDS ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

KBC_DATA_PORT           equ 0x60       ; keyboard controller data port
KBC_CMD_PORT            equ 0x64       ; keyboard controller command port
KBC_STATUS_IBF          equ 0x02       ; input buffer full (bit 1)
KBC_STATUS_OBF          equ 0x01       ; output buffer full (bit 0)
KBC_CMD_DISABLE_KB      equ 0xAD       ; disable keyboard interface
KBC_CMD_READ_OUTPUT     equ 0xD0       ; read controller output port
KBC_CMD_WRITE_OUTPUT    equ 0xD1       ; write controller output port
KBC_CMD_ENABLE_KB       equ 0xAE       ; enable keyboard interface
KBC_OUTPUT_A20          equ 0x02       ; A20 gate bit in output port


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; FAST A20 (SYSTEM CONTROL PORT A) ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

FAST_A20_PORT           equ 0x92
FAST_A20_ENABLE         equ 0x02       ; bit 1 = A20 gate
FAST_A20_RESET_MASK     equ 0xFE       ; AND mask -- clear bit 0 to avoid reset


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; BIOS INT 15h ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

BIOS_A20_ENABLE         equ 0x2401     ; INT 15h function: enable A20
BIOS_E820_FUNC          equ 0x0000E820 ; INT 15h function: query memory map
BIOS_E820_SMAP          equ 0x534D4150 ; 'SMAP' signature


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; E820 ENTRY LAYOUT ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

E820_ENTRY_SIZE         equ 24         ; ACPI 3.0 entry size (request)
E820_MIN_ENTRY_SIZE     equ 20         ; minimum valid entry size (legacy)
E820_MAX_ENTRIES        equ 170        ; must match boot_info_t.e820[170]

; offsets into an E820 entry
E820_OFF_LEN_LO         equ 8          ; length low dword
E820_OFF_LEN_HI         equ 12         ; length high dword
E820_OFF_EXT_ATTR       equ 20         ; ACPI 3.0 extended attributes byte
E820_EXT_ATTR_VALID     equ 0x01       ; bit 0 = entry is valid/not ignored


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; VBE ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

VBE_GET_INFO            equ 0x4F00     ; INT 10h: get VBE controller info
VBE_GET_MODE_INFO       equ 0x4F01     ; INT 10h: get VBE mode info
VBE_SET_MODE            equ 0x4F02     ; INT 10h: set VBE mode
VBE_SUCCESS             equ 0x004F     ; VBE function success return
VBE_LFB_FLAG            equ 0x4000     ; bit 14 -- use linear framebuffer
VBE_MODE_LIST_END       equ 0xFFFF     ; end-of-mode-list sentinel

; VBE mode attribute bits
VBE_ATTR_SUPPORTED      equ 0x01       ; bit 0 -- mode supported by hardware
VBE_ATTR_LFB            equ 0x80       ; bit 7 -- linear framebuffer available

; pixel format requirements
VBE_BPP_32              equ 32         ; bits per pixel
VBE_MODEL_DIRECT_COLOR  equ 6          ; memory model: direct color

; VbeInfoBlock offsets
VIB_MODE_LIST_OFF       equ 14         ; mode list pointer -- offset word
VIB_MODE_LIST_SEG       equ 16         ; mode list pointer -- segment word

; VbeModeInfoBlock offsets
VMI_ATTRIBUTES          equ 0          ; mode attributes (u16)
VMI_PITCH               equ 16         ; bytes per scanline (u16)
VMI_WIDTH               equ 18         ; X resolution (u16)
VMI_HEIGHT              equ 20         ; Y resolution (u16)
VMI_BPP                 equ 25         ; bits per pixel (u8)
VMI_MEMORY_MODEL        equ 27         ; memory model (u8)
VMI_PHYS_BASE           equ 40         ; physical framebuffer address (u32)


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; INT 13h (DISK) ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

INT13_CHECK_EXT         equ 0x41       ; AH: check extensions present
INT13_EXT_READ          equ 0x42       ; AH: extended read sectors
INT13_GET_PARAMS        equ 0x48       ; AH: get extended drive params
INT13_EXT_SIG_IN        equ 0x55AA     ; BX input signature for AH=41h
INT13_EXT_SIG_OUT       equ 0xAA55     ; BX output signature for AH=41h

DRIVE_PARAMS_BUF_SIZE   equ 30         ; v1.x result buffer size (bytes)

; DAP (Disk Address Packet) offsets
DAP_SECTORS             equ 2          ; sector count (u16)
DAP_BUF_OFF             equ 4          ; buffer offset (u16)
DAP_BUF_SEG             equ 6          ; buffer segment (u16)
DAP_LBA_LO              equ 8          ; LBA low dword
DAP_LBA_HI              equ 12         ; LBA high dword


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; BIOS VIDEO (INT 10h) ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

BIOS_TTY_OUTPUT         equ 0x0E       ; AH: teletype output


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; DISK GEOMETRY ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

SECTOR_SIZE             equ 512        ; bytes per sector
DAP_SIZE                equ 0x10       ; Disk Address Packet size (16 bytes)
DISK_READ_RETRIES       equ 3          ; retry count for disk reads


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; CPUID ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

CPUID_EXT_BASE          equ 0x80000000 ; CPUID extended function base
CPUID_EXT_FEATURES      equ 0x80000001 ; CPUID extended feature flags


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; CR0 BITS ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

CR0_PE                  equ 0x01       ; Protected Mode Enable
CR0_EM                  equ 2
CR0_MP                  equ 1

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; CR4 BITS ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

CR4_OSFXSR              equ 9
CR4_OSXMMEXCPT          equ 0xA

;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; PAGE TABLE FLAGS ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

PT_PRESENT_RW           equ 0x03       ; present + writable
PT_PRESENT_RW_PS        equ 0x83       ; present + writable + page size (2MB/1GB)
PAGE_SIZE_4K            equ 4096       ; 4 KB page
PAGE_2MB                equ 0x200000   ; 2 MB page
PAGE_1GB                equ 0x40000000 ; 1 GB page
PT_ENTRY_SIZE           equ 8          ; bytes per page table entry
IDENTITY_MAP_GB         equ 32         ; gigabytes to identity-map


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; VBE PREFERENCES ;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

VBE_PREF_W              equ 1920       ; preferred resolution width
VBE_PREF_H              equ 1080       ; preferred resolution height


%endif ; __CONSTANTS_ASM__
