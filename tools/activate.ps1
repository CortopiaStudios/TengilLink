# Makes TengilLink the system default OpenXR runtime (for standalone builds), saving the previous one.
# Needs admin rights. -Restore puts the saved runtime back.
# Usage (elevated): .\tools\activate.ps1 [-Restore]
param([switch]$Restore)
$ErrorActionPreference = 'Stop'
$json = Join-Path (Split-Path $PSScriptRoot) 'build\tlrt.json'
$key = 'HKLM:\SOFTWARE\Khronos\OpenXR\1'
$saved = Join-Path $env:LOCALAPPDATA 'TengilLink\previous_active_runtime.txt'

if ($Restore) {
    if (-not (Test-Path $saved)) { throw "nothing saved in $saved" }
    $previous = (Get-Content -Raw $saved).Trim()
    Set-ItemProperty -Path $key -Name ActiveRuntime -Value $previous
    Remove-Item $saved
    Write-Host "ActiveRuntime restored to $previous"
    return
}
$current = (Get-ItemProperty -Path $key -Name ActiveRuntime -ErrorAction SilentlyContinue).ActiveRuntime
if ($current -and $current -ne $json -and -not (Test-Path $saved)) {
    New-Item -ItemType Directory -Force (Split-Path $saved) | Out-Null
    Set-Content -Path $saved -Value $current -Encoding utf8
}
Set-ItemProperty -Path $key -Name ActiveRuntime -Value $json
Write-Host "ActiveRuntime set to $json (previous: $current)"
