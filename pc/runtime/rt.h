// tlrt.dll internals. One global state struct, fixed pools, one big lock.

#pragma once

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <type_traits>
#include <share.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include "tl_shared.h"
#include "tl_math.h"

#define RT_API extern "C" XRAPI_ATTR XrResult XRAPI_CALL

#define MAX_PATHS        4096
#define MAX_SWAPCHAINS   32
#define MAX_SPACES       256
#define MAX_ACTION_SETS  32
#define MAX_ACTIONS      512
#define MAX_SUGGESTIONS  4096
#define MAX_SUBACTIONS   8
#define MAX_SOURCES      8
#define MAX_EVENTS       64
#define MAX_IMAGES       3

enum {
    MAGIC_INSTANCE   = 0x54534E49,  // INST
    MAGIC_SESSION    = 0x53534553,  // SESS
    MAGIC_SWAPCHAIN  = 0x50415753,  // SWAP
    MAGIC_SPACE      = 0x43415053,  // SPAC
    MAGIC_ACTION_SET = 0x53544341,  // ACTS
    MAGIC_ACTION     = 0x4E544341,  // ACTN
};

// Input components a binding path can resolve to.
enum Comp {
    C_ZERO = 0,
    C_TRIGGER_VALUE, C_TRIGGER_CLICK, C_TRIGGER_TOUCH,
    C_SQUEEZE_VALUE, C_SQUEEZE_CLICK,
    C_STICK, C_STICK_X, C_STICK_Y, C_STICK_CLICK, C_STICK_TOUCH,
    C_AX_CLICK, C_AX_TOUCH, C_BY_CLICK, C_BY_TOUCH,
    C_MENU_CLICK, C_THUMBREST_TOUCH,
    C_GRIP_POSE, C_AIM_POSE,
    C_HAPTIC,
};

struct Session;

struct Swapchain {
    uint32_t magic;
    Session *session;
    XrSwapchainCreateInfo info;
    bool is_depth;
    uint32_t image_count;
    ID3D12Resource *images[MAX_IMAGES];
    uint32_t next_acquire;
    uint32_t acquired[MAX_IMAGES];  // FIFO of acquired indices
    uint32_t acquired_count;
    bool head_waited;               // oldest acquired image has been waited
    int32_t last_released;
};

struct Space {
    uint32_t magic;
    Session *session;
    bool is_action;
    XrReferenceSpaceType ref_type;
    struct Action *action;
    XrPath subaction;
    XrPosef offset;
};

struct ActionSet {
    uint32_t magic;
    char name[XR_MAX_ACTION_SET_NAME_SIZE];
    uint32_t priority;
    bool attached;
};

struct ActionState {
    bool active;
    bool changed;
    XrTime last_change;
    float f;
    XrVector2f v;
};

struct Action {
    uint32_t magic;
    ActionSet *set;
    char name[XR_MAX_ACTION_NAME_SIZE];
    XrActionType type;
    XrPath subaction[MAX_SUBACTIONS];
    uint32_t subaction_count;
    // Resolved for the current interaction profile.
    uint8_t src[2][MAX_SOURCES];       // Comp per hand
    XrPath src_path[2][MAX_SOURCES];
    uint32_t src_count[2];
    ActionState state[2];              // per hand
};

struct Suggestion {
    XrPath profile;
    Action *action;
    XrPath binding;
};

struct Session {
    uint32_t magic;
    XrSessionState state;
    bool running;
    bool exit_requested;

    // Frame loop.
    CONDITION_VARIABLE frame_cv;
    uint64_t waited, begun;
    bool in_progress;
    int64_t last_wake;
    int64_t last_display_time;
    int64_t pending_display_time, pending_wait_time;
    int64_t frame_display_time, frame_wait_time;

    XrPosef local_in_stage;

    // Input.
    bool attached;
    XrPath profile;

    // D3D12.
    ID3D12Device *device;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *alloc[TL_SLOT_COUNT];
    uint64_t alloc_fence_value[TL_SLOT_COUNT];
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    uint64_t fence_value;
    HANDLE fence_event;
    LONG slots_generation;             // generation the slots below belong to, 0 = none
    ID3D12Resource *slot[TL_SLOT_COUNT];
    ID3D12Fence *slot_fence;
    uint32_t slot_eye_width, slot_eye_height;
    uint64_t frame_number;
};

