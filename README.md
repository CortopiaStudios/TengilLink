# TengilLink: design

PC-to-Quest streaming for Unity editor play mode, written from scratch. It replaces Quest Link and Virtual Desktop for one job: pressing Play in the Tengil Unity project and seeing the game on a Quest 3, every time, even if the headset was asleep.

Status: design reviewed 2026-12-14 (decisions in section 8). M0 to M5 implemented 2026-12-14, checked with test tools (section 9) and in Tengil play mode on a Quest 3 over USB (video, head and controller tracking). Not yet checked: haptics in Tengil, a worn soak. M6 (Wi-Fi) is on hold.

---

## 0. Findings from this machine (2026-12-14)

These facts change the original brief and are used throughout the document.

| Fact | Evidence | Consequence |
|---|---|---|
| **The Unity editor renders with D3D12**, not D3D11. | `UnityTengil/Logs/AssetImportWorker*.log`: `Direct3D 12 [level 12.2]`, `D3D12 Device Filter`. Windows has no explicit entry in `m_BuildTargetGraphicsAPIs`, so it uses the Unity 6 automatic default. | `XR_KHR_D3D12_enable` is the first graphics binding. `XR_KHR_D3D11_enable` is added later, for standalone builds or a project switched to D3D11. |
| **The only GPU is an AMD Radeon 890M** (iGPU, Ryzen AI 9 HX 370, 96 GB shared). No NVIDIA GPU, no `nvidia-smi`. | `Win32_VideoController` | **NVENC is not available here.** The encoder is **AMD AMF** (VCN 4, which encodes H.264, HEVC and AV1). `amfrt64.dll` is already installed by the driver. NVENC becomes an optional second backend for other machines. |
| Unity renders **Single Pass Instanced** on Standalone (`m_renderMode: 1`), with no depth submission (`m_depthSubmissionMode: 0`) and `m_latencyOptimization: 1` (prioritize input polling). | `Assets/XR/Settings/OpenXR Package Settings.asset` | Color swapchains have `arraySize = 2`. Depth swapchains and `XR_KHR_composition_layer_depth` are not needed at first. |
| Unity's **Play Mode OpenXR Runtime** dropdown lists every runtime under `HKLM\SOFTWARE\Khronos\OpenXR\1\AvailableRuntimes`, and it sets `XR_RUNTIME_JSON` for the editor process only. | `com.unity.xr.openxr/Editor/OpenXRRuntimeSelector.cs` | Registering TengilLink as an *available* runtime is enough. The system `ActiveRuntime` (currently Virtual Desktop) stays as it is, and the Tengil project files do not change. |
| Unity ships the full source of its **MockRuntime**, a working OpenXR runtime that the Unity plugin is tested against. | `Library/PackageCache/com.unity.xr.openxr@*/Runtime/MockRuntime/Native~/` | This is the reference for exactly which calls the plugin makes (see section 3). |
| A Quest 3 is attached over USB and `adb` sees it. Quest Link (Meta Virtual Monitor) and Virtual Desktop Streamer are installed. | `adb devices -l` → `model:Quest_3` | USB is available for M2 onwards. Link auto-start on the headset might take over the USB connection (see risks). |

---

## 1. Overview

```
 ┌──────────────────────────── Windows PC ────────────────────────────┐        ┌────────────── Quest 3 ──────────────┐
 │                                                                     │        │                                      │
 │  Unity.exe (editor, D3D12)                                          │        │  tengillink client (NativeActivity)  │
 │   └─ openxr_loader.dll ─► tlrt.dll  (OpenXR runtime, thin)          │        │   OpenXR (Meta runtime)              │
 │                              │  shared memory + shared D3D textures │  TCP   │   MediaCodec (AImageReader)          │
 │                              ▼  + shared fence                      │◄──────►│   GLES 3 blit into an XR swapchain   │
 │                         tlserver.exe (long-lived)                   │ adb    │   projection layer at the render     │
 │                          ├─ AMF encoder (D3D11 device)              │reverse │   pose → compositor timewarp         │
 │                          ├─ network: frames ↓, poses/input ↑        │or Wi-Fi│   poses + input + stats ↑            │
 │                          ├─ adb control (wake, launch, reverse)     │        │                                      │
 │                          └─ preview window                          │        │                                      │
 └─────────────────────────────────────────────────────────────────────┘        └──────────────────────────────────────┘
```

Three programs:

1. **`tlrt.dll`**, the OpenXR runtime. It is loaded into `Unity.exe` by the OpenXR loader. It implements the OpenXR API, owns the swapchains, paces frames, and hands finished frames to the server. It does no networking, no encoding and no ADB. It is small because anything that crashes inside it takes the Unity editor down with it.
2. **`tlserver.exe`**, the long-lived PC process. It owns everything that must outlive a play session: the connection to the headset, the encoder, ADB, the latest pose and input state, and the desktop preview window. The runtime starts it when it is not already running.
3. **The Quest client**, a NativeActivity APK in C. It decodes, shows the frames through the Quest compositor, and sends head pose, controller poses and input back.

### Why a separate server process

* Unity creates and destroys the OpenXR instance on every enter and exit of play mode, and the loader can unload the runtime DLL in between. A connection held inside the DLL would drop every time play mode stops. A connection held in the server stays up for days.
* The headset's sleep, wake and reconnect logic lives in one process that never depends on Unity's state.
* A crash in the encoder or the network code does not crash the Unity editor.
* The DLL can be rebuilt while the server keeps running.

The cost is one IPC boundary. It is kept to one fixed-layout shared-memory struct, named events, and shared D3D resources (section 2.3).

---

## 2. PC side

### 2.1 Runtime registration

`tlrt.json`, next to `tlrt.dll`:

```json
{
  "file_format_version": "1.0.0",
  "runtime": {
    "name": "TengilLink",
    "library_path": "./tlrt.dll"
  }
}
```

Three ways to select it, most preferred first:

