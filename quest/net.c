// Connection to the PC server. Always the client connects: over USB to 127.0.0.1:9757, which `adb reverse` forwards.

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "client.h"

#define MAX_PAYLOAD (8u << 20)
#define HAPTIC_QUEUE 16

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;  // socket writes and the inbox below
static int g_sock = -1;
static bool g_hello_set;
static tl_hmd g_hello;
static tl_msg_haptic g_haptic[HAPTIC_QUEUE];
static uint32_t g_haptic_head, g_haptic_tail;
static float g_refresh;
const char *volatile g_net_phase = "start";

static bool send_all(int s, const void *data, size_t size)
{
    const uint8_t *p = (const uint8_t *)data;
    while (size) {
        ssize_t n = send(s, p, size, MSG_NOSIGNAL);
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

static bool recv_all(int s, void *data, size_t size)
{
    uint8_t *p = (uint8_t *)data;
    while (size) {
        ssize_t n = recv(s, p, size, 0);
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

static bool send_locked(uint32_t type, const void *data, uint32_t size)
{
    if (g_sock < 0) return false;
    const char *prev = g_net_phase;
    tl_msg_header h = { type, size };
    bool ok = send_all(g_sock, &h, sizeof(h)) && (!size || send_all(g_sock, data, size));
    (void)prev;
    if (ok) return true;
    LOG("send failed (%s), reconnecting", strerror(errno));
    shutdown(g_sock, SHUT_RDWR);  // the reader thread notices and reconnects
    return false;
}

bool net_send(uint32_t type, const void *data, uint32_t size)
{
    pthread_mutex_lock(&g_lock);
    bool ok = send_locked(type, data, size);
    pthread_mutex_unlock(&g_lock);
    return ok;
}

bool net_connected(void) { return g_sock >= 0; }

void net_set_hello(const tl_hmd *hmd)
{
    pthread_mutex_lock(&g_lock);
    g_hello = *hmd;
    bool resend = g_hello_set && g_sock >= 0;
    g_hello_set = true;
    if (resend) {
        tl_msg_hello m = { TL_PROTO_VERSION, TL_VERSION_CODE, g_hello };
        send_locked(TL_MSG_HELLO, &m, sizeof(m));
    }
    pthread_mutex_unlock(&g_lock);
}

bool net_take_haptic(tl_msg_haptic *out)
{
    pthread_mutex_lock(&g_lock);
    bool any = g_haptic_tail != g_haptic_head;
    if (any) *out = g_haptic[g_haptic_tail++ % HAPTIC_QUEUE];
    pthread_mutex_unlock(&g_lock);
    return any;
}

float net_take_refresh(void)
{
    pthread_mutex_lock(&g_lock);
    float r = g_refresh;
    g_refresh = 0;
    pthread_mutex_unlock(&g_lock);
    return r;
}

static void handle(uint32_t type, uint8_t *p, uint32_t size, int64_t received)
{
    switch (type) {
    case TL_MSG_PING:
        if (size >= sizeof(tl_msg_ping)) {
            tl_msg_ping *m = (tl_msg_ping *)p;
            m->client_time = client_now();
            g_net_phase = "pong";
            net_send(TL_MSG_PONG, m, sizeof(*m));
        }
        break;
    case TL_MSG_CONFIG:
        if (size >= sizeof(tl_msg_config)) {
            tl_msg_config *m = (tl_msg_config *)p;
            LOG("config: codec %u, %ux%u, %u Mbps", m->codec, m->width, m->height, m->bitrate / 1000000);
            dec_configure(m->width, m->height);
            if (m->refresh > 0) {
                pthread_mutex_lock(&g_lock);
                g_refresh = m->refresh;
                pthread_mutex_unlock(&g_lock);
            }
        }
        break;
    case TL_MSG_FRAME:
        if (size >= sizeof(tl_frame_info)) dec_submit((tl_frame_info *)p, p + sizeof(tl_frame_info), size - (uint32_t)sizeof(tl_frame_info), received);
        break;
    case TL_MSG_HAPTIC:
        if (size >= sizeof(tl_msg_haptic)) {
            pthread_mutex_lock(&g_lock);
            if (g_haptic_head - g_haptic_tail < HAPTIC_QUEUE) g_haptic[g_haptic_head++ % HAPTIC_QUEUE] = *(tl_msg_haptic *)p;
            pthread_mutex_unlock(&g_lock);
        }
        break;
    case TL_MSG_REFRESH:
        if (size >= sizeof(tl_msg_refresh)) {
            pthread_mutex_lock(&g_lock);
            g_refresh = ((tl_msg_refresh *)p)->refresh;
            pthread_mutex_unlock(&g_lock);
        }
        break;
    }
}

static void *net_thread(void *arg)
{
    (void)arg;
    uint8_t *payload = (uint8_t *)malloc(MAX_PAYLOAD);
    bool logged_waiting = false;
    for (;;) {
        if (!g_hello_set) { usleep(100000); continue; }
        g_net_phase = "connect";
        int s = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_port = htons(TL_TCP_PORT);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
            if (!logged_waiting) LOG("waiting for the PC (connect: %s)", strerror(errno));
            logged_waiting = true;
            close(s);
            usleep(500000);
            continue;
        }
        int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        int buf = 4 << 20;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
        struct timeval tv = { 0, 100000 };  // a stuck send must not stall the render loop for long
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        pthread_mutex_lock(&g_lock);
        g_sock = s;
        tl_msg_hello m = { TL_PROTO_VERSION, TL_VERSION_CODE, g_hello };
        bool ok = send_locked(TL_MSG_HELLO, &m, sizeof(m));
        pthread_mutex_unlock(&g_lock);

        // Through adb reverse, connect succeeds even when nothing listens on the PC; the stream then ends at once.
        uint32_t messages = 0;
        while (ok) {
            tl_msg_header h;
            g_net_phase = "recv";
            if (!recv_all(s, &h, sizeof(h))) break;
            if (h.size > MAX_PAYLOAD) { LOG("message too large: %u", h.size); break; }
            if (h.size && !recv_all(s, payload, h.size)) break;
            if (messages++ == 0) { LOG("connected to the PC"); logged_waiting = false; }
            g_net_phase = "handle";
            handle(h.type, payload, h.size, client_now());
        }

        pthread_mutex_lock(&g_lock);
        g_sock = -1;
        pthread_mutex_unlock(&g_lock);
        close(s);
        dec_reset();
        if (messages) LOG("disconnected from the PC");
        usleep(messages ? 100000 : 500000);
    }
    return NULL;
}

// Once per process: Horizon OS can destroy and recreate the activity in the same process (seen after
// am start on a running client), and android_main then runs again. A second network thread would take over
// g_sock while the first kept reading video, so nothing sent from the headset reached the PC.
void net_start(void)
{
    static bool started;
    if (started) return;
    started = true;
    pthread_t t;
    pthread_create(&t, NULL, net_thread, NULL);
    pthread_detach(t);
}
