<#
.SYNOPSIS
    jon-os build script - clean, build, run
.DESCRIPTION
    PowerShell replacement for the Linux-only Makefile.
    Usage:
        .\build.ps1 clean       - remove all build artifacts
        .\build.ps1 build       - assemble boot stages, compile kernel, create NEW disk image
        .\build.ps1 update      - compile + patch kernel into existing disk (preserves FS)
        .\build.ps1 run         - rebuild from source and launch QEMU (also for WHPX/KVM)
        .\build.ps1 run -UseExisting - reuse disk.img including guest saves
        .\build.ps1 run-log     - rebuild and launch QEMU, serial output to logs\serial.log
        .\build.ps1 debug       - build + launch QEMU frozen, waiting for GDB on :1234
        .\build.ps1 all         - build + run  (default if no arg)
        .\build.ps1 rebuild     - clean + build (fresh filesystem)
        .\build.ps1 t470        - build T470 image (build\disk-t470.img, Tamzen 7x13 @ 2x) + default 1x
        .\build.ps1 -Special    - force clean + fresh QEMU (1x) and T470 (2x) images + print USB flash command
        .\build.ps1 update-disk - repack FPFS from rootfs\ using existing build artifacts
        .\build.ps1 test        - rebuild + run test suite headless, exit code = pass/fail
        .\build.ps1 fs-export <folder> - copy files from disk.img to a host folder
        .\build.ps1 fs-import <folder> - merge host files into disk.img
        .\build.ps1 run-whpx     - launch QEMU with WHPX hardware acceleration (Windows)
        .\build.ps1 run-whpx-log - WHPX + serial output to logs/serial.log
        .\build.ps1 run-kvm      - launch QEMU with KVM hardware acceleration (Linux)
        .\build.ps1 run-kvm-log  - KVM + serial output to logs/serial.log
        .\build.ps1 vdi          - build + convert disk.img to VDI (VirtualBox)
        .\build.ps1 vmdk         - build + convert disk.img to VMDK (VMware)
        .\build.ps1 grub-iso     - build + create GRUB bootable ISO
        .\build.ps1 run-grub     - build + GRUB ISO + boot via QEMU (serial > stdout)
        .\build.ps1 run-grub-log - build + GRUB ISO + boot via QEMU (serial > log)
        .\build.ps1 run-grub-whpx     - GRUB ISO + WHPX acceleration (serial > stdout)
        .\build.ps1 run-grub-whpx-log - GRUB ISO + WHPX acceleration (serial > log)
#>

param(
    [Parameter(Position = 0)]
    [ValidateSet("clean", "build", "update", "run", "run-log", "debug", "all", "rebuild", "t470", "update-disk", "test", "fs-export", "fs-import", "run-whpx", "run-whpx-log", "run-kvm", "run-kvm-log", "vdi", "vmdk", "grub-iso", "run-grub", "run-grub-log", "run-grub-whpx", "run-grub-whpx-log")]
    [string]$Action = "all",
    [Parameter(Position = 1)]
    [string]$Path,
    [switch]$UseExisting,
    [switch]$Force,
    [switch]$Special
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$IsWindowsHost = ($env:OS -eq "Windows_NT") -or ([System.Environment]::OSVersion.Platform -eq [System.PlatformID]::Win32NT)

$FontConfigPath = Join-Path (Join-Path (Join-Path $PSScriptRoot "..") "kernel") (Join-Path "video" "font_config.h")

function Get-Gcd {
    param([int]$A, [int]$B)

    $a = [Math]::Abs($A)
    $b = [Math]::Abs($B)

    while ($b -ne 0)
    {
        $t = $b
        $b = $a % $b
        $a = $t
    }

    if ($a -eq 0)
    {
        return 1
    }

    return $a
}

function ConvertTo-FontScaleRatio {
    param([string]$ScaleText)

    $text = $ScaleText.Trim()

    if ($text -match '^(\d+)$')
    {
        return @{ Num = [int]$Matches[1]; Den = 1 }
    }

    if ($text -match '^(\d+)\s*/\s*(\d+)$')
    {
        $num = [int]$Matches[1]
        $den = [int]$Matches[2]
        if ($den -eq 0)
        {
            throw "Unsupported JONOS_FONT_SCALE '$ScaleText'. Denominator must be non-zero."
        }

        $gcd = Get-Gcd $num $den
        return @{ Num = [int]($num / $gcd); Den = [int]($den / $gcd) }
    }

    if ($text -match '^(\d+)\.(\d+)$')
    {
        $whole = $Matches[1]
        $frac = $Matches[2]
        $den = [int][Math]::Pow(10, $frac.Length)
        $num = ([int]$whole * $den) + [int]$frac
        $gcd = Get-Gcd $num $den
        return @{ Num = [int]($num / $gcd); Den = [int]($den / $gcd) }
    }

    throw "Unsupported JONOS_FONT_SCALE '$ScaleText'. Use an integer, decimal, or fraction like 1, 1.25, or 5/4."
}

$FontFamilyName = if ($env:JONOS_FONT_FAMILY) { $env:JONOS_FONT_FAMILY } else { "tamzen" }
$FontSizeName = if ($env:JONOS_FONT_SIZE) { $env:JONOS_FONT_SIZE } else { if ($FontFamilyName -eq "vga") { "8x16" } else { "7x13" } }
$FontScaleText = if ($env:JONOS_FONT_SCALE) { $env:JONOS_FONT_SCALE } else { if ($Action -eq "t470" -or $Special) { "2" } else { "1" } }
$FontScale = ConvertTo-FontScaleRatio $FontScaleText
$FontScaleNum = $FontScale.Num
$FontScaleDen = $FontScale.Den

$FontFamilyValue = switch ($FontFamilyName) {
    "vga" { "1" }
    "tamzen" { "2" }
    default { throw "Unsupported JONOS_FONT_FAMILY '$FontFamilyName'. Use 'tamzen' or 'vga'." }
}

$FontSizeValue = switch ($FontSizeName) {
    "8x16" { "1" }
    "7x13" { "2" }
    default { throw "Unsupported JONOS_FONT_SIZE '$FontSizeName'. Use '7x13' or '8x16'." }
}

if ($FontScaleNum -lt 1 -or $FontScaleDen -lt 1)
{
    throw "Unsupported JONOS_FONT_SCALE '$FontScaleText'. Use a value greater than zero."
}

if ($FontFamilyName -eq "tamzen" -and $FontSizeName -ne "7x13")
{
    throw "Unsupported Tamzen size '$FontSizeName'. The checked-in Tamzen asset is 7x13."
}

if ($FontFamilyName -eq "vga" -and $FontSizeName -ne "8x16")
{
    throw "Unsupported VGA size '$FontSizeName'. The checked-in VGA asset is 8x16."
}

function Write-FontConfig {
    param(
        [string]$FamilyValue,
        [string]$SizeValue,
        [int]$ScaleNum,
        [int]$ScaleDen
    )

    $text = @"
#ifndef FONT_CONFIG_H
#define FONT_CONFIG_H

#define JONOS_FONT_FAMILY $FamilyValue
#define JONOS_FONT_SIZE   $SizeValue

#define JONOS_FONT_SCALE_NUM $ScaleNum
#define JONOS_FONT_SCALE_DEN $ScaleDen

#endif /* FONT_CONFIG_H */
"@
    [System.IO.File]::WriteAllText($FontConfigPath, $text)
}

function Sync-FontConfig {
    Write-FontConfig -FamilyValue $FontFamilyValue -SizeValue $FontSizeValue -ScaleNum $FontScaleNum -ScaleDen $FontScaleDen
}

# --- toolchain paths ------------------------------------------------------------
function Resolve-Tool {
    param(
        [string]$CommandName,
        [string]$EnvVar,
        [string[]]$FallbackPaths = @()
    )

    if ($EnvVar) {
        $envVal = [Environment]::GetEnvironmentVariable($EnvVar)
        if ($envVal) {
            if (Test-Path $envVal) { return (Resolve-Path $envVal).Path }
            $envCmd = Get-Command $envVal -ErrorAction SilentlyContinue | Select-Object -First 1
            if ($envCmd) { return $envCmd.Source }
            Write-Err "$EnvVar is set to '$envVal', which was not found"
        }
    }

    $cmd = Get-Command $CommandName -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cmd) { return $cmd.Source }

    foreach ($pattern in $FallbackPaths) {
        if (-not $pattern) { continue }
        $match = Get-ChildItem -Path $pattern -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($match) { return $match.FullName }
    }

    return $null
}

function Require-Tool {
    param(
        [string]$Resolved,
        [string]$Name,
        [string]$EnvVar
    )

    if (-not $Resolved) {
        Write-Err "Missing required tool '$Name' -- install it, add it to PATH, or set `$env:$EnvVar"
    }
}

$nasmFallbacks    = @()
$clangFallbacks   = @()
$lldFallbacks     = @()
$objcopyFallbacks = @()
$objdumpFallbacks = @()
$qemuFallbacks    = @()
$qemuImgFallbacks = @()
$gdbFallbacks     = @()

if ($IsWindowsHost) {
    $progFiles   = $env:ProgramFiles
    $progFiles86 = [Environment]::GetEnvironmentVariable("ProgramFiles(x86)")
    $localApp    = $env:LOCALAPPDATA

    $llvmDirs = @()
    foreach ($baseDir in @($progFiles, $progFiles86)) {
        if ($baseDir) { $llvmDirs += (Join-Path $baseDir "LLVM\bin") }
    }
    if ($localApp) { $llvmDirs += (Join-Path $localApp "Programs\LLVM\bin") }

    $clangFallbacks   = @($llvmDirs | ForEach-Object { Join-Path $_ "clang.exe" })
    $lldFallbacks     = @($llvmDirs | ForEach-Object { Join-Path $_ "ld.lld.exe" })
    $objcopyFallbacks = @($llvmDirs | ForEach-Object { Join-Path $_ "llvm-objcopy.exe" })
    $objdumpFallbacks = @($llvmDirs | ForEach-Object { Join-Path $_ "llvm-objdump.exe" })

    $gnuBins = @("C:\msys64\ucrt64\bin", "C:\msys64\mingw64\bin")
    if ($localApp) {
        $gnuBins = @(Join-Path $localApp "Microsoft\WinGet\Packages\BrechtSanders.WinLibs*\mingw64\bin") + $gnuBins
        $nasmFallbacks += (Join-Path $localApp "bin\NASM\nasm.exe")
        $nasmFallbacks += (Join-Path $localApp "NASM\nasm.exe")
    }
    if ($progFiles) { $nasmFallbacks += (Join-Path $progFiles "NASM\nasm.exe") }
    $nasmFallbacks += @($gnuBins | ForEach-Object { Join-Path $_ "nasm.exe" })
    $gdbFallbacks  += @($gnuBins | ForEach-Object { Join-Path $_ "gdb.exe" })

    foreach ($baseDir in @($progFiles, $progFiles86)) {
        if ($baseDir) {
            $qemuFallbacks    += (Join-Path $baseDir "qemu\qemu-system-x86_64.exe")
            $qemuImgFallbacks += (Join-Path $baseDir "qemu\qemu-img.exe")
        }
    }
}

$NASM     = Resolve-Tool "nasm"               "NASM"     $nasmFallbacks
$CC       = Resolve-Tool "clang"              "CC"       $clangFallbacks
$LD       = Resolve-Tool "ld.lld"             "LD"       $lldFallbacks
$COPY     = Resolve-Tool "llvm-objcopy"       "OBJCOPY"  $objcopyFallbacks
$DUMP     = Resolve-Tool "llvm-objdump"       "OBJDUMP"  $objdumpFallbacks
$QEMU     = Resolve-Tool "qemu-system-x86_64" "QEMU"     $qemuFallbacks
$QEMU_IMG = Resolve-Tool "qemu-img"           "QEMU_IMG" $qemuImgFallbacks
$GDB      = Resolve-Tool "gdb"                "GDB"      $gdbFallbacks

# --- project layout -------------------------------------------------------------
$ROOT     = Split-Path $PSScriptRoot -Parent
$BOOTDIR  = Join-Path $ROOT "boot"
$KERNDIR  = Join-Path $ROOT "kernel"
$BUILDDIR = Join-Path $ROOT "build"
$BACKUPDIR = Join-Path $ROOT "backups"
$LOGDIR   = Join-Path $ROOT "logs"
$LINKER   = Join-Path $ROOT "linker.ld"

# --- compiler / linker flags ----------------------------------------------------
$CFLAGS = @(
    "--target=x86_64-elf",
    "-ffreestanding",
    "-masm=intel",
    "-mcmodel=kernel",
    "-mno-red-zone",
    "-mno-mmx", "-mno-sse", "-mno-sse2",
    "-fno-omit-frame-pointer",
    "-O2", "-g",
    "-I$KERNDIR"
)
$CFLAGS_STDIO = @(
    "--target=x86_64-elf",
    "-ffreestanding",
    "-masm=intel",
    "-mcmodel=kernel",
    "-mno-red-zone",
    "-mno-mmx", "-msse2",
    "-fno-omit-frame-pointer",
    "-O2", "-g",
    "-I$KERNDIR"
)
$CFLAGS_SSE2 = @(
    "--target=x86_64-elf",
    "-ffreestanding",
    "-masm=intel",
    "-mcmodel=kernel",
    "-mno-red-zone",
    "-mno-mmx", "-msse2",
    "-fno-omit-frame-pointer",
    "-O2", "-g",
    "-I$KERNDIR"
)
$LDFLAGS = @("-T", $LINKER, "-nostdlib")

# --- disk layout (must match constants.asm for stage2 + partition start) ----------
$STAGE2_START_SECTOR = 1
$FPFS_PARTITION_LBA  = 33              # partition starts right after stage2
$DISK_SPARE_BYTES    = 100MB           # dynamic free space target beyond current content
$BACKUP_KEEP         = 5               # newest disk-*.img backups kept (keep-*.img are never pruned)
$SECTOR_SIZE         = 512
$FPFS_DIRENT_SIZE    = 128

# --- FPFS layout (sector offsets relative to partition start) --------------------
$FPFS_SUPER_LBA      = 0
$FPFS_TAG_TABLE_LBA  = 1
$FPFS_MAX_TAGS       = 256
$FPFS_TAG_TABLE_SECS = 16              # 256 tags x 32 bytes = 8192 bytes
$FPFS_BITMAP_LBA     = 17
# bitmap_secs computed dynamically from partition size (1 sector covers 4096 sectors)
$FPFS_ROOT_DIR_LBA   = -1              # computed after bitmap_secs is known
$FPFS_ROOT_DIR_SECS  = 4               # 16 initial dir entries
$FPFS_DATA_LBA       = -1              # computed after bitmap_secs is known

# --- kernel source files --------------------------------------------------------
# ASM sources (elf64)
$KERN_ASM = @(
    "arch/entry.asm",
    "arch/isr_stubs.asm",
    "arch/context_switch.asm"
)

# AP trampoline -- assembled as flat binary, converted to ELF64 object
$AP_TRAMPOLINE_ASM = "arch/ap_trampoline.asm"

