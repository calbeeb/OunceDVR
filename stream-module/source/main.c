// SPDX-License-Identifier: MIT
// Switch 2 Home Screen Live 1080p60 Single-Core NEON MJPEG Streamer (0083 gsv3 + vi2 tra<=1)
// + Pipelined Capture + Async TCP/USB Sender (:9091) + Wi-Fi Control (:9090)
#include <arpa/inet.h>
#include <errno.h>
#include <malloc.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <switch.h>
#include <kaihen/plugin.h>

#include "poc_tipc.h"
#include "nv12_jpeg.h"
#include "s2_fast_copy.h"
#include "s2_audio.h"
#include "s2_usb.h"

u32 __nx_applet_type = AppletType_None;
// Peak 003a heap budget: 42 MiB relay TMEM (32M work + 10M pool, 2M aligned -> ~44 MiB w/ align slack)
// + ~13.3 MiB 0083/vi2/tiles + 3 MiB AsyncSender + ~1.8 MiB audio/USB/stacks/BSD = ~62.1 MiB peak.
// Keep 68 MiB (0x4400000) to preserve >= 4 MiB OOM safety margin.
size_t __nx_heap_size = 0x4400000;

void __appInit(void) {}
void __appExit(void) {}

#define S2_LOG_PATH     "sdmc:/OunceDVR/logs/plugin.log"
#define S2_NSO_PATH     "sdmc:/kaihen/plugins/OunceDVR.nso"
#define S2_HBL_PATH     "sdmc:/kaihen/bin/game/main"
#define S2_ATTACH_PATH  "sdmc:/kaihen/bin/attach/subsdk"
#define S2_INI_PATH      "sdmc:/kaihen/config/kaihen.ini"
#define S2_SETTINGS_PATH        "sdmc:/config/ouncedvr/config.ini"
#define S2_SETTINGS_PREV_PATH   "sdmc:/config/s2-streamer/config.ini"
#define S2_SETTINGS_LEGACY_PATH "sdmc:/kaihen/config/s2_streamer.ini"
#define S2_GAMELOG_PATH  "sdmc:/OunceDVR/logs/ounce-h264.log"
#define S2_CTRL_PORT    9090u
#define S2_STREAM_PORT  9091u
#define S2_CAP_W        1920u
#define S2_CAP_H        1080u
#define S2_FALLBACK_W   1280u
#define S2_FALLBACK_H   720u
#define S2_TILE_COLS    8u
#define S2_TILE_ROWS    6u
#define S2_NUM_TILES    (S2_TILE_COLS * S2_TILE_ROWS) // 48 tiles (240x176..192 at 1080p)
#define S2_TILE_BUF_SZ  (48u * 1024u)
#define S2_SEND_BUF_SZ  0x180000u
#define S2_MAGIC        0x54533253u // "S2ST"
#define S2_CODEC_MJPEG       1u
#define S2_CODEC_H264        2u
#define S2_CODEC_DELTA_MJPEG 3u
#define S2_CODEC_TILE_DELTA  4u

typedef struct __attribute__((packed)) {
    uint16_t x_px;
    uint16_t y_px;
    uint16_t w_px;
    uint16_t h_px;
    uint32_t body_len;
} S2DeltaTileHdr;
_Static_assert(sizeof(S2DeltaTileHdr) == 12, "S2DeltaTileHdr size");

#define S2_RELAY_CMD_POLL_VIEWER  1u
#define S2_RELAY_CMD_SUBMIT_H264  2u
#define S2_RELAY_CMD_CLAIM_VI2    3u
#define S2_RELAY_CMD_PULL_NV12    4u
#define S2_RELAY_CMD_ACQUIRE_TMEM 5u
#define S2_RELAY_CMD_WAIT_SLOT    6u
#define S2_RELAY_CMD_RELEASE_TMEM 7u
#define S2_RELAY_CMD_GET_CONFIG   8u
#define S2_RELAY_CMD_SET_SETTINGS 9u
#define S2_RELAY_CMD_GET_SETTINGS  10u
#define S2_RELAY_CMD_SET_USB_PAUSE 11u
#define S2_RELAY_MAX_SESSIONS      8u
#define S2_WAIT_SLOT_FLAG_LIVE_CFG 0x80000000u
#define S2_NV12_STRIDE_CFG_DIRTY   0x80000000u
#define S2_NV12_MAX_BYTES         0x32A000u // 1920x1080 NV12 (stride 2048): Y 0x21C000 + UV 0x10E000
#define S2_TMEM_WORK_BYTES        0x2000000u // 32 MiB, 2 MiB aligned (matches s2-hbl-h264 1080p60)
#define S2_TMEM_POOL_BYTES        0xA00000u  // 10 MiB, 2 MiB aligned (>= 3 * 0x32A000 = 0x97E000)
#define S2_TMEM_SLOT_STRIDE       0x32A000u
#define S2_TMEM_NUM_SLOTS         3u
_Static_assert((size_t)S2_TMEM_NUM_SLOTS * S2_TMEM_SLOT_STRIDE <= S2_TMEM_POOL_BYTES, "S2_TMEM_POOL_BYTES size");

typedef struct __attribute__((packed)) {
    uint32_t magic;        // S2_MAGIC ("S2ST")
    uint16_t codec;        // 1 = MJPEG (Home Menu), 2 = H.264 (In-Game)
    uint16_t flags;        // bit0 = keyframe/IDR/full_tile, bit1 = CSD (SPS/PPS), bit6 = home_720p, bit7 = usb_enabled, bits 8..15 = active H.264 bitrate (Mbps, 2..100)
    uint32_t payload_len;
    uint32_t width_height; // (width << 16) | height
} S2StreamPacketHeader;
_Static_assert(sizeof(S2StreamPacketHeader) == 16, "S2StreamPacketHeader size");

typedef struct {
    uint16_t flags;
    uint16_t width;
    uint16_t height;
    uint16_t reserved;
} S2RelayH264In;
_Static_assert(sizeof(S2RelayH264In) == 8, "S2RelayH264In size");

typedef struct {
    uint32_t seq;
    uint32_t bytes;
    uint16_t width;
    uint16_t height;
    uint32_t stride;
} S2RelayNv12Out;
_Static_assert(sizeof(S2RelayNv12Out) == 16, "S2RelayNv12Out size");

typedef struct {
    uint32_t work_size;
    uint32_t pool_size;
    uint32_t slot_stride;
    uint32_t num_slots;
} S2RelayTmemOut;
_Static_assert(sizeof(S2RelayTmemOut) == 16, "S2RelayTmemOut size");

typedef struct {
    uint32_t last_seq;
    uint32_t target_slot;
} S2RelayWaitSlotIn;
_Static_assert(sizeof(S2RelayWaitSlotIn) == 8, "S2RelayWaitSlotIn size");

typedef struct {
    uint32_t bitrate_bps;
    uint32_t cfg_gen;
} S2RelayConfigOut;
_Static_assert(sizeof(S2RelayConfigOut) == 8, "S2RelayConfigOut size");

typedef struct {
    uint32_t usb_enabled;  /* 0 = Wi-Fi Only (frees usb:ds for ounce-mtp), 1 = Wi-Fi + USB-C */
    uint32_t home_720p;    /* 0 = 1080p, 1 = 720p */
    uint32_t bitrate_mbps; /* 2..100 */
    uint32_t usb_state;    /* out-only: UsbState (5 = Configured) */
} S2RelaySettings;
_Static_assert(sizeof(S2RelaySettings) == 16, "S2RelaySettings size");

static Mutex g_log_mtx;
static Mutex g_settings_mtx;
static Mutex g_nifm_mtx;
static atomic_bool   g_running          = true;
static atomic_int    g_jpeg_quality     = 75;
static atomic_bool   g_auto_quality     = true;
static atomic_bool   g_mjpeg_720p       = false;
static atomic_bool   g_usb_enabled      = true;
static atomic_bool   g_usb_paused       = false;
static atomic_bool   g_tcp_viewer_active = false;
static atomic_bool   g_usb_dev_is_open  = false;
static int           g_usb_pause_owner_slot = -1;
static atomic_uint   g_usb_last_state   = 0u;
static atomic_uint   g_h264_saved_mbps  = 14u; /* user's preferred/USB bitrate saved in INI */
static atomic_ullong g_h264_cfg_packed  = (1ULL << 32) | 14000000ULL; /* (cfg_gen << 32) | active bitrate_bps */
static atomic_uint   g_wifi_stall_streak = 0u;
static atomic_uint   g_wifi_mild_streak  = 0u;
static atomic_ullong g_wifi_stepdown_ns  = 0ULL;
static atomic_bool   g_settings_dirty    = false;
static atomic_ullong g_settings_dirty_ns = 0ULL;
static atomic_bool   g_settings_loaded   = false;
static atomic_bool   g_scoop_audio_busy  = false;

static void s2_wake_nv12_waiters(void);
static void s2_wake_active_sender_for_shutdown(void);

static void s2_wifi_reset_stepdown(void) {
    atomic_store(&g_wifi_stall_streak, 0u);
    atomic_store(&g_wifi_mild_streak, 0u);
    atomic_store(&g_wifi_stepdown_ns, armTicksToNs(armGetSystemTick()));
}

static u32 s2_set_bitrate_mbps_ex(u32 mbps, bool update_saved) {
    if (mbps < 2u)   mbps = 2u;
    if (mbps > 100u) mbps = 100u;
    if (update_saved) {
        atomic_store(&g_h264_saved_mbps, mbps);
    }
    u32 new_bps = mbps * 1000000u;
    unsigned long long prev = atomic_load(&g_h264_cfg_packed);
    for (;;) {
        u32 cur_bps = (u32)(prev & 0xFFFFFFFFULL);
        u32 cur_gen = (u32)(prev >> 32);
        if (cur_bps == new_bps) return cur_gen;
        u32 next_gen = cur_gen + 1u;
        if (next_gen == 0u) next_gen = 1u;
        unsigned long long desired = ((unsigned long long)next_gen << 32) | (unsigned long long)new_bps;
        if (atomic_compare_exchange_weak(&g_h264_cfg_packed, &prev, desired)) {
            s2_wake_nv12_waiters();
            return next_gen;
        }
    }
}

static u32 s2_set_bitrate_mbps(u32 mbps) {
    return s2_set_bitrate_mbps_ex(mbps, true);
}

static u32 s2_set_bitrate_mbps_transient(u32 mbps) {
    return s2_set_bitrate_mbps_ex(mbps, false);
}

static u32 s2_get_active_bitrate_mbps(void) {
    u32 mbps = (u32)(atomic_load(&g_h264_cfg_packed) & 0xFFFFFFFFULL) / 1000000u;
    if (mbps < 2u)   mbps = 2u;
    if (mbps > 100u) mbps = 100u;
    return mbps;
}

static void s2_load_settings_ini(void) {
    mutexLock(&g_settings_mtx);
    if (!atomic_load(&g_settings_dirty)) {
        FILE* f = fopen(S2_SETTINGS_PATH, "r");
        if (!f) f = fopen(S2_SETTINGS_PREV_PATH, "r");
        if (!f) f = fopen(S2_SETTINGS_LEGACY_PATH, "r");
        if (f) {
            char line[128];
            while (fgets(line, sizeof(line), f)) {
                if (atomic_load(&g_settings_dirty)) break;
                int val = 0;
                if (sscanf(line, "usb=%d", &val) == 1) {
                    atomic_store(&g_usb_enabled, val != 0);
                } else if (sscanf(line, "home_720p=%d", &val) == 1) {
                    atomic_store(&g_mjpeg_720p, val != 0);
                } else if (sscanf(line, "bitrate=%d", &val) == 1 && val >= 2 && val <= 100) {
                    s2_set_bitrate_mbps((u32)val);
                }
            }
            fclose(f);
        }
    }
    atomic_store(&g_settings_loaded, true);
    mutexUnlock(&g_settings_mtx);
}

static void s2_save_settings_ini(void) {
    mutexLock(&g_settings_mtx);
    mkdir("sdmc:/config", 0777);
    mkdir("sdmc:/config/ouncedvr", 0777);
    const char* tmp_path = "sdmc:/config/ouncedvr/config.ini.tmp";
    FILE* f = fopen(tmp_path, "wb");
    if (f) {
        u32 mbps = atomic_load(&g_h264_saved_mbps);
        fprintf(f, "usb=%d\nhome_720p=%d\nbitrate=%u\n",
                atomic_load(&g_usb_enabled) ? 1 : 0,
                atomic_load(&g_mjpeg_720p) ? 1 : 0,
                mbps);
        fflush(f);
        fclose(f);
        remove(S2_SETTINGS_PATH);
        rename(tmp_path, S2_SETTINGS_PATH);
    }
    mutexUnlock(&g_settings_mtx);
}

static void s2_mark_settings_dirty(void) {
    atomic_store(&g_settings_dirty_ns, armTicksToNs(armGetSystemTick()));
    atomic_store(&g_settings_dirty, true);
}

static void s2_flush_settings_if_due(bool force) {
    if (!atomic_load(&g_settings_dirty)) return;
    if (!force) {
        u64 now_ns   = armTicksToNs(armGetSystemTick());
        u64 dirty_ns = atomic_load(&g_settings_dirty_ns);
        if (now_ns >= dirty_ns && (now_ns - dirty_ns) < 1000000000ULL) {
            return;
        }
    }
    if (atomic_exchange(&g_settings_dirty, false)) {
        s2_save_settings_ini();
    }
}

static Result s2_scoop_try_open(S2AudioSession* sess) {
    bool expected = false;
    if (!atomic_compare_exchange_strong(&g_scoop_audio_busy, &expected, true)) {
        return MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized);
    }
    Result rc = s2_audio_session_open(sess);
    if (R_FAILED(rc)) {
        atomic_store(&g_scoop_audio_busy, false);
    }
    return rc;
}

static void s2_scoop_close(S2AudioSession* sess) {
    s2_audio_session_close(sess);
    atomic_store(&g_scoop_audio_busy, false);
}
static Mutex       g_srv_fd_mtx;
static int         g_stream_srv_fd = -1;
static int         g_audio_srv_fd  = -1;
static int         g_ctrl_srv_fd   = -1;
static int         g_stream_cli_fd = -1;
static int         g_audio_cli_fd  = -1;
static int         g_ctrl_cli_fd   = -1;

static void s2_sleep_ms(u32 ms) {
    while (ms > 0u && atomic_load(&g_running)) {
        u32 step = (ms > 25u) ? 25u : ms;
        svcSleepThread((u64)step * 1000000ULL);
        ms -= step;
    }
}

static void s2_request_graceful_shutdown(void) {
    atomic_store(&g_running, false);
    mutexLock(&g_srv_fd_mtx);
    if (g_stream_srv_fd >= 0) shutdown(g_stream_srv_fd, SHUT_RDWR);
    if (g_audio_srv_fd >= 0)  shutdown(g_audio_srv_fd, SHUT_RDWR);
    if (g_ctrl_srv_fd >= 0)   shutdown(g_ctrl_srv_fd, SHUT_RDWR);
    if (g_stream_cli_fd >= 0) shutdown(g_stream_cli_fd, SHUT_RDWR);
    if (g_audio_cli_fd >= 0)  shutdown(g_audio_cli_fd, SHUT_RDWR);
    if (g_ctrl_cli_fd >= 0)   shutdown(g_ctrl_cli_fd, SHUT_RDWR);
    mutexUnlock(&g_srv_fd_mtx);
    s2_wake_nv12_waiters();
    s2_wake_active_sender_for_shutdown();
    s2_usb_stop_session();
    s2_usb_cancel_ep_out_safe();
}
static atomic_uint g_viewer_active = 0;
static atomic_ullong g_last_game_pkt_ns = 0;
static atomic_ullong g_last_hbl_pull_tick = 0;
static atomic_ullong g_tmem_lease_tick = 0;

/* Fast Home-Tile handoff timer (80 ms): decides whether Home MJPEG stays suppressed. */
static bool s2_is_hbl_pulling(u64 now_tick) {
    u64 last_tick = atomic_load(&g_last_hbl_pull_tick);
    return (last_tick != 0 && now_tick >= last_tick && armTicksToNs(now_tick - last_tick) < 80000000ULL);
}

/* Kirby X->Close / HOME suspend lease guard (750 ms): decoupled from Home-Tile handoff. */
static bool s2_is_tmem_lease_fresh(u64 now_tick) {
    u64 last_tick = atomic_load(&g_tmem_lease_tick);
    return (last_tick != 0 && now_tick >= last_tick && armTicksToNs(now_tick - last_tick) < 750000000ULL);
}

#define S2_VI2_SLOTS    3u

static Mutex       g_nv12_mtx;
static CondVar     g_nv12_cv;
static CondVar     g_nv12_read_done_cv;
static u8*         g_nv12_src_ptr = NULL;
static int         g_nv12_ready_slot = -1;
static int         g_nv12_reading_slot = -1;
static u32         g_nv12_bytes = 0;
static u16         g_nv12_width = 0;
static u16         g_nv12_height = 0;
static u32         g_nv12_stride = 0;
static atomic_uint g_nv12_seq = 0;
static atomic_bool g_nv12_ready = false;
static atomic_uint g_nv12_cap_w = S2_CAP_W;
static atomic_uint g_nv12_cap_h = S2_CAP_H;

static void s2_wake_nv12_waiters(void) {
    mutexLock(&g_nv12_mtx);
    condvarWakeAll(&g_nv12_cv);
    condvarWakeAll(&g_nv12_read_done_cv);
    mutexUnlock(&g_nv12_mtx);
}

static int         g_tmem_owner_slot = -1;
static u32         g_tmem_lease_gen  = 0u;
static u8*         g_tmem_work_buf = NULL;
static u8*         g_tmem_pool_buf = NULL;
static Handle      g_tmem_work_h = INVALID_HANDLE;
static Handle      g_tmem_pool_h = INVALID_HANDLE;

static void poc_log(const char* fmt, ...) {
    mutexLock(&g_log_mtx);
    FILE* f = fopen(S2_LOG_PATH, "a");
    if (f) {
        va_list ap;
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fputc('\n', f);
        fflush(f);
        fclose(f);
    }
    mutexUnlock(&g_log_mtx);
}

static Result tipc_send(Handle h) {
    return svcSendSyncRequest(h);
}

static void close_tipc_handle(Handle* h, const char* label) {
    if (*h != INVALID_HANDLE) {
        void* tls = armGetTls();
        poc_tls_put_u64(tls, 0x00, POC_TIPC_TYPE_CLOSE);
        Result s_rc = svcSendSyncRequest(*h);
        Result c_rc = svcCloseHandle(*h);
        poc_log("[TEARDOWN] close_tipc(%s): sync=0x%x close=0x%x", label, s_rc, c_rc);
        *h = INVALID_HANDLE;
    }
}

static void close_raw_handle(Handle* h, const char* label) {
    if (*h != INVALID_HANDLE) {
        Result c_rc = svcCloseHandle(*h);
        poc_log("[TEARDOWN] close_raw(%s): close=0x%x", label, c_rc);
        *h = INVALID_HANDLE;
    }
}

static void free_tmem_buffer_safe(u8** pbuf, const char* label) {
    if (!pbuf || !*pbuf) return;
    u8* ptr = *pbuf;
    *pbuf = NULL;

    bool rw_restored = false;
    u32 last_perm = 0;
    u32 last_attr = 0;
    int max_iters = atomic_load(&g_running) ? 100 : 50;
    for (int i = 0; i < max_iters; i++) {
        MemoryInfo mi = {0};
        u32 pi = 0;
        Result qrc = svcQueryMemory(&mi, &pi, (u64)(uintptr_t)ptr);
        last_perm = mi.perm;
        last_attr = mi.attr;
        if (R_SUCCEEDED(qrc) && mi.type == MemType_Heap &&
            (mi.perm & Perm_Rw) == Perm_Rw && (mi.attr & MemAttr_IsBorrowed) == 0) {
            rw_restored = true;
            break;
        }
        if (i + 1 < max_iters) {
            svcSleepThread(5000000ULL);
        }
    }

    if (rw_restored) {
        free(ptr);
        poc_log("[TEARDOWN] freed %s safely (Perm_Rw restored)", label);
    } else {
        poc_log("[TEARDOWN] WARNING: %s still perm=0x%x attr=0x%x (running=%d); skipping free()",
                label, last_perm, last_attr, atomic_load(&g_running) ? 1 : 0);
    }
}

