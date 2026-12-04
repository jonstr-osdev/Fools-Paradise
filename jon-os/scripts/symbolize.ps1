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

$LLVM_SYMBOLIZER = "C:\Program Files\LLVM\bin\llvm-symbolizer.exe"
$ROOT = Split-Path $PSScriptRoot -Parent
$ELF  = "$ROOT\build\kernel.elf"

if (-not (Test-Path $ELF)) {
    Write-Error "kernel.elf not found at $ELF -- build first"
    exit 1
}

if (-not (Test-Path $LLVM_SYMBOLIZER)) {
    Write-Error "llvm-symbolizer not found at $LLVM_SYMBOLIZER"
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
