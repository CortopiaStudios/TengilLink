// Session lifecycle, frame loop, spaces and views.

#include "rt.h"

#define DEFAULT_LATENCY_NS 45000000ll   // submit -> photon guess until the server measures it
#define MAX_EXTRAPOLATION_S 0.08f

static const XrPosef k_default_head = { { 0, 0, 0, 1 }, { 0, 1.6f, 0 } };

// --- session -----------------------------------------------------------------

RT_API rt_xrCreateSession(XrInstance instance, const XrSessionCreateInfo *createInfo, XrSession *session)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (!createInfo || !session || createInfo->type != XR_TYPE_SESSION_CREATE_INFO) return XR_ERROR_VALIDATION_FAILURE;
    if (createInfo->systemId != RT_SYSTEM_ID) return XR_ERROR_SYSTEM_INVALID;
    if (g.session_alive) return XR_ERROR_LIMIT_REACHED;
    if (!g.instance.requirements_called) return XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING;

    const XrGraphicsBindingD3D12KHR *binding = NULL;
    for (const XrBaseInStructure *p = (const XrBaseInStructure *)createInfo->next; p; p = p->next)
        if (p->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) binding = (const XrGraphicsBindingD3D12KHR *)p;
    if (!binding) return XR_ERROR_GRAPHICS_DEVICE_INVALID;

    Session *s = &g.session;
    s->magic = MAGIC_SESSION;
    s->state = XR_SESSION_STATE_UNKNOWN;
    s->running = false;
    s->exit_requested = false;
    s->waited = s->begun = 0;
    s->in_progress = false;
    s->last_wake = 0;
    s->last_display_time = 0;
    s->local_in_stage = k_default_head;
    s->attached = false;
    s->profile = XR_NULL_PATH;
    InitializeConditionVariable(&s->frame_cv);

    XrResult r = rt_d3d12_session_create(s, binding);
    if (XR_FAILED(r)) { s->magic = 0; return r; }

    g.session_alive = true;
    rt_push_session_state(XR_SESSION_STATE_IDLE);
    rt_push_session_state(XR_SESSION_STATE_READY);
    *session = (XrSession)s;
    rt_log("xrCreateSession");
    return XR_SUCCESS;
}

RT_API rt_xrDestroySession(XrSession session)
{
    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    for (uint32_t i = 0; i < MAX_SWAPCHAINS; i++) if (g.swapchains[i].magic == MAGIC_SWAPCHAIN) rt_swapchain_destroy(&g.swapchains[i]);
    for (uint32_t i = 0; i < MAX_SPACES; i++) g.spaces[i].magic = 0;
    rt_input_session_destroy(s);
    rt_d3d12_session_destroy(s);
    if (g.shm) InterlockedExchange(&g.shm->session_running, 0);
    s->magic = 0;
    g.session_alive = false;
    WakeAllConditionVariable(&s->frame_cv);
    rt_log("xrDestroySession");
    return XR_SUCCESS;
}

// LOCAL: at the current head position, yaw only, gravity aligned.
static void local_at_head(Session *s)
{
    tl_tracking t;
    if (rt_tracking(&t) && (t.head.flags & TL_POSE_VALID)) {
        XrQuaternionf q = t.head.pose.orientation;
        float yaw = atan2f(2.0f * (q.w * q.y + q.x * q.z), 1.0f - 2.0f * (q.y * q.y + q.x * q.x));
        s->local_in_stage = tl_pose(tl_quat(0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f)), t.head.pose.position);
    }
}

// The headset was recentered. Reports the same reference spaces the headset did, as its own runtime would.
void rt_recenter(Session *s, uint32_t spaces)
{
    local_at_head(s);
    struct { uint32_t bit; XrReferenceSpaceType type; } map[] = {
        { TL_SPACE_LOCAL, XR_REFERENCE_SPACE_TYPE_LOCAL },
        { TL_SPACE_STAGE, XR_REFERENCE_SPACE_TYPE_STAGE },
        { TL_SPACE_LOCAL_FLOOR, XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR },
    };
    for (auto &m : map) {
        if (!(spaces & m.bit)) continue;
        if (m.bit == TL_SPACE_LOCAL_FLOOR && !g.instance.api_1_1) continue;
        XrEventDataReferenceSpaceChangePending e = { XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING };
        e.session = (XrSession)s;
        e.referenceSpaceType = m.type;
        e.changeTime = tl_now_ns();
        e.poseValid = XR_FALSE;
        e.poseInPreviousSpace = tl_pose_identity();
        rt_push_event(&e, sizeof(e));
        rt_log("recentered: reference space %d changed", m.type);
    }
}

