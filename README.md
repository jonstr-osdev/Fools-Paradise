<img width="1920" height="1080" alt="image" src="https://github.com/user-attachments/assets/d5ed5d20-f9f6-474b-9f9e-9bfa59f3e1ba" />


# OpSysSandbox (`jon-os`)

**jon-os** is a bare-metal `x86_64` operating system (BIOS boot, Ring 0, identity-mapped, cooperative multitasking) written in freestanding C (Clang) and NASM assembly, with a custom FPFS filesystem (`jon-os/rootfs/`).

## Repository Layout

- `jon-os/` — Kernel, boot stages (`boot/`), FPFS root filesystem (`rootfs/`), linker script (`linker.ld`), and PowerShell build/test scripts (`scripts/`)
- `mosl-lang/` — MOSL language VS Code syntax/configuration extension
- `utils/glyph-extractor/` — Standalone TTF-to-1bpp bitmap font converter (see [utils/glyph-extractor/README.md](utils/glyph-extractor/README.md))
- `workspace-docs/` — Architecture, boot chain, compiler, style guide, and feature specifications

---

## Required Tools

| Tool | Purpose | Required? |
| --- | --- | --- |
| **Git** | Clone and manage the repository | Yes |
| **Clang** (`clang`) | Compile freestanding `x86_64` C kernel sources | Yes |
| **LLD** (`ld.lld`) | Link `kernel.elf` via `jon-os/linker.ld` | Yes |
| **LLVM binary tools** (`llvm-objcopy`, `llvm-objdump`) | Convert `kernel.elf` to flat `kernel.bin`, disassemble | Yes |
| **LLVM symbolizer** (`llvm-symbolizer`) | Decode kernel/panic addresses (`scripts/symbolize.ps1`) | Optional (debugging) |
| **NASM** (`nasm`) | Assemble boot stages (`mbr.asm`, `boot16.asm`, `multiboot.asm`) and kernel `.asm` | Yes |
| **QEMU** (`qemu-system-x86_64`) | Boot and test the OS image (`run`, `test`, `debug`) | Yes |
| **qemu-img** (`qemu-img`) | Convert `disk.img` to `.vdi` / `.vmdk` | Optional (`vdi` / `vmdk`) |
| **GDB** (`gdb`) | Attach to QEMU stub on `:1234` | Optional (`debug`) |
| **GRUB & xorriso** (`grub-mkrescue`, `xorriso`) | Create bootable GRUB ISOs | Optional (`grub-iso` / `run-grub*`) |

---

## Windows Installation & Usage

`jon-os` is built and run on Windows via [jon-os/scripts/build.ps1](jon-os/scripts/build.ps1).

### 1. Install Tools

Open PowerShell and install the required packages via `winget`:

```powershell
# Git
winget install --id Git.Git --exact

# LLVM (clang, ld.lld, llvm-objcopy, llvm-objdump, llvm-symbolizer)
winget install --id LLVM.LLVM --exact

# WinLibs MinGW-w64 (provides nasm.exe and gdb.exe; also provides mingw32-make for utils/glyph-extractor)
winget install --id BrechtSanders.WinLibs.POSIX.UCRT --exact

# QEMU (qemu-system-x86_64.exe and qemu-img.exe)
winget install --id SoftwareFreedomConservancy.QEMU --exact
```

*(Optional, only for `grub-iso` / `run-grub*` targets)* Install Ubuntu under WSL and `grub-mkrescue`:

```powershell
wsl --install -d Ubuntu
# Inside Ubuntu WSL:
sudo apt update && sudo apt install -y grub-pc-bin xorriso
```

*(Optional, only for `run-whpx` / `run-grub-whpx*` targets)* Enable the **Windows Hypervisor Platform** optional Windows feature. Standard `run` works without it.

### 2. Allow Local PowerShell Scripts

On a fresh Windows install, PowerShell's execution policy blocks `.ps1` scripts. Allow local scripts for your user:

```powershell
Set-ExecutionPolicy -Scope CurrentUser RemoteSigned
```

### 3. Verify Tool Paths in Scripts

`jon-os/scripts/build.ps1` (lines 146–152) and `jon-os/scripts/symbolize.ps1` (line 15) currently use hardcoded paths from the original author's machine:

- `C:\Program Files\LLVM\bin\` (`clang.exe`, `ld.lld.exe`, `llvm-objcopy.exe`, `llvm-objdump.exe`, `llvm-symbolizer.exe`)
- `C:\Program Files\qemu\` (`qemu-system-x86_64.exe`, `qemu-img.exe`)
- `C:\Users\JON-STR-DT\AppData\Local\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\mingw64\bin\` (`nasm.exe`, `gdb.exe`)

Update `$NASM` and `$GDB` in `jon-os/scripts/build.ps1` (and any other paths if you installed elsewhere) to match your local machine.

### 4. Build, Run, and Test

Run commands from the `jon-os/` directory:

```powershell
cd jon-os

# Clean and build boot stages, kernel, and a fresh FPFS disk image
.\scripts\build.ps1 rebuild

# Build and launch QEMU (or use run-whpx for WHPX hardware acceleration)
.\scripts\build.ps1 run
.\scripts\build.ps1 run-whpx

# Launch QEMU with serial/debugcon output written to logs\serial.log
.\scripts\build.ps1 run-log

# Run the automated headless test suite (exit code 0 = pass, 1 = fail/timeout)
.\scripts\build.ps1 test

# Build and launch QEMU paused, waiting for GDB on :1234
.\scripts\build.ps1 debug
```

Other available actions in `build.ps1`: `clean`, `build`, `update`, `update-disk`, `all`, `run-whpx-log`, `vdi`, `vmdk`, `grub-iso`, `run-grub`, `run-grub-log`, `run-grub-whpx`, `run-grub-whpx-log`.

To symbolize panic or stack addresses against `build/kernel.elf`:

```powershell
.\scripts\symbolize.ps1 0xFFFF800000100ABC
```

#### Optional Font Environment Variables

`build.ps1` generates `kernel/video/font_config.h` at build time from:

- `JONOS_FONT_FAMILY`: `tamzen` (default) or `vga`
- `JONOS_FONT_SIZE`: `7x13` (default for `tamzen`) or `8x16` (default for `vga`)
- `JONOS_FONT_SCALE`: integer, decimal, or fraction (e.g. `1`, `1.25`, `5/4`; default `1`)

---

## Ubuntu (Linux) Installation

### 1. Install Tools

```bash
sudo apt update
sudo apt install -y git clang lld llvm nasm qemu-system-x86 qemu-utils gdb

# Optional, for GRUB ISO targets:
sudo apt install -y grub-pc-bin xorriso
```

*(Note: `qemu-system-x86` provides `qemu-system-x86_64`, `qemu-utils` provides `qemu-img`, and `llvm` provides `llvm-objcopy`, `llvm-objdump`, and `llvm-symbolizer`.)*

### 2. Build Status on Linux

> **Note:** Native Linux build scripts are **not currently included** in this repository.

`jon-os/scripts/build.ps1` replaced an earlier Linux `Makefile` that is no longer present in `jon-os/`. Because `build.ps1` uses Windows paths (`C:\...`), `taskkill`, `-accel whpx`, and `wsl -d Ubuntu`, it cannot be run unmodified on Linux.

To build and run `jon-os` natively on Ubuntu, you will need to replicate the pipeline from `jon-os/scripts/build.ps1` in a `Makefile` or shell script:

1. Generate `jon-os/kernel/video/font_config.h`.
2. Assemble boot stages (`boot/mbr.asm`, `boot/boot16.asm`, `boot/multiboot.asm`) and kernel assembly files with `nasm` (`-f bin` for boot/trampoline stages, `-f elf64 -g -F dwarf` for kernel objects).
3. Compile kernel C sources with `clang --target=x86_64-elf -ffreestanding -masm=intel -mcmodel=kernel -mno-red-zone -fno-omit-frame-pointer -O1 -g -Ijon-os/kernel` (plus `-mno-mmx -mno-sse -mno-sse2`, or `-msse2` for SSE2/stdio sources as configured in `build.ps1`).
4. Link with `ld.lld -T jon-os/linker.ld -nostdlib` to produce `kernel.elf`, and extract `kernel.bin` with `llvm-objcopy -O binary`.
5. Pack the FPFS disk image (`mbr.bin`, `boot16.bin`, `kernel.bin`, and `jon-os/rootfs/`) using the sector layout defined in `jon-os/scripts/build.ps1`.
6. Boot with `qemu-system-x86_64` (using `-accel kvm` instead of `-accel whpx` if hardware acceleration is desired).
