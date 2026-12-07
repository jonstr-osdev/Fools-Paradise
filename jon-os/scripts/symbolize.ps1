<#
.SYNOPSIS
    Symbolize hex addresses against kernel.elf using llvm-symbolizer.
.DESCRIPTION
    Usage:
        .\symbolize.ps1 0xFFFF800000100ABC
        .\symbolize.ps1 0xFFFF800000100ABC 0xFFFF800000200DEF
#>

param(
    [Parameter(Position = 0, ValueFromRemainingArguments = $true)]
    [string[]]$Addresses
)

$IsWindowsHost = ($env:OS -eq "Windows_NT") -or ([System.Environment]::OSVersion.Platform -eq [System.PlatformID]::Win32NT)

function Resolve-Symbolizer {
    if ($env:LLVM_SYMBOLIZER) {
        if (Test-Path $env:LLVM_SYMBOLIZER) { return (Resolve-Path $env:LLVM_SYMBOLIZER).Path }
        $cmdEnv = Get-Command $env:LLVM_SYMBOLIZER -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($cmdEnv) { return $cmdEnv.Source }
        Write-Error "LLVM_SYMBOLIZER is set to '$($env:LLVM_SYMBOLIZER)', which was not found"
        exit 1
    }

    $cmd = Get-Command "llvm-symbolizer" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cmd) { return $cmd.Source }

    if ($IsWindowsHost) {
        $candidates = @()
        foreach ($baseDir in @($env:ProgramFiles, [Environment]::GetEnvironmentVariable("ProgramFiles(x86)"))) {
            if ($baseDir) { $candidates += (Join-Path (Join-Path $baseDir "LLVM\bin") "llvm-symbolizer.exe") }
        }
        if ($env:LOCALAPPDATA) {
            $candidates += (Join-Path (Join-Path $env:LOCALAPPDATA "Programs\LLVM\bin") "llvm-symbolizer.exe")
        }
        foreach ($c in $candidates) {
            if (Test-Path $c) { return $c }
        }
    }

    return $null
}

$LLVM_SYMBOLIZER = Resolve-Symbolizer
$ROOT = Split-Path $PSScriptRoot -Parent
$ELF  = Join-Path (Join-Path $ROOT "build") "kernel.elf"

if (-not (Test-Path $ELF)) {
    Write-Error "kernel.elf not found at $ELF -- build first"
    exit 1
}

if (-not $LLVM_SYMBOLIZER) {
    Write-Error "llvm-symbolizer not found -- install LLVM, add it to PATH, or set `$env:LLVM_SYMBOLIZER"
    exit 1
}

if (-not $Addresses) {
    Write-Host "Usage: .\symbolize.ps1 <addr> [addr...]"
    Write-Host "  e.g. .\symbolize.ps1 0xFFFF800000100ABC"
    exit 0
}

foreach ($item in $Addresses) {
    if ($item -match '(0x[0-9a-fA-F]+)') {
        $addr = $Matches[1]
        $result = & $LLVM_SYMBOLIZER --obj="$ELF" --output-style=GNU $addr 2>&1
        Write-Host "${addr}:"
        $result | ForEach-Object { Write-Host "  $_" }
    }
}
