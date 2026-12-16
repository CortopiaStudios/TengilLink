// TengilLink Quest client: shows the PC's video and sends head and controller tracking back.
// Rendering: each eye's half of the decoded frame is drawn into that eye's swapchain and submitted with
// the pose the PC rendered it with, so the Quest compositor reprojects it to the current head pose.

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "client.h"
#include <android_native_app_glue.h>
#include <GLES2/gl2ext.h>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#define XR_USE_TIMESPEC
#include <jni.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#define CHECK(call) do { XrResult r_ = (call); if (XR_FAILED(r_)) { LOG("%s failed: %d (%s:%d)", #call, r_, __FILE__, __LINE__); return false; } } while (0)

#define EYES 2
#define MAX_IMAGES 4

typedef struct {
    XrSwapchain handle;
    int32_t width, height;
    uint32_t image_count;
    XrSwapchainImageOpenGLESKHR images[MAX_IMAGES];
    GLuint fbo[MAX_IMAGES];
} Swapchain;

enum {
    A_GRIP, A_AIM, A_TRIGGER, A_SQUEEZE, A_STICK, A_STICK_CLICK, A_AX, A_BY, A_MENU,
    A_TOUCH_AX, A_TOUCH_BY, A_TOUCH_STICK, A_TOUCH_TRIGGER, A_TOUCH_THUMBREST, A_HAPTIC, A_COUNT
};

typedef struct {
    struct android_app *app;
    bool resumed;

    EGLDisplay egl_display;
    EGLConfig egl_config;
    EGLContext egl_context;
    EGLSurface egl_surface;

    XrInstance instance;
    XrSystemId system;
    XrSession session;
    XrSpace track_space;   // STAGE if the headset has one, else LOCAL: the space all poses on the wire are in
    XrSpace view_space;
    uint32_t recentered;   // TL_SPACE_* changed by a recenter the PC has not been told about yet
    XrTime recenter_time;  // when the change takes effect
    XrSessionState state;
    bool running;
    bool exit_requested;
    Swapchain eyes[EYES];
    char model[32];

    bool has_refresh;
    PFN_xrEnumerateDisplayRefreshRatesFB enumerate_refresh;
    PFN_xrGetDisplayRefreshRateFB get_refresh;
    PFN_xrRequestDisplayRefreshRateFB request_refresh;

    XrActionSet action_set;
    XrAction actions[A_COUNT];
    XrPath hand_path[2];
    XrSpace grip_space[2], aim_space[2];

    GLuint program;
    GLint u_rect, u_tex;
    GLuint idle_program;
    GLint u_idle_rect, u_idle_fov, u_idle_rot, u_idle_eye;
    int64_t last_video_time;  // client clock, when the last new video frame arrived
    GLuint vao;

    bool hello_sent;
    bool hello_final;   // sent with real eye poses
    DecFrame frame;
    uint64_t shown_seq;
    uint32_t checks_left;  // pixel checks logged after the first video frames
    uint32_t n_frames, n_rendered;
} Client;

static Client g;
static PFN_xrConvertTimespecTimeToTimeKHR g_timespec_to_time;

int64_t client_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    XrTime t = 0;
    if (g_timespec_to_time && XR_SUCCEEDED(g_timespec_to_time(g.instance, &ts, &t))) return t;
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

// --- EGL and the blit shader ----------------------------------------------------------

static bool egl_init(Client *c)
{
    c->egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(c->egl_display, NULL, NULL)) { LOG("eglInitialize failed"); return false; }
    const EGLint config_attribs[] = {
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_NONE,
    };
    EGLint n = 0;
    if (!eglChooseConfig(c->egl_display, config_attribs, &c->egl_config, 1, &n) || n == 0) { LOG("eglChooseConfig failed"); return false; }
    const EGLint context_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    c->egl_context = eglCreateContext(c->egl_display, c->egl_config, EGL_NO_CONTEXT, context_attribs);
    if (c->egl_context == EGL_NO_CONTEXT) { LOG("eglCreateContext failed"); return false; }
    const EGLint surface_attribs[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    c->egl_surface = eglCreatePbufferSurface(c->egl_display, c->egl_config, surface_attribs);
    if (!eglMakeCurrent(c->egl_display, c->egl_surface, c->egl_surface, c->egl_context)) { LOG("eglMakeCurrent failed"); return false; }
    return true;
}

// A full-screen triangle that samples one eye's part of the video frame.
// The video holds sRGB-encoded values; the swapchain is sRGB, so they are linearized before writing.
static const char *VS =
    "#version 300 es\n"
    "uniform vec4 rect;\n"  // u0, u_size, v_size, unused
    "out vec2 uv;\n"
    "void main() {\n"
    "    vec2 t = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "    uv = vec2(rect.x + t.x * rect.y, (1.0 - t.y) * rect.z);\n"
    "    gl_Position = vec4(t * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
