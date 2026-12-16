// Loader interface, instance, system, events, paths, time, refresh rate.

#include "rt.h"
#include <stdarg.h>
#include <openxr/openxr_reflection.h>

RT g;

#define RT_RUNTIME_NAME "TengilLink"
#define RT_RUNTIME_VERSION XR_MAKE_VERSION(TL_VERSION_MAJOR, TL_VERSION_MINOR, TL_VERSION_PATCH)

// --- logging -----------------------------------------------------------------

void rt_log(const char *fmt, ...)
{
    char line[1024];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d [tlrt %lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId());
    va_list args;
    va_start(args, fmt);
    vsnprintf(line + n, sizeof(line) - n - 2, fmt, args);
    va_end(args);
    strcat(line, "\n");
    OutputDebugStringA(line);
    if (!g.log) {
        char path[MAX_PATH];
        DWORD len = GetEnvironmentVariableA("LOCALAPPDATA", path, MAX_PATH);
        if (len && len < MAX_PATH - 40) {
            strcat(path, "\\TengilLink");
            CreateDirectoryA(path, NULL);
            strcat(path, "\\runtime.log");
            g.log = _fsopen(path, "a", _SH_DENYNO);
        }
    }
    if (g.log) { fputs(line, g.log); fflush(g.log); }
}

// --- events ------------------------------------------------------------------

void rt_push_event(const void *event, size_t size)
{
    if (g.event_count == MAX_EVENTS) { rt_log("event queue full, dropping oldest"); g.event_head = (g.event_head + 1) % MAX_EVENTS; g.event_count--; }
    XrEventDataBuffer *slot = &g.events[(g.event_head + g.event_count) % MAX_EVENTS];
    memset(slot, 0, sizeof(*slot));
    memcpy(slot, event, size);
    g.event_count++;
}

void rt_push_session_state(XrSessionState state)
{
    Session *s = &g.session;
    s->state = state;
    XrEventDataSessionStateChanged e = { XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED };
    e.session = (XrSession)s;
    e.state = state;
    e.time = tl_now_ns();
    rt_push_event(&e, sizeof(e));
    rt_log("session state -> %d", state);
}

// --- shared memory -------------------------------------------------------------

static bool shm_open(void)
{
    if (g.shm) return true;
    g.shm_map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, TL_SHM_NAME);
    if (!g.shm_map) return false;
    g.shm = (tl_shared *)MapViewOfFile(g.shm_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(tl_shared));
    if (!g.shm || g.shm->magic != TL_SHM_MAGIC || g.shm->version != TL_SHM_VERSION) {
        rt_log("shared memory has the wrong version, ignoring the server");
        if (g.shm) UnmapViewOfFile(g.shm);
        CloseHandle(g.shm_map);
        g.shm = NULL;
        g.shm_map = NULL;
        return false;
    }
    if (g.shm->server_version != TL_VERSION_CODE) {
        // A server left running from another TengilLink version (for example before a package update):
        // ask it to exit, so the caller starts the one next to this DLL.
        rt_log("server is version %u, this runtime %u: replacing it", g.shm->server_version, TL_VERSION_CODE);
        UnmapViewOfFile(g.shm);
        CloseHandle(g.shm_map);
        g.shm = NULL;
        g.shm_map = NULL;
        HANDLE q = OpenEventW(EVENT_MODIFY_STATE, FALSE, TL_EVENT_QUIT);
        if (q) { SetEvent(q); CloseHandle(q); }
        for (int i = 0; i < 100; i++) {
            HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, TL_MUTEX_SERVER);
            if (!m) break;
            CloseHandle(m);
            Sleep(50);
        }
        return false;
    }
    g.frame_event = OpenEventW(EVENT_MODIFY_STATE, FALSE, TL_EVENT_FRAME);
    rt_log("connected to server (pid %u, version %s)", g.shm->server_pid, TL_VERSION);
    return true;
}

