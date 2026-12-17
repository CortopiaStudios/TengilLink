// tlserver.exe: owns the shared slots, the preview window, and (from M2 on) the headset connection.

#include "srv.h"
#include "srv_net.h"
#include "srv_encode.h"
#include <stdarg.h>
#include <stdlib.h>
#include <share.h>
#include <timeapi.h>

Server S;

static FILE *g_log;
static bool g_console;

void srv_log(const char *fmt, ...)
{
    char line[1024];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list args;
    va_start(args, fmt);
    vsnprintf(line + n, sizeof(line) - n - 2, fmt, args);
    va_end(args);
    strcat(line, "\n");
    OutputDebugStringA(line);
    if (g_log) { fputs(line, g_log); fflush(g_log); }
    if (g_console) { fputs(line, stdout); fflush(stdout); }
}

void srv_data_path(char *out, const char *file)
{
    DWORD len = GetEnvironmentVariableA("LOCALAPPDATA", out, MAX_PATH);
    if (!len || len > MAX_PATH - 64) { strcpy(out, file); return; }
    strcat(out, "\\TengilLink");
    CreateDirectoryA(out, NULL);
    strcat(out, "\\");
    strcat(out, file);
}

void srv_log_open(void)
{
    if (g_log) return;
    char path[MAX_PATH];
    srv_data_path(path, "server.log");
    g_log = _fsopen(path, "a", _SH_DENYWR);
}

// headset.txt: what keeps Play from reaching the headset, empty when nothing does. The editor script
// (Unity\Editor\TengilLink.cs) shows it in the Console.
void srv_problem(const char *text)
{
    static char shown[512] = "?";
    if (!strcmp(text, shown)) return;
    snprintf(shown, sizeof(shown), "%s", text);
    char path[MAX_PATH];
    srv_data_path(path, "headset.txt");
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

// --- config ------------------------------------------------------------------------

#define CONFIG_BOUNDARY "# boundary_off=1 turns the headset's boundary off during Play: no passthrough when the headset is put on,\n" \
                        "# and NO WARNING before walking into walls or furniture. It comes back on Stop.\n" \
                        "boundary_off=0\n"

// Called when the server starts, and on every Play for the headset settings (boundary_off, prox_override).
void config_load(bool starting)
{
    S.boundary_off = S.prox_override = false;
    if (starting) S.bitrate = 100000000;
    char path[MAX_PATH], line[512];
    srv_data_path(path, "config.txt");
    FILE *f = fopen(path, "r");
    if (!f) {
        f = fopen(path, "w");  // write the defaults once so the file is easy to find and edit
        if (f) {
            fputs("# TengilLink server settings. boundary_off and prox_override are read on every Play,\n"
                  "# the others when tlserver starts: end it in Task Manager after editing (Play starts it again).\n"
                  CONFIG_BOUNDARY
                  "# prox_override=1 keeps the headset display on when nobody wears it (undocumented Meta broadcast).\n"
                  "prox_override=0\n"
                  "bitrate_mbps=100\n"
                  "# preview=1 shows a window with both eyes; test_pattern=1 shows the link test pattern in the headset\n"
                  "preview=0\n"
                  "test_pattern=0\n"
                  "# adb=C:\\path\\to\\adb.exe\n", f);
            fclose(f);
        }
        return;
    }
    bool has_boundary = false;
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq = 0;
        char *value = eq + 1;
        value[strcspn(value, "\r\n")] = 0;
        if (!strcmp(line, "prox_override")) S.prox_override = atoi(value) != 0;
        else if (!strcmp(line, "boundary_off")) { S.boundary_off = atoi(value) != 0; has_boundary = true; }
        else if (!starting) continue;
        else if (!strcmp(line, "bitrate_mbps") && atoi(value) > 0) S.bitrate = (uint32_t)atoi(value) * 1000000u;
        else if (!strcmp(line, "adb")) snprintf(S.adb_path, sizeof(S.adb_path), "%s", value);
        else if (!strcmp(line, "preview")) S.preview = atoi(value) != 0;
        else if (!strcmp(line, "test_pattern")) S.test_pattern = atoi(value) != 0;
        else if (!strcmp(line, "test_pad_kb")) S.test_pad = (uint32_t)atoi(value) * 1024u;
    }
    fclose(f);
    if (!has_boundary && (f = fopen(path, "a")) != NULL) {  // a file from before this setting: show it there
        fputs("\n" CONFIG_BOUNDARY, f);
        fclose(f);
    }
    srv_log("config: boundary_off=%d, prox_override=%d, bitrate %u Mbps, preview %d, test_pattern %d%s", S.boundary_off, S.prox_override, S.bitrate / 1000000, S.preview, S.test_pattern, S.test_pad ? ", test padding on" : "");
}