1. **Unity's Play Mode OpenXR Runtime dropdown.** `tools/register.ps1` (needs admin once) adds the JSON path as a `DWORD 0` value under `HKLM\SOFTWARE\Khronos\OpenXR\1\AvailableRuntimes`. "TengilLink" then appears in *Project Settings → XR Plug-in Management → OpenXR → Play Mode OpenXR Runtime*. The choice is stored per user, so the project files do not change.
2. **Environment of the process that starts Unity.** `tools/unity.ps1` starts `Unity.exe -projectPath ...` with no admin rights. A plain `XR_RUNTIME_JSON` does not work: on entering play mode, Unity's runtime selector sets `XR_RUNTIME_JSON` itself ("System Default" sets it to empty). The script therefore sets the selector's own variables: `OTHER_XR_RUNTIME_JSON` adds TengilLink as the "Other" entry of the dropdown, and `XR_SELECTED_RUNTIME_JSON` preselects it. The selector only hooks Play once its settings page has been drawn in the editor session, so the script also sets `XR_RUNTIME_JSON` for Play before that.
3. **System default.** `tools/activate.ps1` (admin) sets `HKLM\...\ActiveRuntime` and saves the previous value (Virtual Desktop today) to `%LOCALAPPDATA%\TengilLink\previous_active_runtime.txt`. `tools/activate.ps1 -Restore` puts it back. This is for standalone Tengil builds.

**Dev iteration trick:** the loader reads the manifest at each `xrCreateInstance`. The build script copies the DLL to `tlrt_<buildnumber>.dll` and rewrites `library_path`. A rebuilt runtime is then picked up on the next press of Play, even if the editor still holds the old DLL.

### 2.2 Runtime internals (`tlrt.dll`)

* **Language:** C-style C++17 (COM is cleaner from C++). No STL in hot paths, no exceptions, no RTTI, no classes beyond plain structs. It is one translation unit per area: `xr_instance.cpp`, `xr_session.cpp`, `xr_swapchain_d3d12.cpp`, `xr_input.cpp`, `ipc.cpp`.
* **Handles:** each handle is a pointer to a plain struct with a magic tag that is checked on every call. There are fixed-size pools: at most 1 instance, 1 session, 16 swapchains, 64 spaces, 256 actions.
* **System:** one `XrSystemId` (HMD form factor), always available, even when no headset is connected. The display description (per-eye resolution, FOV, refresh rates, IPD) comes from the last client `HELLO`, cached in `%LOCALAPPDATA%\TengilLink\hmd.txt`. If there is no cache, Quest 3 defaults are used.
* **Swapchains (D3D12):** the runtime creates them on the app's `ID3D12Device` from `XrGraphicsBindingD3D12KHR`. There are 3 images each, `ID3D12Resource` texture arrays (`arraySize = 2` for SPI). Color images are created with `D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET` in the `RENDER_TARGET` state, as the spec requires. Formats are offered in this order: `R8G8B8A8_UNORM_SRGB`, `B8G8R8A8_UNORM_SRGB`, `R8G8B8A8_UNORM`, `B8G8R8A8_UNORM`, `R16G16B16A16_FLOAT`, then depth `D32_FLOAT`, `D24_UNORM_S8_UINT`, `D16_UNORM`.
* **Frame handoff:** in `xrEndFrame`, the runtime records one small command list on the app's queue (`XrGraphicsBindingD3D12KHR::queue`). The list transitions the two projection-view sub-images to `COPY_SOURCE`, copies them side by side into a **shared frame slot**, transitions them back, and signals a **shared `ID3D12Fence`** with the frame number. A frame slot is a `2W × H` texture created with `D3D12_HEAP_FLAG_SHARED`. Because the copy runs on the app's own queue, it is ordered after Unity's rendering without a CPU wait. There are 3 slots in a ring. The copy is typeless, so sRGB-encoded bytes stay unchanged.
* **Pacing (`xrWaitFrame`):** a high-resolution waitable timer (`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`) ticks at the client's refresh rate. In M5 the phase is locked to the client's vsync from its stats. Pacing never depends on a client being connected: with no headset, frames still tick at the last known rate, so Unity never stalls.
* **Prediction:** `predictedDisplayTime = frameStart + L`. `L` is the measured frame-end-to-photon latency reported by the server (initial guess 45 ms). `xrLocateViews` and `xrLocateSpace` extrapolate the newest head and controller samples (pose plus linear and angular velocity, already converted to PC time) to the requested time, clamped to 80 ms.
* **Layers:** `XrCompositionLayerProjection` is supported. Other layer types are ignored with a one-time log line. The pose and FOV of each `XrCompositionLayerProjectionView` are what Unity actually rendered with, and they go into the frame header. The client relies on them for timewarp.

### 2.3 IPC between runtime and server

* **Shared memory** `Local\TengilLink.shm`: one `struct tl_shared` with a version number. It holds:
  * written by the server: latest head and hand samples (seqlock), input state, HMD description, `L` estimate, client-connected flag, refresh rate, haptic queue status;
  * written by the runtime: session state, frame-slot ring (slot texture NT handles, fence value, per-frame header: frame number, render pose, FOV, timestamps), haptic commands.
* **Shared handles:** the server creates the frame-slot textures and the fence on its D3D11 device (same adapter LUID) and exposes them as named NT handles. The runtime opens them with `ID3D12Device::OpenSharedHandleByName`. Because the server owns them, the runtime can come and go.
* **Events:** `Local\TengilLink.frame` is signaled by the runtime after `xrEndFrame`. `Local\TengilLink.state` is signaled by the server on connect, disconnect and HMD changes.
* **Server missing:** the runtime runs `tlserver.exe` (same folder) on `xrCreateInstance`. If the server dies, the runtime keeps working with the last-known state and re-attaches when the server comes back.

### 2.4 Server (`tlserver.exe`)

A single Win32 process with these threads:

| Thread | Job |
|---|---|
| main | Preview window (Win32 + D3D11 swap chain): latest frame side by side, status line (client connected, fps, Mbps, latency, last error). Tray icon optional, later. |
| encode | Waits on the frame event, waits on the shared fence (`ID3D11DeviceContext4::Wait`), converts RGBA→NV12 with a compute or pixel shader, and submits to AMF. Encoding is skipped when no client is connected. |
| net | Owns the TCP socket (and the UDP sockets in M6): send frames, receive poses, input and stats, time sync. |
| adb | Runs `adb.exe` commands through `CreateProcess`, with the absolute path to Unity's bundled adb. It also runs the watchdog (section 5). |

**Encoder:** AMF `AMFVideoEncoderHW_HEVC` (H.264 fallback, AV1 later) on a D3D11 context, in ultra-low-latency usage mode with CBR. It uses no B-frames and an infinite GOP: an IDR is sent only on connect or when the client requests one, and intra refresh is an option. One slice per frame at first. A 4-function `encoder.h` (`enc_open`, `enc_frame`, `enc_force_idr`, `enc_close`) keeps an NVENC backend possible without touching anything else. This is the only abstraction planned on purpose.

### 2.5 OpenXR surface required by the Unity plugin

Source: Unity MockRuntime (`mock_api.cpp`, `mock_loader.cpp`, `Extensions/`) and the enabled Tengil features.

**Loader interface** (the DLL exports): `xrNegotiateLoaderRuntimeInterface`, `xrGetInstanceProcAddr`.

**Core 1.0 functions** (all of them are needed, most are small):

| Area | Functions |
|---|---|
| Instance | `xrEnumerateInstanceExtensionProperties`, `xrEnumerateApiLayerProperties`, `xrCreateInstance`, `xrDestroyInstance`, `xrGetInstanceProperties`, `xrPollEvent`, `xrResultToString`, `xrStructureTypeToString`, `xrStringToPath`, `xrPathToString` |
| System | `xrGetSystem`, `xrGetSystemProperties`, `xrEnumerateViewConfigurations`, `xrGetViewConfigurationProperties`, `xrEnumerateViewConfigurationViews`, `xrEnumerateEnvironmentBlendModes` |
| Session | `xrCreateSession`, `xrDestroySession`, `xrBeginSession`, `xrEndSession`, `xrRequestExitSession` |
| Spaces | `xrEnumerateReferenceSpaces` (VIEW, LOCAL, STAGE), `xrCreateReferenceSpace`, `xrGetReferenceSpaceBoundsRect`, `xrCreateActionSpace`, `xrLocateSpace`, `xrDestroySpace` |
| Swapchains | `xrEnumerateSwapchainFormats`, `xrCreateSwapchain`, `xrDestroySwapchain`, `xrEnumerateSwapchainImages`, `xrAcquireSwapchainImage`, `xrWaitSwapchainImage`, `xrReleaseSwapchainImage` |
| Frame | `xrWaitFrame`, `xrBeginFrame`, `xrEndFrame`, `xrLocateViews` |
| Input | `xrCreateActionSet`, `xrDestroyActionSet`, `xrCreateAction`, `xrDestroyAction`, `xrSuggestInteractionProfileBindings`, `xrAttachSessionActionSets`, `xrGetCurrentInteractionProfile`, `xrSyncActions`, `xrGetActionStateBoolean`, `xrGetActionStateFloat`, `xrGetActionStateVector2f`, `xrGetActionStatePose`, `xrEnumerateBoundSourcesForAction`, `xrGetInputSourceLocalizedName`, `xrApplyHapticFeedback`, `xrStopHapticFeedback` |

**Extensions advertised:**

| Extension | Why | Functions |
|---|---|---|
| `XR_KHR_D3D12_enable` | Editor graphics API | `xrGetD3D12GraphicsRequirementsKHR` |
| `XR_KHR_D3D11_enable` | Standalone builds, D3D11 projects (after M3) | `xrGetD3D11GraphicsRequirementsKHR` |
| `XR_KHR_win32_convert_performance_counter_time` | Unity asks for it when it exists; trivial | `xrConvertWin32PerformanceCounterToTimeKHR`, `xrConvertTimeToWin32PerformanceCounterKHR` |
| `XR_FB_display_refresh_rate` | DisplayUtilities feature | `xrEnumerateDisplayRefreshRatesFB`, `xrGetDisplayRefreshRateFB`, `xrRequestDisplayRefreshRateFB`, event `XrEventDataDisplayRefreshRateChangedFB` (forwarded to the client, which calls the same function on Quest) |
| `XR_FB_touch_controller_pro` | Touch Pro profile is enabled | none (profile path `/interaction_profiles/facebook/touch_controller_pro`) |
| `XR_META_touch_controller_plus` | Touch Plus profile is enabled | none (profile path `/interaction_profiles/meta/touch_controller_plus`) |
| `XR_KHR_visibility_mask` | Optional; Unity uses it when present to skip the invisible lens corners | `xrGetVisibilityMaskKHR` (hidden-area mesh sent by the client in `HELLO`) |

**Core interaction profiles** (no extension): `oculus/touch_controller`, `valve/index_controller`, `htc/vive_controller`, `microsoft/motion_controller`, `khr/simple_controller`.

**Profile choice:** after `xrAttachSessionActionSets`, the runtime picks the first profile with suggested bindings from this list: Touch Plus → Touch → Touch Pro → Index → simple → Vive → Microsoft Motion. Touch-family profiles map one to one onto Quest 3 controllers. The others are remapped lossily (for example, Index `trackpad` is not available). `xrGetCurrentInteractionProfile` reports the choice, and `XrEventDataInteractionProfileChanged` fires once.

**Binding resolver:** one static table maps component paths (`/user/hand/left/input/trigger/value`, `.../squeeze/value`, `.../thumbstick`, `.../x/click`, `.../grip/pose`, `.../aim/pose`, `.../output/haptic`, ...) to a field in `struct tl_input`. Each action holds a short list of resolved fields per subaction path, and the action state combines them by max or OR. There is no generic "binding graph".