static void shm_close(void)
{
    if (g.shm) {
        InterlockedExchange(&g.shm->session_running, 0);
        InterlockedExchange(&g.shm->runtime_pid, 0);
        UnmapViewOfFile(g.shm);
    }
    if (g.shm_map) CloseHandle(g.shm_map);
    if (g.frame_event) CloseHandle(g.frame_event);
    g.shm = NULL;
    g.shm_map = NULL;
    g.frame_event = NULL;
}

// Starts tlserver.exe from the folder this DLL lives in, unless one is already running.
static void server_launch(void)
{
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, TL_MUTEX_SERVER);
    if (m) { CloseHandle(m); return; }

    wchar_t path[MAX_PATH];
    HMODULE self = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&server_launch, &self);
    DWORD len = GetModuleFileNameW(self, path, MAX_PATH);
    if (!len || len >= MAX_PATH) return;
    wchar_t *slash = wcsrchr(path, L'\\');
    if (!slash) return;
    wcscpy(slash + 1, L"tlserver.exe");

    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    BOOL ok = CreateProcessW(path, NULL, NULL, NULL, FALSE, flags | CREATE_BREAKAWAY_FROM_JOB, NULL, NULL, &si, &pi);
    if (!ok) ok = CreateProcessW(path, NULL, NULL, NULL, FALSE, flags, NULL, NULL, &si, &pi);
    if (!ok) { rt_log("could not start %ls (error %lu)", path, GetLastError()); return; }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    rt_log("started server %ls", path);
}

tl_hmd rt_hmd(void)
{
    tl_hmd h;
    if (g.shm && tl_seq_read(&g.shm->hmd_seq, &g.shm->hmd, &h, sizeof(h)) && h.eye_width) return h;
    return tl_hmd_default();
}

// Latest tracking from the headset. When it is stale (headset off, asleep or disconnected) the last
// pose is kept still: head velocity is dropped so it does not drift, and the controllers go inactive.
bool rt_tracking(tl_tracking *out)
{
    if (!g.shm || !tl_seq_read(&g.shm->tracking_seq, &g.shm->tracking, out, sizeof(*out))) return false;
    bool stale = !g.shm->client_connected || tl_now_ns() - out->head.time > 500000000ll;
    if (stale) {
        out->head.flags &= ~(uint32_t)(TL_VEL_VALID | TL_POSE_TRACKED);
        out->hand[0].active = out->hand[1].active = 0;
    }
    return true;
}

// The refresh rate the frame loop paces at.
float rt_refresh(void)
{
    tl_hmd h = rt_hmd();
    bool connected = g.shm && g.shm->client_connected;
    float hz = (!connected && g.refresh_requested > 0) ? g.refresh_requested : h.refresh_current;
    return hz > 1.0f ? hz : 72.0f;
}

// --- paths -------------------------------------------------------------------

const char *rt_path_string(XrPath path)
{
    if (path == XR_NULL_PATH || path > g.path_count) return "";
    return g.paths[path - 1];
}

XrPath rt_path_find(const char *s)
{
    for (uint32_t i = 0; i < g.path_count; i++) if (strcmp(g.paths[i], s) == 0) return (XrPath)(i + 1);
    return XR_NULL_PATH;
}

static bool path_well_formed(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n >= XR_MAX_PATH_LENGTH || s[0] != '/' || s[n - 1] == '/') return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '/';
        if (!ok) return false;
        if (c == '/' && s[i + 1] == '/') return false;
    }
    return true;
}

RT_API rt_xrStringToPath(XrInstance instance, const char *pathString, XrPath *path)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (!pathString || !path) return XR_ERROR_VALIDATION_FAILURE;
    if (!path_well_formed(pathString)) return XR_ERROR_PATH_FORMAT_INVALID;
    XrPath p = rt_path_find(pathString);
    if (!p) {
        if (g.path_count == MAX_PATHS) return XR_ERROR_PATH_COUNT_EXCEEDED;
        strcpy(g.paths[g.path_count++], pathString);
        p = g.path_count;
    }
    *path = p;
    return XR_SUCCESS;
}

