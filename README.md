<img width="1920" height="1080" alt="image" src="https://github.com/user-attachments/assets/49373254-3f9f-478d-9966-b82c0ba0445a" />

<img width="1922" height="1082" alt="image" src="https://github.com/user-attachments/assets/a37bc041-e93d-46eb-98e6-d5be1fef79f1" />


# Fool's Paradise (jon-os)

`jon-os` is a 64-bit bare-metal x86 operating system written from scratch in freestanding C (Clang) and NASM assembly. It boots Ring 0 identity-mapped via a custom BIOS MBR/Stage2 bootloader (or Multiboot2/GRUB) onto an SMP kernel with its own FPFS filesystem, software compositor/window manager, USB xHCI HID input, Intel HDA audio, and **MOSL**, an interactive C-like shell and x86-64 JIT compiler.

## Repository Layout

- `jon-os/` — Boot stages (`boot/`), kernel (`kernel/`), root filesystem (`rootfs/`), linker script (`linker.ld`), and PowerShell build/test scripts (`scripts/`)
- `mosl-lang/` — VS Code syntax highlighting extension for MOSL
- `utils/glyph-extractor/` — TTF/BDF bitmap font generator for kernel console fonts

## Prerequisites

- **Toolchain**: `clang`, `ld.lld`, `llvm-objcopy`, `llvm-objdump`, `nasm`, and `qemu-system-x86_64`
- **Shell**: PowerShell (`powershell.exe` on Windows, or `pwsh` on Linux)
- **Optional**: `gdb` (remote debugging), `llvm-symbolizer` (`symbolize.ps1`), `qemu-img` (`vdi`/`vmdk`), `grub-mkrescue` + `xorriso` (`grub-iso`), Python 3 (`scripts/regress.ps1`)

`scripts/build.ps1`, `scripts/symbolize.ps1`, and `scripts/regress.ps1` automatically pick up tools from `PATH` and standard Windows install locations (LLVM, NASM, WinLibs/MSYS2, QEMU). You can override any tool explicitly with `CC`, `LD`, `OBJCOPY`, `OBJDUMP`, `NASM`, `QEMU`, `QEMU_IMG`, `GDB`, `GRUB_MKRESCUE`, or `LLVM_SYMBOLIZER`.

### Windows Setup

Install the toolchain with `winget`:

```powershell
winget install --id Git.Git --exact
winget install --id LLVM.LLVM --exact
winget install --id BrechtSanders.WinLibs.POSIX.UCRT --exact
winget install --id SoftwareFreedomConservancy.QEMU --exact
```

If PowerShell blocks local scripts, enable them for your user once:

```powershell
Set-ExecutionPolicy -Scope CurrentUser RemoteSigned
```

- Hardware acceleration (`run-whpx`) requires Windows **Hypervisor Platform (WHPX)** to be enabled in Windows Features; standard `run` works everywhere.
- `grub-iso` / `run-grub*` targets on Windows use WSL Ubuntu (`grub-pc-bin`, `grub2-common`, `xorriso`, `mtools`).

### Linux Setup (Ubuntu / Debian)

```bash
sudo apt update
sudo apt install -y git clang lld llvm nasm qemu-system-x86 qemu-utils gdb python3 powershell
# Optional, for GRUB ISOs:
sudo apt install -y grub-pc-bin xorriso mtools
```

Run `pwsh ./scripts/build.ps1 ...` from `jon-os/`. Use `run-kvm` / `run-kvm-log` instead of `run-whpx` for KVM acceleration.

## Building, Running & Debugging

Run all commands from `jon-os/`:

```powershell
# Clean build of boot stages, kernel.bin, and disk.img
.\scripts\build.ps1 rebuild

# Recompile and repack before booting QEMU. The log variant writes logs/serial.log.
.\scripts\build.ps1 run
.\scripts\build.ps1 run-log

# Resume the existing disk with guest saves and skip rebuilding
.\scripts\build.ps1 run-log -UseExisting

# Hardware-accelerated QEMU (Windows WHPX / Linux KVM)
.\scripts\build.ps1 run-whpx
.\scripts\build.ps1 run-kvm

# Patch only kernel/boot onto existing disk.img, or repack rootfs/ without recompiling C
.\scripts\build.ps1 update
.\scripts\build.ps1 update-disk

# Headless boot + MOSL full test suite (exits 0 on pass)
.\scripts\build.ps1 test

# QEMU regression suite (boot, scrollback, JIT abort, compositor, panic screen)
.\scripts\regress.ps1

# Launch frozen QEMU waiting for GDB on localhost:1234
.\scripts\build.ps1 debug

# Decode panic / stack addresses against build/kernel.elf
.\scripts\symbolize.ps1 0xFFFF800000100ABC
```

Other targets in `build.ps1`: `clean`, `build`, `all`, `run-whpx-log`, `run-kvm-log`, `vdi`, `vmdk`, `grub-iso`, `run-grub`, `run-grub-log`, `run-grub-whpx`, `run-grub-whpx-log`.

Disk run commands rebuild by default. If the disk contains guest changes, the script stops before replacing it. Use -UseExisting to boot that disk or export it with .\scripts\build.ps1 fs-export <folder> and copy the files you want to keep into rootfs/. Use -Force only when you intend to replace the guest filesystem with the host copy.

### Environment Options

- `JONOS_FONT_FAMILY`: `tamzen` (default) or `vga`
- `JONOS_FONT_SIZE`: `7x13` (default for `tamzen`) or `8x16` (default for `vga`)
- `JONOS_FONT_SCALE`: integer, decimal, or fraction such as `1`, `1.25`, or `5/4` (default `1`)
- `JONOS_AUDIODEV`: QEMU `-audiodev` backend (`dsound` default on Windows, `pa` default on Linux, or `none` to disable audio)
