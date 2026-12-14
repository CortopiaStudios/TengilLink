# Builds the Quest client: build\quest\tengillink.apk
# Usage: .\build_quest.ps1 [-Install]   (-Install also installs and launches it over adb)
param([switch]$Install)
$ErrorActionPreference = 'Stop'

$UNITY   = 'C:\Program Files\Unity\Hub\Editor\6000.6.12f1\Editor\Data\PlaybackEngines\AndroidPlayer'
$NDK     = "$UNITY\NDK"
$SDK     = "$UNITY\SDK"
$JDK     = "$UNITY\OpenJDK"
$CLANG   = "$NDK\toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe"
$TOOLS   = "$SDK\build-tools\36.0.0"
$ANDROID = "$SDK\platforms\android-34\android.jar"
$ADB     = "$SDK\platform-tools\adb.exe"
$GLUE    = "$NDK\sources\android\native_app_glue"

$ROOT = $PSScriptRoot
$OUT  = "$ROOT\build\quest"
$LIB  = "$OUT\lib\arm64-v8a"
$KEYSTORE = "$ROOT\quest\debug.keystore"
$PACKAGE  = 'com.cortopia.tengillink'

function Run([string]$exe, [string[]]$argv) {
    & $exe @argv
    if ($LASTEXITCODE -ne 0) { throw "$([IO.Path]::GetFileName($exe)) failed with exit code $LASTEXITCODE" }
}

$env:JAVA_HOME = $JDK
$env:PATH = "$JDK\bin;$env:PATH"
New-Item -ItemType Directory -Force $LIB | Out-Null

# 1. Native library
Run $CLANG @(
    '--target=aarch64-linux-android32', '-std=c11', '-O2', '-g', '-fPIC', '-shared',
    '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-missing-field-initializers',
    "-I$ROOT\third_party\openxr\include", "-I$ROOT\common", "-I$GLUE",
    "$ROOT\quest\main.c", "$ROOT\quest\net.c", "$ROOT\quest\dec.c", "$GLUE\android_native_app_glue.c",
    "-L$ROOT\third_party\openxr\android\arm64-v8a",
    '-lopenxr_loader', '-landroid', '-llog', '-lEGL', '-lGLESv3', '-lmediandk', '-lnativewindow', '-lm',
    '-u', 'ANativeActivity_onCreate', '-Wl,--no-undefined', '-Wl,-z,max-page-size=16384',
    '-o', "$LIB\libtengillink.so")
Copy-Item -Force "$ROOT\third_party\openxr\android\arm64-v8a\libopenxr_loader.so" $LIB

# 2. APK with manifest only, then add the native libraries uncompressed
# The version comes from common\tl_version.h, so the server can tell whether the headset has this build.
$ver = Get-Content "$ROOT\common\tl_version.h" -Raw
$VERSION_NAME = [regex]::Match($ver, '#define TL_VERSION "([^"]+)"').Groups[1].Value
$VERSION_CODE = [regex]::Match($ver, '#define TL_VERSION_CODE (\d+)').Groups[1].Value
Run "$TOOLS\aapt2.exe" @('link', '-o', "$OUT\unsigned.apk", '--manifest', "$ROOT\quest\AndroidManifest.xml", '--version-code', $VERSION_CODE, '--version-name', $VERSION_NAME, '--replace-version', '-I', $ANDROID)
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$zip = [IO.Compression.ZipFile]::Open("$OUT\unsigned.apk", 'Update')
try {
    foreach ($so in Get-ChildItem "$LIB\*.so") {
        [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $so.FullName, "lib/arm64-v8a/$($so.Name)", [IO.Compression.CompressionLevel]::NoCompression) | Out-Null
    }
} finally { $zip.Dispose() }

# 3. Align and sign
Run "$TOOLS\zipalign.exe" @('-f', '-P', '16', '4', "$OUT\unsigned.apk", "$OUT\aligned.apk")
if (-not (Test-Path $KEYSTORE)) {
    Run "$JDK\bin\keytool.exe" @('-genkeypair', '-keystore', $KEYSTORE, '-storepass', 'android', '-keypass', 'android',
        '-alias', 'tengillink', '-keyalg', 'RSA', '-keysize', '2048', '-validity', '10000', '-dname', 'CN=TengilLink Debug')
}
Run "$TOOLS\apksigner.bat" @('sign', '--ks', $KEYSTORE, '--ks-pass', 'pass:android', '--out', "$OUT\tengillink.apk", "$OUT\aligned.apk")
Remove-Item "$OUT\unsigned.apk", "$OUT\aligned.apk"
Write-Host "OK: $OUT\tengillink.apk"

if ($Install) {
    Run $ADB @('install', '-r', "$OUT\tengillink.apk")
    Run $ADB @('shell', 'am', 'start', '-n', "$PACKAGE/android.app.NativeActivity")
}