RT_API rt_xrPathToString(XrInstance instance, XrPath path, uint32_t bufferCapacityInput, uint32_t *bufferCountOutput, char *buffer)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (path == XR_NULL_PATH || path > g.path_count) return XR_ERROR_PATH_INVALID;
    return rt_copy_string(g.paths[path - 1], bufferCapacityInput, bufferCountOutput, buffer);
}

// --- instance ----------------------------------------------------------------

struct ExtensionInfo { const char *name; uint32_t version; };
static const ExtensionInfo k_extensions[] = {
    { XR_KHR_D3D12_ENABLE_EXTENSION_NAME, XR_KHR_D3D12_enable_SPEC_VERSION },
    { XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME, XR_KHR_win32_convert_performance_counter_time_SPEC_VERSION },
    { XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME, XR_FB_display_refresh_rate_SPEC_VERSION },
    { XR_FB_TOUCH_CONTROLLER_PRO_EXTENSION_NAME, XR_FB_touch_controller_pro_SPEC_VERSION },
    { XR_META_TOUCH_CONTROLLER_PLUS_EXTENSION_NAME, XR_META_touch_controller_plus_SPEC_VERSION },
};
static const uint32_t k_extension_count = sizeof(k_extensions) / sizeof(k_extensions[0]);

RT_API rt_xrEnumerateApiLayerProperties(uint32_t propertyCapacityInput, uint32_t *propertyCountOutput, XrApiLayerProperties *properties)
{
    (void)properties;
    RT_TWO_CALL(propertyCapacityInput, propertyCountOutput, properties, 0, (void)i);
}

RT_API rt_xrEnumerateInstanceExtensionProperties(const char *layerName, uint32_t propertyCapacityInput, uint32_t *propertyCountOutput, XrExtensionProperties *properties)
{
    if (layerName) return XR_ERROR_API_LAYER_NOT_PRESENT;
    RT_TWO_CALL(propertyCapacityInput, propertyCountOutput, properties, k_extension_count, {
        strcpy(properties[i].extensionName, k_extensions[i].name);
        properties[i].extensionVersion = k_extensions[i].version;
    });
}

RT_API rt_xrCreateInstance(const XrInstanceCreateInfo *createInfo, XrInstance *instance)
{
    Lock l;
    if (!createInfo || !instance || createInfo->type != XR_TYPE_INSTANCE_CREATE_INFO) return XR_ERROR_VALIDATION_FAILURE;
    rt_log("xrCreateInstance: app '%s' engine '%s' api %u.%u.%u", createInfo->applicationInfo.applicationName,
           createInfo->applicationInfo.engineName, XR_VERSION_MAJOR(createInfo->applicationInfo.apiVersion),
           XR_VERSION_MINOR(createInfo->applicationInfo.apiVersion), XR_VERSION_PATCH(createInfo->applicationInfo.apiVersion));
    if (g.instance_alive) return XR_ERROR_LIMIT_REACHED;
    XrVersion v = createInfo->applicationInfo.apiVersion;
    if (XR_VERSION_MAJOR(v) != 1 || XR_VERSION_MINOR(v) > 1) return XR_ERROR_API_VERSION_UNSUPPORTED;

    Instance inst = {};
    inst.magic = MAGIC_INSTANCE;
    inst.api_1_1 = XR_VERSION_MINOR(v) == 1;
    for (uint32_t i = 0; i < createInfo->enabledExtensionCount; i++) {
        const char *name = createInfo->enabledExtensionNames[i];
        bool known = false;
        for (uint32_t k = 0; k < k_extension_count; k++) if (strcmp(name, k_extensions[k].name) == 0) known = true;
        if (!known) { rt_log("  unsupported extension %s", name); return XR_ERROR_EXTENSION_NOT_PRESENT; }
        rt_log("  extension %s", name);
        if (!strcmp(name, XR_KHR_D3D12_ENABLE_EXTENSION_NAME)) inst.ext_d3d12 = true;
        if (!strcmp(name, XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME)) inst.ext_win32_time = true;
        if (!strcmp(name, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)) inst.ext_refresh_rate = true;
        if (!strcmp(name, XR_FB_TOUCH_CONTROLLER_PRO_EXTENSION_NAME)) inst.ext_touch_pro = true;
        if (!strcmp(name, XR_META_TOUCH_CONTROLLER_PLUS_EXTENSION_NAME)) inst.ext_touch_plus = true;
    }
    strncpy(inst.app_name, createInfo->applicationInfo.applicationName, sizeof(inst.app_name) - 1);

    g.instance = inst;
    g.instance_alive = true;
    g.event_head = g.event_count = 0;
    g.path_count = 0;
    g.suggestion_count = 0;
    g.refresh_requested = 0;
    g.refresh_reported = 0;

    if (!shm_open()) {
        server_launch();
        for (int i = 0; i < 60 && !shm_open(); i++) Sleep(50);
        if (!g.shm) rt_log("no server: running without a headset");
    }
    if (g.shm) {
        InterlockedExchange(&g.shm->runtime_pid, (LONG)GetCurrentProcessId());
        InterlockedIncrement(&g.shm->instance_seq);
    }
    g.refresh_reported = rt_refresh();

    *instance = (XrInstance)&g.instance;
    return XR_SUCCESS;
}

