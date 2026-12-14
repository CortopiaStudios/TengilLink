// TengilLink Quest client: declarations shared by main.c, net.c and dec.c.

#ifndef CLIENT_H
#define CLIENT_H

#include <stdbool.h>
#include <stdint.h>
#include <android/log.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include "tl_proto.h"
#include "tl_version.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "tengillink", __VA_ARGS__)

// main.c
int64_t client_now(void);                        // XrTime now (the client clock on the wire)

// net.c: one thread that connects to the PC (127.0.0.1:9757 through `adb reverse`) and reads messages.
void net_start(void);
void net_set_hello(const tl_hmd *hmd);           // sent on every (re)connect once set
bool net_connected(void);
bool net_send(uint32_t type, const void *data, uint32_t size);
bool net_take_haptic(tl_msg_haptic *out);        // main thread: next haptic command, if any
float net_take_refresh(void);                    // main thread: refresh rate the PC asked for, or 0

// What the network and decoder threads are doing, for the periodic status line.
extern const char *volatile g_net_phase;
extern const char *volatile g_dec_phase;
void dec_log_status(void);

// dec.c: HEVC decoder. The network thread feeds it, the main thread shows its output.
typedef struct {
    GLuint tex;                // GL_TEXTURE_EXTERNAL_OES holding the newest decoded frame
    float u_scale, v_scale;    // part of the texture holding the picture (the rest is codec padding)
    tl_frame_info info;
    uint64_t seq;              // increases with every new frame; 0 = nothing decoded yet
    int64_t received, decoded; // client clock
} DecFrame;

void dec_configure(uint32_t width, uint32_t height);   // network thread, on CONFIG
void dec_submit(const tl_frame_info *info, const uint8_t *data, uint32_t size, int64_t received);  // network thread
void dec_reset(void);                                   // network thread, on disconnect
bool dec_update(DecFrame *out);                         // main thread (GL): true if a newer frame is in out
void dec_new_context(void);                             // main thread, after a new EGL context: forgets GL objects of the old one
void dec_drain(void);                                   // main thread when not rendering: lets the decoder keep going

#endif
