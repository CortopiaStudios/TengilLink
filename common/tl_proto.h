// TengilLink wire protocol and shared plain-data types.
// Included by the PC runtime, the PC server and the Quest client. C and C++.
// All fields are little-endian; both ends are little-endian, so structs go on the wire as-is.

#ifndef TL_PROTO_H
#define TL_PROTO_H

#include <stdint.h>
#include <openxr/openxr.h>

#define TL_PROTO_VERSION 1
#define TL_TCP_PORT 9757
#define TL_UDP_BEACON_PORT 9758
#define TL_MAX_REFRESH 8

// --- Tracking -------------------------------------------------------------

enum {
    TL_POSE_VALID   = 1u << 0,  // pose holds a real value
    TL_POSE_TRACKED = 1u << 1,  // currently tracked (not inferred)
    TL_VEL_VALID    = 1u << 2,  // lin_vel/ang_vel hold real values
};

typedef struct {
    int64_t time;            // XrTime of the sample (client clock on the wire, PC clock in shared memory)
    XrPosef pose;            // in the client's STAGE space
    XrVector3f lin_vel;      // m/s, STAGE space
    XrVector3f ang_vel;      // rad/s, STAGE space
    uint32_t flags;
    uint32_t pad;
} tl_sample;

enum {
    TL_BTN_AX     = 1u << 0,  // A on the right hand, X on the left
    TL_BTN_BY     = 1u << 1,  // B on the right hand, Y on the left
    TL_BTN_MENU   = 1u << 2,  // left hand only
    TL_BTN_STICK  = 1u << 3,
};

enum {
    TL_TOUCH_AX        = 1u << 0,
    TL_TOUCH_BY        = 1u << 1,
    TL_TOUCH_STICK     = 1u << 2,
    TL_TOUCH_TRIGGER   = 1u << 3,
    TL_TOUCH_THUMBREST = 1u << 4,
};

typedef struct {
    uint32_t active;         // controller connected and reporting
    uint32_t buttons;        // TL_BTN_*
    uint32_t touches;        // TL_TOUCH_*
    float trigger;           // 0..1
    float squeeze;           // 0..1
    float stick_x, stick_y;  // -1..1
    uint32_t pad;
    tl_sample grip;
    tl_sample aim;
} tl_hand;

typedef struct {
    tl_sample head;
    tl_hand hand[2];         // 0 = left, 1 = right
} tl_tracking;

// --- Headset description ---------------------------------------------------

typedef struct {
    uint32_t eye_width, eye_height;        // recommended per-eye render size
    XrFovf fov[2];
    XrPosef eye_in_head[2];                // eye pose relative to the head (VIEW space)
    float refresh_current;
    uint32_t refresh_count;
    float refresh[TL_MAX_REFRESH];
    char model[32];
} tl_hmd;

// --- Frames ----------------------------------------------------------------

typedef struct {
    uint64_t frame;          // frame number from the runtime (or the test pattern)
    int64_t display_time;    // predicted display time the frame was rendered for (PC clock)
    int64_t wait_time;       // PC time when xrWaitFrame returned
    int64_t submit_time;     // PC time at xrEndFrame
    int64_t encode_time;     // PC time when the encoder finished (set by the server)
    XrPosef eye_pose[2];     // eye poses used for rendering, STAGE space
    XrFovf fov[2];
    uint32_t eye_width, eye_height;  // size of each eye inside the encoded frame
    uint32_t flags;          // TL_FRAME_*
    uint32_t pad;
} tl_frame_info;

enum {
    TL_FRAME_IDR     = 1u << 0,
    TL_FRAME_PATTERN = 1u << 1,  // generated test pattern, not a runtime frame (head-locked on the client)
    TL_FRAME_IDLE    = 1u << 2,  // no app is running: the client shows its waiting screen instead of the picture
};

// --- Messages --------------------------------------------------------------

enum {
    TL_MSG_HELLO = 1,        // Q->PC  tl_msg_hello
    TL_MSG_CONFIG,           // PC->Q  tl_msg_config
    TL_MSG_TRACKING,         // Q->PC  tl_tracking
    TL_MSG_FRAME,            // PC->Q  tl_frame_info + codec bytes
    TL_MSG_HAPTIC,           // PC->Q  tl_msg_haptic
    TL_MSG_STATS,            // Q->PC  tl_msg_stats
    TL_MSG_PING,             // PC->Q  tl_msg_ping
    TL_MSG_PONG,             // Q->PC  tl_msg_ping (client_time filled in)
    TL_MSG_IDR_REQUEST,      // Q->PC  empty
    TL_MSG_REFRESH,          // Q->PC  tl_msg_refresh (display refresh rate changed)
    TL_MSG_RECENTER,         // Q->PC  tl_msg_recenter (sent after the first tracking sample in the new space)
};

typedef struct {
    uint32_t type;
    uint32_t size;           // payload bytes after this header
} tl_msg_header;

typedef struct {
    uint32_t version;        // TL_PROTO_VERSION
    uint32_t app_version;    // TL_VERSION_CODE of the headset app (0 before 0.3.1)
    tl_hmd hmd;
} tl_msg_hello;

enum { TL_CODEC_HEVC = 1, TL_CODEC_H264 = 2 };

typedef struct {
    uint32_t codec;
    uint32_t width, height;  // encoded frame size (both eyes side by side)
    uint32_t bitrate;        // bits per second
    float refresh;           // requested display refresh rate, 0 = keep
} tl_msg_config;

typedef struct {
    uint32_t hand;           // 0 = left, 1 = right
    float amplitude;         // 0..1, 0 stops
    float frequency;         // Hz, 0 = runtime default
    uint32_t pad;
    int64_t duration_ns;
} tl_msg_haptic;

typedef struct {
    uint64_t frame;
    int64_t received;        // client clock
    int64_t decoded;         // client clock
    int64_t displayed;       // client clock: predicted display time of the client frame that showed it
} tl_msg_stats;

typedef struct {
    int64_t pc_time;         // PC clock when the ping was sent
    int64_t client_time;     // client clock when the pong was sent
} tl_msg_ping;

typedef struct {
    float refresh;
    uint32_t pad;
} tl_msg_refresh;

enum {
    TL_SPACE_LOCAL       = 1u << 0,
    TL_SPACE_STAGE       = 1u << 1,
    TL_SPACE_LOCAL_FLOOR = 1u << 2,
};

typedef struct {
    uint32_t spaces;         // TL_SPACE_*: the reference spaces the headset reported as changed
} tl_msg_recenter;

#endif
