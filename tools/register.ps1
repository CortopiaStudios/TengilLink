# Lists TengilLink under HKLM\SOFTWARE\Khronos\OpenXR\1\AvailableRuntimes, so it appears in Unity's
# "Play Mode OpenXR Runtime" dropdown (Project Settings > XR Plug-in Management > OpenXR). Needs admin rights.
# The system default runtime (ActiveRuntime) is not touched.
# Usage (elevated): .\tools\register.ps1 [-Remove]
param([switch]$Remove)
$ErrorActionPreference = 'Stop'
$json = Join-Path (Split-Path $PSScriptRoot) 'build\tlrt.json'
$key = 'HKLM:\SOFTWARE\Khronos\OpenXR\1\AvailableRuntimes'

if ($Remove) {
    Remove-ItemProperty -Path $key -Name $json -ErrorAction SilentlyContinue
    Write-Host "Removed $json from AvailableRuntimes"
    return
}
if (-not (Test-Path $key)) { New-Item -Path $key -Force | Out-Null }
New-ItemProperty -Path $key -Name $json -PropertyType DWord -Value 0 -Force | Out-Null
Write-Host "Registered $json in AvailableRuntimes"
