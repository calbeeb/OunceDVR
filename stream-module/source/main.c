// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "stream.h"

u32 __nx_applet_type = AppletType_None;
size_t __nx_heap_size = 0x1000000; // 16 MB (4 MB H.264 ring + ~2.5 MB BSD + audio)

void __appInit(void) {}
void __appExit(void) {}

static Mutex s_log_mutex;

void stream_write_log(const char* msg) {
    mutexLock(&s_log_mutex);
    FILE* f = fopen(STREAM_LOG_PATH, "a");
    if (f) {
        fprintf(f, "%s\n", msg);
        fclose(f);
    }
    mutexUnlock(&s_log_mutex);
}

static bool create_tuned_thread(Thread* t, ThreadFunc func, void* arg,
                                const int* prios, size_t n_prios, s32 core_id, const char* name) {
    for (size_t i = 0; i < n_prios; i++) {
        Result rc = threadCreate(t, func, arg, NULL, 0x10000, prios[i], core_id);
        if (R_FAILED(rc) && core_id != -2) {
            rc = threadCreate(t, func, arg, NULL, 0x10000, prios[i], -2);
        }
        if (R_SUCCEEDED(rc)) {
            char msg[96];
            snprintf(msg, sizeof(msg), "Created %s (prio=0x%x, core=%d)", name, prios[i], core_id);
            stream_write_log(msg);
            return true;
        }
    }
    return false;
}