**API version:** Unity's OpenXR package 1.18.1 can request 1.1 (`OpenXRApiVersion.Current` is 1.1.54, and features may ask for it). The runtime negotiates 1.1 with the loader, and accepts instances for 1.0 and 1.1. For 1.1 it adds `xrLocateSpaces` and the `LOCAL_FLOOR` reference space. `xrtest --api11` checks both paths.

**Session state machine:** `IDLE → READY → SYNCHRONIZED → VISIBLE → FOCUSED` on `xrBeginSession` and the first frames. Then it **stays FOCUSED** regardless of headset state. `STOPPING`, `LOSS_PENDING` and `EXITING` are only produced by `xrRequestExitSession` or `xrDestroyInstance`, never by a disconnect. This matches what the Unity OpenXR lifecycle feature expects for a normal run. An optional setting (`unfocus_when_headset_off`) moves to VISIBLE while the headset is off, for anyone who wants Unity's focus events.

---

## 3. Quest client

* **Form:** pure NDK `NativeActivity` with `android_native_app_glue` (in the NDK). There is no Java source, no Gradle and no Unity. Package `com.cortopia.tengillink`.
* **Manifest essentials:** category `com.oculus.intent.category.VR`, `<uses-feature android:name="android.hardware.vr.headtracking" android:required="true" android:version="1"/>`, `com.oculus.supportedDevices = quest3|quest3s|questpro|quest2`, `INTERNET` permission, `android:excludeFromRecents`. `minSdk 32`, compiled against `android-34`.
* **OpenXR:** the Khronos Android loader (`libopenxr_loader.so`). The extensions used are `XR_KHR_android_create_instance`, `XR_KHR_opengl_es_enable`, `XR_FB_display_refresh_rate`, and `XR_META_touch_controller_plus` when present.
* **Decode:** `AMediaCodec` (HEVC, `video/hevc`) with `KEY_LOW_LATENCY = 1` and `operating-rate` set high. Output goes to an `AImageReader` surface (`AIMAGE_FORMAT_PRIVATE`, `AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE`). Each output `AHardwareBuffer` becomes an `EGLImage` (`eglGetNativeClientBufferANDROID`), which is sampled as `GL_TEXTURE_EXTERNAL_OES`. Nothing is copied on the CPU.
* **Display and timewarp:** the client renders the decoded side-by-side frame into its own OpenXR swapchain (one blit per eye). It submits an `XrCompositionLayerProjection` whose per-view `pose` and `fov` are the ones **the PC rendered with**, taken from the frame header and converted into the client's space. The Quest compositor then reprojects from the render pose to the current display pose: this is the timewarp, done by the system compositor, so the client writes no reprojection shader. When no new frame arrives in time, the previous frame is submitted again with its old pose, and the compositor still corrects rotation, so a late frame is not felt as judder.
* **Color:** frames are sRGB-encoded from Unity's `_SRGB` swapchain to the encoder to the decoder. The client uses an sRGB swapchain and converts once in the blit shader (sRGB→linear), so the compositor sees the correct values.
* **Upstream, at display rate (plus one mid-frame sample):** head pose and velocity in `STAGE`, grip and aim pose and velocity per hand, buttons, touches, trigger, squeeze, thumbstick, thumbrest, the `XrTime` of the sample, and battery. Stats per displayed frame: frame number, receive, decode-done and display times.
* **Lifecycle:** on `XR_SESSION_STATE_STOPPING` (headset removed or asleep), the client ends the session and closes the socket. On `READY` it begins the session again and reconnects, with backoff 100 ms → 1 s and no cap on attempts. There is no UI on the happy path. One text quad shows "waiting for PC" when nothing is connected.

---

## 4. Transport

### 4.1 Wire protocol (one header shared by both sides: `common/tl_proto.h`)

Messages are `struct { u32 type; u32 size; }` followed by a payload. All fields are little-endian and have fixed size. `TCP_NODELAY` is set on both ends.

| Type | Direction | Payload |
|---|---|---|
| `HELLO` | Q→PC | protocol version, per-eye recommended resolution, FOV per eye, refresh rates, current rate, IPD, visibility mask, device model |
| `CONFIG` | PC→Q | codec, encoded size, bitrate, refresh rate request |
| `TRACKING` | Q→PC | sample time, head pose and velocity, 2 hands × (grip, aim, velocities, valid flags), `tl_input` |
| `FRAME` | PC→Q | frame number, IDR flag, render pose, per-eye FOV, PC timestamps (frame start, encode done), NAL bytes |
| `HAPTIC` | PC→Q | hand, amplitude, frequency, duration |
| `STATS` | Q→PC | per frame: received, decoded, displayed (client clock) |
| `PING` / `PONG` | both | for clock offset: the sample with the smallest RTT out of the last 32 wins |
| `IDR_REQUEST` | Q→PC | decoder error or first connect |

### 4.2 USB (default)

* `adb reverse tcp:9757 tcp:9757`: the client connects to `127.0.0.1:9757` on the headset, and adbd tunnels it to the server listening on the PC. The client is always the connecting side, which suits "client reconnects when it resumes".
* `adb reverse` rules are lost when adbd restarts, when the cable is replugged, or when the device reboots. The server's watchdog puts the rule back every 2 s while it has no client. It runs `adb start-server` first, with a 30 s timeout: closing Unity stops the adb daemon, a cold start can take over 5 s, and the daemon exits if the command that started it is killed before it is up.
* One TCP connection carries everything. Video flows PC→Q and tracking flows Q→PC, so the large frames never delay poses.

### 4.3 Wi-Fi (M6)

* Discovery: the server broadcasts a UDP beacon on port 9758, and the client connects to the first beacon it sees (or a fixed IP from a config file pushed with `adb push`).
* Control and tracking go over TCP. Video goes over UDP: frames split into ~1400-byte packets, each with `frame number, packet index, count`. A frame with any missing packet is dropped, and the client sends `IDR_REQUEST` (or, with intra refresh, waits a refresh cycle). Simple FEC (XOR parity per 8 packets) is added only if measurements need it.
* Bitrate adapts from the client's stats (late or lost frames lower it in 10% steps, and it rises slowly).

