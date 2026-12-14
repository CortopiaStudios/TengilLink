// D3D12: graphics requirements, swapchains, and the frame handoff into the server's shared slots.

#include "rt.h"

#define REL(p) do { if (p) { (p)->Release(); (p) = NULL; } } while (0)

static bool adapter_luid(LUID *out)
{
    if (g.shm && (g.shm->adapter_luid.LowPart || g.shm->adapter_luid.HighPart)) { *out = g.shm->adapter_luid; return true; }
    IDXGIFactory6 *factory = NULL;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return false;
    IDXGIAdapter1 *adapter = NULL;
    bool ok = SUCCEEDED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)));
    if (ok) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        *out = desc.AdapterLuid;
        adapter->Release();
    }
    factory->Release();
    return ok;
}

RT_API rt_xrGetD3D12GraphicsRequirementsKHR(XrInstance instance, XrSystemId systemId, XrGraphicsRequirementsD3D12KHR *graphicsRequirements)
{
    Lock l;
    if (!rt_instance_ok(instance)) return XR_ERROR_HANDLE_INVALID;
    if (systemId != RT_SYSTEM_ID) return XR_ERROR_SYSTEM_INVALID;
    if (!graphicsRequirements || graphicsRequirements->type != XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR) return XR_ERROR_VALIDATION_FAILURE;
    if (!adapter_luid(&graphicsRequirements->adapterLuid)) return XR_ERROR_RUNTIME_FAILURE;
    graphicsRequirements->minFeatureLevel = D3D_FEATURE_LEVEL_11_0;
    g.instance.requirements_called = true;
    return XR_SUCCESS;
}

// --- session -----------------------------------------------------------------

XrResult rt_d3d12_session_create(Session *s, const XrGraphicsBindingD3D12KHR *binding)
{
    if (!binding->device || !binding->queue) return XR_ERROR_GRAPHICS_DEVICE_INVALID;
    LUID want, have = binding->device->GetAdapterLuid();
    if (adapter_luid(&want) && (want.LowPart != have.LowPart || want.HighPart != have.HighPart))
        rt_log("warning: app device is on a different adapter than the server");

    s->device = binding->device;
    s->queue = binding->queue;
    s->device->AddRef();
    s->queue->AddRef();
    for (uint32_t i = 0; i < TL_SLOT_COUNT; i++) {
        if (FAILED(s->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s->alloc[i])))) goto fail;
        s->alloc_fence_value[i] = 0;
    }
    if (FAILED(s->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s->alloc[0], NULL, IID_PPV_ARGS(&s->list)))) goto fail;
    s->list->Close();
    if (FAILED(s->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s->fence)))) goto fail;
    s->fence_value = 0;
    s->fence_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    s->slots_generation = 0;
    s->frame_number = 0;
    return XR_SUCCESS;

fail:
    rt_log("D3D12 setup failed");
    rt_d3d12_session_destroy(s);
    return XR_ERROR_RUNTIME_FAILURE;
}

static void wait_fence(Session *s, uint64_t value)
{
    if (!s->fence || s->fence->GetCompletedValue() >= value) return;
    s->fence->SetEventOnCompletion(value, s->fence_event);
    WaitForSingleObject(s->fence_event, 2000);
}

static void slots_close(Session *s)
{
    for (uint32_t i = 0; i < TL_SLOT_COUNT; i++) REL(s->slot[i]);
    REL(s->slot_fence);
    s->slots_generation = 0;
}

void rt_d3d12_session_destroy(Session *s)
{
    if (s->queue && s->fence) {
        s->queue->Signal(s->fence, ++s->fence_value);
        wait_fence(s, s->fence_value);
    }
    slots_close(s);
    REL(s->list);
    for (uint32_t i = 0; i < TL_SLOT_COUNT; i++) REL(s->alloc[i]);
    REL(s->fence);
    if (s->fence_event) CloseHandle(s->fence_event);
    s->fence_event = NULL;
    REL(s->queue);
    REL(s->device);
}

static ID3D12DeviceChild *open_named(ID3D12Device *device, const wchar_t *name, REFIID iid)
{
    HANDLE h = NULL;
    if (FAILED(device->OpenSharedHandleByName(name, GENERIC_ALL, &h))) return NULL;
    void *obj = NULL;
    HRESULT hr = device->OpenSharedHandle(h, iid, &obj);
    CloseHandle(h);
    return SUCCEEDED(hr) ? (ID3D12DeviceChild *)obj : NULL;
}

