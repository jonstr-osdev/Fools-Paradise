<#
.SYNOPSIS
    Read /logs/klog.log (or another FPFS file) safely off a JonOS USB disk on Windows.
.DESCRIPTION
    Opens \\.\PhysicalDrive<N> read-only (requires Administrator PowerShell),
    verifies BusType == "USB" and optional -SerialNumber, locates /logs/klog.log
    in the FPFS partition starting at LBA 33, writes extracted text to -OutPath,
    and prints the tail to the console.
.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\jon-os\scripts\read-usb-log.ps1 -DiskNumber 5 -SerialNumber "04010f5bbdee889d830f"
#>
param(
    [Parameter(Mandatory = $true)]
    [int]$DiskNumber,

    [string]$SerialNumber = "",

    [string]$LogPath = "/logs/klog.log",

    [string]$OutPath = "",

    [int]$TailLines = 120
)

$ErrorActionPreference = "Stop"

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$RootDir = Split-Path -Parent $ScriptDir
if (-not $OutPath) {
    $OutPath = Join-Path $RootDir "logs\hw_klog.log"
}

$disk = Get-Disk -Number $DiskNumber -ErrorAction Stop
if ($disk.BusType -ne "USB") {
    throw "Refusing Disk $DiskNumber because BusType is '$($disk.BusType)', expected 'USB'."
}
if ($SerialNumber -and ($disk.SerialNumber -ne $SerialNumber)) {
    throw "Disk $DiskNumber SerialNumber mismatch: got '$($disk.SerialNumber)', expected '$SerialNumber'."
}

$SECTOR_SIZE = 512
$FPFS_PART_LBA = 33
$FPFS_MAGIC = [uint32]0x53465046
$DIRENT_SIZE = 128

function Read-DiskSectors {
    param(
        [System.IO.FileStream]$Stream,
        [uint64]$StartLba,
        [int]$Count
    )
    $offset = [int64]$StartLba * $SECTOR_SIZE
    $len = $Count * $SECTOR_SIZE
    $buf = New-Object byte[] $len
    $null = $Stream.Seek($offset, [System.IO.SeekOrigin]::Begin)
    $read = 0
    while ($read -lt $len) {
        $n = $Stream.Read($buf, $read, $len - $read)
        if ($n -le 0) { break }
        $read += $n
    }
    return ,$buf
}

$rawPath = "\\.\PhysicalDrive$DiskNumber"
try {
    $fs = [System.IO.File]::Open(
        $rawPath,
        [System.IO.FileMode]::Open,
        [System.IO.FileAccess]::Read,
        [System.IO.FileShare]::ReadWrite
    )
} catch [System.UnauthorizedAccessException] {
    throw "Access denied opening $rawPath. Run this script from an Administrator PowerShell window."
}