### 4.4 Budget for Quest 3 (baseline)

Quest 3: 2064×2208 panels per eye, 72/80/90/120 Hz, default app eye buffer about 1680×1760.

**Resolution and bandwidth**

| Item | Value |
|---|---|
| Encoded frame | side by side, 2 × 1680×1760 = 3360×1760 (5.9 MP). Fits in the HEVC 4096-pixel width limit. |
| Default refresh | 72 Hz (the encoder's throughput is the limit; see risks). 90 Hz once measured OK. |
| Pixel rate | 72 Hz: 426 MP/s; 90 Hz: 532 MP/s |
| Bitrate, USB | HEVC 100 Mbps default, 50–200 adjustable → ~174 KB per frame at 72 Hz |
| Bitrate, Wi-Fi 6E | HEVC 80–150 Mbps |
| USB link | Quest 3 USB-C is USB 3.2 Gen 1. adb tunnel throughput is typically 30–100 MB/s on USB 3, and still ~30 MB/s on a USB 2 cable, so 100 Mbps (12.5 MB/s) has a wide margin. |

**Latency (estimates to be measured from M3 on)**

| Stage | USB, 72 Hz (ms) | Notes |
|---|---|---|
| Tracking sample → PC | 1–2 | adb tunnel |
| Wait for frame start | 0–7 (half a frame on average) | M5 phase-locks this |
| Unity render | ≤ 13.9 | editor on an iGPU; likely the biggest unknown |
| Copy + RGBA→NV12 | ~1 | |
| AMF encode (5.9 MP HEVC) | 5–10 | VCN 4; must be measured |
| Transfer (~174 KB) | 2–6 | |
| MediaCodec decode | 3–6 | XR2 Gen 2 |
| Compositor + scanout | 7–14 | one vsync + display |
| **Pose → photon (content)** | **~35–55** | Wi-Fi adds 3–10, plus jitter |
| **Rotation → photon** | **native (~display latency)** | compositor timewarp hides the pipeline for head rotation |

Targets: rotation is indistinguishable from a native app. Translation and controllers have ≤ 50 ms content latency on USB at 72 Hz, with prediction covering most of it.

---

## 5. Session robustness (the main reason for this project)

The rules:

1. **The PC side never drops the session because of the headset.** The runtime's system and session exist as long as Unity wants them. A disconnected client changes exactly one thing: the server stops encoding. The runtime keeps pacing frames, keeps reporting FOCUSED, and keeps returning the last known head pose (velocity is set to zero after disconnect, so it does not drift). Controllers report `isActive = false` after 500 ms without data, the same as a controller losing tracking on any runtime.
2. **The client reconnects silently.** On resume it reconnects, sends `HELLO` and gets an IDR. There is no prompt and no "connect" button.
3. **Pressing Play works with the headset asleep.** It is triggered from the runtime, so no Unity script is needed:

   | When | Server action |
   |---|---|
   | `xrCreateInstance` (first moment Unity commits to XR) | if `boundary_off` or `prox_override` is on: start the settings hold (below) |
   | | `adb shell input keyevent KEYCODE_WAKEUP` |
   | | `adb reverse tcp:9757 tcp:9757` |
   | | `adb shell am start -n com.cortopia.tengillink/android.app.NativeActivity` (idempotent: it brings the running instance to the front) |
   | client connected | nothing else; streaming starts |
   | `xrDestroyInstance` (play mode stopped) or server exit | end the settings hold, which restores the headset's settings |

   Each step is logged in the preview window's status line. With no headset on USB, the steps are skipped and Unity runs anyway.

   **Settings hold.** `boundary_off` (`setprop debug.oculus.guardian_pause 1`) and `prox_override` (the `prox_close` broadcast) change the whole headset, so they must never outlive Play. One `adb shell` applies them, waits in `cat`, then restores them (`guardian_pause 0`, `automation_disable`). The wait ends with the connection, whatever ended it: Stop, a server crash, adb stopping or the cable. The shell ignores `SIGHUP`, because adbd otherwise kills it before it restores anything. If the connection drops during Play, the server starts a new hold when the headset is back.

   **Why `boundary_off` exists:** after a sleep, Horizon OS checks the boundary when the headset is put on. On Horizon OS 207 its dialog covered the game with passthrough on every such Play, and the game came back 1.7 to 1.9 s after the headset went on. With the boundary off there is no dialog. The cost is that nothing warns before a wall or furniture during Play, so it is off by default.
4. **Watchdog while Unity is playing and no client is connected:** it reapplies `adb reverse` every 2 s, and repeats the wake and `am start` sequence every 10 s, at most 6 times per play session. After that it shows "headset not responding" in the preview window and stops trying.
5. **The preview window** always shows the latest frame, so play mode stays usable with the headset off.

**Interaction with the existing Tengil editor tools.** `WakeHeadsetOnPlay.cs` (branch `feature/wake-headset-on-play`) does part of step 3 from the Unity side. With TengilLink selected, it becomes redundant. All the commands are idempotent, so running both does no harm, but the Tengil script should skip its work when the play-mode runtime is TengilLink, to avoid duplicate prox overrides. That change belongs in the Tengil repository, not here.

**Found in M5** (details in section 9): `am start` on a client that is already running makes Horizon OS restart its XR session, so while the client is showing frames the wake sequence sends only `KEYCODE_WAKEUP` (the settings hold runs either way). Connected is not enough: a client behind Home keeps its connection with its session stopped, and needs `am start` to come to the front. Without the hand-tracking entry in the manifest, Horizon OS blocks the launch with a "controllers required" dialog while the controllers sleep. With nobody wearing the headset, the Guardian dialog takes focus a few seconds after a wake and pauses the session. That is expected, and it ends when someone puts the headset on. Still open: `svc power stayon usb`.

---

## 6. Repository layout and toolchain

```
TengilLink/
  DESIGN.md
  build.bat                 PC: runtime + server (cl.exe directly, no CMake)
  build_quest.ps1           Quest: clang → .so, aapt2, zip, zipalign, apksigner
  common/                   tl_proto.h (wire structs), tl_shared.h (runtime-server shared memory), tl_math.h
  pc/runtime/               tlrt.dll: rt_main, rt_session, rt_d3d12, rt_input
  pc/server/                tlserver.exe: server (slots, preview, pacing data), srv_net, srv_encode (AMF), srv_adb
  quest/                    main.c (OpenXR, render, input), net.c, dec.c (MediaCodec), AndroidManifest.xml
  third_party/              OpenXR headers, AMF headers, Android OpenXR loader .so (vendored, pinned)
  tools/                    register.ps1, unity.ps1, activate.ps1, xrtest (fake Unity), nettest (fake headset), soak.ps1
```

**Build approach:** plain scripts that call the compilers directly. There are about 15 source files in total, which does not justify CMake. The Windows script calls `vcvars64.bat` and then `cl` / `link`. The Quest script calls the NDK's `aarch64-linux-android32-clang`, then `aapt2 link` against `android.jar`, adds `lib/arm64-v8a/*.so` to the APK, and runs `zipalign` and `apksigner`. There is no Gradle. Every tool path is set in one variable at the top of each script.

### What is installed

| Tool | Status | Path / note |
|---|---|---|
| MSVC | ✅ Visual Studio 18 Community, MSVC 14.52 | `build.bat` finds the newest Visual Studio with the C++ tools through `vswhere` |
| Windows SDK | ✅ 10.0.26100.0 (with `fxc`, `dxc`) | D3D11, D3D12, DXGI, Media headers |
| CMake | ✅ 4.3.0 on PATH (not needed by the plan) | `C:\Program Files\CMake` |
| Ninja | ⚠ not on PATH; bundled with VS and with the Unity SDK's CMake 3.22.1 | not needed by the plan |
| Android NDK | ✅ r27c 27.2.12479018 (Unity) | `...\AndroidPlayer\NDK`; includes `native_app_glue` |
| Android SDK | ✅ platforms 34/36/37, build-tools 36.0.0 (`aapt2`, `d8`, `zipalign`, `apksigner`) | `...\AndroidPlayer\SDK` |
| JDK | ✅ Temurin 17.0.21.1 (Unity) | `...\AndroidPlayer\OpenJDK`, for `apksigner` and `keytool` |
| adb | ✅ 37.0.1, not on PATH | `...\AndroidPlayer\SDK\platform-tools\adb.exe`; scripts use the absolute path |
| AMF runtime | ✅ `C:\Windows\System32\amfrt64.dll` (driver 32.0.21030.2001) | |
| git | ✅ 2.45.1 | |
| Rust | ❌ not installed, and not needed | |

### What is missing (download needed; each needs an OK before it is fetched)

| Item | Source | License | Used by |
|---|---|---|---|
| OpenXR headers (`openxr.h`, `openxr_platform.h`, `openxr_loader_negotiation.h`) | KhronosGroup/OpenXR-SDK, pinned release tag | Apache-2.0 | runtime + client |
| Android OpenXR loader `libopenxr_loader.so` (arm64) | Maven Central `org.khronos.openxr:openxr_loader_for_android` AAR. Fallback: Unity's bundled `RuntimeLoaders/android/openxr_loader.aar`, already on disk. | Apache-2.0 | client |
| AMF SDK headers (`public/include`) | GPUOpen-LibrariesAndSDKs/AMF, pinned tag | MIT | server |
| Debug keystore | generated locally with `keytool` | n/a | client signing |
| NVENC headers | NVIDIA Video Codec SDK | NVIDIA license | only for an NVIDIA backend, not needed here |

Optional for testing without Unity: Khronos `hello_xr` from OpenXR-SDK-Source (built once, D3D12 path), and the OpenXR conformance suite later.

---

## 7. Milestones

Estimates assume one developer who knows C/C++ and graphics, working full days. The ranges cover debugging that cannot be predicted.

| # | Goal | Testable result | Effort |
|---|---|---|---|
| **M0** | Bootstrap | Headers vendored. `build.bat` builds an empty DLL and an empty exe. `build_quest.ps1` produces an APK that installs and shows a solid color in the headset (OpenXR on Quest, no network). | 1–2 days |
| **M1** | Runtime that Unity loads and renders into | TengilLink is selectable in the Play Mode runtime dropdown. Tengil enters play mode with no OpenXR errors in the console. The server's preview window shows both eyes, updating at 72 Hz, with a fixed head pose. Exiting and re-entering play mode 20 times in a row works without restarting the editor. | 8–12 days |
| **M2** | Quest client shows a test pattern over USB | The server encodes a moving test pattern with AMF (HEVC) and sends it through `adb reverse`. The client decodes it through MediaCodec → AImageReader → EGLImage and shows it head-locked. The client tolerates a replugged cable. | 5–7 days |
| **M3** | Real frames and head tracking | Unity's frames show in the headset. Head tracking drives the Unity camera, with clock sync and prediction. The client submits frames at the render pose (compositor timewarp active). The preview window shows end-to-end latency. | 5–8 days |
| **M4** | Controllers and input | Touch Plus and Touch profiles bound. Grip and aim poses, all buttons, touches and sticks reach XR Interaction Toolkit in Tengil. Haptics work. Fallback remapping for Index, Vive, Microsoft Motion and simple. | 4–6 days |
| **M5** | Latency tuning and sleep/reconnect robustness | `xrWaitFrame` phase-locked to client vsync. 90 Hz if the encoder allows it. `XR_FB_display_refresh_rate` round trip. Wake-on-Play, prox override and watchdog. A **soak test** passes: 50 cycles of headset off and on, sleep and wake, and play stop and start, with zero editor restarts and zero manual steps. | 5–8 days |
| **M6** | Wi-Fi | UDP video, beacon discovery, IDR recovery, adaptive bitrate. Playable on Wi-Fi 6E at ≤ 10 ms more latency than USB. | 4–6 days |

**Total: about 32–49 working days (7–10 weeks).** M1 carries the most risk and is the go/no-go point: when it is done, Unity renders into a runtime that is fully in-house.

---

## 8. Risks and open questions

| # | Risk / question | Plan |
|---|---|---|
| R1 | **Graphics API:** the editor is on D3D12 today (confirmed). If someone sets the project to D3D11, the runtime needs the D3D11 binding. | D3D12 first, D3D11 binding after M3 (about 1 day: only swapchain creation and the copy differ). |
| R2 | **Single iGPU:** Unity and the RGBA→NV12 conversion share the 890M. VCN is a separate block, but VR rendering in the editor at 72 Hz on an iGPU may already be the limit. Link and VD have the same constraint on this machine today. | Measure in M1 (preview fps with a fixed pose). Offer a render scale below 1.0 in the HMD description. |
| R3 | **AMF throughput** for 5.9 MP at 72–90 Hz on VCN 4 with low-latency settings is not documented. | Measure in M2 with the test pattern. Fallbacks: lower resolution, 72 Hz, H.264, or split encoding (two sessions, one per eye). |
| R4 | **NVENC vs AMF:** this machine needs AMF. Other Cortopia PCs may have NVIDIA. | The `srv_encode.h` boundary. The NVENC backend exists (section 10) but is untested on hardware. |
| R5 | **Quest process behavior in sleep:** the paused app may be killed, the socket may drop at any time, and adb over USB may disconnect in deep sleep. | Client is stateless and reconnects. The server's wake + `am start` sequence is idempotent. Measured in M5. |
| R6 | **`prox_close` / `automation_disable` broadcasts and `debug.oculus.guardian_pause`** are Meta internals and may change with an OS update. | They are optional (`prox_override` and `boundary_off` settings, off by default), and every use is logged. |
| R7 | **OpenXR API version:** if Unity 1.18 requires 1.1, a few more entry points are needed. | Checked on the first day of M1. |
| R8 | **Undocumented plugin expectations** (call order, events, Unity's handling of `XR_ERROR_*` codes). | Follow Unity's MockRuntime closely, and run with the Khronos validation layer during development. |
| R9 | **Quest Link auto-start** on the headset may take over the USB connection when the cable is plugged in. | Turn off "Link auto-start" on the headset, and document this in `README` setup. |
| R10 | **DLL lifetime in the editor:** whether the loader unloads `tlrt.dll` after `xrDestroyInstance` in play mode. | The versioned DLL name makes it irrelevant for rebuilds. The runtime keeps no global state across instances. |
| R11 | **Space mapping:** Unity's Floor origin uses STAGE when available. The client's STAGE can change after a boundary reset. | On a recenter (holding the Meta button) the client sends `TL_MSG_RECENTER` with the reference spaces its own runtime reported, after the first tracking sample in the new space. The PC runtime moves LOCAL to the head and raises `XrEventDataReferenceSpaceChangePending` for the same spaces, which Unity turns into `XRInputSubsystem.trackingOriginUpdated`. |
| R12 | **adb tunnel jitter** under load (Unity's own adb calls, logcat). | Measure in M3. If needed, use a USB network interface (RNDIS) or plain Wi-Fi as the fallback. |

Decisions from the review (2026-12-14):

1. **Server start:** on demand. The runtime launches `tlserver.exe` at `xrCreateInstance`. It does not start with Windows and has no tray app.
2. **Default refresh rate:** 72 Hz. 90 Hz becomes an option only after the M5 encoder and latency measurements.
3. **`prox_override` and `boundary_off`:** off by default, because they change headset-wide behavior, and `boundary_off` removes a safety feature. They are turned on per machine in the server config, which is read for them on every Play.
4. **Identifiers:** package name `com.cortopia.tengillink`, TCP port `9757`, UDP beacon port `9758`.

## 9. Implementation notes and measurements (2026-12-14)

Measured on this PC (Radeon 890M) and the Quest 3 over USB, with `xrtest` standing in for Unity:

| What | Result |
|---|---|
| Runtime lifecycle | 20 of 20 create/run/destroy cycles pass at 72 Hz. OpenXR 1.0 and 1.1 instances. |
| AMF HEVC encode, 3360x1760 | 6 to 7 ms per frame including the RGBA to NV12 conversion. The test pattern is about 2 KB per frame; real content needs the 100 Mbps budget. |
| USB transport (`adb reverse`) | 4 to 7 ms from "encoded" to "received" |
| Quest decode | 5 to 6 ms (Qualcomm `c2.qti.hevc.decoder`, low-latency keys set) |
| Wake to photon (runtime's `latency_ns`) | about 50 ms, measured continuously from STATS and fed into `predictedDisplayTime` |
| Headset frame rate | 72/72, zero stale frames (VrApi) |
| Picture check | The client reads back pixels: left marker 254,2,0, right marker 0,1,253, gray bar 191,191,191 (sent as 191). The eyes are not swapped, the picture is the right way up, and the sRGB round trip is lossless. |
| Clock sync and prediction | `nettest` (fake headset with its clock 5 s off, head moving at 1 m/s): the eye poses of the app's frames match the head position at their display time to within 0.1 mm |
| Wake-on-Play from sleep | first frame on the headset 0.4 to 0.8 s after Play, including after the client app was killed |
| Soak, 50 cycles unworn (`soak.ps1`: sleep, Play 8 s, Stop; every 5th cycle the app is killed, every 10th sleeps 60 s) | Frames reached the headset in 49 of 50 cycles: median 0.45 s after Play, 0.9 to 1.2 s with the app killed, 3 s once. Unworn, the Guardian dialog then takes focus, so 19 cycles showed fewer than 20 frames. One cycle (app killed) showed none. A worn soak is still to do. |
| Controllers and haptics (PC round trip) | trigger 0.5 from the fake headset reads 0.50 in the app; haptic pulses from the app arrive at the fake headset for the right hand |

Lessons that shaped the code:

* **MediaCodec async callbacks must not call back into the codec.** The NDK runs them on the codec's looper; `releaseOutputBuffer` from inside `onAsyncOutputAvailable` deadlocks on the first frame. The callback queues the index, and a small output thread releases it.
* **HELLO must not wait for valid views.** Not worn, the headset may never report valid eye poses. The client sends HELLO at once with guessed eye poses and sends it again with real ones. A refresh rate change also re-sends it, so the PC never paces at a stale rate.
* **`am start` is only for a client that is not showing frames** (see section 5).
* **After Stop the client stays open** so the next Play is fast (about 0.5 s to the first frame). The server then marks its frames `TL_FRAME_IDLE`, and the client shows a waiting screen instead of the test pattern: a dark room fixed in the tracking space, with a faint horizon and a floor grid. The same screen shows before any video and when the PC goes quiet for 2 s. The test pattern is sent to the headset as a link check but shown there only with `test_pattern=1` in `config.txt`. The server window (both eyes and the stream rate) is hidden unless `preview=1`.
* **`android_main` can run twice in one process.** `am start` on a running client made Horizon OS recreate the activity in the same process. A second network thread then took over the shared socket while the first kept reading video: video arrived, but nothing from the headset reached the PC (no tracking in Unity). The network thread now starts once per process, and the decoder forgets GL objects from the old EGL context. As a safety net the server restarts a client that is connected but silent for 3 s (it answers pings twice a second whatever it shows), and logs a `stream:` line every 5 s with the bitrate and the number of messages that came back.
* **The Quest reports 144 or 90 Hz for a moment at startup** before it settles at 72 Hz. Pacing follows the latest HELLO or REFRESH.
* **The adb daemon outlives the server and keeps the handles it inherits.** Up to 0.3.4 that included the listening socket and `server.log`, so after an update the next server could not listen and nothing linked. `adb_spawn` now passes on only its own pipes. A server that finds the port held by a process that no longer exists stops the adb daemon once and listens again; a port held by a running program is left alone.
* **Play looks fine with no headset.** Unity runs either way, so a missing USB permission looked like a TengilLink fault, and the log kept only the first adb error. The server now logs every change and writes what to do to `headset.txt`, and the editor script shows it in the Console during Play.
* **A package update without C# changes reloads no scripts.** With domain reload off for Play, a path kept in a static field went on starting the old version until the editor restarted, so the editor script looks the version up on every Play.

Test tools: `tools/xrtest.ps1` (fake Unity: `-Cycles`, `-Seconds`, `-Api11`, `-NoAdb` keeps tests away from the headset), `build/nettest.exe` (fake headset), `tools/soak.ps1` (sleep, Play, check, repeated). The server writes `%LOCALAPPDATA%\TengilLink\server.log`, including a latency breakdown every 5 s and one summary line per Play. `config.txt` in the same folder holds `boundary_off`, `prox_override`, `bitrate_mbps` and `adb`. A packaged app (such as the Claude desktop app) sees a private copy of `%LOCALAPPDATA%`; `tools/logs.ps1` run from a normal terminal copies the real logs to `build/logs`, and `tools/questlog.ps1` saves the headset's log there.

## 10. Unity package (distribution to other Tengil developers)

`Unity/` in this repository is the package `com.cortopia.tengillink`. A project pins a release tag in `Packages/manifest.json`:
`"com.cortopia.tengillink": "https://github.com/CortopiaStudios/TengilLink.git?path=/Unity#v0.3.1"`.

* **Contents:** an editor-only assembly with one script (`Editor/TengilLink.cs`), and `Bin~` with the release build (`tlrt.dll`, `tlrt.json`, `tlserver.exe`, `tengillink.apk`; about 3 MB). Unity does not import `~` folders, and nothing reaches player builds.
* **Opt-in per user and machine:** *Tools > TengilLink > Use for Play Mode* (EditorPrefs, off by default). When on, the script copies `Bin~` to `%LOCALAPPDATA%\TengilLink\bin\<version>` (a package update never has to replace a DLL the editor holds), sets the OpenXR selector's variables and `XR_RUNTIME_JSON` to that copy on load and before every Play, and passes Unity's own adb to the server (`TL_ADB`). Off clears them again, so play mode returns to the system runtime. `tools/unity.ps1` sets `TL_DEV=1`, which makes the package stand aside for dev builds.
* **One version for everything:** `common/tl_version.h`. The runtime reports it to OpenXR and replaces a running server of another version. The headset app gets it as its versionCode, and the server installs the bundled app (`adb install -r -d`, uninstalling first if the signature differs) whenever the headset has another version code. It checks when it finds the headset and on every Play, except when the connected app already reported this version in its HELLO, so a normal Play costs no adb call (a missing app is reinstalled during Play, about 2.5 s).
* **Signing:** the headset app is signed with `quest/debug.keystore`, committed on purpose, so release builds can be made on any machine and always update each other. It must never sign anything other than TengilLink.
* **Release:** raise `TL_VERSION` and `TL_VERSION_CODE`, run `tools/package.ps1` (builds everything, fills `Bin~`, sets the version in `package.json`), commit, tag `v<version>`, push. `tools/xrtest.ps1 -Package` tests the release build against the headset.
* **Encoders:** the server picks the encoder by the GPU's vendor: AMF on AMD (`srv_encode.cpp`), NVENC on NVIDIA (`srv_nvenc.cpp`, NVENC API 12.1, driver 531.61 or newer). Both encode HEVC with the same settings (P1 / ultra-low-latency, CBR, one-frame VBV, no B-frames, infinite GOP, headers on IDR, BT.709 limited range). NVENC takes the RGBA texture directly and converts to YUV itself. Other GPUs (Intel) get a clear log line and no stream.
* **NVENC is not yet tested on hardware** (compiled only; this PC is AMD-only). First run on an NVIDIA PC: check `server.log` for `encoder: NVENC HEVC`, the picture, colors against an AMD PC (NVENC does the RGB to YUV conversion), and the encode time in the latency line.