static Result open_tipc_service(const char* name, Handle* out_h) {
    if (!out_h) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    *out_h = INVALID_HANDLE;
    Result rc = smGetServiceOriginal(out_h, smEncodeName(name));
    if (R_FAILED(rc) || *out_h == INVALID_HANDLE) {
        *out_h = INVALID_HANDLE;
        return R_FAILED(rc) ? rc : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    }
    return 0;
}

static bool s2_spawn_thread(Thread* t, ThreadFunc entry, void* arg, size_t stack_sz, int prio, int cpu) {
    if (R_FAILED(threadCreate(t, entry, arg, NULL, stack_sz, prio, cpu))) {
        return false;
    }
    if (R_FAILED(threadStart(t))) {
        threadClose(t);
        return false;
    }
    return true;
}

static bool s2_query_is_ethernet(void) {
    bool is_eth = false;
    mutexLock(&g_nifm_mtx);
    if (R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
        NifmInternetConnectionType conn_type = NifmInternetConnectionType_WiFi;
        u32 wifi_str = 0;
        NifmInternetConnectionStatus conn_st = NifmInternetConnectionStatus_ConnectingUnknown1;
        if (R_SUCCEEDED(nifmGetInternetConnectionStatus(&conn_type, &wifi_str, &conn_st)) &&
            conn_type == NifmInternetConnectionType_Ethernet) {
            is_eth = true;
        }
        nifmExit();
    }
    mutexUnlock(&g_nifm_mtx);
    return is_eth;
}

/* Cached 4-second nifm IP poll shared across :9090/:9091/:9092 so idle accept()
 * loops auto-rebind cleanly after sleep/wake, offline->online, or Ethernet<->Wi-Fi.
 * Preserves s_last_ip on transient nifmInitialize() failure and requires >=2 consecutive
 * 0u refreshes before dropping a previously known nonzero IP. */
static u32 s2_query_current_ip_cached(void) {
    static u64 s_last_ns = 0ULL;
    static u64 s_init_fail_ns = 0ULL;
    static u32 s_last_ip = 0u;
    static u32 s_zero_streak = 0u;
    u64 now_ns = armTicksToNs(armGetSystemTick());

    mutexLock(&g_nifm_mtx);
    const u64 ttl_ns = (s_zero_streak == 1u) ? 1500000000ULL : 4000000000ULL;
    if (s_last_ns != 0ULL && now_ns >= s_last_ns && (now_ns - s_last_ns) < ttl_ns) {
        u32 cached = s_last_ip;
        mutexUnlock(&g_nifm_mtx);
        return cached;
    }
    if (s_init_fail_ns != 0ULL && now_ns >= s_init_fail_ns && (now_ns - s_init_fail_ns) < 500000000ULL) {
        u32 cached = s_last_ip;
        mutexUnlock(&g_nifm_mtx);
        return cached;
    }
    if (R_FAILED(nifmInitialize(NifmServiceType_User))) {
        s_init_fail_ns = now_ns;
        u32 cached = s_last_ip;
        mutexUnlock(&g_nifm_mtx);
        return cached;
    }
    s_init_fail_ns = 0ULL;
    u32 ip = 0u;
    if (R_FAILED(nifmGetCurrentIpAddress(&ip))) {
        ip = 0u;
    }
    nifmExit();

    s_last_ns = now_ns;
    if (ip != 0u) {
        s_zero_streak = 0u;
        s_last_ip = ip;
    } else if (s_last_ip != 0u) {
        s_zero_streak++;
        if (s_zero_streak >= 2u) {
            s_last_ip = 0u;
        }
    }
    u32 res = s_last_ip;
    mutexUnlock(&g_nifm_mtx);
    return res;
}

static int s2_accept_with_ip_watch(int srv, u32 bound_ip, bool* out_rebind, u32* out_new_ip) {
    if (out_rebind) *out_rebind = false;
    if (out_new_ip) *out_new_ip = bound_ip;
    while (atomic_load(&g_running)) {
        struct pollfd pfd;
        pfd.fd      = srv;
        pfd.events  = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 500);
        if (!atomic_load(&g_running)) return -1;
        if (pr == 0) {
            s2_flush_settings_if_due(false);
            u32 cur_ip = s2_query_current_ip_cached();
            if (cur_ip != bound_ip) {
                if (out_rebind) *out_rebind = true;
                if (out_new_ip) *out_new_ip = cur_ip;
                return -1;
            }
            continue;
        }
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            if (out_rebind) *out_rebind = true;
            return -1;
        }
        return accept(srv, NULL, NULL);
    }
    return -1;
}

static bool tcp_peer_closed(int fd, int* out_errno) {
    if (out_errno) *out_errno = 0;
    if (fd < 0) return true;
    errno = 0;
    u8 b = 0;
    ssize_t r = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    if (r == 0) return true;
    if (r < 0) {
        int e = errno;
        if (e != EAGAIN && e != EWOULDBLOCK && e != EINTR) {
            if (out_errno) *out_errno = e;
            return true;
        }
    }
    return false;
}

static bool s2_tcp_session_lost(int fd, u32 bound_ip, int* out_errno, bool* out_ip_changed) {
    if (out_ip_changed) *out_ip_changed = false;
    if (tcp_peer_closed(fd, out_errno)) return true;
    if (bound_ip != 0u && s2_query_current_ip_cached() != bound_ip) {
        if (out_ip_changed) *out_ip_changed = true;
        return true;
    }
    return false;
}

