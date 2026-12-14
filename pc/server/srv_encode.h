// Encoder interface. One implementation today (AMF); an NVENC one would provide the same functions.

#pragma once

bool enc_open(uint32_t width, uint32_t height, float fps, uint32_t bitrate);
bool enc_frame(ID3D11Texture2D *src, bool idr, const uint8_t **data, size_t *size);
bool enc_is_open(void);
void enc_set_fps(float fps);
void enc_close(void);