# C sources
$KERN_C = @(
    "kmain.c",
    "panic.c",
    "export_table.c",
    "arch/idt.c",
    "arch/pit.c",
    "arch/rtc.c",
    "arch/apic.c",
    "arch/acpi.c",
    "arch/smp.c",
    "arch/mtrr.c",
    "drivers/keyboard.c",
    "drivers/mouse.c",
    "drivers/ps2.c",
    "drivers/speaker.c",
    "drivers/input.c",
    "video/console.c",
    "video/cursor.c",
    "video/canvas.c",
    "video/font_scale.c",
    "video/compositor.c",
    "video/wm.c",
    "video/win_api.c",
    "video/win_text.c",
    "shell/commands.c",
    "mm/pmm.c",
    "mm/code_heap.c",
    "stdlib/string.c",
    "stdlib/stdlib.c",
    "stdlib/stdio.c",
    "stdlib/memcpy_sse2.c",
    "stdlib/ksetjmp.c",
    "arch/tss.c",
    "task/task.c",
    "task/job.c",
    "proc/fool.c",
    "proc/document.c",
    "proc/document_assets.c",
    "proc/paradise.c",
    "video/topbar.c",
    "event/event.c",
    "lang/lang.c",
    "lang/lang_hash.c",
    "lang/lang_types.c",
    "lang/lang_lex.c",
    "lang/lang_ic.c",
    "lang/lang_diag.c",
    "lang/lang_codegen.c",
    "lang/lang_prs_exp.c",
    "lang/lang_prs.c",
    "lang/lang_asm.c",
    "lang/lang_disasm.c",
    "lang/lang_opt.c",
    "lang/lang_test_helpers.c",
    "drivers/ata.c",
    "drivers/pci.c",
    "drivers/xhci.c",
    "drivers/ahci.c",
    "drivers/serial.c",
    "drivers/usb_dev.c",
    "drivers/usb_hid.c",
    "drivers/usb_msc.c",
    "drivers/hda.c",
    "drivers/bga.c",
    "fs/fpfs.c",
    "ui/ui.c",
    "ui/ui_popup.c",
    "ui/ui_file_browser.c",
    "ui/ui_menubar.c",
    "sys/hook.c",
    "sys/plug.c",
    "dbg/debugger.c",
    "codec/codec_zlib.c",
    "codec/codec_img.c",
    "codec/codec_audio.c",
    "gfx/sw_pbr_span.c"
)

# --- helpers ---------------------------------------------------------------------
function Write-Step($msg) { Write-Host "  :: $msg" -ForegroundColor Cyan }
function Write-Ok($msg)   { Write-Host "  OK $msg" -ForegroundColor Green }
function Write-Err($msg)  { Write-Host "  !! $msg" -ForegroundColor Red; exit 1 }

function Ensure-LogDir {
    if (-not (Test-Path $LOGDIR)) { New-Item -ItemType Directory -Path $LOGDIR | Out-Null }
}

function Assert-QemuStopped {
    if (Get-Process -Name "qemu-system-x86_64" -ErrorAction SilentlyContinue | Select-Object -First 1) {
        throw "Stop QEMU before reading or replacing build/disk.img so its contents are stable."
    }
}

# rebuild / update-disk replace the whole filesystem, which silently destroys files
# saved from inside the OS. Copy the current disk.img to backups/ first (skipped when
# identical to the newest backup). Only disk-*.img are pruned; rename a backup to
# keep-*.img to protect it.
function Backup-DiskImage {
    $disk = Join-Path $BUILDDIR "disk.img"
    if (-not (Test-Path $disk)) { return }

    if (-not (Test-Path $BACKUPDIR)) { New-Item -ItemType Directory -Path $BACKUPDIR | Out-Null }

    $existing = @(Get-ChildItem -Path $BACKUPDIR -Filter "*.img" | Sort-Object LastWriteTime -Descending)
    $hash = (Get-FileHash -Path $disk -Algorithm SHA256).Hash
    foreach ($b in $existing) {
        if ($b.Length -eq (Get-Item $disk).Length -and (Get-FileHash -Path $b.FullName -Algorithm SHA256).Hash -eq $hash) {
            Write-Ok "disk backup: identical to $($b.Name), none made"
            return
        }
    }

    $stamp = Get-Date -Format "yyyyMMdd-HHmmss-fff"
    $dest = Join-Path $BACKUPDIR ("disk-{0}.img" -f $stamp)
    $suffix = 1
    while (Test-Path $dest) {
        $dest = Join-Path $BACKUPDIR ("disk-{0}-{1}.img" -f $stamp, $suffix)
        $suffix++
    }
    Copy-Item -Path $disk -Destination $dest
    Write-Ok "disk backup: $dest"

    $auto = @(Get-ChildItem -Path $BACKUPDIR -Filter "disk-*.img" | Sort-Object LastWriteTime -Descending)
    if ($auto.Count -gt $BACKUP_KEEP) {
        $auto | Select-Object -Skip $BACKUP_KEEP | Remove-Item -Force
    }
}

function Get-QemuAudioArgs {
    $audioBackend = $env:JONOS_AUDIODEV
    if (-not $audioBackend) {
        $audioBackend = if ($IsWindowsHost) { "dsound" } else { "pa" }
    }
    if ($audioBackend -eq "none") {
        return @()
    }
    return @("-audiodev", "$audioBackend,id=snd0", "-device", "intel-hda", "-device", "hda-output,audiodev=snd0")
}

function Get-QemuDisplayArgs {
    $disp = $env:JONOS_DISPLAY
    if (-not $disp -and $IsWindowsHost) {
        $disp = "sdl"
    }
    if (-not $disp) {
        return @()
    }
    return @("-display", $disp)
}

function Get-QemuWhpxSmp {
    if ($env:JONOS_SMP) {
        return [string]([Math]::Max(1, [int]$env:JONOS_SMP))
    }
    $cores = [Math]::Min(6, [Math]::Max(2, [int]([Environment]::ProcessorCount / 2)))
    return [string]$cores
}

function Invoke-Tool {
    param([string]$Name, [string]$Exe, [string[]]$ToolArgs)
    & $Exe $ToolArgs 2>&1 | ForEach-Object { Write-Host "     $_" }
    if ($LASTEXITCODE -ne 0) { Write-Err "$Name failed (exit $LASTEXITCODE)" }
}

