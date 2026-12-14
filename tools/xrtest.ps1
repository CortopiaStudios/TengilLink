# Runs build\xrtest.exe against TengilLink, with the OpenXR loader from the Tengil project's Unity package.
# Usage: .\tools\xrtest.ps1 [-Cycles 20] [-Seconds 2] [-Api11] [-NoAdb] [-Package]
# -Package tests the release in Unity\Bin~ (tools\package.ps1) instead of the dev build.
# -NoAdb keeps the server it starts away from the headset (no wake-on-Play), for tests while someone uses it.
param([int]$Cycles = 20, [double]$Seconds = 2, [switch]$Api11, [switch]$NoAdb, [switch]$Package)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$loader = Get-ChildItem 'C:\Users\Johannes\Documents\Unity\Tengil\UnityTengil\Library\PackageCache\com.unity.xr.openxr@*\RuntimeLoaders\windows\x64\openxr_loader.dll' | Select-Object -First 1
if (-not $loader) { throw 'openxr_loader.dll not found in the Tengil package cache' }
$env:XR_RUNTIME_JSON = Join-Path $root $(if ($Package) { 'Unity\Bin~\tlrt.json' } else { 'build\tlrt.json' })
if ($NoAdb) { $env:TL_NO_ADB = '1' }
& (Join-Path $root 'build\xrtest.exe') --loader $loader.FullName --cycles $Cycles --seconds $Seconds $(if ($Api11) { '--api11' })
exit $LASTEXITCODE