static const char *FS =
    "#version 300 es\n"
    "#extension GL_OES_EGL_image_external_essl3 : require\n"
    "precision mediump float;\n"
    "uniform samplerExternalOES tex;\n"
    "in vec2 uv;\n"
    "out vec4 color;\n"
    "void main() {\n"
    "    vec3 c = texture(tex, uv).rgb;\n"
    "    color = vec4(mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c)), 1.0);\n"
    "}\n";

// Waiting screen (no app running on the PC): a dark room fixed in the tracking space, with a faint
// horizon and a floor grid, so the headset feels calm and steady rather than showing the test pattern.
static const char *IDLE_FS =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform vec4 tan_fov;\n"  // left, right, down, up (tangents)
    "uniform mat3 rot;\n"      // eye orientation in the tracking space
    "uniform vec4 eye_pulse;\n" // eye position (tracking space, floor at y = 0), pulse 0..1
    "in vec2 uv;\n"
    "out vec4 color;\n"
    "void main() {\n"
    "    vec2 t = vec2(uv.x, 1.0 - uv.y);\n"
    "    vec3 d = normalize(rot * vec3(mix(tan_fov.x, tan_fov.y, t.x), mix(tan_fov.z, tan_fov.w, t.y), -1.0));\n"
    "    vec3 sky = mix(vec3(0.010, 0.016, 0.034), vec3(0.003, 0.005, 0.012), clamp(d.y * 1.5, 0.0, 1.0));\n"
    "    vec3 c = mix(vec3(0.004, 0.004, 0.006), sky, smoothstep(-0.01, 0.01, d.y));\n"
    "    c += vec3(0.012, 0.022, 0.045) * exp(-abs(d.y) * 40.0) * (0.7 + 0.3 * eye_pulse.w);\n"
    "    if (d.y < -0.001) {\n"
    "        vec3 p = eye_pulse.xyz + d * (-eye_pulse.y / d.y);\n"
    "        vec2 g = abs(fract(p.xz) - 0.5);\n"
    "        float w = fwidth(p.x) + fwidth(p.z);\n"
    "        float line = 1.0 - smoothstep(0.0, w * 1.5, 0.5 - max(g.x, g.y));\n"
    "        float fade = exp(-length(p.xz - eye_pulse.xz) * 0.15);\n"
    "        c += vec3(0.010, 0.018, 0.035) * line * fade;\n"
    "    }\n"
    "    color = vec4(c, 1.0);\n"
    "}\n";

static GLuint shader(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        LOG("shader: %s", log);
    }
    return s;
}

static bool gl_init(Client *c)
{
    c->program = glCreateProgram();
    glAttachShader(c->program, shader(GL_VERTEX_SHADER, VS));
    glAttachShader(c->program, shader(GL_FRAGMENT_SHADER, FS));
    glLinkProgram(c->program);
    GLint ok = 0;
    glGetProgramiv(c->program, GL_LINK_STATUS, &ok);
    if (!ok) { LOG("program link failed"); return false; }
    c->u_rect = glGetUniformLocation(c->program, "rect");
    c->u_tex = glGetUniformLocation(c->program, "tex");
    c->idle_program = glCreateProgram();
    glAttachShader(c->idle_program, shader(GL_VERTEX_SHADER, VS));
    glAttachShader(c->idle_program, shader(GL_FRAGMENT_SHADER, IDLE_FS));
    glLinkProgram(c->idle_program);
    glGetProgramiv(c->idle_program, GL_LINK_STATUS, &ok);
    if (!ok) { LOG("idle program link failed"); return false; }
    c->u_idle_rect = glGetUniformLocation(c->idle_program, "rect");
    c->u_idle_fov = glGetUniformLocation(c->idle_program, "tan_fov");
    c->u_idle_rot = glGetUniformLocation(c->idle_program, "rot");
    c->u_idle_eye = glGetUniformLocation(c->idle_program, "eye_pulse");
    glGenVertexArrays(1, &c->vao);
    return true;
}

// --- OpenXR setup ------------------------------------------------------------------

static bool has_extension(const XrExtensionProperties *props, uint32_t count, const char *name)
{
    for (uint32_t i = 0; i < count; i++) if (!strcmp(props[i].extensionName, name)) return true;
    return false;
}

static XrPath path(Client *c, const char *s)
{
    XrPath p = XR_NULL_PATH;
    xrStringToPath(c->instance, s, &p);
    return p;
}

static bool action(Client *c, int id, const char *name, XrActionType type)
{
    XrActionCreateInfo aci = { XR_TYPE_ACTION_CREATE_INFO };
    aci.actionType = type;
    strcpy(aci.actionName, name);
    strcpy(aci.localizedActionName, name);
    aci.countSubactionPaths = 2;
    aci.subactionPaths = c->hand_path;
    CHECK(xrCreateAction(c->action_set, &aci, &c->actions[id]));
    return true;
}

