// Video encoder: NVIDIA NVENC, HEVC, ultra-low-latency, infinite GOP (IDR only on request).
// Same settings as the AMF encoder in srv_encode.cpp. NVENC takes the RGBA texture as it is and converts it
// to YUV 4:2:0 itself. Needs a driver with NVENC API 12.1 (531.61 or newer). nvEncodeAPI64.dll comes with it.

#pragma warning(push)
#pragma warning(disable : 4100 4201 4244 4245 4996)
#include <nvEncodeAPI.h>
#pragma warning(pop)

#include "srv.h"
#include "srv_encode.h"
#include <stdlib.h>

static struct {
    HMODULE dll;
    NV_ENCODE_API_FUNCTION_LIST fn;
    void *enc;
    NV_ENC_INITIALIZE_PARAMS init;
    NV_ENC_CONFIG cfg;
    NV_ENC_OUTPUT_PTR bitstream;
    ID3D11Texture2D *registered_tex;  // the source texture registered with NVENC (it changes when the size does)
    NV_ENC_REGISTERED_PTR registered;
    uint64_t frame;
    uint8_t *out;
    size_t out_cap;
} N;

typedef NVENCSTATUS(NVENCAPI *CreateInstanceFn)(NV_ENCODE_API_FUNCTION_LIST *);
typedef NVENCSTATUS(NVENCAPI *MaxVersionFn)(uint32_t *);

#define NV_CHECK(call) do { NVENCSTATUS r_ = (call); if (r_ != NV_ENC_SUCCESS) { srv_log("NVENC %s failed: %d", #call, (int)r_); nv_close(); return false; } } while (0)

static void nv_unregister(void)
{
    if (N.registered) N.fn.nvEncUnregisterResource(N.enc, N.registered);
    N.registered = NULL;
    N.registered_tex = NULL;
}

void nv_close(void)
{
    if (!N.enc) return;
    NV_ENC_PIC_PARAMS eos = {};
    eos.version = NV_ENC_PIC_PARAMS_VER;
    eos.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
    N.fn.nvEncEncodePicture(N.enc, &eos);
    nv_unregister();
    if (N.bitstream) N.fn.nvEncDestroyBitstreamBuffer(N.enc, N.bitstream);
    N.bitstream = NULL;
    N.fn.nvEncDestroyEncoder(N.enc);
    N.enc = NULL;
}

static bool nv_load(void)
{
    if (N.fn.nvEncOpenEncodeSessionEx) return true;
    if (!N.dll) N.dll = LoadLibraryW(L"nvEncodeAPI64.dll");
    if (!N.dll) { srv_log("nvEncodeAPI64.dll not found: no NVIDIA encoder"); return false; }
    MaxVersionFn max_version = (MaxVersionFn)GetProcAddress(N.dll, "NvEncodeAPIGetMaxSupportedVersion");
    CreateInstanceFn create = (CreateInstanceFn)GetProcAddress(N.dll, "NvEncodeAPICreateInstance");
    uint32_t have = 0;
    if (!max_version || !create || max_version(&have) != NV_ENC_SUCCESS) { srv_log("nvEncodeAPI64.dll is unusable"); return false; }
    uint32_t need = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
    if (have < need) {
        srv_log("the NVIDIA driver has NVENC API %u.%u, TengilLink needs %u.%u: update the driver (531.61 or newer)",
                have >> 4, have & 15, need >> 4, need & 15);
        return false;
    }
    NV_ENCODE_API_FUNCTION_LIST fn = {};
    fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (create(&fn) != NV_ENC_SUCCESS || !fn.nvEncOpenEncodeSessionEx) { srv_log("NvEncodeAPICreateInstance failed"); return false; }
    N.fn = fn;
    return true;
}

static void nv_rate(float fps, uint32_t bitrate)
{
    N.init.frameRateNum = (uint32_t)(fps * 1000);
    N.init.frameRateDen = 1000;
    N.cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    N.cfg.rcParams.averageBitRate = bitrate;
    N.cfg.rcParams.maxBitRate = bitrate;
    N.cfg.rcParams.vbvBufferSize = (uint32_t)(bitrate / fps);  // about one frame
    N.cfg.rcParams.vbvInitialDelay = N.cfg.rcParams.vbvBufferSize;
}