struct Instance {
    uint32_t magic;
    bool ext_d3d12;
    bool ext_win32_time;
    bool ext_refresh_rate;
    bool ext_touch_pro;
    bool ext_touch_plus;
    bool api_1_1;                      // app asked for OpenXR 1.1
    bool requirements_called;
    char app_name[XR_MAX_APPLICATION_NAME_SIZE];
};

struct RT {
    CRITICAL_SECTION lock;
    bool lock_ready;
    FILE *log;

    Instance instance;
    bool instance_alive;
    Session session;
    bool session_alive;

    XrEventDataBuffer events[MAX_EVENTS];
    uint32_t event_head, event_count;

    char paths[MAX_PATHS][XR_MAX_PATH_LENGTH];
    uint32_t path_count;

    Swapchain swapchains[MAX_SWAPCHAINS];
    Space spaces[MAX_SPACES];
    ActionSet action_sets[MAX_ACTION_SETS];
    Action actions[MAX_ACTIONS];
    Suggestion suggestions[MAX_SUGGESTIONS];
    uint32_t suggestion_count;

    // Shared memory with the server.
    HANDLE shm_map;
    tl_shared *shm;
    HANDLE frame_event;

    float refresh_requested;           // from xrRequestDisplayRefreshRateFB, 0 = none
    float refresh_reported;            // last value reported in a refresh-changed event
};

extern RT g;

struct Lock {
    Lock() { EnterCriticalSection(&g.lock); }
    ~Lock() { LeaveCriticalSection(&g.lock); }
};

// rt_main.cpp
void rt_log(const char *fmt, ...);
void rt_push_event(const void *event, size_t size);
void rt_push_session_state(XrSessionState state);
const char *rt_path_string(XrPath path);
XrPath rt_path_find(const char *s);
tl_hmd rt_hmd(void);
float rt_refresh(void);
bool rt_tracking(tl_tracking *out);

// rt_session.cpp
bool rt_session_valid(XrSession s);
void rt_recenter(Session *s, uint32_t spaces);

// rt_d3d12.cpp
XrResult rt_d3d12_session_create(Session *s, const XrGraphicsBindingD3D12KHR *binding);
void rt_d3d12_session_destroy(Session *s);
void rt_d3d12_submit(Session *s, const XrCompositionLayerProjection *layer, const XrPosef eye_stage[2]);
void rt_swapchain_destroy(Swapchain *sc);

// rt_input.cpp
void rt_input_session_destroy(Session *s);
bool rt_input_pose(Action *action, XrPath subaction, XrTime time, tl_sample *out);

// rt_session.cpp
bool rt_space_pose(Space *space, XrTime time, XrPosef *pose, uint32_t *flags, XrVector3f *lin, XrVector3f *ang);
void rt_sample_at(const tl_sample *s, XrTime time, XrPosef *pose, XrVector3f *lin, XrVector3f *ang);

// All API entry points (defined across the files, collected in rt_main.cpp).
#define RT_FUNCTIONS(X) \
    X(xrGetInstanceProcAddr) X(xrEnumerateApiLayerProperties) X(xrEnumerateInstanceExtensionProperties) \
    X(xrCreateInstance) X(xrDestroyInstance) X(xrGetInstanceProperties) X(xrPollEvent) \
    X(xrResultToString) X(xrStructureTypeToString) X(xrGetSystem) X(xrGetSystemProperties) \
    X(xrEnumerateEnvironmentBlendModes) X(xrCreateSession) X(xrDestroySession) \
    X(xrEnumerateReferenceSpaces) X(xrCreateReferenceSpace) X(xrGetReferenceSpaceBoundsRect) \
    X(xrCreateActionSpace) X(xrLocateSpace) X(xrDestroySpace) X(xrEnumerateViewConfigurations) \
    X(xrGetViewConfigurationProperties) X(xrEnumerateViewConfigurationViews) \
    X(xrEnumerateSwapchainFormats) X(xrCreateSwapchain) X(xrDestroySwapchain) \
    X(xrEnumerateSwapchainImages) X(xrAcquireSwapchainImage) X(xrWaitSwapchainImage) \
    X(xrReleaseSwapchainImage) X(xrBeginSession) X(xrEndSession) X(xrRequestExitSession) \
    X(xrWaitFrame) X(xrBeginFrame) X(xrEndFrame) X(xrLocateViews) X(xrStringToPath) \
    X(xrPathToString) X(xrCreateActionSet) X(xrDestroyActionSet) X(xrCreateAction) \
    X(xrDestroyAction) X(xrSuggestInteractionProfileBindings) X(xrAttachSessionActionSets) \
    X(xrGetCurrentInteractionProfile) X(xrGetActionStateBoolean) X(xrGetActionStateFloat) \
    X(xrGetActionStateVector2f) X(xrGetActionStatePose) X(xrSyncActions) \
    X(xrEnumerateBoundSourcesForAction) X(xrGetInputSourceLocalizedName) \
    X(xrApplyHapticFeedback) X(xrStopHapticFeedback)

