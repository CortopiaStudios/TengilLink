# Soak test for session robustness (DESIGN.md, M5): headset to sleep, Play (xrtest), check that the
# headset showed frames, Stop. Repeats; some cycles also kill the client app or sleep longer.
# Unattended (nobody wearing the headset) this needs prox_override=1 in config.txt, and Horizon OS still
# opens its Guardian dialog a few seconds after each wake, which pauses the session. So by default a
# cycle passes when the first frame shows within 6 s of Play and at least 20 frames are shown; worn,
# use -MinFrames with about 36 per second of -PlaySeconds.
# Usage: .\tools\soak.ps1 [-Cycles 50] [-PlaySeconds 8] [-SleepSeconds 3] [-KillEvery 5] [-LongSleepEvery 10] [-LongSleepSeconds 60] [-MinFrames 20]
param([int]$Cycles = 50, [double]$PlaySeconds = 8, [int]$SleepSeconds = 3, [int]$KillEvery = 5, [int]$LongSleepEvery = 10, [int]$LongSleepSeconds = 60, [int]$MinFrames = 20)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$adb = 'C:\Program Files\Unity\Hub\Editor\6000.6.12f1\Editor\Data\PlaybackEngines\AndroidPlayer\SDK\platform-tools\adb.exe'
$log = Join-Path $env:LOCALAPPDATA 'TengilLink\server.log'
$pass = 0
$results = @()

for ($i = 1; $i -le $Cycles; $i++) {
    $kill = $KillEvery -gt 0 -and $i % $KillEvery -eq 0
    $wait = if ($LongSleepEvery -gt 0 -and $i % $LongSleepEvery -eq 0) { $LongSleepSeconds } else { $SleepSeconds }
    if ($kill) { & $adb shell am force-stop com.cortopia.tengillink }
    & $adb shell input keyevent KEYCODE_SLEEP
    Start-Sleep -Seconds $wait

    $before = (Get-Content $log).Count
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'xrtest.ps1') -Cycles 1 -Seconds $PlaySeconds | Out-Null
    $line = $null
    for ($t = 0; $t -lt 30 -and -not $line; $t++) {
        Start-Sleep -Milliseconds 200
        $line = Get-Content $log | Select-Object -Skip $before | Where-Object { $_ -match 'app stopped XR' } | Select-Object -Last 1
    }
    $frames = 0; $first = -1
    if ($line -match 'showed (\d+) frames, first (\d+) ms') { $frames = [int]$Matches[1]; $first = [int]$Matches[2] }
    $ok = $frames -ge $MinFrames -and $first -ge 0 -and $first -lt 6000
    if ($ok) { $pass++ }
    $what = @(); if ($kill) { $what += 'app killed' }; $what += "slept $wait s"
    $r = '{0,3}: {1}  frames {2,4}, first frame {3,5} ms after Play  ({4})' -f $i, $(if ($ok) { 'ok  ' } else { 'FAIL' }), $frames, $first, ($what -join ', ')
    Write-Host $r
    $results += $r
}
Write-Host "$pass of $Cycles cycles passed"
if ($pass -ne $Cycles) { exit 1 }