RT_API rt_xrDestroyInstance(XrInstance instance)
{
    if (!g.lock_ready) return XR_ERROR_HANDLE_INVALID;
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (g.session_alive) rt_xrDestroySession((XrSession)&g.session);
    for (uint32_t i = 0; i < MAX_ACTIONS; i++) g.actions[i].magic = 0;
    for (uint32_t i = 0; i < MAX_ACTION_SETS; i++) g.action_sets[i].magic = 0;
    shm_close();
    g.instance.magic = 0;
    g.instance_alive = false;
    rt_log("xrDestroyInstance");
    return XR_SUCCESS;
}

RT_API rt_xrGetInstanceProperties(XrInstance instance, XrInstanceProperties *props)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (!props || props->type != XR_TYPE_INSTANCE_PROPERTIES) return XR_ERROR_VALIDATION_FAILURE;
    props->runtimeVersion = RT_RUNTIME_VERSION;
    strcpy(props->runtimeName, RT_RUNTIME_NAME);
    return XR_SUCCESS;
}

// Turns server-side changes into events. Called from xrPollEvent.
static void poll_changes(void)
{
    if (!g.shm && g.instance_alive) shm_open();
    if (g.instance.ext_refresh_rate && g.session_alive) {
        float hz = rt_refresh();
        if (hz != g.refresh_reported) {
            XrEventDataDisplayRefreshRateChangedFB e = { XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB };
            e.fromDisplayRefreshRate = g.refresh_reported;
            e.toDisplayRefreshRate = hz;
            rt_push_event(&e, sizeof(e));
            rt_log("refresh rate %.1f -> %.1f", g.refresh_reported, hz);
            g.refresh_reported = hz;
        }
    }
    if (g.shm && g.session_alive && g.session.running) {
        LONG spaces = InterlockedExchange(&g.shm->recentered, 0);
        if (spaces) rt_recenter(&g.session, (uint32_t)spaces);
    }
}

RT_API rt_xrPollEvent(XrInstance instance, XrEventDataBuffer *eventData)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (!eventData) return XR_ERROR_VALIDATION_FAILURE;
    poll_changes();
    if (g.event_count == 0) return XR_EVENT_UNAVAILABLE;
    *eventData = g.events[g.event_head];
    g.event_head = (g.event_head + 1) % MAX_EVENTS;
    g.event_count--;
    return XR_SUCCESS;
}

#define RT_ENUM_CASE(name, value) case name: return #name;

static const char *result_name(XrResult r)
{
    switch (r) { XR_LIST_ENUM_XrResult(RT_ENUM_CASE) default: return NULL; }
}

static const char *structure_type_name(XrStructureType t)
{
    switch (t) { XR_LIST_ENUM_XrStructureType(RT_ENUM_CASE) default: return NULL; }
}