#define RT_EXT_FUNCTIONS(X) \
    X(xrGetD3D12GraphicsRequirementsKHR, ext_d3d12) \
    X(xrConvertWin32PerformanceCounterToTimeKHR, ext_win32_time) \
    X(xrConvertTimeToWin32PerformanceCounterKHR, ext_win32_time) \
    X(xrEnumerateDisplayRefreshRatesFB, ext_refresh_rate) \
    X(xrGetDisplayRefreshRateFB, ext_refresh_rate) \
    X(xrRequestDisplayRefreshRateFB, ext_refresh_rate) \
    X(xrLocateSpaces, api_1_1)

// Prototypes from the PFN typedefs, so every definition is checked against the spec signature.
#define RT_DECLARE(name) extern "C" std::remove_pointer_t<PFN_##name> rt_##name;
#define RT_DECLARE_EXT(name, flag) RT_DECLARE(name)
RT_FUNCTIONS(RT_DECLARE)
RT_EXT_FUNCTIONS(RT_DECLARE_EXT)

// Two-call idiom helper. Returns early from the calling function.
#define RT_TWO_CALL(capacity, count_out, array, n, fill)                \
    do {                                                                 \
        if (!(count_out)) return XR_ERROR_VALIDATION_FAILURE;            \
        *(count_out) = (uint32_t)(n);                                    \
        if ((capacity) == 0) return XR_SUCCESS;                          \
        if (!(array)) return XR_ERROR_VALIDATION_FAILURE;                \
        if ((capacity) < (uint32_t)(n)) return XR_ERROR_SIZE_INSUFFICIENT; \
        for (uint32_t i = 0; i < (uint32_t)(n); i++) { fill; }           \
        return XR_SUCCESS;                                               \
    } while (0)

static inline XrResult rt_copy_string(const char *s, uint32_t capacity, uint32_t *count_out, char *buffer)
{
    if (!count_out) return XR_ERROR_VALIDATION_FAILURE;
    uint32_t n = (uint32_t)strlen(s) + 1;
    *count_out = n;
    if (capacity == 0) return XR_SUCCESS;
    if (!buffer) return XR_ERROR_VALIDATION_FAILURE;
    if (capacity < n) return XR_ERROR_SIZE_INSUFFICIENT;
    memcpy(buffer, s, n);
    return XR_SUCCESS;
}

static inline Session *rt_session(XrSession h) { Session *s = (Session *)h; return (s && s == &g.session && g.session_alive && s->magic == MAGIC_SESSION) ? s : NULL; }
static inline bool rt_instance_ok(XrInstance h) { return h && (Instance *)h == &g.instance && g.instance_alive && g.instance.magic == MAGIC_INSTANCE; }
static inline Swapchain *rt_swapchain(XrSwapchain h) { Swapchain *p = (Swapchain *)h; return (p >= g.swapchains && p < g.swapchains + MAX_SWAPCHAINS && p->magic == MAGIC_SWAPCHAIN) ? p : NULL; }
static inline Space *rt_space(XrSpace h) { Space *p = (Space *)h; return (p >= g.spaces && p < g.spaces + MAX_SPACES && p->magic == MAGIC_SPACE) ? p : NULL; }
static inline ActionSet *rt_action_set(XrActionSet h) { ActionSet *p = (ActionSet *)h; return (p >= g.action_sets && p < g.action_sets + MAX_ACTION_SETS && p->magic == MAGIC_ACTION_SET) ? p : NULL; }
static inline Action *rt_action(XrAction h) { Action *p = (Action *)h; return (p >= g.actions && p < g.actions + MAX_ACTIONS && p->magic == MAGIC_ACTION) ? p : NULL; }

#define RT_SYSTEM_ID ((XrSystemId)1)

static inline uint32_t rt_min(uint32_t a, uint32_t b) { return a < b ? a : b; }
