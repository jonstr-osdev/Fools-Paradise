param([switch]$Record)

$root = Split-Path $PSScriptRoot -Parent
$args = @("$PSScriptRoot\regress\run.py", "--disk", "$root\build\disk.img", "--elf", "$root\build\kernel.elf")
if ($Record) { $args += "--record" }
& python @args
exit $LASTEXITCODE
