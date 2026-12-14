// Actions: sets, actions, suggested bindings, profile choice, state, haptics.
//
// Every binding path resolves to one fixed input component (enum Comp). The headset always has
// Touch-style controllers; other profiles are mapped onto them as well as they fit.

#include "rt.h"

// Profiles in order of preference. The first one the app suggested bindings for becomes current.
static const char *k_profiles[] = {
    "/interaction_profiles/meta/touch_controller_plus",
    "/interaction_profiles/meta/touch_plus_controller",
    "/interaction_profiles/oculus/touch_controller",
    "/interaction_profiles/facebook/touch_controller_pro",
    "/interaction_profiles/meta/touch_pro_controller",
    "/interaction_profiles/valve/index_controller",
    "/interaction_profiles/khr/simple_controller",
    "/interaction_profiles/htc/vive_controller",
    "/interaction_profiles/microsoft/motion_controller",
};

struct CompName { const char *suffix; Comp comp; };
static const CompName k_components[] = {
    { "input/trigger/value", C_TRIGGER_VALUE }, { "input/trigger", C_TRIGGER_VALUE },
    { "input/trigger/click", C_TRIGGER_CLICK }, { "input/trigger/touch", C_TRIGGER_TOUCH },
    { "input/trigger/proximity", C_TRIGGER_TOUCH }, { "input/select/click", C_TRIGGER_CLICK },
    { "input/select", C_TRIGGER_CLICK },
    { "input/squeeze/value", C_SQUEEZE_VALUE }, { "input/squeeze", C_SQUEEZE_VALUE },
    { "input/squeeze/click", C_SQUEEZE_CLICK }, { "input/squeeze/force", C_SQUEEZE_VALUE },
    { "input/thumbstick", C_STICK }, { "input/thumbstick/x", C_STICK_X }, { "input/thumbstick/y", C_STICK_Y },
    { "input/thumbstick/click", C_STICK_CLICK }, { "input/thumbstick/touch", C_STICK_TOUCH },
    { "input/trackpad", C_STICK }, { "input/trackpad/x", C_STICK_X }, { "input/trackpad/y", C_STICK_Y },
    { "input/trackpad/click", C_STICK_CLICK }, { "input/trackpad/touch", C_STICK_TOUCH },
    { "input/x/click", C_AX_CLICK }, { "input/x/touch", C_AX_TOUCH }, { "input/y/click", C_BY_CLICK }, { "input/y/touch", C_BY_TOUCH },
    { "input/a/click", C_AX_CLICK }, { "input/a/touch", C_AX_TOUCH }, { "input/b/click", C_BY_CLICK }, { "input/b/touch", C_BY_TOUCH },
    { "input/menu/click", C_MENU_CLICK }, { "input/menu", C_MENU_CLICK },
    { "input/thumbrest/touch", C_THUMBREST_TOUCH },
    { "input/grip/pose", C_GRIP_POSE }, { "input/grip", C_GRIP_POSE },
    { "input/aim/pose", C_AIM_POSE }, { "input/aim", C_AIM_POSE },
    { "input/grip_surface/pose", C_GRIP_POSE }, { "input/palm_ext/pose", C_GRIP_POSE },
    { "output/haptic", C_HAPTIC },
};

static int hand_of_path(const char *s)
{
    if (!strncmp(s, "/user/hand/left", 15) && (s[15] == '/' || s[15] == 0)) return 0;
    if (!strncmp(s, "/user/hand/right", 16) && (s[16] == '/' || s[16] == 0)) return 1;
    return -1;
}

static Comp component_of_path(const char *s, int hand)
{
    const char *rest = s + (hand == 0 ? 16 : 17);
    for (const CompName &c : k_components) if (!strcmp(rest, c.suffix)) return c.comp;
    return C_ZERO;
}