bool nv_open(uint32_t width, uint32_t height, float fps, uint32_t bitrate)
{
    nv_close();
    if (!nv_load()) return false;

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS session = {};
    session.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    session.device = S.dev;
    session.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    session.apiVersion = NVENCAPI_VERSION;
    NV_CHECK(N.fn.nvEncOpenEncodeSessionEx(&session, &N.enc));

    NV_ENC_PRESET_CONFIG preset = {};
    preset.version = NV_ENC_PRESET_CONFIG_VER;
    preset.presetCfg.version = NV_ENC_CONFIG_VER;
    NV_CHECK(N.fn.nvEncGetEncodePresetConfigEx(N.enc, NV_ENC_CODEC_HEVC_GUID, NV_ENC_PRESET_P1_GUID, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &preset));
    N.cfg = preset.presetCfg;
    N.cfg.profileGUID = NV_ENC_HEVC_PROFILE_MAIN_GUID;
    N.cfg.gopLength = NVENC_INFINITE_GOPLENGTH;
    N.cfg.frameIntervalP = 1;  // no B-frames
    NV_ENC_CONFIG_HEVC *hevc = &N.cfg.encodeCodecConfig.hevcConfig;
    hevc->idrPeriod = NVENC_INFINITE_GOPLENGTH;
    hevc->repeatSPSPPS = 1;  // headers with every IDR, like AMF's IDR_ALIGNED
    hevc->maxNumRefFramesInDPB = 1;
    hevc->chromaFormatIDC = 1;
    // The decoder converts back with these; NVENC converts RGB to YUV with the same matrix.
    NV_ENC_CONFIG_HEVC_VUI_PARAMETERS *vui = &hevc->hevcVUIParameters;
    vui->videoSignalTypePresentFlag = 1;
    vui->videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
    vui->videoFullRangeFlag = 0;
    vui->colourDescriptionPresentFlag = 1;
    vui->colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
    vui->transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
    vui->colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;

    N.init = {};
    N.init.version = NV_ENC_INITIALIZE_PARAMS_VER;
    N.init.encodeGUID = NV_ENC_CODEC_HEVC_GUID;
    N.init.presetGUID = NV_ENC_PRESET_P1_GUID;
    N.init.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    N.init.encodeWidth = N.init.darWidth = N.init.maxEncodeWidth = width;
    N.init.encodeHeight = N.init.darHeight = N.init.maxEncodeHeight = height;
    N.init.enablePTD = 1;
    N.init.enableEncodeAsync = 0;  // nvEncLockBitstream waits for the frame
    N.init.encodeConfig = &N.cfg;
    nv_rate(fps, bitrate);
    NV_CHECK(N.fn.nvEncInitializeEncoder(N.enc, &N.init));

    NV_ENC_CREATE_BITSTREAM_BUFFER bs = {};
    bs.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    NV_CHECK(N.fn.nvEncCreateBitstreamBuffer(N.enc, &bs));
    N.bitstream = bs.bitstreamBuffer;
    N.frame = 0;
    srv_log("encoder: NVENC HEVC %ux%u @ %.1f Hz, %u Mbps", width, height, fps, bitrate / 1000000);
    return true;
}

bool nv_is_open(void) { return N.enc != NULL; }

void nv_set_fps(float fps)
{
    if (!N.enc) return;
    nv_rate(fps, N.cfg.rcParams.averageBitRate);
    NV_ENC_RECONFIGURE_PARAMS re = {};
    re.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    re.reInitEncodeParams = N.init;
    NVENCSTATUS r = N.fn.nvEncReconfigureEncoder(N.enc, &re);
    srv_log("encoder: %.1f Hz (%d)", fps, (int)r);
}

// Encodes src, an RGBA texture of the opened size that must not change until this returns.
// Blocks until the bitstream is ready; *data stays valid until the next call.
bool nv_frame(ID3D11Texture2D *src, bool idr, const uint8_t **data, size_t *size)
{
    if (!N.enc) return false;
    if (src != N.registered_tex) {
        nv_unregister();
        NV_ENC_REGISTER_RESOURCE reg = {};
        reg.version = NV_ENC_REGISTER_RESOURCE_VER;
        reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        reg.resourceToRegister = src;
        reg.width = N.init.encodeWidth;
        reg.height = N.init.encodeHeight;
        reg.bufferFormat = NV_ENC_BUFFER_FORMAT_ABGR;  // R8G8B8A8_UNORM: R in the lowest byte
        reg.bufferUsage = NV_ENC_INPUT_IMAGE;
        NVENCSTATUS r = N.fn.nvEncRegisterResource(N.enc, &reg);
        if (r != NV_ENC_SUCCESS) { srv_log("NVENC register input failed: %d", (int)r); return false; }
        N.registered = reg.registeredResource;
        N.registered_tex = src;
    }

    NV_ENC_MAP_INPUT_RESOURCE map = {};
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = N.registered;
    NVENCSTATUS r = N.fn.nvEncMapInputResource(N.enc, &map);
    if (r != NV_ENC_SUCCESS) { srv_log("NVENC map input failed: %d", (int)r); return false; }

    NV_ENC_PIC_PARAMS pic = {};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = N.init.encodeWidth;
    pic.inputHeight = N.init.encodeHeight;
    pic.inputPitch = pic.inputWidth;
    pic.inputBuffer = map.mappedResource;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.outputBitstream = N.bitstream;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.inputTimeStamp = N.frame++;
    if (idr) pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    r = N.fn.nvEncEncodePicture(N.enc, &pic);
    if (r != NV_ENC_SUCCESS) {
        N.fn.nvEncUnmapInputResource(N.enc, map.mappedResource);
        srv_log("NVENC encode failed: %d", (int)r);
        return false;
    }

    NV_ENC_LOCK_BITSTREAM lock = {};
    lock.version = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = N.bitstream;
    r = N.fn.nvEncLockBitstream(N.enc, &lock);
    if (r != NV_ENC_SUCCESS) {
        N.fn.nvEncUnmapInputResource(N.enc, map.mappedResource);
        srv_log("NVENC lock bitstream failed: %d", (int)r);
        return false;
    }
    size_t n = lock.bitstreamSizeInBytes;
    if (n > N.out_cap) {
        free(N.out);
        N.out_cap = n * 2;
        N.out = (uint8_t *)malloc(N.out_cap);
    }
    memcpy(N.out, lock.bitstreamBufferPtr, n);
    N.fn.nvEncUnlockBitstream(N.enc, N.bitstream);
    N.fn.nvEncUnmapInputResource(N.enc, map.mappedResource);
    *data = N.out;
    *size = n;
    return true;
}
