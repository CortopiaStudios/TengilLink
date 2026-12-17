// tlserver.exe internals.

#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <stdint.h>
#include <stdio.h>

#include "tl_shared.h"
#include "tl_math.h"
#include "tl_proto.h"

#define REL(p) do { if (p) { (p)->Release(); (p) = NULL; } } while (0)

struct Server {
    HANDLE mutex;
    HANDLE shm_map;
    tl_shared *shm;
    HANDLE frame_event;
    HANDLE quit_event;
    volatile bool quit;

    // D3D11 on the adapter Unity renders with.
    IDXGIFactory2 *factory;
    IDXGIAdapter1 *adapter;
    ID3D11Device5 *dev;
    ID3D11DeviceContext4 *ctx;
    CRITICAL_SECTION gpu_lock;             // the immediate context is shared by the main thread and the encoder

    // Shared slots the runtime copies frames into.
    LONG generation;
    uint32_t slot_w, slot_h;
    ID3D11Texture2D *slot[TL_SLOT_COUNT];
    HANDLE slot_handle[TL_SLOT_COUNT];
    ID3D11Fence *fence;
    HANDLE fence_handle;

    // Latest frame (runtime frame or test pattern), what gets previewed and encoded.
    ID3D11Texture2D *frame;
    ID3D11RenderTargetView *frame_rtv;
    tl_frame_info frame_info;
    volatile LONG64 frame_serial;          // bumped (under gpu_lock) whenever S.frame changes
    uint64_t last_runtime_frame;
    int64_t last_runtime_frame_time;
    uint64_t pattern_frame;
    int64_t next_pattern_time;

    // Preview window.
    HWND hwnd;
    IDXGISwapChain1 *swap;

    // Stats, reset every second.
    int64_t stats_time;
    uint32_t stats_frames;
    float fps;

    tl_hmd hmd;

    // Headset connection. The network thread hands things to the main thread through these.
    CRITICAL_SECTION pending_lock;
    bool hello_pending;
    tl_hmd pending_hmd;
    float pending_refresh;                 // 0 = none
    volatile bool client_ready;            // HELLO handled, encoder may run
    volatile LONG idr_request;
    HANDLE encode_event;
    uint32_t bitrate;
    bool preview;       // config preview=1: show the window with both eyes and the stream rate
    bool test_pattern;  // config test_pattern=1: the headset shows the test pattern instead of its waiting screen
    uint32_t test_pad;  // config test_pad_kb: zero bytes appended to each frame, to load the link like real content
    float enc_fps;                         // frames sent per second, for the title
    uint32_t enc_frames;
    struct { uint64_t frame; int64_t wait, submit, encode; bool pattern; } sent[64];  // by frame % 64, under pending_lock
    volatile LONG64 last_stats_time;       // last time the headset reported showing a frame
    volatile LONG64 first_stats_time;      // first shown frame since the current Play, 0 = none yet
    volatile LONG stats_count;             // frames the headset reported showing
    int64_t last_refresh_seq;
    uint32_t last_haptic_seq[2];

    // %LOCALAPPDATA%\TengilLink\config.txt, key=value lines
    bool boundary_off;                     // turn the headset's boundary off during Play (off by default)
    bool prox_override;                    // keep the headset's display on during Play without wearing it (off by default)
    char adb_path[MAX_PATH];               // empty = TL_ADB, then Unity's bundled adb
};

extern Server S;

void srv_log_open(void);  // no-op when open; another process can block it, see net_start
void srv_log(const char *fmt, ...);
void srv_problem(const char *text);  // shown in Unity's Console during Play; "" = none
void srv_data_path(char *out, const char *file);
void config_load(bool starting);