// Opens the server's slots for the current generation. Returns false when there is nothing to write to.
static bool slots_open(Session *s)
{
    if (!g.shm) return false;
    LONG gen = g.shm->generation;
    if (gen == 0) return false;
    if (gen == s->slots_generation) return true;
    slots_close(s);

    static LONG failed_generation;
    wchar_t name[64];
    for (uint32_t i = 0; i < TL_SLOT_COUNT; i++) {
        swprintf(name, 64, TL_SLOT_NAME, (unsigned)gen, i);
        s->slot[i] = (ID3D12Resource *)open_named(s->device, name, __uuidof(ID3D12Resource));
    }
    swprintf(name, 64, TL_FENCE_NAME, (unsigned)gen);
    s->slot_fence = (ID3D12Fence *)open_named(s->device, name, __uuidof(ID3D12Fence));
    bool ok = s->slot_fence != NULL;
    for (uint32_t i = 0; i < TL_SLOT_COUNT; i++) ok = ok && s->slot[i];
    if (!ok) {
        if (failed_generation != gen) rt_log("could not open shared slots of generation %ld", gen);
        failed_generation = gen;
        slots_close(s);
        return false;
    }
    D3D12_RESOURCE_DESC d = s->slot[0]->GetDesc();
    s->slot_eye_width = (uint32_t)d.Width / 2;
    s->slot_eye_height = d.Height;
    s->slots_generation = gen;
    if (s->frame_number < (uint64_t)g.shm->frame_seq) s->frame_number = (uint64_t)g.shm->frame_seq;
    rt_log("opened shared slots, generation %ld, %ux%u per eye", gen, s->slot_eye_width, s->slot_eye_height);
    return true;
}