static float comp_value(const tl_hand *h, uint8_t c, XrVector2f *v2)
{
    v2->x = v2->y = 0;
    switch (c) {
    case C_TRIGGER_VALUE: return h->trigger;
    case C_TRIGGER_CLICK: return h->trigger > 0.5f ? 1.0f : 0.0f;
    case C_TRIGGER_TOUCH: return (h->touches & TL_TOUCH_TRIGGER) ? 1.0f : 0.0f;
    case C_SQUEEZE_VALUE: return h->squeeze;
    case C_SQUEEZE_CLICK: return h->squeeze > 0.5f ? 1.0f : 0.0f;
    case C_STICK: v2->x = h->stick_x; v2->y = h->stick_y; return sqrtf(h->stick_x * h->stick_x + h->stick_y * h->stick_y);
    case C_STICK_X: return h->stick_x;
    case C_STICK_Y: return h->stick_y;
    case C_STICK_CLICK: return (h->buttons & TL_BTN_STICK) ? 1.0f : 0.0f;
    case C_STICK_TOUCH: return (h->touches & TL_TOUCH_STICK) ? 1.0f : 0.0f;
    case C_AX_CLICK: return (h->buttons & TL_BTN_AX) ? 1.0f : 0.0f;
    case C_AX_TOUCH: return (h->touches & TL_TOUCH_AX) ? 1.0f : 0.0f;
    case C_BY_CLICK: return (h->buttons & TL_BTN_BY) ? 1.0f : 0.0f;
    case C_BY_TOUCH: return (h->touches & TL_TOUCH_BY) ? 1.0f : 0.0f;
    case C_MENU_CLICK: return (h->buttons & TL_BTN_MENU) ? 1.0f : 0.0f;
    case C_THUMBREST_TOUCH: return (h->touches & TL_TOUCH_THUMBREST) ? 1.0f : 0.0f;
    default: return 0.0f;
    }
}

static bool known_profile(const char *s)
{
    for (const char *p : k_profiles) if (!strcmp(s, p)) return true;
    return false;
}

// --- action sets and actions ---------------------------------------------------

static bool name_ok(const char *s)
{
    if (!s[0]) return false;
    for (const char *p = s; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')) return false;
    }
    return true;
}

RT_API rt_xrCreateActionSet(XrInstance instance, const XrActionSetCreateInfo *createInfo, XrActionSet *actionSet)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (!createInfo || !actionSet || createInfo->type != XR_TYPE_ACTION_SET_CREATE_INFO) return XR_ERROR_VALIDATION_FAILURE;
    if (!name_ok(createInfo->actionSetName)) return XR_ERROR_PATH_FORMAT_INVALID;
    if (!createInfo->localizedActionSetName[0]) return XR_ERROR_LOCALIZED_NAME_INVALID;
    ActionSet *set = NULL;
    for (uint32_t i = 0; i < MAX_ACTION_SETS; i++) {
        if (g.action_sets[i].magic == MAGIC_ACTION_SET && !strcmp(g.action_sets[i].name, createInfo->actionSetName)) return XR_ERROR_NAME_DUPLICATED;
        if (!set && g.action_sets[i].magic != MAGIC_ACTION_SET) set = &g.action_sets[i];
    }
    if (!set) return XR_ERROR_LIMIT_REACHED;
    memset(set, 0, sizeof(*set));
    set->magic = MAGIC_ACTION_SET;
    strcpy(set->name, createInfo->actionSetName);
    set->priority = createInfo->priority;
    *actionSet = (XrActionSet)set;
    return XR_SUCCESS;
}

RT_API rt_xrDestroyActionSet(XrActionSet actionSet)
{
    Lock l;
    ActionSet *set = rt_action_set(actionSet);
    if (!set) return XR_ERROR_HANDLE_INVALID;
    for (uint32_t i = 0; i < MAX_ACTIONS; i++) if (g.actions[i].magic == MAGIC_ACTION && g.actions[i].set == set) g.actions[i].magic = 0;
    set->magic = 0;
    return XR_SUCCESS;
}