static bool input_init(Client *c)
{
    XrActionSetCreateInfo asci = { XR_TYPE_ACTION_SET_CREATE_INFO };
    strcpy(asci.actionSetName, "tengillink");
    strcpy(asci.localizedActionSetName, "TengilLink");
    CHECK(xrCreateActionSet(c->instance, &asci, &c->action_set));
    c->hand_path[0] = path(c, "/user/hand/left");
    c->hand_path[1] = path(c, "/user/hand/right");

    static const struct { int id; const char *name; XrActionType type; const char *left, *right; } A[] = {
        { A_GRIP, "grip", XR_ACTION_TYPE_POSE_INPUT, "input/grip/pose", "input/grip/pose" },
        { A_AIM, "aim", XR_ACTION_TYPE_POSE_INPUT, "input/aim/pose", "input/aim/pose" },
        { A_TRIGGER, "trigger", XR_ACTION_TYPE_FLOAT_INPUT, "input/trigger/value", "input/trigger/value" },
        { A_SQUEEZE, "squeeze", XR_ACTION_TYPE_FLOAT_INPUT, "input/squeeze/value", "input/squeeze/value" },
        { A_STICK, "stick", XR_ACTION_TYPE_VECTOR2F_INPUT, "input/thumbstick", "input/thumbstick" },
        { A_STICK_CLICK, "stick_click", XR_ACTION_TYPE_BOOLEAN_INPUT, "input/thumbstick/click", "input/thumbstick/click" },
        { A_AX, "ax", XR_ACTION_TYPE_BOOLEAN_INPUT, "input/x/click", "input/a/click" },
        { A_BY, "by", XR_ACTION_TYPE_BOOLEAN_INPUT, "input/y/click", "input/b/click" },
        { A_MENU, "menu", XR_ACTION_TYPE_BOOLEAN_INPUT, "input/menu/click", NULL },
        { A_TOUCH_AX, "touch_ax", XR_ACTION_TYPE_BOOLEAN_INPUT, "input/x/touch", "input/a/touch" },
        { A_TOUCH_BY, "touch_by", XR_ACTION_TYPE_BOOLEAN_INPUT, "input/y/touch", "input/b/touch" },
        { A_TOUCH_STICK, "touch_stick", XR_ACTION_TYPE_BOOLEAN_INPUT, "input/thumbstick/touch", "input/thumbstick/touch" },
        { A_TOUCH_TRIGGER, "touch_trigger", XR_ACTION_TYPE_BOOLEAN_INPUT, "input/trigger/touch", "input/trigger/touch" },
        { A_TOUCH_THUMBREST, "touch_thumbrest", XR_ACTION_TYPE_BOOLEAN_INPUT, "input/thumbrest/touch", "input/thumbrest/touch" },
        { A_HAPTIC, "haptic", XR_ACTION_TYPE_VIBRATION_OUTPUT, "output/haptic", "output/haptic" },
    };
    XrActionSuggestedBinding bindings[2 * A_COUNT];
    uint32_t count = 0;
    char buf[128];
    for (uint32_t i = 0; i < sizeof(A) / sizeof(A[0]); i++) {
        if (!action(c, A[i].id, A[i].name, A[i].type)) return false;
        const char *suffix[2] = { A[i].left, A[i].right };
        for (int h = 0; h < 2; h++) {
            if (!suffix[h]) continue;
            snprintf(buf, sizeof(buf), "/user/hand/%s/%s", h ? "right" : "left", suffix[h]);
            bindings[count].action = c->actions[A[i].id];
            bindings[count].binding = path(c, buf);
            count++;
        }
    }
    XrInteractionProfileSuggestedBinding sb = { XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING };
    sb.interactionProfile = path(c, "/interaction_profiles/oculus/touch_controller");
    sb.countSuggestedBindings = count;
    sb.suggestedBindings = bindings;
    CHECK(xrSuggestInteractionProfileBindings(c->instance, &sb));

    XrSessionActionSetsAttachInfo attach = { XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO };
    attach.countActionSets = 1;
    attach.actionSets = &c->action_set;
    CHECK(xrAttachSessionActionSets(c->session, &attach));

    for (int h = 0; h < 2; h++) {
        XrActionSpaceCreateInfo asi = { XR_TYPE_ACTION_SPACE_CREATE_INFO };
        asi.subactionPath = c->hand_path[h];
        asi.poseInActionSpace.orientation.w = 1;
        asi.action = c->actions[A_GRIP];
        CHECK(xrCreateActionSpace(c->session, &asi, &c->grip_space[h]));
        asi.action = c->actions[A_AIM];
        CHECK(xrCreateActionSpace(c->session, &asi, &c->aim_space[h]));
    }
    return true;
}

