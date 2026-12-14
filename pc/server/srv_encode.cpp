// Video encoder: AMD AMF, HEVC, ultra-low-latency, infinite GOP (IDR only on request).
// The enc_* functions at the end pick AMF or NVENC (srv_nvenc.cpp) by the GPU's vendor.

#pragma warning(push)
#pragma warning(disable : 4100 4189 4244 4245 4458 4505 4530 4996)
#include <AMF/core/Factory.h>
#include <AMF/components/VideoEncoderHEVC.h>
#include <AMF/components/VideoConverter.h>
#include <AMF/components/ColorSpace.h>
#pragma warning(pop)

// After the AMF headers: they pull in standard C++ headers that would otherwise see the global S.
#include "srv.h"
#include "srv_encode.h"
#include <stdlib.h>

static struct {
    HMODULE dll;
    amf::AMFFactory *factory;
    amf::AMFContext *ctx;
    amf::AMFComponent *conv;
    amf::AMFComponent *enc;
    uint32_t width, height;
    uint8_t *out;
    size_t out_cap;
} E;

#define AMF_CHECK(call) do { AMF_RESULT r_ = (call); if (r_ != AMF_OK) { srv_log("AMF %s failed: %d", #call, (int)r_); amf_close(); return false; } } while (0)

void amf_close(void)
{
    if (E.enc) { E.enc->Terminate(); E.enc->Release(); E.enc = NULL; }
    if (E.conv) { E.conv->Terminate(); E.conv->Release(); E.conv = NULL; }
    if (E.ctx) { E.ctx->Terminate(); E.ctx->Release(); E.ctx = NULL; }
    E.width = E.height = 0;
}

bool amf_open(uint32_t width, uint32_t height, float fps, uint32_t bitrate)
{
    amf_close();
    if (!E.dll) {
        E.dll = LoadLibraryW(AMF_DLL_NAME);
        if (!E.dll) { srv_log("%ls not found: no AMD encoder", AMF_DLL_NAME); return false; }
        AMFInit_Fn init = (AMFInit_Fn)GetProcAddress(E.dll, AMF_INIT_FUNCTION_NAME);
        if (!init || init(AMF_FULL_VERSION, &E.factory) != AMF_OK) { srv_log("AMFInit failed"); return false; }
    }
    AMF_CHECK(E.factory->CreateContext(&E.ctx));
    AMF_CHECK(E.ctx->InitDX11(S.dev));

    AMF_CHECK(E.factory->CreateComponent(E.ctx, AMFVideoConverter, &E.conv));
    AMF_CHECK(E.conv->SetProperty(AMF_VIDEO_CONVERTER_MEMORY_TYPE, (amf_int64)amf::AMF_MEMORY_DX11));
    AMF_CHECK(E.conv->SetProperty(AMF_VIDEO_CONVERTER_OUTPUT_FORMAT, (amf_int64)amf::AMF_SURFACE_NV12));
    AMF_CHECK(E.conv->SetProperty(AMF_VIDEO_CONVERTER_OUTPUT_SIZE, AMFConstructSize((amf_int32)width, (amf_int32)height)));
    AMF_CHECK(E.conv->SetProperty(AMF_VIDEO_CONVERTER_COLOR_PROFILE, (amf_int64)AMF_VIDEO_CONVERTER_COLOR_PROFILE_709));
    AMF_CHECK(E.conv->SetProperty(AMF_VIDEO_CONVERTER_OUTPUT_COLOR_RANGE, (amf_int64)AMF_COLOR_RANGE_STUDIO));
    AMF_CHECK(E.conv->Init(amf::AMF_SURFACE_RGBA, (amf_int32)width, (amf_int32)height));

    AMF_CHECK(E.factory->CreateComponent(E.ctx, AMFVideoEncoder_HEVC, &E.enc));
    AMF_CHECK(E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_USAGE, (amf_int64)AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY));
    AMF_CHECK(E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, AMFConstructSize((amf_int32)width, (amf_int32)height)));
    AMF_CHECK(E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, AMFConstructRate((amf_uint32)(fps * 1000), 1000)));
    AMF_CHECK(E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD, (amf_int64)AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CBR));
    AMF_CHECK(E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, (amf_int64)bitrate));
    AMF_CHECK(E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, (amf_int64)bitrate));
    E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, (amf_int64)(bitrate / fps));  // about one frame
    E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET, (amf_int64)AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_SPEED);
    E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_LOWLATENCY_MODE, true);
    E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE, false);
    E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_ENABLE_VBAQ, false);
    E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, (amf_int64)0);
    E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR, (amf_int64)0);
    E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_MAX_NUM_REFRAMES, (amf_int64)1);
    E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE, (amf_int64)AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED);
    E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT, (amf_int64)50);
    E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PROFILE, (amf_int64)AMF_VIDEO_CONVERTER_COLOR_PROFILE_709);
    E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE, (amf_int64)AMF_VIDEO_CONVERTER_COLOR_PROFILE_709);
    E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_FULL_RANGE_COLOR, false);
    AMF_CHECK(E.enc->Init(amf::AMF_SURFACE_NV12, (amf_int32)width, (amf_int32)height));

    E.width = width;
    E.height = height;
    srv_log("encoder: AMF HEVC %ux%u @ %.1f Hz, %u Mbps", width, height, fps, bitrate / 1000000);
    return true;
}