static bool tcp_send_all(int fd, const void* buf, size_t len) {
    const u8* p = (const u8*)buf;
    while (len > 0) {
        if (!atomic_load(&g_running)) return false;
        ssize_t n = send(fd, p, len, 0);
        if (n <= 0) return false;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

static bool tcp_recv_file_atomic(int fd, const char* dst_path, size_t expected_size, bool require_nso0) {
    if (expected_size == 0 || expected_size > (8u * 1024u * 1024u) ||
        (require_nso0 && expected_size < 4u)) {
        const char* err = "ERR BAD_SIZE\n";
        tcp_send_all(fd, err, strlen(err));
        return false;
    }
    char tmp_path[256];
    char bak_path[256];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dst_path);
    snprintf(bak_path, sizeof(bak_path), "%s.bak", dst_path);
    FILE* f = fopen(tmp_path, "wb");
    if (!f) {
        const char* err = "ERR OPEN_TMP\n";
        tcp_send_all(fd, err, strlen(err));
        return false;
    }
    u8 chunk[4096];
    u8 head4[4] = {0};
    size_t got = 0;
    while (got < expected_size && atomic_load(&g_running)) {
        size_t want = expected_size - got;
        if (want > sizeof(chunk)) want = sizeof(chunk);
        ssize_t n = recv(fd, chunk, want, 0);
        if (n <= 0) {
            fclose(f);
            remove(tmp_path);
            if (atomic_load(&g_running)) {
                const char* err = "ERR SHORT_RECV\n";
                tcp_send_all(fd, err, strlen(err));
            }
            return false;
        }
        if (got < 4u) {
            size_t take = 4u - got;
            if ((size_t)n < take) take = (size_t)n;
            memcpy(head4 + got, chunk, take);
        }
        if (fwrite(chunk, 1, (size_t)n, f) != (size_t)n) {
            fclose(f);
            remove(tmp_path);
            const char* err = "ERR WRITE\n";
            tcp_send_all(fd, err, strlen(err));
            return false;
        }
        got += (size_t)n;
    }
    if (got < expected_size) {
        fclose(f);
        remove(tmp_path);
        return false;
    }
    fflush(f);
    fclose(f);
    if (require_nso0 && memcmp(head4, "NSO0", 4) != 0) {
        remove(tmp_path);
        const char* err = "ERR BAD_MAGIC\n";
        tcp_send_all(fd, err, strlen(err));
        return false;
    }
    struct stat st;
    bool had_dst = (stat(dst_path, &st) == 0);
    if (had_dst) {
        remove(bak_path);
        if (rename(dst_path, bak_path) != 0) {
            remove(tmp_path);
            const char* err = "ERR BACKUP\n";
            tcp_send_all(fd, err, strlen(err));
            return false;
        }
    }
    if (rename(tmp_path, dst_path) != 0) {
        if (had_dst) {
            rename(bak_path, dst_path);
        }
        remove(tmp_path);
        const char* err = "ERR RENAME\n";
        tcp_send_all(fd, err, strlen(err));
        return false;
    }
    if (had_dst) {
        remove(bak_path);
    }
    char ok[64];
    snprintf(ok, sizeof(ok), "OK %zu\n", got);
    tcp_send_all(fd, ok, strlen(ok));
    poc_log("[CTRL] uploaded %zu bytes -> %s", got, dst_path);
    return true;
}

static bool is_hex16(const char* s) {
    if (!s || strlen(s) != 16) return false;
    for (int i = 0; i < 16; i++) {
        char c = s[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

// Helper: create, SO_REUSEADDR, bind, and listen on a TCP port (returns -1 on failure)
static int open_listen_socket(u16 port, int backlog) {
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return -1;
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons(port);

    if (bind(srv, (struct sockaddr*)&addr, sizeof(addr)) < 0 || listen(srv, backlog) < 0) {
        close(srv);
        return -1;
    }
    return srv;
}

// Control & Hot-Update server on TCP :9090 (auto-rebinds after Switch 2 sleep/wake)
static void ctrl_thread_main(void* arg) {
    (void)arg;
    while (atomic_load(&g_running)) {
        u32 bound_ip = s2_query_current_ip_cached();
        int srv = open_listen_socket(S2_CTRL_PORT, 4);
        if (srv < 0) {
            s2_sleep_ms(1000u);
            continue;
        }
        mutexLock(&g_srv_fd_mtx);
        g_ctrl_srv_fd = srv;
        mutexUnlock(&g_srv_fd_mtx);
        poc_log("[CTRL] listening on :%u (PING/GETLOG/PUTNSO/PUTSUBSDK/QUALITY/QUIT)", S2_CTRL_PORT);

        int err_streak = 0;
        while (atomic_load(&g_running)) {
            bool rebind = false;
            u32 new_ip = bound_ip;
            int cli = s2_accept_with_ip_watch(srv, bound_ip, &rebind, &new_ip);
            if (cli < 0) {
                if (!atomic_load(&g_running)) break;
                if (rebind) {
                    poc_log("[CTRL] network changed (%u.%u.%u.%u); rebinding :%u",
                            (new_ip >> 0) & 0xff, (new_ip >> 8) & 0xff,
                            (new_ip >> 16) & 0xff, (new_ip >> 24) & 0xff, S2_CTRL_PORT);
                    break;
                }
                err_streak++;
                if (err_streak >= 5) {
                    poc_log("[CTRL] accept() failed %d times (errno=%d); rebinding :%u", err_streak, errno, S2_CTRL_PORT);
                    break;
                }
                s2_sleep_ms(100u);
                continue;
            }
            err_streak = 0;

            mutexLock(&g_srv_fd_mtx);
            if (!atomic_load(&g_running)) {
                close(cli);
                mutexUnlock(&g_srv_fd_mtx);
                break;
            }
            g_ctrl_cli_fd = cli;
            mutexUnlock(&g_srv_fd_mtx);

            struct timeval cto = { .tv_sec = 5, .tv_usec = 0 };
            setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &cto, sizeof(cto));
            setsockopt(cli, SOL_SOCKET, SO_SNDTIMEO, &cto, sizeof(cto));

            /* Enforce a single 5-second total deadline for reading the command line and
             * reject >= 159 B lines without executing a truncated prefix. */
            char line[160];
            size_t pos = 0;
            bool line_too_long = false;
            bool line_timed_out = false;
            const u64 line_start_ns = armTicksToNs(armGetSystemTick());
            const u64 line_deadline_ns = 5000000000ULL;
            while (atomic_load(&g_running)) {
                u64 now_ns = armTicksToNs(armGetSystemTick());
                u64 elapsed_ns = (now_ns >= line_start_ns) ? (now_ns - line_start_ns) : line_deadline_ns;
                if (elapsed_ns >= line_deadline_ns) {
                    line_timed_out = true;
                    break;
                }
                int rem_ms = (int)((line_deadline_ns - elapsed_ns + 999999ULL) / 1000000ULL);
                if (rem_ms > 500) rem_ms = 500;
                struct pollfd pfd = { .fd = cli, .events = POLLIN, .revents = 0 };
                int pr = poll(&pfd, 1, rem_ms);
                if (pr == 0) continue;
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                char ch = 0;
                ssize_t r = recv(cli, &ch, 1, 0);
                if (r <= 0) break;
                if (ch == '\r') continue;
                if (ch == '\n') break;
                if (pos + 1 >= sizeof(line)) {
                    line_too_long = true;
                    break;
                }
                line[pos++] = ch;
            }
            line[pos] = '\0';

            if (line_too_long) {
                tcp_send_all(cli, "ERR LINE_TOO_LONG\n", 18);
            } else if (line_timed_out) {
                if (pos > 0) tcp_send_all(cli, "ERR TIMEOUT\n", 12);
            } else if (strcmp(line, "PING") == 0) {
                tcp_send_all(cli, "PONG\n", 5);
            } else if (strcmp(line, "GETLOG") == 0) {
                char* log_copy = NULL;
                size_t log_len = 0;
                mutexLock(&g_log_mtx);
                FILE* lf = fopen(S2_LOG_PATH, "rb");
                if (lf) {
                    fseek(lf, 0, SEEK_END);
                    long fsz = ftell(lf);
                    if (fsz > 0) {
                        size_t cap = (fsz > 65536L) ? 65536u : (size_t)fsz;
                        fseek(lf, (long)(fsz - (long)cap), SEEK_SET);
                        log_copy = (char*)malloc(cap);
                        if (log_copy) log_len = fread(log_copy, 1, cap, lf);
                    }
                    fclose(lf);
                }
                mutexUnlock(&g_log_mtx);
                if (log_copy && log_len > 0) {
                    tcp_send_all(cli, log_copy, log_len);
                }
                free(log_copy);
            } else if (strcmp(line, "GETGAMELOG") == 0 || strcmp(line, "GETINI") == 0 || strcmp(line, "GETHBLLOG") == 0) {
                const char* p = (strcmp(line, "GETGAMELOG") == 0) ? S2_GAMELOG_PATH :
                                (strcmp(line, "GETHBLLOG") == 0) ? "sdmc:/OunceDVR/logs/hb-h264.log" : S2_INI_PATH;
                FILE* gf = fopen(p, "rb");
                if (gf) {
                    char fbuf[4096];
                    size_t n = 0;
                    while ((n = fread(fbuf, 1, sizeof(fbuf), gf)) > 0) {
                        if (!tcp_send_all(cli, fbuf, n)) break;
                    }
                    fclose(gf);
                } else {
                    tcp_send_all(cli, "NOT_FOUND\n", 10);
                }
            } else if (strncmp(line, "RES ", 4) == 0) {
                int r = atoi(line + 4);
                bool want_720 = (r <= 720);
                mutexLock(&g_settings_mtx);
                atomic_store(&g_mjpeg_720p, want_720);
                s2_mark_settings_dirty();
                mutexUnlock(&g_settings_mtx);
                const char* resp = want_720 ? "OK RES=720\n" : "OK RES=1080\n";
                tcp_send_all(cli, resp, strlen(resp));
                poc_log("[CTRL] set Home tiles res=%s", want_720 ? "720p" : "1080p");
            } else if (strncmp(line, "BITRATE ", 8) == 0) {
                int mbps = atoi(line + 8);
                if (mbps < 2)   mbps = 2;
                if (mbps > 100) mbps = 100;
                mutexLock(&g_settings_mtx);
                s2_wifi_reset_stepdown();
                s2_set_bitrate_mbps((u32)mbps);
                s2_mark_settings_dirty();
                mutexUnlock(&g_settings_mtx);
                char resp[32];
                snprintf(resp, sizeof(resp), "OK BITRATE=%d\n", mbps);
                tcp_send_all(cli, resp, strlen(resp));
                poc_log("[CTRL] set H264 bitrate=%d Mbps", mbps);
            } else if (strncmp(line, "USB ", 4) == 0) {
                bool want_usb = (atoi(line + 4) != 0);
                mutexLock(&g_settings_mtx);
                atomic_store(&g_usb_enabled, want_usb);
                s2_mark_settings_dirty();
                mutexUnlock(&g_settings_mtx);
                const char* resp = want_usb ? "OK USB=1\n" : "OK USB=0\n";
                tcp_send_all(cli, resp, strlen(resp));
                poc_log("[CTRL] set USB=%d", want_usb ? 1 : 0);
            } else if (strncmp(line, "PUTATTACH ", 10) == 0) {
                unsigned long sz = strtoul(line + 10, NULL, 10);
                mkdir("sdmc:/kaihen/bin", 0777);
                mkdir("sdmc:/kaihen/bin/attach", 0777);
                tcp_recv_file_atomic(cli, S2_ATTACH_PATH, (size_t)sz, true);
            } else if (strcmp(line, "ENABLEATTACH") == 0) {
                tcp_send_all(cli, "ERR DISABLED\n", 13);
            } else if (strncmp(line, "QUALITY ", 8) == 0) {
                int q = atoi(line + 8);
                if (q == 0) {
                    atomic_store(&g_auto_quality, true);
                    tcp_send_all(cli, "OK Q=AUTO\n", 10);
                    poc_log("[CTRL] enabled auto JPEG quality");
                } else {
                    if (q < 10) q = 10;
                    if (q > 95) q = 95;
                    atomic_store(&g_auto_quality, false);
                    atomic_store(&g_jpeg_quality, q);
                    char resp[32];
                    snprintf(resp, sizeof(resp), "OK Q=%d\n", q);
                    tcp_send_all(cli, resp, strlen(resp));
                    poc_log("[CTRL] set fixed JPEG quality=%d", q);
                }
            } else if (strncmp(line, "PUTNSO ", 7) == 0) {
                unsigned long sz = strtoul(line + 7, NULL, 10);
                mkdir("sdmc:/kaihen/plugins", 0777);
                tcp_recv_file_atomic(cli, S2_NSO_PATH, (size_t)sz, true);
            } else if (strncmp(line, "PUTHBL ", 7) == 0) {
                unsigned long sz = strtoul(line + 7, NULL, 10);
                mkdir("sdmc:/kaihen/bin", 0777);
                mkdir("sdmc:/kaihen/bin/game", 0777);
                tcp_recv_file_atomic(cli, S2_HBL_PATH, (size_t)sz, true);
            } else if (strncmp(line, "PUTSUBSDK ", 10) == 0) {
                char tid[32] = {0};
                unsigned long sz = 0;
                if (sscanf(line + 10, "%31s %lu", tid, &sz) == 2 && is_hex16(tid)) {
                    char dir1[128], dir2[160], dst[192];
                    mkdir("sdmc:/kaihen/contents", 0777);
                    snprintf(dir1, sizeof(dir1), "sdmc:/kaihen/contents/%s", tid);
                    mkdir(dir1, 0777);
                    snprintf(dir2, sizeof(dir2), "sdmc:/kaihen/contents/%s/exefs", tid);
                    mkdir(dir2, 0777);
                    snprintf(dst, sizeof(dst), "sdmc:/kaihen/contents/%s/exefs/subsdk9", tid);
                    tcp_recv_file_atomic(cli, dst, (size_t)sz, true);
                } else {
                    tcp_send_all(cli, "ERR BAD_ARGS\n", 13);
                }
            } else if (strcmp(line, "PROBE0081") == 0) {
                tcp_send_all(cli, "ERR DISABLED\n", 13);
            } else if (strcmp(line, "QUIT") == 0) {
                tcp_send_all(cli, "BYE\n", 4);
                s2_request_graceful_shutdown();
            } else if (pos > 0) {
                tcp_send_all(cli, "ERR UNKNOWN\n", 12);
            }

            mutexLock(&g_srv_fd_mtx);
            g_ctrl_cli_fd = -1;
            close(cli);
            mutexUnlock(&g_srv_fd_mtx);
        }

        mutexLock(&g_srv_fd_mtx);
        g_ctrl_srv_fd = -1;
        close(srv);
        mutexUnlock(&g_srv_fd_mtx);
        s2_sleep_ms(1000u);
    }
}

// --- 8x6 (48-Tile) Shared-Header 2D Dirty-Tile Single-Core NEON JPEG Pool (003a core 63) ---
typedef struct {
    const Nv12JpegCtx* jctx;
    u8*            y_plane;
    u8*            uv_plane;
    u32            stride;
    u32            width;
    u32            height;
    bool           force_full;

    u32            row_mcu_start[S2_TILE_ROWS];
    u32            row_mcu_end[S2_TILE_ROWS];
    u16            row_y[S2_TILE_ROWS];
    u16            row_h[S2_TILE_ROWS];
    u16            tile_w;

    bool           downscale_720;
    u16            out_row_y[S2_TILE_ROWS];
    u16            out_row_h[S2_TILE_ROWS];
    u16            out_tile_w;

    u64            prev_hash[S2_NUM_TILES];
    u8*            tile_buf[S2_NUM_TILES];
    size_t         tile_len[S2_NUM_TILES];
} BandPool;

/* Static 720p tile scratch buffers (160x128 NV12 = 30 KiB total, 0 heap) */
static u8 g_ds_y[160u * 128u] __attribute__((aligned(64)));
static u8 g_ds_uv[160u * 64u] __attribute__((aligned(64)));

static void configure_tile_grid(BandPool* pool, u32 cap_w, u32 cap_h, bool want_720,
                                u32* out_w, u32* out_h) {
    if (want_720 && cap_w == 1920u && cap_h == 1080u) {
        static const u16 kSrcH[S2_TILE_ROWS] = { 168u, 192u, 168u, 192u, 168u, 192u };
        static const u16 kDstH[S2_TILE_ROWS] = { 112u, 128u, 112u, 128u, 112u, 128u };
        pool->downscale_720 = true;
        pool->tile_w        = 240u;
        pool->out_tile_w    = 160u;
        u16 sy = 0u, dy = 0u;
        for (u32 tr = 0; tr < S2_TILE_ROWS; tr++) {
            pool->row_y[tr]         = sy;
            pool->row_h[tr]         = kSrcH[tr];
            pool->out_row_y[tr]     = dy;
            pool->out_row_h[tr]     = kDstH[tr];
            pool->row_mcu_start[tr] = 0u;
            pool->row_mcu_end[tr]   = (u32)(kDstH[tr] / 16u);
            sy = (u16)(sy + kSrcH[tr]);
            dy = (u16)(dy + kDstH[tr]);
        }
        *out_w = 1280u;
        *out_h = 720u;
    } else {
        u32 mcu_rows = (cap_h + 15u) / 16u;
        pool->downscale_720 = false;
        pool->tile_w        = (u16)(cap_w / S2_TILE_COLS);
        pool->out_tile_w    = pool->tile_w;
        for (u32 tr = 0; tr < S2_TILE_ROWS; tr++) {
            u32 rs = (tr * mcu_rows) / S2_TILE_ROWS;
            u32 re = ((tr + 1u) * mcu_rows) / S2_TILE_ROWS;
            u32 y0 = rs * 16u;
            u32 y1 = re * 16u;
            if (y1 > cap_h) y1 = cap_h;
            u16 h = (y1 > y0) ? (u16)(y1 - y0) : 0u;
            pool->row_mcu_start[tr] = rs;
            pool->row_mcu_end[tr]   = re;
            pool->row_y[tr]         = (u16)y0;
            pool->row_h[tr]         = h;
            pool->out_row_y[tr]     = (u16)y0;
            pool->out_row_h[tr]     = h;
        }
        *out_w = cap_w;
        *out_h = cap_h;
    }
    for (u32 t = 0; t < S2_NUM_TILES; t++) {
        pool->prev_hash[t] = 0ULL;
        pool->tile_len[t]  = 0u;
    }
}

static void flush_and_encode_tiles(BandPool* p) {
    /* Single-core 003a pass across all 6 tile rows (48 tiles) */
    u32 tw = p->tile_w;

    for (u32 tr = 0u; tr < S2_TILE_ROWS; tr++) {
        u32 y0   = p->row_y[tr];
        u32 h_px = p->row_h[tr];
        u32 mcus = p->row_mcu_end[tr] - p->row_mcu_start[tr];
        if (h_px == 0u || mcus == 0u) {
            for (u32 tc = 0; tc < S2_TILE_COLS; tc++) {
                p->tile_len[tr * S2_TILE_COLS + tc] = 0u;
            }
            continue;
        }
        /* Flush the full horizontal tile row once (contiguous, cache-friendly) */
        u8* y_row  = p->y_plane  + (size_t)y0 * p->stride;
        u8* uv_row = p->uv_plane + (size_t)(y0 >> 1) * p->stride;
        armDCacheFlush(y_row,  (size_t)h_px * p->stride);
        armDCacheFlush(uv_row, (size_t)((h_px + 1u) >> 1) * p->stride);

        for (u32 tc = 0; tc < S2_TILE_COLS; tc++) {
            u32 t  = tr * S2_TILE_COLS + tc;
            u32 x0 = tc * tw;
            u8* y_src  = y_row  + x0;
            u8* uv_src = uv_row + x0;

            u64 h = s2_tile_crc32_hash(p->y_plane, p->uv_plane, p->stride, x0, y0, tw, h_px);
            if (!p->force_full && h == p->prev_hash[t]) {
                p->tile_len[t] = 0u;
                continue;
            }

            /* Encode entropy-coded scan body + EOI only (shared JPEG header sent once per packet!) */
            if (p->downscale_720) {
                s2_downsample_nv12_tile_3to2_neon(y_src, uv_src, p->stride, h_px, g_ds_y, g_ds_uv);
                p->tile_len[t] = nv12_jpeg_encode_band(
                    p->jctx,
                    g_ds_y, 160u,
                    g_ds_uv, 160u,
                    p->out_tile_w, p->out_row_h[tr],
                    0u, mcus,
                    -1,
                    p->tile_buf[t], S2_TILE_BUF_SZ);
            } else {
                p->tile_len[t] = nv12_jpeg_encode_band(
                    p->jctx,
                    y_src, p->stride,
                    uv_src, p->stride,
                    tw, h_px,
                    0u, mcus,
                    -1,
                    p->tile_buf[t], S2_TILE_BUF_SZ);
            }
            p->prev_hash[t] = (p->tile_len[t] > 0u) ? h : 0ULL;
        }
    }
}

// --- Async TCP Sender Thread (2-slot ring buffer; MJPEG drops stale, H.264 waits for space) ---
typedef struct {
    Mutex   mtx;
    CondVar cv;
    CondVar cv_space;
    int     fd;
    u32     bound_ip;
    bool    is_usb;
    bool    is_ethernet;
    u32     usb_gen;
    u8*     buf[2];
    size_t  len[2];
    int     ready_slot;   // -1 = none, 0 or 1 = latest ready to send
    int     sending_slot; // -1 = idle, 0 or 1 = currently in send()
    bool    ready_is_h264;
    bool    stop;
    bool    error;
} AsyncSender;

static Mutex        g_active_sender_mtx;
static Mutex        g_stream_session_mtx;
static AsyncSender* g_active_sender = NULL;

static void s2_wake_active_sender_for_shutdown(void) {
    mutexLock(&g_active_sender_mtx);
    AsyncSender* s = g_active_sender;
    if (s) {
        mutexLock(&s->mtx);
        s->stop = true;
        condvarWakeAll(&s->cv);
        condvarWakeAll(&s->cv_space);
        mutexUnlock(&s->mtx);
    }
    mutexUnlock(&g_active_sender_mtx);
}

static void async_sender_main(void* varg) {
    AsyncSender* s = (AsyncSender*)varg;
    while (true) {
        mutexLock(&s->mtx);
        while (!s->stop && s->ready_slot < 0) {
            condvarWait(&s->cv, &s->mtx);
        }
        if (s->stop) {
            condvarWakeAll(&s->cv_space);
            mutexUnlock(&s->mtx);
            break;
        }
        int slot = s->ready_slot;
        s->ready_slot = -1;
        s->sending_slot = slot;
        size_t len = s->len[slot];
        condvarWakeAll(&s->cv_space);
        mutexUnlock(&s->mtx);

        bool ok = s->is_usb
                ? s2_usb_send_packet(s->buf[slot], (u32)len, s->usb_gen)
                : tcp_send_all(s->fd, s->buf[slot], len);
        int saved_err = errno;

        mutexLock(&s->mtx);
        s->sending_slot = -1;
        if (!ok) {
            if (s->is_usb) {
                poc_log("[USB] send_thr failed len=%zu gen=%u", len, s->usb_gen);
                s2_usb_stop_session_if_gen(s->usb_gen);
            } else {
                poc_log("[STREAM] send_thr failed len=%zu errno=%d bsd_rc=0x%x", len, saved_err, socketGetLastResult());
            }
            s->error = true;
            s->stop = true;
        }
        condvarWakeAll(&s->cv_space);
        mutexUnlock(&s->mtx);
        if (!ok) break;
    }
}

static void s2_wifi_note_wait(u64 wait_ns, u64 now_ns, bool hard_timeout) {
    bool trigger = false;
    if (hard_timeout || wait_ns >= 150000000ULL) {
        u32 streak = hard_timeout ? 3u : (atomic_load(&g_wifi_stall_streak) + 1u);
        atomic_store(&g_wifi_stall_streak, streak);
        u32 mild = atomic_load(&g_wifi_mild_streak) + 1u;
        atomic_store(&g_wifi_mild_streak, mild);
        if (streak >= 3u || mild >= 12u) {
            trigger = true;
        }
    } else if (wait_ns >= 30000000ULL) {
        atomic_store(&g_wifi_stall_streak, 0u);
        u32 mild = atomic_load(&g_wifi_mild_streak) + 1u;
        atomic_store(&g_wifi_mild_streak, mild);
        if (mild >= 12u) {
            trigger = true;
        }
    } else {
        atomic_store(&g_wifi_stall_streak, 0u);
        if (wait_ns < 20000000ULL) {
            atomic_store(&g_wifi_mild_streak, 0u);
        }
    }
    if (trigger) {
        u64 last_step = atomic_load(&g_wifi_stepdown_ns);
        if (last_step == 0ULL || (now_ns >= last_step && (now_ns - last_step) >= 5000000000ULL)) {
            u32 cur_mbps = (u32)(atomic_load(&g_h264_cfg_packed) & 0xFFFFFFFFULL) / 1000000u;
            u32 next_mbps = (cur_mbps > 20u) ? 20u :
                            (cur_mbps > 14u) ? 14u :
                            (cur_mbps > 10u) ? 10u :
                            (cur_mbps > 8u)  ? 8u  :
                            (cur_mbps > 6u)  ? 6u  :
                            (cur_mbps > 4u)  ? 4u  : cur_mbps;
            if (next_mbps < cur_mbps) {
                s2_set_bitrate_mbps_transient(next_mbps);
                atomic_store(&g_wifi_stepdown_ns, now_ns);
                poc_log("[RELAY] Wi-Fi backpressure (%lu ms); auto-stepping H264 %u -> %u Mbps",
                        (unsigned long)(wait_ns / 1000000ULL), cur_mbps, next_mbps);
            }
            atomic_store(&g_wifi_stall_streak, 0u);
            atomic_store(&g_wifi_mild_streak, 0u);
        }
    }
}

// Queue a Hardware H.264 packet from subsdk9 IPC straight onto the active :9091 TCP stream
static Result s2_relay_enqueue_h264(u16 flags, u16 w, u16 h, const void* data, size_t size) {
    if (!data || size == 0 || (sizeof(S2StreamPacketHeader) + size) > S2_SEND_BUF_SZ)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    mutexLock(&g_active_sender_mtx);
    AsyncSender* s = g_active_sender;
    if (!s) {
        mutexUnlock(&g_active_sender_mtx);
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    }

    mutexLock(&s->mtx);
    // Cap Wi-Fi wait to 600 ms (keep 2 s on USB/Ethernet) to ride out transient Wi-Fi RTO spikes
    // without tearing down 0081 NVENC. Keep g_tmem_lease_tick and g_last_hbl_pull_tick refreshed
    // while legitimately waiting so Home Tiles cannot sneak in mid-stall (s2_release_tmem_lease
    // zeroes both immediately on clean focus-exit).
    bool is_wifi = !s->is_usb && !s->is_ethernet;
    u64 max_wait_ns = is_wifi ? 600000000ULL : 2000000000ULL;
    u64 wait_start = armTicksToNs(armGetSystemTick());
    while (atomic_load(&g_running) && !s->stop && !s->error && s->ready_slot >= 0) {
        u64 cur_tick = armGetSystemTick();
        u64 cur_ns   = armTicksToNs(cur_tick);
        u64 waited   = (cur_ns >= wait_start) ? (cur_ns - wait_start) : 0ULL;
        atomic_store(&g_tmem_lease_tick, cur_tick);
        atomic_store(&g_last_hbl_pull_tick, cur_tick);
        if (waited >= max_wait_ns) break;
        condvarWaitTimeout(&s->cv_space, &s->mtx, 20000000ULL);
    }
    u64 wait_end = armTicksToNs(armGetSystemTick());
    u64 wait_ns  = (wait_end >= wait_start) ? (wait_end - wait_start) : 0ULL;
    if (!atomic_load(&g_running) || s->stop || s->error) {
        mutexUnlock(&s->mtx);
        mutexUnlock(&g_active_sender_mtx);
        return MAKERESULT(Module_Libnx, LibnxError_IoError);
    }
    if (s->ready_slot >= 0) {
        mutexUnlock(&s->mtx);
        mutexUnlock(&g_active_sender_mtx);
        if (is_wifi) s2_wifi_note_wait(wait_ns, wait_end, true);
        return MAKERESULT(Module_Libnx, LibnxError_Timeout);
    }

    int free_slot = (s->sending_slot == 0) ? 1 : 0;
    u8* dst = s->buf[free_slot];
    u32 active_mbps = s2_get_active_bitrate_mbps();
    u16 home_bit = atomic_load(&g_mjpeg_720p) ? 0x0040u : 0u;
    u16 usb_bit  = atomic_load(&g_usb_enabled) ? 0x0080u : 0u;
    S2StreamPacketHeader hdr;
    hdr.magic        = S2_MAGIC;
    hdr.codec        = S2_CODEC_H264;
    hdr.flags        = (u16)((flags & 0x003Fu) | home_bit | usb_bit | ((active_mbps & 0xFFu) << 8));
    hdr.payload_len  = (u32)size;
    hdr.width_height = ((u32)w << 16) | (u32)h;
    memcpy(dst, &hdr, sizeof(hdr));
    memcpy(dst + sizeof(hdr), data, size);
    s->len[free_slot] = sizeof(hdr) + size;
    s->ready_slot     = free_slot;
    s->ready_is_h264  = true;
    atomic_store(&g_last_game_pkt_ns, wait_end);
    condvarWakeOne(&s->cv);
    mutexUnlock(&s->mtx);
    mutexUnlock(&g_active_sender_mtx);

    /* Auto-stepdown active Wi-Fi H.264 bitrate on sustained TCP backpressure (never touches USB-C or saved INI).
     * Run strictly after unlocking g_active_sender_mtx so poc_log() / g_nv12_mtx never stall teardown/shutdown. */
    if (is_wifi) {
        s2_wifi_note_wait(wait_ns, wait_end, false);
    }
    return 0;
}

// --- kaiHEN Plugin IPC Relay Server (receives Hardware H.264 from subsdk9 with zero bsd in games) ---
typedef struct {
    Handle  control_sess;
    Handle  stop_write;
    Handle  stop_read;
    Handle  wake_write;
    Handle  wake_read;
    Mutex   sess_mtx;
    Handle  sessions[S2_RELAY_MAX_SESSIONS];
    Thread  ctrl_thr;
    Thread  work_thr;
    bool    started;
} S2RelayServer;

static S2RelayServer g_relay = {0};

static void s2_cmif_write_reply(void* msg, Result rc, const void* data, size_t sz,
                                const Handle* copy_handles, u32 num_copy_handles) {
    memset(msg, 0, 0x100);
    u32 num_words = (u32)((0x10u + sizeof(CmifOutHeader) + sz + 3u) / 4u);
    HipcRequest reply = hipcMakeRequestInline(msg,
        .num_data_words = num_words,
        .num_copy_handles = num_copy_handles,
    );
    for (u32 i = 0; i < num_copy_handles; i++) {
        reply.copy_handles[i] = copy_handles[i];
    }
    CmifOutHeader* out_hdr = (CmifOutHeader*)cmifGetAlignedDataStart(reply.data_words, msg);
    out_hdr->magic  = CMIF_OUT_HEADER_MAGIC;
    out_hdr->result = rc;
    if (sz > 0 && data) {
        memcpy(out_hdr + 1, data, sz);
    }
}

static void s2_close_req_handles(const HipcParsedRequest* hipc) {
    for (u32 i = 0; i < hipc->meta.num_copy_handles; i++) svcCloseHandle(hipc->data.copy_handles[i]);
    for (u32 i = 0; i < hipc->meta.num_move_handles; i++) svcCloseHandle(hipc->data.move_handles[i]);
}

static void s2_relay_ctrl_main(void* arg) {
    S2RelayServer* r = (S2RelayServer*)arg;
    const Handle handles[2] = { r->control_sess, r->stop_read };
    while (true) {
        s32 idx = -1;
        Result rc = svcReplyAndReceive(&idx, handles, 2, INVALID_HANDLE, UINT64_MAX);
        if (rc == KERNELRESULT(ConnectionClosed) || R_FAILED(rc) || idx == 1) break;

        void* msg = armGetTls();
        HipcParsedRequest hipc = hipcParseRequest(msg);
        s2_close_req_handles(&hipc);
        if (hipc.meta.type == CmifCommandType_Close) {
            break;
        }
        CmifInHeader* inh = (CmifInHeader*)cmifGetAlignedDataStart(hipc.data.data_words, msg);
        const u8* end = (const u8*)(hipc.data.data_words + hipc.meta.num_data_words);
        bool valid = (end <= (const u8*)msg + 0x100) && ((const u8*)(inh + 1) <= end) &&
                     inh->magic == CMIF_IN_HEADER_MAGIC && inh->version <= 1;

        Handle client = INVALID_HANDLE;
        u32 reply_u32 = 0;
        size_t reply_sz = 0;
        Result reply_rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
        if (valid && hipc.meta.type == CmifCommandType_Control && inh->command_id == 3u) {
            /* QueryPointerBufferSize (needed for serviceCreate compatibility) */
            reply_rc = 0;
            reply_u32 = 0;
            reply_sz = sizeof(u16);
        } else if (valid && hipc.meta.type == CmifCommandType_Request &&
                   inh->command_id == HEN_PLUGIN_CONTROL_CREATE_SESSION) {
            reply_rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
            mutexLock(&r->sess_mtx);
            for (u32 i = 0; i < S2_RELAY_MAX_SESSIONS; i++) {
                if (r->sessions[i] == INVALID_HANDLE) {
                    reply_rc = svcCreateSession(&r->sessions[i], &client, false, 0);
                    break;
                }
            }
            mutexUnlock(&r->sess_mtx);
            if (R_SUCCEEDED(reply_rc)) svcSignalEvent(r->wake_write);
        } else if (valid && hipc.meta.type == CmifCommandType_Request &&
                   inh->command_id == HEN_PLUGIN_CONTROL_REQUEST_EXIT) {
            poc_log("[RELAY] HEN requested graceful exit (hot-stop/restart)");
            s2_request_graceful_shutdown();
            reply_rc = 0;
        }

        if (R_SUCCEEDED(reply_rc) && client != INVALID_HANDLE) {
            s2_cmif_write_reply(msg, 0, NULL, 0, &client, 1);
        } else if (R_SUCCEEDED(reply_rc)) {
            s2_cmif_write_reply(msg, 0, reply_sz ? &reply_u32 : NULL, reply_sz, NULL, 0);
        } else {
            s2_cmif_write_reply(msg, reply_rc, NULL, 0, NULL, 0);
        }
        s32 dummy = -1;
        Result src = svcReplyAndReceive(&dummy, NULL, 0, r->control_sess, 0);
        if (client != INVALID_HANDLE) svcCloseHandle(client);
        if (src == KERNELRESULT(ConnectionClosed) || (R_FAILED(src) && src != KERNELRESULT(TimedOut))) break;
    }
}

static bool s2_prealloc_tmem_buffers(void) {
    if (!g_tmem_work_buf) {
        g_tmem_work_buf = (u8*)aligned_alloc(0x200000, S2_TMEM_WORK_BYTES);
        if (g_tmem_work_buf) memset(g_tmem_work_buf, 0, S2_TMEM_WORK_BYTES);
    }
    if (!g_tmem_pool_buf) {
        g_tmem_pool_buf = (u8*)aligned_alloc(0x200000, S2_TMEM_POOL_BYTES);
        if (g_tmem_pool_buf) memset(g_tmem_pool_buf, 0x80, S2_TMEM_POOL_BYTES);
    }
    if (!g_tmem_work_buf || !g_tmem_pool_buf) {
        poc_log("[RELAY] prealloc tmem OOM work=%p pool=%p",
                (void*)g_tmem_work_buf, (void*)g_tmem_pool_buf);
        return false;
    }
    return true;
}

static bool s2_wait_tmem_buf_ready(void* buf, size_t size) {
    if (!buf || size == 0u) return false;
    u64 start = (u64)(uintptr_t)buf;
    u64 end   = start + (u64)size;
    for (int i = 0; i < 100 && atomic_load(&g_running); i++) {
        MemoryInfo mi = {0};
        u32 pi = 0;
        if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, start)) &&
            mi.type == MemType_Heap &&
            (mi.perm & Perm_Rw) == Perm_Rw &&
            (mi.attr & (MemAttr_IsBorrowed | MemAttr_IsIpcMapped | MemAttr_IsDeviceMapped)) == 0 &&
            mi.addr <= start && end <= (mi.addr + mi.size)) {
            return true;
        }
        svcSleepThread(5000000ULL);
    }
    return false;
}

