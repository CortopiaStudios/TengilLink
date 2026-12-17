// Connection to the Quest client: one TCP socket, framed messages (common/tl_proto.h).
// The client always connects to the server: over USB through `adb reverse`, over Wi-Fi directly.

#include "srv.h"
#include "srv_net.h"
#include <iphlpapi.h>

#define CLOCK_SAMPLES 16
#define MAX_PAYLOAD (4u << 20)

static SOCKET g_listen = INVALID_SOCKET;
static SOCKET g_client = INVALID_SOCKET;
static CRITICAL_SECTION g_send_lock;

static struct {
    int64_t offset[CLOCK_SAMPLES];  // client - pc
    int64_t rtt[CLOCK_SAMPLES];
    uint32_t count, next;
    volatile LONG64 best_offset;
    volatile LONG valid;
} g_clock;

int64_t net_client_to_pc(int64_t client_time)
{
    return client_time - g_clock.best_offset;
}

int64_t net_pc_to_client(int64_t pc_time)
{
    return pc_time + g_clock.best_offset;
}

bool net_clock_valid(void) { return g_clock.valid != 0; }

static volatile LONG g_received;
static volatile LONG g_app_version;  // reported in HELLO by the connected headset app
uint32_t net_app_version(void) { return net_connected() ? (uint32_t)g_app_version : 0; }
uint32_t net_received(void) { return (uint32_t)g_received; }

void net_drop(void)
{
    EnterCriticalSection(&g_send_lock);
    if (g_client != INVALID_SOCKET) shutdown(g_client, SD_BOTH);  // the receive thread notices and cleans up
    LeaveCriticalSection(&g_send_lock);
}

static void clock_add(int64_t offset, int64_t rtt)
{
    g_clock.offset[g_clock.next] = offset;
    g_clock.rtt[g_clock.next] = rtt;
    g_clock.next = (g_clock.next + 1) % CLOCK_SAMPLES;
    if (g_clock.count < CLOCK_SAMPLES) g_clock.count++;
    uint32_t best = 0;
    for (uint32_t i = 1; i < g_clock.count; i++) if (g_clock.rtt[i] < g_clock.rtt[best]) best = i;
    InterlockedExchange64(&g_clock.best_offset, g_clock.offset[best]);
    InterlockedExchange(&g_clock.valid, 1);
}

static bool send_all(SOCKET s, const void *data, size_t size)
{
    const char *p = (const char *)data;
    while (size) {
        int n = send(s, p, (int)(size > (1u << 20) ? (1u << 20) : size), 0);
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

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

bool net_listening(void) { return g_listen != INVALID_SOCKET; }
bool net_connected(void) { return g_client != INVALID_SOCKET; }

// Sends one message made of up to two payload parts. Thread-safe.
bool net_send(uint32_t type, const void *a, size_t a_size, const void *b, size_t b_size)
{
    EnterCriticalSection(&g_send_lock);
    SOCKET s = g_client;
    bool ok = false;
    if (s != INVALID_SOCKET) {
        tl_msg_header h = { type, (uint32_t)(a_size + b_size) };
        ok = send_all(s, &h, sizeof(h)) && (!a_size || send_all(s, a, a_size)) && (!b_size || send_all(s, b, b_size));
        if (!ok) shutdown(s, SD_BOTH);  // the receive thread notices and cleans up
    }
    LeaveCriticalSection(&g_send_lock);
    return ok;
}

static void tracking_to_pc(tl_tracking *t)
{
    t->head.time = net_client_to_pc(t->head.time);
    for (int h = 0; h < 2; h++) {
        t->hand[h].grip.time = net_client_to_pc(t->hand[h].grip.time);
        t->hand[h].aim.time = net_client_to_pc(t->hand[h].aim.time);
    }
}

static void handle(uint32_t type, uint8_t *payload, uint32_t size)
{
    switch (type) {
    case TL_MSG_HELLO: {
        if (size < sizeof(tl_msg_hello)) return;
        tl_msg_hello *m = (tl_msg_hello *)payload;
        if (m->version != TL_PROTO_VERSION) { srv_log("client protocol %u, expected %u", m->version, TL_PROTO_VERSION); return; }
        m->hmd.model[sizeof(m->hmd.model) - 1] = 0;
        InterlockedExchange(&g_app_version, (LONG)m->app_version);
        srv_on_hello(&m->hmd);
        break;
    }
    case TL_MSG_TRACKING: {
        if (size < sizeof(tl_tracking) || !net_clock_valid()) return;
        tl_tracking t;
        memcpy(&t, payload, sizeof(t));
        tracking_to_pc(&t);
        srv_on_tracking(&t);
        break;
    }
    case TL_MSG_PONG: {
        if (size < sizeof(tl_msg_ping)) return;
        tl_msg_ping *m = (tl_msg_ping *)payload;
        int64_t now = tl_now_ns();
        int64_t rtt = now - m->pc_time;
        clock_add(m->client_time - (m->pc_time + rtt / 2), rtt);
        break;
    }
    case TL_MSG_STATS:
        if (size >= sizeof(tl_msg_stats) && net_clock_valid()) srv_on_stats((tl_msg_stats *)payload);
        break;
    case TL_MSG_IDR_REQUEST:
        srv_request_idr();
        break;
    case TL_MSG_REFRESH:
        if (size >= sizeof(tl_msg_refresh)) srv_on_refresh(((tl_msg_refresh *)payload)->refresh);
        break;
    case TL_MSG_RECENTER:
        if (size >= sizeof(tl_msg_recenter)) srv_on_recenter(((tl_msg_recenter *)payload)->spaces);
        break;
    }
}

static DWORD WINAPI net_thread(LPVOID)
{
    uint8_t *payload = (uint8_t *)malloc(MAX_PAYLOAD);
    while (!S.quit) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(g_listen, &fds);
        timeval tv = { 0, 200000 };
        if (select(0, &fds, NULL, NULL, &tv) <= 0) continue;
        sockaddr_in from;
        int from_len = sizeof(from);
        SOCKET s = accept(g_listen, (sockaddr *)&from, &from_len);
        if (s == INVALID_SOCKET) continue;
        int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
        int buf = 4 << 20;
        setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&buf, sizeof(buf));
        char addr[64];
        inet_ntop(AF_INET, &from.sin_addr, addr, sizeof(addr));
        srv_log("client connected from %s", addr);

        g_clock.count = g_clock.next = 0;
        g_clock.valid = 0;
        g_received = 0;
        g_app_version = 0;
        EnterCriticalSection(&g_send_lock);
        g_client = s;
        LeaveCriticalSection(&g_send_lock);

        for (;;) {
            tl_msg_header h;
            if (!recv_all(s, &h, sizeof(h))) break;
            if (h.size > MAX_PAYLOAD) { srv_log("message too large (%u bytes)", h.size); break; }
            if (h.size && !recv_all(s, payload, h.size)) break;
            InterlockedIncrement(&g_received);
            handle(h.type, payload, h.size);
        }

        EnterCriticalSection(&g_send_lock);
        g_client = INVALID_SOCKET;
        LeaveCriticalSection(&g_send_lock);
        closesocket(s);
        srv_on_disconnect();
        srv_log("client disconnected");
    }
    free(payload);
    return 0;
}

