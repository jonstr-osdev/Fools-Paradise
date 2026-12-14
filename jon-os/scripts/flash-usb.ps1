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

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$RootDir = Split-Path -Parent $ScriptDir
if (-not $ImagePath) {
    $ImagePath = Join-Path $RootDir "build\disk.img"
}

$ImagePath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($ImagePath)
if (-not (Test-Path -LiteralPath $ImagePath -PathType Leaf)) {
    throw "Image not found: $ImagePath"
}

$imgLen = [int64](Get-Item -LiteralPath $ImagePath).Length
if ($imgLen -le 0) {
    throw "Image is empty: $ImagePath"
}

$d = Get-Disk -Number $DiskNumber
if ($d.BusType -ne "USB") {
    throw "Safety stop: Disk $DiskNumber is '$($d.FriendlyName)' (BusType=$($d.BusType)), not USB."
}
$expectedSerial = $SerialNumber.Trim()
$actualSerial = if ($d.SerialNumber) { $d.SerialNumber.Trim() } else { "" }
if ($SerialNumber -and ($actualSerial -ne $expectedSerial)) {
    throw "Safety stop: Disk $DiskNumber serial '$actualSerial' does not match expected '$SerialNumber'."
}
if ([int64]$d.Size -lt $imgLen) {
    throw "Safety stop: Disk $DiskNumber size ($($d.Size) B) is smaller than image ($imgLen B)."
}

$sector = if ($d.LogicalSectorSize -and [int]$d.LogicalSectorSize -ge 512) { [int]$d.LogicalSectorSize } else { 512 }

$d | Format-List Number, FriendlyName, BusType, Size, SerialNumber
Write-Host "Image: $ImagePath ($imgLen bytes, sector=$sector)" -ForegroundColor Cyan

$confirm = Read-Host "Type FLASH to erase and overwrite Disk $DiskNumber"
if ($confirm -cne "FLASH") {
    throw "Aborted by user."
}

$qemuProcs = @(Get-Process -Name qemu-system-x86_64 -ErrorAction SilentlyContinue)
if ($qemuProcs.Count -gt 0) {
    $qemuProcs | Stop-Process -Force -ErrorAction SilentlyContinue
    $qemuProcs | Wait-Process -Timeout 5 -ErrorAction SilentlyContinue
}

if ($d.PartitionStyle -ne "RAW") {
    Clear-Disk -Number $DiskNumber -RemoveData -RemoveOEM -Confirm:$false
}

function Read-Exact {
    param([System.IO.Stream]$Stream, [byte[]]$Buffer, [int]$Count)
    $off = 0
    while ($off -lt $Count) {
        $n = $Stream.Read($Buffer, $off, $Count - $off)
        if ($n -le 0) { break }
        $off += $n
    }
    return $off
}

$src = $null
$dst = $null
$shaSrc = $null
[int64]$total = 0
try {
    $src = [System.IO.File]::OpenRead($ImagePath)
    $dst = [System.IO.File]::Open("\\.\PhysicalDrive$DiskNumber", [System.IO.FileMode]::Open, [System.IO.FileAccess]::Write, [System.IO.FileShare]::ReadWrite)
    $shaSrc = [System.Security.Cryptography.SHA256]::Create()
    $buf = New-Object byte[] (1024 * 1024)
    while (($n = Read-Exact -Stream $src -Buffer $buf -Count $buf.Length) -gt 0) {
        $shaSrc.TransformBlock($buf, 0, $n, $null, 0) | Out-Null
        $pad = [int]([Math]::Ceiling($n / $sector) * $sector)
        if ($pad -gt $n) { [Array]::Clear($buf, $n, $pad - $n) }
        $dst.Write($buf, 0, $pad)
        $total += $n
    }
    $shaSrc.TransformFinalBlock([byte[]]@(), 0, 0) | Out-Null
    $imgHash = ([BitConverter]::ToString($shaSrc.Hash)).Replace("-", "")
    $dst.Flush($true)
    Write-Host "Wrote $total bytes to \\.\PhysicalDrive$DiskNumber" -ForegroundColor Green
} finally {
    if ($shaSrc) { $shaSrc.Dispose() }
    if ($dst)    { $dst.Dispose() }
    if ($src)    { $src.Dispose() }
}

# Verify SHA-256 read-back against the exact written length (sector-aligned reads)
$sha = $null
$fs = $null
try {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    $fs = [System.IO.File]::Open("\\.\PhysicalDrive$DiskNumber", [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
    $buf = New-Object byte[] (1024 * 1024)
    [int64]$rem = $total
    while ($rem -gt 0) {
        $want = [int][Math]::Min([int64]$buf.Length, $rem)
        $req  = [int]([Math]::Ceiling($want / $sector) * $sector)
        $got  = Read-Exact -Stream $fs -Buffer $buf -Count $req
        if ($got -lt $want) { throw "Unexpected EOF while verifying \\.\PhysicalDrive$DiskNumber (wanted $want, got $got)" }
        $sha.TransformBlock($buf, 0, $want, $null, 0) | Out-Null
        $rem -= $want
    }
    $sha.TransformFinalBlock([byte[]]@(), 0, 0) | Out-Null
    $usbHash = ([BitConverter]::ToString($sha.Hash)).Replace("-", "")
} finally {
    if ($fs)  { $fs.Dispose() }
    if ($sha) { $sha.Dispose() }
}

Write-Host "Image SHA-256: $imgHash"
Write-Host "USB   SHA-256: $usbHash"
if ($imgHash -ne $usbHash) {
    throw "VERIFY FAILED: USB bytes do not match image!"
}
Write-Host "VERIFY OK: USB matches image byte-for-byte." -ForegroundColor Green