static void s2_release_tmem_lease(void) {
    if (g_tmem_owner_slot == -1 &&
        g_tmem_work_h == INVALID_HANDLE && g_tmem_pool_h == INVALID_HANDLE) {
        return;
    }
    int old_owner = g_tmem_owner_slot;
    close_raw_handle(&g_tmem_work_h, "relay_tmem_work");
    close_raw_handle(&g_tmem_pool_h, "relay_tmem_pool");
    g_tmem_owner_slot = -1;
    /* Immediately clear handoff/lease timers so Home Tiles resume on the very next frame (<16 ms). */
    atomic_store(&g_last_hbl_pull_tick, 0ULL);
    atomic_store(&g_tmem_lease_tick, 0ULL);
    atomic_store(&g_last_game_pkt_ns, 0ULL);
    poc_log("[RELAY] released tmem lease (prev_slot=%d, buffers kept preallocated)", old_owner);
}

static void s2_free_tmem_buffers(void) {
    s2_release_tmem_lease();
    free_tmem_buffer_safe(&g_tmem_work_buf, "relay_tmem_work_buf");
    free_tmem_buffer_safe(&g_tmem_pool_buf, "relay_tmem_pool_buf");
}

static void s2_relay_work_main(void* arg) {
    S2RelayServer* r = (S2RelayServer*)arg;
    while (true) {
        Handle wait_h[2 + S2_RELAY_MAX_SESSIONS];
        u32 slot_map[2 + S2_RELAY_MAX_SESSIONS];
        wait_h[0] = r->stop_read;
        wait_h[1] = r->wake_read;
        s32 count = 2;

        mutexLock(&r->sess_mtx);
        for (u32 i = 0; i < S2_RELAY_MAX_SESSIONS; i++) {
            if (r->sessions[i] != INVALID_HANDLE) {
                wait_h[count] = r->sessions[i];
                slot_map[count] = i;
                count++;
            }
        }
        mutexUnlock(&r->sess_mtx);

        s32 idx = -1;
        Result rc = svcReplyAndReceive(&idx, wait_h, count, INVALID_HANDLE, UINT64_MAX);
        if (rc == KERNELRESULT(ConnectionClosed)) {
            if (idx >= 2 && idx < count) {
                u32 slot = slot_map[idx];
                if (g_tmem_owner_slot == (int)slot) {
                    s2_release_tmem_lease();
                }
                if (g_usb_pause_owner_slot == (int)slot) {
                    atomic_store(&g_usb_paused, false);
                    g_usb_pause_owner_slot = -1;
                    poc_log("[RELAY] USB auto-pause released on disconnect (slot=%u)", slot);
                }
                mutexLock(&r->sess_mtx);
                if (r->sessions[slot] != INVALID_HANDLE) {
                    svcCloseHandle(r->sessions[slot]);
                    r->sessions[slot] = INVALID_HANDLE;
                }
                mutexUnlock(&r->sess_mtx);
            }
            continue;
        }
        if (R_FAILED(rc)) break;
        if (idx == 0) break; // stop
        if (idx == 1) {
            svcClearEvent(r->wake_read);
            continue;
        }
        if (idx < 2 || idx >= count) continue;

        Handle sess = wait_h[idx];
        u32 slot = slot_map[idx];
        void* msg = armGetTls();
        HipcParsedRequest hipc = hipcParseRequest(msg);

        if (hipc.meta.type == CmifCommandType_Close) {
            s2_close_req_handles(&hipc);
            if (g_tmem_owner_slot == (int)slot) {
                s2_release_tmem_lease();
            }
            if (g_usb_pause_owner_slot == (int)slot) {
                atomic_store(&g_usb_paused, false);
                g_usb_pause_owner_slot = -1;
                poc_log("[RELAY] USB auto-pause released on close (slot=%u)", slot);
            }
            s2_cmif_write_reply(msg, 0, NULL, 0, NULL, 0);
            s32 d = -1;
            svcReplyAndReceive(&d, NULL, 0, sess, 0);
            mutexLock(&r->sess_mtx);
            if (r->sessions[slot] != INVALID_HANDLE) {
                svcCloseHandle(r->sessions[slot]);
                r->sessions[slot] = INVALID_HANDLE;
            }
            mutexUnlock(&r->sess_mtx);
            continue;
        }

        CmifInHeader* inh = (CmifInHeader*)cmifGetAlignedDataStart(hipc.data.data_words, msg);
        const u8* data = (const u8*)(inh + 1);
        const u8* end  = (const u8*)(hipc.data.data_words + hipc.meta.num_data_words);
        bool valid = (end <= (const u8*)msg + 0x100) && (data <= end) &&
                     inh->magic == CMIF_IN_HEADER_MAGIC && inh->version <= 1;
        size_t data_sz = valid ? (size_t)(end - data) : 0;

        if (valid && hipc.meta.type == CmifCommandType_Control && inh->command_id == 3u) {
            s2_close_req_handles(&hipc);
            u16 ptr_sz = 0;
            s2_cmif_write_reply(msg, 0, &ptr_sz, sizeof(ptr_sz), NULL, 0);
        } else if (valid && hipc.meta.type == CmifCommandType_Request &&
                   inh->command_id == S2_RELAY_CMD_POLL_VIEWER) {
            s2_close_req_handles(&hipc);
            u32 active = (atomic_load(&g_viewer_active) != 0u &&
                          atomic_load(&g_nv12_cap_w) == S2_CAP_W &&
                          atomic_load(&g_nv12_cap_h) == S2_CAP_H) ? 1u : 0u;
            s2_cmif_write_reply(msg, 0, &active, sizeof(active), NULL, 0);
        } else if (valid && hipc.meta.type == CmifCommandType_Request &&
                   inh->command_id == S2_RELAY_CMD_SUBMIT_H264 &&
                   data_sz >= sizeof(S2RelayH264In) && hipc.meta.num_send_buffers == 1) {
            S2RelayH264In in_hdr;
            memcpy(&in_hdr, data, sizeof(in_hdr));
            const void* buf_ptr = hipcGetBufferAddress(&hipc.data.send_buffers[0]);
            size_t      buf_sz  = hipcGetBufferSize(&hipc.data.send_buffers[0]);
            s2_close_req_handles(&hipc);
            u64 now_tick = armGetSystemTick();
            Result qrc = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
            if (g_tmem_owner_slot == (int)slot &&
                atomic_load(&g_viewer_active) != 0u &&
                s2_is_tmem_lease_fresh(now_tick)) {
                atomic_store(&g_tmem_lease_tick, now_tick);
                atomic_store(&g_last_hbl_pull_tick, now_tick);
                qrc = s2_relay_enqueue_h264(in_hdr.flags, in_hdr.width, in_hdr.height, buf_ptr, buf_sz);
                if (R_SUCCEEDED(qrc)) {
                    u64 done_tick = armGetSystemTick();
                    atomic_store(&g_tmem_lease_tick, done_tick);
                    atomic_store(&g_last_hbl_pull_tick, done_tick);
                }
            }
            s2_cmif_write_reply(msg, qrc, NULL, 0, NULL, 0);
        } else if (valid && hipc.meta.type == CmifCommandType_Request &&
                   inh->command_id == S2_RELAY_CMD_CLAIM_VI2) {
            // Backwards-compatible no-op: never tear down 0083 vi2 capture.
            s2_close_req_handles(&hipc);
            s2_cmif_write_reply(msg, 0, NULL, 0, NULL, 0);
        } else if (valid && hipc.meta.type == CmifCommandType_Request &&
                   inh->command_id == S2_RELAY_CMD_PULL_NV12 &&
                   data_sz >= sizeof(u32) && hipc.meta.num_recv_buffers == 1) {
            u32 last_seq = 0;
            memcpy(&last_seq, data, sizeof(last_seq));
            void*  out_ptr = hipcGetBufferAddress(&hipc.data.recv_buffers[0]);
            size_t out_sz  = hipcGetBufferSize(&hipc.data.recv_buffers[0]);
            s2_close_req_handles(&hipc);

            if (atomic_load(&g_viewer_active) == 0u) {
                s2_cmif_write_reply(msg, MAKERESULT(Module_Libnx, LibnxError_NotInitialized), NULL, 0, NULL, 0);
            } else {
                atomic_store(&g_last_hbl_pull_tick, armGetSystemTick());
                if (last_seq == 0u) {
                    last_seq = atomic_load(&g_nv12_seq);
                }

                u64 wait_start_ns = armTicksToNs(armGetSystemTick());
                while (atomic_load(&g_running) && atomic_load(&g_viewer_active) != 0u) {
                    if (atomic_load(&g_nv12_ready) && atomic_load(&g_nv12_seq) != last_seq) {
                        break;
                    }
                    u64 now_ns = armTicksToNs(armGetSystemTick());
                    if (now_ns >= wait_start_ns && (now_ns - wait_start_ns) >= 35000000ULL) {
                        break;
                    }
                    svcSleepThread(1500000ULL);
                }

                if (atomic_load(&g_viewer_active) == 0u) {
                    s2_cmif_write_reply(msg, MAKERESULT(Module_Libnx, LibnxError_NotInitialized), NULL, 0, NULL, 0);
                } else {
                    S2RelayNv12Out out_hdr = {
                        .seq    = last_seq,
                        .bytes  = 0u,
                        .width  = 0u,
                        .height = 0u,
                        .stride = 0u,
                    };
                    mutexLock(&g_nv12_mtx);
                    u8* src_ptr = NULL;
                    u32 copy_bytes = 0u;
                    u32 cur_seq = atomic_load(&g_nv12_seq);
                    if (atomic_load(&g_nv12_ready) && cur_seq != last_seq &&
                        g_nv12_src_ptr != NULL && g_nv12_ready_slot >= 0 && out_ptr != NULL &&
                        g_nv12_bytes > 0u && g_nv12_bytes <= out_sz) {
                        g_nv12_reading_slot = g_nv12_ready_slot;
                        src_ptr        = g_nv12_src_ptr;
                        copy_bytes     = g_nv12_bytes;
                        out_hdr.seq    = cur_seq;
                        out_hdr.bytes  = copy_bytes;
                        out_hdr.width  = g_nv12_width;
                        out_hdr.height = g_nv12_height;
                        out_hdr.stride = g_nv12_stride;
                    }
                    mutexUnlock(&g_nv12_mtx);
                    if (src_ptr != NULL && copy_bytes > 0u) {
                        s2_nv12_stream_copy_flush((u8*)out_ptr, src_ptr,
                                                  out_hdr.width, out_hdr.height, out_hdr.stride);
                        mutexLock(&g_nv12_mtx);
                        g_nv12_reading_slot = -1;
                        condvarWakeAll(&g_nv12_read_done_cv);
                        mutexUnlock(&g_nv12_mtx);
                    }
                    s2_cmif_write_reply(msg, 0, &out_hdr, sizeof(out_hdr), NULL, 0);
                }
            }
        } else if (valid && hipc.meta.type == CmifCommandType_Request &&
                   inh->command_id == S2_RELAY_CMD_ACQUIRE_TMEM) {
            s2_close_req_handles(&hipc);
            if (atomic_load(&g_viewer_active) == 0u ||
                atomic_load(&g_nv12_cap_w) != S2_CAP_W ||
                atomic_load(&g_nv12_cap_h) != S2_CAP_H) {
                s2_cmif_write_reply(msg, MAKERESULT(Module_Libnx, LibnxError_NotInitialized), NULL, 0, NULL, 0);
            } else if (g_tmem_owner_slot != -1) {
                s2_cmif_write_reply(msg, MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized), NULL, 0, NULL, 0);
            } else {
                if (!s2_prealloc_tmem_buffers()) {
                    s2_cmif_write_reply(msg, MAKERESULT(Module_Libnx, LibnxError_OutOfMemory), NULL, 0, NULL, 0);
                } else if (!s2_wait_tmem_buf_ready(g_tmem_work_buf, S2_TMEM_WORK_BYTES) ||
                           !s2_wait_tmem_buf_ready(g_tmem_pool_buf, S2_TMEM_POOL_BYTES)) {
                    poc_log("[RELAY] ACQUIRE_TMEM buffers still mapped by previous process");
                    s2_cmif_write_reply(msg, MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized), NULL, 0, NULL, 0);
                } else {
                    Result wrc = svcCreateTransferMemory(&g_tmem_work_h, g_tmem_work_buf, S2_TMEM_WORK_BYTES, Perm_None);
                    Result prc = R_SUCCEEDED(wrc)
                        ? svcCreateTransferMemory(&g_tmem_pool_h, g_tmem_pool_buf, S2_TMEM_POOL_BYTES, Perm_Rw)
                        : wrc;
                    if (R_FAILED(wrc) || R_FAILED(prc)) {
                        Result err_rc = R_FAILED(wrc) ? wrc : prc;
                        poc_log("[RELAY] ACQUIRE_TMEM svcCreateTransferMemory failed rc=0x%x (wrc=0x%x prc=0x%x)",
                                err_rc, wrc, prc);
                        s2_release_tmem_lease();
                        s2_cmif_write_reply(msg, err_rc, NULL, 0, NULL, 0);
                    } else {
                        g_tmem_owner_slot = (int)slot;
                        g_tmem_lease_gen  = (u32)(atomic_load(&g_h264_cfg_packed) >> 32);
                        atomic_store(&g_tmem_lease_tick, armGetSystemTick());
                        S2RelayTmemOut out_tmem = {
                            .work_size   = S2_TMEM_WORK_BYTES,
                            .pool_size   = S2_TMEM_POOL_BYTES,
                            .slot_stride = S2_TMEM_SLOT_STRIDE,
                            .num_slots   = S2_TMEM_NUM_SLOTS,
                        };
                        poc_log("[RELAY] ACQUIRE_TMEM granted slot=%u work=%p pool=%p",
                                slot, (void*)g_tmem_work_buf, (void*)g_tmem_pool_buf);
                        const Handle copy_handles[2] = { g_tmem_work_h, g_tmem_pool_h };
                        s2_cmif_write_reply(msg, 0, &out_tmem, sizeof(out_tmem), copy_handles, 2);
                    }
                }
            }
        } else if (valid && hipc.meta.type == CmifCommandType_Request &&
                   inh->command_id == S2_RELAY_CMD_WAIT_SLOT &&
                   data_sz >= sizeof(S2RelayWaitSlotIn)) {
            S2RelayWaitSlotIn in_wait;
            memcpy(&in_wait, data, sizeof(in_wait));
            s2_close_req_handles(&hipc);

            bool live_cfg    = (in_wait.target_slot & S2_WAIT_SLOT_FLAG_LIVE_CFG) != 0u;
            u32  target_slot = in_wait.target_slot & 0x7FFFFFFFu;
            u64  now_tick    = armGetSystemTick();
            u64  prev_lease  = atomic_load(&g_tmem_lease_tick);
            /* last_seq == 0 never triggers stale_wake (allows In-Place Suspend Recovery after 120 ms focus check) */
            bool stale_wake  = (in_wait.last_seq != 0u && prev_lease != 0ULL && now_tick >= prev_lease &&
                                armTicksToNs(now_tick - prev_lease) >= 750000000ULL);

            if (atomic_load(&g_viewer_active) == 0u ||
                g_tmem_owner_slot != (int)slot || g_tmem_pool_buf == NULL || stale_wake) {
                s2_cmif_write_reply(msg, MAKERESULT(Module_Libnx, LibnxError_NotInitialized), NULL, 0, NULL, 0);
            } else if (target_slot >= S2_TMEM_NUM_SLOTS) {
                s2_cmif_write_reply(msg, MAKERESULT(Module_Libnx, LibnxError_BadInput), NULL, 0, NULL, 0);
            } else {
                atomic_store(&g_tmem_lease_tick, now_tick);
                atomic_store(&g_last_hbl_pull_tick, now_tick);
                mutexLock(&g_nv12_mtx);
                if (in_wait.last_seq == 0u) {
                    in_wait.last_seq = atomic_load(&g_nv12_seq);
                }

                u64 wait_start_ns = armTicksToNs(armGetSystemTick());
                while (atomic_load(&g_running) && atomic_load(&g_viewer_active) != 0u) {
                    if ((u32)(atomic_load(&g_h264_cfg_packed) >> 32) != g_tmem_lease_gen) {
                        break;
                    }
                    if (atomic_load(&g_nv12_ready) && atomic_load(&g_nv12_seq) != in_wait.last_seq) {
                        break;
                    }
                    u64 now_ns = armTicksToNs(armGetSystemTick());
                    u64 elapsed_ns = (now_ns >= wait_start_ns) ? (now_ns - wait_start_ns) : 0ULL;
                    if (elapsed_ns >= 20000000ULL) {
                        break;
                    }
                    Result wrc = condvarWaitTimeout(&g_nv12_cv, &g_nv12_mtx, 20000000ULL - elapsed_ns);
                    if (R_FAILED(wrc)) {
                        break;
                    }
                }

                bool cfg_changed = ((u32)(atomic_load(&g_h264_cfg_packed) >> 32) != g_tmem_lease_gen);
                if (!atomic_load(&g_running) || atomic_load(&g_viewer_active) == 0u ||
                    (!live_cfg && cfg_changed)) {
                    mutexUnlock(&g_nv12_mtx);
                    s2_cmif_write_reply(msg, MAKERESULT(Module_Libnx, LibnxError_NotInitialized), NULL, 0, NULL, 0);
                } else {
                    S2RelayNv12Out out_hdr = {
                        .seq    = in_wait.last_seq,
                        .bytes  = 0u,
                        .width  = 0u,
                        .height = 0u,
                        .stride = 0u,
                    };
                    u8* src_ptr = NULL;
                    u32 copy_bytes = 0u;
                    u32 copy_stride = 0u;
                    u32 cur_seq = atomic_load(&g_nv12_seq);
                    if (atomic_load(&g_nv12_ready) && cur_seq != in_wait.last_seq &&
                        g_nv12_src_ptr != NULL && g_nv12_ready_slot >= 0 &&
                        g_tmem_pool_buf != NULL &&
                        g_nv12_bytes > 0u && g_nv12_bytes <= S2_TMEM_SLOT_STRIDE) {
                        /* Pin ready_slot so vi2 and cleanup: cannot reuse or free it during our 1-copy memcpy */
                        g_nv12_reading_slot = g_nv12_ready_slot;
                        src_ptr        = g_nv12_src_ptr;
                        copy_bytes     = g_nv12_bytes;
                        copy_stride    = g_nv12_stride;
                        out_hdr.seq    = cur_seq;
                        out_hdr.bytes  = copy_bytes;
                        out_hdr.width  = g_nv12_width;
                        out_hdr.height = g_nv12_height;
                        out_hdr.stride = copy_stride;
                    }
                    mutexUnlock(&g_nv12_mtx);

                    if (live_cfg && cfg_changed) {
                        out_hdr.stride |= S2_NV12_STRIDE_CFG_DIRTY;
                    }

                    if (src_ptr != NULL && copy_bytes > 0u) {
                        u8* dst = g_tmem_pool_buf + (size_t)target_slot * S2_TMEM_SLOT_STRIDE;
                        /* Single-pass row-wise dc civac -> ldnp/stnp -> dc cvac (skips dead stride padding) */
                        s2_nv12_stream_copy_flush(dst, src_ptr, out_hdr.width, out_hdr.height, copy_stride);
                        mutexLock(&g_nv12_mtx);
                        g_nv12_reading_slot = -1;
                        condvarWakeAll(&g_nv12_read_done_cv);
                        mutexUnlock(&g_nv12_mtx);
                    }
                    u64 done_tick = armGetSystemTick();
                    atomic_store(&g_tmem_lease_tick, done_tick);
                    atomic_store(&g_last_hbl_pull_tick, done_tick);
                    s2_cmif_write_reply(msg, 0, &out_hdr, sizeof(out_hdr), NULL, 0);
                }
            }
        } else if (valid && hipc.meta.type == CmifCommandType_Request &&
                   inh->command_id == S2_RELAY_CMD_RELEASE_TMEM) {
            s2_close_req_handles(&hipc);
            if (g_tmem_owner_slot == (int)slot) {
                s2_release_tmem_lease();
            }
            s2_cmif_write_reply(msg, 0, NULL, 0, NULL, 0);
        } else if (valid && hipc.meta.type == CmifCommandType_Request &&
                   inh->command_id == S2_RELAY_CMD_GET_CONFIG) {
            s2_close_req_handles(&hipc);
            u64 packed = atomic_load(&g_h264_cfg_packed);
            u32 gen    = (u32)(packed >> 32);
            if (g_tmem_owner_slot == (int)slot) {
                g_tmem_lease_gen = gen;
            }
            S2RelayConfigOut out_cfg = {
                .bitrate_bps = (u32)(packed & 0xFFFFFFFFULL),
                .cfg_gen     = gen,
            };
            s2_cmif_write_reply(msg, 0, &out_cfg, sizeof(out_cfg), NULL, 0);
        } else if (valid && hipc.meta.type == CmifCommandType_Request &&
                   inh->command_id == S2_RELAY_CMD_SET_SETTINGS &&
                   data_sz >= sizeof(S2RelaySettings)) {
            S2RelaySettings in_set;
            memcpy(&in_set, data, sizeof(in_set));
            s2_close_req_handles(&hipc);
            mutexLock(&g_settings_mtx);
            atomic_store(&g_usb_enabled, in_set.usb_enabled != 0u);
            atomic_store(&g_mjpeg_720p, in_set.home_720p != 0u);
            if (in_set.bitrate_mbps >= 2u && in_set.bitrate_mbps <= 100u) {
                s2_wifi_reset_stepdown();
                s2_set_bitrate_mbps(in_set.bitrate_mbps);
            }
            s2_mark_settings_dirty();
            atomic_store(&g_settings_loaded, true);
            mutexUnlock(&g_settings_mtx);
            poc_log("[RELAY] SET_SETTINGS usb=%u 720p=%u br=%uM",
                    in_set.usb_enabled ? 1u : 0u, in_set.home_720p ? 1u : 0u, in_set.bitrate_mbps);
            s2_cmif_write_reply(msg, 0, NULL, 0, NULL, 0);
        } else if (valid && hipc.meta.type == CmifCommandType_Request &&
                   inh->command_id == S2_RELAY_CMD_GET_SETTINGS) {
            s2_close_req_handles(&hipc);
            for (int w = 0; w < 50 && !atomic_load(&g_settings_loaded) &&
                 armTicksToNs(armGetSystemTick()) >= 25000000000ULL &&
                 atomic_load(&g_running); w++) {
                s2_sleep_ms(10u);
            }
            mutexLock(&g_settings_mtx);
            S2RelaySettings out_set = {
                .usb_enabled  = atomic_load(&g_usb_enabled) ? 1u : 0u,
                .home_720p    = atomic_load(&g_mjpeg_720p) ? 1u : 0u,
                .bitrate_mbps = atomic_load(&g_h264_saved_mbps),
                .usb_state    = atomic_load(&g_usb_last_state),
            };
            mutexUnlock(&g_settings_mtx);
            s2_cmif_write_reply(msg, 0, &out_set, sizeof(out_set), NULL, 0);
        } else if (valid && hipc.meta.type == CmifCommandType_Request &&
                   inh->command_id == S2_RELAY_CMD_SET_USB_PAUSE &&
                   data_sz >= sizeof(u32)) {
            u32 pause = 0u;
            memcpy(&pause, data, sizeof(pause));
            s2_close_req_handles(&hipc);
            if (pause != 0u) {
                atomic_store(&g_usb_paused, true);
                g_usb_pause_owner_slot = (int)slot;
                for (int w = 0; w < 60 && atomic_load(&g_usb_dev_is_open); w++) {
                    svcSleepThread(10000000ULL);
                }
                poc_log("[RELAY] USB auto-paused (slot=%u dev_open=%d)",
                        slot, atomic_load(&g_usb_dev_is_open) ? 1 : 0);
            } else if (g_usb_pause_owner_slot == (int)slot || g_usb_pause_owner_slot < 0) {
                atomic_store(&g_usb_paused, false);
                g_usb_pause_owner_slot = -1;
                poc_log("[RELAY] USB auto-resumed (slot=%u)", slot);
            }
            s2_cmif_write_reply(msg, 0, NULL, 0, NULL, 0);
        } else {
            s2_close_req_handles(&hipc);
            s2_cmif_write_reply(msg, MAKERESULT(Module_Libnx, LibnxError_BadInput), NULL, 0, NULL, 0);
        }

        s32 d = -1;
        Result src = svcReplyAndReceive(&d, NULL, 0, sess, 0);
        if (src == KERNELRESULT(ConnectionClosed)) {
            if (g_tmem_owner_slot == (int)slot) {
                s2_release_tmem_lease();
            }
            if (g_usb_pause_owner_slot == (int)slot) {
                atomic_store(&g_usb_paused, false);
                g_usb_pause_owner_slot = -1;
                poc_log("[RELAY] USB auto-pause released on close (slot=%u)", slot);
            }
            mutexLock(&r->sess_mtx);
            if (r->sessions[slot] != INVALID_HANDLE) {
                svcCloseHandle(r->sessions[slot]);
                r->sessions[slot] = INVALID_HANDLE;
            }
            mutexUnlock(&r->sess_mtx);
        }
    }
}

