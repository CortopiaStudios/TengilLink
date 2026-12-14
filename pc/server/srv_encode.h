// Encoder interface. enc_* picks the backend by the GPU's vendor: AMF (AMD, srv_encode.cpp) or NVENC
// (NVIDIA, srv_nvenc.cpp). Both take an RGBA texture and give HEVC with the same settings.

#pragma once

bool enc_open(uint32_t width, uint32_t height, float fps, uint32_t bitrate);
bool enc_frame(ID3D11Texture2D *src, bool idr, const uint8_t **data, size_t *size);
bool enc_is_open(void);
void enc_set_fps(float fps);
void enc_close(void);

bool amf_open(uint32_t width, uint32_t height, float fps, uint32_t bitrate);
bool amf_frame(ID3D11Texture2D *src, bool idr, const uint8_t **data, size_t *size);
bool amf_is_open(void);
void amf_set_fps(float fps);
void amf_close(void);

bool nv_open(uint32_t width, uint32_t height, float fps, uint32_t bitrate);
bool nv_frame(ID3D11Texture2D *src, bool idr, const uint8_t **data, size_t *size);
bool nv_is_open(void);
void nv_set_fps(float fps);
void nv_close(void);
