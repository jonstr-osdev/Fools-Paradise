$ErrorActionPreference = "Stop"

$buildScript = (Resolve-Path (Join-Path $PSScriptRoot "../../scripts/build.ps1")).Path
$tokens = $null
$parseErrors = $null
$buildAst = [System.Management.Automation.Language.Parser]::ParseFile($buildScript, [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw $parseErrors[0].Message }

$functionNames = @(
    "Get-RootfsRelPath", "Get-RootfsLayout", "Get-FpfsImageTree", "Export-FpfsTree",
    "Write-FpfsDirEntry", "Set-FpfsEntryMetadata", "Mark-BitmapRange", "Get-Sha256Hex",
    "Backup-DiskImage", "Assert-FpfsMatchesRootfs", "Do-FsImport"
)
foreach ($functionAst in $buildAst.FindAll({
    param($node)
    $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and
        $functionNames -contains $node.Name
}, $true)) {
    Invoke-Expression $functionAst.Extent.Text
}

$SECTOR_SIZE = 512
$FPFS_PARTITION_LBA = 33
$FPFS_TAG_TABLE_LBA = 1
$FPFS_MAX_TAGS = 256
$FPFS_TAG_TABLE_SECS = 16
$FPFS_BITMAP_LBA = 17
$FPFS_DIRENT_SIZE = 128

function Put-U16([byte[]]$Bytes, [int]$Offset, [uint16]$Value) {
    [Array]::Copy([BitConverter]::GetBytes($Value), 0, $Bytes, $Offset, 2)
}

function Put-U32([byte[]]$Bytes, [int]$Offset, [uint32]$Value) {
    [Array]::Copy([BitConverter]::GetBytes($Value), 0, $Bytes, $Offset, 4)
}

function Put-Entry([byte[]]$Bytes, [int]$DirLba, [int]$Slot, [byte]$Flags,
                   [uint32]$Start, [uint32]$Size, [uint32]$Parent, [string]$Name) {
    $offset = (33 + $DirLba) * 512 + $Slot * 128
    $Bytes[$offset] = $Flags
    Put-U32 $Bytes ($offset + 20) $Start
    Put-U32 $Bytes ($offset + 24) $Size
    Put-U32 $Bytes ($offset + 96) $Parent
    $nameBytes = [System.Text.Encoding]::ASCII.GetBytes($Name)
    [Array]::Copy($nameBytes, 0, $Bytes, $offset + 36, $nameBytes.Length)
}

function New-FixtureDisk {
    $bytes = [byte[]]::new(4129 * 512)
    $bytes[510] = 0x55
    $bytes[511] = 0xAA
    Put-U32 $bytes 454 33
    Put-U32 $bytes 458 4096

    $super = 33 * 512
    Put-U32 $bytes ($super + 0) 0x53465046
    Put-U32 $bytes ($super + 4) 1
    Put-U32 $bytes ($super + 8) 4096
    Put-U16 $bytes ($super + 12) 512
    Put-U16 $bytes ($super + 14) 256
    Put-U32 $bytes ($super + 16) 1
    Put-U32 $bytes ($super + 20) 16
    Put-U32 $bytes ($super + 24) 17
    Put-U32 $bytes ($super + 28) 1
    Put-U32 $bytes ($super + 32) 18
    Put-U32 $bytes ($super + 36) 4
    Put-U32 $bytes ($super + 40) 22
    Put-U32 $bytes ($super + 44) 4074
    Put-U32 $bytes ($super + 48) 22
    Put-U32 $bytes ($super + 52) 1

    $bitmap = (33 + 17) * 512
    for ($bit = 0; $bit -le 27; $bit++) {
        $byteIndex = [int][Math]::Floor($bit / 8)
        $bytes[$bitmap + $byteIndex] = $bytes[$bitmap + $byteIndex] -bor (1 -shl ($bit % 8))
    }

    Put-Entry $bytes 18 0 1 22 1 18 "kernel.bin"
    Put-Entry $bytes 18 1 3 23 2048 18 "docs"
    Put-Entry $bytes 23 0 3 18 2048 23 ".."
    Put-Entry $bytes 23 1 1 27 5 23 "readme.txt"
    $tagTable = (33 + 1) * 512
    $bytes[$tagTable + 32] = 1
    [System.Text.Encoding]::ASCII.GetBytes("important").CopyTo($bytes, $tagTable + 33)
    $readme = (33 + 23) * 512 + 128
    $bytes[$readme + 1] = 1
    $bytes[$readme + 2] = 1
    Put-U32 $bytes ($readme + 28) 123
    Put-U32 $bytes ($readme + 32) 456
    [System.Text.Encoding]::ASCII.GetBytes("hello").CopyTo($bytes, 60 * 512)
    return $bytes
}

function Assert-Test($Condition, [string]$Message) {
    if (-not $Condition) { throw $Message }
}

function Assert-QemuStopped { }
function Stop-Qemu { }
function Write-Ok([string]$Message) { }
function Write-Step([string]$Message) { }
function Do-UpdateDisk {
    param([string]$SourceRoot, [switch]$AllowFilesystemChanges)
    Copy-Item -LiteralPath $SourceRoot -Destination $script:capturedTree -Recurse
}

$tempRoot = Join-Path $env:TEMP ("jonos-fs-image-test-{0}" -f [Guid]::NewGuid().ToString('N'))
$diskPath = Join-Path $tempRoot "disk.img"
$exportPath = Join-Path $tempRoot "export"
$sourcePath = Join-Path $tempRoot "incoming"
$script:capturedTree = Join-Path $tempRoot "captured"
[System.IO.Directory]::CreateDirectory($tempRoot) | Out-Null

try {
    $disk = New-FixtureDisk
    [System.IO.File]::WriteAllBytes($diskPath, $disk)
    $tree = Get-FpfsImageTree -DiskPath $diskPath
    Assert-Test ($tree.Files.ContainsKey("docs/readme.txt")) "nested file missing from parsed tree"
    Assert-Test ([System.Text.Encoding]::ASCII.GetString($tree.Files["docs/readme.txt"]) -eq "hello") "parsed file bytes differ"
    Assert-Test ($tree.Directories.Contains("docs")) "nested directory missing from parsed tree"

    Export-FpfsTree -Tree $tree -DestinationPath $exportPath
    Assert-Test (Test-Path (Join-Path $exportPath "docs/readme.txt")) "export omitted nested file"
    Assert-Test (-not (Test-Path (Join-Path $exportPath "kernel.bin"))) "export included image-managed kernel"

    $sourceDocs = Join-Path $sourcePath "docs"
    [System.IO.Directory]::CreateDirectory($sourceDocs) | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $sourceDocs "new.txt"), "imported")
    [System.IO.File]::WriteAllText((Join-Path $sourcePath "new.mosl"), "game")
    $BUILDDIR = $tempRoot
    $env:TEMP = [System.IO.Path]::GetTempPath()
    Do-FsImport -SourcePath $sourcePath
    Assert-Test (Test-Path (Join-Path $script:capturedTree "docs/readme.txt")) "import discarded an existing file"
    Assert-Test ([System.IO.File]::ReadAllText((Join-Path $script:capturedTree "docs/new.txt")) -eq "imported") "import omitted nested host file"
    Assert-Test ([System.IO.File]::ReadAllText((Join-Path $script:capturedTree "new.mosl")) -eq "game") "import omitted root host file"
    Assert-Test (-not (Test-Path (Join-Path $script:capturedTree "kernel.bin"))) "import treated the kernel as a user file"

    $ROOT = $tempRoot
    $BACKUPDIR = Join-Path $tempRoot "backups"
    $BACKUP_KEEP = 5
    $rootfsDocs = Join-Path $ROOT "rootfs/docs"
    [System.IO.Directory]::CreateDirectory($rootfsDocs) | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $rootfsDocs "readme.txt"), "hello")
    $taggedImageBlocked = $false
    try { Assert-FpfsMatchesRootfs } catch { $taggedImageBlocked = $true }
    Assert-Test $taggedImageBlocked "fresh build did not protect tag metadata"
    Assert-FpfsMatchesRootfs -AllowTags
    [System.IO.File]::WriteAllText((Join-Path $rootfsDocs "readme.txt"), "changed")
    $blocked = $false
    try { Assert-FpfsMatchesRootfs } catch { $blocked = $true }
    Assert-Test $blocked "dirty filesystem image was not blocked"
    Assert-FpfsMatchesRootfs -Force
    Assert-Test ((Get-ChildItem -Path $BACKUPDIR -Filter "disk-*.img").Count -eq 1) "-Force did not back up the replaced image"
    [System.IO.File]::WriteAllText((Join-Path $rootfsDocs "readme.txt"), "hello")

    $mbr = [byte[]]::new(512)
    [Array]::Copy($disk, 0, $mbr, 0, 512)
    [System.IO.File]::WriteAllBytes((Join-Path $BUILDDIR "mbr.bin"), $mbr)
    [System.IO.File]::WriteAllBytes((Join-Path $BUILDDIR "stage2.bin"), [byte[]]@(1, 2, 3))
    [System.IO.File]::WriteAllBytes((Join-Path $BUILDDIR "kernel.bin"), [byte[]]@(75))
    $STAGE2_START_SECTOR = 1
    $FPFS_SUPER_LBA = 0
    $FPFS_ROOT_DIR_LBA = -1
    $FPFS_ROOT_DIR_SECS = 4
    $FPFS_DATA_LBA = -1
    $FPFS_BITMAP_SECS = 1
    $DISK_SPARE_BYTES = 1MB
    $BACKUPDIR = Join-Path $tempRoot "repack-backups"
    $BACKUP_KEEP = 5
    $updateDiskAst = $buildAst.Find({
        param($node)
        $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq "Do-UpdateDisk"
    }, $true)
    Invoke-Expression $updateDiskAst.Extent.Text
    Do-UpdateDisk -SourceRoot (Join-Path $ROOT "rootfs") -AllowFilesystemChanges
    $repacked = Get-FpfsImageTree -DiskPath $diskPath
    $metadata = $repacked.EntryMetadata["docs/readme.txt"]
    Assert-Test $repacked.HasTags "update-disk discarded the tag table"
    Assert-Test ($metadata.TagCount -eq 1 -and $metadata.Tags[0] -eq 1) "update-disk discarded file tag assignments"
    Assert-Test ($metadata.Created -eq 123 -and $metadata.Modified -eq 456) "update-disk discarded file timestamps"

    $broken = New-FixtureDisk
    $bitmap = (33 + 17) * 512
    $broken[$bitmap + [int][Math]::Floor(27 / 8)] = $broken[$bitmap + [int][Math]::Floor(27 / 8)] -band (-bnot (1 -shl (27 % 8)))
    $brokenPath = Join-Path $tempRoot "broken.img"
    [System.IO.File]::WriteAllBytes($brokenPath, $broken)
    $rejected = $false
    try { Get-FpfsImageTree -DiskPath $brokenPath | Out-Null } catch { $rejected = $true }
    Assert-Test $rejected "reader accepted a file whose bitmap allocation is clear"

    $orphaned = New-FixtureDisk
    $orphaned[$bitmap + [int][Math]::Floor(28 / 8)] = $orphaned[$bitmap + [int][Math]::Floor(28 / 8)] -bor (1 -shl (28 % 8))
    $orphanPath = Join-Path $tempRoot "orphan.img"
    [System.IO.File]::WriteAllBytes($orphanPath, $orphaned)
    $orphanTree = Get-FpfsImageTree -DiskPath $orphanPath
    Assert-Test $orphanTree.HasOrphanedData "reader did not flag an allocated sector with no live entry"
    $orphanExportRejected = $false
    try { Export-FpfsTree -Tree $orphanTree -DestinationPath (Join-Path $tempRoot "orphan-export") } catch { $orphanExportRejected = $true }
    Assert-Test $orphanExportRejected "export silently omitted orphaned allocated data"

    "FPFS image export/import checks passed"
} finally {
    if (Test-Path $tempRoot) { Remove-Item -LiteralPath $tempRoot -Recurse -Force }
}
