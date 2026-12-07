param([switch]$Record)

$root = Split-Path $PSScriptRoot -Parent
$runPy = Join-Path (Join-Path $PSScriptRoot "regress") "run.py"
$disk  = Join-Path (Join-Path $root "build") "disk.img"
$elf   = Join-Path (Join-Path $root "build") "kernel.elf"
$pyArgs = @($runPy, "--disk", $disk, "--elf", $elf)
if ($Record) { $pyArgs += "--record" }

$pyCmd = Get-Command "python" -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $pyCmd) { $pyCmd = Get-Command "python3" -ErrorAction SilentlyContinue | Select-Object -First 1 }
if (-not $pyCmd) { Write-Error "Python not found -- install Python 3 and add it to PATH"; exit 1 }

& $pyCmd.Source @pyArgs
exit $LASTEXITCODE