static bool s2_relay_start(Handle control_sess) {
    memset(&g_relay, 0, sizeof(g_relay));
    g_relay.control_sess = control_sess;
    mutexInit(&g_relay.sess_mtx);
    for (u32 i = 0; i < S2_RELAY_MAX_SESSIONS; i++) g_relay.sessions[i] = INVALID_HANDLE;

    /* TMEM buffers are allocated lazily on single-threaded ACQUIRE_TMEM so ready_event fires <5ms. */
    if (R_FAILED(svcCreateEvent(&g_relay.stop_write, &g_relay.stop_read))) {
        return false;
    }
    if (R_FAILED(svcCreateEvent(&g_relay.wake_write, &g_relay.wake_read))) {
        svcCloseHandle(g_relay.stop_write); svcCloseHandle(g_relay.stop_read);
        s2_free_tmem_buffers();
        return false;
    }
    if (!s2_spawn_thread(&g_relay.work_thr, s2_relay_work_main, &g_relay, 0x10000, 0x2e, -2)) {
        svcCloseHandle(g_relay.stop_write); svcCloseHandle(g_relay.stop_read);
        svcCloseHandle(g_relay.wake_write); svcCloseHandle(g_relay.wake_read);
        s2_free_tmem_buffers();
        return false;
    }
    if (!s2_spawn_thread(&g_relay.ctrl_thr, s2_relay_ctrl_main, &g_relay, 0x8000, 0x2c, -2)) {
        svcSignalEvent(g_relay.stop_write);
        threadWaitForExit(&g_relay.work_thr);
        threadClose(&g_relay.work_thr);
        svcCloseHandle(g_relay.stop_write); svcCloseHandle(g_relay.stop_read);
        svcCloseHandle(g_relay.wake_write); svcCloseHandle(g_relay.wake_read);
        s2_free_tmem_buffers();
        return false;
    }
    g_relay.started = true;
    return true;
}

static void s2_relay_stop(void) {
    if (!g_relay.started) return;
    svcSignalEvent(g_relay.stop_write);
    threadWaitForExit(&g_relay.ctrl_thr);
    threadClose(&g_relay.ctrl_thr);
    threadWaitForExit(&g_relay.work_thr);
    threadClose(&g_relay.work_thr);
    mutexLock(&g_relay.sess_mtx);
    for (u32 i = 0; i < S2_RELAY_MAX_SESSIONS; i++) {
        if (g_relay.sessions[i] != INVALID_HANDLE) {
            svcCloseHandle(g_relay.sessions[i]);
            g_relay.sessions[i] = INVALID_HANDLE;
        }
    }
    mutexUnlock(&g_relay.sess_mtx);
    s2_free_tmem_buffers();
    svcCloseHandle(g_relay.stop_write); svcCloseHandle(g_relay.stop_read);
    svcCloseHandle(g_relay.wake_write); svcCloseHandle(g_relay.wake_read);
    g_relay.started = false;
}

// Race-free Host1x syncpoint wait via QuickSess::0x77 (read + drain) + QuickSess::0xd9 (arm event).
// Handles 0083:0xdd7f8->0xdd95c where 0xd9 skips svcSignalEvent if threshold is already reached.
static Result wait_sync_fence(void* tls, Handle quick_sess, Handle ev, const PocSyncFence* fence) {
    if (!fence || fence->syncpt_id_inv == 0) return 0;

    u64 cur_val = 0;
    poc_pack_quick_read_syncpt(tls, fence->syncpt_id_inv);
    Result rc = tipc_send(quick_sess);
    u32 res = R_SUCCEEDED(rc) ? poc_parse_quick_read_syncpt(tls, &cur_val) : 0;
    if (R_FAILED(rc) || res != 0) {
        poc_log("[STREAM] QuickSess::0x77(pre) rc=0x%x ipc=0x%x", rc, res);
        return R_FAILED(rc) ? rc : MAKERESULT(Module_Libnx, LibnxError_IoError);
    }
    if ((s32)((u32)cur_val - (u32)fence->threshold) >= 0) {
        return 0; // Already reached during parallel encode!
    }

    svcResetSignal(ev);
    poc_pack_quick_wait_fence(tls, 0u, fence);
    rc = tipc_send(quick_sess);
    res = R_SUCCEEDED(rc) ? poc_parse_result(tls) : 0;
    if (R_FAILED(rc) || res != 0) {
        poc_log("[STREAM] QuickSess::0xd9 rc=0x%x ipc=0x%x", rc, res);
        return R_FAILED(rc) ? rc : MAKERESULT(Module_Libnx, LibnxError_IoError);
    }

    // Re-check via 0x77 (which also drains reached waiters via 0083:0xdccc0)
    poc_pack_quick_read_syncpt(tls, fence->syncpt_id_inv);
    rc = tipc_send(quick_sess);
    res = R_SUCCEEDED(rc) ? poc_parse_quick_read_syncpt(tls, &cur_val) : 0;
    if (R_FAILED(rc) || res != 0) {
        poc_log("[STREAM] QuickSess::0x77(post) rc=0x%x ipc=0x%x", rc, res);
        return R_FAILED(rc) ? rc : MAKERESULT(Module_Libnx, LibnxError_IoError);
    }
    if ((s32)((u32)cur_val - (u32)fence->threshold) >= 0) {
        svcResetSignal(ev);
        return 0;
    }

    Result wrc = MAKERESULT(Module_Kernel, 117);
    for (u32 slice = 0; slice < 20u; slice++) {
        wrc = svcWaitSynchronizationSingle(ev, 50000000ULL);
        if (R_SUCCEEDED(wrc) || wrc != 0xea01) break;
        if (!atomic_load(&g_running)) break;
    }
    svcResetSignal(ev);
    if (R_FAILED(wrc)) {
        poc_log("[STREAM] wait_event rc=0x%x (cur=%u thr=%u running=%d)",
                wrc, (u32)cur_val, (u32)fence->threshold, atomic_load(&g_running) ? 1 : 0);
    }
    return wrc;
}

