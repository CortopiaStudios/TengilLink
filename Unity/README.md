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
**Edit Settings** opens `config.txt` (bitrate, prox override, preview window).

## Contents

`Bin~` holds the release build from the TengilLink repository (`tools\package.ps1`):
`tlrt.dll` + `tlrt.json` (OpenXR runtime), `tlserver.exe` (encoder and headset link),
`tengillink.apk` (headset app). See DESIGN.md in that repository.