// --- headset description cache -------------------------------------------------

static void hmd_load(void)
{
    S.hmd = tl_hmd_default();
    char path[MAX_PATH];
    srv_data_path(path, "hmd.bin");
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint32_t version = 0;
    tl_hmd h;
    if (fread(&version, 4, 1, f) == 1 && version == TL_PROTO_VERSION && fread(&h, sizeof(h), 1, f) == 1 && h.eye_width) S.hmd = h;
    fclose(f);
}

void srv_hmd_store(const tl_hmd *h)
{
    S.hmd = *h;
    tl_seq_write_begin(&S.shm->hmd_seq);
    S.shm->hmd = *h;
    tl_seq_write_end(&S.shm->hmd_seq);
    char path[MAX_PATH];
    srv_data_path(path, "hmd.bin");
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t version = TL_PROTO_VERSION;
    fwrite(&version, 4, 1, f);
    fwrite(h, sizeof(*h), 1, f);
    fclose(f);
}

// --- D3D11 and the shared slots ------------------------------------------------

static bool d3d_init(void)
{
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&S.factory)))) return false;
    IDXGIFactory6 *f6 = NULL;
    if (FAILED(S.factory->QueryInterface(IID_PPV_ARGS(&f6)))) return false;
    HRESULT hr = f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&S.adapter));
    f6->Release();
    if (FAILED(hr)) return false;
    DXGI_ADAPTER_DESC1 desc;
    S.adapter->GetDesc1(&desc);
    srv_log("adapter: %ls", desc.Description);

    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1 };
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    hr = D3D11CreateDevice(S.adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                           levels, 1, D3D11_SDK_VERSION, &dev, NULL, &ctx);
    if (FAILED(hr)) { srv_log("D3D11CreateDevice failed 0x%08lx", hr); return false; }
    dev->QueryInterface(IID_PPV_ARGS(&S.dev));
    ctx->QueryInterface(IID_PPV_ARGS(&S.ctx));
    dev->Release();
    ctx->Release();
    if (!S.dev || !S.ctx) { srv_log("D3D11.4 is not available"); return false; }
    ID3D10Multithread *mt = NULL;
    if (SUCCEEDED(S.dev->QueryInterface(IID_PPV_ARGS(&mt)))) { mt->SetMultithreadProtected(TRUE); mt->Release(); }
    InitializeCriticalSection(&S.gpu_lock);
    S.shm->adapter_luid = desc.AdapterLuid;
    return true;
}

static void slots_destroy(void)
{
    for (uint32_t i = 0; i < TL_SLOT_COUNT; i++) {
        REL(S.slot[i]);
        if (S.slot_handle[i]) CloseHandle(S.slot_handle[i]);
        S.slot_handle[i] = NULL;
    }
    REL(S.fence);
    if (S.fence_handle) CloseHandle(S.fence_handle);
    S.fence_handle = NULL;
    REL(S.frame_rtv);
    REL(S.frame);
}