// Single 0083 + vi2 capture pass; stays open during hbl NV12 pulls and tears down on res change or disconnect.
static void stream_vi2_mjpeg_pass(AsyncSender* sender_ptr) {

    Handle gsv_t_root         = INVALID_HANDLE;
    Handle user_sess          = INVALID_HANDLE;
    Handle quick_sess         = INVALID_HANDLE;
    Handle capture_done_event = INVALID_HANDLE;
    Handle vi2_cap_sess       = INVALID_HANDLE;
    Handle release_event      = INVALID_HANDLE;
    Handle tmem_user          = INVALID_HANDLE;
    Handle tmem_surf[S2_VI2_SLOTS] = { INVALID_HANDLE, INVALID_HANDLE, INVALID_HANDLE };

    u8* user_tmem_buf         = NULL;
    u8* surf_tmem_buf[S2_VI2_SLOTS] = { NULL, NULL, NULL };
    u8* release_bitmap        = NULL;

    BandPool pool;
    memset(&pool, 0, sizeof(pool));

    u64 session_cookie        = 0;
    u32 mempool_id[S2_VI2_SLOTS] = { 0, 0, 0 };
    u32 surf_id[S2_VI2_SLOTS]    = { 0, 0, 0 };
    u64 vi2_target_id         = 1ULL;
    size_t surf_size          = 0;
    u32 cap_w                 = S2_CAP_W;
    u32 cap_h                 = S2_CAP_H;
    bool cap_sess_opened      = false;
    bool target_reg           = false;
    bool stream_reg           = false;

    Result rc = 0;
    u32 ipc_res = 0;
    void* tls = armGetTls();

    poc_log("[STREAM] client connected; opening 0083 + vi2 (single-core pipelined)");
    rc = open_tipc_service(POC_GSV_T_SERVICE, &gsv_t_root);
    if (R_FAILED(rc)) { poc_log("[STREAM] open gsv:t rc=0x%x", rc); goto cleanup; }

    poc_pack_gsv_t_open(tls, POC_GSV3_POOL_SELECTOR, POC_GSV_T_PARAM5_FULL);
    rc = tipc_send(gsv_t_root);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_gsv_t_open(tls, &user_sess, &session_cookie) : 0;
    if (R_FAILED(rc) || ipc_res != 0) {
        poc_log("[STREAM] gsv:t::0x11(pool=2) rc=0x%x ipc=0x%x", rc, ipc_res);
        goto cleanup;
    }

    user_tmem_buf = (u8*)aligned_alloc(0x1000, POC_USER_TMEM_SIZE);
    if (!user_tmem_buf) goto cleanup;
    memset(user_tmem_buf, 0, POC_USER_TMEM_SIZE);
    rc = svcCreateTransferMemory(&tmem_user, user_tmem_buf, POC_USER_TMEM_SIZE, Perm_None);
    if (R_FAILED(rc)) goto cleanup;

    poc_pack_user_init(tls, POC_CUR_PROCESS_HANDLE, tmem_user, session_cookie, POC_USER_TMEM_SIZE);
    rc = tipc_send(user_sess);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_result(tls) : 0;
    if (R_FAILED(rc) || ipc_res != 0) { poc_log("[STREAM] 0083::0x12 rc=0x%x ipc=0x%x", rc, ipc_res); goto cleanup; }

    poc_pack_user_bind_proc(tls, POC_CUR_PROCESS_HANDLE);
    rc = tipc_send(user_sess);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_result(tls) : 0;
    if (R_FAILED(rc) || ipc_res != 0) goto cleanup;

    poc_pack_cmd0(tls, 0xda);
    rc = tipc_send(user_sess);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_handle_reply(tls, &quick_sess) : 0;
    if (R_FAILED(rc) || ipc_res != 0) goto cleanup;

    u32 max_waiters = 0;
    poc_pack_cmd0(tls, 0x11);
    rc = tipc_send(quick_sess);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_u32_reply(tls, &max_waiters) : 0;
    if (R_FAILED(rc) || ipc_res != 0 || max_waiters == 0) goto cleanup;

    poc_pack_cmd_u32(tls, 0x25, 1u);
    rc = tipc_send(quick_sess);
    if (R_FAILED(rc) || poc_parse_result(tls) != 0) goto cleanup;

    poc_pack_cmd_u32(tls, 0x26, 0u);
    rc = tipc_send(quick_sess);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_handle_reply(tls, &capture_done_event) : 0;
    if (R_FAILED(rc) || ipc_res != 0) goto cleanup;

    poc_pack_cmd_u32(tls, 0x332, POC_VI2_ROLE_TRA1);
    rc = tipc_send(user_sess);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_handle_reply(tls, &vi2_cap_sess) : 0;
    if (R_FAILED(rc) || ipc_res != 0) { poc_log("[STREAM] 0083::0x332 rc=0x%x ipc=0x%x", rc, ipc_res); goto cleanup; }
    cap_sess_opened = true;

    PocSurfaceDesc cap_desc;
    u64 q_size = 0, q_align = 0;
    poc_surface_desc_init_nv12(&cap_desc, cap_w, cap_h);
    poc_pack_0083_query_nv12_size(tls, &cap_desc, 1u);
    rc = tipc_send(user_sess);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_query_surface_size(tls, &q_size, &q_align) : 0;
    if (R_FAILED(rc) || ipc_res != 0 || q_size == 0) {
        poc_log("[STREAM] 1080p 0x38b rc=0x%x ipc=0x%x -> falling back to 720p", rc, ipc_res);
        cap_w = S2_FALLBACK_W;
        cap_h = S2_FALLBACK_H;
        poc_surface_desc_init_nv12(&cap_desc, cap_w, cap_h);
        poc_pack_0083_query_nv12_size(tls, &cap_desc, 1u);
        rc = tipc_send(user_sess);
        ipc_res = R_SUCCEEDED(rc) ? poc_parse_query_surface_size(tls, &q_size, &q_align) : 0;
        if (R_FAILED(rc) || ipc_res != 0 || q_size == 0) goto cleanup;
    }
    atomic_store(&g_nv12_cap_w, cap_w);
    atomic_store(&g_nv12_cap_h, cap_h);

    size_t align = (q_align > 0x1000u) ? (size_t)q_align : 0x1000u;
    surf_size = (size_t)((q_size + align - 1u) & ~(u64)(align - 1u));
    u32 y_stride = (cap_w + 0xffu) & ~0xffu;
    size_t y_sz = (size_t)y_stride * (size_t)((cap_h + 3u) & ~3u);
    size_t uv_offset = (y_sz + 0x3ffu) & ~(size_t)0x3ffu;
    size_t uv_sz = (size_t)y_stride * (size_t)(((cap_h >> 1) + 3u) & ~3u);
    size_t cap_bytes = uv_offset + uv_sz;
    poc_log("[STREAM] %ux%u NV12 stride=%u q_size=0x%lx uv_off=0x%zx cap_bytes=0x%zx",
            cap_w, cap_h, y_stride, (unsigned long)q_size, uv_offset, cap_bytes);
    if (cap_bytes > q_size) goto cleanup;

    for (u32 i = 0; i < S2_VI2_SLOTS; i++) {
        surf_tmem_buf[i] = (u8*)aligned_alloc(align, surf_size);
        if (!surf_tmem_buf[i]) goto cleanup;
        memset(surf_tmem_buf[i], 0, surf_size);
        rc = svcCreateTransferMemory(&tmem_surf[i], surf_tmem_buf[i], surf_size, Perm_Rw);
        if (R_FAILED(rc)) goto cleanup;

        poc_pack_alloc_mempool(tls, 3u, surf_size);
        rc = tipc_send(user_sess);
        ipc_res = R_SUCCEEDED(rc) ? poc_parse_u32_reply(tls, &mempool_id[i]) : 0;
        if (R_FAILED(rc) || ipc_res != 0 || mempool_id[i] == 0) goto cleanup;

        poc_pack_map_mempool_tmem(tls, tmem_surf[i], mempool_id[i], surf_size, 0ULL);
        rc = tipc_send(user_sess);
        if (R_FAILED(rc) || poc_parse_result(tls) != 0) goto cleanup;

        poc_pack_0083_alloc_nv12_surface(tls, &cap_desc, 1u, mempool_id[i]);
        rc = tipc_send(user_sess);
        ipc_res = R_SUCCEEDED(rc) ? poc_parse_u32_reply(tls, &surf_id[i]) : 0;
        if (R_FAILED(rc) || ipc_res != 0 || surf_id[i] == 0) goto cleanup;
    }

    u32 max_vi2_slots = 0;
    poc_pack_cmd0(tls, 0x11);
    rc = tipc_send(vi2_cap_sess);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_u32_reply(tls, &max_vi2_slots) : 0;
    if (R_FAILED(rc) || ipc_res != 0 || max_vi2_slots < S2_VI2_SLOTS) goto cleanup;

    poc_pack_cmd_u32(tls, 0x1b, max_vi2_slots);
    rc = tipc_send(vi2_cap_sess);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_handle_reply(tls, &release_event) : 0;
    if (R_FAILED(rc) || ipc_res != 0) goto cleanup;

    poc_pack_vi2_reg_target(tls, vi2_target_id, (u64)S2_VI2_SLOTS, 1u);
    rc = tipc_send(vi2_cap_sess);
    if (R_FAILED(rc) || poc_parse_result(tls) != 0) goto cleanup;
    target_reg = true;

    poc_pack_vi2_reg_stream(tls, POC_VI2_FOURCC_TRA1, 1u);
    rc = tipc_send(vi2_cap_sess);
    if (R_FAILED(rc) || poc_parse_result(tls) != 0) goto cleanup;
    stream_reg = true;

    release_bitmap = (u8*)aligned_alloc(0x1000, 0x1000);
    bool band_alloc_ok = (release_bitmap != NULL);
    for (u32 t = 0; t < S2_NUM_TILES; t++) {
        pool.tile_buf[t] = (u8*)malloc(S2_TILE_BUF_SZ);
        if (!pool.tile_buf[t]) band_alloc_ok = false;
    }
    if (!band_alloc_ok) {
        poc_log("[STREAM] buffer alloc failed");
        goto cleanup;
    }

    // Configure 8x6 (48 tiles) 2D Shared-Header Dirty-Tile grid
    bool cur_720 = atomic_load(&g_mjpeg_720p);
    u32 out_w = cap_w, out_h = cap_h;
    pool.stride = y_stride;
    pool.width  = cap_w;
    pool.height = cap_h;
    configure_tile_grid(&pool, cap_w, cap_h, cur_720, &out_w, &out_h);

    int cur_q = atomic_load(&g_jpeg_quality);
    Nv12JpegCtx jctx;
    nv12_jpeg_init(&jctx, cur_q);
    u8 tile_hdr[1024];
    size_t tile_hdr_len = nv12_jpeg_write_header(&jctx, pool.out_tile_w, pool.out_row_h[0], 0u, tile_hdr, sizeof(tile_hdr));
    u16 sof_h_off = 0u;
    for (size_t k = 0; k + 7u < tile_hdr_len; k++) {
        if (tile_hdr[k] == 0xFFu && tile_hdr[k + 1u] == 0xC0u) {
            sof_h_off = (u16)(k + 5u); /* SOF0: FF C0 lenH lenL prec(1) heightH heightL */
            break;
        }
    }
    if (tile_hdr_len == 0u || sof_h_off == 0u) goto cleanup;
    bool need_full_refresh = true;
    u32  frames_since_full = 0u;

    // Pre-submit slot 0 to prime the double-buffered capture pipeline
    u8 cur_slot = 0u;
    PocSyncFence cur_fence = {0};
    bool slot_pending = false;
    {
        PocVi2CaptureRequest req = {0};
        req.surface_id      = surf_id[cur_slot];
        req.target_buf_slot = cur_slot;
        req.target_id       = vi2_target_id;
        poc_pack_vi2_queue_capture(tls, POC_VI2_FOURCC_TRA1, &req);
        rc = tipc_send(vi2_cap_sess);
        ipc_res = R_SUCCEEDED(rc) ? poc_parse_fence_reply(tls, &cur_fence) : 0;
        if (R_FAILED(rc) || ipc_res != 0) goto cleanup;
        slot_pending = true;
    }

    u64 frames_enc = 0;
    u64 frames_drop = 0;
    u64 frames_drop_30 = 0;
    u64 bytes_enc  = 0;
    u64 bytes_enc_30 = 0;
    u64 t_start    = armGetSystemTick();
    u64 tick_freq  = armGetSystemTickFreq();
    int vi2_err_streak = 0;
    int fence_timeout_streak = 0;
    bool discard_stale_slot = false;
    bool was_h264_suppressed = false;

    while (atomic_load(&g_running)) {
        // Check if async sender hit disconnect/error (or USB stopped)
        mutexLock(&sender_ptr->mtx);
        bool send_err = sender_ptr->error;
        mutexUnlock(&sender_ptr->mtx);
        if (send_err || (sender_ptr->is_usb && !s2_usb_is_streaming_gen(sender_ptr->usb_gen))) {
            poc_log("[STREAM] break: send_err=%d usb_stop=%d", send_err ? 1 : 0, sender_ptr->is_usb ? 1 : 0);
            break;
        }

        // If subsdk9 (game) is actively relaying Hardware H.264 without hbl NV12 pulls, pause vi2/MJPEG (~0% CPU).
        // When hbl is pulling NV12 (hbl_pulling), keep 0083 vi2 capture running at 60 FPS and skip MJPEG encode!
        u64 now_tick = armGetSystemTick();
        u64 now_ns = armTicksToNs(now_tick);
        bool hbl_pulling = s2_is_hbl_pulling(now_tick);
        u64 last_game = atomic_load(&g_last_game_pkt_ns);
        bool h264_recent = (last_game != 0 && now_ns >= last_game && (now_ns - last_game) < 80000000ULL);
        if (!hbl_pulling && h264_recent) {
            was_h264_suppressed = true;
            need_full_refresh = true;
            if (slot_pending) discard_stale_slot = true;
            svcSleepThread(20000000ULL);
            continue;
        }

        if (!slot_pending) {
            discard_stale_slot = false;
            mutexLock(&g_nv12_mtx);
            int ready_s = g_nv12_ready_slot;
            int read_s  = g_nv12_reading_slot;
            mutexUnlock(&g_nv12_mtx);
            for (u8 c = 0u; c < S2_VI2_SLOTS; c++) {
                if ((int)c != ready_s && (int)c != read_s) {
                    cur_slot = c;
                    break;
                }
            }
            PocVi2CaptureRequest req = {0};
            req.surface_id      = surf_id[cur_slot];
            req.target_buf_slot = cur_slot;
            req.target_id       = vi2_target_id;
            poc_pack_vi2_queue_capture(tls, POC_VI2_FOURCC_TRA1, &req);
            rc = tipc_send(vi2_cap_sess);
            ipc_res = R_SUCCEEDED(rc) ? poc_parse_fence_reply(tls, &cur_fence) : 0;
            if (R_FAILED(rc) || ipc_res != 0) {
                if (!sender_ptr->is_usb) {
                    int peer_err = 0;
                    bool ip_chg = false;
                    if (s2_tcp_session_lost(sender_ptr->fd, sender_ptr->bound_ip, &peer_err, &ip_chg)) {
                        poc_log("[STREAM] break: TCP session lost during vi2::0x84 (ip_chg=%d errno=%d)", ip_chg ? 1 : 0, peer_err);
                        mutexLock(&sender_ptr->mtx);
                        sender_ptr->error = true;
                        sender_ptr->stop  = true;
                        condvarWakeAll(&sender_ptr->cv);
                        condvarWakeAll(&sender_ptr->cv_space);
                        mutexUnlock(&sender_ptr->mtx);
                        break;
                    }
                }
                vi2_err_streak++;
                if (vi2_err_streak >= 20) {
                    poc_log("[STREAM] break: vi2::0x84 retry exhausted rc=0x%x ipc=0x%x", rc, ipc_res);
                    break;
                }
                svcSleepThread(50000000ULL);
                continue;
            }
            slot_pending = true;
        }

        // 1. Wait for current slot's vi2 capture fence (race-free 0x77 + 0xd9)
        if (R_FAILED(wait_sync_fence(tls, quick_sess, capture_done_event, &cur_fence))) {
            slot_pending = false;
            if (!sender_ptr->is_usb) {
                int peer_err = 0;
                bool ip_chg = false;
                if (s2_tcp_session_lost(sender_ptr->fd, sender_ptr->bound_ip, &peer_err, &ip_chg)) {
                    poc_log("[STREAM] break: TCP session lost on vi2 fence timeout (ip_chg=%d errno=%d)", ip_chg ? 1 : 0, peer_err);
                    mutexLock(&sender_ptr->mtx);
                    sender_ptr->error = true;
                    sender_ptr->stop  = true;
                    condvarWakeAll(&sender_ptr->cv);
                    condvarWakeAll(&sender_ptr->cv_space);
                    mutexUnlock(&sender_ptr->mtx);
                    break;
                }
            }
            fence_timeout_streak++;
            if (fence_timeout_streak >= 2) {
                poc_log("[STREAM] break: vi2 fence timeout streak=%d (~2s); reopening 0083+vi2", fence_timeout_streak);
                break;
            }
            svcSleepThread(50000000ULL);
            continue;
        }
        fence_timeout_streak = 0;

        PocVi2CaptureFrameInfo info = {0};
        poc_pack_vi2_get_frame_info(tls, vi2_target_id, cur_slot);
        rc = tipc_send(vi2_cap_sess);
        ipc_res = R_SUCCEEDED(rc) ? poc_parse_vi2_frame_info(tls, &info) : 0;
        if (R_FAILED(rc) || ipc_res != 0 || info.capture_result != 0) {
            slot_pending = false;
            if (!sender_ptr->is_usb) {
                int peer_err = 0;
                bool ip_chg = false;
                if (s2_tcp_session_lost(sender_ptr->fd, sender_ptr->bound_ip, &peer_err, &ip_chg)) {
                    poc_log("[STREAM] break: TCP session lost during vi2::0x93 (ip_chg=%d errno=%d)", ip_chg ? 1 : 0, peer_err);
                    mutexLock(&sender_ptr->mtx);
                    sender_ptr->error = true;
                    sender_ptr->stop  = true;
                    condvarWakeAll(&sender_ptr->cv);
                    condvarWakeAll(&sender_ptr->cv_space);
                    mutexUnlock(&sender_ptr->mtx);
                    break;
                }
            }
            vi2_err_streak++;
            if (vi2_err_streak >= 20) {
                poc_log("[STREAM] break: vi2::0x93 rc=0x%x ipc=0x%x cap_res=0x%x", rc, ipc_res, info.capture_result);
                break;
            }
            svcSleepThread(50000000ULL);
            continue;
        }
        vi2_err_streak = 0;

        if (R_SUCCEEDED(svcWaitSynchronizationSingle(release_event, 0))) {
            svcResetSignal(release_event);
            poc_pack_vi2_drain_release(tls, release_bitmap, 0x80u);
            tipc_send(vi2_cap_sess);
        }

        // 2a. Publish finished cur_slot directly to WAIT_SLOT (zero middleman copy!) before picking next_slot
        u64 post_tick = armGetSystemTick();
        u64 post_ns   = armTicksToNs(post_tick);
        hbl_pulling   = s2_is_hbl_pulling(post_tick);
        last_game     = atomic_load(&g_last_game_pkt_ns);
        h264_recent   = (last_game != 0 && post_ns >= last_game && (post_ns - last_game) < 80000000ULL);

        int reading_slot = -1;
        if (hbl_pulling && cap_bytes <= S2_NV12_MAX_BYTES) {
            /* Defer armDCacheFlush(surf_tmem_buf[cur_slot], cap_bytes) until WAIT_SLOT/PULL_NV12
             * actually pulls this frame so unpulled vi2 ticks never waste 3.3 MiB Core 3 flushes. */
            mutexLock(&g_nv12_mtx);
            g_nv12_src_ptr    = surf_tmem_buf[cur_slot];
            g_nv12_ready_slot = (int)cur_slot;
            g_nv12_bytes      = (u32)cap_bytes;
            g_nv12_width      = (u16)cap_w;
            g_nv12_height     = (u16)cap_h;
            g_nv12_stride     = y_stride;
            atomic_store(&g_nv12_ready, true);
            atomic_fetch_add(&g_nv12_seq, 1u);
            condvarWakeAll(&g_nv12_cv);
            reading_slot      = g_nv12_reading_slot;
            mutexUnlock(&g_nv12_mtx);
        } else {
            mutexLock(&g_nv12_mtx);
            atomic_store(&g_nv12_ready, false);
            g_nv12_src_ptr    = NULL;
            g_nv12_ready_slot = -1;
            g_nv12_bytes      = 0;
            reading_slot      = g_nv12_reading_slot;
            mutexUnlock(&g_nv12_mtx);
        }

        // 2b. Pick next_slot from {0,1,2} disjoint from both cur_slot and any active WAIT_SLOT reader
        u8 next_slot = (u8)((cur_slot + 1u) % S2_VI2_SLOTS);
        if ((int)next_slot == reading_slot) {
            next_slot = (u8)((cur_slot + 2u) % S2_VI2_SLOTS);
        }
        PocSyncFence next_fence = {0};
        {
            PocVi2CaptureRequest req = {0};
            req.surface_id      = surf_id[next_slot];
            req.target_buf_slot = next_slot;
            req.target_id       = vi2_target_id;
            poc_pack_vi2_queue_capture(tls, POC_VI2_FOURCC_TRA1, &req);
            rc = tipc_send(vi2_cap_sess);
            ipc_res = R_SUCCEEDED(rc) ? poc_parse_fence_reply(tls, &next_fence) : 0;
            if (R_FAILED(rc) || ipc_res != 0) {
                slot_pending = false;
                vi2_err_streak++;
                if (vi2_err_streak >= 20) {
                    poc_log("[STREAM] break: vi2::0x84(slot=%u) rc=0x%x ipc=0x%x", next_slot, rc, ipc_res);
                    break;
                }
                svcSleepThread(50000000ULL);
                continue;
            }
        }

        // Skip MJPEG encoding while hbl is pulling NV12 or H.264 is recent (< 80ms)
        if (hbl_pulling || h264_recent) {
            was_h264_suppressed = true;
            discard_stale_slot = true;
            need_full_refresh = true;
            cur_slot  = next_slot;
            cur_fence = next_fence;
            s2_flush_settings_if_due(false);
            continue;
        }

        // Drop the 1 stale pre-queued vi2 slot from before/during H.264 so closing a game never flashes a stale game frame
        if (discard_stale_slot) {
            discard_stale_slot = false;
            need_full_refresh = true;
            cur_slot  = next_slot;
            cur_fence = next_fence;
            continue;
        }

        if (was_h264_suppressed) {
            was_h264_suppressed = false;
            t_start        = armGetSystemTick();
            frames_enc     = 0;
            bytes_enc      = 0;
            bytes_enc_30   = 0;
            frames_drop    = 0;
            frames_drop_30 = 0;
        }

        // Backpressure: if async TCP sender already has an unsent frame waiting, skip encoding this tick
        // and count the skip in auto-Q so Wi-Fi 1080p tiles step down instead of silently stalling.
        mutexLock(&sender_ptr->mtx);
        bool sender_full = (sender_ptr->ready_slot >= 0);
        mutexUnlock(&sender_ptr->mtx);
        if (sender_full) {
            frames_drop++;
            frames_drop_30++;
            cur_slot  = next_slot;
            cur_fence = next_fence;
            continue;
        }

        int want_q = atomic_load(&g_jpeg_quality);
        bool want_720 = atomic_load(&g_mjpeg_720p);
        if (want_q != cur_q || want_720 != cur_720) {
            cur_q = want_q;
            cur_720 = want_720;
            configure_tile_grid(&pool, cap_w, cap_h, cur_720, &out_w, &out_h);
            nv12_jpeg_init(&jctx, cur_q);
            tile_hdr_len = nv12_jpeg_write_header(&jctx, pool.out_tile_w, pool.out_row_h[0], 0u, tile_hdr, sizeof(tile_hdr));
            sof_h_off = 0u;
            for (size_t k = 0; k + 7u < tile_hdr_len; k++) {
                if (tile_hdr[k] == 0xFFu && tile_hdr[k + 1u] == 0xC0u) {
                    sof_h_off = (u16)(k + 5u);
                    break;
                }
            }
            need_full_refresh = true;
        }

        bool do_full = need_full_refresh || (frames_since_full >= 90u);

        // 3. Hash all 48 tiles and encode only dirty ones (single-core 003a pass)
        pool.jctx       = &jctx;
        pool.y_plane    = surf_tmem_buf[cur_slot];
        pool.uv_plane   = surf_tmem_buf[cur_slot] + uv_offset;
        pool.force_full = do_full;
        flush_and_encode_tiles(&pool);

        // Advance pipeline state
        cur_slot  = next_slot;
        cur_fence = next_fence;

        u16 num_dirty = 0u;
        bool all_tiles_ok = true;
        size_t payload_len = 8u + tile_hdr_len; /* {num_tiles, hdr_len, sof_h_off, 0} + shared JPEG header */
        for (u32 tr = 0u; tr < S2_TILE_ROWS; tr++) {
            bool row_active = (pool.row_h[tr] > 0u && pool.row_mcu_end[tr] > pool.row_mcu_start[tr]);
            for (u32 tc = 0u; tc < S2_TILE_COLS; tc++) {
                u32 t = tr * S2_TILE_COLS + tc;
                if (pool.tile_len[t] > 0u) {
                    num_dirty++;
                    payload_len += sizeof(S2DeltaTileHdr) + pool.tile_len[t];
                } else if (do_full && row_active) {
                    all_tiles_ok = false;
                }
            }
        }
        bool packet_is_full = do_full && all_tiles_ok;
        s2_flush_settings_if_due(false);
        if (num_dirty == 0u || tile_hdr_len == 0u) {
            /* Screen unchanged: poll TCP peer & IP change for immediate teardown and advance keepalive counter */
            if (!sender_ptr->is_usb) {
                int peer_err = 0;
                bool ip_chg = false;
                if (s2_tcp_session_lost(sender_ptr->fd, sender_ptr->bound_ip, &peer_err, &ip_chg)) {
                    poc_log("[STREAM] break: TCP session lost while static (ip_chg=%d errno=%d)", ip_chg ? 1 : 0, peer_err);
                    mutexLock(&sender_ptr->mtx);
                    sender_ptr->error = true;
                    sender_ptr->stop  = true;
                    condvarWakeAll(&sender_ptr->cv);
                    condvarWakeAll(&sender_ptr->cv_space);
                    mutexUnlock(&sender_ptr->mtx);
                    break;
                }
            }
            if (num_dirty == 0u) {
                frames_since_full++;
            }
            continue;
        }
        if ((sizeof(S2StreamPacketHeader) + payload_len) > S2_SEND_BUF_SZ) {
            need_full_refresh = true;
            continue;
        }

        // 4. Hand Shared-Header 2D Dirty-Tile packet to async TCP/USB sender (never clobber an unsent H.264 packet!)
        bool enqueued = false;
        bool overwrote_unsent = false;
        mutexLock(&sender_ptr->mtx);
        u64 send_now_tick = armGetSystemTick();
        u64 send_now_ns   = armTicksToNs(send_now_tick);
        u64 send_last_g   = atomic_load(&g_last_game_pkt_ns);
        bool game_active  = (send_last_g != 0 && send_now_ns >= send_last_g && (send_now_ns - send_last_g) < 80000000ULL);
        bool hbl_active   = s2_is_hbl_pulling(send_now_tick);
        if (!game_active && !hbl_active && !(sender_ptr->ready_slot >= 0 && sender_ptr->ready_is_h264)) {
            int free_slot = (sender_ptr->sending_slot == 0) ? 1 : 0;
            if (sender_ptr->ready_slot >= 0) {
                frames_drop++;
                frames_drop_30++;
                overwrote_unsent = true;
            }
            u8* dst = sender_ptr->buf[free_slot];
            u32 active_mbps = s2_get_active_bitrate_mbps();
            u16 home_bit = atomic_load(&g_mjpeg_720p) ? 0x0040u : 0u;
            u16 usb_bit  = atomic_load(&g_usb_enabled) ? 0x0080u : 0u;
            S2StreamPacketHeader hdr;
            hdr.magic        = S2_MAGIC;
            hdr.codec        = S2_CODEC_TILE_DELTA;
            hdr.flags        = (u16)((packet_is_full ? 1u : 0u) | home_bit | usb_bit | ((active_mbps & 0xFFu) << 8));
            hdr.payload_len  = (u32)payload_len;
            hdr.width_height = (out_w << 16) | out_h;
            memcpy(dst, &hdr, sizeof(hdr));
            size_t off = sizeof(hdr);
            u16 meta[4] = { num_dirty, (u16)tile_hdr_len, sof_h_off, 0u };
            memcpy(dst + off, meta, sizeof(meta));
            off += sizeof(meta);
            memcpy(dst + off, tile_hdr, tile_hdr_len);
            off += tile_hdr_len;
            for (u32 tr = 0; tr < S2_TILE_ROWS; tr++) {
                for (u32 tc = 0; tc < S2_TILE_COLS; tc++) {
                    u32 t = tr * S2_TILE_COLS + tc;
                    if (pool.tile_len[t] == 0u) continue;
                    S2DeltaTileHdr th = {
                        (u16)(tc * pool.out_tile_w),
                        pool.out_row_y[tr],
                        pool.out_tile_w,
                        pool.out_row_h[tr],
                        (u32)pool.tile_len[t]
                    };
                    memcpy(dst + off, &th, sizeof(th));
                    off += sizeof(th);
                    memcpy(dst + off, pool.tile_buf[t], pool.tile_len[t]);
                    off += pool.tile_len[t];
                }
            }
            sender_ptr->len[free_slot] = off;
            sender_ptr->ready_slot     = free_slot;
            sender_ptr->ready_is_h264  = false;
            condvarWakeOne(&sender_ptr->cv);
            enqueued = true;
        }
        mutexUnlock(&sender_ptr->mtx);

        if (enqueued) {
            if (packet_is_full) {
                need_full_refresh = false;
                frames_since_full = 0u;
            } else {
                frames_since_full++;
                if (do_full || overwrote_unsent) {
                    need_full_refresh = true;
                }
            }
        } else {
            need_full_refresh = true;
        }

        frames_enc++;
        bytes_enc += payload_len;
        bytes_enc_30 += payload_len;
        if ((frames_enc % 30u) == 0) {
            if (atomic_load(&g_auto_quality)) {
                int aq = atomic_load(&g_jpeg_quality);
                if (sender_ptr->is_usb || sender_ptr->is_ethernet) {
                    if (frames_drop_30 >= 2u && aq > 50) {
                        aq -= 5;
                        if (aq < 50) aq = 50;
                        atomic_store(&g_jpeg_quality, aq);
                    } else if (frames_drop_30 == 0 && aq < 85) {
                        aq += 5;
                        if (aq > 85) aq = 85;
                        atomic_store(&g_jpeg_quality, aq);
                    }
                } else {
                    u64 avg30 = bytes_enc_30 / 30u;
                    int wifi_floor = cur_720 ? 35 : 25;
                    if ((frames_drop_30 >= 5u || avg30 > 100000u) && aq > wifi_floor) {
                        aq -= 10;
                        if (aq < wifi_floor) aq = wifi_floor;
                        atomic_store(&g_jpeg_quality, aq);
                    } else if ((frames_drop_30 >= 2u || avg30 > 75000u) && aq > wifi_floor) {
                        aq -= 5;
                        if (aq < wifi_floor) aq = wifi_floor;
                        atomic_store(&g_jpeg_quality, aq);
                    } else if (frames_drop_30 == 0 && avg30 < 52000u && aq < 75) {
                        aq += 5;
                        if (aq > 75) aq = 75;
                        atomic_store(&g_jpeg_quality, aq);
                    }
                }
            }
            frames_drop_30 = 0;
            bytes_enc_30   = 0;
        }
        if ((frames_enc % 180u) == 0) {
            u64 now = armGetSystemTick();
            double secs = (double)(now - t_start) / (double)tick_freq;
            double fps  = (secs > 0.001) ? (180.0 / secs) : 0.0;
            poc_log("[STREAM] %ux%u TILES Q=%d(auto=%d) enc_fps=%.1f drop=%lu avg_pkt=%lu B total=%lu",
                    cap_w, cap_h, cur_q, atomic_load(&g_auto_quality) ? 1 : 0, fps,
                    (unsigned long)frames_drop,
                    (unsigned long)(bytes_enc / 180u), (unsigned long)frames_enc);
            bytes_enc   = 0;
            frames_drop = 0;
            t_start     = now;
        }
    }

    poc_log("[STREAM] client disconnected after %lu frames; tearing down", (unsigned long)frames_enc);

cleanup:
    atomic_store(&g_nv12_cap_w, S2_CAP_W);
    atomic_store(&g_nv12_cap_h, S2_CAP_H);
    mutexLock(&g_nv12_mtx);
    atomic_store(&g_nv12_ready, false);
    g_nv12_src_ptr    = NULL;
    g_nv12_ready_slot = -1;
    g_nv12_bytes      = 0;
    condvarWakeAll(&g_nv12_cv);
    while (g_nv12_reading_slot >= 0) {
        condvarWaitTimeout(&g_nv12_read_done_cv, &g_nv12_mtx, 50000000ULL);
    }
    mutexUnlock(&g_nv12_mtx);

    if (vi2_cap_sess != INVALID_HANDLE && stream_reg) {
        poc_pack_cmd_u64(tls, 0x80, POC_VI2_FOURCC_TRA1);
        Result frc = tipc_send(vi2_cap_sess);
        PocSyncFence flush_fence = {0};
        u32 fipc = R_SUCCEEDED(frc) ? poc_parse_fence_reply(tls, &flush_fence) : 0;
        if (R_SUCCEEDED(frc) && fipc == 0 && flush_fence.syncpt_id_inv != 0 &&
            quick_sess != INVALID_HANDLE && capture_done_event != INVALID_HANDLE) {
            wait_sync_fence(tls, quick_sess, capture_done_event, &flush_fence);
        }
        poc_pack_cmd_u64(tls, 0x76, POC_VI2_FOURCC_TRA1);
        tipc_send(vi2_cap_sess);
    }
    if (vi2_cap_sess != INVALID_HANDLE && target_reg) {
        poc_pack_cmd_u64(tls, 0x8a, vi2_target_id);
        tipc_send(vi2_cap_sess);
    }
    close_raw_handle(&release_event, "s_release_event");
    close_tipc_handle(&vi2_cap_sess, "s_vi2_cap_sess");

    if (user_sess != INVALID_HANDLE) {
        for (int i = (int)S2_VI2_SLOTS - 1; i >= 0; i--) {
            if (surf_id[i] != 0) {
                poc_pack_cmd_u32(tls, 0x33c, surf_id[i]);
                tipc_send(user_sess);
            }
        }
        if (cap_sess_opened) {
            poc_pack_cmd0(tls, 0x333);
            tipc_send(user_sess);
        }
        for (int i = (int)S2_VI2_SLOTS - 1; i >= 0; i--) {
            if (mempool_id[i] != 0) {
                poc_pack_cmd_u32(tls, 0x80, mempool_id[i]);
                tipc_send(user_sess);
            }
        }
    }

    close_raw_handle(&capture_done_event, "s_cap_event");
    close_tipc_handle(&quick_sess,        "s_quick_sess");
    close_tipc_handle(&user_sess,         "s_user_sess");
    close_tipc_handle(&gsv_t_root,        "s_gsv_t_root");
    for (int i = (int)S2_VI2_SLOTS - 1; i >= 0; i--) {
        close_raw_handle(&tmem_surf[i], "s_tmem_surf");
    }
    close_raw_handle(&tmem_user,          "s_tmem_user");

    for (u32 t = 0; t < S2_NUM_TILES; t++) free(pool.tile_buf[t]);
    free(release_bitmap);
    for (int i = (int)S2_VI2_SLOTS - 1; i >= 0; i--) {
        free_tmem_buffer_safe(&surf_tmem_buf[i], "s_surf_tmem_buf");
    }
    free_tmem_buffer_safe(&user_tmem_buf,    "s_user_tmem_buf");
}

