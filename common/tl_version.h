// One version for every part: runtime, server, headset app and the Unity package.
// Raise it for every release (tools/package.ps1 copies it into Unity/package.json).
#pragma once
#define TL_VERSION_MAJOR 0
#define TL_VERSION_MINOR 3
#define TL_VERSION_PATCH 7
#define TL_VERSION "0.3.7"
#define TL_VERSION_CODE 10  // Android versionCode of the headset app; the server installs the app when it differs
