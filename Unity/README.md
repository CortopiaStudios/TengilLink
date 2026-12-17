# TengilLink

Streams Unity editor play mode to a Meta Quest over USB. Unity sees TengilLink as an OpenXR runtime;
pressing Play wakes the headset, installs or updates the TengilLink headset app when needed, and starts it.

## Use

1. Windows editor with the Android Build Support module (its adb is used). Quest in developer mode,
   connected over USB, with this PC allowed for USB debugging.
2. **Tools > TengilLink > Use for Play Mode** (per user and machine; off by default).
3. Press Play.

Turning it off returns play mode to the system's OpenXR runtime (Quest Link, Virtual Desktop, ...).
Nothing in the project or in player builds changes.

**Tools > TengilLink > Open Logs Folder** shows `server.log` and `runtime.log`;
**Edit Settings** opens `config.txt` (boundary during Play, bitrate, prox override,
preview window).

## Nothing in the headset

Unity's Console shows why a few seconds into Play, as a `TengilLink:` warning. To check by hand, run
`adb devices` with the adb in this Unity version (`Editor\Data\PlaybackEngines\AndroidPlayer\SDK\platform-tools`):

| Result | Fix |
|---|---|
| Empty list | Turn on developer mode (Meta Horizon phone app) and restart the headset. Use a USB cable that carries data. If the list stays empty, install Meta's Oculus ADB Drivers. |
| `unauthorized` | Put the headset on and accept "Allow USB debugging". No prompt: plug the cable in again. |
| `offline` | Plug the cable in again, or restart the headset. |
| Several devices | Unplug the others and close Android emulators. |
| One `device` | The connection works: press Play again. |

## Contents

`Bin~` holds the release build from the TengilLink repository (`tools\package.ps1`):
`tlrt.dll` + `tlrt.json` (OpenXR runtime), `tlserver.exe` (encoder and headset link),
`tengillink.apk` (headset app). See README.md in that repository.