RT_API rt_xrCreateAction(XrActionSet actionSet, const XrActionCreateInfo *createInfo, XrAction *action)
{
    Lock l;
    ActionSet *set = rt_action_set(actionSet);
    if (!set) return XR_ERROR_HANDLE_INVALID;
    if (!createInfo || !action || createInfo->type != XR_TYPE_ACTION_CREATE_INFO) return XR_ERROR_VALIDATION_FAILURE;
    if (set->attached) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    if (!name_ok(createInfo->actionName)) return XR_ERROR_PATH_FORMAT_INVALID;
    if (!createInfo->localizedActionName[0]) return XR_ERROR_LOCALIZED_NAME_INVALID;
    if (createInfo->countSubactionPaths > MAX_SUBACTIONS) return XR_ERROR_LIMIT_REACHED;
    XrActionType t = createInfo->actionType;
    if (t != XR_ACTION_TYPE_BOOLEAN_INPUT && t != XR_ACTION_TYPE_FLOAT_INPUT && t != XR_ACTION_TYPE_VECTOR2F_INPUT &&
        t != XR_ACTION_TYPE_POSE_INPUT && t != XR_ACTION_TYPE_VIBRATION_OUTPUT) return XR_ERROR_VALIDATION_FAILURE;
    for (uint32_t i = 0; i < createInfo->countSubactionPaths; i++) {
        XrPath p = createInfo->subactionPaths[i];
        if (p == XR_NULL_PATH || p > g.path_count) return XR_ERROR_PATH_INVALID;
        const char *s = rt_path_string(p);
        if (strcmp(s, "/user/hand/left") && strcmp(s, "/user/hand/right") && strcmp(s, "/user/head") && strcmp(s, "/user/gamepad")) return XR_ERROR_PATH_UNSUPPORTED;
    }
    Action *a = NULL;
    for (uint32_t i = 0; i < MAX_ACTIONS; i++) {
        if (g.actions[i].magic == MAGIC_ACTION && g.actions[i].set == set && !strcmp(g.actions[i].name, createInfo->actionName)) return XR_ERROR_NAME_DUPLICATED;
        if (!a && g.actions[i].magic != MAGIC_ACTION) a = &g.actions[i];
    }
    if (!a) return XR_ERROR_LIMIT_REACHED;
    memset(a, 0, sizeof(*a));
    a->magic = MAGIC_ACTION;
    a->set = set;
    strcpy(a->name, createInfo->actionName);
    a->type = t;
    a->subaction_count = createInfo->countSubactionPaths;
    for (uint32_t i = 0; i < a->subaction_count; i++) a->subaction[i] = createInfo->subactionPaths[i];
    *action = (XrAction)a;
    return XR_SUCCESS;
}

RT_API rt_xrDestroyAction(XrAction action)
{
    Lock l;
    Action *a = rt_action(action);
    if (!a) return XR_ERROR_HANDLE_INVALID;
    a->magic = 0;
    for (uint32_t i = 0; i < g.suggestion_count; i++) if (g.suggestions[i].action == a) g.suggestions[i].action = NULL;
    return XR_SUCCESS;
}

// --- bindings ----------------------------------------------------------------

RT_API rt_xrSuggestInteractionProfileBindings(XrInstance instance, const XrInteractionProfileSuggestedBinding *suggestedBindings)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (!suggestedBindings || suggestedBindings->type != XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING) return XR_ERROR_VALIDATION_FAILURE;
    XrPath profile = suggestedBindings->interactionProfile;
    if (profile == XR_NULL_PATH || profile > g.path_count) return XR_ERROR_PATH_INVALID;
    const char *profile_name = rt_path_string(profile);
    for (uint32_t i = 0; i < suggestedBindings->countSuggestedBindings; i++) {
        const XrActionSuggestedBinding &b = suggestedBindings->suggestedBindings[i];
        Action *a = rt_action(b.action);
        if (!a) return XR_ERROR_HANDLE_INVALID;
        if (a->set->attached) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
        if (b.binding == XR_NULL_PATH || b.binding > g.path_count) return XR_ERROR_PATH_INVALID;
    }

    // Replace earlier suggestions for this profile.
    uint32_t n = 0;
    for (uint32_t i = 0; i < g.suggestion_count; i++) if (g.suggestions[i].profile != profile) g.suggestions[n++] = g.suggestions[i];
    g.suggestion_count = n;
    for (uint32_t i = 0; i < suggestedBindings->countSuggestedBindings && g.suggestion_count < MAX_SUGGESTIONS; i++) {
        Suggestion &s = g.suggestions[g.suggestion_count++];
        s.profile = profile;
        s.action = rt_action(suggestedBindings->suggestedBindings[i].action);
        s.binding = suggestedBindings->suggestedBindings[i].binding;
    }
    rt_log("bindings for %s: %u%s", profile_name, suggestedBindings->countSuggestedBindings, known_profile(profile_name) ? "" : " (profile not used)");
    return XR_SUCCESS;
}

