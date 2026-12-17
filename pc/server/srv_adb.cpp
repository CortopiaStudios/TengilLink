// adb: keeps the `adb reverse` tunnel up, wakes the headset when Play is pressed, and retries
// (the watchdog) while the app plays and the headset shows nothing. DESIGN.md section 5.

#include "srv.h"
#include "srv_net.h"

static char g_adb[MAX_PATH];

// Starts `adb <args>` with the given inheritable handles; in may be NULL.
static bool adb_spawn(const char *args, HANDLE in, HANDLE out, PROCESS_INFORMATION *pi)
{
    STARTUPINFOEXA si = {};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in;
    si.StartupInfo.hStdOutput = out;
    si.StartupInfo.hStdError = out;
    // adb may start its daemon, which outlives this server and keeps every handle it inherits. Only these are
    // passed on: with the listening socket in the daemon, the next server could not open the port.
    HANDLE handles[2] = { out, in };
    alignas(16) char attributes[128];
    SIZE_T attributes_size = sizeof(attributes);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)attributes;
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attributes_size)) return false;
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "\"%s\" %s", g_adb, args);
    bool ok = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, (in ? 2 : 1) * sizeof(HANDLE), NULL, NULL) &&
              CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &si.StartupInfo, pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    return ok;
}

// Runs `adb <args>`; returns its exit code, or -1. Output (stdout and stderr) goes to out if given.
int adb_run(const char *args, char *out, int out_size, DWORD timeout_ms)
{
    if (out && out_size) out[0] = 0;
    if (!g_adb[0]) return -1;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 16)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    PROCESS_INFORMATION pi = {};
    bool ok = adb_spawn(args, NULL, wr, &pi);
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

#define HOLD_INTERVAL_NS 2000000000ll

static HANDLE g_hold;        // the running `adb shell` that keeps the headset settings below, or NULL
static HANDLE g_hold_stdin;  // closing this ends it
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
    if (headset_showing()) return;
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

// Headset-wide settings (boundary_off, prox_override) last only while Play runs. The headset puts them back
// itself: its shell waits in `cat` until the connection ends, however it ends (Stop, a crash here, the cable),
// so no path leaves them on. Without the trap the shell is killed with the connection and restores nothing.
static bool hold_alive(void)
{
    return g_hold && WaitForSingleObject(g_hold, 0) == WAIT_TIMEOUT;
}