RT_API rt_xrResultToString(XrInstance instance, XrResult value, char buffer[XR_MAX_RESULT_STRING_SIZE])
{
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    const char *name = result_name(value);
    if (name) snprintf(buffer, XR_MAX_RESULT_STRING_SIZE, "%s", name);
    else snprintf(buffer, XR_MAX_RESULT_STRING_SIZE, value < 0 ? "XR_UNKNOWN_FAILURE_%d" : "XR_UNKNOWN_SUCCESS_%d", (int)value);
    return XR_SUCCESS;
}

RT_API rt_xrStructureTypeToString(XrInstance instance, XrStructureType value, char buffer[XR_MAX_STRUCTURE_NAME_SIZE])
{
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    const char *name = structure_type_name(value);
    if (name) snprintf(buffer, XR_MAX_STRUCTURE_NAME_SIZE, "%s", name);
    else snprintf(buffer, XR_MAX_STRUCTURE_NAME_SIZE, "XR_UNKNOWN_STRUCTURE_TYPE_%d", (int)value);
    return XR_SUCCESS;
}

// --- system ------------------------------------------------------------------

RT_API rt_xrGetSystem(XrInstance instance, const XrSystemGetInfo *getInfo, XrSystemId *systemId)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (!getInfo || !systemId || getInfo->type != XR_TYPE_SYSTEM_GET_INFO) return XR_ERROR_VALIDATION_FAILURE;
    if (getInfo->formFactor != XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY) return XR_ERROR_FORM_FACTOR_UNSUPPORTED;
    *systemId = RT_SYSTEM_ID;
    return XR_SUCCESS;
}

RT_API rt_xrGetSystemProperties(XrInstance instance, XrSystemId systemId, XrSystemProperties *properties)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (systemId != RT_SYSTEM_ID) return XR_ERROR_SYSTEM_INVALID;
    if (!properties || properties->type != XR_TYPE_SYSTEM_PROPERTIES) return XR_ERROR_VALIDATION_FAILURE;
    tl_hmd h = rt_hmd();
    properties->systemId = RT_SYSTEM_ID;
    properties->vendorId = 0x2833;  // Oculus USB vendor id, the hardware behind the stream
    snprintf(properties->systemName, XR_MAX_SYSTEM_NAME_SIZE, "TengilLink: %s", h.model);
    properties->graphicsProperties.maxSwapchainImageWidth = 4096;
    properties->graphicsProperties.maxSwapchainImageHeight = 4096;
    properties->graphicsProperties.maxLayerCount = XR_MIN_COMPOSITION_LAYERS_SUPPORTED;
    properties->trackingProperties.orientationTracking = XR_TRUE;
    properties->trackingProperties.positionTracking = XR_TRUE;
    return XR_SUCCESS;
}

RT_API rt_xrEnumerateViewConfigurations(XrInstance instance, XrSystemId systemId, uint32_t viewConfigurationTypeCapacityInput, uint32_t *viewConfigurationTypeCountOutput, XrViewConfigurationType *viewConfigurationTypes)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (systemId != RT_SYSTEM_ID) return XR_ERROR_SYSTEM_INVALID;
    RT_TWO_CALL(viewConfigurationTypeCapacityInput, viewConfigurationTypeCountOutput, viewConfigurationTypes, 1,
                viewConfigurationTypes[i] = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO);
}

RT_API rt_xrGetViewConfigurationProperties(XrInstance instance, XrSystemId systemId, XrViewConfigurationType viewConfigurationType, XrViewConfigurationProperties *configurationProperties)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (systemId != RT_SYSTEM_ID) return XR_ERROR_SYSTEM_INVALID;
    if (viewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    if (!configurationProperties) return XR_ERROR_VALIDATION_FAILURE;
    configurationProperties->viewConfigurationType = viewConfigurationType;
    configurationProperties->fovMutable = XR_TRUE;
    return XR_SUCCESS;
}