static bool slots_create(uint32_t eye_w, uint32_t eye_h)
{
    slots_destroy();
    LONG gen = S.generation + 1;
    uint32_t w = eye_w * 2, h = eye_h;

    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = TL_SLOT_FORMAT;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    wchar_t name[64];
    for (uint32_t i = 0; i < TL_SLOT_COUNT; i++) {
        if (FAILED(S.dev->CreateTexture2D(&d, NULL, &S.slot[i]))) { srv_log("slot texture failed"); return false; }
        IDXGIResource1 *r = NULL;
        S.slot[i]->QueryInterface(IID_PPV_ARGS(&r));
        swprintf(name, 64, TL_SLOT_NAME, (unsigned)gen, i);
        HRESULT hr = r->CreateSharedHandle(NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, name, &S.slot_handle[i]);
        r->Release();
        if (FAILED(hr)) { srv_log("CreateSharedHandle(slot) failed 0x%08lx", hr); return false; }
    }
    if (FAILED(S.dev->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&S.fence)))) { srv_log("fence failed"); return false; }
    swprintf(name, 64, TL_FENCE_NAME, (unsigned)gen);
    HRESULT hr = S.fence->CreateSharedHandle(NULL, GENERIC_ALL, name, &S.fence_handle);
    if (FAILED(hr)) { srv_log("CreateSharedHandle(fence) failed 0x%08lx", hr); return false; }

    d.MiscFlags = 0;
    if (FAILED(S.dev->CreateTexture2D(&d, NULL, &S.frame))) return false;
    if (FAILED(S.dev->CreateRenderTargetView(S.frame, NULL, &S.frame_rtv))) return false;

    S.slot_w = w;
    S.slot_h = h;
    S.shm->slot_width = w;
    S.shm->slot_height = h;
    MemoryBarrier();
    S.generation = gen;
    InterlockedExchange(&S.shm->generation, gen);
    srv_log("slots: generation %ld, %ux%u", gen, w, h);
    return true;
}

// --- test pattern ----------------------------------------------------------------

// Color bars per eye, an eye marker, and a bar that sweeps once per second. No shaders: ClearView on rectangles.
static void pattern_draw(int64_t now)
{
    float bg[4] = { 0.08f, 0.08f, 0.10f, 1 };
    S.ctx->ClearView(S.frame_rtv, bg, NULL, 0);
    static const float bars[7][4] = { { .75f, .75f, .75f, 1 }, { .75f, .75f, 0, 1 }, { 0, .75f, .75f, 1 }, { 0, .75f, 0, 1 },
                                      { .75f, 0, .75f, 1 }, { .75f, 0, 0, 1 }, { 0, 0, .75f, 1 } };
    LONG ew = (LONG)S.slot_w / 2, eh = (LONG)S.slot_h;
    for (LONG e = 0; e < 2; e++) {
        LONG x0 = e * ew;
        for (LONG b = 0; b < 7; b++) {
            D3D11_RECT r = { x0 + ew / 8 + b * (ew * 3 / 4) / 7, eh / 3, x0 + ew / 8 + (b + 1) * (ew * 3 / 4) / 7, eh * 2 / 3 };
            S.ctx->ClearView(S.frame_rtv, bars[b], &r, 1);
        }
        float marker[4] = { e == 0 ? 1.0f : 0.0f, 0, e == 1 ? 1.0f : 0.0f, 1 };
        D3D11_RECT m = { x0 + ew / 2 - ew / 16, eh / 6, x0 + ew / 2 + ew / 16, eh / 6 + ew / 8 };
        S.ctx->ClearView(S.frame_rtv, marker, &m, 1);
        LONG sweep = (LONG)((now / 1000000) % 1000) * (ew * 3 / 4) / 1000;
        float white[4] = { 1, 1, 1, 1 };
        D3D11_RECT s = { x0 + ew / 8 + sweep, eh * 2 / 3 + eh / 24, x0 + ew / 8 + sweep + ew / 60, eh * 2 / 3 + eh / 8 };
        S.ctx->ClearView(S.frame_rtv, white, &s, 1);
    }
}