try {
    $mbr = Read-DiskSectors -Stream $fs -StartLba 0 -Count 1
    $sig = [BitConverter]::ToUInt16($mbr, 510)
    if ($sig -ne 0xAA55) {
        throw "Disk $DiskNumber MBR signature invalid (0x$($sig.ToString('X4')))."
    }
    $partLba = [BitConverter]::ToUInt32($mbr, 446 + 8)
    if ($partLba -eq 0) { $partLba = $FPFS_PART_LBA }

    $sb = Read-DiskSectors -Stream $fs -StartLba $partLba -Count 1
    $magic = [BitConverter]::ToUInt32($sb, 0)
    if ($magic -ne $FPFS_MAGIC) {
        throw "FPFS superblock magic invalid at LBA $partLba (got 0x$($magic.ToString('X8')))."
    }

    $curLba = [BitConverter]::ToUInt32($sb, 32)
    $curSecs = [BitConverter]::ToUInt32($sb, 36)
    $labelBytes = New-Object byte[] 32
    [Array]::Copy($sb, 56, $labelBytes, 0, 32)
    $volLabel = ([System.Text.Encoding]::ASCII.GetString($labelBytes)).TrimEnd([char]0)

    $parts = $LogPath.Trim('/') -split '/' | Where-Object { $_ -ne "" }
    if ($parts.Count -eq 0) {
        throw "Invalid LogPath '$LogPath'."
    }

    $targetEntry = $null
    for ($pi = 0; $pi -lt $parts.Count; $pi++) {
        $seg = $parts[$pi]
        $isLast = ($pi -eq ($parts.Count - 1))
        $dirBytes = Read-DiskSectors -Stream $fs -StartLba ($partLba + $curLba) -Count $curSecs
        $totalSlots = [int]($dirBytes.Length / $DIRENT_SIZE)
        $found = $null

        for ($slot = 0; $slot -lt $totalSlots; $slot++) {
            $base = $slot * $DIRENT_SIZE
            $flags = $dirBytes[$base]
            if (($flags -band 0x01) -eq 0 -or ($flags -band 0x80) -ne 0) { continue }
            $nameSlice = New-Object byte[] 60
            [Array]::Copy($dirBytes, $base + 36, $nameSlice, 0, 60)
            $nulIdx = [Array]::IndexOf($nameSlice, [byte]0)
            $nameLen = if ($nulIdx -ge 0) { $nulIdx } else { 60 }
            $name = [System.Text.Encoding]::ASCII.GetString($nameSlice, 0, $nameLen)
            if ($name -ceq $seg) {
                $startLba = [BitConverter]::ToUInt32($dirBytes, $base + 20)
                $size = [BitConverter]::ToUInt32($dirBytes, $base + 24)
                $isDir = ($flags -band 0x02) -ne 0
                $found = @{ Flags = $flags; IsDir = $isDir; StartLba = $startLba; Size = $size; Name = $name }
                break
            }
        }

        if (-not $found) {
            throw "FPFS path '$LogPath' not found (missing segment '$seg')."
        }

        if ($isLast) {
            if ($found.IsDir) {
                throw "FPFS path '$LogPath' is a directory."
            }
            $targetEntry = $found
        } else {
            if (-not $found.IsDir) {
                throw "FPFS path component '$seg' in '$LogPath' is not a directory."
            }
            $curLba = $found.StartLba
            $curSecs = [Math]::Max(1, [int][Math]::Ceiling($found.Size / $SECTOR_SIZE))
        }
    }

    $fileSecs = [int][Math]::Ceiling($targetEntry.Size / $SECTOR_SIZE)
    $rawData = Read-DiskSectors -Stream $fs -StartLba ($partLba + $targetEntry.StartLba) -Count $fileSecs
    $fileLen = [Math]::Min([int]$targetEntry.Size, $rawData.Length)

    $sbOut = New-Object System.Text.StringBuilder
    for ($i = 0; $i -lt $fileLen; $i++) {
        $b = $rawData[$i]
        if ($b -eq 0) { continue }
        if ($b -eq 10 -or $b -eq 13 -or $b -eq 9 -or ($b -ge 32 -and $b -lt 127)) {
            $null = $sbOut.Append([char]$b)
        }
    }

    $logText = $sbOut.ToString()
    $outDir = Split-Path -Parent $OutPath
    if (-not (Test-Path $outDir)) {
        New-Item -ItemType Directory -Path $outDir -Force | Out-Null
    }
    [System.IO.File]::WriteAllText($OutPath, $logText, [System.Text.Encoding]::ASCII)

    Write-Host "[OK] Disk $DiskNumber ($volLabel): $LogPath size=$($targetEntry.Size)B, extracted $($logText.Length) chars -> $OutPath" -ForegroundColor Green
    if ($logText.Length -eq 0) {
        Write-Host "[INFO] $LogPath is currently empty (all zero bytes)." -ForegroundColor Yellow
    } else {
        $lines = $logText -split "`r?`n"
        $startIdx = [Math]::Max(0, $lines.Count - $TailLines)
        Write-Host "`n--- $LogPath (last $($lines.Count - $startIdx) lines) ---" -ForegroundColor Cyan
        for ($li = $startIdx; $li -lt $lines.Count; $li++) {
            Write-Host $lines[$li]
        }
    }
} finally {
    $fs.Dispose()
}
