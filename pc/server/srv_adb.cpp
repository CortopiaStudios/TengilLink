// adb: keeps the `adb reverse` tunnel up, wakes the headset when Play is pressed, and retries
// (the watchdog) while the app plays and the headset shows nothing. DESIGN.md section 5.

#include "srv.h"
#include "srv_net.h"

static char g_adb[MAX_PATH];

// Runs `adb <args>`; returns its exit code, or -1. Output (stdout and stderr) goes to out if given.
int adb_run(const char *args, char *out, int out_size, DWORD timeout_ms)
{
    if (out && out_size) out[0] = 0;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 16)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOEXA si = {};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr;
    // adb may start its daemon, which outlives this server and keeps every handle it inherits. Only the pipe is
    // passed on: with the listening socket in the daemon, the next server could not open the port.
    alignas(16) char attributes[128];
    SIZE_T attributes_size = sizeof(attributes);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)attributes;
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attributes_size) ||
        !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &wr, sizeof(wr), NULL, NULL)) {
        CloseHandle(rd);
        CloseHandle(wr);
        return -1;
    }
    PROCESS_INFORMATION pi = {};
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "\"%s\" %s", g_adb, args);
    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    CloseHandle(wr);
    if (!ok) { CloseHandle(rd); return -1; }
    int used = 0;
    char tmp[512];
    DWORD n;
    DWORD start = GetTickCount();
    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) && avail) {
            if (!ReadFile(rd, tmp, sizeof(tmp), &n, NULL) || !n) break;
            if (out && used < out_size - 1) {
                int c = (int)n < out_size - 1 - used ? (int)n : out_size - 1 - used;
                memcpy(out + used, tmp, c);
                used += c;
                out[used] = 0;
            }
            continue;
        }
        if (WaitForSingleObject(pi.hProcess, 10) == WAIT_OBJECT_0) {
            while (PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) && avail && ReadFile(rd, tmp, sizeof(tmp), &n, NULL) && n) {
                if (out && used < out_size - 1) {
                    int c = (int)n < out_size - 1 - used ? (int)n : out_size - 1 - used;
                    memcpy(out + used, tmp, c);
                    used += c;
                    out[used] = 0;
                }
            }
            break;
        }
        if (GetTickCount() - start > timeout_ms) { TerminateProcess(pi.hProcess, 1); break; }
    }
    DWORD code = (DWORD)-1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(rd);
    return (int)code;
}

#define PACKAGE "com.cortopia.tengillink"
#define WAKE_INTERVAL_NS 10000000000ll
#define WAKE_ATTEMPTS 6

static bool g_prox_applied;
static HANDLE g_thread;

static bool runtime_alive(void)
{
    DWORD pid = (DWORD)S.shm->runtime_pid;
    if (!pid) return false;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    bool alive = h && WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    if (h) CloseHandle(h);
    if (!alive) {  // the app died without xrDestroyInstance
        srv_log("runtime process %lu is gone", pid);
        InterlockedExchange(&S.shm->session_running, 0);
        InterlockedCompareExchange(&S.shm->runtime_pid, 0, (LONG)pid);
    }
    return alive;
}

// The headset is showing our frames: it reported one in the last 2 s.
static bool headset_showing(void)
{
    return S.client_ready && tl_now_ns() - S.last_stats_time < 2000000000ll;
}

static void step(const char *what, const char *args)
{
    char out[1024];
    int code = adb_run(args, out, sizeof(out), 8000);
    out[strcspn(out, "\r\n")] = 0;
    srv_log("adb: %s -> %d%s%s", what, code, out[0] ? ": " : "", out);
}

// Wakes the headset and brings the client to the front. When the client is already connected it only
// wakes the display: `am start` on a running client makes Horizon OS restart its XR session.
static void wake(void)
{
    char reverse[64];
    snprintf(reverse, sizeof(reverse), "reverse tcp:%d tcp:%d", TL_TCP_PORT, TL_TCP_PORT);
    step("wake", "shell input keyevent KEYCODE_WAKEUP");
    // Only when the client is in front and showing frames is am start skipped: on a running session it
    // restarts XR. Connected is not enough, the client may sit behind Home with its session stopped.
    if (headset_showing()) {
        if (S.prox_override) {
            step("prox_close", "shell am broadcast -a com.oculus.vrpowermanager.prox_close");
            g_prox_applied = true;
        }
        return;
    }
    if (S.prox_override) {
        step("prox_close", "shell am broadcast -a com.oculus.vrpowermanager.prox_close");
        g_prox_applied = true;
    }
    step("reverse", reverse);
    step("start client", "shell am start -n " PACKAGE "/android.app.NativeActivity");
}