static int net_listen(void)  // 0, or the Winsock error
{
    g_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_listen == INVALID_SOCKET) return WSAGetLastError();
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(TL_TCP_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // USB through adb reverse only; Wi-Fi (M6) will widen this
    if (bind(g_listen, (sockaddr *)&a, sizeof(a)) == 0 && listen(g_listen, 2) == 0) return 0;
    int error = WSAGetLastError();
    closesocket(g_listen);
    g_listen = INVALID_SOCKET;
    return error;
}

// True when the process that opened the port has exited, so another one holds an inherited copy of its socket.
static bool port_owner_gone(void)
{
    static char buf[256 * 1024];
    DWORD size = sizeof(buf);
    if (GetExtendedTcpTable(buf, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) != NO_ERROR) return false;
    const MIB_TCPTABLE_OWNER_PID *t = (const MIB_TCPTABLE_OWNER_PID *)buf;
    for (DWORD i = 0; i < t->dwNumEntries; i++) {
        if (t->table[i].dwLocalPort != htons(TL_TCP_PORT)) continue;
        HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, t->table[i].dwOwningPid);
        if (!h) return GetLastError() == ERROR_INVALID_PARAMETER;  // no such process; access denied means it runs
        bool gone = WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
        CloseHandle(h);
        return gone;
    }
    return false;
}

bool net_start(void)
{
    InitializeCriticalSection(&g_send_lock);
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    int error = net_listen();
    if (error == WSAEADDRINUSE && port_owner_gone() && adb_run("kill-server", NULL, 0, 5000) == 0) {
        // Servers up to 0.3.4 passed their socket and log file on to the adb daemon they started. The first server
        // after an update from one of those finds both taken until that daemon exits.
        for (int i = 0; i < 30 && (error = net_listen()) == WSAEADDRINUSE; i++) Sleep(100);
        srv_log_open();
        srv_log("port %d was held by an adb daemon from an older server: stopped that daemon", TL_TCP_PORT);
    }
    if (error) {
        srv_log("cannot listen on port %d (error %d)", TL_TCP_PORT, error);
        char text[160];
        snprintf(text, sizeof(text), "Another program uses port %d, so the headset cannot connect. Close that program or restart the PC.", TL_TCP_PORT);
        srv_problem(text);
        return false;
    }
    CloseHandle(CreateThread(NULL, 0, net_thread, NULL, 0, NULL));
    srv_log("listening on 127.0.0.1:%d", TL_TCP_PORT);
    return true;
}

void net_ping(void)
{
    if (!net_connected()) return;
    tl_msg_ping m = { tl_now_ns(), 0 };
    net_send(TL_MSG_PING, &m, sizeof(m), NULL, 0);
}
