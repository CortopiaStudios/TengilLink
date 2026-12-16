// xrtest.exe: drives an OpenXR runtime the way Unity's OpenXR plugin does (D3D12, single-pass instanced
// swapchain, Touch bindings, refresh rate), for N create/render/destroy cycles. Stands in for pressing Play.
//
// Usage: xrtest.exe --loader <openxr_loader.dll> [--cycles N] [--seconds S] [--api11]
// The runtime is whatever the loader picks: set XR_RUNTIME_JSON to build\tlrt.json to test TengilLink.

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "tl_shared.h"

static PFN_xrGetInstanceProcAddr xrGetInstanceProcAddr_;
static XrInstance g_instance;
static bool g_api11;
static PFN_xrLocateSpaces xrLocateSpaces_;

#define FN(name) static PFN_##name name##_;
#define XR_FUNCS(X) X(xrCreateInstance) X(xrDestroyInstance) X(xrGetSystem) X(xrCreateSession) X(xrDestroySession) \
    X(xrPollEvent) X(xrBeginSession) X(xrEndSession) X(xrRequestExitSession) X(xrWaitFrame) X(xrBeginFrame) X(xrEndFrame) \
    X(xrLocateViews) X(xrEnumerateViewConfigurationViews) X(xrEnumerateSwapchainFormats) X(xrCreateSwapchain) \
    X(xrDestroySwapchain) X(xrEnumerateSwapchainImages) X(xrAcquireSwapchainImage) X(xrWaitSwapchainImage) \
    X(xrReleaseSwapchainImage) X(xrCreateReferenceSpace) X(xrDestroySpace) X(xrLocateSpace) X(xrStringToPath) \
    X(xrCreateActionSet) X(xrCreateAction) X(xrSuggestInteractionProfileBindings) X(xrAttachSessionActionSets) \
    X(xrSyncActions) X(xrGetActionStateFloat) X(xrCreateActionSpace) X(xrGetCurrentInteractionProfile) \
    X(xrPathToString) X(xrResultToString) X(xrGetD3D12GraphicsRequirementsKHR) X(xrEnumerateDisplayRefreshRatesFB) \
    X(xrRequestDisplayRefreshRateFB) X(xrGetInstanceProperties) X(xrApplyHapticFeedback)
XR_FUNCS(FN)

static bool load(const char *name, PFN_xrVoidFunction *fn)
{
    return XR_SUCCEEDED(xrGetInstanceProcAddr_(g_instance, name, fn)) && *fn;
}

static const char *res(XrResult r)
{
    static char buf[XR_MAX_RESULT_STRING_SIZE];
    if (g_instance && xrResultToString_) xrResultToString_(g_instance, r, buf);
    else snprintf(buf, sizeof(buf), "%d", r);
    return buf;
}

#define CHECK(call) do { XrResult r_ = (call); if (XR_FAILED(r_)) { printf("  FAIL %s -> %s (line %d)\n", #call, res(r_), __LINE__); return false; } } while (0)

static XrPath path(const char *s) { XrPath p = 0; xrStringToPath_(g_instance, s, &p); return p; }

struct Gpu {
    ID3D12Device *dev;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    UINT64 fence_value;
    HANDLE event;
    ID3D12DescriptorHeap *rtv_heap;
    UINT rtv_size;
};

static void gpu_release(Gpu *g)
{
    if (g->queue && g->fence) {
        g->queue->Signal(g->fence, ++g->fence_value);
        if (g->fence->GetCompletedValue() < g->fence_value) { g->fence->SetEventOnCompletion(g->fence_value, g->event); WaitForSingleObject(g->event, 2000); }
    }
    if (g->rtv_heap) g->rtv_heap->Release();
    if (g->list) g->list->Release();
    if (g->alloc) g->alloc->Release();
    if (g->fence) g->fence->Release();
    if (g->queue) g->queue->Release();
    if (g->dev) g->dev->Release();
    if (g->event) CloseHandle(g->event);
    memset(g, 0, sizeof(*g));
}