// Installs the headset app next to this exe (tengillink.apk, or quest\tengillink.apk in a dev build)
// when the headset has another version (a few seconds). Checked when the headset is found, and on Play.
static void ensure_client(void)
{
    char apk[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, apk, MAX_PATH);
    char *slash = n && n < MAX_PATH ? strrchr(apk, '\\') : NULL;
    if (!slash) return;
    strcpy(slash + 1, "tengillink.apk");
    if (GetFileAttributesA(apk) == INVALID_FILE_ATTRIBUTES) strcpy(slash + 1, "quest\\tengillink.apk");
    if (GetFileAttributesA(apk) == INVALID_FILE_ATTRIBUTES) return;

    char out[1024];
    adb_run("shell \"dumpsys package " PACKAGE " | grep -m1 versionCode=\"", out, sizeof(out), 5000);
    const char *v = strstr(out, "versionCode=");
    int installed = v ? atoi(v + 12) : 0;
    if (installed == TL_VERSION_CODE) return;
    if (installed) srv_log("headset app is version code %d, installing %d", installed, TL_VERSION_CODE);
    else srv_log("headset app not installed, installing version code %d", TL_VERSION_CODE);

    char args[MAX_PATH + 32];
    snprintf(args, sizeof(args), "install -r -d \"%s\"", apk);
    int code = adb_run(args, out, sizeof(out), 120000);
    if (strstr(out, "INSTALL_FAILED_UPDATE_INCOMPATIBLE")) {  // signed with another key: only a fresh install works
        srv_log("headset app was signed with another key: uninstalling it first");
        step("uninstall", "uninstall " PACKAGE);
        code = adb_run(args, out, sizeof(out), 120000);
    }
    char *failure = strstr(out, "Failure");  // adb install prints its progress first
    if (code == 0 && !failure) { srv_log("headset app installed"); return; }
    char *why = failure ? failure : out;
    why[strcspn(why, "\r\n")] = 0;
    srv_log("headset app install failed (%d): %s", code, why);
}

static void prox_restore(void)
{
    if (!g_prox_applied) return;
    step("automation_disable", "shell am broadcast -a com.oculus.vrpowermanager.automation_disable");
    g_prox_applied = false;
}