static void hold_start(void)
{
    if (g_hold) {
        srv_log("headset settings: connection lost, the headset restores them");
        CloseHandle(g_hold_stdin);
        CloseHandle(g_hold);
        g_hold = g_hold_stdin = NULL;
    }
    if (!S.boundary_off && !S.prox_override) return;
    char args[768];
    snprintf(args, sizeof(args), "shell -T \"trap '' HUP TERM PIPE; %s%scat >/dev/null 2>&1; %s%s\"",
             S.boundary_off ? "setprop debug.oculus.guardian_pause 1; " : "",
             S.prox_override ? "am broadcast -a com.oculus.vrpowermanager.prox_close </dev/null >/dev/null 2>&1; " : "",
             S.boundary_off ? "setprop debug.oculus.guardian_pause 0; " : "",
             S.prox_override ? "am broadcast -a com.oculus.vrpowermanager.automation_disable </dev/null >/dev/null 2>&1" : "");

    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE in = NULL;
    if (!CreatePipe(&in, &g_hold_stdin, &sa, 0)) return;
    SetHandleInformation(g_hold_stdin, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    PROCESS_INFORMATION pi = {};
    bool ok = adb_spawn(args, in, nul, &pi);
    CloseHandle(in);
    CloseHandle(nul);
    if (!ok) { CloseHandle(g_hold_stdin); g_hold_stdin = NULL; return; }
    CloseHandle(pi.hThread);
    g_hold = pi.hProcess;
    srv_log("headset settings: boundary %s, proximity sensor %s until Stop", S.boundary_off ? "off" : "unchanged", S.prox_override ? "off" : "unchanged");
}

static void hold_stop(void)
{
    if (!g_hold) return;
    CloseHandle(g_hold_stdin);
    g_hold_stdin = NULL;
    bool done = WaitForSingleObject(g_hold, 3000) == WAIT_OBJECT_0;
    if (!done) TerminateProcess(g_hold, 1);  // drops the connection, which restores them too
    srv_log("headset settings: restored%s", done ? "" : " by dropping the connection");
    CloseHandle(g_hold);
    g_hold = NULL;
}

// adb's error, as something the user can act on.
static void adb_problem(const char *error)
{
    if (!net_listening()) return;  // that problem comes first, and is already shown
    char text[512];
    if (strstr(error, "unauthorized")) srv_problem("The headset has not allowed this PC yet. Put it on and accept \"Allow USB debugging\" (tick \"Always allow from this computer\"). No prompt: unplug the cable and plug it in again.");
    else if (strstr(error, "no devices")) srv_problem("No headset found over USB. Check that it is on, that developer mode is on (Meta Horizon phone app), and that the cable carries data, not only power.");
    else if (strstr(error, "offline")) srv_problem("The headset does not answer over USB. Unplug the cable and plug it in again, or restart the headset.");
    else if (strstr(error, "more than one")) srv_problem("More than one Android device is connected. Unplug the others and close Android emulators.");
    else {
        snprintf(text, sizeof(text), "adb cannot reach the headset: %s", error[0] ? error : "no answer");
        srv_problem(text);
    }
}

static DWORD WINAPI adb_thread(LPVOID)
{
    char out[4096];
    char reverse[64];
    snprintf(reverse, sizeof(reverse), "reverse tcp:%d tcp:%d", TL_TCP_PORT, TL_TCP_PORT);
    int device = -1;  // unknown
    char error[256] = "";  // adb's last answer while there is no headset
    LONG seen_instance = 0;  // the runtime usually starts this server, so its instance may predate this thread
    bool playing = false;
    int attempts = 0;
    int64_t next_wake = 0, next_reverse = 0, next_hold = 0, play_start = 0;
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
            next_hold = now;
            play_start = now;
            play_stats = S.stats_count;
            if (device == 1 && net_listening()) srv_problem("");  // from an earlier Play
            InterlockedExchange64(&S.first_stats_time, 0);
            srv_log("app started XR: waking the headset");
            config_load(false);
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
            hold_stop();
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
            out[strcspn(out, "\r\n")] = 0;
            out[sizeof(error) - 1] = 0;
            if (d && device != 1) {
                ensure_client();
                srv_log("adb: headset found, reverse tunnel on port %d", TL_TCP_PORT);
                if (net_listening()) srv_problem("");
            } else if (!d && (device != 0 || strcmp(out, error))) {
                srv_log("adb: no headset (%s)", out);
                strcpy(error, out);
            } else if (!d) adb_problem(error);  // twice in a row: a headset takes a moment to show up after adb starts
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

        // Before the wake: the boundary check that covers the app runs when the headset is put on.
        if (playing && device == 1 && now >= next_hold && !hold_alive()) {
            hold_start();
            next_hold = now + HOLD_INTERVAL_NS;
        }

        // Watchdog: while the app plays and the headset does not show frames, retry the wake sequence.
        if (playing && device == 1 && now >= next_wake && (attempts == 0 || !headset_showing())) {
            if (attempts < WAKE_ATTEMPTS) {
                srv_log("wake attempt %d of %d", attempts + 1, WAKE_ATTEMPTS);
                wake();
                attempts++;
                next_wake = now + WAKE_INTERVAL_NS;
                if (attempts == WAKE_ATTEMPTS) {
                    srv_log("headset not responding: giving up until the next Play");
                    if (net_listening()) srv_problem("The headset is connected over USB but does not show the game. Put it on and press Play again, or restart the headset.");
                }
            }
        }
        if (headset_showing()) {
            attempts = attempts ? 1 : 0;  // a later sleep during the same Play gets fresh attempts
            srv_problem("");
        }

        for (int i = 0; i < 2 && !S.quit; i++) Sleep(50);
    }
    return 0;
}

void adb_find(void)
{
    char off[8];
    if (GetEnvironmentVariableA("TL_NO_ADB", off, sizeof(off)) && off[0] == '1') { srv_log("adb: off (TL_NO_ADB=1)"); return; }
    if (S.adb_path[0]) snprintf(g_adb, sizeof(g_adb), "%s", S.adb_path);
    else {
        DWORD n = GetEnvironmentVariableA("TL_ADB", g_adb, MAX_PATH);
        if (!n || n >= MAX_PATH)
            strcpy(g_adb, "C:\\Program Files\\Unity\\Hub\\Editor\\6000.6.12f1\\Editor\\Data\\PlaybackEngines\\AndroidPlayer\\SDK\\platform-tools\\adb.exe");
    }
    if (GetFileAttributesA(g_adb) != INVALID_FILE_ATTRIBUTES) { srv_log("adb: %s", g_adb); return; }
    srv_log("adb not found at %s (set adb= in config.txt)", g_adb);
    srv_problem("adb was not found. Add the Android Build Support module to this Unity version, or set adb= in Tools > TengilLink > Edit Settings.");
    g_adb[0] = 0;
}

void adb_start(void)
{
    if (g_adb[0]) g_thread = CreateThread(NULL, 0, adb_thread, NULL, 0, NULL);
}

void adb_stop(void)
{
    if (g_thread) { WaitForSingleObject(g_thread, 10000); CloseHandle(g_thread); g_thread = NULL; }
    hold_stop();
}