static void stream_home_mjpeg(int client_fd, bool is_usb, u32 bound_ip) {
    /* Signal TCP precedence and stop any active USB session BEFORE waiting on g_stream_session_mtx,
     * preventing a USB-C -> Wi-Fi switch deadlock where USB holds the session lock forever. */
    if (!is_usb) {
        atomic_store(&g_tcp_viewer_active, true);
        s2_usb_stop_session();
    }
    mutexLock(&g_stream_session_mtx);
    u32 usb_gen = 0u;
    if (is_usb && (atomic_load(&g_tcp_viewer_active) ||
                   !s2_usb_get_streaming_gen(&usb_gen) ||
                   !atomic_load(&g_usb_want_video))) {
        mutexUnlock(&g_stream_session_mtx);
        return;
    }
    AsyncSender sender;
    memset(&sender, 0, sizeof(sender));
    mutexInit(&sender.mtx);
    condvarInit(&sender.cv);
    condvarInit(&sender.cv_space);
    sender.fd           = client_fd;
    sender.bound_ip     = bound_ip;
    sender.is_usb       = is_usb;
    sender.is_ethernet  = is_usb ? false : s2_query_is_ethernet();
    sender.usb_gen      = usb_gen;
    sender.ready_slot   = -1;
    sender.sending_slot = -1;
    for (int i = 0; i < 2; i++) sender.buf[i] = (u8*)aligned_alloc(0x1000, S2_SEND_BUF_SZ);
    if (!sender.buf[0] || !sender.buf[1]) {
        for (int i = 0; i < 2; i++) free(sender.buf[i]);
        if (!is_usb) atomic_store(&g_tcp_viewer_active, false);
        mutexUnlock(&g_stream_session_mtx);
        return;
    }

    Thread send_thr;
    if (!s2_spawn_thread(&send_thr, async_sender_main, &sender, 0x10000, 0x2e, -2)) {
        for (int i = 0; i < 2; i++) free(sender.buf[i]);
        if (!is_usb) atomic_store(&g_tcp_viewer_active, false);
        mutexUnlock(&g_stream_session_mtx);
        return;
    }

    // Apply the saved bitrate for all transports; s2_wifi_note_wait() handles dynamic stepdown on Wi-Fi congestion.
    {
        u32 saved_mbps = atomic_load(&g_h264_saved_mbps);
        if (!is_usb) {
            poc_log("[STREAM] TCP transport=%s (saved=%uM active=%uM)",
                    sender.is_ethernet ? "Ethernet" : "Wi-Fi", saved_mbps, saved_mbps);
        }
        s2_wifi_reset_stepdown();
        s2_set_bitrate_mbps_transient(saved_mbps);
    }

    // Publish active sender to kaiHEN IPC relay so games (subsdk9) & NROs (hbl) share this stream!
    mutexLock(&g_active_sender_mtx);
    g_active_sender = &sender;
    atomic_store(&g_viewer_active, 1u);
    mutexUnlock(&g_active_sender_mtx);

    while (atomic_load(&g_running) && (!is_usb || s2_usb_is_streaming_gen(sender.usb_gen))) {
        mutexLock(&sender.mtx);
        bool send_err = sender.error;
        mutexUnlock(&sender.mtx);
        if (send_err) break;
        if (!is_usb) {
            int peer_err = 0;
            bool ip_chg = false;
            if (s2_tcp_session_lost(client_fd, bound_ip, &peer_err, &ip_chg)) {
                poc_log("[STREAM] TCP session lost before vi2 pass (ip_chg=%d errno=%d)", ip_chg ? 1 : 0, peer_err);
                break;
            }
        }

        stream_vi2_mjpeg_pass(&sender);

        mutexLock(&sender.mtx);
        send_err = sender.error;
        mutexUnlock(&sender.mtx);
        if (send_err || !atomic_load(&g_running) || (is_usb && !s2_usb_is_streaming_gen(sender.usb_gen))) break;
        if (!is_usb) {
            int peer_err = 0;
            bool ip_chg = false;
            if (s2_tcp_session_lost(client_fd, bound_ip, &peer_err, &ip_chg)) {
                poc_log("[STREAM] TCP session lost after vi2 pass (ip_chg=%d errno=%d)", ip_chg ? 1 : 0, peer_err);
                break;
            }
        }
        s2_sleep_ms(200u);
    }

    // Signal stop and wake any relay waiter in s2_relay_enqueue_h264() BEFORE locking g_active_sender_mtx,
    // so a stalled TCP viewer cannot block teardown (and all other relay clients) for up to 2s.
    mutexLock(&sender.mtx);
    sender.stop = true;
    condvarWakeAll(&sender.cv);
    condvarWakeAll(&sender.cv_space);
    mutexUnlock(&sender.mtx);
    if (!is_usb && client_fd >= 0) {
        shutdown(client_fd, SHUT_RDWR);
    }

    // Unpublish active sender BEFORE joining send_thr or freeing sender.buf!
    mutexLock(&g_active_sender_mtx);
    atomic_store(&g_viewer_active, 0u);
    if (!is_usb) atomic_store(&g_tcp_viewer_active, false);
    g_active_sender = NULL;
    mutexUnlock(&g_active_sender_mtx);

    threadWaitForExit(&send_thr);
    threadClose(&send_thr);
    for (int i = 0; i < 2; i++) free(sender.buf[i]);
    mutexUnlock(&g_stream_session_mtx);
}

static void usb_audio_thread_main(void* arg) {
    (void)arg;
    u8* pcm_buf = (u8*)aligned_alloc(0x1000, S2_USB_AUDIO_BUF_SZ);
    if (!pcm_buf) return;

    while (atomic_load(&g_running)) {
        if (!s2_usb_is_streaming() || !atomic_load(&g_usb_want_audio)) {
            svcSleepThread(50000000ULL);
            continue;
        }
        S2AudioSession sess;
        if (R_FAILED(s2_scoop_try_open(&sess))) {
            s2_sleep_ms(500u);
            continue;
        }
        u32 my_gen = s2_usb_get_gen();
        bool sess_open = true;
        u64 idle_stall_start_ns = 0ULL;
        u64 last_reopen_ns = 0ULL;
        bool reopened_for_stall = false;
        poc_log("[USB-AUDIO] ScoopVideo opened; streaming 48kHz stereo PCM over EP1_IN (gen=%u)", my_gen);
        while (atomic_load(&g_running) && s2_usb_is_streaming_gen(my_gen) &&
               atomic_load(&g_usb_want_audio)) {
            if (sess.has_ev) eventWait(&sess.ev, 20000000ULL);
            else svcSleepThread(10000000ULL);
            if (!atomic_load(&g_running) || !s2_usb_is_streaming_gen(my_gen)) break;

            bool ring_err = false;
            bool is_idle = false;
            size_t got = s2_audio_read_pcm(&sess, pcm_buf + sizeof(S2AudioPacketHeader), 1920u, &ring_err, &is_idle);
            if (ring_err) break;
            if (got == 0u) {
                if (is_idle) {
                    u64 now_ns = armTicksToNs(armGetSystemTick());
                    if (idle_stall_start_ns == 0ULL) {
                        idle_stall_start_ns = now_ns;
                    } else if (!reopened_for_stall &&
                               now_ns >= idle_stall_start_ns &&
                               (now_ns - idle_stall_start_ns) >= 3000000000ULL &&
                               (last_reopen_ns == 0ULL || (now_ns >= last_reopen_ns && (now_ns - last_reopen_ns) >= 5000000000ULL))) {
                        poc_log("[USB-AUDIO] ScoopVideo idle_flag stalled >=3s; reopening in-place");
                        s2_scoop_close(&sess);
                        sess_open = false;
                        if (R_FAILED(s2_scoop_try_open(&sess))) {
                            break;
                        }
                        sess_open = true;
                        reopened_for_stall = true;
                        last_reopen_ns = now_ns;
                        idle_stall_start_ns = 0ULL;
                    }
                } else {
                    idle_stall_start_ns = 0ULL;
                }
                continue;
            }
            idle_stall_start_ns = 0ULL;
            reopened_for_stall = false;
            S2AudioPacketHeader ahdr = { S2_AUDIO_MAGIC, (u32)got };
            memcpy(pcm_buf, &ahdr, sizeof(ahdr));
            if (!s2_usb_send_packet(pcm_buf, (u32)(sizeof(ahdr) + got), my_gen)) {
                s2_usb_stop_session_if_gen(my_gen);
                break;
            }
        }
        if (sess_open) {
            s2_scoop_close(&sess);
        }
        poc_log("[USB-AUDIO] ScoopVideo closed");
    }
    free(pcm_buf);
}

static void usb_session_thread_main(void* arg) {
    (void)arg;
    while (atomic_load(&g_running)) {
        if (!s2_usb_is_streaming() || !atomic_load(&g_usb_want_video)) {
            svcSleepThread(30000000ULL);
            continue;
        }
        poc_log("[USB] starting unified S2ST session over USB-C");
        stream_home_mjpeg(-1, true, 0u);
        poc_log("[USB] unified S2ST session ended");
        svcSleepThread(50000000ULL);
    }
}

static void usb_ctrl_thread_main(void* arg) {
    (void)arg;
    u8* rx_buf = (u8*)aligned_alloc(0x1000, S2_USB_CTRL_BUF_SZ);
    if (!rx_buf) {
        poc_log("[USB] rx_buf OOM");
        return;
    }

    u32  rx_urb_id = 0;
    int  rx_err_streak = 0;
    int  state_err_streak = 0;

    while (atomic_load(&g_running)) {
        s2_flush_settings_if_due(false);
        if (!atomic_load(&g_usb_enabled) || atomic_load(&g_usb_paused) || atomic_load(&g_tcp_viewer_active)) {
            rx_err_streak = 0;
            state_err_streak = 0;
            s2_usb_stop_session();
            s2_usb_rx_cancel_drain();
            if (g_usb_dev.active) {
                s2_usb_dev_close(&g_usb_dev);
                atomic_store(&g_usb_dev_is_open, false);
                atomic_store(&g_usb_last_state, 0u);
                poc_log("[USB] usb:ds released (%s)",
                        atomic_load(&g_usb_paused) ? "auto-paused for MTP NRO" :
                        atomic_load(&g_tcp_viewer_active) ? "active Wi-Fi/LAN stream" : "Wi-Fi Only mode");
            }
            svcSleepThread(50000000ULL);
            continue;
        }

        if (!g_usb_dev.active) {
            atomic_store(&g_usb_dev_is_open, true);
            Result rc = s2_usb_dev_open(&g_usb_dev);
            if (R_FAILED(rc)) {
                atomic_store(&g_usb_dev_is_open, false);
                poc_log("[USB] usb:ds open failed rc=0x%x", rc);
                s2_sleep_ms(2000u);
                continue;
            }
            if (!atomic_load(&g_usb_enabled) || atomic_load(&g_usb_paused) || atomic_load(&g_tcp_viewer_active)) {
                s2_usb_dev_close(&g_usb_dev);
                atomic_store(&g_usb_dev_is_open, false);
                atomic_store(&g_usb_last_state, 0u);
                continue;
            }
            state_err_streak = 0;
            rx_err_streak = 0;
            poc_log("[USB] usb:ds active (VID=1209 PID=BEEB, USB 2.0/3.0 SuperSpeed)");
        }

        UsbState st = UsbState_Detached;
        UsbDeviceSpeed sp = UsbDeviceSpeed_None;
        Result st_rc = usbDsGetState(&st);
        if (R_FAILED(st_rc)) {
            state_err_streak++;
            if (state_err_streak >= 5) {
                poc_log("[USB] usbDsGetState failed %d times (rc=0x%x); reopening usb:ds", state_err_streak, st_rc);
                s2_usb_stop_session();
                s2_usb_rx_cancel_drain();
                s2_usb_dev_close(&g_usb_dev);
                atomic_store(&g_usb_dev_is_open, false);
                atomic_store(&g_usb_last_state, 0u);
                state_err_streak = 0;
                rx_err_streak = 0;
                s2_sleep_ms(500u);
                continue;
            }
            svcSleepThread(50000000ULL);
            continue;
        }
        state_err_streak = 0;
        (void)usbDsGetSpeed(&sp);
        atomic_store(&g_usb_last_state, (u32)st);

        if (st != UsbState_Configured) {
            rx_err_streak = 0;
            if (s2_usb_stop_session()) {
                poc_log("[USB] host detached; stopping USB stream");
            }
            s2_usb_rx_cancel_drain();
            svcSleepThread(50000000ULL);
            continue;
        }

        if (!s2_usb_rx_is_posted()) {
            memset(rx_buf, 0, sizeof(S2UsbCtrlPacket));
            Result prc = s2_usb_rx_post(rx_buf, S2_USB_CTRL_BUF_SZ, &rx_urb_id);
            if (R_SUCCEEDED(prc)) {
                rx_err_streak = 0;
            } else {
                rx_err_streak++;
                if (rx_err_streak >= 25) {
                    poc_log("[USB] ep_out post_async failed %d times (last rc=0x%x); reopening usb:ds",
                            rx_err_streak, prc);
                    s2_usb_stop_session();
                    s2_usb_rx_cancel_drain();
                    s2_usb_dev_close(&g_usb_dev);
                    atomic_store(&g_usb_dev_is_open, false);
                    atomic_store(&g_usb_last_state, 0u);
                    rx_err_streak = 0;
                    s2_sleep_ms(500u);
                    continue;
                }
                svcSleepThread(20000000ULL);
                continue;
            }
        }

        if (s2_usb_rx_is_posted() && R_SUCCEEDED(eventWait(&g_usb_dev.ep_out.completion_event, 50000000ULL))) {
            u32 xfer_sz = 0;
            if (s2_usb_rx_complete(rx_urb_id, &xfer_sz)) {
                if (xfer_sz >= sizeof(S2UsbCtrlPacket)) {
                    armDCacheFlush(rx_buf, sizeof(S2UsbCtrlPacket));
                    S2UsbCtrlPacket pkt;
                    memcpy(&pkt, rx_buf, sizeof(pkt));

                    if (pkt.magic == S2_USB_CMD_START) {
                        u32 flags = pkt.arg ? pkt.arg : (S2_USB_FLAG_VIDEO | S2_USB_FLAG_AUDIO);
                        u32 new_gen = s2_usb_restart_session((flags & S2_USB_FLAG_VIDEO) != 0u,
                                                             (flags & S2_USB_FLAG_AUDIO) != 0u);
                        poc_log("[USB] STRT flags=0x%x speed=%u gen=%u", flags, (u32)sp, new_gen);
                    } else if (pkt.magic == S2_USB_CMD_STOP) {
                        s2_usb_stop_session();
                        poc_log("[USB] STOP received");
                    } else if (pkt.magic == S2_USB_CMD_RES) {
                        bool want_720 = (pkt.arg <= 720u);
                        mutexLock(&g_settings_mtx);
                        atomic_store(&g_mjpeg_720p, want_720);
                        s2_mark_settings_dirty();
                        mutexUnlock(&g_settings_mtx);
                        poc_log("[USB] set Home tiles res=%s", want_720 ? "720p" : "1080p");
                    } else if (pkt.magic == S2_USB_CMD_BRAT) {
                        u32 mbps = pkt.arg;
                        if (mbps < 2u)   mbps = 2u;
                        if (mbps > 100u) mbps = 100u;
                        mutexLock(&g_settings_mtx);
                        s2_wifi_reset_stepdown();
                        u32 gen = s2_set_bitrate_mbps(mbps);
                        s2_mark_settings_dirty();
                        mutexUnlock(&g_settings_mtx);
                        poc_log("[USB] set H264 bitrate=%u Mbps (gen=%u)", mbps, gen);
                    }
                }
            }
        }
    }

    s2_usb_stop_session();
    s2_usb_rx_cancel_drain();
    s2_usb_dev_close(&g_usb_dev);
    atomic_store(&g_usb_dev_is_open, false);
    atomic_store(&g_usb_last_state, 0u);
    free(rx_buf);
}