static DWORD WINAPI adb_thread(LPVOID)
{
    char out[4096];
    char reverse[64];
    snprintf(reverse, sizeof(reverse), "reverse tcp:%d tcp:%d", TL_TCP_PORT, TL_TCP_PORT);
    int device = -1;  // unknown
    LONG seen_instance = 0;  // the runtime usually starts this server, so its instance may predate this thread
    bool playing = false;
    int attempts = 0;
    int64_t next_wake = 0, next_reverse = 0, play_start = 0;
    LONG play_stats = 0;
    uint32_t last_rx = 0;
    int64_t last_rx_time = 0;
    while (!S.quit) {
        int64_t now = tl_now_ns();
        bool alive = runtime_alive();

        // A new xrCreateInstance means Play was pressed: wake the headset now, whatever state it is in.
        LONG seq = S.shm->instance_seq;
        if (seq != seen_instance && alive) {
            seen_instance = seq;
            playing = true;
            attempts = 0;
            next_wake = now;
            play_start = now;
            play_stats = S.stats_count;
            InterlockedExchange64(&S.first_stats_time, 0);
            srv_log("app started XR: waking the headset");
            // The headset app could have been removed or replaced since the headset was found. A connected app
            // that reported this version needs no check; otherwise one dumpsys (about 40 ms) before the launch.
            if (device == 1 && net_app_version() != TL_VERSION_CODE) ensure_client();
        }
        if (playing && !alive) {
            playing = false;
            int64_t first = S.first_stats_time;
            // One line per Play, for tools/soak.ps1 and for reading the log.
            if (first) srv_log("app stopped XR: headset showed %ld frames, first %.0f ms after Play", S.stats_count - play_stats, (first - play_start) / 1e6);
            else srv_log("app stopped XR: headset showed no frames");
            prox_restore();
        }

        // Keep the tunnel while nothing is connected (adb loses it on replug, reboot or adbd restart).
        if ((device == -1 || !net_connected()) && now >= next_reverse) {
            next_reverse = now + 2000000000ll;
            // Closing Unity stops the adb daemon, and a cold start can take over 5 s. Any adb command starts it,
            // but the daemon exits if that command is killed before it is up, so with a short timeout every
            // retry fails. start-server gets a long one; it returns at once when the daemon already runs.
            int code = adb_run("start-server", out, sizeof(out), 30000);
            if (code == 0) code = adb_run(reverse, out, sizeof(out), 5000);
            int d = code == 0;
            if (d != device) {
                out[strcspn(out, "\r\n")] = 0;
                if (d) ensure_client();
                if (d) srv_log("adb: headset found, reverse tunnel on port %d", TL_TCP_PORT);
                else srv_log("adb: no headset (%s)", out);
            }
            device = d;
            now = tl_now_ns();  // the above can take seconds, and the silence check below must not count them
        }

        // The client answers pings twice a second whatever it shows, so silence means the link back is stuck.
        // Seen on a long-running client: video still arrived, but nothing came back after HELLO. A fresh client fixes it.
        uint32_t rx = net_received();
        if (!net_connected() || rx != last_rx) { last_rx = rx; last_rx_time = now; }
        else if (now - last_rx_time > 3000000000ll && device == 1) {
            srv_log("headset connected but silent for 3 s: restarting the client");
            net_drop();
            step("stop client", "shell am force-stop " PACKAGE);
            step("reverse", reverse);
            step("start client", "shell am start -n " PACKAGE "/android.app.NativeActivity");
            last_rx_time = now + 10000000000ll;  // give the restart time before judging again
        }

        // Watchdog: while the app plays and the headset does not show frames, retry the wake sequence.
        if (playing && device == 1 && now >= next_wake && (attempts == 0 || !headset_showing())) {
            if (attempts < WAKE_ATTEMPTS) {
                srv_log("wake attempt %d of %d", attempts + 1, WAKE_ATTEMPTS);
                wake();
                attempts++;
                next_wake = now + WAKE_INTERVAL_NS;
                if (attempts == WAKE_ATTEMPTS) srv_log("headset not responding: giving up until the next Play");
            }
        }
        if (headset_showing()) attempts = attempts ? 1 : 0;  // a later sleep during the same Play gets fresh attempts

        for (int i = 0; i < 2 && !S.quit; i++) Sleep(50);
    }
    return 0;
}

void adb_start(void)
{
    char off[8];
    if (GetEnvironmentVariableA("TL_NO_ADB", off, sizeof(off)) && off[0] == '1') { srv_log("adb: off (TL_NO_ADB=1)"); return; }
    if (S.adb_path[0]) snprintf(g_adb, sizeof(g_adb), "%s", S.adb_path);
    else {
        DWORD n = GetEnvironmentVariableA("TL_ADB", g_adb, MAX_PATH);
        if (!n || n >= MAX_PATH)
            strcpy(g_adb, "C:\\Program Files\\Unity\\Hub\\Editor\\6000.6.12f1\\Editor\\Data\\PlaybackEngines\\AndroidPlayer\\SDK\\platform-tools\\adb.exe");
    }
    if (GetFileAttributesA(g_adb) == INVALID_FILE_ATTRIBUTES) { srv_log("adb not found at %s (set adb= in config.txt)", g_adb); return; }
    srv_log("adb: %s", g_adb);
    g_thread = CreateThread(NULL, 0, adb_thread, NULL, 0, NULL);
}

void adb_stop(void)
{
    if (g_thread) { WaitForSingleObject(g_thread, 10000); CloseHandle(g_thread); g_thread = NULL; }
    prox_restore();
}