static bool gpu_init(Gpu *g, LUID luid)
{
    IDXGIFactory4 *f = NULL;
    CreateDXGIFactory2(0, IID_PPV_ARGS(&f));
    IDXGIAdapter1 *a = NULL;
    if (FAILED(f->EnumAdapterByLuid(luid, IID_PPV_ARGS(&a)))) { printf("  FAIL adapter LUID not found\n"); f->Release(); return false; }
    HRESULT hr = D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g->dev));
    a->Release();
    f->Release();
    if (FAILED(hr)) { printf("  FAIL D3D12CreateDevice 0x%08lx\n", hr); return false; }
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    g->dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g->queue));
    g->dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g->alloc));
    g->dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g->alloc, NULL, IID_PPV_ARGS(&g->list));
    g->list->Close();
    g->dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g->fence));
    g->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 16;
    g->dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g->rtv_heap));
    g->rtv_size = g->dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return g->queue && g->list && g->fence && g->rtv_heap;
}

struct Result { int frames; double seconds; bool profile_ok; bool refresh_ok; float trigger_max; int haptics; int recenters[3]; float recenter_err; };

static bool cycle(int index, double seconds, Result *out)
{
    memset(out, 0, sizeof(*out));
    const char *exts[] = { XR_KHR_D3D12_ENABLE_EXTENSION_NAME, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME,
                           XR_META_TOUCH_CONTROLLER_PLUS_EXTENSION_NAME, XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME };
    XrInstanceCreateInfo ici = { XR_TYPE_INSTANCE_CREATE_INFO };
    strcpy(ici.applicationInfo.applicationName, "xrtest");
    strcpy(ici.applicationInfo.engineName, "xrtest");
    ici.applicationInfo.apiVersion = g_api11 ? XR_MAKE_VERSION(1, 1, 0) : XR_MAKE_VERSION(1, 0, 0);
    ici.enabledExtensionCount = 4;
    ici.enabledExtensionNames = exts;
    g_instance = XR_NULL_HANDLE;
    PFN_xrCreateInstance create = NULL;
    xrGetInstanceProcAddr_(XR_NULL_HANDLE, "xrCreateInstance", (PFN_xrVoidFunction *)&create);
    XrResult cr = create(&ici, &g_instance);
    if (XR_FAILED(cr)) { printf("  FAIL xrCreateInstance -> %d\n", cr); return false; }
#define LOAD(name) if (!load(#name, (PFN_xrVoidFunction *)&name##_)) { printf("  FAIL missing %s\n", #name); return false; }
    XR_FUNCS(LOAD)
    if (g_api11) LOAD(xrLocateSpaces)

    if (index == 0) {
        XrInstanceProperties ip = { XR_TYPE_INSTANCE_PROPERTIES };
        xrGetInstanceProperties_(g_instance, &ip);
        printf("runtime: %s %u.%u.%u\n", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion), XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));
    }

    XrSystemGetInfo sgi = { XR_TYPE_SYSTEM_GET_INFO };
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId sys;
    CHECK(xrGetSystem_(g_instance, &sgi, &sys));
    XrGraphicsRequirementsD3D12KHR req = { XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR };
    CHECK(xrGetD3D12GraphicsRequirementsKHR_(g_instance, sys, &req));
    Gpu gpu = {};
    if (!gpu_init(&gpu, req.adapterLuid)) return false;

    XrGraphicsBindingD3D12KHR binding = { XR_TYPE_GRAPHICS_BINDING_D3D12_KHR };
    binding.device = gpu.dev;
    binding.queue = gpu.queue;
    XrSessionCreateInfo sci = { XR_TYPE_SESSION_CREATE_INFO };
    sci.next = &binding;
    sci.systemId = sys;
    XrSession session;
    CHECK(xrCreateSession_(g_instance, &sci, &session));

    XrReferenceSpaceCreateInfo rsci = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    rsci.poseInReferenceSpace.orientation.w = 1;
    XrSpace stage, view, local;
    CHECK(xrCreateReferenceSpace_(session, &rsci, &stage));
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    CHECK(xrCreateReferenceSpace_(session, &rsci, &view));
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    CHECK(xrCreateReferenceSpace_(session, &rsci, &local));
    XrSpace floor_space = XR_NULL_HANDLE;
    if (g_api11) {
        rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR;
        CHECK(xrCreateReferenceSpace_(session, &rsci, &floor_space));
    }

    XrViewConfigurationView vcv[2] = { { XR_TYPE_VIEW_CONFIGURATION_VIEW }, { XR_TYPE_VIEW_CONFIGURATION_VIEW } };
    uint32_t nv = 0;
    CHECK(xrEnumerateViewConfigurationViews_(g_instance, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &nv, vcv));
    uint32_t w = vcv[0].recommendedImageRectWidth, h = vcv[0].recommendedImageRectHeight;

    int64_t formats[32];
    uint32_t nf = 0;
    CHECK(xrEnumerateSwapchainFormats_(session, 32, &nf, formats));
    XrSwapchainCreateInfo swci = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
    swci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    swci.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    swci.sampleCount = 1;
    swci.width = w;
    swci.height = h;
    swci.faceCount = 1;
    swci.arraySize = 2;
    swci.mipCount = 1;
    XrSwapchain sc;
    CHECK(xrCreateSwapchain_(session, &swci, &sc));
    XrSwapchainImageD3D12KHR images[4] = {};
    for (auto &i : images) i.type = XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR;
    uint32_t ni = 0;
    CHECK(xrEnumerateSwapchainImages_(sc, 4, &ni, (XrSwapchainImageBaseHeader *)images));
    for (uint32_t i = 0; i < ni; i++) {
        for (UINT e = 0; e < 2; e++) {
            D3D12_RENDER_TARGET_VIEW_DESC rd = {};
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            rd.Texture2DArray.FirstArraySlice = e;
            rd.Texture2DArray.ArraySize = 1;
            D3D12_CPU_DESCRIPTOR_HANDLE hnd = gpu.rtv_heap->GetCPUDescriptorHandleForHeapStart();
            hnd.ptr += (i * 2 + e) * gpu.rtv_size;
            gpu.dev->CreateRenderTargetView(images[i].texture, &rd, hnd);
        }
    }

    // Actions, as Unity creates them: one set, per-hand subaction paths, Touch + Touch Plus bindings.
    XrActionSetCreateInfo asci = { XR_TYPE_ACTION_SET_CREATE_INFO };
    strcpy(asci.actionSetName, "xrtest");
    strcpy(asci.localizedActionSetName, "xrtest");
    XrActionSet set;
    CHECK(xrCreateActionSet_(g_instance, &asci, &set));
    XrPath hands[2] = { path("/user/hand/left"), path("/user/hand/right") };
    XrActionCreateInfo aci = { XR_TYPE_ACTION_CREATE_INFO };
    aci.countSubactionPaths = 2;
    aci.subactionPaths = hands;
    XrAction trigger, grip, haptic;
    aci.actionType = XR_ACTION_TYPE_FLOAT_INPUT; strcpy(aci.actionName, "trigger"); strcpy(aci.localizedActionName, "Trigger");
    CHECK(xrCreateAction_(set, &aci, &trigger));
    aci.actionType = XR_ACTION_TYPE_POSE_INPUT; strcpy(aci.actionName, "grip"); strcpy(aci.localizedActionName, "Grip");
    CHECK(xrCreateAction_(set, &aci, &grip));
    aci.actionType = XR_ACTION_TYPE_VIBRATION_OUTPUT; strcpy(aci.actionName, "haptic"); strcpy(aci.localizedActionName, "Haptic");
    CHECK(xrCreateAction_(set, &aci, &haptic));
    const char *profiles[] = { "/interaction_profiles/oculus/touch_controller", "/interaction_profiles/meta/touch_controller_plus" };
    for (const char *p : profiles) {
        XrActionSuggestedBinding b[] = {
            { trigger, path("/user/hand/left/input/trigger/value") }, { trigger, path("/user/hand/right/input/trigger/value") },
            { grip, path("/user/hand/left/input/grip/pose") }, { grip, path("/user/hand/right/input/grip/pose") },
            { haptic, path("/user/hand/left/output/haptic") }, { haptic, path("/user/hand/right/output/haptic") },
        };
        XrInteractionProfileSuggestedBinding sb = { XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING };
        sb.interactionProfile = path(p);
        sb.countSuggestedBindings = 6;
        sb.suggestedBindings = b;
        CHECK(xrSuggestInteractionProfileBindings_(g_instance, &sb));
    }
    XrSessionActionSetsAttachInfo att = { XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO };
    att.countActionSets = 1;
    att.actionSets = &set;
    CHECK(xrAttachSessionActionSets_(session, &att));
    XrActionSpaceCreateInfo aspi = { XR_TYPE_ACTION_SPACE_CREATE_INFO };
    aspi.action = grip;
    aspi.subactionPath = hands[0];
    aspi.poseInActionSpace.orientation.w = 1;
    XrSpace grip_left;
    CHECK(xrCreateActionSpace_(session, &aspi, &grip_left));

    float rates[8];
    uint32_t nr = 0;
    CHECK(xrEnumerateDisplayRefreshRatesFB_(session, 8, &nr, rates));
    CHECK(xrRequestDisplayRefreshRateFB_(session, 72.0f));
    out->refresh_ok = nr > 0;

    bool running = false, done = false, exit_requested = false;
    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    int64_t first_display = 0, last_display = 0;
    while (!done) {
        XrEventDataBuffer ev = { XR_TYPE_EVENT_DATA_BUFFER };
        while (xrPollEvent_(g_instance, &ev) == XR_SUCCESS) {
            if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                XrSessionState st = ((XrEventDataSessionStateChanged *)&ev)->state;
                if (st == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo sbi = { XR_TYPE_SESSION_BEGIN_INFO };
                    sbi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    CHECK(xrBeginSession_(session, &sbi));
                    running = true;
                    QueryPerformanceCounter(&t0);
                } else if (st == XR_SESSION_STATE_STOPPING) {
                    CHECK(xrEndSession_(session));
                    running = false;
                } else if (st == XR_SESSION_STATE_EXITING) {
                    done = true;
                }
            } else if (ev.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
                XrInteractionProfileState ps = { XR_TYPE_INTERACTION_PROFILE_STATE };
                CHECK(xrGetCurrentInteractionProfile_(session, hands[0], &ps));
                char name[256] = "";
                uint32_t n = 0;
                if (ps.interactionProfile) xrPathToString_(g_instance, ps.interactionProfile, sizeof(name), &n, name);
                out->profile_ok = strstr(name, "touch") != NULL;
                if (index == 0) printf("interaction profile: %s\n", name);
            } else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
                // The head must now be at the LOCAL origin (horizontally; nettest moves it 1 m per second).
                const XrEventDataReferenceSpaceChangePending *e = (const XrEventDataReferenceSpaceChangePending *)&ev;
                out->recenters[e->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL ? 0 : e->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_STAGE ? 1 : 2]++;
                XrSpaceLocation at = { XR_TYPE_SPACE_LOCATION };
                CHECK(xrLocateSpace_(view, local, e->changeTime, &at));
                float d = sqrtf(at.pose.position.x * at.pose.position.x + at.pose.position.z * at.pose.position.z);
                if (d > out->recenter_err) out->recenter_err = d;
            }
            ev.type = XR_TYPE_EVENT_DATA_BUFFER;
        }
        if (!running) { Sleep(1); continue; }

        XrFrameState fs = { XR_TYPE_FRAME_STATE };
        CHECK(xrWaitFrame_(session, NULL, &fs));
        CHECK(xrBeginFrame_(session, NULL));
        if (!first_display) first_display = fs.predictedDisplayTime;
        last_display = fs.predictedDisplayTime;

        XrActiveActionSet active = { set, XR_NULL_PATH };
        XrActionsSyncInfo sync = { XR_TYPE_ACTIONS_SYNC_INFO };
        sync.countActiveActionSets = 1;
        sync.activeActionSets = &active;
        CHECK(xrSyncActions_(session, &sync));
        XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
        gi.action = trigger;
        XrActionStateFloat fst = { XR_TYPE_ACTION_STATE_FLOAT };
        CHECK(xrGetActionStateFloat_(session, &gi, &fst));
        if (fst.isActive && fst.currentState > out->trigger_max) out->trigger_max = fst.currentState;
        if (out->frames % 36 == 0) {  // a short pulse on the right hand twice a second
            XrHapticActionInfo hi = { XR_TYPE_HAPTIC_ACTION_INFO };
            hi.action = haptic;
            hi.subactionPath = hands[1];
            XrHapticVibration v = { XR_TYPE_HAPTIC_VIBRATION };
            v.amplitude = 0.5f;
            v.duration = 20000000;
            v.frequency = XR_FREQUENCY_UNSPECIFIED;
            CHECK(xrApplyHapticFeedback_(session, &hi, (const XrHapticBaseHeader *)&v));
            out->haptics++;
        }
        XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
        CHECK(xrLocateSpace_(grip_left, stage, fs.predictedDisplayTime, &loc));
        if (g_api11) {
            XrSpace both[2] = { view, floor_space };
            XrSpaceLocationData ld[2];
            XrSpacesLocateInfo sli = { XR_TYPE_SPACES_LOCATE_INFO };
            sli.baseSpace = stage;
            sli.time = fs.predictedDisplayTime;
            sli.spaceCount = 2;
            sli.spaces = both;
            XrSpaceLocations sl = { XR_TYPE_SPACE_LOCATIONS };
            sl.locationCount = 2;
            sl.locations = ld;
            CHECK(xrLocateSpaces_(session, &sli, &sl));
        }

        XrView views[2] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
        XrViewState vs = { XR_TYPE_VIEW_STATE };
        XrViewLocateInfo vli = { XR_TYPE_VIEW_LOCATE_INFO };
        vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        vli.displayTime = fs.predictedDisplayTime;
        vli.space = stage;
        CHECK(xrLocateViews_(session, &vli, &vs, 2, &nv, views));

        uint32_t idx;
        CHECK(xrAcquireSwapchainImage_(sc, NULL, &idx));
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        CHECK(xrWaitSwapchainImage_(sc, &wi));
        gpu.alloc->Reset();
        gpu.list->Reset(gpu.alloc, NULL);
        float pulse = 0.5f + 0.5f * sinf((float)out->frames * 0.1f);
        for (UINT e = 0; e < 2; e++) {
            D3D12_CPU_DESCRIPTOR_HANDLE hnd = gpu.rtv_heap->GetCPUDescriptorHandleForHeapStart();
            hnd.ptr += (idx * 2 + e) * gpu.rtv_size;
            float color[4] = { e == 0 ? pulse : 0.1f, 0.2f, e == 1 ? pulse : 0.1f, 1 };
            gpu.list->ClearRenderTargetView(hnd, color, 0, NULL);
        }
        gpu.list->Close();
        ID3D12CommandList *lists[] = { gpu.list };
        gpu.queue->ExecuteCommandLists(1, lists);
        CHECK(xrReleaseSwapchainImage_(sc, NULL));

        XrCompositionLayerProjectionView pv[2] = { { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW }, { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW } };
        for (int e = 0; e < 2; e++) {
            pv[e].pose = views[e].pose;
            pv[e].fov = views[e].fov;
            pv[e].subImage.swapchain = sc;
            pv[e].subImage.imageRect.extent = { (int32_t)w, (int32_t)h };
            pv[e].subImage.imageArrayIndex = e;
        }
        XrCompositionLayerProjection layer = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
        layer.space = stage;
        layer.viewCount = 2;
        layer.views = pv;
        const XrCompositionLayerBaseHeader *layers[] = { (XrCompositionLayerBaseHeader *)&layer };
        XrFrameEndInfo fei = { XR_TYPE_FRAME_END_INFO };
        fei.displayTime = fs.predictedDisplayTime;
        fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        fei.layerCount = 1;
        fei.layers = layers;
        CHECK(xrEndFrame_(session, &fei));

        // Wait for the GPU each frame (keeps the test simple).
        gpu.queue->Signal(gpu.fence, ++gpu.fence_value);
        if (gpu.fence->GetCompletedValue() < gpu.fence_value) { gpu.fence->SetEventOnCompletion(gpu.fence_value, gpu.event); WaitForSingleObject(gpu.event, 2000); }
        out->frames++;

        QueryPerformanceCounter(&t1);
        out->seconds = (double)(t1.QuadPart - t0.QuadPart) / freq.QuadPart;
        if (!exit_requested && out->seconds >= seconds) {
            CHECK(xrRequestExitSession_(session));
            exit_requested = true;
        }
    }
    (void)first_display;
    (void)last_display;

    xrDestroySpace_(grip_left);
    xrDestroySwapchain_(sc);
    xrDestroySpace_(view);
    xrDestroySpace_(local);
    if (floor_space) xrDestroySpace_(floor_space);
    xrDestroySpace_(stage);
    CHECK(xrDestroySession_(session));
    gpu_release(&gpu);
    CHECK(xrDestroyInstance_(g_instance));
    g_instance = XR_NULL_HANDLE;
    return true;
}