RT_API rt_xrAttachSessionActionSets(XrSession session, const XrSessionActionSetsAttachInfo *attachInfo)
{
    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!attachInfo || attachInfo->type != XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO) return XR_ERROR_VALIDATION_FAILURE;
    if (s->attached) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    for (uint32_t i = 0; i < attachInfo->countActionSets; i++) if (!rt_action_set(attachInfo->actionSets[i])) return XR_ERROR_HANDLE_INVALID;
    for (uint32_t i = 0; i < attachInfo->countActionSets; i++) rt_action_set(attachInfo->actionSets[i])->attached = true;
    s->attached = true;

    // Pick the profile.
    s->profile = XR_NULL_PATH;
    for (const char *name : k_profiles) {
        XrPath p = rt_path_find(name);
        if (!p) continue;
        for (uint32_t i = 0; i < g.suggestion_count && !s->profile; i++)
            if (g.suggestions[i].profile == p && g.suggestions[i].action && g.suggestions[i].action->set->attached) s->profile = p;
        if (s->profile) break;
    }

    // Resolve bindings of that profile.
    for (uint32_t i = 0; i < MAX_ACTIONS; i++) {
        Action &a = g.actions[i];
        if (a.magic != MAGIC_ACTION) continue;
        memset(a.src_count, 0, sizeof(a.src_count));
        memset(a.state, 0, sizeof(a.state));
    }
    for (uint32_t i = 0; i < g.suggestion_count; i++) {
        Suggestion &sg = g.suggestions[i];
        if (sg.profile != s->profile || !sg.action || !sg.action->set->attached) continue;
        const char *path = rt_path_string(sg.binding);
        int hand = hand_of_path(path);
        if (hand < 0) continue;
        Action &a = *sg.action;
        if (a.src_count[hand] == MAX_SOURCES) continue;
        a.src[hand][a.src_count[hand]] = (uint8_t)component_of_path(path, hand);
        a.src_path[hand][a.src_count[hand]] = sg.binding;
        a.src_count[hand]++;
    }

    rt_log("action sets attached, interaction profile %s", s->profile ? rt_path_string(s->profile) : "(none)");
    if (s->profile) {
        XrEventDataInteractionProfileChanged e = { XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED };
        e.session = session;
        rt_push_event(&e, sizeof(e));
    }
    return XR_SUCCESS;
}

void rt_input_session_destroy(Session *s)
{
    s->attached = false;
    s->profile = XR_NULL_PATH;
    for (uint32_t i = 0; i < MAX_ACTION_SETS; i++) g.action_sets[i].attached = false;
}

RT_API rt_xrGetCurrentInteractionProfile(XrSession session, XrPath topLevelUserPath, XrInteractionProfileState *interactionProfile)
{
    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!interactionProfile || interactionProfile->type != XR_TYPE_INTERACTION_PROFILE_STATE) return XR_ERROR_VALIDATION_FAILURE;
    if (!s->attached) return XR_ERROR_ACTIONSET_NOT_ATTACHED;
    if (topLevelUserPath == XR_NULL_PATH || topLevelUserPath > g.path_count) return XR_ERROR_PATH_INVALID;
    const char *p = rt_path_string(topLevelUserPath);
    if (strcmp(p, "/user/hand/left") && strcmp(p, "/user/hand/right") && strcmp(p, "/user/head") && strcmp(p, "/user/gamepad")) return XR_ERROR_PATH_UNSUPPORTED;
    interactionProfile->interactionProfile = hand_of_path(p) >= 0 ? s->profile : XR_NULL_PATH;
    return XR_SUCCESS;
}

// --- state -------------------------------------------------------------------