// --- preview window ----------------------------------------------------------------

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_CLOSE) { S.quit = true; return 0; }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static bool preview_init(HINSTANCE inst)
{
    WNDCLASSW wc = {};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    wc.lpszClassName = L"TengilLinkPreview";
    RegisterClassW(&wc);
    RECT r = { 0, 0, 1280, (LONG)(1280ull * S.slot_h / S.slot_w) };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    S.hwnd = CreateWindowW(wc.lpszClassName, L"TengilLink", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                           r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    if (!S.hwnd) return false;

    DXGI_SWAP_CHAIN_DESC1 d = {};
    d.Width = S.slot_w;
    d.Height = S.slot_h;
    d.Format = TL_SLOT_FORMAT;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.Scaling = DXGI_SCALING_STRETCH;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    HRESULT hr = S.factory->CreateSwapChainForHwnd(S.dev, S.hwnd, &d, NULL, NULL, &S.swap);
    if (FAILED(hr)) { srv_log("CreateSwapChainForHwnd failed 0x%08lx", hr); return false; }
    S.factory->MakeWindowAssociation(S.hwnd, DXGI_MWA_NO_ALT_ENTER);
    if (S.preview) ShowWindow(S.hwnd, SW_SHOWNOACTIVATE);  // hidden otherwise: it only carries the message loop
    return true;
}

static void preview_present(void)
{
    if (!S.preview) return;
    ID3D11Texture2D *back = NULL;
    if (FAILED(S.swap->GetBuffer(0, IID_PPV_ARGS(&back)))) return;
    D3D11_TEXTURE2D_DESC d;
    back->GetDesc(&d);
    if (d.Width != S.slot_w || d.Height != S.slot_h) {
        back->Release();
        S.swap->ResizeBuffers(0, S.slot_w, S.slot_h, DXGI_FORMAT_UNKNOWN, 0);
        return;
    }
    S.ctx->CopyResource(back, S.frame);
    back->Release();
    S.swap->Present(0, 0);
}

static void update_title(int64_t now)
{
    if (now - S.stats_time < 1000000000ll) return;
    float dt = (float)(now - S.stats_time);
    S.fps = S.stats_frames * 1e9f / dt;
    S.enc_fps = S.enc_frames * 1e9f / dt;
    S.stats_frames = 0;
    S.enc_frames = 0;
    S.stats_time = now;
    wchar_t title[256];
    bool runtime = S.shm->runtime_pid != 0;
    bool playing = S.shm->session_running != 0;
    swprintf(title, 256, L"TengilLink  |  %s  |  %.1f fps  |  headset: %s, %.1f fps sent",
             !runtime ? L"no app" : playing ? L"app rendering" : L"app connected, not rendering",
             S.fps, S.shm->client_connected ? L"connected" : L"not connected", S.enc_fps);
    SetWindowTextW(S.hwnd, title);
}

// --- frames ------------------------------------------------------------------

// Takes the newest runtime frame into S.frame. Returns true if there was a new one.
static bool take_runtime_frame(void)
{
    uint64_t n = (uint64_t)S.shm->frame_seq;
    if (n == 0 || n == S.last_runtime_frame) return false;
    MemoryBarrier();
    uint32_t slot = (uint32_t)(n % TL_SLOT_COUNT);
    EnterCriticalSection(&S.gpu_lock);
    S.ctx->Wait(S.fence, n);
    S.ctx->CopyResource(S.frame, S.slot[slot]);
    LeaveCriticalSection(&S.gpu_lock);
    S.frame_info = S.shm->frames[slot];
    S.frame_serial++;
    S.last_runtime_frame = n;
    S.last_runtime_frame_time = tl_now_ns();
    return true;
}

// --- headset connection ----------------------------------------------------------

void srv_on_hello(const tl_hmd *hmd)
{
    EnterCriticalSection(&S.pending_lock);
    S.pending_hmd = *hmd;
    S.hello_pending = true;
    LeaveCriticalSection(&S.pending_lock);
}

void srv_on_tracking(const tl_tracking *t)
{
    tl_seq_write_begin(&S.shm->tracking_seq);
    S.shm->tracking = *t;
    tl_seq_write_end(&S.shm->tracking_seq);
}

// Called for every frame the headset shows. Feeds the runtime's frame pacing:
//   vsync_time/period  the headset's display clock (a shown frame's display time is a headset vsync)
//   latency_ns         from the runtime's xrWaitFrame wake to the headset showing the frame
void srv_on_stats(const tl_msg_stats *st)
{
    int64_t displayed = net_client_to_pc(st->displayed);
    int64_t received = net_client_to_pc(st->received);
    int64_t decoded = net_client_to_pc(st->decoded);
    float hz = S.hmd.refresh_current > 1 ? S.hmd.refresh_current : 72.0f;
    S.shm->vsync_period = (int64_t)(1e9 / hz);
    S.shm->vsync_time = displayed;
    S.last_stats_time = tl_now_ns();
    InterlockedCompareExchange64(&S.first_stats_time, S.last_stats_time, 0);
    InterlockedIncrement(&S.stats_count);

    EnterCriticalSection(&S.pending_lock);
    bool known = S.sent[st->frame % 64].frame == st->frame;
    int64_t wait = S.sent[st->frame % 64].wait, submit = S.sent[st->frame % 64].submit, encode = S.sent[st->frame % 64].encode;
    bool pattern = S.sent[st->frame % 64].pattern;
    LeaveCriticalSection(&S.pending_lock);
    if (!known) return;

    static int64_t sum[5], last_log;
    static uint32_t count;
    if (!pattern && wait) {
        int64_t total = displayed - wait;
        if (total > 5000000ll && total < 200000000ll) {
            int64_t cur = S.shm->latency_ns ? S.shm->latency_ns : total;
            S.shm->latency_ns = cur + (total - cur) / 16;  // smooth over ~16 frames
        }
        sum[0] += submit - wait;
    }
    sum[1] += encode - submit;
    sum[2] += received - encode;
    sum[3] += decoded - received;
    sum[4] += displayed - decoded;
    count++;
    int64_t now = tl_now_ns();
    if (now - last_log > 5000000000ll && count) {
        srv_log("latency ms (avg of %u%s): render %.1f, encode %.1f, network %.1f, decode %.1f, to display %.1f; runtime latency %.1f",
                count, pattern ? ", test pattern" : "", sum[0] / 1e6 / count, sum[1] / 1e6 / count, sum[2] / 1e6 / count,
                sum[3] / 1e6 / count, sum[4] / 1e6 / count, S.shm->latency_ns / 1e6);
        memset(sum, 0, sizeof(sum));
        count = 0;
        last_log = now;
    }
}

void srv_on_refresh(float hz)
{
    EnterCriticalSection(&S.pending_lock);
    S.pending_refresh = hz;
    LeaveCriticalSection(&S.pending_lock);
}

void srv_on_recenter(uint32_t spaces)
{
    srv_log("headset recentered:%s%s%s", spaces & TL_SPACE_LOCAL ? " LOCAL" : "", spaces & TL_SPACE_STAGE ? " STAGE" : "",
            spaces & TL_SPACE_LOCAL_FLOOR ? " LOCAL_FLOOR" : "");
    InterlockedOr(&S.shm->recentered, (LONG)spaces);
}

void srv_on_disconnect(void)
{
    S.client_ready = false;
    S.shm->client_connected = 0;
    S.shm->vsync_time = 0;
    SetEvent(S.encode_event);
}

void srv_request_idr(void)
{
    InterlockedExchange(&S.idr_request, 1);
    SetEvent(S.encode_event);
}

static bool slots_create(uint32_t eye_w, uint32_t eye_h);

// Main thread: applies what the network thread received, and forwards runtime requests to the headset.
static void headset_sync(int64_t now)
{
    EnterCriticalSection(&S.pending_lock);
    bool hello = S.hello_pending;
    tl_hmd hmd = S.pending_hmd;
    float refresh = S.pending_refresh;
    S.hello_pending = false;
    S.pending_refresh = 0;
    LeaveCriticalSection(&S.pending_lock);

    if (hello) {
        srv_log("headset: %s, %ux%u per eye, %.0f Hz, fov L %.1f/%.1f/%.1f/%.1f deg", hmd.model, hmd.eye_width, hmd.eye_height, hmd.refresh_current,
                hmd.fov[0].angleLeft * 57.2958f, hmd.fov[0].angleRight * 57.2958f, hmd.fov[0].angleUp * 57.2958f, hmd.fov[0].angleDown * 57.2958f);
        bool resize = hmd.eye_width != S.hmd.eye_width || hmd.eye_height != S.hmd.eye_height;
        srv_hmd_store(&hmd);
        if (resize) {
            EnterCriticalSection(&S.gpu_lock);
            slots_create(hmd.eye_width, hmd.eye_height);
            LeaveCriticalSection(&S.gpu_lock);
        }
        S.last_refresh_seq = S.shm->refresh_request_seq;
        S.shm->client_connected = 1;
        S.client_ready = true;
        SetEvent(S.encode_event);
    }
    if (refresh > 0 && refresh != S.hmd.refresh_current) {
        tl_hmd h = S.hmd;
        h.refresh_current = refresh;
        srv_hmd_store(&h);
        srv_log("headset refresh rate: %.1f Hz", refresh);
    }
    if (!S.client_ready) return;

    // Refresh rate requested by the app through XR_FB_display_refresh_rate.
    int64_t rseq = S.shm->refresh_request_seq;
    if (rseq != S.last_refresh_seq) {
        S.last_refresh_seq = rseq;
        tl_msg_refresh m = { S.shm->refresh_request, 0 };
        net_send(TL_MSG_REFRESH, &m, sizeof(m), NULL, 0);
    }
    // Haptics from the app.
    for (uint32_t h = 0; h < 2; h++) {
        if ((uint32_t)S.shm->haptic[h].seq == S.last_haptic_seq[h]) continue;
        tl_shm_haptic hp;
        if (!tl_seq_read(&S.shm->haptic[h].seq, &S.shm->haptic[h], &hp, sizeof(hp))) continue;
        S.last_haptic_seq[h] = (uint32_t)hp.seq;
        tl_msg_haptic m = { h, hp.amplitude, hp.frequency, 0, hp.duration_ns };
        net_send(TL_MSG_HAPTIC, &m, sizeof(m), NULL, 0);
    }
    // Clock sync: a burst right after connecting, then twice a second.
    static int64_t next_ping;
    static int burst;
    if (hello) burst = 8;
    if (now >= next_ping) {
        net_ping();
        next_ping = now + (burst > 0 ? 20000000ll : 500000000ll);
        if (burst > 0) burst--;
    }
}

// Encoder thread: encodes S.frame whenever it changes and sends it to the headset.
static DWORD WINAPI encode_thread(LPVOID)
{
    ID3D11Texture2D *src = NULL;
    uint32_t src_w = 0, src_h = 0;
    LONG64 last = 0;
    bool configured = false;
    int64_t retry_time = 0;
    float enc_hz = 0;
    while (!S.quit) {
        WaitForSingleObject(S.encode_event, 100);
        if (!S.client_ready || !net_connected()) {
            if (configured) { enc_close(); configured = false; }
            continue;
        }
        EnterCriticalSection(&S.gpu_lock);
        if (S.slot_w != src_w || S.slot_h != src_h) {
            REL(src);
            D3D11_TEXTURE2D_DESC d = {};
            d.Width = S.slot_w;
            d.Height = S.slot_h;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = TL_SLOT_FORMAT;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            if (SUCCEEDED(S.dev->CreateTexture2D(&d, NULL, &src))) { src_w = S.slot_w; src_h = S.slot_h; }
            configured = false;
        }
        LONG64 serial = S.frame_serial;
        bool fresh = src && serial != last;
        tl_frame_info info = S.frame_info;
        if (fresh) S.ctx->CopyResource(src, S.frame);
        LeaveCriticalSection(&S.gpu_lock);
        if (!src) continue;

        if (!configured) {
            int64_t now = tl_now_ns();
            if (now < retry_time) continue;
            float hz = S.hmd.refresh_current > 1 ? S.hmd.refresh_current : 72.0f;
            if (!enc_open(src_w, src_h, hz, S.bitrate)) { retry_time = now + 5000000000ll; continue; }
            enc_hz = hz;
            tl_msg_config c = { TL_CODEC_HEVC, src_w, src_h, S.bitrate, 0 };
            net_send(TL_MSG_CONFIG, &c, sizeof(c), NULL, 0);
            configured = true;
            InterlockedExchange(&S.idr_request, 1);
        }
        if (!fresh) continue;
        last = serial;
        float hz = S.hmd.refresh_current > 1 ? S.hmd.refresh_current : 72.0f;
        if (hz != enc_hz) { enc_set_fps(hz); enc_hz = hz; }  // rate control spends bitrate / fps per frame
        bool idr = InterlockedExchange(&S.idr_request, 0) != 0;
        const uint8_t *data;
        size_t size;
        if (!enc_frame(src, idr, &data, &size)) { InterlockedExchange(&S.idr_request, 1); continue; }
        info.encode_time = tl_now_ns();
        if (idr) info.flags |= TL_FRAME_IDR;
        EnterCriticalSection(&S.pending_lock);
        S.sent[info.frame % 64].frame = info.frame;
        S.sent[info.frame % 64].wait = info.wait_time;
        S.sent[info.frame % 64].submit = info.submit_time;
        S.sent[info.frame % 64].encode = info.encode_time;
        S.sent[info.frame % 64].pattern = (info.flags & TL_FRAME_PATTERN) != 0;
        LeaveCriticalSection(&S.pending_lock);
        if (S.test_pad) {  // trailing zero bytes are valid HEVC (trailing_zero_8bits), the decoder skips them
            static uint8_t *padded;
            static size_t padded_cap;
            if (padded_cap < size + S.test_pad) { free(padded); padded_cap = size + S.test_pad; padded = (uint8_t *)malloc(padded_cap); }
            memcpy(padded, data, size);
            memset(padded + size, 0, S.test_pad);
            data = padded;
            size += S.test_pad;
        }
        int64_t t0 = tl_now_ns();
        if (net_send(TL_MSG_FRAME, &info, sizeof(info), data, size)) S.enc_frames++;
        int64_t send_ns = tl_now_ns() - t0;

        // One line every 5 s about the stream, so a link problem shows even when the headset reports nothing.
        static int64_t log_time, bytes, send_max;
        static uint32_t frames, received0;
        if (!log_time) { log_time = t0; received0 = net_received(); }
        bytes += (int64_t)size;
        frames++;
        if (send_ns > send_max) send_max = send_ns;
        if (t0 - log_time >= 5000000000ll) {
            uint32_t rx = net_received();
            double secs = (t0 - log_time) / 1e9;
            srv_log("stream: %u frames, %.1f Mbps, slowest send %.1f ms; %u messages from the headset%s", frames, bytes * 8 / secs / 1e6, send_max / 1e6,
                    rx - received0, rx == received0 ? " (none: the link back is stalled)" : "");
            log_time = t0;
            bytes = send_max = 0;
            frames = 0;
            received0 = rx;
        }
    }
    enc_close();
    REL(src);
    return 0;
}

static void run(void)
{
    HANDLE waits[2] = { S.frame_event, S.quit_event };
    S.stats_time = tl_now_ns();
    while (!S.quit) {
        DWORD w = MsgWaitForMultipleObjects(2, waits, FALSE, 5, QS_ALLINPUT);
        if (w == WAIT_OBJECT_0 + 1) break;
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }

        int64_t now = tl_now_ns();
        bool fresh = take_runtime_frame();
        if (!fresh && now - S.last_runtime_frame_time > 500000000ll && now >= S.next_pattern_time) {
            // No app frames: the test pattern, at the headset's refresh rate while an app is running
            // (paused or loading), and at 10 Hz when none is, so an idle server costs next to nothing.
            float hz = S.hmd.refresh_current > 1 ? S.hmd.refresh_current : 72.0f;
            if (!S.shm->runtime_pid) hz = 10.0f;
            S.next_pattern_time = (S.next_pattern_time && now - S.next_pattern_time < 100000000ll ? S.next_pattern_time : now) + (int64_t)(1e9 / hz);
            EnterCriticalSection(&S.gpu_lock);
            pattern_draw(now);
            LeaveCriticalSection(&S.gpu_lock);
            memset(&S.frame_info, 0, sizeof(S.frame_info));
            S.frame_info.frame = ++S.pattern_frame;
            // The headset shows its waiting screen for these unless the test pattern is asked for: while
            // no app runs, and in the moment between Play and the app's first frame.
            S.frame_info.flags = TL_FRAME_PATTERN | (S.test_pattern && S.shm->runtime_pid ? 0 : TL_FRAME_IDLE);
            S.frame_info.submit_time = now;
            S.frame_info.eye_width = S.slot_w / 2;
            S.frame_info.eye_height = S.slot_h;
            S.frame_serial++;
            fresh = true;
        }
        if (fresh) {
            S.stats_frames++;
            EnterCriticalSection(&S.gpu_lock);
            preview_present();
            LeaveCriticalSection(&S.gpu_lock);
        }
        if (fresh) SetEvent(S.encode_event);
        headset_sync(now);
        update_title(now);
    }
}

