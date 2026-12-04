ENTRY(_multiboot_entry)
OUTPUT_FORMAT(elf64-x86-64)

SECTIONS
{
    /* must match KERNEL_LOAD_ADDR in boot/inc/constants.asm */
    . = 0x100000;

    .multiboot ALIGN(4K) : ALIGN(4K)
    {
        *(.multiboot)
    }

    .text ALIGN(4K) : ALIGN(4K)
    {
        *(.text.entry)
        *(.text .text.* .ltext .ltext.*)
    }

    .rodata ALIGN(4K) : ALIGN(4K)
    {
        *(.rodata .rodata.* .lrodata .lrodata.*)
    }

    .mosl_exports ALIGN(8) : ALIGN(8)
    {
        __mosl_exports_start = .;
        KEEP(*(.mosl_exports))
        __mosl_exports_end = .;
    }

    .data ALIGN(4K) : ALIGN(4K)
    {
        *(.data .data.* .ldata .ldata.*)
    }

    .bss ALIGN(4K) : ALIGN(4K)
    {
        __bss_start = .;
        *(.bss .bss.* .lbss .lbss.*)
        *(COMMON)
    }

    /* first byte after kernel image — used by pmm_init to place the page bitmap */
    _kernel_end = .;
}