static tl_tracking g_input;   // snapshot taken by the last xrSyncActions

static void update_action(Action *a, bool set_active, XrTime now)
{
    for (int h = 0; h < 2; h++) {
        ActionState &st = a->state[h];
        const tl_hand &hand = g_input.hand[h];
        bool active = set_active && hand.active && a->src_count[h] > 0;
        float f = 0;
        XrVector2f v = { 0, 0 };
        if (active) {
            for (uint32_t i = 0; i < a->src_count[h]; i++) {
                XrVector2f v2;
                float x = comp_value(&hand, a->src[h][i], &v2);
                if (a->src[h][i] == C_STICK) {
                    if (a->type == XR_ACTION_TYPE_VECTOR2F_INPUT && x >= sqrtf(v.x * v.x + v.y * v.y)) v = v2;
                    continue;
                }
                if (fabsf(x) > fabsf(f)) f = x;
            }
            if (a->type == XR_ACTION_TYPE_BOOLEAN_INPUT) f = f > 0.5f ? 1.0f : 0.0f;
        }
        bool changed = active && st.active && (f != st.f || v.x != st.v.x || v.y != st.v.y);
        if (changed || active != st.active) st.last_change = now;
        st.changed = changed;
        st.active = active;
        st.f = f;
        st.v = v;
    }
}

RT_API rt_xrSyncActions(XrSession session, const XrActionsSyncInfo *syncInfo)
{
    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!syncInfo || syncInfo->type != XR_TYPE_ACTIONS_SYNC_INFO) return XR_ERROR_VALIDATION_FAILURE;
    for (uint32_t i = 0; i < syncInfo->countActiveActionSets; i++) {
        ActionSet *set = rt_action_set(syncInfo->activeActionSets[i].actionSet);
        if (!set) return XR_ERROR_HANDLE_INVALID;
        if (!set->attached) return XR_ERROR_ACTIONSET_NOT_ATTACHED;
    }
    if (s->state != XR_SESSION_STATE_FOCUSED) return XR_SESSION_NOT_FOCUSED;

    if (!rt_tracking(&g_input)) memset(&g_input, 0, sizeof(g_input));
    XrTime now = tl_now_ns();
    for (uint32_t i = 0; i < MAX_ACTIONS; i++) {
        Action *a = &g.actions[i];
        if (a->magic != MAGIC_ACTION || !a->set->attached) continue;
        bool set_active = false;
        for (uint32_t k = 0; k < syncInfo->countActiveActionSets; k++)
            if ((ActionSet *)syncInfo->activeActionSets[k].actionSet == a->set) set_active = true;
        update_action(a, set_active, now);
    }
    return XR_SUCCESS;
}

// Finds the hand(s) a query refers to. Returns false if the subaction path is not one of the action's.
static bool hands_for(Action *a, XrPath subaction, bool hands[2])
{
    hands[0] = hands[1] = false;
    if (subaction == XR_NULL_PATH) { hands[0] = hands[1] = true; return true; }
    bool found = false;
    for (uint32_t i = 0; i < a->subaction_count; i++) if (a->subaction[i] == subaction) found = true;
    if (!found) return false;
    int h = hand_of_path(rt_path_string(subaction));
    if (h >= 0) hands[h] = true;
    return true;
}

static XrResult get_state(XrSession session, const XrActionStateGetInfo *getInfo, XrActionType type, ActionState *out)
{
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!getInfo || getInfo->type != XR_TYPE_ACTION_STATE_GET_INFO) return XR_ERROR_VALIDATION_FAILURE;
    Action *a = rt_action(getInfo->action);
    if (!a) return XR_ERROR_HANDLE_INVALID;
    if (a->type != type) return XR_ERROR_ACTION_TYPE_MISMATCH;
    if (!a->set->attached) return XR_ERROR_ACTIONSET_NOT_ATTACHED;
    bool hands[2];
    if (!hands_for(a, getInfo->subactionPath, hands)) return XR_ERROR_PATH_UNSUPPORTED;
    memset(out, 0, sizeof(*out));
    for (int h = 0; h < 2; h++) {
        const ActionState &st = a->state[h];
        if (!hands[h] || !st.active) continue;
        bool take = !out->active || fabsf(st.f) > fabsf(out->f) ||
                    (st.v.x * st.v.x + st.v.y * st.v.y) > (out->v.x * out->v.x + out->v.y * out->v.y);
        if (take) { out->f = st.f; out->v = st.v; }
        out->active = true;
        out->changed = out->changed || st.changed;
        if (st.last_change > out->last_change) out->last_change = st.last_change;
    }
    return XR_SUCCESS;
}