RT_API rt_xrEnumerateViewConfigurationViews(XrInstance instance, XrSystemId systemId, XrViewConfigurationType viewConfigurationType, uint32_t viewCapacityInput, uint32_t *viewCountOutput, XrViewConfigurationView *views)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (systemId != RT_SYSTEM_ID) return XR_ERROR_SYSTEM_INVALID;
    if (viewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    tl_hmd h = rt_hmd();
    RT_TWO_CALL(viewCapacityInput, viewCountOutput, views, 2, {
        views[i].recommendedImageRectWidth = h.eye_width;
        views[i].recommendedImageRectHeight = h.eye_height;
        views[i].maxImageRectWidth = 4096;
        views[i].maxImageRectHeight = 4096;
        views[i].recommendedSwapchainSampleCount = 1;
        views[i].maxSwapchainSampleCount = 1;
    });
}

RT_API rt_xrEnumerateEnvironmentBlendModes(XrInstance instance, XrSystemId systemId, XrViewConfigurationType viewConfigurationType, uint32_t environmentBlendModeCapacityInput, uint32_t *environmentBlendModeCountOutput, XrEnvironmentBlendMode *environmentBlendModes)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (systemId != RT_SYSTEM_ID) return XR_ERROR_SYSTEM_INVALID;
    if (viewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    RT_TWO_CALL(environmentBlendModeCapacityInput, environmentBlendModeCountOutput, environmentBlendModes, 1,
                environmentBlendModes[i] = XR_ENVIRONMENT_BLEND_MODE_OPAQUE);
}

// --- XR_KHR_win32_convert_performance_counter_time ------------------------------

RT_API rt_xrConvertWin32PerformanceCounterToTimeKHR(XrInstance instance, const LARGE_INTEGER *performanceCounter, XrTime *time)
{
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (!performanceCounter || !time) return XR_ERROR_VALIDATION_FAILURE;
    *time = tl_qpc_to_ns(performanceCounter->QuadPart);
    return XR_SUCCESS;
}

RT_API rt_xrConvertTimeToWin32PerformanceCounterKHR(XrInstance instance, XrTime time, LARGE_INTEGER *performanceCounter)
{
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (!performanceCounter) return XR_ERROR_VALIDATION_FAILURE;
    if (time <= 0) return XR_ERROR_TIME_INVALID;
    performanceCounter->QuadPart = tl_ns_to_qpc(time);
    return XR_SUCCESS;
}

// --- XR_FB_display_refresh_rate -----------------------------------------------

RT_API rt_xrEnumerateDisplayRefreshRatesFB(XrSession session, uint32_t displayRefreshRateCapacityInput, uint32_t *displayRefreshRateCountOutput, float *displayRefreshRates)
{
    Lock l;
    if (!rt_session(session)) return XR_ERROR_HANDLE_INVALID;
    tl_hmd h = rt_hmd();
    RT_TWO_CALL(displayRefreshRateCapacityInput, displayRefreshRateCountOutput, displayRefreshRates, h.refresh_count,
                displayRefreshRates[i] = h.refresh[i]);
}

RT_API rt_xrGetDisplayRefreshRateFB(XrSession session, float *displayRefreshRate)
{
    Lock l;
    if (!rt_session(session)) return XR_ERROR_HANDLE_INVALID;
    if (!displayRefreshRate) return XR_ERROR_VALIDATION_FAILURE;
    *displayRefreshRate = rt_refresh();
    return XR_SUCCESS;
}

RT_API rt_xrRequestDisplayRefreshRateFB(XrSession session, float displayRefreshRate)
{
    Lock l;
    if (!rt_session(session)) return XR_ERROR_HANDLE_INVALID;
    tl_hmd h = rt_hmd();
    if (displayRefreshRate != 0.0f) {
        bool supported = false;
        for (uint32_t i = 0; i < h.refresh_count; i++) if (h.refresh[i] == displayRefreshRate) supported = true;
        if (!supported) return XR_ERROR_DISPLAY_REFRESH_RATE_UNSUPPORTED_FB;
    }
    rt_log("refresh rate requested: %.1f", displayRefreshRate);
    g.refresh_requested = displayRefreshRate;
    if (g.shm) {
        g.shm->refresh_request = displayRefreshRate;
        InterlockedIncrement(&g.shm->refresh_request_seq);
    }
    return XR_SUCCESS;
}