// --- startup -------------------------------------------------------------------

static bool shm_create(void)
{
    S.shm_map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(tl_shared), TL_SHM_NAME);
    if (!S.shm_map) return false;
    S.shm = (tl_shared *)MapViewOfFile(S.shm_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(tl_shared));
    if (!S.shm) return false;
    memset(S.shm, 0, sizeof(*S.shm));
    S.shm->version = TL_SHM_VERSION;
    S.shm->server_pid = GetCurrentProcessId();
    S.shm->server_version = TL_VERSION_CODE;
    S.frame_event = CreateEventW(NULL, FALSE, FALSE, TL_EVENT_FRAME);
    return S.frame_event != NULL;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
    (void)prev;
    (void)show;
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        freopen("CONOUT$", "w", stdout);
        g_console = true;
    }
    if (cmd && wcsstr(cmd, L"--quit")) {
        HANDLE q = OpenEventW(EVENT_MODIFY_STATE, FALSE, TL_EVENT_QUIT);
        if (q) {
            SetEvent(q);
            CloseHandle(q);
            HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, TL_MUTEX_SERVER);
            if (m) { WaitForSingleObject(m, 5000); CloseHandle(m); }
        }
        return 0;
    }

    S.mutex = CreateMutexW(NULL, TRUE, TL_MUTEX_SERVER);
    if (!S.mutex || GetLastError() == ERROR_ALREADY_EXISTS) return 0;

    srv_log_open();
    srv_log("tlserver %s starting (pid %lu)", TL_VERSION, GetCurrentProcessId());

    S.quit_event = CreateEventW(NULL, TRUE, FALSE, TL_EVENT_QUIT);
    timeBeginPeriod(1);
    if (!shm_create()) { srv_log("shared memory failed"); return 1; }
    hmd_load();
    tl_seq_write_begin(&S.shm->hmd_seq);
    S.shm->hmd = S.hmd;
    tl_seq_write_end(&S.shm->hmd_seq);
    if (!d3d_init()) return 1;
    if (!slots_create(S.hmd.eye_width, S.hmd.eye_height)) return 1;
    MemoryBarrier();
    S.shm->magic = TL_SHM_MAGIC;  // ready
    config_load(true);
    if (!preview_init(inst)) return 1;

    InitializeCriticalSection(&S.pending_lock);
    S.encode_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE encoder = CreateThread(NULL, 0, encode_thread, NULL, 0, NULL);
    srv_problem("");
    adb_find();
    net_start();
    adb_start();

    run();
    S.quit = true;
    SetEvent(S.encode_event);
    WaitForSingleObject(encoder, 3000);
    adb_stop();

    srv_log("tlserver exiting");
    S.shm->magic = 0;
    InterlockedExchange(&S.shm->generation, 0);
    ReleaseMutex(S.mutex);
    return 0;
}
