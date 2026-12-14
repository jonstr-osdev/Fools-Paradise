<#
.SYNOPSIS
Safely flash jon-os/build/disk.img to a removable USB drive and verify the SHA-256 read-back.

.EXAMPLE
.\jon-os\scripts\flash-usb.ps1 -DiskNumber 5
.\jon-os\scripts\flash-usb.ps1 -DiskNumber 5 -SerialNumber "04010f5bbdee889d830f"
#>
param(
    [Parameter(Mandatory = $true)]
    [int]$DiskNumber,

    [string]$ImagePath = "",

    [string]$SerialNumber = ""
)

$ErrorActionPreference = "Stop"

if (-not $ImagePath) {
    $ImagePath = Join-Path (Split-Path $PSScriptRoot -Parent) "build\disk.img"
}

if (-not (Test-Path $ImagePath)) {
    throw "Image not found: $ImagePath"
}

$d = Get-Disk -Number $DiskNumber
if ($d.BusType -ne "USB") {
    throw "Safety stop: Disk $DiskNumber is '$($d.FriendlyName)' (BusType=$($d.BusType)), not USB."
}
if ($SerialNumber -and $d.SerialNumber -ne $SerialNumber) {
    throw "Safety stop: Disk $DiskNumber serial '$($d.SerialNumber)' does not match expected '$SerialNumber'."
}

$d | Format-List Number, FriendlyName, BusType, Size, SerialNumber

Stop-Process -Name qemu-system-x86_64 -ErrorAction SilentlyContinue
Clear-Disk -Number $DiskNumber -RemoveData -RemoveOEM -Confirm:$true

$src = [System.IO.File]::OpenRead($ImagePath)
$dst = [System.IO.File]::Open("\\.\PhysicalDrive$DiskNumber", [System.IO.FileMode]::Open, [System.IO.FileAccess]::Write, [System.IO.FileShare]::ReadWrite)
$shaSrc = [System.Security.Cryptography.SHA256]::Create()
try {
    $buf = New-Object byte[] (1024 * 1024)
    $total = 0
    while (($n = $src.Read($buf, 0, $buf.Length)) -gt 0) {
        $shaSrc.TransformBlock($buf, 0, $n, $null, 0) | Out-Null
        $pad = ($n + 511) -band (-bnot 511)
        if ($pad -gt $n) { [Array]::Clear($buf, $n, $pad - $n) }
        $dst.Write($buf, 0, $pad)
        $total += $n
    }
    $shaSrc.TransformFinalBlock([byte[]]@(), 0, 0) | Out-Null
    $imgHash = ([BitConverter]::ToString($shaSrc.Hash)).Replace("-", "")
    $dst.Flush()
    Write-Host "Wrote $total bytes to \\.\PhysicalDrive$DiskNumber" -ForegroundColor Green
} finally {
    $shaSrc.Dispose()
    if ($dst) { $dst.Dispose() }
    $src.Dispose()
}

# Verify SHA-256 read-back against the written image length
$imgLen  = (Get-Item $ImagePath).Length
$sha     = [System.Security.Cryptography.SHA256]::Create()
$fs      = [System.IO.File]::Open("\\.\PhysicalDrive$DiskNumber", [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
try {
    $buf = New-Object byte[] (1024 * 1024)
    $rem = $imgLen
    while ($rem -gt 0) {
        $got = $fs.Read($buf, 0, [int][Math]::Min($buf.Length, $rem))
        if ($got -le 0) { throw "Unexpected EOF while verifying \\.\PhysicalDrive$DiskNumber" }
        $sha.TransformBlock($buf, 0, $got, $null, 0) | Out-Null
        $rem -= $got
    }
    $sha.TransformFinalBlock([byte[]]@(), 0, 0) | Out-Null
    $usbHash = ([BitConverter]::ToString($sha.Hash)).Replace("-", "")
} finally {
    $fs.Dispose()
    $sha.Dispose()
}

if ($imgHash -ne $usbHash) {
    throw "Verification FAILED! disk.img=$imgHash usb=$usbHash"
}
Write-Host "Verified SHA-256 match: $usbHash" -ForegroundColor Green