RT_API rt_xrBeginSession(XrSession session, const XrSessionBeginInfo *beginInfo)
{
    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!beginInfo || beginInfo->type != XR_TYPE_SESSION_BEGIN_INFO) return XR_ERROR_VALIDATION_FAILURE;
    if (s->running) return XR_ERROR_SESSION_RUNNING;
    if (s->state != XR_SESSION_STATE_READY) return XR_ERROR_SESSION_NOT_READY;
    if (beginInfo->primaryViewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;

    local_at_head(s);
    if (g.shm) InterlockedExchange(&g.shm->recentered, 0);  // from before this session

    s->running = true;
    s->exit_requested = false;
    s->waited = s->begun = 0;
    s->in_progress = false;
    rt_push_session_state(XR_SESSION_STATE_SYNCHRONIZED);
    rt_push_session_state(XR_SESSION_STATE_VISIBLE);
    rt_push_session_state(XR_SESSION_STATE_FOCUSED);
    if (g.shm) InterlockedExchange(&g.shm->session_running, 1);
    return XR_SUCCESS;
}

RT_API rt_xrEndSession(XrSession session)
{
    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    if (s->state != XR_SESSION_STATE_STOPPING) return XR_ERROR_SESSION_NOT_STOPPING;
    s->running = false;
    WakeAllConditionVariable(&s->frame_cv);
    if (g.shm) InterlockedExchange(&g.shm->session_running, 0);
    rt_push_session_state(XR_SESSION_STATE_IDLE);
    if (s->exit_requested) rt_push_session_state(XR_SESSION_STATE_EXITING);
    else rt_push_session_state(XR_SESSION_STATE_READY);
    return XR_SUCCESS;
}

RT_API rt_xrRequestExitSession(XrSession session)
{
    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    s->exit_requested = true;
    if (s->state == XR_SESSION_STATE_FOCUSED) rt_push_session_state(XR_SESSION_STATE_VISIBLE);
    if (s->state == XR_SESSION_STATE_VISIBLE) rt_push_session_state(XR_SESSION_STATE_SYNCHRONIZED);
    rt_push_session_state(XR_SESSION_STATE_STOPPING);
    return XR_SUCCESS;
}

// --- frame loop --------------------------------------------------------------

static void sleep_until(int64_t t)
{
    static thread_local HANDLE timer;
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    int64_t now = tl_now_ns();
    if (t <= now) return;
    LARGE_INTEGER due;
    due.QuadPart = -(t - now) / 100;
    if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(timer, 1000);
    else Sleep((DWORD)((t - now) / 1000000));
}

RT_API rt_xrWaitFrame(XrSession session, const XrFrameWaitInfo *frameWaitInfo, XrFrameState *frameState)
{
    (void)frameWaitInfo;
    int64_t wake, period, latency;
    {
        Lock l;
        Session *s = rt_session(session);
        if (!s) return XR_ERROR_HANDLE_INVALID;
        if (!frameState || frameState->type != XR_TYPE_FRAME_STATE) return XR_ERROR_VALIDATION_FAILURE;
        if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
        while (s->running && s->waited != s->begun) SleepConditionVariableCS(&s->frame_cv, &g.lock, 100);
        if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;

        period = (int64_t)(1e9 / rt_refresh());
        int64_t now = tl_now_ns();
        int64_t vsync = g.shm ? g.shm->vsync_time : 0;
        int64_t vperiod = g.shm ? g.shm->vsync_period : 0;
        if (vsync && vperiod && g.shm->client_connected) {
            // Phase-lock to the headset's vsync: wake on the next client vsync after the previous wake.
            period = vperiod;
            int64_t base = s->last_wake + period / 2;
            if (base < now) base = now;
            int64_t d = base - vsync;
            int64_t k = d >= 0 ? (d + period - 1) / period : -((-d) / period);  // ceil(d / period)
            wake = vsync + k * period;
        } else {
            wake = s->last_wake + period;
            if (wake < now - period) wake = now;
        }
        s->last_wake = wake;
        latency = (g.shm && g.shm->latency_ns > 0) ? g.shm->latency_ns : DEFAULT_LATENCY_NS;
    }

    sleep_until(wake);

    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_SESSION_LOST;
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    int64_t display = wake + latency;
    if (display <= s->last_display_time) display = s->last_display_time + 1;
    s->last_display_time = display;
    s->pending_display_time = display;
    s->pending_wait_time = tl_now_ns();
    s->waited++;
    frameState->predictedDisplayTime = display;
    frameState->predictedDisplayPeriod = period;
    frameState->shouldRender = (s->state == XR_SESSION_STATE_VISIBLE || s->state == XR_SESSION_STATE_FOCUSED) ? XR_TRUE : XR_FALSE;
    return XR_SUCCESS;
}

