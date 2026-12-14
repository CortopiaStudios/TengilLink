# Copies the TengilLink logs (runtime.log, server.log, config.txt) to build\logs and prints their ends.
# Needed because a packaged app (such as the Claude desktop app) sees a private copy of %LOCALAPPDATA%;
# run from a normal terminal this reads the real folder that Unity and tlserver write to.
# Usage: .\tools\logs.ps1 [-Lines 60]
param([int]$Lines = 60)
$src = Join-Path $env:LOCALAPPDATA 'TengilLink'
$dst = Join-Path (Split-Path $PSScriptRoot) 'build\logs'
New-Item -ItemType Directory -Force $dst | Out-Null
foreach ($f in 'runtime.log', 'server.log', 'config.txt') {
    $p = Join-Path $src $f
    if (Test-Path $p) { Copy-Item $p $dst -Force; Write-Host "--- $f"; Get-Content $p -Tail $Lines }
}
Write-Host "copied to $dst"
