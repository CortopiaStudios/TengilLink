# Vendored dependencies

Pinned copies. They are not modified. To update one, replace the files and change the version here.

| Folder | Version | Source | License |
|---|---|---|---|
| `openxr/include/openxr/` | 1.1.65 | `https://raw.githubusercontent.com/KhronosGroup/OpenXR-SDK/release-1.1.65/include/openxr/` (`openxr.h`, `openxr_platform.h`, `openxr_platform_defines.h`, `openxr_loader_negotiation.h`) | Apache-2.0 (in the headers) |
| `openxr/include/openxr/openxr_reflection.h` | 1.1.65 | `prefab/modules/headers/include/openxr/openxr_reflection.h` from the same AAR as below | Apache-2.0 (in the header) |
| `openxr/android/arm64-v8a/libopenxr_loader.so` | 1.1.65 | `jni/arm64-v8a/libopenxr_loader.so` from Maven Central `org.khronos.openxr:openxr_loader_for_android:1.1.65` (AAR SHA-1 `b81c1049f63302428fbf473d1b310de51c32b969`, matches the published `.sha1`) | Apache-2.0 (`openxr/LICENSE`) |
| `amf/include/AMF/` | 1.5.3 | `AMF-headers-v1.5.3.tar.gz` from the `v1.5.3` release of `github.com/GPUOpen-LibrariesAndSDKs/AMF` | MIT (in the headers) |
| `nvenc/nvEncodeAPI.h` | NVENC API 12.1 (`n12.1.14.0`) | `https://raw.githubusercontent.com/FFmpeg/nv-codec-headers/n12.1.14.0/include/ffnvcodec/nvEncodeAPI.h` (needs NVIDIA driver 531.61 or newer) | MIT (in the header) |

The AMF runtime (`amfrt64.dll`) and the NVENC runtime (`nvEncodeAPI64.dll`) are not vendored. They come with the AMD and NVIDIA graphics drivers.