RT_API rt_xrGetActionStateBoolean(XrSession session, const XrActionStateGetInfo *getInfo, XrActionStateBoolean *state)
{
    Lock l;
    if (!state || state->type != XR_TYPE_ACTION_STATE_BOOLEAN) return XR_ERROR_VALIDATION_FAILURE;
    ActionState st;
    XrResult r = get_state(session, getInfo, XR_ACTION_TYPE_BOOLEAN_INPUT, &st);
    if (XR_FAILED(r)) return r;
    state->currentState = st.f > 0.5f;
    state->changedSinceLastSync = st.changed;
    state->lastChangeTime = st.last_change;
    state->isActive = st.active;
    return XR_SUCCESS;
}

RT_API rt_xrGetActionStateFloat(XrSession session, const XrActionStateGetInfo *getInfo, XrActionStateFloat *state)
{
    Lock l;
    if (!state || state->type != XR_TYPE_ACTION_STATE_FLOAT) return XR_ERROR_VALIDATION_FAILURE;
    ActionState st;
    XrResult r = get_state(session, getInfo, XR_ACTION_TYPE_FLOAT_INPUT, &st);
    if (XR_FAILED(r)) return r;
    state->currentState = st.f;
    state->changedSinceLastSync = st.changed;
    state->lastChangeTime = st.last_change;
    state->isActive = st.active;
    return XR_SUCCESS;
}

RT_API rt_xrGetActionStateVector2f(XrSession session, const XrActionStateGetInfo *getInfo, XrActionStateVector2f *state)
{
    Lock l;
    if (!state || state->type != XR_TYPE_ACTION_STATE_VECTOR2F) return XR_ERROR_VALIDATION_FAILURE;
    ActionState st;
    XrResult r = get_state(session, getInfo, XR_ACTION_TYPE_VECTOR2F_INPUT, &st);
    if (XR_FAILED(r)) return r;
    state->currentState = st.v;
    state->changedSinceLastSync = st.changed;
    state->lastChangeTime = st.last_change;
    state->isActive = st.active;
    return XR_SUCCESS;
}

RT_API rt_xrGetActionStatePose(XrSession session, const XrActionStateGetInfo *getInfo, XrActionStatePose *state)
{
    Lock l;
    if (!state || state->type != XR_TYPE_ACTION_STATE_POSE) return XR_ERROR_VALIDATION_FAILURE;
    ActionState st;
    XrResult r = get_state(session, getInfo, XR_ACTION_TYPE_POSE_INPUT, &st);
    if (XR_FAILED(r)) return r;
    state->isActive = st.active;
    return XR_SUCCESS;
}

// Pose sample for an action space. Called with the lock held.
bool rt_input_pose(Action *a, XrPath subaction, XrTime time, tl_sample *out)
{
    (void)time;
    if (!a || a->magic != MAGIC_ACTION || !a->set->attached) return false;
    bool hands[2];
    if (!hands_for(a, subaction, hands)) return false;
    tl_tracking t;
    if (!rt_tracking(&t)) return false;
    for (int h = 0; h < 2; h++) {
        if (!hands[h] || !t.hand[h].active) continue;
        for (uint32_t i = 0; i < a->src_count[h]; i++) {
            if (a->src[h][i] == C_GRIP_POSE) { *out = t.hand[h].grip; return out->flags & TL_POSE_VALID; }
            if (a->src[h][i] == C_AIM_POSE) { *out = t.hand[h].aim; return out->flags & TL_POSE_VALID; }
        }
    }
    return false;
}