RT_API rt_xrBeginFrame(XrSession session, const XrFrameBeginInfo *frameBeginInfo)
{
    (void)frameBeginInfo;
    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    if (s->waited == s->begun) return XR_ERROR_CALL_ORDER_INVALID;
    XrResult r = s->in_progress ? XR_FRAME_DISCARDED : XR_SUCCESS;
    s->in_progress = true;
    s->begun = s->waited;
    s->frame_display_time = s->pending_display_time;
    s->frame_wait_time = s->pending_wait_time;
    WakeAllConditionVariable(&s->frame_cv);
    return r;
}

RT_API rt_xrEndFrame(XrSession session, const XrFrameEndInfo *frameEndInfo)
{
    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!frameEndInfo || frameEndInfo->type != XR_TYPE_FRAME_END_INFO) return XR_ERROR_VALIDATION_FAILURE;
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    if (!s->in_progress) return XR_ERROR_CALL_ORDER_INVALID;
    if (frameEndInfo->displayTime <= 0) return XR_ERROR_TIME_INVALID;
    if (frameEndInfo->environmentBlendMode != XR_ENVIRONMENT_BLEND_MODE_OPAQUE) return XR_ERROR_ENVIRONMENT_BLEND_MODE_UNSUPPORTED;
    if (frameEndInfo->layerCount > XR_MIN_COMPOSITION_LAYERS_SUPPORTED) return XR_ERROR_LAYER_LIMIT_EXCEEDED;

    const XrCompositionLayerProjection *proj = NULL;
    for (uint32_t i = 0; i < frameEndInfo->layerCount; i++) {
        const XrCompositionLayerBaseHeader *layer = frameEndInfo->layers[i];
        if (!layer) return XR_ERROR_LAYER_INVALID;
        if (!rt_space(layer->space)) return XR_ERROR_HANDLE_INVALID;
        if (layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            const XrCompositionLayerProjection *p = (const XrCompositionLayerProjection *)layer;
            if (p->viewCount != 2) return XR_ERROR_VALIDATION_FAILURE;
            for (uint32_t v = 0; v < 2; v++) {
                Swapchain *sc = rt_swapchain(p->views[v].subImage.swapchain);
                if (!sc) return XR_ERROR_HANDLE_INVALID;
                if (sc->last_released < 0) return XR_ERROR_LAYER_INVALID;
                if (p->views[v].subImage.imageArrayIndex >= sc->info.arraySize) return XR_ERROR_VALIDATION_FAILURE;
            }
            if (!proj) proj = p;
        }
    }

    if (proj) {
        XrPosef space_pose;
        uint32_t flags = 0;
        XrVector3f lin, ang;
        rt_space_pose(rt_space(proj->space), frameEndInfo->displayTime, &space_pose, &flags, &lin, &ang);
        XrPosef eye_stage[2];
        for (int e = 0; e < 2; e++) eye_stage[e] = tl_pose_mul(space_pose, proj->views[e].pose);
        rt_d3d12_submit(s, proj, eye_stage);
    }
    s->in_progress = false;
    return XR_SUCCESS;
}

// --- spaces ------------------------------------------------------------------

// Pose of a sample extrapolated (or interpolated backwards) to time.
void rt_sample_at(const tl_sample *smp, XrTime time, XrPosef *pose, XrVector3f *lin, XrVector3f *ang)
{
    *pose = smp->pose;
    *lin = tl_v3(0, 0, 0);
    *ang = tl_v3(0, 0, 0);
    if (!(smp->flags & TL_VEL_VALID)) return;
    *lin = smp->lin_vel;
    *ang = smp->ang_vel;
    float dt = (float)((double)(time - smp->time) * 1e-9);
    if (dt > MAX_EXTRAPOLATION_S) dt = MAX_EXTRAPOLATION_S;
    if (dt < -MAX_EXTRAPOLATION_S) dt = -MAX_EXTRAPOLATION_S;
    *pose = tl_pose_extrapolate(smp->pose, smp->lin_vel, smp->ang_vel, dt);
}

