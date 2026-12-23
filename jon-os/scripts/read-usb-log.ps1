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

    [int]$TailLines = 120,

    [switch]$AllLogs
)

$ErrorActionPreference = "Stop"

if ($TailLines -lt 0) {
    throw "TailLines must be >= 0 (got $TailLines)."
}

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$RootDir = Split-Path -Parent $ScriptDir
if (-not $OutPath) {
    $OutPath = Join-Path $RootDir "logs\hw_klog.log"
}
$OutPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutPath)

$disk = Get-Disk -Number $DiskNumber -ErrorAction Stop
if ($disk.BusType -ne "USB") {
    throw "Refusing Disk $DiskNumber because BusType is '$($disk.BusType)', expected 'USB'."
}
$actualSerial = if ($disk.SerialNumber) { $disk.SerialNumber.Trim() } else { "" }
if ($SerialNumber -and ($actualSerial -ne $SerialNumber.Trim())) {
    throw "Disk $DiskNumber SerialNumber mismatch: got '$actualSerial', expected '$SerialNumber'."
}

$SECTOR_SIZE = 512
$FPFS_PART_LBA = [uint64]33
$FPFS_MAGIC = [uint32]0x53465046
$DIRENT_SIZE = 128
$MAX_READ_SECTORS = 131072  # 64 MiB safety cap

