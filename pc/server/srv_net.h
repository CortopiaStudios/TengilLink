// Network side of the server, and the callbacks it makes into server.cpp.

#pragma once

bool net_start(void);
bool net_listening(void);
bool net_connected(void);
bool net_send(uint32_t type, const void *a, size_t a_size, const void *b, size_t b_size);
void net_ping(void);
bool net_clock_valid(void);
uint32_t net_received(void);
uint32_t net_app_version(void);  // version code the connected headset app reported, 0 if none
void net_drop(void);  // closes the client connection; the client reconnects  // messages received from the client since it connected
int64_t net_client_to_pc(int64_t client_time);
int64_t net_pc_to_client(int64_t pc_time);

// Implemented in server.cpp; called from the network thread.
void srv_on_hello(const tl_hmd *hmd);
void srv_on_tracking(const tl_tracking *t);
void srv_on_stats(const tl_msg_stats *s);
void srv_on_refresh(float hz);
void srv_on_recenter(uint32_t spaces);
void srv_on_disconnect(void);
void srv_request_idr(void);

// adb (srv_adb.cpp)
void adb_find(void);               // before adb_run
void adb_start(void);
void adb_stop(void);               // restores the headset settings
int adb_run(const char *args, char *out, int out_size, DWORD timeout_ms);