int main(void) {
    mutexInit(&s_log_mutex);

    Handle ready = INVALID_HANDLE;
    Handle control_session = INVALID_HANDLE;
    Result rc = pluginRuntimeInitializeWithService(&ready, &control_session);
    if (R_FAILED(rc)) return rc;

    bool fs_inited = R_SUCCEEDED(fsInitialize());
    bool sd_mounted = fs_inited && R_SUCCEEDED(fsdevMountSdmc());

    // keep bsd:u session count and TransferMemory small (~616 KB, 2 sessions) so online
    // games (splatoon 3) don't exhaust bsdsockets Sf_Hipc sessions (2011-0102).
    static const SocketInitConfig sock_cfg = {
        .tcp_tx_buf_size     = 0x40000, // 256 KB TX buffer (holds ~85 ms @ 24 Mbps H.264)
        .tcp_rx_buf_size     = 0x8000,  // 32 KB RX buffer (16-byte SW2C control packets)
        .tcp_tx_buf_max_size = 0x40000,
        .tcp_rx_buf_max_size = 0x8000,
        .udp_tx_buf_size     = 0x2400,
        .udp_rx_buf_size     = 0x2400,
        .sb_efficiency       = 2,
        .num_bsd_sessions    = 2,       // 1 for video thread + 1 for audio thread
        .bsd_service_type    = BsdServiceType_User,
    };
    Result sock_rc = socketInitialize(&sock_cfg);
    if (R_FAILED(sock_rc)) {
        sock_rc = socketInitializeDefault();
    }
    bool sock_inited = R_SUCCEEDED(sock_rc);
    bool nifm_inited = R_SUCCEEDED(nifmInitialize(NifmServiceType_User));

    u64 core_mask = 0;
    svcGetInfo(&core_mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);

    if (sd_mounted) {
        stream_ensure_log_dir();
        FILE* f = fopen(STREAM_LOG_PATH, "w");
        if (f) {
            fprintf(f, "OunceDVR-module H.264 started (fs=%d, sd=%d, sock_rc=0x%x, nifm=%d, core_mask=0x%lx)\n",
                    fs_inited, sd_mounted, sock_rc, nifm_inited, (unsigned long)core_mask);
            fclose(f);
        }
    }

    StreamConfig cfg;
    stream_config_load(&cfg, sd_mounted);

    StreamContext ctx = {0};
    ctx.listen_fd = -1;
    ctx.audio_listen_fd = -1;
    ctx.video_port = cfg.video_port;
    ctx.audio_port = cfg.audio_port;
    mutexInit(&ctx.pkt_mutex);
    condvarInit(&ctx.pkt_cv);

    atomic_init(&ctx.target_width, STREAM_DEFAULT_WIDTH);
    atomic_init(&ctx.target_height, STREAM_DEFAULT_HEIGHT);
    atomic_init(&ctx.target_bitrate_bps, STREAM_DEFAULT_BITRATE);
    atomic_init(&ctx.config_gen, 1u);
    atomic_init(&ctx.viewer_gen, 0u);

    atomic_init(&ctx.stop_requested, false);
    atomic_init(&ctx.streaming_enabled, cfg.streaming_enabled);
    atomic_init(&ctx.client_connected, false);
    atomic_init(&ctx.net_listening, false);
    atomic_init(&ctx.audio_enabled, cfg.audio_enabled);
    atomic_init(&ctx.audio_listening, false);
    atomic_init(&ctx.audio_client_connected, false);
    atomic_init(&ctx.nifm_inited, nifm_inited);

    atomic_init(&ctx.hook_state, HOOK_STATE_IDLE);
    atomic_init(&ctx.last_hook_rc, 0);
    atomic_init(&ctx.active_width, STREAM_DEFAULT_WIDTH);
    atomic_init(&ctx.active_height, STREAM_DEFAULT_HEIGHT);
    atomic_init(&ctx.hook_last_seen_tick, 0);
    atomic_init(&ctx.hook_last_pkt_tick, 0);

    atomic_init(&ctx.audio_last_rc, 0);
    atomic_init(&ctx.enc_fps_x100, 0);
    atomic_init(&ctx.net_fps_x100, 0);
    atomic_init(&ctx.frames_captured, 0);
    atomic_init(&ctx.last_frame_size, 0);

    // allocate H.264 FIFO ring buffers with an 8-byte header prefix for single-pass TCP send()
    bool ring_ok = true;
    for (int i = 0; i < H264_RING_SLOTS; i++) {
        ctx.ring[i].raw = (u8*)malloc(8u + H264_MAX_PKT_SIZE);
        ctx.ring[i].payload = ctx.ring[i].raw ? (ctx.ring[i].raw + 8u) : NULL;
        if (!ctx.ring[i].payload) ring_ok = false;
    }

    Handle exit_write = INVALID_HANDLE;
    Handle exit_read = INVALID_HANDLE;
    StreamIpcServer ipc_srv = {0};

    if (!ring_ok) {
        rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    } else {
        rc = svcCreateEvent(&exit_write, &exit_read);
    }

    if (R_SUCCEEDED(rc)) {
        ctx.exit_write = exit_write;
        rc = stream_ipc_start(&ipc_srv, control_session, &ctx);
    }

    Thread net_thread = {0};
    Thread audio_thread = {0};
    bool net_ok = false;
    bool audio_ok = false;

    s32 net_core = -2;
    if (__builtin_popcountll(core_mask) >= 2) {
        net_core = 63 - __builtin_clzll(core_mask);
    }
    static const int net_prios[] = { 0x28, 0x2A, 0x2B, 0x2C };

    if (R_SUCCEEDED(rc) && sock_inited && create_tuned_thread(&net_thread, network_thread_func, &ctx,
            net_prios, sizeof(net_prios)/sizeof(net_prios[0]), net_core, "net_thread")) {
        net_ok = R_SUCCEEDED(threadStart(&net_thread));
    }

    if (R_SUCCEEDED(rc) && sock_inited && create_tuned_thread(&audio_thread, audio_thread_func, &ctx,
            net_prios, sizeof(net_prios)/sizeof(net_prios[0]), net_core, "audio_thread")) {
        audio_ok = R_SUCCEEDED(threadStart(&audio_thread));
    }

    if (R_SUCCEEDED(rc)) {
        rc = svcSignalEvent(ready);
    }

    if (R_SUCCEEDED(rc)) {
        rc = svcWaitSynchronizationSingle(exit_read, UINT64_MAX);
    }

    atomic_store(&ctx.stop_requested, true);
    mutexLock(&ctx.pkt_mutex);
    condvarWakeAll(&ctx.pkt_cv);
    mutexUnlock(&ctx.pkt_mutex);

    if (ctx.listen_fd >= 0) {
        close(ctx.listen_fd);
        ctx.listen_fd = -1;
    }
    if (ctx.audio_listen_fd >= 0) {
        close(ctx.audio_listen_fd);
        ctx.audio_listen_fd = -1;
    }

    if (net_ok)   { threadWaitForExit(&net_thread);   threadClose(&net_thread); }
    if (audio_ok) { threadWaitForExit(&audio_thread); threadClose(&audio_thread); }
    stream_ipc_stop(&ipc_srv);

    if (exit_read != INVALID_HANDLE) svcCloseHandle(exit_read);
    if (exit_write != INVALID_HANDLE) svcCloseHandle(exit_write);

    for (int i = 0; i < H264_RING_SLOTS; i++) {
        free(ctx.ring[i].raw);
    }

    if (nifm_inited) nifmExit();
    if (sock_inited) socketExit();
    if (sd_mounted) fsdevUnmountAll();
    if (fs_inited) fsExit();

    pluginRuntimeExit();
    return rc;
}