bool amf_is_open(void) { return E.enc != NULL; }

void amf_set_fps(float fps)
{
    if (!E.enc) return;
    AMF_RESULT r = E.enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, AMFConstructRate((amf_uint32)(fps * 1000), 1000));
    srv_log("encoder: %.1f Hz (%d)", fps, (int)r);
}

// Encodes src, an RGBA texture of the opened size that must not change until this returns.
// Blocks until the bitstream is ready; *data stays valid until the next call.
bool amf_frame(ID3D11Texture2D *src, bool idr, const uint8_t **data, size_t *size)
{
    if (!E.enc) return false;
    amf::AMFSurface *surf = NULL;
    if (E.ctx->CreateSurfaceFromDX11Native(src, &surf, NULL) != AMF_OK) return false;
    AMF_RESULT r = E.conv->SubmitInput(surf);
    surf->Release();
    if (r != AMF_OK) { srv_log("converter SubmitInput: %d", (int)r); return false; }
    amf::AMFData *nv12 = NULL;
    for (int i = 0; i < 100 && !nv12; i++) {
        r = E.conv->QueryOutput(&nv12);
        if (!nv12) Sleep(0);
    }
    if (!nv12) { srv_log("converter produced nothing"); return false; }
    if (idr) {
        nv12->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE, (amf_int64)AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR);
        nv12->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, true);
    }
    r = E.enc->SubmitInput(nv12);
    nv12->Release();
    if (r != AMF_OK) { srv_log("encoder SubmitInput: %d", (int)r); return false; }

    amf::AMFData *out = NULL;
    for (int i = 0; i < 20 && !out; i++) E.enc->QueryOutput(&out);  // each call waits up to the query timeout
    if (!out) { srv_log("encoder produced nothing"); return false; }
    amf::AMFBuffer *buf = NULL;
    out->QueryInterface(amf::AMFBuffer::IID(), (void **)&buf);
    out->Release();
    if (!buf) return false;
    size_t n = buf->GetSize();
    if (n > E.out_cap) {
        free(E.out);
        E.out_cap = n * 2;
        E.out = (uint8_t *)malloc(E.out_cap);
    }
    memcpy(E.out, buf->GetNative(), n);
    buf->Release();
    *data = E.out;
    *size = n;
    return true;
}

// --- backend choice ---

static enum { ENC_NONE, ENC_AMF, ENC_NVENC } g_backend;

bool enc_open(uint32_t width, uint32_t height, float fps, uint32_t bitrate)
{
    enc_close();
    DXGI_ADAPTER_DESC1 desc;
    S.adapter->GetDesc1(&desc);
    if (desc.VendorId == 0x1002) g_backend = ENC_AMF;
    else if (desc.VendorId == 0x10DE) g_backend = ENC_NVENC;
    else {
        srv_log("no encoder for this GPU (vendor 0x%04x): TengilLink needs an AMD or NVIDIA GPU", desc.VendorId);
        return false;
    }
    return g_backend == ENC_AMF ? amf_open(width, height, fps, bitrate) : nv_open(width, height, fps, bitrate);
}

bool enc_frame(ID3D11Texture2D *src, bool idr, const uint8_t **data, size_t *size)
{
    if (g_backend == ENC_AMF) return amf_frame(src, idr, data, size);
    if (g_backend == ENC_NVENC) return nv_frame(src, idr, data, size);
    return false;
}

bool enc_is_open(void) { return g_backend == ENC_AMF ? amf_is_open() : g_backend == ENC_NVENC ? nv_is_open() : false; }

void enc_set_fps(float fps)
{
    if (g_backend == ENC_AMF) amf_set_fps(fps);
    if (g_backend == ENC_NVENC) nv_set_fps(fps);
}

void enc_close(void)
{
    if (g_backend == ENC_AMF) amf_close();
    if (g_backend == ENC_NVENC) nv_close();
    g_backend = ENC_NONE;
}