static void head_at(XrTime time, XrPosef *pose, uint32_t *flags, XrVector3f *lin, XrVector3f *ang)
{
    tl_tracking t;
    if (rt_tracking(&t) && (t.head.flags & TL_POSE_VALID)) {
        rt_sample_at(&t.head, time, pose, lin, ang);
        *flags = t.head.flags;
        return;
    }
    *pose = k_default_head;
    *lin = *ang = tl_v3(0, 0, 0);
    *flags = TL_POSE_VALID | TL_POSE_TRACKED;
}

// Pose of a space in STAGE.
bool rt_space_pose(Space *space, XrTime time, XrPosef *pose, uint32_t *flags, XrVector3f *lin, XrVector3f *ang)
{
    XrPosef base = tl_pose_identity();
    *lin = *ang = tl_v3(0, 0, 0);
    *flags = TL_POSE_VALID | TL_POSE_TRACKED;
    if (!space) { *pose = base; return false; }
    if (space->is_action) {
        tl_sample smp;
        if (rt_input_pose(space->action, space->subaction, time, &smp)) {
            rt_sample_at(&smp, time, &base, lin, ang);
            *flags = smp.flags;
        } else {
            *flags = 0;
        }
    } else if (space->ref_type == XR_REFERENCE_SPACE_TYPE_LOCAL) {
        base = g.session.local_in_stage;
    } else if (space->ref_type == XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR) {
        base = g.session.local_in_stage;
        base.position.y = 0.0f;
    } else if (space->ref_type == XR_REFERENCE_SPACE_TYPE_VIEW) {
        head_at(time, &base, flags, lin, ang);
    }
    *pose = tl_pose_mul(base, space->offset);
    return *flags & TL_POSE_VALID;
}

static bool pose_normalized(const XrPosef *p)
{
    const XrQuaternionf &q = p->orientation;
    float n = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    return n > 0.98f && n < 1.02f;
}

static Space *space_alloc(Session *s)
{
    for (uint32_t i = 0; i < MAX_SPACES; i++) {
        if (g.spaces[i].magic == MAGIC_SPACE) continue;
        memset(&g.spaces[i], 0, sizeof(Space));
        g.spaces[i].magic = MAGIC_SPACE;
        g.spaces[i].session = s;
        return &g.spaces[i];
    }
    return NULL;
}

RT_API rt_xrEnumerateReferenceSpaces(XrSession session, uint32_t spaceCapacityInput, uint32_t *spaceCountOutput, XrReferenceSpaceType *spaces)
{
    Lock l;
    if (!rt_session(session)) return XR_ERROR_HANDLE_INVALID;
    static const XrReferenceSpaceType types[] = { XR_REFERENCE_SPACE_TYPE_VIEW, XR_REFERENCE_SPACE_TYPE_LOCAL, XR_REFERENCE_SPACE_TYPE_STAGE,
                                                  XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR };
    uint32_t n = g.instance.api_1_1 ? 4 : 3;
    RT_TWO_CALL(spaceCapacityInput, spaceCountOutput, spaces, n, spaces[i] = types[i]);
}

RT_API rt_xrCreateReferenceSpace(XrSession session, const XrReferenceSpaceCreateInfo *createInfo, XrSpace *space)
{
    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!createInfo || !space || createInfo->type != XR_TYPE_REFERENCE_SPACE_CREATE_INFO) return XR_ERROR_VALIDATION_FAILURE;
    XrReferenceSpaceType t = createInfo->referenceSpaceType;
    bool local_floor = t == XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR && g.instance.api_1_1;
    if (t != XR_REFERENCE_SPACE_TYPE_VIEW && t != XR_REFERENCE_SPACE_TYPE_LOCAL && t != XR_REFERENCE_SPACE_TYPE_STAGE && !local_floor) return XR_ERROR_REFERENCE_SPACE_UNSUPPORTED;
    if (!pose_normalized(&createInfo->poseInReferenceSpace)) return XR_ERROR_POSE_INVALID;
    Space *sp = space_alloc(s);
    if (!sp) return XR_ERROR_LIMIT_REACHED;
    sp->ref_type = t;
    sp->offset = createInfo->poseInReferenceSpace;
    *space = (XrSpace)sp;
    return XR_SUCCESS;
}

