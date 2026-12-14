# Saves the TengilLink client's logcat from the headset to build\logs\quest.log and prints its end.
# Usage: .\tools\questlog.ps1 [-Lines 80]
param([int]$Lines = 80)
$adb = 'C:\Program Files\Unity\Hub\Editor\6000.6.12f1\Editor\Data\PlaybackEngines\AndroidPlayer\SDK\platform-tools\adb.exe'
$dst = Join-Path (Split-Path $PSScriptRoot) 'build\logs'
New-Item -ItemType Directory -Force $dst | Out-Null
& $adb devices
& $adb logcat -d -v time -s tengillink:* > (Join-Path $dst 'quest.log')
& $adb shell dumpsys activity activities | Select-String 'mResumedActivity|topResumedActivity' > (Join-Path $dst 'quest_focus.txt')
Get-Content (Join-Path $dst 'quest.log') -Tail $Lines
Get-Content (Join-Path $dst 'quest_focus.txt')
# USB link speed as the headset sees it (high-speed = USB 2, 480 Mbit/s; super-speed = USB 3).
Write-Host ("usb speed: " + (& $adb shell 'cat /sys/class/udc/*/current_speed 2>/dev/null'))
