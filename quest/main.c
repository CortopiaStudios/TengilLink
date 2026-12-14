// TengilLink Quest client.
// M0: OpenXR session on GLES 3 that clears both eyes to a slowly pulsing color.

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <android/log.h>
#include <android_native_app_glue.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <jni.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "tengillink", __VA_ARGS__)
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
    XrSpace space;
    XrSessionState state;
    bool running;
    bool exit_requested;
    Swapchain eyes[EYES];
} Client;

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

static bool xr_init(Client *c)
{
    PFN_xrInitializeLoaderKHR xrInitializeLoaderKHR = NULL;
    CHECK(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction *)&xrInitializeLoaderKHR));
    XrLoaderInitInfoAndroidKHR loader_info = { XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR };
    loader_info.applicationVM = c->app->activity->vm;
    loader_info.applicationContext = c->app->activity->clazz;
    CHECK(xrInitializeLoaderKHR((XrLoaderInitInfoBaseHeaderKHR *)&loader_info));

    const char *extensions[] = { XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME, XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME };
    XrInstanceCreateInfoAndroidKHR android_info = { XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR };
    android_info.applicationVM = c->app->activity->vm;
    android_info.applicationActivity = c->app->activity->clazz;
    XrInstanceCreateInfo ici = { XR_TYPE_INSTANCE_CREATE_INFO };
    ici.next = &android_info;
    strcpy(ici.applicationInfo.applicationName, "TengilLink");
    ici.applicationInfo.applicationVersion = 1;
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ici.enabledExtensionCount = sizeof(extensions) / sizeof(extensions[0]);
    ici.enabledExtensionNames = extensions;
    CHECK(xrCreateInstance(&ici, &c->instance));

    XrSystemGetInfo sgi = { XR_TYPE_SYSTEM_GET_INFO };
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    CHECK(xrGetSystem(c->instance, &sgi, &c->system));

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

    XrReferenceSpaceCreateInfo rsci = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rsci.poseInReferenceSpace.orientation.w = 1.0f;
    CHECK(xrCreateReferenceSpace(c->session, &rsci, &c->space));

    uint32_t view_count = 0;
    XrViewConfigurationView views[EYES] = { { XR_TYPE_VIEW_CONFIGURATION_VIEW }, { XR_TYPE_VIEW_CONFIGURATION_VIEW } };
    CHECK(xrEnumerateViewConfigurationViews(c->instance, c->system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, EYES, &view_count, views));

    int64_t formats[128];
    uint32_t format_count = 0;
    CHECK(xrEnumerateSwapchainFormats(c->session, 0, &format_count, NULL));
    if (format_count > 128) format_count = 128;
    CHECK(xrEnumerateSwapchainFormats(c->session, format_count, &format_count, formats));
    int64_t format = formats[0];
    for (uint32_t i = 0; i < format_count; i++) if (formats[i] == GL_SRGB8_ALPHA8) format = GL_SRGB8_ALPHA8;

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

    LOG("OpenXR ready: %dx%d per eye, format 0x%llx", c->eyes[0].width, c->eyes[0].height, (long long)format);
    return true;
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
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            c->exit_requested = true;
        }
        ev.type = XR_TYPE_EVENT_DATA_BUFFER;
    }
}

static void xr_frame(Client *c)
{
    XrFrameState fs = { XR_TYPE_FRAME_STATE };
    if (XR_FAILED(xrWaitFrame(c->session, NULL, &fs))) return;
    if (XR_FAILED(xrBeginFrame(c->session, NULL))) return;

    XrView views[EYES] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
    XrCompositionLayerProjectionView proj_views[EYES];
    XrCompositionLayerProjection layer = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
    const XrCompositionLayerBaseHeader *layers[1] = { (const XrCompositionLayerBaseHeader *)&layer };
    uint32_t layer_count = 0;

    if (fs.shouldRender) {
        XrViewState vs = { XR_TYPE_VIEW_STATE };
        XrViewLocateInfo vli = { XR_TYPE_VIEW_LOCATE_INFO };
        vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        vli.displayTime = fs.predictedDisplayTime;
        vli.space = c->space;
        uint32_t view_count = 0;
        if (XR_SUCCEEDED(xrLocateViews(c->session, &vli, &vs, EYES, &view_count, views))) {
            float t = (float)((double)fs.predictedDisplayTime * 1e-9);
            float pulse = 0.5f + 0.5f * sinf(t * 2.0f);
            for (int eye = 0; eye < EYES; eye++) {
                Swapchain *s = &c->eyes[eye];
                uint32_t index = 0;
                XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
                wi.timeout = XR_INFINITE_DURATION;
                xrAcquireSwapchainImage(s->handle, NULL, &index);
                xrWaitSwapchainImage(s->handle, &wi);

                glBindFramebuffer(GL_FRAMEBUFFER, s->fbo[index]);
                glViewport(0, 0, s->width, s->height);
                glClearColor(0.05f, 0.25f + 0.35f * pulse, 0.35f + 0.25f * pulse, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);

                xrReleaseSwapchainImage(s->handle, NULL);

                memset(&proj_views[eye], 0, sizeof(proj_views[eye]));
                proj_views[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                proj_views[eye].pose = views[eye].pose;
                proj_views[eye].fov = views[eye].fov;
                proj_views[eye].subImage.swapchain = s->handle;
                proj_views[eye].subImage.imageRect.extent.width = s->width;
                proj_views[eye].subImage.imageRect.extent.height = s->height;
            }
            layer.space = c->space;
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
    Client c;
    memset(&c, 0, sizeof(c));
    c.app = app;
    app->userData = &c;
    app->onAppCmd = on_app_cmd;

    bool ok = egl_init(&c) && xr_init(&c);
    if (!ok) {
        LOG("init failed, exiting");
        ANativeActivity_finish(app->activity);
    }

    while (!app->destroyRequested) {
        int timeout = ok && (c.resumed || c.running) ? 0 : 100;
        struct android_poll_source *source = NULL;
        while (ALooper_pollOnce(timeout, NULL, NULL, (void **)&source) >= 0) {
            if (source) source->process(app, source);
            if (app->destroyRequested) break;
            timeout = 0;
        }
        if (app->destroyRequested || !ok) continue;

        xr_poll_events(&c);
        if (c.exit_requested) { ANativeActivity_finish(app->activity); c.exit_requested = false; }
        if (c.running) xr_frame(&c);
    }

    if (c.session) xrDestroySession(c.session);
    if (c.instance) xrDestroyInstance(c.instance);
    LOG("exit");
}