// --- loader interface ------------------------------------------------------------

struct ProcEntry { const char *name; PFN_xrVoidFunction fn; size_t ext_offset; };
#define RT_PROC(name) { #name, (PFN_xrVoidFunction)rt_##name, (size_t)-1 },
#define RT_PROC_EXT(name, flag) { #name, (PFN_xrVoidFunction)rt_##name, offsetof(Instance, flag) },
static const ProcEntry k_procs[] = { RT_FUNCTIONS(RT_PROC) RT_EXT_FUNCTIONS(RT_PROC_EXT) };

RT_API rt_xrGetInstanceProcAddr(XrInstance instance, const char *name, PFN_xrVoidFunction *function)
{
    if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;
    *function = NULL;
    bool global = !strcmp(name, "xrEnumerateInstanceExtensionProperties") || !strcmp(name, "xrEnumerateApiLayerProperties") ||
                  !strcmp(name, "xrCreateInstance") || !strcmp(name, "xrGetInstanceProcAddr");
    if (instance == XR_NULL_HANDLE && !global) return XR_ERROR_HANDLE_INVALID;
    if (instance != XR_NULL_HANDLE && !rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    for (size_t i = 0; i < sizeof(k_procs) / sizeof(k_procs[0]); i++) {
        if (strcmp(name, k_procs[i].name) != 0) continue;
        if (k_procs[i].ext_offset != (size_t)-1) {
            if (instance == XR_NULL_HANDLE) return XR_ERROR_FUNCTION_UNSUPPORTED;
            if (!*(bool *)((char *)&g.instance + k_procs[i].ext_offset)) return XR_ERROR_FUNCTION_UNSUPPORTED;
        }
        *function = k_procs[i].fn;
        return XR_SUCCESS;
    }
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}

extern "C" __declspec(dllexport) XrResult XRAPI_CALL xrNegotiateLoaderRuntimeInterface(const XrNegotiateLoaderInfo *loaderInfo, XrNegotiateRuntimeRequest *runtimeRequest)
{
    if (!loaderInfo || !runtimeRequest) return XR_ERROR_INITIALIZATION_FAILED;
    if (loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        loaderInfo->structVersion != XR_LOADER_INFO_STRUCT_VERSION ||
        loaderInfo->structSize != sizeof(XrNegotiateLoaderInfo)) return XR_ERROR_INITIALIZATION_FAILED;
    if (runtimeRequest->structType != XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST ||
        runtimeRequest->structVersion != XR_RUNTIME_INFO_STRUCT_VERSION ||
        runtimeRequest->structSize != sizeof(XrNegotiateRuntimeRequest)) return XR_ERROR_INITIALIZATION_FAILED;
    if (loaderInfo->minInterfaceVersion > XR_CURRENT_LOADER_RUNTIME_VERSION ||
        loaderInfo->maxInterfaceVersion < XR_CURRENT_LOADER_RUNTIME_VERSION) return XR_ERROR_INITIALIZATION_FAILED;
    if (XR_VERSION_MAJOR(loaderInfo->minApiVersion) > 1 || XR_VERSION_MAJOR(loaderInfo->maxApiVersion) < 1) return XR_ERROR_INITIALIZATION_FAILED;

    runtimeRequest->runtimeInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    runtimeRequest->runtimeApiVersion = XR_MAKE_VERSION(1, 1, 0);
    runtimeRequest->getInstanceProcAddr = rt_xrGetInstanceProcAddr;
    return XR_SUCCESS;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    (void)instance;
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        InitializeCriticalSection(&g.lock);
        InitializeConditionVariable(&g.session.frame_cv);
        g.lock_ready = true;
    }
    return TRUE;
}