function Read-DiskSectors {
    param(
        [System.IO.FileStream]$Stream,
        [uint64]$StartLba,
        [int]$Count
    )
    if ($Count -lt 0 -or $Count -gt $MAX_READ_SECTORS) {
        throw "Refusing invalid sector count $Count at LBA $StartLba."
    }
    if ($Count -eq 0) {
        return ,(New-Object byte[] 0)
    }
    $offset = [int64]$StartLba * $SECTOR_SIZE
    $len = $Count * $SECTOR_SIZE
    $buf = New-Object byte[] $len
    $null = $Stream.Seek($offset, [System.IO.SeekOrigin]::Begin)
    $read = 0
    while ($read -lt $len) {
        $n = $Stream.Read($buf, $read, $len - $read)
        if ($n -le 0) {
            throw "Unexpected EOF reading $Count sectors at LBA $StartLba (got $read / $len bytes)."
        }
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
    $partLba = [uint64][BitConverter]::ToUInt32($mbr, 446 + 8)
    if ($partLba -eq 0) { $partLba = $FPFS_PART_LBA }

    $sb = Read-DiskSectors -Stream $fs -StartLba $partLba -Count 1
    $magic = [BitConverter]::ToUInt32($sb, 0)
    if ($magic -ne $FPFS_MAGIC) {
        throw "FPFS superblock magic invalid at LBA $partLba (got 0x$($magic.ToString('X8')))."
    }
    $sbVer = [BitConverter]::ToUInt32($sb, 4)
    $sbSecSz = [BitConverter]::ToUInt16($sb, 12)
    if ($sbVer -ne 1 -or $sbSecSz -ne $SECTOR_SIZE) {
        throw "Unsupported FPFS superblock (version=$sbVer, sector_size=$sbSecSz)."
    }

    $curLba = [uint64][BitConverter]::ToUInt32($sb, 32)
    $curSecs = [uint32][BitConverter]::ToUInt32($sb, 36)
    if ($curSecs -eq 0 -or $curSecs -gt $MAX_READ_SECTORS) {
        throw "Corrupt FPFS root_dir_secs ($curSecs)."
    }

    $labelBytes = New-Object byte[] 32
    [Array]::Copy($sb, 56, $labelBytes, 0, 32)
    $labelNul = [Array]::IndexOf($labelBytes, [byte]0)
    $labelLen = if ($labelNul -ge 0) { $labelNul } else { 32 }
    $volLabel = [System.Text.Encoding]::ASCII.GetString($labelBytes, 0, $labelLen)

    $targets = if ($AllLogs) {
        @(
            @{ Path = "/logs/klog.log";        Out = (Join-Path $RootDir "logs\hw_klog.log");        Required = $true  },
            @{ Path = "/logs/sea_perf_0.txt";  Out = (Join-Path $RootDir "logs\hw_sea_perf_0.txt");  Required = $false },
            @{ Path = "/logs/pp_playtest.txt"; Out = (Join-Path $RootDir "logs\hw_pp_playtest.txt"); Required = $false }
        )
    } else {
        @(
            @{ Path = $LogPath; Out = $OutPath; Required = $true }
        )
    }

    $rootLba = $curLba
    $rootSecs = $curSecs

    foreach ($t in $targets) {
        $tPath = $t.Path
        $tOut  = $t.Out
        $curLba = $rootLba
        $curSecs = $rootSecs
        $parts = @($tPath.Replace('\', '/').Trim('/') -split '/' | Where-Object { $_ -ne "" })
        if ($parts.Count -eq 0) {
            throw "Invalid LogPath '$tPath'."
        }

        $targetEntry = $null
        $missing = $false
        for ($pi = 0; $pi -lt $parts.Count; $pi++) {
            $seg = $parts[$pi]
            $isLast = ($pi -eq ($parts.Count - 1))
            $dirBytes = Read-DiskSectors -Stream $fs -StartLba ($partLba + $curLba) -Count ([int]$curSecs)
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
                    $startLba = [uint64][BitConverter]::ToUInt32($dirBytes, $base + 20)
                    $size = [uint32][BitConverter]::ToUInt32($dirBytes, $base + 24)
                    $isDir = ($flags -band 0x02) -ne 0
                    $found = @{ Flags = $flags; IsDir = $isDir; StartLba = $startLba; Size = $size; Name = $name }
                    break
                }
            }

            if (-not $found) {
                if ($t.Required) {
                    throw "FPFS path '$tPath' not found (missing segment '$seg')."
                }
                Write-Host "[SKIP] Disk $DiskNumber ($volLabel): optional $tPath not present yet." -ForegroundColor Yellow
                $missing = $true
                break
            }

            if ($isLast) {
                if ($found.IsDir) {
                    throw "FPFS path '$tPath' is a directory."
                }
                $targetEntry = $found
            } else {
                if (-not $found.IsDir) {
                    throw "FPFS path component '$seg' in '$tPath' is not a directory."
                }
                if ($found.Size -eq 0 -or ($found.Size % $SECTOR_SIZE) -ne 0) {
                    throw "Corrupt FPFS directory '$seg' (size=$($found.Size))."
                }
                $curLba = $found.StartLba
                $curSecs = [uint32]($found.Size / $SECTOR_SIZE)
            }
        }
        if ($missing) { continue }

        $fileSecs = if ($targetEntry.Size -eq 0) { 0 } else { [int][Math]::Ceiling($targetEntry.Size / $SECTOR_SIZE) }
        $rawData = Read-DiskSectors -Stream $fs -StartLba ($partLba + $targetEntry.StartLba) -Count $fileSecs
        $fileLen = [Math]::Min([int64]$targetEntry.Size, [int64]$rawData.Length)

        $sbOut = New-Object System.Text.StringBuilder
        for ($i = 0; $i -lt $fileLen; $i++) {
            $b = $rawData[$i]
            if ($b -eq 0) { continue }
            if ($b -eq 10 -or $b -eq 13 -or $b -eq 9 -or ($b -ge 32 -and $b -lt 127)) {
                $null = $sbOut.Append([char]$b)
            }
        }

        $logText = $sbOut.ToString()
        $outDir = Split-Path -Parent $tOut
        if ($outDir -and -not (Test-Path -LiteralPath $outDir)) {
            [void][System.IO.Directory]::CreateDirectory($outDir)
        }
        [System.IO.File]::WriteAllText($tOut, $logText, [System.Text.Encoding]::ASCII)

        Write-Host "[OK] Disk $DiskNumber ($volLabel): $tPath size=$($targetEntry.Size)B, extracted $($logText.Length) chars -> $tOut" -ForegroundColor Green
        if ($logText.Length -eq 0) {
            Write-Host "[INFO] $tPath is currently empty (all zero bytes)." -ForegroundColor Yellow
        } elseif ($TailLines -gt 0) {
            $lines = @($logText -split "`r?`n")
            $startIdx = [Math]::Max(0, $lines.Count - $TailLines)
            Write-Host "`n--- $tPath (last $($lines.Count - $startIdx) lines) ---" -ForegroundColor Cyan
            for ($li = $startIdx; $li -lt $lines.Count; $li++) {
                Write-Host $lines[$li]
            }
        }
    }
} finally {
    $fs.Dispose()
}