RT_API rt_xrCreateActionSpace(XrSession session, const XrActionSpaceCreateInfo *createInfo, XrSpace *space)
{
    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!createInfo || !space || createInfo->type != XR_TYPE_ACTION_SPACE_CREATE_INFO) return XR_ERROR_VALIDATION_FAILURE;
    Action *a = rt_action(createInfo->action);
    if (!a) return XR_ERROR_HANDLE_INVALID;
    if (a->type != XR_ACTION_TYPE_POSE_INPUT) return XR_ERROR_ACTION_TYPE_MISMATCH;
    if (createInfo->subactionPath != XR_NULL_PATH) {
        bool found = false;
        for (uint32_t i = 0; i < a->subaction_count; i++) if (a->subaction[i] == createInfo->subactionPath) found = true;
        if (!found) return XR_ERROR_PATH_UNSUPPORTED;
    }
    if (!pose_normalized(&createInfo->poseInActionSpace)) return XR_ERROR_POSE_INVALID;
    Space *sp = space_alloc(s);
    if (!sp) return XR_ERROR_LIMIT_REACHED;
    sp->is_action = true;
    sp->action = a;
    sp->subaction = createInfo->subactionPath;
    sp->offset = createInfo->poseInActionSpace;
    *space = (XrSpace)sp;
    return XR_SUCCESS;
}

RT_API rt_xrDestroySpace(XrSpace space)
{
    Lock l;
    Space *sp = rt_space(space);
    if (!sp) return XR_ERROR_HANDLE_INVALID;
    sp->magic = 0;
    return XR_SUCCESS;
}

RT_API rt_xrGetReferenceSpaceBoundsRect(XrSession session, XrReferenceSpaceType referenceSpaceType, XrExtent2Df *bounds)
{
    Lock l;
    if (!rt_session(session)) return XR_ERROR_HANDLE_INVALID;
    if (!bounds) return XR_ERROR_VALIDATION_FAILURE;
    if (referenceSpaceType != XR_REFERENCE_SPACE_TYPE_VIEW && referenceSpaceType != XR_REFERENCE_SPACE_TYPE_LOCAL &&
        referenceSpaceType != XR_REFERENCE_SPACE_TYPE_STAGE && referenceSpaceType != XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR) return XR_ERROR_REFERENCE_SPACE_UNSUPPORTED;
    bounds->width = 0;
    bounds->height = 0;
    return XR_SPACE_BOUNDS_UNAVAILABLE;
}

// Locates space relative to base. vel may be NULL.
static void locate(Space *sp, Space *base, XrTime time, XrSpaceLocationFlags *loc_flags, XrPosef *pose, XrSpaceVelocityData *vel)
{
    XrPosef ps, pb;
    uint32_t fs, fb;
    XrVector3f ls, as, lb, ab;
    rt_space_pose(sp, time, &ps, &fs, &ls, &as);
    rt_space_pose(base, time, &pb, &fb, &lb, &ab);
    XrPosef inv_base = tl_pose_inv(pb);
    *pose = tl_pose_mul(inv_base, ps);
    *loc_flags = 0;
    if ((fs & TL_POSE_VALID) && (fb & TL_POSE_VALID)) {
        *loc_flags |= XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
        if ((fs & TL_POSE_TRACKED) && (fb & TL_POSE_TRACKED))
            *loc_flags |= XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
    } else {
        *pose = tl_pose_identity();
    }
    if (!vel) return;
    bool valid = (fs & TL_VEL_VALID) && (*loc_flags & XR_SPACE_LOCATION_POSITION_VALID_BIT);
    vel->linearVelocity = valid ? tl_quat_rotate(inv_base.orientation, tl_v3(ls.x - lb.x, ls.y - lb.y, ls.z - lb.z)) : tl_v3(0, 0, 0);
    vel->angularVelocity = valid ? tl_quat_rotate(inv_base.orientation, tl_v3(as.x - ab.x, as.y - ab.y, as.z - ab.z)) : tl_v3(0, 0, 0);
    vel->velocityFlags = valid ? (XR_SPACE_VELOCITY_LINEAR_VALID_BIT | XR_SPACE_VELOCITY_ANGULAR_VALID_BIT) : 0;
}

