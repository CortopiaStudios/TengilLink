// Pretends to be the Quest client: connects to tlserver, sends HELLO, answers pings, receives frames.
// Its clock runs 5 s ahead of the PC's, and it sends a head that moves sideways at 1 m/s, so a runtime
// frame's eye poses show whether clock sync, tracking and extrapolation work end to end.
// It also reports a recenter once a second; xrtest checks what the app sees of it.
// Writes the raw HEVC stream to a file so it can be inspected.
// Usage: nettest.exe [--seconds S] [--out file.hevc]

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "tl_shared.h"
#include "tl_proto.h"

static bool recv_all(SOCKET s, void *data, size_t size)
{
    char *p = (char *)data;
    while (size) {
        int n = recv(s, p, (int)size, 0);
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

#define CLOCK_OFFSET 5000000000ll
#define SPEED 1.0f  // m/s along x

static CRITICAL_SECTION g_send;
static SOCKET g_sock;
static volatile bool g_done;
static int64_t g_t0;

static int64_t client_now(void) { return tl_now_ns() + CLOCK_OFFSET; }
static float head_x(int64_t client_time) { return SPEED * (float)((client_time - g_t0) * 1e-9); }

static void send_msg(SOCKET s, uint32_t type, const void *data, uint32_t size)
{
    EnterCriticalSection(&g_send);
    tl_msg_header h = { type, size };
    send(s, (const char *)&h, sizeof(h), 0);
    if (size) send(s, (const char *)data, (int)size, 0);
    LeaveCriticalSection(&g_send);
}

// 72 Hz tracking, predicted 40 ms ahead like the headset does.
static DWORD WINAPI tracking_thread(LPVOID)
{
    for (int n = 1; !g_done; n++) {
        tl_tracking t = {};
        t.head.time = client_now() + 40000000;
        t.head.pose.orientation.w = 1;
        t.head.pose.position = { head_x(t.head.time), 1.6f, 0 };
        t.head.lin_vel = { SPEED, 0, 0 };
        t.head.flags = TL_POSE_VALID | TL_POSE_TRACKED | TL_VEL_VALID;
        t.hand[1].active = 1;
        t.hand[1].trigger = 0.5f;
        t.hand[1].grip = t.head;
        t.hand[1].aim = t.head;
        send_msg(g_sock, TL_MSG_TRACKING, &t, sizeof(t));
        if (n % 72 == 0) {
            tl_msg_recenter m = { TL_SPACE_LOCAL | TL_SPACE_STAGE | TL_SPACE_LOCAL_FLOOR };
            send_msg(g_sock, TL_MSG_RECENTER, &m, sizeof(m));
        }
        Sleep(14);
    }
    return 0;
}

int main(int argc, char **argv)
{
    double seconds = 3;
    const char *out_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out_path = argv[++i];
    }
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(TL_TCP_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (sockaddr *)&a, sizeof(a)) != 0) { printf("connect failed (is tlserver running?)\n"); return 1; }
    InitializeCriticalSection(&g_send);
    g_sock = s;
    g_t0 = client_now();
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));

    tl_msg_hello hello = {};
    hello.version = TL_PROTO_VERSION;
    hello.hmd = tl_hmd_default();
    strcpy(hello.hmd.model, "nettest");
    send_msg(s, TL_MSG_HELLO, &hello, sizeof(hello));
    HANDLE tracker = CreateThread(NULL, 0, tracking_thread, NULL, 0, NULL);
    uint32_t app_frames = 0;
    float max_err = 0, sum_err = 0;

    FILE *out = out_path ? fopen(out_path, "wb") : NULL;
    uint8_t *buf = (uint8_t *)malloc(8 << 20);
    int64_t start = tl_now_ns(), first_frame = 0;
    uint32_t frames = 0, idrs = 0, pings = 0, haptics = 0;
    uint64_t bytes = 0, max_frame = 0;
    int64_t lat_sum = 0;
    tl_msg_config cfg = {};
    while (tl_now_ns() - start < (int64_t)(seconds * 1e9)) {
        tl_msg_header h;
        if (!recv_all(s, &h, sizeof(h)) || h.size > (8u << 20) || !recv_all(s, buf, h.size)) { printf("connection lost\n"); break; }
        if (h.type == TL_MSG_PING) {
            tl_msg_ping *p = (tl_msg_ping *)buf;
            p->client_time = client_now();
            send_msg(s, TL_MSG_PONG, p, sizeof(*p));
            pings++;
        } else if (h.type == TL_MSG_HAPTIC) {
            tl_msg_haptic *m = (tl_msg_haptic *)buf;
            if (m->hand == 1 && m->amplitude > 0.49f && m->amplitude < 0.51f) haptics++;
        } else if (h.type == TL_MSG_CONFIG) {
            cfg = *(tl_msg_config *)buf;
            printf("config: codec %u, %ux%u, %u Mbps\n", cfg.codec, cfg.width, cfg.height, cfg.bitrate / 1000000);
        } else if (h.type == TL_MSG_FRAME) {
            tl_frame_info *fi = (tl_frame_info *)buf;
            uint32_t n = h.size - (uint32_t)sizeof(*fi);
            if (!frames) first_frame = tl_now_ns();
            frames++;
            bytes += n;
            if (n > max_frame) max_frame = n;
            if (fi->flags & TL_FRAME_IDR) idrs++;
            lat_sum += fi->encode_time - fi->submit_time;
            if (out) fwrite(buf + sizeof(*fi), 1, n, out);
            // Like a headset: the frame shows at the next vsync (72 Hz grid) at least 20 ms from now.
            const int64_t period = 13888889;
            int64_t shown = client_now() + 20000000;
            shown = g_t0 + ((shown - g_t0) / period + 1) * period;
            tl_msg_stats st = { fi->frame, client_now(), client_now(), shown };
            send_msg(s, TL_MSG_STATS, &st, sizeof(st));
            if (!(fi->flags & TL_FRAME_PATTERN) && fi->display_time) {
                // The app rendered for display_time (PC clock): its eyes should sit where the head is then.
                float x = (fi->eye_pose[0].position.x + fi->eye_pose[1].position.x) * 0.5f;
                float err = fabsf(x - head_x(fi->display_time + CLOCK_OFFSET));
                if (app_frames++ > 20) {  // after clock sync settles
                    if (err > max_err) max_err = err;
                    sum_err += err;
                }
            }
        }
    }
    double dt = (tl_now_ns() - first_frame) / 1e9;
    printf("frames %u (%.1f fps), IDR %u, avg %.1f KB, max %.1f KB, %.1f Mbps, submit->encoded %.2f ms, pings %u\n", frames,
           frames / dt, idrs, frames ? bytes / 1024.0 / frames : 0.0, max_frame / 1024.0, bytes * 8 / dt / 1e6,
           frames ? lat_sum / 1e6 / frames : 0.0, pings);
    g_done = true;
    WaitForSingleObject(tracker, 1000);
    printf("haptics received for the right hand: %u\n", haptics);
    bool pose_ok = true;
    if (app_frames > 20) {
        printf("app frames %u: head position error avg %.1f mm, max %.1f mm\n", app_frames, sum_err / (app_frames - 21) * 1000, max_err * 1000);
        pose_ok = max_err < 0.02f;
    }
    if (out) fclose(out);
    closesocket(s);
    return frames > 0 && idrs > 0 && pose_ok ? 0 : 1;
}