function Get-RootfsRelPath {
    param([string]$RootfsPath, [string]$FullPath)

    $rel = $FullPath.Substring($RootfsPath.Length).TrimStart('\', '/')
    return $rel.Replace('\', '/')
}

function Get-RootfsLayout {
    param([string]$RootfsPath, [int]$SectorSize, [int]$DirentSize)

    if (-not [string]::IsNullOrEmpty($RootfsPath) -and (Test-Path -LiteralPath $RootfsPath -PathType Container)) {
        $RootfsPath = (Get-Item -LiteralPath $RootfsPath -Force).FullName
    }

    $dirs = @{}
    $files = @()

    $dirs[""] = [pscustomobject]@{
        RelPath   = ""
        Name      = ""
        ParentRel = $null
        FullPath  = $RootfsPath
        ChildDirs = @()
        ChildFiles= @()
        DirSecs   = 1
        StartLba  = 0
        NextSlot  = 1
    }

    if (-not [string]::IsNullOrEmpty($RootfsPath) -and (Test-Path -LiteralPath $RootfsPath -PathType Container)) {
        foreach ($dir in @(Get-ChildItem -LiteralPath $RootfsPath -Directory -Recurse | Sort-Object FullName)) {
            $rel = Get-RootfsRelPath -RootfsPath $RootfsPath -FullPath $dir.FullName
            $parentRel = [System.IO.Path]::GetDirectoryName($rel)
            if ([string]::IsNullOrEmpty($parentRel)) {
                $parentRel = ""
            } else {
                $parentRel = $parentRel.Replace('\', '/')
            }

            $dirs[$rel] = [pscustomobject]@{
                RelPath   = $rel
                Name      = [System.IO.Path]::GetFileName($dir.FullName)
                ParentRel = $parentRel
                FullPath  = $dir.FullName
                ChildDirs = @()
                ChildFiles= @()
                DirSecs   = 1
                StartLba  = 0
                NextSlot  = 1
            }
        }

        foreach ($key in @($dirs.Keys | Sort-Object)) {
            if ($key -eq "") {
                continue
            }

            $node = $dirs[$key]
            $dirs[$node.ParentRel].ChildDirs += $key
        }

        foreach ($file in @(Get-ChildItem -LiteralPath $RootfsPath -File -Recurse | Sort-Object FullName)) {
            $rel = Get-RootfsRelPath -RootfsPath $RootfsPath -FullPath $file.FullName
            $parentRel = [System.IO.Path]::GetDirectoryName($rel)
            if ([string]::IsNullOrEmpty($parentRel)) {
                $parentRel = ""
            } else {
                $parentRel = $parentRel.Replace('\', '/')
            }

            $fileSecs = [Math]::Ceiling([double]$file.Length / $SectorSize)
            if ($fileSecs -lt 1) {
                $fileSecs = 1
            }

            $node = [pscustomobject]@{
                RelPath   = $rel
                Name      = $file.Name
                ParentRel = $parentRel
                FullPath  = $file.FullName
                Size      = [uint32]$file.Length
                Secs      = [uint32]$fileSecs
                StartLba  = 0
            }

            $files += $node
            $dirs[$parentRel].ChildFiles += $rel
        }
    }

    $entriesPerSector = $SectorSize / $DirentSize
    $dirDataSectors = 0
    $fileDataSectors = 0

    foreach ($key in @($dirs.Keys | Sort-Object)) {
        $node = $dirs[$key]
        $entryCount = $node.ChildDirs.Count + $node.ChildFiles.Count

        # One slot for kernel.bin or "..". Directories also grow dynamically via
        # chained extents, and we keep extra slack on frequently edited dirs.
        $entryCount++
        if ($key -eq "") { $entryCount += 32 }
        elseif ($key -in @("audio","img","projects","projects/paper_plains","projects/sea")) { $entryCount += 16 }

        $node.DirSecs = [Math]::Ceiling([double][Math]::Max($entryCount, 1) / $entriesPerSector)
        if ($node.DirSecs -lt 1) {
            $node.DirSecs = 1
        }

        if ($key -ne "") {
            $dirDataSectors += $node.DirSecs
        }
    }

    foreach ($fileNode in $files) {
        $fileDataSectors += $fileNode.Secs
    }

    return [pscustomobject]@{
        Dirs           = $dirs
        Files          = @($files | Sort-Object RelPath)
        DirCount       = @($dirs.Keys | Where-Object { $_ -ne "" }).Count
        FileCount      = $files.Count
        DirDataSectors = [uint32]$dirDataSectors
        FileDataSectors= [uint32]$fileDataSectors
    }
}

function Mark-BitmapRange {
    param([byte[]]$Disk, [int]$BitmapOffset, [uint32]$StartBit, [uint32]$Count)

    for ($bit = $StartBit; $bit -lt ($StartBit + $Count); $bit++) {
        $byteIdx = [Math]::Floor($bit / 8)
        $bitMask = (1 -shl ($bit % 8))
        $Disk[$BitmapOffset + $byteIdx] = $Disk[$BitmapOffset + $byteIdx] -bor $bitMask
    }
}

function Write-FpfsDirEntry {
    param(
        [byte[]]$Disk,
        [int]$SectorSize,
        [uint32]$PartitionLba,
        [uint32]$DirLba,
        [int]$Slot,
        [byte]$Flags,
        [uint32]$StartLba,
        [uint32]$Size,
        [uint32]$ParentLba,
        [string]$Name
    )

    $entOff = (($PartitionLba + $DirLba) * $SectorSize) + ($Slot * $FPFS_DIRENT_SIZE)
    $Disk[$entOff + 0] = $Flags
    $Disk[$entOff + 1] = 0

    $v = [BitConverter]::GetBytes([uint32]$StartLba)
    [Array]::Copy($v, 0, $Disk, $entOff + 20, 4)
    $v = [BitConverter]::GetBytes([uint32]$Size)
    [Array]::Copy($v, 0, $Disk, $entOff + 24, 4)
    $v = [BitConverter]::GetBytes([uint32]$ParentLba)
    [Array]::Copy($v, 0, $Disk, $entOff + 96, 4)

    if ($Name) {
        $nameBytes = [System.Text.Encoding]::ASCII.GetBytes($Name)
        [Array]::Copy($nameBytes, 0, $Disk, $entOff + 36, $nameBytes.Length)
    }
}

function Set-FpfsEntryMetadata {
    param(
        [byte[]]$Disk,
        [uint32]$PartitionLba,
        [uint32]$DirLba,
        [int]$Slot,
        $Metadata
    )

    if (-not $Metadata) { return }
    $offset = (($PartitionLba + $DirLba) * $SECTOR_SIZE) + ($Slot * $FPFS_DIRENT_SIZE)
    $Disk[$offset + 1] = $Metadata.TagCount
    [Array]::Copy($Metadata.Tags, 0, $Disk, $offset + 2, 16)
    [Array]::Copy([BitConverter]::GetBytes([uint32]$Metadata.Created), 0, $Disk, $offset + 28, 4)
    [Array]::Copy([BitConverter]::GetBytes([uint32]$Metadata.Modified), 0, $Disk, $offset + 32, 4)
}

function Get-FpfsImageTree {
    param([Parameter(Mandatory = $true)][string]$DiskPath)

    $disk = [System.IO.File]::ReadAllBytes($DiskPath)
    if (($disk.Length % $SECTOR_SIZE) -ne 0 -or $disk.Length -lt (34 * $SECTOR_SIZE)) {
        throw "FPFS image is truncated or not sector aligned: $DiskPath"
    }
    if ($disk[510] -ne 0x55 -or $disk[511] -ne 0xAA) {
        throw "FPFS image has no valid MBR signature: $DiskPath"
    }

    $partitionLba = [uint64][BitConverter]::ToUInt32($disk, 454)
    $partitionSecs = [uint64][BitConverter]::ToUInt32($disk, 458)
    if ($partitionLba -ne $FPFS_PARTITION_LBA -or $partitionSecs -eq 0 -or
        ($partitionLba + $partitionSecs) -gt ($disk.Length / $SECTOR_SIZE)) {
        throw "FPFS partition extent is invalid or outside the image"
    }

    $superOffset = [int]($partitionLba * $SECTOR_SIZE)
    if ([BitConverter]::ToUInt32($disk, $superOffset) -ne 0x53465046 -or
        [BitConverter]::ToUInt32($disk, $superOffset + 4) -ne 1 -or
        [BitConverter]::ToUInt16($disk, $superOffset + 12) -ne $SECTOR_SIZE -or
        [BitConverter]::ToUInt16($disk, $superOffset + 14) -ne $FPFS_MAX_TAGS) {
        throw "FPFS superblock magic, version, or sector size is invalid"
    }

    $totalSecs = [uint64][BitConverter]::ToUInt32($disk, $superOffset + 8)
    $tagLba = [uint64][BitConverter]::ToUInt32($disk, $superOffset + 16)
    $tagSecs = [uint64][BitConverter]::ToUInt32($disk, $superOffset + 20)
    $bitmapLba = [uint64][BitConverter]::ToUInt32($disk, $superOffset + 24)
    $bitmapSecs = [uint64][BitConverter]::ToUInt32($disk, $superOffset + 28)
    $rootLba = [uint64][BitConverter]::ToUInt32($disk, $superOffset + 32)
    $rootSecs = [uint64][BitConverter]::ToUInt32($disk, $superOffset + 36)
    $dataLba = [uint64][BitConverter]::ToUInt32($disk, $superOffset + 40)
    $dataSecs = [uint64][BitConverter]::ToUInt32($disk, $superOffset + 44)
    $expectedBitmapSecs = [Math]::Ceiling([double]$totalSecs / (8 * $SECTOR_SIZE))

    if ($totalSecs -ne $partitionSecs -or $tagLba -ne $FPFS_TAG_TABLE_LBA -or
        $tagSecs -ne $FPFS_TAG_TABLE_SECS -or $bitmapLba -ne $FPFS_BITMAP_LBA -or
        $bitmapSecs -ne $expectedBitmapSecs -or $rootSecs -eq 0 -or
        $rootLba -ne ($bitmapLba + $bitmapSecs) -or
        $dataLba -ne ($rootLba + $rootSecs) -or $dataSecs -eq 0 -or
        ($dataLba + $dataSecs) -ne $totalSecs) {
        throw "FPFS superblock layout is inconsistent"
    }

    # The current format uses reserved superblock bytes for the move redo record.
    # Refuse to export an image with pending or unknown reserved metadata.
    for ($i = 88; $i -lt $SECTOR_SIZE; $i++) {
        if ($disk[$superOffset + $i] -ne 0) {
            throw "FPFS image has a pending or unsupported metadata journal"
        }
    }

    $bitmapOffset = [uint64]($partitionLba + $bitmapLba) * $SECTOR_SIZE
    if (($bitmapOffset + ($bitmapSecs * $SECTOR_SIZE)) -gt $disk.Length) {
        throw "FPFS allocation bitmap is outside the image"
    }

    $testAllocated = {
        param([uint64]$Start, [uint64]$Count)
        $end = $Start + $Count
        if ($Count -eq 0 -or $Start -lt $dataLba -or $end -gt ($dataLba + $dataSecs)) {
            return $false
        }
        for ($sector = $Start; $sector -lt $end; $sector++) {
            $byteOffset = [int]($bitmapOffset + [Math]::Floor($sector / 8))
            $mask = 1 -shl [int]($sector % 8)
            if (($disk[$byteOffset] -band $mask) -eq 0) { return $false }
        }
        return $true
    }.GetNewClosure()

    $tagTableOffset = [int](($partitionLba + $tagLba) * $SECTOR_SIZE)
    $tagTableBytes = [int]($tagSecs * $SECTOR_SIZE)
    $tagTable = [byte[]]::new($tagTableBytes)
    [Array]::Copy($disk, $tagTableOffset, $tagTable, 0, $tagTableBytes)
    $hasTags = $false
    for ($i = 0; $i -lt $FPFS_MAX_TAGS; $i++) {
        if ($disk[$tagTableOffset + ($i * 32)] -ne 0) { $hasTags = $true; break }
    }

    $files = [System.Collections.Generic.Dictionary[string, byte[]]]::new([System.StringComparer]::OrdinalIgnoreCase)
    $directories = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    $entryMetadata = [System.Collections.Generic.Dictionary[string, object]]::new([System.StringComparer]::OrdinalIgnoreCase)
    $visited = [System.Collections.Generic.HashSet[uint32]]::new()
    $referencedData = [System.Collections.Generic.HashSet[uint32]]::new()
    $stack = [System.Collections.Generic.Stack[object]]::new()
    $stack.Push([pscustomobject]@{ Lba = [uint32]$rootLba; Secs = [uint32]$rootSecs; Path = ""; ParentLba = $null; Depth = 0 })

    while ($stack.Count -gt 0) {
        $dir = $stack.Pop()
        if ($dir.Depth -gt 16 -or -not $visited.Add([uint32]$dir.Lba)) {
            throw "FPFS directory tree is cyclic, aliased, or too deep"
        }
        if ($dir.Lba -ne $rootLba -and -not (& $testAllocated $dir.Lba $dir.Secs)) {
            throw "FPFS directory extent is not allocated or is out of range"
        }

        $curExtLba = [uint32]$dir.Lba
        $curExtSecs = [uint32]$dir.Secs
        $extCount = 0
        while ($extCount -lt 64) {
            if ($extCount -gt 0) {
                if (-not (& $testAllocated $curExtLba $curExtSecs)) {
                    throw "FPFS chained directory extent is not allocated or is out of range"
                }
                for ($sector = [uint64]$curExtLba; $sector -lt ([uint64]$curExtLba + $curExtSecs); $sector++) {
                    if (-not $referencedData.Add([uint32]$sector)) {
                        throw "FPFS data extents overlap at sector $sector"
                    }
                }
            }

            $extSlot0Offset = [int](($partitionLba + $curExtLba) * $SECTOR_SIZE)
            $nextExtLba = [BitConverter]::ToUInt32($disk, $extSlot0Offset + 100)
            $nextExtSecs = [BitConverter]::ToUInt32($disk, $extSlot0Offset + 104)

            for ($slot = 0; $slot -lt ([uint64]$curExtSecs * 4); $slot++) {
                $sector = [uint64]$curExtLba + [Math]::Floor($slot / 4)
                $entryOffset = [int](($partitionLba + $sector) * $SECTOR_SIZE + (($slot % 4) * $FPFS_DIRENT_SIZE))
                $flags = $disk[$entryOffset]
                if (($flags -band 0x01) -eq 0 -or ($flags -band 0x80) -ne 0) { continue }

                $nameOffset = $entryOffset + 36
                $nameLength = 0
                while ($nameLength -lt 60 -and $disk[$nameOffset + $nameLength] -ne 0) {
                    if ($disk[$nameOffset + $nameLength] -gt 0x7F) {
                        throw "FPFS path contains a name that is not portable ASCII"
                    }
                    $nameLength++
                }
                if ($nameLength -eq 0 -or $nameLength -eq 60) {
                    throw "FPFS directory entry has an empty or unterminated name"
                }
                $name = [System.Text.Encoding]::ASCII.GetString($disk, $nameOffset, $nameLength)
                if ($name -eq "..") {
                    if ($null -eq $dir.ParentLba -or
                        [BitConverter]::ToUInt32($disk, $entryOffset + 20) -ne $dir.ParentLba) {
                        throw "FPFS parent directory entry is inconsistent"
                    }
                    continue
                }
                if ($name -eq "." -or $name.IndexOfAny([char[]]@('/', [char]92, ':', '*', '?', '"', '<', '>', '|')) -ge 0) {
                    throw "FPFS entry name cannot be represented safely on the host"
                }

                $relativePath = if ($dir.Path) { "$($dir.Path)/$name" } else { $name }
                $entryLba = [uint64][BitConverter]::ToUInt32($disk, $entryOffset + 20)
                $entrySize = [uint64][BitConverter]::ToUInt32($disk, $entryOffset + 24)
                $parentLba = [uint32][BitConverter]::ToUInt32($disk, $entryOffset + 96)
                if ($parentLba -ne $dir.Lba) {
                    throw "FPFS parent LBA is inconsistent for '$relativePath'"
                }
                $tagCount = [int]$disk[$entryOffset + 1]
                if ($tagCount -gt 16 -or $entryMetadata.ContainsKey($relativePath)) {
                    throw "FPFS tag metadata is invalid or duplicated: '$relativePath'"
                }
                if ($tagCount -gt 0) { $hasTags = $true }
                $tags = [byte[]]::new(16)
                [Array]::Copy($disk, $entryOffset + 2, $tags, 0, $tags.Length)
                $entryMetadata.Add($relativePath, [pscustomobject]@{
                    TagCount = [byte]$tagCount
                    Tags = $tags
                    Created = [uint32][BitConverter]::ToUInt32($disk, $entryOffset + 28)
                    Modified = [uint32][BitConverter]::ToUInt32($disk, $entryOffset + 32)
                })

                if (($flags -band 0x02) -ne 0) {
                    if ($entrySize -eq 0 -or ($entrySize % $SECTOR_SIZE) -ne 0 -or
                        -not (& $testAllocated $entryLba ($entrySize / $SECTOR_SIZE)) -or
                        $files.ContainsKey($relativePath) -or -not $directories.Add($relativePath)) {
                        throw "FPFS directory entry is invalid or duplicated: '$relativePath'"
                    }
                    for ($sector = $entryLba; $sector -lt ($entryLba + ($entrySize / $SECTOR_SIZE)); $sector++) {
                        if (-not $referencedData.Add([uint32]$sector)) {
                            throw "FPFS data extents overlap at sector $sector"
                        }
                    }
                    $stack.Push([pscustomobject]@{
                        Lba = [uint32]$entryLba
                        Secs = [uint32]($entrySize / $SECTOR_SIZE)
                        Path = $relativePath
                        ParentLba = [uint32]$dir.Lba
                        Depth = $dir.Depth + 1
                    })
                } else {
                    if ($entrySize -gt [int]::MaxValue -or $directories.Contains($relativePath)) {
                        throw "FPFS file size or path is unsupported: '$relativePath'"
                    }
                    $allocatedSecs = [Math]::Max(1, [Math]::Ceiling([double]$entrySize / $SECTOR_SIZE))
                    if (-not (& $testAllocated $entryLba $allocatedSecs) -or $files.ContainsKey($relativePath)) {
                        throw "FPFS file extent is invalid or duplicated: '$relativePath'"
                    }
                    for ($sector = $entryLba; $sector -lt ($entryLba + $allocatedSecs); $sector++) {
                        if (-not $referencedData.Add([uint32]$sector)) {
                            throw "FPFS data extents overlap at sector $sector"
                        }
                    }
                    $content = [byte[]]::new([int]$entrySize)
                    if ($entrySize -gt 0) {
                        $contentOffset = [int](($partitionLba + $entryLba) * $SECTOR_SIZE)
                        [Array]::Copy($disk, $contentOffset, $content, 0, $content.Length)
                    }
                    $files.Add($relativePath, $content)
                }
            }

            if ($nextExtLba -eq 0 -and $nextExtSecs -eq 0) { break }
            if ($nextExtLba -eq 0 -or $nextExtSecs -eq 0) {
                throw "FPFS chained directory extent pointer is invalid"
            }
            $curExtLba = $nextExtLba
            $curExtSecs = $nextExtSecs
            $extCount++
        }
    }

    $hasOrphanedData = $false
    for ($sector = $dataLba; $sector -lt ($dataLba + $dataSecs); $sector++) {
        $byteOffset = [int]($bitmapOffset + [Math]::Floor($sector / 8))
        $mask = 1 -shl [int]($sector % 8)
        if (($disk[$byteOffset] -band $mask) -ne 0 -and
            -not $referencedData.Contains([uint32]$sector)) {
            $hasOrphanedData = $true
            break
        }
    }

    return [pscustomobject]@{
        Files = $files
        Directories = $directories
        EntryMetadata = $entryMetadata
        TagTable = $tagTable
        HasTags = $hasTags
        HasOrphanedData = $hasOrphanedData
    }
}

function Export-FpfsTree {
    param($Tree, [Parameter(Mandatory = $true)][string]$DestinationPath)

    if ($Tree.HasOrphanedData) {
        throw "FPFS contains allocated sectors with no live file or directory entry; export is incomplete"
    }

    $destination = [System.IO.Path]::GetFullPath($DestinationPath)
    if (Test-Path $destination) {
        if (-not (Get-Item $destination).PSIsContainer -or
            (Get-ChildItem -Path $destination -Force | Select-Object -First 1)) {
            throw "Export destination must be a new or empty folder: $destination"
        }
    } else {
        [System.IO.Directory]::CreateDirectory($destination) | Out-Null
    }

    foreach ($relativePath in $Tree.Directories) {
        $hostPath = Join-Path $destination $relativePath.Replace('/', [System.IO.Path]::DirectorySeparatorChar)
        [System.IO.Directory]::CreateDirectory($hostPath) | Out-Null
    }
    foreach ($relativePath in $Tree.Files.Keys) {
        if ($relativePath -ieq "kernel.bin") { continue }
        $hostPath = Join-Path $destination $relativePath.Replace('/', [System.IO.Path]::DirectorySeparatorChar)
        $parent = [System.IO.Path]::GetDirectoryName($hostPath)
        if ($parent) { [System.IO.Directory]::CreateDirectory($parent) | Out-Null }
        [System.IO.File]::WriteAllBytes($hostPath, $Tree.Files[$relativePath])
    }
}

function Get-Sha256Hex {
    param([byte[]]$Bytes)
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        return [BitConverter]::ToString($sha.ComputeHash($Bytes)).Replace('-', '')
    } finally {
        $sha.Dispose()
    }
}

function Assert-FpfsMatchesRootfs {
    param([switch]$Force, [switch]$AllowTags)

    $diskPath = Join-Path $BUILDDIR "disk.img"
    if (-not (Test-Path $diskPath)) { return }
    Assert-QemuStopped

    $tree = Get-FpfsImageTree -DiskPath $diskPath
    $rootfsPath = Join-Path $ROOT "rootfs"
    $layout = Get-RootfsLayout -RootfsPath $rootfsPath -SectorSize $SECTOR_SIZE -DirentSize $FPFS_DIRENT_SIZE
    $rootFiles = [System.Collections.Generic.Dictionary[string, string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    $rootDirs = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($node in $layout.Files) {
        if ($node.RelPath -ieq "kernel.bin") { continue }
        $rootFiles.Add($node.RelPath, $node.FullPath)
    }
    foreach ($node in $layout.Dirs.Values) {
        if ($node.RelPath) { [void]$rootDirs.Add($node.RelPath) }
    }

    $diskFileCount = 0
    foreach ($path in $tree.Files.Keys) {
        if ($path -ine "kernel.bin") { $diskFileCount++ }
    }
    $different = $false
    if ($diskFileCount -ne $rootFiles.Count -or $tree.Directories.Count -ne $rootDirs.Count -or
        ($tree.HasTags -and -not $AllowTags) -or $tree.HasOrphanedData) {
        $different = $true
    }
    foreach ($path in $tree.Files.Keys) {
        if ($path -ieq "kernel.bin") { continue }
        if (-not $rootFiles.ContainsKey($path) -or
            (Get-Sha256Hex $tree.Files[$path]) -ne (Get-Sha256Hex ([System.IO.File]::ReadAllBytes($rootFiles[$path])))) {
            $different = $true
        }
    }
    foreach ($path in $rootFiles.Keys) {
        if (-not $tree.Files.ContainsKey($path)) { $different = $true }
    }
    foreach ($path in $tree.Directories) {
        if (-not $rootDirs.Contains($path)) { $different = $true }
    }
    foreach ($path in $rootDirs) {
        if (-not $tree.Directories.Contains($path)) { $different = $true }
    }

    if ($different) {
        if (-not $Force) {
            throw "disk.img contains filesystem data or metadata that differs from rootfs, including tags or orphaned allocations. Export/import first, or pass -Force after confirming you want to replace the image."
        }
        Write-Host "  !! -Force accepted: the existing FPFS contents will be replaced; a disk backup is being made." -ForegroundColor Yellow
        Backup-DiskImage
    }
}

function Do-FsExport {
    param([Parameter(Mandatory = $true)][string]$DestinationPath)
    $diskPath = Join-Path $BUILDDIR "disk.img"
    if (-not (Test-Path $diskPath)) { throw "disk.img not found -- build the image first" }
    Assert-QemuStopped
    $tree = Get-FpfsImageTree -DiskPath $diskPath
    if ($tree.HasOrphanedData) {
        throw "FPFS contains orphaned allocated sectors; refusing an incomplete export"
    }
    Export-FpfsTree -Tree $tree -DestinationPath $DestinationPath
    Write-Ok "FPFS files exported to $([System.IO.Path]::GetFullPath($DestinationPath)) (kernel.bin is image-managed and omitted)"
}

function Do-FsImport {
    param([Parameter(Mandatory = $true)][string]$SourcePath)

    $source = [System.IO.Path]::GetFullPath($SourcePath)
    if (-not (Test-Path $source) -or -not (Get-Item $source).PSIsContainer) {
        throw "Import source must be an existing host folder: $source"
    }
    if (((Get-Item $source).Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw "Import source cannot be a symbolic link or reparse point: $source"
    }
    if (Test-Path (Join-Path $source "kernel.bin")) {
        throw "kernel.bin is image-managed; remove it from the import folder"
    }
    foreach ($item in @(Get-ChildItem -Path $source -Recurse -Force)) {
        if (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw "Import folder cannot contain symbolic links or reparse points: $($item.FullName)"
        }
    }

    $diskPath = Join-Path $BUILDDIR "disk.img"
    if (-not (Test-Path $diskPath)) { throw "disk.img not found -- build the image first" }
    Assert-QemuStopped
    $tree = Get-FpfsImageTree -DiskPath $diskPath
    if ($tree.HasOrphanedData) {
        throw "FPFS contains orphaned allocated sectors; import would discard them"
    }
    $scratch = Join-Path $env:TEMP ("jonos-fs-import-{0}" -f [Guid]::NewGuid().ToString('N'))
    try {
        Export-FpfsTree -Tree $tree -DestinationPath $scratch
        foreach ($dir in @(Get-ChildItem -Path $source -Directory -Recurse | Sort-Object FullName)) {
            $relative = Get-RootfsRelPath -RootfsPath $source -FullPath $dir.FullName
            foreach ($segment in $relative.Split('/')) {
                if ($segment.Length -ge 60 -or
                    [System.Text.Encoding]::ASCII.GetString([System.Text.Encoding]::ASCII.GetBytes($segment)) -ne $segment) {
                    throw "FPFS names must be ASCII and shorter than 60 characters: $relative"
                }
            }
            $target = Join-Path $scratch $relative
            [System.IO.Directory]::CreateDirectory($target) | Out-Null
        }
        foreach ($file in @(Get-ChildItem -Path $source -File -Recurse)) {
            $relative = Get-RootfsRelPath -RootfsPath $source -FullPath $file.FullName
            $segments = $relative.Split('/')
            foreach ($segment in $segments) {
                if ($segment.Length -ge 60 -or
                    [System.Text.Encoding]::ASCII.GetString([System.Text.Encoding]::ASCII.GetBytes($segment)) -ne $segment) {
                    throw "FPFS names must be ASCII and shorter than 60 characters: $relative"
                }
            }
            $target = Join-Path $scratch $relative
            $parent = [System.IO.Path]::GetDirectoryName($target)
            if ($parent) { [System.IO.Directory]::CreateDirectory($parent) | Out-Null }
            [System.IO.File]::Copy($file.FullName, $target, $true)
        }

        Do-UpdateDisk -SourceRoot $scratch -AllowFilesystemChanges
        Write-Ok "host files merged into disk.img; existing paths were replaced and other paths were kept"
    } finally {
        if (Test-Path $scratch) { Remove-Item -LiteralPath $scratch -Recurse -Force }
    }
}

# --- CLEAN -----------------------------------------------------------------------
function Do-Clean {
    param([switch]$SkipBackup)

    Write-Host "`n[CLEAN]" -ForegroundColor Yellow

    Assert-QemuStopped

    if (-not $SkipBackup) { Backup-DiskImage }

    if (Test-Path $BUILDDIR) {
        Get-ChildItem -Path $BUILDDIR -Force | Remove-Item -Recurse -Force -ErrorAction SilentlyContinue
        Write-Ok "build/ cleared"
    } else {
        Write-Ok "build/ already clean"
    }
}

# --- BUILD -----------------------------------------------------------------------
function Do-Build {
    param([switch]$AllowFilesystemChanges, [switch]$Force, [string]$RootfsPath = (Join-Path $ROOT "rootfs"))

    Write-Host "`n[BUILD]" -ForegroundColor Yellow

    if (-not $AllowFilesystemChanges) {
        Assert-FpfsMatchesRootfs -Force:$Force
    }

    Require-Tool $NASM "nasm"         "NASM"
    Require-Tool $CC   "clang"        "CC"
    Require-Tool $LD   "ld.lld"       "LD"
    Require-Tool $COPY "llvm-objcopy" "OBJCOPY"

    if (-not (Test-Path $BUILDDIR)) { New-Item -ItemType Directory -Path $BUILDDIR | Out-Null }
    Backup-DiskImage

    $bootInc = "$BOOTDIR/"
    $mbrBin  = Join-Path $BUILDDIR "mbr.bin"
    $s2Bin   = Join-Path $BUILDDIR "stage2.bin"
    $kernElf = Join-Path $BUILDDIR "kernel.elf"
    $kernBin = Join-Path $BUILDDIR "kernel.bin"

    # -- Stage 1: MBR (flat binary) --
    Write-Step "MBR"
    Invoke-Tool "nasm(mbr)" $NASM @("-f", "bin", "-i", $bootInc, (Join-Path $BOOTDIR "mbr.asm"), "-o", $mbrBin)
    $mbrSize = (Get-Item $mbrBin).Length
    if ($mbrSize -ne $SECTOR_SIZE) { Write-Err "mbr.bin must be $SECTOR_SIZE bytes (got $mbrSize)" }
    Write-Ok "mbr.bin ($mbrSize bytes)"

    # -- Stage 2: boot16 > boot32 > boot64 (flat binary) --
    Write-Step "Stage 2"
    Invoke-Tool "nasm(stage2)" $NASM @("-f", "bin", "-i", $bootInc, (Join-Path $BOOTDIR "boot16.asm"), "-o", $s2Bin)
    $s2Size = (Get-Item $s2Bin).Length
    if ($s2Size -gt (32 * $SECTOR_SIZE)) { Write-Err "stage2.bin exceeds 32 sectors ($s2Size bytes)" }
    Write-Ok "stage2.bin ($s2Size bytes)"

    # -- Kernel: assemble ASM sources --
    $objFiles = @()

    foreach ($asmFile in $KERN_ASM) {
        $baseName = [System.IO.Path]::GetFileNameWithoutExtension($asmFile)
        $objPath  = Join-Path $BUILDDIR "$baseName.o"
        Write-Step "asm  $asmFile"
        Invoke-Tool "nasm($baseName)" $NASM @("-f", "elf64", "-g", "-F", "dwarf", (Join-Path $KERNDIR $asmFile), "-o", $objPath)
        $objFiles += $objPath
    }

    # -- Multiboot 2 shim (boot/ dir, assembled as elf64 for linking) --
    Write-Step "asm  boot/multiboot.asm"
    $mbObj = Join-Path $BUILDDIR "multiboot.o"
    Invoke-Tool "nasm(multiboot)" $NASM @("-f", "elf64", "-g", "-F", "dwarf", "-i", $bootInc, (Join-Path $BOOTDIR "multiboot.asm"), "-o", $mbObj)
    $objFiles += $mbObj

    # -- AP trampoline: flat binary -> ELF64 object --
    Write-Step "asm  $AP_TRAMPOLINE_ASM (flat binary)"
    Invoke-Tool "nasm(ap_trampoline)" $NASM @("-f", "bin", (Join-Path $KERNDIR $AP_TRAMPOLINE_ASM), "-o", (Join-Path $BUILDDIR "ap_trampoline.bin"))
    Write-Step "objcopy ap_trampoline.bin -> ELF64"
    Push-Location $BUILDDIR
    Invoke-Tool "objcopy(ap_trampoline)" $COPY @("-I", "binary", "-O", "elf64-x86-64", "-B", "i386:x86-64", "ap_trampoline.bin", "ap_trampoline.o")
    Pop-Location
    $objFiles += (Join-Path $BUILDDIR "ap_trampoline.o")

    # -- Kernel: compile C sources --
    foreach ($cFile in $KERN_C) {
        $baseName = [System.IO.Path]::GetFileNameWithoutExtension($cFile)
        $objPath  = Join-Path $BUILDDIR "$baseName.o"
        Write-Step "cc   $cFile"
        $compileFlags = $CFLAGS
        if ($cFile -eq "stdlib/stdio.c")
        {
            $compileFlags = $CFLAGS_STDIO
        }
        if ($cFile -eq "stdlib/memcpy_sse2.c" -or $cFile -like "codec/*" -or $cFile -like "gfx/*")
        {
            $compileFlags = $CFLAGS_SSE2
        }
        Invoke-Tool "clang($baseName)" $CC @($compileFlags + @("-c", (Join-Path $KERNDIR $cFile), "-o", $objPath))
        $objFiles += $objPath
    }

    # -- Kernel: link ELF > flat binary --
    Write-Step "link kernel.elf"
    Invoke-Tool "ld.lld" $LD @($LDFLAGS + $objFiles + @("-o", $kernElf))

    Write-Step "objcopy kernel.bin"
    Invoke-Tool "llvm-objcopy" $COPY @("-O", "binary", $kernElf, $kernBin)

    $kernSize = (Get-Item $kernBin).Length
    $kernSectors = [Math]::Ceiling([double]$kernSize / $SECTOR_SIZE)
    $ROOTFS = $RootfsPath
    $rootfsLayout = Get-RootfsLayout -RootfsPath $ROOTFS -SectorSize $SECTOR_SIZE -DirentSize $FPFS_DIRENT_SIZE
    $rootDirNode = $rootfsLayout.Dirs[""]
    $rootDirSecs = $rootDirNode.DirSecs
    $spareSectors = [Math]::Ceiling([double]$DISK_SPARE_BYTES / $SECTOR_SIZE)

    foreach ($dirKey in @($rootfsLayout.Dirs.Keys | Sort-Object)) {
        if ($dirKey -eq "") {
            continue
        }

        $dirNode = $rootfsLayout.Dirs[$dirKey]
        if ($dirNode.Name.Length -ge 60 -or
            [System.Text.Encoding]::ASCII.GetString([System.Text.Encoding]::ASCII.GetBytes($dirNode.Name)) -ne $dirNode.Name) {
            Write-Err "rootfs: directory name '$($dirNode.Name)' must be ASCII and shorter than 60 chars"
        }
    }

    foreach ($fileNode in $rootfsLayout.Files) {
        if ($fileNode.ParentRel -eq "" -and $fileNode.Name -ieq "kernel.bin") {
            Write-Err "rootfs: kernel.bin is reserved for the image kernel"
        }
        if ($fileNode.Name.Length -ge 60 -or
            [System.Text.Encoding]::ASCII.GetString([System.Text.Encoding]::ASCII.GetBytes($fileNode.Name)) -ne $fileNode.Name) {
            Write-Err "rootfs: filename '$($fileNode.Name)' must be ASCII and shorter than 60 chars"
        }
    }

    $FPFS_BITMAP_SECS = 1
    while ($true) {
        $FPFS_ROOT_DIR_LBA = $FPFS_BITMAP_LBA + $FPFS_BITMAP_SECS
        $FPFS_DATA_LBA = $FPFS_ROOT_DIR_LBA + $rootDirSecs
        $usedDataSectors = $kernSectors + $rootfsLayout.DirDataSectors + $rootfsLayout.FileDataSectors
        $partSectors = $FPFS_DATA_LBA + $usedDataSectors + $spareSectors

        $newBitmapSecs = [Math]::Ceiling([double]$partSectors / (8 * $SECTOR_SIZE))
        if ($newBitmapSecs -lt 1) {
            $newBitmapSecs = 1
        }

        if ($newBitmapSecs -eq $FPFS_BITMAP_SECS) {
            break
        }

        $FPFS_BITMAP_SECS = $newBitmapSecs
    }

    $FPFS_ROOT_DIR_LBA = $FPFS_BITMAP_LBA + $FPFS_BITMAP_SECS
    $FPFS_DATA_LBA = $FPFS_ROOT_DIR_LBA + $rootDirSecs
    $dataSecs = $partSectors - $FPFS_DATA_LBA
    $diskSectors = $FPFS_PARTITION_LBA + $partSectors
    $diskSize = $diskSectors * $SECTOR_SIZE
    $kernDataLBA = $FPFS_DATA_LBA

    $rootDirNode.StartLba = [uint32]$FPFS_ROOT_DIR_LBA
    $rootDirNode.NextSlot = 1

    $nextDataLBA = $FPFS_DATA_LBA + $kernSectors
    foreach ($dirKey in @($rootfsLayout.Dirs.Keys | Sort-Object)) {
        if ($dirKey -eq "") {
            continue
        }

        $dirNode = $rootfsLayout.Dirs[$dirKey]
        $dirNode.StartLba = [uint32]$nextDataLBA
        $dirNode.NextSlot = 1
        $nextDataLBA += $dirNode.DirSecs
    }

    foreach ($fileNode in $rootfsLayout.Files) {
        $fileNode.StartLba = [uint32]$nextDataLBA
        $nextDataLBA += $fileNode.Secs
    }

    Write-Ok "kernel.bin ($kernSize bytes, $kernSectors sectors)"

    # -- Disk image: MBR + Stage2 + FPFS partition --
    Write-Step "FPFS disk image"
    $disk = [byte[]]::new($diskSize)

    $mbr  = [System.IO.File]::ReadAllBytes($mbrBin)
    $s2   = [System.IO.File]::ReadAllBytes($s2Bin)
    $kern = [System.IO.File]::ReadAllBytes($kernBin)

    # MBR at LBA 0
    [Array]::Copy($mbr, 0, $disk, 0, $mbr.Length)
    [Array]::Copy([BitConverter]::GetBytes([uint32]$partSectors), 0, $disk, 0x1CA, 4)
    # Stage2 at LBA 1
    [Array]::Copy($s2,  0, $disk, ($STAGE2_START_SECTOR * $SECTOR_SIZE), $s2.Length)

    # --- FPFS superblock at partition LBA 0 (disk LBA 33) ---
    $superOff = ($FPFS_PARTITION_LBA + $FPFS_SUPER_LBA) * $SECTOR_SIZE
    $magic = [BitConverter]::GetBytes([uint32]0x53465046)
    [Array]::Copy($magic, 0, $disk, $superOff + 0,  4)
    $v = [BitConverter]::GetBytes([uint32]1)
    [Array]::Copy($v, 0, $disk, $superOff + 4,  4)
    $v = [BitConverter]::GetBytes([uint32]$partSectors)
    [Array]::Copy($v, 0, $disk, $superOff + 8,  4)
    $v = [BitConverter]::GetBytes([uint16]$SECTOR_SIZE)
    [Array]::Copy($v, 0, $disk, $superOff + 12, 2)
    $v = [BitConverter]::GetBytes([uint16]256)
    [Array]::Copy($v, 0, $disk, $superOff + 14, 2)
    $v = [BitConverter]::GetBytes([uint32]$FPFS_TAG_TABLE_LBA)
    [Array]::Copy($v, 0, $disk, $superOff + 16, 4)
    $v = [BitConverter]::GetBytes([uint32]$FPFS_TAG_TABLE_SECS)
    [Array]::Copy($v, 0, $disk, $superOff + 20, 4)
    $v = [BitConverter]::GetBytes([uint32]$FPFS_BITMAP_LBA)
    [Array]::Copy($v, 0, $disk, $superOff + 24, 4)
    $v = [BitConverter]::GetBytes([uint32]$FPFS_BITMAP_SECS)
    [Array]::Copy($v, 0, $disk, $superOff + 28, 4)
    $v = [BitConverter]::GetBytes([uint32]$FPFS_ROOT_DIR_LBA)
    [Array]::Copy($v, 0, $disk, $superOff + 32, 4)
    $v = [BitConverter]::GetBytes([uint32]$rootDirSecs)
    [Array]::Copy($v, 0, $disk, $superOff + 36, 4)
    $v = [BitConverter]::GetBytes([uint32]$FPFS_DATA_LBA)
    [Array]::Copy($v, 0, $disk, $superOff + 40, 4)
    $v = [BitConverter]::GetBytes([uint32]$dataSecs)
    [Array]::Copy($v, 0, $disk, $superOff + 44, 4)
    $v = [BitConverter]::GetBytes([uint32]$kernDataLBA)
    [Array]::Copy($v, 0, $disk, $superOff + 48, 4)
    $v = [BitConverter]::GetBytes([uint32]$kernSize)
    [Array]::Copy($v, 0, $disk, $superOff + 52, 4)
    $label = [System.Text.Encoding]::ASCII.GetBytes("FOOLS_PARADISE")
    [Array]::Copy($label, 0, $disk, $superOff + 56, $label.Length)

    # --- Allocation bitmap ---
    $bmOff = ($FPFS_PARTITION_LBA + $FPFS_BITMAP_LBA) * $SECTOR_SIZE
    Mark-BitmapRange -Disk $disk -BitmapOffset $bmOff -StartBit 0 -Count $FPFS_DATA_LBA
    Mark-BitmapRange -Disk $disk -BitmapOffset $bmOff -StartBit $kernDataLBA -Count $kernSectors

    # --- Root directory ---
    Write-FpfsDirEntry -Disk $disk -SectorSize $SECTOR_SIZE -PartitionLba $FPFS_PARTITION_LBA -DirLba $FPFS_ROOT_DIR_LBA -Slot 0 -Flags 0x01 -StartLba $kernDataLBA -Size $kernSize -ParentLba $FPFS_ROOT_DIR_LBA -Name "kernel.bin"

    # --- Kernel data ---
    $kernDiskOff = ($FPFS_PARTITION_LBA + $kernDataLBA) * $SECTOR_SIZE
    [Array]::Copy($kern, 0, $disk, $kernDiskOff, $kern.Length)

    # --- Allocate and initialize packed directories ---
    foreach ($dirKey in @($rootfsLayout.Dirs.Keys | Sort-Object)) {
        if ($dirKey -eq "") {
            continue
        }

        $dirNode = $rootfsLayout.Dirs[$dirKey]
        $parentNode = $rootfsLayout.Dirs[$dirNode.ParentRel]
        Mark-BitmapRange -Disk $disk -BitmapOffset $bmOff -StartBit $dirNode.StartLba -Count $dirNode.DirSecs

        Write-FpfsDirEntry -Disk $disk -SectorSize $SECTOR_SIZE -PartitionLba $FPFS_PARTITION_LBA -DirLba $dirNode.StartLba -Slot 0 -Flags 0x03 -StartLba $parentNode.StartLba -Size ($parentNode.DirSecs * $SECTOR_SIZE) -ParentLba $dirNode.StartLba -Name ".."
    }

    # --- Add directory entries to their parents ---
    foreach ($dirKey in @($rootfsLayout.Dirs.Keys | Sort-Object)) {
        if ($dirKey -eq "") {
            continue
        }

        $dirNode = $rootfsLayout.Dirs[$dirKey]
        $parentNode = $rootfsLayout.Dirs[$dirNode.ParentRel]
        Write-FpfsDirEntry -Disk $disk -SectorSize $SECTOR_SIZE -PartitionLba $FPFS_PARTITION_LBA -DirLba $parentNode.StartLba -Slot $parentNode.NextSlot -Flags 0x03 -StartLba $dirNode.StartLba -Size ($dirNode.DirSecs * $SECTOR_SIZE) -ParentLba $parentNode.StartLba -Name $dirNode.Name
        $parentNode.NextSlot++
        Write-Ok "  rootfs: dir /$($dirNode.RelPath) ($($dirNode.DirSecs) secs @ LBA $($FPFS_PARTITION_LBA + $dirNode.StartLba))"
    }

    # --- Pack files into their real parent directories ---
    foreach ($fileNode in $rootfsLayout.Files) {
        $parentNode = $rootfsLayout.Dirs[$fileNode.ParentRel]
        $fileDiskOff = ($FPFS_PARTITION_LBA + $fileNode.StartLba) * $SECTOR_SIZE
        $fileBytes = [System.IO.File]::ReadAllBytes($fileNode.FullPath)

        Write-FpfsDirEntry -Disk $disk -SectorSize $SECTOR_SIZE -PartitionLba $FPFS_PARTITION_LBA -DirLba $parentNode.StartLba -Slot $parentNode.NextSlot -Flags 0x01 -StartLba $fileNode.StartLba -Size $fileNode.Size -ParentLba $parentNode.StartLba -Name $fileNode.Name
        $parentNode.NextSlot++

        Mark-BitmapRange -Disk $disk -BitmapOffset $bmOff -StartBit $fileNode.StartLba -Count $fileNode.Secs
        if ($fileNode.Size -gt 0) {
            [Array]::Copy($fileBytes, 0, $disk, $fileDiskOff, $fileNode.Size)
        }

        Write-Ok "  rootfs: /$($fileNode.RelPath) ($($fileNode.Size) bytes, $($fileNode.Secs) secs @ LBA $($FPFS_PARTITION_LBA + $fileNode.StartLba))"
    }

    [System.IO.File]::WriteAllBytes((Join-Path $BUILDDIR "disk.img"), $disk)
    [System.IO.File]::WriteAllText((Join-Path $BUILDDIR "disk.built.sha256"), (Get-Sha256Hex $disk))
    Write-Ok "disk.img ($diskSize bytes)  [MBR=$($mbr.Length) stage2=$($s2.Length) kernel=$($kern.Length)]"
    Write-Ok "FPFS: super@LBA$($FPFS_PARTITION_LBA) root=$($rootDirSecs) secs data@LBA$($FPFS_PARTITION_LBA+$FPFS_DATA_LBA) free-target=$DISK_SPARE_BYTES"
    if ($rootfsLayout.DirCount -gt 0 -or $rootfsLayout.FileCount -gt 0) {
        Write-Ok "FPFS: packed $($rootfsLayout.DirCount) dirs, $($rootfsLayout.FileCount) files"
    }

    Write-Host "`n  BUILD COMPLETE" -ForegroundColor Green
}

# --- UPDATE (preserve FS, patch kernel in-place) --------------------------------
function Do-Update {
    Write-Host "`n[UPDATE]" -ForegroundColor Yellow

    Require-Tool $NASM "nasm"         "NASM"
    Require-Tool $CC   "clang"        "CC"
    Require-Tool $LD   "ld.lld"       "LD"
    Require-Tool $COPY "llvm-objcopy" "OBJCOPY"

    $diskPath = Join-Path $BUILDDIR "disk.img"
    if (-not (Test-Path $diskPath)) { Write-Err "No disk image -- run 'build' first to create one" }

    if (-not (Test-Path $BUILDDIR)) { New-Item -ItemType Directory -Path $BUILDDIR | Out-Null }
    Backup-DiskImage

    $bootInc = "$BOOTDIR/"
    $mbrBin  = Join-Path $BUILDDIR "mbr.bin"
    $s2Bin   = Join-Path $BUILDDIR "stage2.bin"
    $kernElf = Join-Path $BUILDDIR "kernel.elf"
    $kernBin = Join-Path $BUILDDIR "kernel.bin"

    # -- Stage 1: MBR --
    Write-Step "MBR"
    Invoke-Tool "nasm(mbr)" $NASM @("-f", "bin", "-i", $bootInc, (Join-Path $BOOTDIR "mbr.asm"), "-o", $mbrBin)
    $mbrSize = (Get-Item $mbrBin).Length
    if ($mbrSize -ne $SECTOR_SIZE) { Write-Err "mbr.bin must be $SECTOR_SIZE bytes (got $mbrSize)" }
    Write-Ok "mbr.bin"

    # -- Stage 2 --
    Write-Step "Stage 2"
    Invoke-Tool "nasm(stage2)" $NASM @("-f", "bin", "-i", $bootInc, (Join-Path $BOOTDIR "boot16.asm"), "-o", $s2Bin)
    $s2Size = (Get-Item $s2Bin).Length
    if ($s2Size -gt (32 * $SECTOR_SIZE)) { Write-Err "stage2.bin exceeds 32 sectors ($s2Size bytes)" }
    Write-Ok "stage2.bin"

    # -- Kernel: assemble + compile --
    $objFiles = @()
    foreach ($asmFile in $KERN_ASM) {
        $baseName = [System.IO.Path]::GetFileNameWithoutExtension($asmFile)
        $objPath  = Join-Path $BUILDDIR "$baseName.o"
        Write-Step "asm  $asmFile"
        Invoke-Tool "nasm($baseName)" $NASM @("-f", "elf64", "-g", "-F", "dwarf", (Join-Path $KERNDIR $asmFile), "-o", $objPath)
        $objFiles += $objPath
    }

    # -- Multiboot 2 shim --
    Write-Step "asm  boot/multiboot.asm"
    $mbObj = Join-Path $BUILDDIR "multiboot.o"
    Invoke-Tool "nasm(multiboot)" $NASM @("-f", "elf64", "-g", "-F", "dwarf", "-i", $bootInc, (Join-Path $BOOTDIR "multiboot.asm"), "-o", $mbObj)
    $objFiles += $mbObj

    # -- AP trampoline: flat binary -> ELF64 object --
    Write-Step "asm  $AP_TRAMPOLINE_ASM (flat binary)"
    Invoke-Tool "nasm(ap_trampoline)" $NASM @("-f", "bin", (Join-Path $KERNDIR $AP_TRAMPOLINE_ASM), "-o", (Join-Path $BUILDDIR "ap_trampoline.bin"))
    Write-Step "objcopy ap_trampoline.bin -> ELF64"
    Push-Location $BUILDDIR
    Invoke-Tool "objcopy(ap_trampoline)" $COPY @("-I", "binary", "-O", "elf64-x86-64", "-B", "i386:x86-64", "ap_trampoline.bin", "ap_trampoline.o")
    Pop-Location
    $objFiles += (Join-Path $BUILDDIR "ap_trampoline.o")

    foreach ($cFile in $KERN_C) {
        $baseName = [System.IO.Path]::GetFileNameWithoutExtension($cFile)
        $objPath  = Join-Path $BUILDDIR "$baseName.o"
        Write-Step "cc   $cFile"
        $compileFlags = $CFLAGS
        if ($cFile -eq "stdlib/stdio.c")
        {
            $compileFlags = $CFLAGS_STDIO
        }
        if ($cFile -eq "stdlib/memcpy_sse2.c" -or $cFile -like "codec/*" -or $cFile -like "gfx/*")
        {
            $compileFlags = $CFLAGS_SSE2
        }
        Invoke-Tool "clang($baseName)" $CC @($compileFlags + @("-c", (Join-Path $KERNDIR $cFile), "-o", $objPath))
        $objFiles += $objPath
    }
    Write-Step "link kernel.elf"
    Invoke-Tool "ld.lld" $LD @($LDFLAGS + $objFiles + @("-o", $kernElf))
    Write-Step "objcopy kernel.bin"
    Invoke-Tool "llvm-objcopy" $COPY @("-O", "binary", $kernElf, $kernBin)

    $kernSize    = (Get-Item $kernBin).Length
    $kernSectors = [Math]::Ceiling($kernSize / $SECTOR_SIZE)
    Write-Ok "kernel.bin ($kernSize bytes, $kernSectors sectors)"

    # -- Patch existing disk.img in-place --
    Write-Step "patching disk.img (preserving FS)"
    $disk = [System.IO.File]::ReadAllBytes($diskPath)

    $mbr  = [System.IO.File]::ReadAllBytes($mbrBin)
    $s2   = [System.IO.File]::ReadAllBytes($s2Bin)
    $kern = [System.IO.File]::ReadAllBytes($kernBin)

    # read old kernel size from superblock so we can free old bitmap bits
    $superOff = ($FPFS_PARTITION_LBA + $FPFS_SUPER_LBA) * $SECTOR_SIZE
    if ([BitConverter]::ToUInt32($disk, $superOff + 0) -ne 0x53465046) { Write-Err "disk.img has invalid FPFS superblock magic" }
    $partSectors = [BitConverter]::ToUInt32($disk, $superOff + 8)
    $fpfsRootDirLba = [BitConverter]::ToUInt32($disk, $superOff + 32)
    $kernDataLBA = [BitConverter]::ToUInt32($disk, $superOff + 48)
    $oldKernSize = [BitConverter]::ToUInt32($disk, $superOff + 52)
    $oldKernSecs = [Math]::Ceiling($oldKernSize / $SECTOR_SIZE)
    if ($oldKernSecs -eq 0) { $oldKernSecs = $kernSectors }  # first time fallback
    if ($kernSectors -gt $oldKernSecs) {
        $bmCheckOff = ($FPFS_PARTITION_LBA + $FPFS_BITMAP_LBA) * $SECTOR_SIZE
        for ($bit = ($kernDataLBA + $oldKernSecs); $bit -lt ($kernDataLBA + $kernSectors); $bit++) {
            $byteIdx = [Math]::Floor($bit / 8)
            $bitMask = (1 -shl ($bit % 8))
            if (($disk[$bmCheckOff + $byteIdx] -band $bitMask) -ne 0) {
                Write-Err "kernel grew into allocated sector $bit -- run 'rebuild' or 'update-disk'"
            }
        }
    }

    # overwrite MBR
    [Array]::Copy($mbr, 0, $disk, 0, $mbr.Length)
    [Array]::Copy([BitConverter]::GetBytes([uint32]$partSectors), 0, $disk, 0x1CA, 4)
    # overwrite Stage2
    [Array]::Clear($disk, ($STAGE2_START_SECTOR * $SECTOR_SIZE), (32 * $SECTOR_SIZE))
    [Array]::Copy($s2, 0, $disk, ($STAGE2_START_SECTOR * $SECTOR_SIZE), $s2.Length)

    # update superblock: kernel_lba + kernel_size
    $v = [BitConverter]::GetBytes([uint32]$kernDataLBA)
    [Array]::Copy($v, 0, $disk, $superOff + 48, 4)
    $v = [BitConverter]::GetBytes([uint32]$kernSize)
    [Array]::Copy($v, 0, $disk, $superOff + 52, 4)

    # update bitmap: clear old kernel bits, set new kernel bits
    $bmOff = ($FPFS_PARTITION_LBA + $FPFS_BITMAP_LBA) * $SECTOR_SIZE
    for ($bit = $kernDataLBA; $bit -lt ($kernDataLBA + $oldKernSecs); $bit++) {
        $byteIdx = [Math]::Floor($bit / 8)
        $bitMask = (1 -shl ($bit % 8))
        $disk[$bmOff + $byteIdx] = $disk[$bmOff + $byteIdx] -band (-bnot $bitMask)
    }
    for ($bit = $kernDataLBA; $bit -lt ($kernDataLBA + $kernSectors); $bit++) {
        $byteIdx = [Math]::Floor($bit / 8)
        $bitMask = (1 -shl ($bit % 8))
        $disk[$bmOff + $byteIdx] = $disk[$bmOff + $byteIdx] -bor $bitMask
    }

    # update root dir entry for kernel.bin (first entry): size field
    $dirOff = ($FPFS_PARTITION_LBA + $fpfsRootDirLba) * $SECTOR_SIZE
    $v = [BitConverter]::GetBytes([uint32]$kernSize)
    [Array]::Copy($v, 0, $disk, $dirOff + 24, 4)

    # overwrite kernel data at DATA_LBA
    $kernDiskOff = ($FPFS_PARTITION_LBA + $kernDataLBA) * $SECTOR_SIZE
    # zero old kernel area first (in case new is smaller)
    $oldArea = $oldKernSecs * $SECTOR_SIZE
    for ($i = 0; $i -lt $oldArea -and ($kernDiskOff + $i) -lt $disk.Length; $i++) {
        $disk[$kernDiskOff + $i] = 0
    }
    [Array]::Copy($kern, 0, $disk, $kernDiskOff, $kern.Length)

    [System.IO.File]::WriteAllBytes($diskPath, $disk)
    Write-Ok "disk.img patched  [kernel=$kernSize FS preserved]"

    Write-Host "`n  UPDATE COMPLETE" -ForegroundColor Green
}

# --- RUN -------------------------------------------------------------------------
function Do-Run {
    param([switch]$LogToFile)

    Require-Tool $QEMU "qemu-system-x86_64" "QEMU"

    $diskPath = Join-Path $BUILDDIR "disk.img"
    if (-not (Test-Path $diskPath)) { Write-Err "No disk image - run 'build' first" }

    Assert-QemuStopped

    $qemuArgs = @(
        "-drive", "format=raw,file=$diskPath,index=0,if=ide",
        "-vga", "std",
        "-m", "4G",
        "-accel", "tcg,thread=multi",
        "-cpu", "max",
        "-smp", "2",
        "-no-reboot",
        "-no-shutdown",
        "-device", "qemu-xhci,id=xhci",
        "-device", "usb-mouse,bus=xhci.0",
        "-device", "usb-kbd,bus=xhci.0"
    ) + (Get-QemuDisplayArgs) + (Get-QemuAudioArgs)

    if ($LogToFile) {
        Ensure-LogDir
        $logPath = Join-Path $LOGDIR "serial.log"
        Remove-Item $logPath -ErrorAction SilentlyContinue
        $qemuArgs += @("-debugcon", "file:$logPath")
        Write-Host "`n[RUN] QEMU (serial > logs/serial.log)" -ForegroundColor Yellow
    } else {
        $qemuArgs += @("-debugcon", "stdio")
        Write-Host "`n[RUN] QEMU (serial > stdout)" -ForegroundColor Yellow
    }

    Write-Step "Starting QEMU..."
    & $QEMU @qemuArgs
}

# --- DEBUG -----------------------------------------------------------------------
function Do-Debug {
    Require-Tool $QEMU "qemu-system-x86_64" "QEMU"

    $diskPath = Join-Path $BUILDDIR "disk.img"
    if (-not (Test-Path $diskPath)) { Write-Err "No disk image - run 'build' first" }

    Assert-QemuStopped
    Ensure-LogDir

    $logPath = Join-Path $LOGDIR "serial.log"
    Remove-Item $logPath -ErrorAction SilentlyContinue

    Write-Host "`n[DEBUG] QEMU frozen -- waiting for GDB on localhost:1234" -ForegroundColor Yellow
    Write-Host "        serial output -> logs/serial.log" -ForegroundColor DarkGray
    Write-Host "        Attach VS Code debugger (F5) or run:" -ForegroundColor DarkGray
    if ($GDB) {
        Write-Host "        $GDB -x .gdbinit" -ForegroundColor DarkGray
    } else {
        Write-Host "        gdb -x .gdbinit" -ForegroundColor DarkGray
    }

    $qemuArgs = @(
        "-drive", "format=raw,file=$diskPath,index=0,if=ide",
        "-vga", "std",
        "-m", "4G",
        "-accel", "tcg,thread=multi",
        "-cpu", "max",
        "-smp", "2",
        "-no-reboot",
        "-no-shutdown",
        "-device", "qemu-xhci,id=xhci",
        "-device", "usb-mouse,bus=xhci.0",
        "-device", "usb-kbd,bus=xhci.0"
    ) + (Get-QemuAudioArgs) + @(
        "-debugcon", "file:$logPath",
        "-s", "-S"
    )

    & $QEMU @qemuArgs
}

# --- UPDATE-DISK (repack FPFS from rootfs, reuse compiled binaries) ---------------
function Do-UpdateDisk {
    param(
        [string]$SourceRoot = (Join-Path $ROOT "rootfs"),
        [switch]$AllowFilesystemChanges,
        [switch]$Force
    )

    Write-Host "`n[UPDATE-DISK]" -ForegroundColor Yellow

    Assert-QemuStopped

    if (-not $AllowFilesystemChanges) {
        Assert-FpfsMatchesRootfs -Force:$Force -AllowTags
    }

    $diskPath = Join-Path $BUILDDIR "disk.img"
    $existingTree = if (Test-Path $diskPath) { Get-FpfsImageTree -DiskPath $diskPath } else { $null }
    Backup-DiskImage

    foreach ($needed in @("mbr.bin", "stage2.bin", "kernel.bin")) {
        if (-not (Test-Path (Join-Path $BUILDDIR $needed))) {
            Write-Err "Missing $needed -- run 'build' or 'rebuild' first"
        }
    }

    $mbrBin  = Join-Path $BUILDDIR "mbr.bin"
    $s2Bin   = Join-Path $BUILDDIR "stage2.bin"
    $kernBin = Join-Path $BUILDDIR "kernel.bin"

    $kernSize    = (Get-Item $kernBin).Length
    $kernSectors = [Math]::Ceiling([double]$kernSize / $SECTOR_SIZE)
    $ROOTFS      = [System.IO.Path]::GetFullPath($SourceRoot)
    if (-not (Test-Path $ROOTFS) -or -not (Get-Item $ROOTFS).PSIsContainer) {
        throw "FPFS source must be an existing folder: $ROOTFS"
    }
    $rootfsLayout = Get-RootfsLayout -RootfsPath $ROOTFS -SectorSize $SECTOR_SIZE -DirentSize $FPFS_DIRENT_SIZE
    $rootDirNode  = $rootfsLayout.Dirs[""]
    $rootDirSecs  = $rootDirNode.DirSecs
    $spareSectors = [Math]::Ceiling([double]$DISK_SPARE_BYTES / $SECTOR_SIZE)

    foreach ($dirKey in @($rootfsLayout.Dirs.Keys | Sort-Object)) {
        if ($dirKey -eq "") { continue }
        $dirNode = $rootfsLayout.Dirs[$dirKey]
        if ($dirNode.Name.Length -ge 60 -or
            [System.Text.Encoding]::ASCII.GetString([System.Text.Encoding]::ASCII.GetBytes($dirNode.Name)) -ne $dirNode.Name) {
            Write-Err "rootfs: directory name '$($dirNode.Name)' too long (max 59 chars)"
        }
    }
    foreach ($fileNode in $rootfsLayout.Files) {
        if ($fileNode.ParentRel -eq "" -and $fileNode.Name -ieq "kernel.bin") {
            Write-Err "rootfs: kernel.bin is reserved for the image kernel"
        }
        if ($fileNode.Name.Length -ge 60 -or
            [System.Text.Encoding]::ASCII.GetString([System.Text.Encoding]::ASCII.GetBytes($fileNode.Name)) -ne $fileNode.Name) {
            Write-Err "rootfs: filename '$($fileNode.Name)' too long (max 59 chars)"
        }
    }

    $FPFS_BITMAP_SECS = 1
    while ($true) {
        $FPFS_ROOT_DIR_LBA = $FPFS_BITMAP_LBA + $FPFS_BITMAP_SECS
        $FPFS_DATA_LBA = $FPFS_ROOT_DIR_LBA + $rootDirSecs
        $usedDataSectors = $kernSectors + $rootfsLayout.DirDataSectors + $rootfsLayout.FileDataSectors
        $partSectors = $FPFS_DATA_LBA + $usedDataSectors + $spareSectors

        $newBitmapSecs = [Math]::Ceiling([double]$partSectors / (8 * $SECTOR_SIZE))
        if ($newBitmapSecs -lt 1) { $newBitmapSecs = 1 }
        if ($newBitmapSecs -eq $FPFS_BITMAP_SECS) { break }
        $FPFS_BITMAP_SECS = $newBitmapSecs
    }

    $FPFS_ROOT_DIR_LBA = $FPFS_BITMAP_LBA + $FPFS_BITMAP_SECS
    $FPFS_DATA_LBA = $FPFS_ROOT_DIR_LBA + $rootDirSecs
    $dataSecs = $partSectors - $FPFS_DATA_LBA
    $diskSectors = $FPFS_PARTITION_LBA + $partSectors
    $diskSize = $diskSectors * $SECTOR_SIZE
    $kernDataLBA = $FPFS_DATA_LBA

    $rootDirNode.StartLba = [uint32]$FPFS_ROOT_DIR_LBA
    $rootDirNode.NextSlot = 1

    $nextDataLBA = $FPFS_DATA_LBA + $kernSectors
    foreach ($dirKey in @($rootfsLayout.Dirs.Keys | Sort-Object)) {
        if ($dirKey -eq "") { continue }
        $dirNode = $rootfsLayout.Dirs[$dirKey]
        $dirNode.StartLba = [uint32]$nextDataLBA
        $dirNode.NextSlot = 1
        $nextDataLBA += $dirNode.DirSecs
    }
    foreach ($fileNode in $rootfsLayout.Files) {
        $fileNode.StartLba = [uint32]$nextDataLBA
        $nextDataLBA += $fileNode.Secs
    }

    Write-Step "FPFS disk image (repack)"
    $disk = [byte[]]::new($diskSize)

    $mbr  = [System.IO.File]::ReadAllBytes($mbrBin)
    $s2   = [System.IO.File]::ReadAllBytes($s2Bin)
    $kern = [System.IO.File]::ReadAllBytes($kernBin)
    if ($mbr.Length -ne $SECTOR_SIZE) { Write-Err "mbr.bin must be $SECTOR_SIZE bytes (got $($mbr.Length))" }
    if ($s2.Length -gt (32 * $SECTOR_SIZE)) { Write-Err "stage2.bin exceeds 32 sectors ($($s2.Length) bytes)" }

    [Array]::Copy($mbr, 0, $disk, 0, $mbr.Length)
    [Array]::Copy([BitConverter]::GetBytes([uint32]$partSectors), 0, $disk, 0x1CA, 4)
    [Array]::Copy($s2,  0, $disk, ($STAGE2_START_SECTOR * $SECTOR_SIZE), $s2.Length)

    # --- FPFS superblock ---
    $superOff = ($FPFS_PARTITION_LBA + $FPFS_SUPER_LBA) * $SECTOR_SIZE
    $magic = [BitConverter]::GetBytes([uint32]0x53465046)
    [Array]::Copy($magic, 0, $disk, $superOff + 0,  4)
    $v = [BitConverter]::GetBytes([uint32]1)
    [Array]::Copy($v, 0, $disk, $superOff + 4,  4)
    $v = [BitConverter]::GetBytes([uint32]$partSectors)
    [Array]::Copy($v, 0, $disk, $superOff + 8,  4)
    $v = [BitConverter]::GetBytes([uint16]$SECTOR_SIZE)
    [Array]::Copy($v, 0, $disk, $superOff + 12, 2)
    $v = [BitConverter]::GetBytes([uint16]256)
    [Array]::Copy($v, 0, $disk, $superOff + 14, 2)
    $v = [BitConverter]::GetBytes([uint32]$FPFS_TAG_TABLE_LBA)
    [Array]::Copy($v, 0, $disk, $superOff + 16, 4)
    $v = [BitConverter]::GetBytes([uint32]$FPFS_TAG_TABLE_SECS)
    [Array]::Copy($v, 0, $disk, $superOff + 20, 4)
    $v = [BitConverter]::GetBytes([uint32]$FPFS_BITMAP_LBA)
    [Array]::Copy($v, 0, $disk, $superOff + 24, 4)
    $v = [BitConverter]::GetBytes([uint32]$FPFS_BITMAP_SECS)
    [Array]::Copy($v, 0, $disk, $superOff + 28, 4)
    $v = [BitConverter]::GetBytes([uint32]$FPFS_ROOT_DIR_LBA)
    [Array]::Copy($v, 0, $disk, $superOff + 32, 4)
    $v = [BitConverter]::GetBytes([uint32]$rootDirSecs)
    [Array]::Copy($v, 0, $disk, $superOff + 36, 4)
    $v = [BitConverter]::GetBytes([uint32]$FPFS_DATA_LBA)
    [Array]::Copy($v, 0, $disk, $superOff + 40, 4)
    $v = [BitConverter]::GetBytes([uint32]$dataSecs)
    [Array]::Copy($v, 0, $disk, $superOff + 44, 4)
    $v = [BitConverter]::GetBytes([uint32]$kernDataLBA)
    [Array]::Copy($v, 0, $disk, $superOff + 48, 4)
    $v = [BitConverter]::GetBytes([uint32]$kernSize)
    [Array]::Copy($v, 0, $disk, $superOff + 52, 4)
    $label = [System.Text.Encoding]::ASCII.GetBytes("FOOLS_PARADISE")
    [Array]::Copy($label, 0, $disk, $superOff + 56, $label.Length)
    if ($existingTree) {
        $tagTableOffset = ($FPFS_PARTITION_LBA + $FPFS_TAG_TABLE_LBA) * $SECTOR_SIZE
        [Array]::Copy($existingTree.TagTable, 0, $disk, $tagTableOffset, $existingTree.TagTable.Length)
    }

    # --- Allocation bitmap ---
    $bmOff = ($FPFS_PARTITION_LBA + $FPFS_BITMAP_LBA) * $SECTOR_SIZE
    Mark-BitmapRange -Disk $disk -BitmapOffset $bmOff -StartBit 0 -Count $FPFS_DATA_LBA
    Mark-BitmapRange -Disk $disk -BitmapOffset $bmOff -StartBit $kernDataLBA -Count $kernSectors

    # --- Root directory ---
    Write-FpfsDirEntry -Disk $disk -SectorSize $SECTOR_SIZE -PartitionLba $FPFS_PARTITION_LBA -DirLba $FPFS_ROOT_DIR_LBA -Slot 0 -Flags 0x01 -StartLba $kernDataLBA -Size $kernSize -ParentLba $FPFS_ROOT_DIR_LBA -Name "kernel.bin"
    if ($existingTree -and $existingTree.EntryMetadata.ContainsKey("kernel.bin")) {
        Set-FpfsEntryMetadata -Disk $disk -PartitionLba $FPFS_PARTITION_LBA -DirLba $FPFS_ROOT_DIR_LBA -Slot 0 -Metadata $existingTree.EntryMetadata["kernel.bin"]
    }

    # --- Kernel data ---
    $kernDiskOff = ($FPFS_PARTITION_LBA + $kernDataLBA) * $SECTOR_SIZE
    [Array]::Copy($kern, 0, $disk, $kernDiskOff, $kern.Length)

    # --- Directories ---
    foreach ($dirKey in @($rootfsLayout.Dirs.Keys | Sort-Object)) {
        if ($dirKey -eq "") { continue }
        $dirNode = $rootfsLayout.Dirs[$dirKey]
        $parentNode = $rootfsLayout.Dirs[$dirNode.ParentRel]
        Mark-BitmapRange -Disk $disk -BitmapOffset $bmOff -StartBit $dirNode.StartLba -Count $dirNode.DirSecs
        Write-FpfsDirEntry -Disk $disk -SectorSize $SECTOR_SIZE -PartitionLba $FPFS_PARTITION_LBA -DirLba $dirNode.StartLba -Slot 0 -Flags 0x03 -StartLba $parentNode.StartLba -Size ($parentNode.DirSecs * $SECTOR_SIZE) -ParentLba $dirNode.StartLba -Name ".."
    }

    foreach ($dirKey in @($rootfsLayout.Dirs.Keys | Sort-Object)) {
        if ($dirKey -eq "") { continue }
        $dirNode = $rootfsLayout.Dirs[$dirKey]
        $parentNode = $rootfsLayout.Dirs[$dirNode.ParentRel]
        $slot = $parentNode.NextSlot
        Write-FpfsDirEntry -Disk $disk -SectorSize $SECTOR_SIZE -PartitionLba $FPFS_PARTITION_LBA -DirLba $parentNode.StartLba -Slot $slot -Flags 0x03 -StartLba $dirNode.StartLba -Size ($dirNode.DirSecs * $SECTOR_SIZE) -ParentLba $parentNode.StartLba -Name $dirNode.Name
        if ($existingTree -and $existingTree.EntryMetadata.ContainsKey($dirNode.RelPath)) {
            Set-FpfsEntryMetadata -Disk $disk -PartitionLba $FPFS_PARTITION_LBA -DirLba $parentNode.StartLba -Slot $slot -Metadata $existingTree.EntryMetadata[$dirNode.RelPath]
        }
        $parentNode.NextSlot++
        Write-Ok "  rootfs: dir /$($dirNode.RelPath) ($($dirNode.DirSecs) secs @ LBA $($FPFS_PARTITION_LBA + $dirNode.StartLba))"
    }

    # --- Files ---
    foreach ($fileNode in $rootfsLayout.Files) {
        $parentNode = $rootfsLayout.Dirs[$fileNode.ParentRel]
        $fileDiskOff = ($FPFS_PARTITION_LBA + $fileNode.StartLba) * $SECTOR_SIZE
        $fileBytes = [System.IO.File]::ReadAllBytes($fileNode.FullPath)

        $slot = $parentNode.NextSlot
        Write-FpfsDirEntry -Disk $disk -SectorSize $SECTOR_SIZE -PartitionLba $FPFS_PARTITION_LBA -DirLba $parentNode.StartLba -Slot $slot -Flags 0x01 -StartLba $fileNode.StartLba -Size $fileNode.Size -ParentLba $parentNode.StartLba -Name $fileNode.Name
        if ($existingTree -and $existingTree.EntryMetadata.ContainsKey($fileNode.RelPath)) {
            Set-FpfsEntryMetadata -Disk $disk -PartitionLba $FPFS_PARTITION_LBA -DirLba $parentNode.StartLba -Slot $slot -Metadata $existingTree.EntryMetadata[$fileNode.RelPath]
        }
        $parentNode.NextSlot++
        Mark-BitmapRange -Disk $disk -BitmapOffset $bmOff -StartBit $fileNode.StartLba -Count $fileNode.Secs
        if ($fileNode.Size -gt 0) {
            [Array]::Copy($fileBytes, 0, $disk, $fileDiskOff, $fileNode.Size)
        }
        Write-Ok "  rootfs: /$($fileNode.RelPath) ($($fileNode.Size) bytes, $($fileNode.Secs) secs @ LBA $($FPFS_PARTITION_LBA + $fileNode.StartLba))"
    }

    [System.IO.File]::WriteAllBytes((Join-Path $BUILDDIR "disk.img"), $disk)
    [System.IO.File]::WriteAllText((Join-Path $BUILDDIR "disk.built.sha256"), (Get-Sha256Hex $disk))
    Write-Ok "disk.img ($diskSize bytes)  [MBR=$($mbr.Length) stage2=$($s2.Length) kernel=$($kern.Length)]"
    Write-Ok "FPFS: super@LBA$($FPFS_PARTITION_LBA) root=$($rootDirSecs) secs data@LBA$($FPFS_PARTITION_LBA+$FPFS_DATA_LBA)"
    if ($rootfsLayout.DirCount -gt 0 -or $rootfsLayout.FileCount -gt 0) {
        Write-Ok "FPFS: packed $($rootfsLayout.DirCount) dirs, $($rootfsLayout.FileCount) files"
    }

    Write-Host "`n  UPDATE-DISK COMPLETE" -ForegroundColor Green
}

# --- TEST (host checks + headless MOSL suite) --------------------------
function Test-HostSubsystems {
    Require-Tool $CC "clang" "CC"

    $binary = Join-Path $env:TEMP ("jonos-host-{0}.exe" -f [Guid]::NewGuid().ToString('N'))
    try {
        foreach ($name in 'fpfs_storage', 'heap_growth', 'codec') {
            $source = Join-Path $ROOT "tests/host/${name}_test.c"
            Invoke-Tool "clang(host $name)" $CC @(
                "-std=c11", "-O0", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-I$KERNDIR", $source, "-o", $binary
            )
            & $binary
            if ($LASTEXITCODE -ne 0) {
                throw "$name host test failed at check line $LASTEXITCODE"
            }
            Write-Ok "$name host test passed"
        }

        $powerShellExe = (Get-Process -Id $PID).Path
        $imageTest = Join-Path $ROOT "tests/host/fs_image_script_test.ps1"
        Invoke-Tool "PowerShell FPFS image tests" $powerShellExe @("-NoProfile", "-File", $imageTest)
    } finally {
        if (Test-Path $binary) { Remove-Item -LiteralPath $binary -Force }
    }
}

# --- TEST (host storage checks + headless MOSL suite) --------------------------
function Do-Test {
    Test-HostSubsystems
    Require-Tool $QEMU "qemu-system-x86_64" "QEMU"
    Assert-QemuStopped

    # Scope all outputs to this invocation, including the modified startup file.
    $scratch = Join-Path ([IO.Path]::GetTempPath()) ("jonos-test-" + [Guid]::NewGuid().ToString("N"))
    $BUILDDIR = Join-Path $scratch "build"
    $LOGDIR = Join-Path $scratch "logs"
    $diskPath = Join-Path $BUILDDIR "disk.img"
    $testRoot = Join-Path $scratch "rootfs"
    $logPath = Join-Path $LOGDIR "serial.log"
    $timeout = 420
    $testExitCode = 1
    $proc = $null
    New-Item -ItemType Directory -Path $scratch -ErrorAction Stop | Out-Null
    try {
        Copy-Item -LiteralPath (Join-Path $ROOT "rootfs") -Destination $testRoot -Recurse -ErrorAction Stop
        $initPath = Join-Path $testRoot "init/00_sys_init.mosl"
        [IO.File]::AppendAllText($initPath, "`nload(`"tests/full_test.mosl`");`n")
        Sync-FontConfig
        Do-Build -AllowFilesystemChanges -RootfsPath $testRoot
        Assert-QemuStopped
        Ensure-LogDir

        Write-Host "`n[TEST] Running headless test suite (${timeout}s timeout)..." -ForegroundColor Yellow

        $qemuArgs = @(
            "-drive", "format=raw,file=$diskPath,index=0,if=ide",
            "-display", "none",
            "-vga", "std",
            "-m", "4G",
            "-accel", "tcg,thread=multi",
            "-cpu", "max",
            "-smp", "2",
            "-no-reboot",
            "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04",
            "-debugcon", "file:$logPath",
            "-device", "qemu-xhci,id=xhci",
            "-device", "usb-mouse,bus=xhci.0",
            "-device", "usb-kbd,bus=xhci.0"
        ) + (Get-QemuAudioArgs)

        $startProcArgs = @{
            FilePath     = $QEMU
            ArgumentList = $qemuArgs
            PassThru     = $true
        }
        if ($IsWindowsHost) {
            $startProcArgs.WindowStyle = "Hidden"
        }
        $proc = Start-Process @startProcArgs

        if ($proc.WaitForExit($timeout * 1000)) {
            $exitCode = $proc.ExitCode

            $summary = if (Test-Path $logPath) {
                Select-String -Path $logPath -Pattern '===TEST:SUMMARY:([1-9][0-9]*):\1:0===' | Select-Object -Last 1
            }
            if ($exitCode -eq 1 -and $summary) {
                Write-Host "`n  TESTS PASSED" -ForegroundColor Green
                Write-Host "  $($summary.Line)" -ForegroundColor DarkGray
                $testExitCode = 0
            } else {
                Write-Host "`n  TESTS FAILED (QEMU exit code $exitCode)" -ForegroundColor Red
                if (Test-Path $logPath) {
                    Write-Host "`n  --- serial.log (last 50 lines) ---" -ForegroundColor DarkGray
                    Get-Content $logPath -Tail 50 | ForEach-Object { Write-Host "  $_" }
                }
            }
        } else {
            Write-Host "`n  TIMEOUT after ${timeout}s -- killing QEMU" -ForegroundColor Red
            $proc.Kill()
            $proc.WaitForExit(5000)
            if (Test-Path $logPath) {
                Write-Host "`n  --- serial.log (last 50 lines) ---" -ForegroundColor DarkGray
                Get-Content $logPath -Tail 50 | ForEach-Object { Write-Host "  $_" }
            }
        }
    } finally {
        if ($proc -and !$proc.HasExited) {
            $proc.Kill()
            $proc.WaitForExit()
        }
        Remove-Item -LiteralPath $scratch -Recurse -Force
    }

    exit $testExitCode
}

# --- RUN-WHPX (WHPX hardware acceleration -- requires Windows 10+ with Hyper-V enabled) ---
function Do-RunWhpx {
    param([switch]$LogToFile)

    Require-Tool $QEMU "qemu-system-x86_64" "QEMU"

    $diskPath = Join-Path $BUILDDIR "disk.img"
    if (-not (Test-Path $diskPath)) { Write-Err "No disk image - run 'build' first" }

    Assert-QemuStopped

    $qemuArgs = @(
        "-drive", "format=raw,file=$diskPath,index=0,if=ide",
        "-vga", "std",
        "-m", "4G",
        "-accel", "whpx,kernel-irqchip=off",
        "-cpu", "Haswell",
        "-smp", (Get-QemuWhpxSmp),
        "-no-reboot",
        "-no-shutdown",
        "-device", "qemu-xhci,id=xhci",
        "-device", "usb-mouse,bus=xhci.0",
        "-device", "usb-kbd,bus=xhci.0"
    ) + (Get-QemuDisplayArgs) + (Get-QemuAudioArgs)

    if ($LogToFile) {
        Ensure-LogDir
        $logPath = Join-Path $LOGDIR "serial.log"
        Remove-Item $logPath -ErrorAction SilentlyContinue
        $qemuArgs += @("-debugcon", "file:$logPath")
        Write-Host "`n[RUN-WHPX] QEMU with WHPX (serial > logs/serial.log)" -ForegroundColor Yellow
    } else {
        $qemuArgs += @("-debugcon", "stdio")
        Write-Host "`n[RUN-WHPX] QEMU with WHPX (serial > stdout)" -ForegroundColor Yellow
    }

    Write-Step "Starting QEMU (WHPX)..."
    & $QEMU @qemuArgs
}

# --- RUN-KVM (KVM hardware acceleration on Linux hosts) ---
function Do-RunKvm {
    param([switch]$LogToFile)

    Require-Tool $QEMU "qemu-system-x86_64" "QEMU"

    $diskPath = Join-Path $BUILDDIR "disk.img"
    if (-not (Test-Path $diskPath)) { Write-Err "No disk image - run 'build' first" }

    Assert-QemuStopped

    $qemuArgs = @(
        "-drive", "format=raw,file=$diskPath,index=0,if=ide",
        "-vga", "std",
        "-m", "4G",
        "-accel", "kvm",
        "-cpu", "host",
        "-smp", "2",
        "-no-reboot",
        "-no-shutdown",
        "-device", "qemu-xhci,id=xhci",
        "-device", "usb-mouse,bus=xhci.0",
        "-device", "usb-kbd,bus=xhci.0"
    ) + (Get-QemuAudioArgs)

    if ($LogToFile) {
        Ensure-LogDir
        $logPath = Join-Path $LOGDIR "serial.log"
        Remove-Item $logPath -ErrorAction SilentlyContinue
        $qemuArgs += @("-debugcon", "file:$logPath")
        Write-Host "`n[RUN-KVM] QEMU with KVM (serial > logs/serial.log)" -ForegroundColor Yellow
    } else {
        $qemuArgs += @("-debugcon", "stdio")
        Write-Host "`n[RUN-KVM] QEMU with KVM (serial > stdout)" -ForegroundColor Yellow
    }

    Write-Step "Starting QEMU (KVM)..."
    & $QEMU @qemuArgs
}

# --- image conversion targets ------------------------------------------------
function Build-VDI {
    $disk = Join-Path $BUILDDIR "disk.img"
    $vdi  = Join-Path $BUILDDIR "jon-os.vdi"
    if (!(Test-Path $disk)) { Write-Err "disk.img not found -- run 'build' first" }

    Write-Step "Converting disk.img -> VDI"
    Require-Tool $QEMU_IMG "qemu-img" "QEMU_IMG"
    Invoke-Tool "qemu-img-vdi" $QEMU_IMG @("convert", "-f", "raw", "-O", "vdi", $disk, $vdi)
    Write-Ok "VDI: $vdi"
}

function Build-VMDK {
    $disk = Join-Path $BUILDDIR "disk.img"
    $vmdk = Join-Path $BUILDDIR "jon-os.vmdk"
    if (!(Test-Path $disk)) { Write-Err "disk.img not found -- run 'build' first" }

    Write-Step "Converting disk.img -> VMDK"
    Require-Tool $QEMU_IMG "qemu-img" "QEMU_IMG"
    Invoke-Tool "qemu-img-vmdk" $QEMU_IMG @("convert", "-f", "raw", "-O", "vmdk", $disk, $vmdk)
    Write-Ok "VMDK: $vmdk"
}

function Build-ISO {
    $elf = Join-Path $BUILDDIR "kernel.elf"
    $iso = Join-Path $BUILDDIR "jon-os.iso"
    if (!(Test-Path $elf)) { Write-Err "kernel.elf not found -- run 'build' first" }

    $isoDir  = Join-Path $BUILDDIR "isodir"
    $grubDir = Join-Path (Join-Path $isoDir "boot") "grub"
    New-Item -ItemType Directory -Force $grubDir | Out-Null

    Copy-Item $elf (Join-Path (Join-Path $isoDir "boot") "kernel.elf")

    @"
set timeout=0
set default=0

menuentry "jon-os" {
    multiboot2 /boot/kernel.elf
    boot
}
"@ | Set-Content (Join-Path $grubDir "grub.cfg") -NoNewline

    if ($IsWindowsHost) {
        $wslCheck = wsl -d Ubuntu -- which grub-mkrescue 2>&1
        if ($LASTEXITCODE -ne 0) {
            Write-Err "grub-mkrescue not found in WSL Ubuntu -- run: wsl -d Ubuntu -- sudo apt install grub-pc-bin grub2-common xorriso mtools"
        }

        Write-Step "Creating GRUB bootable ISO (via WSL)"
        $wslIsoDir = (wsl -d Ubuntu -- wslpath -a ($isoDir -replace '\\', '/')).Trim()
        $wslIso    = (wsl -d Ubuntu -- wslpath -a ($iso -replace '\\', '/')).Trim()

        $prevEAP = $ErrorActionPreference
        $ErrorActionPreference = "Continue"
        wsl -d Ubuntu -- grub-mkrescue -o $wslIso $wslIsoDir 2>&1 | ForEach-Object { Write-Host "    $_" }
        $mkrescueExit = $LASTEXITCODE
        $ErrorActionPreference = $prevEAP
        if ($mkrescueExit -ne 0) {
            Write-Err "grub-mkrescue failed (exit $mkrescueExit)"
        }
    } else {
        $grubMkrescue = Resolve-Tool "grub-mkrescue" "GRUB_MKRESCUE" @()
        Require-Tool $grubMkrescue "grub-mkrescue" "GRUB_MKRESCUE"
        Write-Step "Creating GRUB bootable ISO"
        Invoke-Tool "grub-mkrescue" $grubMkrescue @("-o", $iso, $isoDir)
    }

    Remove-Item -Recurse -Force $isoDir

    Write-Ok "ISO: $iso"
}

# --- GRUB QEMU launch -----------------------------------------------------------
function Do-RunGrub {
    param([switch]$LogToFile)

    Require-Tool $QEMU "qemu-system-x86_64" "QEMU"

    $iso = Join-Path $BUILDDIR "jon-os.iso"
    if (-not (Test-Path $iso)) { Write-Err "No ISO -- run 'grub-iso' first" }

    Assert-QemuStopped

    $diskImg = Join-Path $BUILDDIR "disk.img"
    $qemuArgs = @(
        "-boot", "d",
        "-cdrom", $iso,
        "-drive", "format=raw,file=$diskImg,index=0,if=ide",
        "-vga", "std",
        "-m", "4G",
        "-accel", "tcg,thread=multi",
        "-cpu", "max",
        "-smp", "2",
        "-no-reboot",
        "-no-shutdown",
        "-device", "qemu-xhci,id=xhci",
        "-device", "usb-mouse,bus=xhci.0",
        "-device", "usb-kbd,bus=xhci.0"
    ) + (Get-QemuAudioArgs)

    if ($LogToFile) {
        Ensure-LogDir
        $logPath = Join-Path $LOGDIR "serial.log"
        Remove-Item $logPath -ErrorAction SilentlyContinue
        $qemuArgs += @("-debugcon", "file:$logPath")
        Write-Host "`n[RUN-GRUB] QEMU from GRUB ISO (serial > logs/serial.log)" -ForegroundColor Yellow
    } else {
        $qemuArgs += @("-debugcon", "stdio")
        Write-Host "`n[RUN-GRUB] QEMU from GRUB ISO (serial > stdout)" -ForegroundColor Yellow
    }

    Write-Step "Starting QEMU (GRUB ISO)..."
    & $QEMU @qemuArgs
}

# --- GRUB + WHPX launch --------------------------------------------------------
function Do-RunGrubWhpx {
    param([switch]$LogToFile)

    Require-Tool $QEMU "qemu-system-x86_64" "QEMU"

    $iso = Join-Path $BUILDDIR "jon-os.iso"
    if (-not (Test-Path $iso)) { Write-Err "No ISO -- run 'grub-iso' first" }

    Assert-QemuStopped

    $diskImg = Join-Path $BUILDDIR "disk.img"
    $qemuArgs = @(
        "-boot", "d",
        "-cdrom", $iso,
        "-drive", "format=raw,file=$diskImg,index=0,if=ide",
        "-vga", "std",
        "-m", "4G",
        "-accel", "whpx,kernel-irqchip=off",
        "-cpu", "Haswell",
        "-smp", (Get-QemuWhpxSmp),
        "-no-reboot",
        "-no-shutdown",
        "-device", "qemu-xhci,id=xhci",
        "-device", "usb-mouse,bus=xhci.0",
        "-device", "usb-kbd,bus=xhci.0"
    ) + (Get-QemuDisplayArgs) + (Get-QemuAudioArgs)

    if ($LogToFile) {
        Ensure-LogDir
        $logPath = Join-Path $LOGDIR "serial.log"
        Remove-Item $logPath -ErrorAction SilentlyContinue
        $qemuArgs += @("-debugcon", "file:$logPath")
        Write-Host "`n[RUN-GRUB-WHPX] QEMU from GRUB ISO + WHPX (serial > logs/serial.log)" -ForegroundColor Yellow
    } else {
        $qemuArgs += @("-debugcon", "stdio")
        Write-Host "`n[RUN-GRUB-WHPX] QEMU from GRUB ISO + WHPX (serial > stdout)" -ForegroundColor Yellow
    }

    Write-Step "Starting QEMU (GRUB ISO + WHPX)..."
    & $QEMU @qemuArgs
}

# --- dispatch ----------------------------------------------------------------
function Do-FreshBuild {
    param([switch]$Force)
    Assert-FpfsMatchesRootfs -Force:$Force
    Sync-FontConfig
    Do-Clean
    Do-Build -AllowFilesystemChanges
}

function Show-UsbFlashCommands {
    param([Parameter(Mandatory = $true)][string]$ImagePath)

    Write-Host "`n[FLASH]" -ForegroundColor Yellow

    $fullImg = [System.IO.Path]::GetFullPath($ImagePath)
    $flashScript = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "flash-usb.ps1"))
    $imgLen = [int64](Get-Item -LiteralPath $fullImg).Length

    if (-not $IsWindowsHost -or -not (Get-Command Get-Disk -ErrorAction SilentlyContinue)) {
        Write-Host "  USB disk scan requires Windows Get-Disk." -ForegroundColor DarkGray
        Write-Host "  Image: $fullImg" -ForegroundColor DarkGray
        return
    }

    $usbDisks = @(Get-Disk | Where-Object { $_.BusType -eq "USB" } | Sort-Object Number)
    if ($usbDisks.Count -eq 0) {
        Write-Host "  No USB drives detected. Plug in a USB drive and run (in Admin PowerShell):" -ForegroundColor Yellow
        Write-Host ""
        Write-Host "& `"$flashScript`" -DiskNumber <N> -ImagePath `"$fullImg`"" -ForegroundColor Green
        Write-Host ""
        return
    }

    foreach ($d in $usbDisks) {
        $sizeGb = [Math]::Round(([double]$d.Size / 1GB), 1)
        $serial = if ($d.SerialNumber) { $d.SerialNumber.Trim() } else { "" }
        $serialArg = if ($serial) { " -SerialNumber `"$serial`"" } else { "" }
        $serialNote = if ($serial) { "  SN=$serial" } else { "" }

        Write-Host ("  Disk {0}: {1} ({2} GB){3}" -f $d.Number, $d.FriendlyName, $sizeGb, $serialNote) -ForegroundColor Cyan
        if ([int64]$d.Size -lt $imgLen) {
            Write-Host ("  !! Skipping: drive size ({0} B) is smaller than image ({1} B)" -f $d.Size, $imgLen) -ForegroundColor Red
            continue
        }
        Write-Host ""
        Write-Host "& `"$flashScript`" -DiskNumber $($d.Number) -ImagePath `"$fullImg`"$serialArg" -ForegroundColor Green
        Write-Host ""
    }
}

function Build-T470 {
    param(
        [switch]$Force,
        [switch]$Clean,
        [switch]$ShowFlash
    )

    $t470Stage = Join-Path ([System.IO.Path]::GetTempPath()) ("jonos-t470-stage-{0}" -f [Guid]::NewGuid().ToString('N'))
    try {
        Write-Host "`n[T470] Building ThinkPad T470 image ($FontFamilyName $FontSizeName @ $($FontScaleNum)/$($FontScaleDen))..." -ForegroundColor Yellow
        Sync-FontConfig
        Assert-QemuStopped
        if ($Clean) {
            Do-Clean
        } else {
            Assert-FpfsMatchesRootfs -Force:$Force
        }
        $outputDir = $BUILDDIR
        New-Item -ItemType Directory -Path $t470Stage -ErrorAction Stop | Out-Null
        $BUILDDIR = $t470Stage
        Do-Build -AllowFilesystemChanges
        $BUILDDIR = $outputDir

        if ($FontFamilyValue -ne "2" -or $FontSizeValue -ne "2" -or $FontScaleNum -ne 1 -or $FontScaleDen -ne 1) {
            Write-Step "Restoring default 1/1 build image for CI/regressions"
            Write-FontConfig -FamilyValue "2" -SizeValue "2" -ScaleNum 1 -ScaleDen 1
        }
        Do-Build -AllowFilesystemChanges

        $t470DiskPath = Join-Path $BUILDDIR "disk-t470.img"
        Move-Item -LiteralPath (Join-Path $t470Stage "disk.img")   -Destination $t470DiskPath                             -Force
        Move-Item -LiteralPath (Join-Path $t470Stage "kernel.bin") -Destination (Join-Path $BUILDDIR "kernel-t470.bin") -Force
        Move-Item -LiteralPath (Join-Path $t470Stage "kernel.elf") -Destination (Join-Path $BUILDDIR "kernel-t470.elf") -Force
        Write-Ok "disk.img ready (QEMU default 1/1)"
        Write-Ok "disk-t470.img ready ($FontFamilyName $FontSizeName scale $($FontScaleNum)/$($FontScaleDen))"
        if ($ShowFlash) {
            Show-UsbFlashCommands -ImagePath $t470DiskPath
        }
    } finally {
        Write-FontConfig -FamilyValue "2" -SizeValue "2" -ScaleNum 1 -ScaleDen 1
        if (Test-Path -LiteralPath $t470Stage) {
            Remove-Item -LiteralPath $t470Stage -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

# Recompile every object and repack rootfs without clearing other image variants.
# A matching build hash means only host sources could have changed. Otherwise
# retain the filesystem comparison guard for files created inside the guest.
if ($Special) {
    if ($UseExisting) {
        throw "Cannot combine -Special with -UseExisting."
    }
    if ($PSBoundParameters.ContainsKey("Action") -and $Action -ne "t470") {
        throw "Use -Special by itself (e.g. .\scripts\build.ps1 -Special)."
    }
}
$diskRun = (-not $Special) -and ($Action -in @("all","run","run-log","run-whpx","run-whpx-log","run-kvm","run-kvm-log"))
if ($UseExisting -and (!$diskRun -or $Force)) {
    throw "Use -UseExisting only with a disk run action and without -Force."
}
if ($diskRun) {
    Assert-QemuStopped
    if (!$UseExisting) {
        $image = Join-Path $BUILDDIR "disk.img"
        $stamp = Join-Path $BUILDDIR "disk.built.sha256"
        if ((Test-Path $image) -and (!(Test-Path $stamp) -or
            (Get-FileHash -LiteralPath $image -Algorithm SHA256).Hash -ne [IO.File]::ReadAllText($stamp))) {
            Assert-FpfsMatchesRootfs -Force:$Force
        }
        Sync-FontConfig
        Do-Build -AllowFilesystemChanges
    }
}

if ($Special) {
    Build-T470 -Force -Clean -ShowFlash
} else {
    switch ($Action) {
        "clean"        { Do-Clean }
        "build"        { Assert-FpfsMatchesRootfs -Force:$Force; Sync-FontConfig; Do-Build -AllowFilesystemChanges }
        "update"       { Sync-FontConfig; Do-Update }
        "run"          { Do-Run }
        "run-log"      { Do-Run -LogToFile }
        "debug"        { Do-FreshBuild -Force:$Force; Do-Debug }
        "rebuild"      { Do-FreshBuild -Force:$Force }
        "t470"         { Build-T470 -Force:$Force }
        "update-disk"  { Do-UpdateDisk -Force:$Force }
        "test"         { Do-Test }
        "fs-export"    {
            if (-not $Path) { throw "Usage: .\build.ps1 fs-export <folder>" }
            Do-FsExport -DestinationPath $Path
        }
        "fs-import"    {
            if (-not $Path) { throw "Usage: .\build.ps1 fs-import <folder>" }
            Do-FsImport -SourcePath $Path
        }
        "run-whpx"     { Do-RunWhpx }
        "run-whpx-log" { Do-RunWhpx -LogToFile }
        "run-kvm"      { Do-RunKvm }
        "run-kvm-log"  { Do-RunKvm -LogToFile }
        "vdi"          { Do-FreshBuild -Force:$Force; Build-VDI }
        "vmdk"         { Do-FreshBuild -Force:$Force; Build-VMDK }
        "grub-iso"     { Do-FreshBuild -Force:$Force; Build-ISO }
        "run-grub"     { Do-FreshBuild -Force:$Force; Build-ISO; Do-RunGrub }
        "run-grub-log" { Do-FreshBuild -Force:$Force; Build-ISO; Do-RunGrub -LogToFile }
        "run-grub-whpx"     { Do-FreshBuild -Force:$Force; Build-ISO; Do-RunGrubWhpx }
        "run-grub-whpx-log" { Do-FreshBuild -Force:$Force; Build-ISO; Do-RunGrubWhpx -LogToFile }
        "all"          { Do-Run }
    }
}
