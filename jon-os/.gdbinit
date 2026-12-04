# jon-os GDB init — connect to QEMU gdbstub
# Usage: gdb -x .gdbinit

# Connect to QEMU
target remote localhost:1234

# Load kernel symbols (ELF with DWARF debug info)
symbol-file build/kernel.elf

# Intel syntax for disassembly
set disassembly-flavor intel

# Don't ask for confirmation on quit
set confirm off

# Useful breakpoints — uncomment what you need:

# Break at MBR entry (real mode, no source — disassembly only)
# hbreak *0x7c00

# Break at Stage 2 entry
# hbreak *0x7e00

# Break at kernel entry (64-bit)
# break _start

# Break at kmain (C code — full source debugging)
break kmain

# Continue past BIOS to your breakpoint
# (remove if you want to stop at reset vector)
continue