int main(int argc, char **argv)
{
    const char *loader = NULL;
    int cycles = 20;
    double seconds = 2.0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--loader") && i + 1 < argc) loader = argv[++i];
        else if (!strcmp(argv[i], "--cycles") && i + 1 < argc) cycles = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--api11")) g_api11 = true;
    }
    if (!loader) { printf("usage: xrtest --loader <openxr_loader.dll> [--cycles N] [--seconds S]\n"); return 2; }
    HMODULE lib = LoadLibraryA(loader);
    if (!lib) { printf("cannot load %s\n", loader); return 2; }
    xrGetInstanceProcAddr_ = (PFN_xrGetInstanceProcAddr)GetProcAddress(lib, "xrGetInstanceProcAddr");
    if (!xrGetInstanceProcAddr_) { printf("no xrGetInstanceProcAddr in loader\n"); return 2; }

    // Count frames the server receives, if it runs.
    HANDLE map = NULL;
    tl_shared *shm = NULL;
    LONG64 seq0 = 0;

    int failures = 0;
    for (int c = 0; c < cycles; c++) {
        Result r = {};
        if (!shm && (map = OpenFileMappingW(FILE_MAP_READ, FALSE, TL_SHM_NAME)) != NULL) {
            shm = (tl_shared *)MapViewOfFile(map, FILE_MAP_READ, 0, 0, sizeof(tl_shared));
            if (shm) seq0 = shm->frame_seq;
        }
        LONG64 before = shm ? shm->frame_seq : 0;
        bool ok = cycle(c, seconds, &r);
        LONG64 after = shm ? shm->frame_seq : 0;
        if (!ok) failures++;
        printf("cycle %2d: %s  %d frames in %.2f s (%.1f fps), server got %lld, profile %s, refresh %s, trigger max %.2f, %d haptics sent\n", c + 1, ok ? "ok  " : "FAIL",
               r.frames, r.seconds, r.seconds > 0 ? r.frames / r.seconds : 0.0, (long long)(after - before),
               r.profile_ok ? "ok" : "missing", r.refresh_ok ? "ok" : "missing", r.trigger_max, r.haptics);
        if (r.recenters[0] + r.recenters[1] + r.recenters[2])
            printf("          recentered: LOCAL %d, STAGE %d, LOCAL_FLOOR %d, head at most %.0f mm from the new origin\n",
                   r.recenters[0], r.recenters[1], r.recenters[2], r.recenter_err * 1000);
        if (!ok && g_instance) { PFN_xrDestroyInstance d = NULL; xrGetInstanceProcAddr_(g_instance, "xrDestroyInstance", (PFN_xrVoidFunction *)&d); if (d) d(g_instance); g_instance = XR_NULL_HANDLE; }
    }
    (void)seq0;
    printf("%d of %d cycles passed\n", cycles - failures, cycles);
    return failures ? 1 : 0;
}
