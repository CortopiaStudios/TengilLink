# Starts the Unity editor with TengilLink as its play-mode OpenXR runtime. No admin rights needed.
# Unity's OpenXR runtime selector reads these two variables: OTHER_XR_RUNTIME_JSON fills its "Other" entry,
# XR_SELECTED_RUNTIME_JSON selects it. When Play is pressed, Unity sets XR_RUNTIME_JSON from the selection.
# So in the Play Mode OpenXR Runtime dropdown TengilLink shows as "Other" (named "TengilLink" only after register.ps1).
# If the project is already open in another editor, that editor keeps its old environment: close it first.
# Unity only hooks Play to the selector after its OpenXR settings page has been drawn once in the editor session
# (the class has no InitializeOnLoad). Until then XR_RUNTIME_JSON is left as it is, so it is set here as well.
# After a script recompile the hook is gone again and the last Stop has cleared XR_RUNTIME_JSON: if Play then
# starts the system default runtime, open the OpenXR settings page once.
# Usage: .\tools\unity.ps1 [-Project <path>] [-Editor <Unity.exe>]
param(
    [string]$Project = 'C:\Users\Johannes\Documents\Unity\Tengil\UnityTengil',
    [string]$Editor = 'C:\Program Files\Unity\Hub\Editor\6000.6.12f1\Editor\Unity.exe'
)
$ErrorActionPreference = 'Stop'
$json = Join-Path (Split-Path $PSScriptRoot) 'build\tlrt.json'
if (-not (Test-Path $json)) { throw "$json not found: run build.bat first" }

$env:OTHER_XR_RUNTIME_JSON = $json
$env:XR_SELECTED_RUNTIME_JSON = $json
$env:XR_RUNTIME_JSON = $json
$env:TL_DEV = '1'  # the TengilLink Unity package, if installed, then leaves these alone
Start-Process -FilePath $Editor -ArgumentList @('-projectPath', "`"$Project`"")
Write-Host "Unity started with play-mode runtime $json"
Write-Host "In Project Settings > XR Plug-in Management > OpenXR, Play Mode OpenXR Runtime shows it as 'Other' (preselected)."