static D3D12_RESOURCE_BARRIER transition(ID3D12Resource *r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

void rt_d3d12_submit(Session *s, const XrCompositionLayerProjection *layer, const XrPosef eye_stage[2])
{
    if (!slots_open(s)) return;

    Swapchain *sc[2];
    ID3D12Resource *src[2];
    for (int e = 0; e < 2; e++) {
        sc[e] = rt_swapchain(layer->views[e].subImage.swapchain);
        if (sc[e]->is_depth) return;
        src[e] = sc[e]->images[sc[e]->last_released];
        DXGI_FORMAT f = (DXGI_FORMAT)sc[e]->info.format;
        if (f != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && f != DXGI_FORMAT_R8G8B8A8_UNORM) return;
    }

    uint64_t n = ++s->frame_number;
    uint32_t slot = (uint32_t)(n % TL_SLOT_COUNT);
    wait_fence(s, s->alloc_fence_value[slot]);
    s->alloc[slot]->Reset();
    s->list->Reset(s->alloc[slot], NULL);

    D3D12_RESOURCE_BARRIER pre[3], post[3];
    uint32_t nb = 0;
    pre[nb] = transition(s->slot[slot], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    post[nb++] = transition(s->slot[slot], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    for (int e = 0; e < 2; e++) {
        if (e == 1 && src[1] == src[0]) break;
        pre[nb] = transition(src[e], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        post[nb++] = transition(src[e], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    s->list->ResourceBarrier(nb, pre);

    // Both eyes are copied at the same size: the smaller of the slot and the two sub-images.
    uint32_t eye_w = s->slot_eye_width, eye_h = s->slot_eye_height;
    for (int e = 0; e < 2; e++) {
        eye_w = rt_min(eye_w, (uint32_t)layer->views[e].subImage.imageRect.extent.width);
        eye_h = rt_min(eye_h, (uint32_t)layer->views[e].subImage.imageRect.extent.height);
    }
    for (int e = 0; e < 2; e++) {
        const XrSwapchainSubImage &sub = layer->views[e].subImage;
        D3D12_TEXTURE_COPY_LOCATION dst = {}, from = {};
        dst.pResource = s->slot[slot];
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        from.pResource = src[e];
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.SubresourceIndex = sub.imageArrayIndex;  // mip 0 of array slice
        D3D12_BOX box;
        box.left = (UINT)sub.imageRect.offset.x;
        box.top = (UINT)sub.imageRect.offset.y;
        box.right = box.left + eye_w;
        box.bottom = box.top + eye_h;
        box.front = 0;
        box.back = 1;
        s->list->CopyTextureRegion(&dst, e * s->slot_eye_width, 0, 0, &from, &box);
    }
    s->list->ResourceBarrier(nb, post);
    s->list->Close();

    ID3D12CommandList *lists[] = { s->list };
    s->queue->ExecuteCommandLists(1, lists);
    s->queue->Signal(s->fence, ++s->fence_value);
    s->alloc_fence_value[slot] = s->fence_value;
    s->queue->Signal(s->slot_fence, n);

    tl_frame_info *info = &g.shm->frames[slot];
    memset(info, 0, sizeof(*info));
    info->frame = n;
    info->display_time = s->frame_display_time;
    info->wait_time = s->frame_wait_time;
    info->submit_time = tl_now_ns();
    for (int e = 0; e < 2; e++) {
        info->eye_pose[e] = eye_stage[e];
        info->fov[e] = layer->views[e].fov;
    }
    info->eye_width = eye_w;
    info->eye_height = eye_h;
    MemoryBarrier();
    InterlockedExchange64(&g.shm->frame_seq, (LONG64)n);
    if (g.frame_event) SetEvent(g.frame_event);
}

// --- swapchains --------------------------------------------------------------

static const int64_t k_color_formats[] = { DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM };
static const int64_t k_depth_formats[] = { DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D16_UNORM };

static DXGI_FORMAT typeless(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_TYPELESS;
    default: return f;
    }
}

RT_API rt_xrEnumerateSwapchainFormats(XrSession session, uint32_t formatCapacityInput, uint32_t *formatCountOutput, int64_t *formats)
{
    Lock l;
    if (!rt_session(session)) return XR_ERROR_HANDLE_INVALID;
    const uint32_t nc = sizeof(k_color_formats) / sizeof(k_color_formats[0]);
    const uint32_t nd = sizeof(k_depth_formats) / sizeof(k_depth_formats[0]);
    RT_TWO_CALL(formatCapacityInput, formatCountOutput, formats, nc + nd, formats[i] = i < nc ? k_color_formats[i] : k_depth_formats[i - nc]);
}

void rt_swapchain_destroy(Swapchain *sc)
{
    for (uint32_t i = 0; i < sc->image_count; i++) REL(sc->images[i]);
    sc->magic = 0;
}

RT_API rt_xrCreateSwapchain(XrSession session, const XrSwapchainCreateInfo *createInfo, XrSwapchain *swapchain)
{
    Lock l;
    Session *s = rt_session(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!createInfo || !swapchain || createInfo->type != XR_TYPE_SWAPCHAIN_CREATE_INFO) return XR_ERROR_VALIDATION_FAILURE;

    bool is_color = false, is_depth = false;
    for (int64_t f : k_color_formats) if (f == createInfo->format) is_color = true;
    for (int64_t f : k_depth_formats) if (f == createInfo->format) is_depth = true;
    if (!is_color && !is_depth) return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
    if (createInfo->faceCount != 1 || createInfo->sampleCount != 1 || createInfo->mipCount < 1 || createInfo->arraySize < 1) return XR_ERROR_FEATURE_UNSUPPORTED;
    if (createInfo->width == 0 || createInfo->height == 0 || createInfo->width > 4096 || createInfo->height > 4096) return XR_ERROR_VALIDATION_FAILURE;

    Swapchain *sc = NULL;
    for (uint32_t i = 0; i < MAX_SWAPCHAINS; i++) if (g.swapchains[i].magic != MAGIC_SWAPCHAIN) { sc = &g.swapchains[i]; break; }
    if (!sc) return XR_ERROR_LIMIT_REACHED;
    memset(sc, 0, sizeof(*sc));

    XrSwapchainUsageFlags u = createInfo->usageFlags;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = createInfo->width;
    d.Height = createInfo->height;
    d.DepthOrArraySize = (UINT16)createInfo->arraySize;
    d.MipLevels = (UINT16)createInfo->mipCount;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Format = (DXGI_FORMAT)createInfo->format;
    if ((u & XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT) || (is_depth && (u & XR_SWAPCHAIN_USAGE_SAMPLED_BIT))) d.Format = typeless(d.Format);
    if (u & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (u & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (u & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (is_color) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;  // the state contract below needs it

    D3D12_RESOURCE_STATES state = is_depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (is_depth) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    uint32_t count = (createInfo->createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT) ? 1 : MAX_IMAGES;
    for (uint32_t i = 0; i < count; i++) {
        HRESULT hr = s->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, NULL, IID_PPV_ARGS(&sc->images[i]));
        if (FAILED(hr)) {
            rt_log("CreateCommittedResource failed 0x%08lx", hr);
            sc->image_count = i;
            rt_swapchain_destroy(sc);
            return XR_ERROR_RUNTIME_FAILURE;
        }
        sc->images[i]->SetName(L"TengilLink swapchain image");
    }
    sc->magic = MAGIC_SWAPCHAIN;
    sc->session = s;
    sc->info = *createInfo;
    sc->info.next = NULL;
    sc->is_depth = is_depth;
    sc->image_count = count;
    sc->last_released = -1;
    rt_log("swapchain %ux%u x%u format %lld usage 0x%llx", createInfo->width, createInfo->height, createInfo->arraySize,
           (long long)createInfo->format, (unsigned long long)u);
    *swapchain = (XrSwapchain)sc;
    return XR_SUCCESS;
}

RT_API rt_xrDestroySwapchain(XrSwapchain swapchain)
{
    Lock l;
    Swapchain *sc = rt_swapchain(swapchain);
    if (!sc) return XR_ERROR_HANDLE_INVALID;
    Session *s = sc->session;
    if (s->queue && s->fence) {
        s->queue->Signal(s->fence, ++s->fence_value);
        wait_fence(s, s->fence_value);
    }
    rt_swapchain_destroy(sc);
    return XR_SUCCESS;
}

RT_API rt_xrEnumerateSwapchainImages(XrSwapchain swapchain, uint32_t imageCapacityInput, uint32_t *imageCountOutput, XrSwapchainImageBaseHeader *images)
{
    Lock l;
    Swapchain *sc = rt_swapchain(swapchain);
    if (!sc) return XR_ERROR_HANDLE_INVALID;
    XrSwapchainImageD3D12KHR *out = (XrSwapchainImageD3D12KHR *)images;
    if (imageCapacityInput && images && images->type != XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR) return XR_ERROR_VALIDATION_FAILURE;
    RT_TWO_CALL(imageCapacityInput, imageCountOutput, images, sc->image_count, out[i].texture = sc->images[i]);
}

RT_API rt_xrAcquireSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo *acquireInfo, uint32_t *index)
{
    (void)acquireInfo;
    Lock l;
    Swapchain *sc = rt_swapchain(swapchain);
    if (!sc) return XR_ERROR_HANDLE_INVALID;
    if (!index) return XR_ERROR_VALIDATION_FAILURE;
    if (sc->acquired_count == sc->image_count) return XR_ERROR_CALL_ORDER_INVALID;
    if ((sc->info.createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT) && sc->last_released >= 0) return XR_ERROR_CALL_ORDER_INVALID;
    uint32_t i = sc->next_acquire;
    sc->next_acquire = (sc->next_acquire + 1) % sc->image_count;
    sc->acquired[sc->acquired_count++] = i;
    if (sc->acquired_count == 1) sc->head_waited = false;
    *index = i;
    return XR_SUCCESS;
}

RT_API rt_xrWaitSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageWaitInfo *waitInfo)
{
    (void)waitInfo;
    Lock l;
    Swapchain *sc = rt_swapchain(swapchain);
    if (!sc) return XR_ERROR_HANDLE_INVALID;
    if (sc->acquired_count == 0 || sc->head_waited) return XR_ERROR_CALL_ORDER_INVALID;
    // The runtime's own GPU reads of an image go on the app's queue, so the app's later work is already ordered after them.
    sc->head_waited = true;
    return XR_SUCCESS;
}

RT_API rt_xrReleaseSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo *releaseInfo)
{
    (void)releaseInfo;
    Lock l;
    Swapchain *sc = rt_swapchain(swapchain);
    if (!sc) return XR_ERROR_HANDLE_INVALID;
    if (sc->acquired_count == 0 || !sc->head_waited) return XR_ERROR_CALL_ORDER_INVALID;
    sc->last_released = (int32_t)sc->acquired[0];
    for (uint32_t i = 1; i < sc->acquired_count; i++) sc->acquired[i - 1] = sc->acquired[i];
    sc->acquired_count--;
    sc->head_waited = false;
    return XR_SUCCESS;
}
