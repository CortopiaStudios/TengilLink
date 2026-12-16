// Shared memory between the runtime (tlrt.dll, inside Unity) and the server (tlserver.exe). Windows only.
//
// The server creates the mapping and the named objects; the runtime opens them.
// Data written by one side and read by the other while it changes is protected by a seqlock.

#ifndef TL_SHARED_H
#define TL_SHARED_H

#include <windows.h>
#include <string.h>
#include "tl_proto.h"
#include "tl_version.h"

#define TL_SHM_NAME     L"Local\\TengilLink.shm"
#define TL_EVENT_FRAME  L"Local\\TengilLink.frame"   // runtime -> server: new frame in a slot
#define TL_EVENT_QUIT   L"Local\\TengilLink.quit"    // anyone -> server: exit
#define TL_MUTEX_SERVER L"Local\\TengilLink.server"  // held by the running server
#define TL_SLOT_NAME    L"TengilLink.slot.%u.%u"     // generation, index (D3D named shared handle)
#define TL_FENCE_NAME   L"TengilLink.fence.%u"       // generation

#define TL_SHM_MAGIC   0x4B4E4C54u  // "TLNK"
#define TL_SHM_VERSION 1u
#define TL_SLOT_COUNT  3u
#define TL_SLOT_FORMAT DXGI_FORMAT_R8G8B8A8_UNORM  // bytes are sRGB-encoded

typedef struct {
    volatile LONG seq;       // odd while the runtime writes
    float amplitude;
    float frequency;
    int64_t duration_ns;
} tl_shm_haptic;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t server_pid;
    uint32_t server_version;  // TL_VERSION_CODE of the server; the runtime replaces a server of another version

    // Written by the server.
    volatile LONG generation;        // bumped whenever slots and fence are recreated
    uint32_t slot_width, slot_height; // each slot holds both eyes side by side
    LUID adapter_luid;

    volatile LONG hmd_seq;
    tl_hmd hmd;

    volatile LONG tracking_seq;
    tl_tracking tracking;            // PC clock

    volatile LONG client_connected;
    volatile LONG recentered;        // TL_SPACE_* changed on the headset; the runtime takes them by setting 0
    volatile LONG64 latency_ns;      // runtime xrWaitFrame wake -> photon on the headset (smoothed)
    volatile LONG64 vsync_time;      // a client vsync in PC clock, 0 = unknown
    volatile LONG64 vsync_period;    // ns, 0 = unknown

    // Written by the runtime.
    volatile LONG runtime_pid;
    volatile LONG instance_seq;      // bumped on every xrCreateInstance
    volatile LONG session_running;
    volatile LONG refresh_request_seq;
    float refresh_request;
    uint32_t pad1;
    volatile LONG64 frame_seq;       // last frame written; it lives in slot frame_seq % TL_SLOT_COUNT
    tl_frame_info frames[TL_SLOT_COUNT];
    tl_shm_haptic haptic[2];
} tl_shared;

// --- seqlock ---------------------------------------------------------------

static inline void tl_seq_write_begin(volatile LONG *seq) { InterlockedIncrement(seq); MemoryBarrier(); }
static inline void tl_seq_write_end(volatile LONG *seq) { MemoryBarrier(); InterlockedIncrement(seq); }

// Copies size bytes from src (guarded by seq) into dst. Returns false if no consistent copy was obtained.
static inline bool tl_seq_read(volatile LONG *seq, const void *src, void *dst, size_t size)
{
    for (int attempt = 0; attempt < 1000; attempt++) {
        LONG s1 = *seq;
        if (s1 & 1) { YieldProcessor(); continue; }
        MemoryBarrier();
        memcpy(dst, src, size);
        MemoryBarrier();
        if (*seq == s1) return true;
    }
    return false;
}

// --- time ------------------------------------------------------------------

// XrTime on the PC side: QueryPerformanceCounter in nanoseconds.
static inline int64_t tl_qpc_to_ns(int64_t qpc)
{
    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    int64_t sec = qpc / freq.QuadPart;
    int64_t rem = qpc % freq.QuadPart;
    return sec * 1000000000ll + rem * 1000000000ll / freq.QuadPart;
}

static inline int64_t tl_ns_to_qpc(int64_t ns)
{
    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    int64_t sec = ns / 1000000000ll;
    int64_t rem = ns % 1000000000ll;
    return sec * freq.QuadPart + rem * freq.QuadPart / 1000000000ll;
}

static inline int64_t tl_now_ns(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return tl_qpc_to_ns(c.QuadPart);
}

// --- defaults --------------------------------------------------------------

// Quest 3 values, used until a headset has connected once.
static inline tl_hmd tl_hmd_default(void)
{
    tl_hmd h;
    memset(&h, 0, sizeof(h));
    h.eye_width = 1680;
    h.eye_height = 1760;
    h.fov[0].angleLeft = -0.9425f; h.fov[0].angleRight = 0.6981f; h.fov[0].angleUp = 0.8203f; h.fov[0].angleDown = -0.8901f;
    h.fov[1].angleLeft = -0.6981f; h.fov[1].angleRight = 0.9425f; h.fov[1].angleUp = 0.8203f; h.fov[1].angleDown = -0.8901f;
    for (int e = 0; e < 2; e++) {
        h.eye_in_head[e].orientation.w = 1.0f;
        h.eye_in_head[e].position.x = e == 0 ? -0.0315f : 0.0315f;
    }
    h.refresh_current = 72.0f;
    h.refresh_count = 4;
    h.refresh[0] = 72.0f; h.refresh[1] = 80.0f; h.refresh[2] = 90.0f; h.refresh[3] = 120.0f;
    strcpy(h.model, "Quest 3 (defaults)");
    return h;
}

#endif