RT_API rt_xrEnumerateBoundSourcesForAction(XrSession session, const XrBoundSourcesForActionEnumerateInfo *enumerateInfo, uint32_t sourceCapacityInput, uint32_t *sourceCountOutput, XrPath *sources)
{
    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!enumerateInfo) return XR_ERROR_VALIDATION_FAILURE;
    Action *a = rt_action(enumerateInfo->action);
    if (!a) return XR_ERROR_HANDLE_INVALID;
    if (!a->set->attached) return XR_ERROR_ACTIONSET_NOT_ATTACHED;
    XrPath all[2 * MAX_SOURCES];
    uint32_t n = 0;
    for (int h = 0; h < 2; h++) for (uint32_t i = 0; i < a->src_count[h]; i++) all[n++] = a->src_path[h][i];
    RT_TWO_CALL(sourceCapacityInput, sourceCountOutput, sources, n, sources[i] = all[i]);
}

RT_API rt_xrGetInputSourceLocalizedName(XrSession session, const XrInputSourceLocalizedNameGetInfo *getInfo, uint32_t bufferCapacityInput, uint32_t *bufferCountOutput, char *buffer)
{
    Lock l;
    if (!rt_session(session)) return XR_ERROR_HANDLE_INVALID;
    if (!getInfo || getInfo->sourcePath == XR_NULL_PATH || getInfo->sourcePath > g.path_count) return XR_ERROR_PATH_INVALID;
    return rt_copy_string(rt_path_string(getInfo->sourcePath), bufferCapacityInput, bufferCountOutput, buffer);
}

// --- haptics -----------------------------------------------------------------

static XrResult haptic(XrSession session, const XrHapticActionInfo *info, float amplitude, float frequency, int64_t duration)
{
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!info || info->type != XR_TYPE_HAPTIC_ACTION_INFO) return XR_ERROR_VALIDATION_FAILURE;
    Action *a = rt_action(info->action);
    if (!a) return XR_ERROR_HANDLE_INVALID;
    if (a->type != XR_ACTION_TYPE_VIBRATION_OUTPUT) return XR_ERROR_ACTION_TYPE_MISMATCH;
    if (!a->set->attached) return XR_ERROR_ACTIONSET_NOT_ATTACHED;
    bool hands[2];
    if (!hands_for(a, info->subactionPath, hands)) return XR_ERROR_PATH_UNSUPPORTED;
    if (s->state != XR_SESSION_STATE_FOCUSED) return XR_SESSION_NOT_FOCUSED;
    if (!g.shm) return XR_SUCCESS;
    for (int h = 0; h < 2; h++) {
        if (!hands[h]) continue;
        bool bound = false;
        for (uint32_t i = 0; i < a->src_count[h]; i++) if (a->src[h][i] == C_HAPTIC) bound = true;
        if (!bound) continue;
        tl_shm_haptic *hp = &g.shm->haptic[h];
        tl_seq_write_begin(&hp->seq);
        hp->amplitude = amplitude;
        hp->frequency = frequency;
        hp->duration_ns = duration;
        tl_seq_write_end(&hp->seq);
    }
    return XR_SUCCESS;
}

RT_API rt_xrApplyHapticFeedback(XrSession session, const XrHapticActionInfo *hapticActionInfo, const XrHapticBaseHeader *hapticFeedback)
{
    Lock l;
    if (!hapticFeedback || hapticFeedback->type != XR_TYPE_HAPTIC_VIBRATION) return XR_ERROR_VALIDATION_FAILURE;
    const XrHapticVibration *v = (const XrHapticVibration *)hapticFeedback;
    int64_t duration = v->duration == XR_MIN_HAPTIC_DURATION ? 10000000 : v->duration;
    float amplitude = v->amplitude < 0 ? 0 : (v->amplitude > 1 ? 1 : v->amplitude);
    return haptic(session, hapticActionInfo, amplitude, v->frequency == XR_FREQUENCY_UNSPECIFIED ? 0.0f : v->frequency, duration);
}

RT_API rt_xrStopHapticFeedback(XrSession session, const XrHapticActionInfo *hapticActionInfo)
{
    Lock l;
    return haptic(session, hapticActionInfo, 0.0f, 0.0f, 0);
}