RT_API rt_xrLocateSpace(XrSpace space, XrSpace baseSpace, XrTime time, XrSpaceLocation *location)
{
    Lock l;
    Space *sp = rt_space(space);
    Space *base = rt_space(baseSpace);
    if (!sp || !base) return XR_ERROR_HANDLE_INVALID;
    if (!location || location->type != XR_TYPE_SPACE_LOCATION) return XR_ERROR_VALIDATION_FAILURE;
    if (time <= 0) return XR_ERROR_TIME_INVALID;
    XrSpaceVelocity *v = NULL;
    for (XrBaseOutStructure *p = (XrBaseOutStructure *)location->next; p; p = p->next)
        if (p->type == XR_TYPE_SPACE_VELOCITY) v = (XrSpaceVelocity *)p;
    XrSpaceVelocityData vd;
    locate(sp, base, time, &location->locationFlags, &location->pose, v ? &vd : NULL);
    if (v) {
        v->velocityFlags = vd.velocityFlags;
        v->linearVelocity = vd.linearVelocity;
        v->angularVelocity = vd.angularVelocity;
    }
    return XR_SUCCESS;
}

RT_API rt_xrLocateSpaces(XrSession session, const XrSpacesLocateInfo *locateInfo, XrSpaceLocations *spaceLocations)
{
    Lock l;
    if (!rt_session(session)) return XR_ERROR_HANDLE_INVALID;
    if (!locateInfo || !spaceLocations || locateInfo->type != XR_TYPE_SPACES_LOCATE_INFO || spaceLocations->type != XR_TYPE_SPACE_LOCATIONS) return XR_ERROR_VALIDATION_FAILURE;
    if (locateInfo->time <= 0) return XR_ERROR_TIME_INVALID;
    if (spaceLocations->locationCount != locateInfo->spaceCount) return XR_ERROR_VALIDATION_FAILURE;
    Space *base = rt_space(locateInfo->baseSpace);
    if (!base) return XR_ERROR_HANDLE_INVALID;
    XrSpaceVelocities *v = NULL;
    for (XrBaseOutStructure *p = (XrBaseOutStructure *)spaceLocations->next; p; p = p->next)
        if (p->type == XR_TYPE_SPACE_VELOCITIES) v = (XrSpaceVelocities *)p;
    if (v && v->velocityCount != locateInfo->spaceCount) return XR_ERROR_VALIDATION_FAILURE;
    for (uint32_t i = 0; i < locateInfo->spaceCount; i++) {
        Space *sp = rt_space(locateInfo->spaces[i]);
        if (!sp) return XR_ERROR_HANDLE_INVALID;
        XrSpaceLocationData &d = spaceLocations->locations[i];
        locate(sp, base, locateInfo->time, &d.locationFlags, &d.pose, v ? &v->velocities[i] : NULL);
    }
    return XR_SUCCESS;
}

// --- views -------------------------------------------------------------------

RT_API rt_xrLocateViews(XrSession session, const XrViewLocateInfo *viewLocateInfo, XrViewState *viewState, uint32_t viewCapacityInput, uint32_t *viewCountOutput, XrView *views)
{
    Lock l;
    if (!rt_session(session)) return XR_ERROR_HANDLE_INVALID;
    if (!viewLocateInfo || !viewState || !viewCountOutput) return XR_ERROR_VALIDATION_FAILURE;
    if (viewLocateInfo->viewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    if (viewLocateInfo->displayTime <= 0) return XR_ERROR_TIME_INVALID;
    Space *base = rt_space(viewLocateInfo->space);
    if (!base) return XR_ERROR_HANDLE_INVALID;

    *viewCountOutput = 2;
    if (viewCapacityInput == 0) return XR_SUCCESS;
    if (!views) return XR_ERROR_VALIDATION_FAILURE;
    if (viewCapacityInput < 2) return XR_ERROR_SIZE_INSUFFICIENT;

    XrPosef head, pb;
    uint32_t fh, fb;
    XrVector3f lin, ang;
    head_at(viewLocateInfo->displayTime, &head, &fh, &lin, &ang);
    rt_space_pose(base, viewLocateInfo->displayTime, &pb, &fb, &lin, &ang);
    XrPosef inv_base = tl_pose_inv(pb);
    tl_hmd h = rt_hmd();
    for (int e = 0; e < 2; e++) {
        views[e].pose = tl_pose_mul(inv_base, tl_pose_mul(head, h.eye_in_head[e]));
        views[e].fov = h.fov[e];
    }
    viewState->viewStateFlags = 0;
    if ((fh & TL_POSE_VALID) && (fb & TL_POSE_VALID)) {
        viewState->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
        if (fh & TL_POSE_TRACKED) viewState->viewStateFlags |= XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    }
    return XR_SUCCESS;
}