static void audio_thread_main(void* arg) {
    (void)arg;
    u8* pcm_buf = (u8*)malloc(sizeof(S2AudioPacketHeader) + 1920u * S2_AUDIO_FRAME_BYTES);
    if (!pcm_buf) {
        poc_log("[AUDIO] pcm_buf OOM");
        return;
    }

    while (atomic_load(&g_running)) {
        u32 bound_ip = s2_query_current_ip_cached();
        int srv = open_listen_socket(S2_AUDIO_PORT, 2);
        if (srv < 0) {
            s2_sleep_ms(1000u);
            continue;
        }
        mutexLock(&g_srv_fd_mtx);
        g_audio_srv_fd = srv;
        mutexUnlock(&g_srv_fd_mtx);
        poc_log("[AUDIO] SW2A 48kHz stereo PCM server listening on :%u", S2_AUDIO_PORT);

        int err_streak = 0;
        while (atomic_load(&g_running)) {
            bool rebind = false;
            int cli = s2_accept_with_ip_watch(srv, bound_ip, &rebind, NULL);
            if (cli < 0) {
                if (!atomic_load(&g_running)) break;
                if (rebind) break;
                err_streak++;
                if (err_streak >= 5) break;
                s2_sleep_ms(100u);
                continue;
            }
            err_streak = 0;

            mutexLock(&g_srv_fd_mtx);
            if (!atomic_load(&g_running)) {
                close(cli);
                mutexUnlock(&g_srv_fd_mtx);
                break;
            }
            g_audio_cli_fd = cli;
            mutexUnlock(&g_srv_fd_mtx);

            int nodelay = 1;
            setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
            int sndbuf = 0x20000;
            setsockopt(cli, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
            struct timeval sndto = { .tv_sec = 5, .tv_usec = 0 };
            setsockopt(cli, SOL_SOCKET, SO_SNDTIMEO, &sndto, sizeof(sndto));

            S2AudioSession sess;
            Result arc = s2_scoop_try_open(&sess);
            for (int w = 0; w < 15 && arc == MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized) &&
                 atomic_load(&g_running); w++) {
                s2_sleep_ms(20u);
                arc = s2_scoop_try_open(&sess);
            }
            if (R_FAILED(arc)) {
                poc_log("[AUDIO] ScoopVideo open failed rc=0x%x", arc);
                mutexLock(&g_srv_fd_mtx);
                g_audio_cli_fd = -1;
                close(cli);
                mutexUnlock(&g_srv_fd_mtx);
                s2_sleep_ms(500u);
                continue;
            }
            bool sess_open = true;
            bool is_eth = s2_query_is_ethernet();
            const size_t pcm_cap = 1920u * S2_AUDIO_FRAME_BYTES;
            /* Batch 20 ms (960 frames = 3840 B) on Wi-Fi to halve TCP packet overhead; keep 10 ms on Ethernet. */
            const size_t batch_target = is_eth ? 1u : (960u * S2_AUDIO_FRAME_BYTES);
            size_t acc_bytes = 0u;
            u64 batch_start_ns = 0ULL;
            u64 idle_stall_start_ns = 0ULL;
            u64 last_reopen_ns = 0ULL;
            bool reopened_for_stall = false;
            u32 active_ticks = 0u;
            bool ip_changed = false;
            poc_log("[AUDIO] client connected (%s, batch=%zu B); streaming 48kHz stereo PCM",
                    is_eth ? "Ethernet" : "Wi-Fi", batch_target);

            while (atomic_load(&g_running)) {
                if (sess.has_ev) {
                    eventWait(&sess.ev, 20000000ULL);
                } else {
                    svcSleepThread(10000000ULL);
                }
                if (!atomic_load(&g_running)) break;

                u32 max_f = (u32)((pcm_cap - acc_bytes) / S2_AUDIO_FRAME_BYTES);
                if (max_f == 0u) max_f = 1u;
                bool ring_err = false;
                bool is_idle = false;
                size_t got = s2_audio_read_pcm(&sess, pcm_buf + sizeof(S2AudioPacketHeader) + acc_bytes,
                                               max_f, &ring_err, &is_idle);
                if (ring_err) {
                    poc_log("[AUDIO] ring index error; restarting session");
                    break;
                }

                u64 now_ns = armTicksToNs(armGetSystemTick());
                if (got > 0u) {
                    if (acc_bytes == 0u) batch_start_ns = now_ns;
                    acc_bytes += got;
                    idle_stall_start_ns = 0ULL;
                    reopened_for_stall = false;
                    active_ticks++;
                    if ((active_ticks % 50u) == 0u && bound_ip != 0u &&
                        s2_query_current_ip_cached() != bound_ip) {
                        ip_changed = true;
                        poc_log("[AUDIO] network IP changed during audio stream; closing session");
                        break;
                    }
                    if (acc_bytes < batch_target &&
                        now_ns >= batch_start_ns && (now_ns - batch_start_ns) < 25000000ULL) {
                        continue;
                    }
                } else if (acc_bytes == 0u) {
                    int peer_err = 0;
                    if (s2_tcp_session_lost(cli, bound_ip, &peer_err, &ip_changed)) {
                        poc_log("[AUDIO] TCP session lost while silent (ip_chg=%d errno=%d)",
                                ip_changed ? 1 : 0, peer_err);
                        break;
                    }
                    if (is_idle) {
                        if (idle_stall_start_ns == 0ULL) {
                            idle_stall_start_ns = now_ns;
                        } else if (!reopened_for_stall &&
                                   now_ns >= idle_stall_start_ns &&
                                   (now_ns - idle_stall_start_ns) >= 3000000000ULL &&
                                   (last_reopen_ns == 0ULL || (now_ns >= last_reopen_ns && (now_ns - last_reopen_ns) >= 5000000000ULL))) {
                            poc_log("[AUDIO] ScoopVideo idle_flag stalled >=3s; reopening in-place");
                            s2_scoop_close(&sess);
                            sess_open = false;
                            if (R_FAILED(s2_scoop_try_open(&sess))) {
                                break;
                            }
                            sess_open = true;
                            reopened_for_stall = true;
                            last_reopen_ns = now_ns;
                            idle_stall_start_ns = 0ULL;
                        }
                    } else {
                        idle_stall_start_ns = 0ULL;
                    }
                    continue;
                }

                S2AudioPacketHeader ahdr = { S2_AUDIO_MAGIC, (u32)acc_bytes };
                memcpy(pcm_buf, &ahdr, sizeof(ahdr));
                bool sent_ok = tcp_send_all(cli, pcm_buf, sizeof(ahdr) + acc_bytes);
                acc_bytes = 0u;
                if (!sent_ok) {
                    break;
                }
            }

            if (sess_open) {
                s2_scoop_close(&sess);
            }
            mutexLock(&g_srv_fd_mtx);
            g_audio_cli_fd = -1;
            close(cli);
            mutexUnlock(&g_srv_fd_mtx);
            poc_log("[AUDIO] client disconnected; ScoopVideo closed");
            if (ip_changed || (bound_ip != 0u && s2_query_current_ip_cached() != bound_ip)) {
                poc_log("[AUDIO] network changed; rebinding :%u", S2_AUDIO_PORT);
                break;
            }
        }

        mutexLock(&g_srv_fd_mtx);
        g_audio_srv_fd = -1;
        close(srv);
        mutexUnlock(&g_srv_fd_mtx);
        s2_sleep_ms(1000u);
    }

    free(pcm_buf);
}

static void run_stream_server(void) {
    // Raise main thread from NPDM default 0x3a (58) to unified video stream priority 0x30 (48)
    // (003a KAC allowed range: [0x18..0x3f]; hierarchy: audio 0x2a > Ultrahand 0x2c > relay/sender 0x2e > ctrl/usb_ctrl/video 0x30).
    Result prio_rc = svcSetThreadPriority(CUR_THREAD_HANDLE, 0x30);
    if (R_FAILED(prio_rc)) {
        poc_log("[NET] svcSetThreadPriority(0x30) rc=0x%x", prio_rc);
    }

    static const SocketInitConfig kSockCfg = {
        .tcp_tx_buf_size     = 0x40000,
        .tcp_rx_buf_size     = 0x10000,
        .tcp_tx_buf_max_size = 0x80000,
        .tcp_rx_buf_max_size = 0x20000,
        .udp_tx_buf_size     = 0x2400,
        .udp_rx_buf_size     = 0xA500,
        .sb_efficiency       = 2,
        .num_bsd_sessions    = 4,
        .bsd_service_type    = BsdServiceType_Auto,
    };

    Result src = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    for (u32 attempt = 0; attempt < 30u && atomic_load(&g_running); attempt++) {
        src = socketInitialize(&kSockCfg);
        if (R_SUCCEEDED(src)) break;
        poc_log("[NET] socketInitialize attempt %u rc=0x%x; retrying", attempt + 1u, src);
        s2_sleep_ms(500u);
    }
    if (R_FAILED(src) || !atomic_load(&g_running)) {
        if (R_SUCCEEDED(src)) socketExit();
        poc_log("[NET] socketInitialize failed/aborted rc=0x%x", src);
        return;
    }

    mutexLock(&g_nifm_mtx);
    if (R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
        u32 ip = 0;
        NifmInternetConnectionType conn_type = NifmInternetConnectionType_WiFi;
        u32 wifi_str = 0;
        NifmInternetConnectionStatus conn_st = NifmInternetConnectionStatus_ConnectingUnknown1;
        bool is_eth = R_SUCCEEDED(nifmGetInternetConnectionStatus(&conn_type, &wifi_str, &conn_st)) &&
                      (conn_type == NifmInternetConnectionType_Ethernet);
        if (R_SUCCEEDED(nifmGetCurrentIpAddress(&ip))) {
            poc_log("[NET] Switch 2 IP = %u.%u.%u.%u (%s, ctrl :%u, stream :%u, audio :%u)",
                    (ip >> 0) & 0xff, (ip >> 8) & 0xff, (ip >> 16) & 0xff, (ip >> 24) & 0xff,
                    is_eth ? "Ethernet" : "Wi-Fi",
                    S2_CTRL_PORT, S2_STREAM_PORT, S2_AUDIO_PORT);
        }
        nifmExit();
    }
    mutexUnlock(&g_nifm_mtx);

    Thread ctrl_thr;
    bool ctrl_started = s2_spawn_thread(&ctrl_thr, ctrl_thread_main, NULL, 0x10000, 0x30, -2);

    Thread audio_thr;
    bool audio_started = s2_spawn_thread(&audio_thr, audio_thread_main, NULL, 0x10000, 0x2a, -2);

    Thread usb_ctrl_thr, usb_sess_thr, usb_aud_thr;
    bool usb_ctrl_started = s2_spawn_thread(&usb_ctrl_thr, usb_ctrl_thread_main, NULL, 0x8000, 0x30, -2);
    bool usb_sess_started = s2_spawn_thread(&usb_sess_thr, usb_session_thread_main, NULL, 0x10000, 0x30, -2);
    bool usb_aud_started  = s2_spawn_thread(&usb_aud_thr, usb_audio_thread_main, NULL, 0x10000, 0x2a, -2);

    while (atomic_load(&g_running)) {
        u32 bound_ip = s2_query_current_ip_cached();
        int srv = open_listen_socket(S2_STREAM_PORT, 2);
        if (srv < 0) {
            s2_sleep_ms(1000u);
            continue;
        }
        mutexLock(&g_srv_fd_mtx);
        g_stream_srv_fd = srv;
        mutexUnlock(&g_srv_fd_mtx);
        poc_log("[STREAM] S2ST unified streamer (Home MJPEG + Game H.264 relay) listening on :%u", S2_STREAM_PORT);

        int err_streak = 0;
        while (atomic_load(&g_running)) {
            bool rebind = false;
            u32 new_ip = bound_ip;
            int cli = s2_accept_with_ip_watch(srv, bound_ip, &rebind, &new_ip);
            if (cli < 0) {
                if (!atomic_load(&g_running)) break;
                if (rebind) {
                    poc_log("[STREAM] network changed (%u.%u.%u.%u); rebinding :%u",
                            (new_ip >> 0) & 0xff, (new_ip >> 8) & 0xff,
                            (new_ip >> 16) & 0xff, (new_ip >> 24) & 0xff, S2_STREAM_PORT);
                    break;
                }
                err_streak++;
                if (err_streak >= 5) {
                    poc_log("[STREAM] accept() failed %d times (errno=%d); rebinding :%u", err_streak, errno, S2_STREAM_PORT);
                    break;
                }
                s2_sleep_ms(100u);
                continue;
            }
            err_streak = 0;

            mutexLock(&g_srv_fd_mtx);
            if (!atomic_load(&g_running)) {
                close(cli);
                mutexUnlock(&g_srv_fd_mtx);
                break;
            }
            g_stream_cli_fd = cli;
            mutexUnlock(&g_srv_fd_mtx);

            int nodelay = 1;
            setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
            int sndbuf = s2_query_is_ethernet() ? 0x80000 : 0x40000;
            setsockopt(cli, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
            struct timeval sndto = { .tv_sec = 5, .tv_usec = 0 };
            setsockopt(cli, SOL_SOCKET, SO_SNDTIMEO, &sndto, sizeof(sndto));

            stream_home_mjpeg(cli, false, bound_ip);
            mutexLock(&g_srv_fd_mtx);
            g_stream_cli_fd = -1;
            close(cli);
            mutexUnlock(&g_srv_fd_mtx);
            if (bound_ip != 0u && s2_query_current_ip_cached() != bound_ip) {
                poc_log("[STREAM] network changed during session; rebinding :%u", S2_STREAM_PORT);
                break;
            }
        }

        mutexLock(&g_srv_fd_mtx);
        g_stream_srv_fd = -1;
        close(srv);
        mutexUnlock(&g_srv_fd_mtx);
        s2_sleep_ms(1000u);
    }

    s2_usb_stop_session();
    if (usb_aud_started)  { threadWaitForExit(&usb_aud_thr);  threadClose(&usb_aud_thr);  }
    if (usb_sess_started) { threadWaitForExit(&usb_sess_thr); threadClose(&usb_sess_thr); }
    if (usb_ctrl_started) { threadWaitForExit(&usb_ctrl_thr); threadClose(&usb_ctrl_thr); }
    if (audio_started) {
        threadWaitForExit(&audio_thr);
        threadClose(&audio_thr);
    }
    if (ctrl_started) {
        threadWaitForExit(&ctrl_thr);
        threadClose(&ctrl_thr);
    }
    socketExit();
}

int main(void) {
    Handle ready = INVALID_HANDLE;
    Handle control_sess = INVALID_HANDLE;
    Result rc = pluginRuntimeInitializeWithService(&ready, &control_sess);
    if (R_FAILED(rc)) return (int)rc;

    mutexInit(&g_log_mtx);
    mutexInit(&g_settings_mtx);
    mutexInit(&g_nifm_mtx);
    mutexInit(&g_srv_fd_mtx);
    mutexInit(&g_active_sender_mtx);
    mutexInit(&g_stream_session_mtx);
    mutexInit(&g_usb_tx_mtx);
    mutexInit(&g_usb_rx_mtx);
    mutexInit(&g_nv12_mtx);
    condvarInit(&g_nv12_cv);
    condvarInit(&g_nv12_read_done_cv);

    /* Signal ready_event BEFORE any blocking FS/INI/TMEM work so bootstrap/PluginLauncher
     * publishes "OunceDVR" in <5ms with zero risk of ReadyNs (5s) timeout. */
    bool relay_ok = s2_relay_start(control_sess);
    svcSignalEvent(ready);

    // On cold console boot, wait up to 12s for qlaunch & Wi-Fi stack to settle.
    // On hot-start/hot-restart (console already booted > 25s), skip the delay so
    // OunceDVR comes back online immediately (< 0.5s).
    const u64 uptime_ns = armTicksToNs(armGetSystemTick());
    const bool hot_start = (uptime_ns >= 25000000000ULL);
    if (!hot_start) {
        s2_sleep_ms(12000u);
    }

    bool fs_inited  = false;
    bool sd_mounted = false;
    if (atomic_load(&g_running)) {
        fs_inited = R_SUCCEEDED(fsInitialize());
    }
    if (fs_inited && atomic_load(&g_running)) {
        sd_mounted = R_SUCCEEDED(fsdevMountSdmc());
        if (sd_mounted) {
            mkdir("sdmc:/kaihen", 0777);
            mkdir("sdmc:/OunceDVR", 0777);
            mkdir("sdmc:/OunceDVR/logs", 0777);
            s2_load_settings_ini();
        }
    }
    atomic_store(&g_settings_loaded, true);
    if (sd_mounted && atomic_load(&g_running)) {
        FILE* f = fopen(S2_LOG_PATH, "w");
        if (f) {
            fprintf(f, "[BOOT] s2-stream unified :9091 (Home MJPEG + Game H.264 IPC relay=%d, fs=%d, sd=%d, hot=%d)\n",
                    relay_ok, fs_inited, sd_mounted, hot_start ? 1 : 0);
            fflush(f);
            fclose(f);
        }
        u64 pid = 0, tid = 0;
        svcGetProcessId(&pid, POC_CUR_PROCESS_HANDLE);
        svcGetInfo(&tid, InfoType_ProgramId, POC_CUR_PROCESS_HANDLE, 0);
        poc_log("[POST-BOOT] pid=%lu prog_id=0x%016lx NEON=%d relay=%d hot=%d",
                (unsigned long)pid, (unsigned long)tid, NV12_JPEG_USE_NEON, relay_ok, hot_start ? 1 : 0);
        run_stream_server();
    }

    s2_relay_stop();
    if (sd_mounted) {
        s2_flush_settings_if_due(true);
        fsdevUnmountAll();
    }
    if (fs_inited)  fsExit();
    pluginRuntimeExit();
    return 0;
}
