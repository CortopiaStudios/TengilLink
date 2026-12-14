# Makes a release of the Unity package: builds the PC side and the headset app, copies them into Unity\Bin~,
# and copies the version from common\tl_version.h into Unity\package.json.
# Then commit, tag (git tag v<version>) and push; projects pin the tag:
#   "com.cortopia.tengillink": "https://github.com/CortopiaStudios/TengilLink.git?path=/Unity#v<version>"
# Raise TL_VERSION and TL_VERSION_CODE first: the editor copies each version to its own folder, and the
# server reinstalls the headset app only when the version code differs.
# Usage: .\tools\package.ps1
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$bin = Join-Path $root 'Unity\Bin~'

& cmd /c "`"$root\build.bat`""
if ($LASTEXITCODE -ne 0) { throw 'build.bat failed' }
& powershell -NoProfile -ExecutionPolicy Bypass -File "$root\build_quest.ps1"
if ($LASTEXITCODE -ne 0) { throw 'build_quest.ps1 failed' }

$ver = Get-Content "$root\common\tl_version.h" -Raw
$version = [regex]::Match($ver, '#define TL_VERSION "([^"]+)"').Groups[1].Value
if (-not $version) { throw 'TL_VERSION not found in common\tl_version.h' }

New-Item -ItemType Directory -Force $bin | Out-Null
Copy-Item "$root\build\obj\tlrt.dll" "$bin\tlrt.dll" -Force
Copy-Item "$root\pc\runtime\tlrt.json" "$bin\tlrt.json" -Force  # library_path ./tlrt.dll
Copy-Item "$root\build\tlserver.exe" "$bin\tlserver.exe" -Force
Copy-Item "$root\build\quest\tengillink.apk" "$bin\tengillink.apk" -Force

$pkg = Join-Path $root 'Unity\package.json'
$text = Get-Content $pkg -Raw
$text = [regex]::Replace($text, '"version": "[^"]*"', "`"version`": `"$version`"")
[IO.File]::WriteAllText($pkg, $text)

Get-ChildItem $bin | ForEach-Object { '{0,-16} {1,8:N0} KB' -f $_.Name, ($_.Length / 1KB) }
Write-Host "Package $version ready in $bin. Commit, then: git tag v$version; git push origin main v$version"