static bool xr_init(Client *c)
{
    PFN_xrInitializeLoaderKHR xrInitializeLoaderKHR = NULL;
    CHECK(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction *)&xrInitializeLoaderKHR));
    XrLoaderInitInfoAndroidKHR loader_info = { XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR };
    loader_info.applicationVM = c->app->activity->vm;
    loader_info.applicationContext = c->app->activity->clazz;
    CHECK(xrInitializeLoaderKHR((XrLoaderInitInfoBaseHeaderKHR *)&loader_info));

    uint32_t ext_count = 0;
    CHECK(xrEnumerateInstanceExtensionProperties(NULL, 0, &ext_count, NULL));
    XrExtensionProperties *props = calloc(ext_count, sizeof(*props));
    for (uint32_t i = 0; i < ext_count; i++) props[i].type = XR_TYPE_EXTENSION_PROPERTIES;
    CHECK(xrEnumerateInstanceExtensionProperties(NULL, ext_count, &ext_count, props));
    c->has_refresh = has_extension(props, ext_count, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    bool has_timespec = has_extension(props, ext_count, XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME);
    free(props);

    const char *extensions[4] = { XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME, XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME };
    uint32_t n = 2;
    if (has_timespec) extensions[n++] = XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME;
    if (c->has_refresh) extensions[n++] = XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME;
    XrInstanceCreateInfoAndroidKHR android_info = { XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR };
    android_info.applicationVM = c->app->activity->vm;
    android_info.applicationActivity = c->app->activity->clazz;
    XrInstanceCreateInfo ici = { XR_TYPE_INSTANCE_CREATE_INFO };
    ici.next = &android_info;
    strcpy(ici.applicationInfo.applicationName, "TengilLink");
    ici.applicationInfo.applicationVersion = 1;
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ici.enabledExtensionCount = n;
    ici.enabledExtensionNames = extensions;
    CHECK(xrCreateInstance(&ici, &c->instance));
    if (has_timespec) xrGetInstanceProcAddr(c->instance, "xrConvertTimespecTimeToTimeKHR", (PFN_xrVoidFunction *)&g_timespec_to_time);
    if (c->has_refresh) {
        xrGetInstanceProcAddr(c->instance, "xrEnumerateDisplayRefreshRatesFB", (PFN_xrVoidFunction *)&c->enumerate_refresh);
        xrGetInstanceProcAddr(c->instance, "xrGetDisplayRefreshRateFB", (PFN_xrVoidFunction *)&c->get_refresh);
        xrGetInstanceProcAddr(c->instance, "xrRequestDisplayRefreshRateFB", (PFN_xrVoidFunction *)&c->request_refresh);
    }

    XrSystemGetInfo sgi = { XR_TYPE_SYSTEM_GET_INFO };
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    CHECK(xrGetSystem(c->instance, &sgi, &c->system));
    XrSystemProperties sp = { XR_TYPE_SYSTEM_PROPERTIES };
    CHECK(xrGetSystemProperties(c->instance, c->system, &sp));
    snprintf(c->model, sizeof(c->model), "%s", sp.systemName);

    PFN_xrGetOpenGLESGraphicsRequirementsKHR get_reqs = NULL;
    CHECK(xrGetInstanceProcAddr(c->instance, "xrGetOpenGLESGraphicsRequirementsKHR", (PFN_xrVoidFunction *)&get_reqs));
    XrGraphicsRequirementsOpenGLESKHR reqs = { XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR };
    CHECK(get_reqs(c->instance, c->system, &reqs));

    XrGraphicsBindingOpenGLESAndroidKHR binding = { XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR };
    binding.display = c->egl_display;
    binding.config = c->egl_config;
    binding.context = c->egl_context;
    XrSessionCreateInfo sci = { XR_TYPE_SESSION_CREATE_INFO };
    sci.next = &binding;
    sci.systemId = c->system;
    CHECK(xrCreateSession(c->instance, &sci, &c->session));

    XrReferenceSpaceType types[8];
    uint32_t type_count = 0;
    CHECK(xrEnumerateReferenceSpaces(c->session, 8, &type_count, types));
    XrReferenceSpaceCreateInfo rsci = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    rsci.poseInReferenceSpace.orientation.w = 1.0f;
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    for (uint32_t i = 0; i < type_count; i++) if (types[i] == XR_REFERENCE_SPACE_TYPE_STAGE) rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    CHECK(xrCreateReferenceSpace(c->session, &rsci, &c->track_space));
    LOG("tracking space: %s", rsci.referenceSpaceType == XR_REFERENCE_SPACE_TYPE_STAGE ? "STAGE" : "LOCAL");
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    CHECK(xrCreateReferenceSpace(c->session, &rsci, &c->view_space));

    uint32_t view_count = 0;
    XrViewConfigurationView views[EYES] = { { XR_TYPE_VIEW_CONFIGURATION_VIEW }, { XR_TYPE_VIEW_CONFIGURATION_VIEW } };
    CHECK(xrEnumerateViewConfigurationViews(c->instance, c->system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, EYES, &view_count, views));

    int64_t formats[128];
    uint32_t format_count = 0;
    CHECK(xrEnumerateSwapchainFormats(c->session, 0, &format_count, NULL));
    if (format_count > 128) format_count = 128;
    CHECK(xrEnumerateSwapchainFormats(c->session, format_count, &format_count, formats));
    int64_t format = 0;
    for (uint32_t i = 0; i < format_count; i++) if (formats[i] == GL_SRGB8_ALPHA8) format = GL_SRGB8_ALPHA8;
    if (!format) { LOG("no sRGB swapchain format"); return false; }

    for (int eye = 0; eye < EYES; eye++) {
        Swapchain *s = &c->eyes[eye];
        s->width = (int32_t)views[eye].recommendedImageRectWidth;
        s->height = (int32_t)views[eye].recommendedImageRectHeight;
        XrSwapchainCreateInfo swci = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
        swci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        swci.format = format;
        swci.sampleCount = 1;
        swci.width = (uint32_t)s->width;
        swci.height = (uint32_t)s->height;
        swci.faceCount = 1;
        swci.arraySize = 1;
        swci.mipCount = 1;
        CHECK(xrCreateSwapchain(c->session, &swci, &s->handle));
        for (int i = 0; i < MAX_IMAGES; i++) s->images[i].type = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR;
        CHECK(xrEnumerateSwapchainImages(s->handle, MAX_IMAGES, &s->image_count, (XrSwapchainImageBaseHeader *)s->images));
        glGenFramebuffers((GLsizei)s->image_count, s->fbo);
        for (uint32_t i = 0; i < s->image_count; i++) {
            glBindFramebuffer(GL_FRAMEBUFFER, s->fbo[i]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->images[i].image, 0);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    if (!input_init(c)) return false;
    LOG("OpenXR ready: %s, %dx%d per eye", c->model, c->eyes[0].width, c->eyes[0].height);
    return true;
}

// The headset description for HELLO. Sent at once with a guess for the eye poses if the views are not
// valid yet (nobody wears the headset), and again once they are, so connecting never waits for a person.
static void send_hello(Client *c, XrTime time)
{
    XrView views[EYES] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
    XrViewState vs = { XR_TYPE_VIEW_STATE };
    XrViewLocateInfo vli = { XR_TYPE_VIEW_LOCATE_INFO };
    vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    vli.displayTime = time;
    vli.space = c->view_space;
    uint32_t n = 0;
    bool valid = XR_SUCCEEDED(xrLocateViews(c->session, &vli, &vs, EYES, &n, views)) && (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) &&
                 views[0].fov.angleRight > views[0].fov.angleLeft;
    if (c->hello_sent && !valid) return;

    tl_hmd h;
    memset(&h, 0, sizeof(h));
    h.eye_width = (uint32_t)c->eyes[0].width;
    h.eye_height = (uint32_t)c->eyes[0].height;
    for (int e = 0; e < EYES; e++) {
        if (valid) {
            h.fov[e] = views[e].fov;
            h.eye_in_head[e] = views[e].pose;
        } else {  // Quest 3-like guess, replaced as soon as the views are valid
            XrFovf f = { e ? -0.70f : -0.94f, e ? 0.94f : 0.70f, 0.77f, -0.96f };
            h.fov[e] = f;
            h.eye_in_head[e].orientation.w = 1;
            h.eye_in_head[e].position.x = e ? 0.0315f : -0.0315f;
        }
    }
    h.refresh_current = 72;
    if (c->has_refresh) {
        c->get_refresh(c->session, &h.refresh_current);
        c->enumerate_refresh(c->session, TL_MAX_REFRESH, &h.refresh_count, h.refresh);
    }
    snprintf(h.model, sizeof(h.model), "%s", c->model);
    net_set_hello(&h);
    c->hello_sent = true;
    c->hello_final = valid;
    LOG("hello%s: %ux%u, %.0f Hz, %u rates", valid ? "" : " (eye poses guessed)", h.eye_width, h.eye_height, h.refresh_current, h.refresh_count);
}

static void set_refresh(Client *c, float hz)
{
    if (!c->has_refresh || hz <= 0) return;
    XrResult r = c->request_refresh(c->session, hz);
    LOG("refresh %.1f Hz requested: %d", hz, r);
}

static void xr_poll_events(Client *c)
{
    XrEventDataBuffer ev = { XR_TYPE_EVENT_DATA_BUFFER };
    while (xrPollEvent(c->instance, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const XrEventDataSessionStateChanged *e = (const XrEventDataSessionStateChanged *)&ev;
            c->state = e->state;
            LOG("session state %d", c->state);
            if (c->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo sbi = { XR_TYPE_SESSION_BEGIN_INFO };
                sbi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                if (XR_SUCCEEDED(xrBeginSession(c->session, &sbi))) c->running = true;
            } else if (c->state == XR_SESSION_STATE_STOPPING) {
                xrEndSession(c->session);
                c->running = false;
            } else if (c->state == XR_SESSION_STATE_EXITING || c->state == XR_SESSION_STATE_LOSS_PENDING) {
                c->exit_requested = true;
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB) {
            const XrEventDataDisplayRefreshRateChangedFB *e = (const XrEventDataDisplayRefreshRateChangedFB *)&ev;
            LOG("refresh rate now %.1f Hz", e->toDisplayRefreshRate);
            tl_msg_refresh m = { e->toDisplayRefreshRate, 0 };
            net_send(TL_MSG_REFRESH, &m, sizeof(m));
            c->hello_final = false;  // HELLO carries the current rate, for a connection made later
        } else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            const XrEventDataReferenceSpaceChangePending *e = (const XrEventDataReferenceSpaceChangePending *)&ev;
            LOG("reference space %d changes in %.1f ms", e->referenceSpaceType, (e->changeTime - client_now()) / 1e6);
            if (e->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL) c->recentered |= TL_SPACE_LOCAL;
            if (e->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_STAGE) c->recentered |= TL_SPACE_STAGE;
            if (e->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR) c->recentered |= TL_SPACE_LOCAL_FLOOR;
            if (e->changeTime > c->recenter_time) c->recenter_time = e->changeTime;
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            c->exit_requested = true;
        }
        ev.type = XR_TYPE_EVENT_DATA_BUFFER;
    }
}

// --- tracking and input ---------------------------------------------------------------

static void sample(Client *c, XrSpace space, XrTime time, tl_sample *out)
{
    XrSpaceVelocity vel = { XR_TYPE_SPACE_VELOCITY };
    XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
    loc.next = &vel;
    memset(out, 0, sizeof(*out));
    out->time = time;
    out->pose.orientation.w = 1;
    if (XR_FAILED(xrLocateSpace(space, c->track_space, time, &loc))) return;
    XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    if ((loc.locationFlags & need) != need) return;
    out->pose = loc.pose;
    out->flags = TL_POSE_VALID;
    if (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT) out->flags |= TL_POSE_TRACKED;
    if ((vel.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) && (vel.velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT)) {
        out->lin_vel = vel.linearVelocity;
        out->ang_vel = vel.angularVelocity;
        out->flags |= TL_VEL_VALID;
    }
}

static bool get_bool(Client *c, int a, int h)
{
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    gi.action = c->actions[a];
    gi.subactionPath = c->hand_path[h];
    XrActionStateBoolean s = { XR_TYPE_ACTION_STATE_BOOLEAN };
    return XR_SUCCEEDED(xrGetActionStateBoolean(c->session, &gi, &s)) && s.isActive && s.currentState;
}

static float get_float(Client *c, int a, int h)
{
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    gi.action = c->actions[a];
    gi.subactionPath = c->hand_path[h];
    XrActionStateFloat s = { XR_TYPE_ACTION_STATE_FLOAT };
    return XR_SUCCEEDED(xrGetActionStateFloat(c->session, &gi, &s)) && s.isActive ? s.currentState : 0.0f;
}

static void send_tracking(Client *c, XrTime time)
{
    XrActiveActionSet active = { c->action_set, XR_NULL_PATH };
    XrActionsSyncInfo si = { XR_TYPE_ACTIONS_SYNC_INFO };
    si.countActiveActionSets = 1;
    si.activeActionSets = &active;
    bool focused = XR_SUCCEEDED(xrSyncActions(c->session, &si)) && c->state == XR_SESSION_STATE_FOCUSED;

    tl_tracking t;
    memset(&t, 0, sizeof(t));
    sample(c, c->view_space, time, &t.head);
    for (int h = 0; h < 2; h++) {
        tl_hand *hand = &t.hand[h];
        XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
        gi.action = c->actions[A_GRIP];
        gi.subactionPath = c->hand_path[h];
        XrActionStatePose ps = { XR_TYPE_ACTION_STATE_POSE };
        hand->active = focused && XR_SUCCEEDED(xrGetActionStatePose(c->session, &gi, &ps)) && ps.isActive;
        if (!hand->active) continue;
        sample(c, c->grip_space[h], time, &hand->grip);
        sample(c, c->aim_space[h], time, &hand->aim);
        hand->trigger = get_float(c, A_TRIGGER, h);
        hand->squeeze = get_float(c, A_SQUEEZE, h);
        gi.action = c->actions[A_STICK];
        XrActionStateVector2f v = { XR_TYPE_ACTION_STATE_VECTOR2F };
        if (XR_SUCCEEDED(xrGetActionStateVector2f(c->session, &gi, &v)) && v.isActive) {
            hand->stick_x = v.currentState.x;
            hand->stick_y = v.currentState.y;
        }
        if (get_bool(c, A_AX, h)) hand->buttons |= TL_BTN_AX;
        if (get_bool(c, A_BY, h)) hand->buttons |= TL_BTN_BY;
        if (h == 0 && get_bool(c, A_MENU, h)) hand->buttons |= TL_BTN_MENU;
        if (get_bool(c, A_STICK_CLICK, h)) hand->buttons |= TL_BTN_STICK;
        if (get_bool(c, A_TOUCH_AX, h)) hand->touches |= TL_TOUCH_AX;
        if (get_bool(c, A_TOUCH_BY, h)) hand->touches |= TL_TOUCH_BY;
        if (get_bool(c, A_TOUCH_STICK, h)) hand->touches |= TL_TOUCH_STICK;
        if (get_bool(c, A_TOUCH_TRIGGER, h)) hand->touches |= TL_TOUCH_TRIGGER;
        if (get_bool(c, A_TOUCH_THUMBREST, h)) hand->touches |= TL_TOUCH_THUMBREST;
    }
    net_send(TL_MSG_TRACKING, &t, sizeof(t));

    // Told only once the sample above is in the new space, so the app reads poses that match the event.
    if (c->recentered && time >= c->recenter_time) {
        tl_msg_recenter m = { c->recentered };
        if (net_send(TL_MSG_RECENTER, &m, sizeof(m))) c->recentered = 0;
    }
}

static void apply_haptics(Client *c)
{
    tl_msg_haptic m;
    while (net_take_haptic(&m)) {
        if (m.hand > 1) continue;
        XrHapticActionInfo hi = { XR_TYPE_HAPTIC_ACTION_INFO };
        hi.action = c->actions[A_HAPTIC];
        hi.subactionPath = c->hand_path[m.hand];
        if (m.amplitude <= 0) {
            xrStopHapticFeedback(c->session, &hi);
            continue;
        }
        XrHapticVibration v = { XR_TYPE_HAPTIC_VIBRATION };
        v.amplitude = m.amplitude;
        v.frequency = m.frequency > 0 ? m.frequency : XR_FREQUENCY_UNSPECIFIED;
        v.duration = m.duration_ns > 0 ? m.duration_ns : XR_MIN_HAPTIC_DURATION;
        xrApplyHapticFeedback(c->session, &hi, (const XrHapticBaseHeader *)&v);
    }
}

// --- frame ---------------------------------------------------------------------------

// Logs a few pixels of what was drawn, so the picture can be checked from logcat.
static void log_pixels(Client *c, int eye, uint32_t index)
{
    Swapchain *s = &c->eyes[eye];
    glBindFramebuffer(GL_FRAMEBUFFER, s->fbo[index]);
    uint8_t marker[4], bar[4];
    glReadPixels(s->width / 2, s->height - s->height / 6 - 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, marker);  // eye marker, near the top
    glReadPixels(s->width / 8 + 4, s->height / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, bar);                 // first color bar
    LOG("pixels eye %d: marker %u,%u,%u  bar %u,%u,%u", eye, marker[0], marker[1], marker[2], bar[0], bar[1], bar[2]);
}

static void xr_frame(Client *c)
{
    XrFrameState fs = { XR_TYPE_FRAME_STATE };
    if (XR_FAILED(xrWaitFrame(c->session, NULL, &fs))) return;
    if (XR_FAILED(xrBeginFrame(c->session, NULL))) return;
    c->n_frames++;
    if (fs.shouldRender) c->n_rendered++;

    if (!c->hello_final) send_hello(c, fs.predictedDisplayTime);
    float hz = net_take_refresh();
    if (hz > 0) set_refresh(c, hz);
    if (net_connected()) send_tracking(c, fs.predictedDisplayTime);
    apply_haptics(c);

    if (dec_update(&c->frame) && c->frame.seq != c->shown_seq) {
        c->last_video_time = client_now();
        if (!c->shown_seq) c->checks_left = 3;
        c->shown_seq = c->frame.seq;
        tl_msg_stats st = { c->frame.info.frame, c->frame.received, c->frame.decoded, fs.predictedDisplayTime };
        net_send(TL_MSG_STATS, &st, sizeof(st));
    }

    XrCompositionLayerProjectionView proj_views[EYES];
    XrCompositionLayerProjection layer = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
    const XrCompositionLayerBaseHeader *layers[1] = { (const XrCompositionLayerBaseHeader *)&layer };
    uint32_t layer_count = 0;
    // Waiting screen: before any video, when the PC says no app is running, or when the PC went quiet.
    bool idle = c->frame.seq == 0 || (c->frame.info.flags & TL_FRAME_IDLE) || client_now() - c->last_video_time > 2000000000ll;
    bool video = !idle;
    bool head_locked = video && (c->frame.info.flags & TL_FRAME_PATTERN);

    if (fs.shouldRender) {
        XrView views[EYES] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
        XrViewState vs = { XR_TYPE_VIEW_STATE };
        XrViewLocateInfo vli = { XR_TYPE_VIEW_LOCATE_INFO };
        vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        vli.displayTime = fs.predictedDisplayTime;
        vli.space = head_locked ? c->view_space : c->track_space;
        uint32_t view_count = 0;
        if (XR_SUCCEEDED(xrLocateViews(c->session, &vli, &vs, EYES, &view_count, views))) {
            bool check = video && c->checks_left > 0 && (c->frame.info.flags & TL_FRAME_PATTERN);
            for (int eye = 0; eye < EYES; eye++) {
                Swapchain *s = &c->eyes[eye];
                uint32_t index = 0;
                XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
                wi.timeout = XR_INFINITE_DURATION;
                xrAcquireSwapchainImage(s->handle, NULL, &index);
                xrWaitSwapchainImage(s->handle, &wi);

                glBindFramebuffer(GL_FRAMEBUFFER, s->fbo[index]);
                glViewport(0, 0, s->width, s->height);
                if (video) {
                    glUseProgram(c->program);
                    glActiveTexture(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_EXTERNAL_OES, c->frame.tex);
                    glUniform1i(c->u_tex, 0);
                    glUniform4f(c->u_rect, eye * 0.5f * c->frame.u_scale, 0.5f * c->frame.u_scale, c->frame.v_scale, 0);
                    glBindVertexArray(c->vao);
                    glDrawArrays(GL_TRIANGLES, 0, 3);
                    glBindVertexArray(0);
                    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
                } else {
                    XrQuaternionf q = views[eye].pose.orientation;
                    float m[9] = {  // column-major rotation matrix of q
                        1 - 2 * (q.y * q.y + q.z * q.z), 2 * (q.x * q.y + q.z * q.w), 2 * (q.x * q.z - q.y * q.w),
                        2 * (q.x * q.y - q.z * q.w), 1 - 2 * (q.x * q.x + q.z * q.z), 2 * (q.y * q.z + q.x * q.w),
                        2 * (q.x * q.z + q.y * q.w), 2 * (q.y * q.z - q.x * q.w), 1 - 2 * (q.x * q.x + q.y * q.y),
                    };
                    XrVector3f p = views[eye].pose.position;
                    if (p.y < 0.3f) p.y = 1.6f;  // LOCAL space (no floor): assume standing height
                    float pulse = 0.5f + 0.5f * sinf((float)((double)fs.predictedDisplayTime * 1e-9) * 1.0f);
                    XrFovf f = views[eye].fov;
                    glUseProgram(c->idle_program);
                    glUniform4f(c->u_idle_rect, 0, 1, 1, 0);
                    glUniform4f(c->u_idle_fov, tanf(f.angleLeft), tanf(f.angleRight), tanf(f.angleDown), tanf(f.angleUp));
                    glUniformMatrix3fv(c->u_idle_rot, 1, GL_FALSE, m);
                    glUniform4f(c->u_idle_eye, p.x, p.y, p.z, pulse);
                    glBindVertexArray(c->vao);
                    glDrawArrays(GL_TRIANGLES, 0, 3);
                    glBindVertexArray(0);
                }
                if (check) log_pixels(c, eye, index);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                xrReleaseSwapchainImage(s->handle, NULL);

                memset(&proj_views[eye], 0, sizeof(proj_views[eye]));
                proj_views[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                if (head_locked || idle) {  // drawn here at the located views (idle: tracking space)
                    proj_views[eye].pose = views[eye].pose;
                    proj_views[eye].fov = views[eye].fov;
                } else {
                    proj_views[eye].pose = c->frame.info.eye_pose[eye];
                    proj_views[eye].fov = c->frame.info.fov[eye];
                }
                proj_views[eye].subImage.swapchain = s->handle;
                proj_views[eye].subImage.imageRect.extent.width = s->width;
                proj_views[eye].subImage.imageRect.extent.height = s->height;
            }
            if (check) c->checks_left--;
            layer.space = head_locked ? c->view_space : c->track_space;
            layer.viewCount = EYES;
            layer.views = proj_views;
            layer_count = 1;
        }
    }

    XrFrameEndInfo fei = { XR_TYPE_FRAME_END_INFO };
    fei.displayTime = fs.predictedDisplayTime;
    fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    fei.layerCount = layer_count;
    fei.layers = layers;
    xrEndFrame(c->session, &fei);
}

static void on_app_cmd(struct android_app *app, int32_t cmd)
{
    Client *c = (Client *)app->userData;
    if (cmd == APP_CMD_RESUME) c->resumed = true;
    if (cmd == APP_CMD_PAUSE) c->resumed = false;
}

void android_main(struct android_app *app)
{
    memset(&g, 0, sizeof(g));
    g.app = app;
    app->userData = &g;
    app->onAppCmd = on_app_cmd;

    bool ok = egl_init(&g) && gl_init(&g) && xr_init(&g);
    if (!ok) {
        LOG("init failed, exiting");
        ANativeActivity_finish(app->activity);
    } else {
        dec_new_context();  // android_main may run again in the same process, with a new EGL context
        net_start();
    }

    while (!app->destroyRequested) {
        int timeout = ok && (g.resumed || g.running) ? 0 : 100;
        struct android_poll_source *source = NULL;
        while (ALooper_pollOnce(timeout, NULL, NULL, (void **)&source) >= 0) {
            if (source) source->process(app, source);
            if (app->destroyRequested) break;
            timeout = 0;
        }
        if (app->destroyRequested || !ok) continue;

        static int64_t last_status;
        int64_t now = client_now();
        if (now - last_status > 2000000000ll) {
            last_status = now;
            LOG("status: session state %d, running %d, resumed %d, %u XR frames (%u rendered), shown seq %llu", g.state, g.running, g.resumed,
                g.n_frames, g.n_rendered, (unsigned long long)g.shown_seq);
            dec_log_status();
        }
        xr_poll_events(&g);
        if (g.exit_requested) { ANativeActivity_finish(app->activity); g.exit_requested = false; }
        if (g.running) xr_frame(&g);
        else dec_drain();
    }

    if (g.session) xrDestroySession(g.session);
    if (g.instance) xrDestroyInstance(g.instance);
    LOG("exit");
}
