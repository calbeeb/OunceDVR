// SPDX-License-Identifier: MIT
// Hookless 64-bit Switch 1 (0100...) RAM-only Hardware H.264 Global Subsdk (s2_sw1_h264.nso)
// - Zero hard nnSdk imports (all nn::* symbols are weak)
// - Zero DT_INIT IPC (DT_INIT only spawns bg_thread_main)
// - Zero hooks (polls nn::oe::GetCurrentFocusState() every loop & frame for clean teardown)
// - Zero bsd / zero vi2 / zero gsv:t 0x11 (borrows in-process 0081 UserSession handle)
// - Pipeline: 003a ACQUIRE_TMEM/WAIT_SLOT (zero-copy TransferMemory) -> borrowed 0081 NVENC H.264 -> 003a SUBMIT_H264
// - 0 B dynamic game heap (static 0x17D000 .bss output stage; 003a owns work + pool1 TransferMemory)
#include <switch/types.h>
#include <switch/result.h>
#include <switch/arm/tls.h>
#include <switch/kernel/svc.h>
#include <switch/sf/service.h>
#include <switch/sf/cmif.h>
#include <kaihen/protocol.h>
#include <string.h>
#include "../../stream-module/source/poc_tipc.h"

__attribute__((visibility("hidden"), aligned(16))) u8 kaihenModuleObject[0x400];

/* All nnSdk imports are WEAK so rtld NEVER refuses to load this module into any SW1 game */
extern Result nnSmInitialize(void)
    __asm__("_ZN2nn2sm10InitializeEv") __attribute__((weak));
extern void nnSmFinalize(void)
    __asm__("_ZN2nn2sm8FinalizeEv") __attribute__((weak));
extern Result nnSmGetServiceHandle(Handle* out, const char* name, size_t length)
    __asm__("_ZN2nn2sm16GetServiceHandleEPNS_3svc6HandleEPKcm") __attribute__((weak));
extern size_t nnOsGetMemoryHeapSize(void)
    __asm__("_ZN2nn2os17GetMemoryHeapSizeEv") __attribute__((weak));
extern Result nnOsCreateThread(void* thread, void (*fn)(void*), void* arg, void* stack, size_t stack_sz, int prio)
    __asm__("_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi") __attribute__((weak));
extern void nnOsStartThread(void* thread)
    __asm__("_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE") __attribute__((weak));
extern void* nnGsvGetUserSession(void)
    __asm__("_ZN2nn3gsv14GetUserSessionEv") __attribute__((weak));
extern void nnCodecVideoInitialize(void)
    __asm__("_ZN2nn5codec5video10InitializeEv") __attribute__((weak));
extern void nnCodecVideoFinalize(void)
    __asm__("_ZN2nn5codec5video8FinalizeEv") __attribute__((weak));
extern Result nnCodecCreateEncV1(u32* out_handle)
    __asm__("_ZN2nn5codec5video6detail25CreateVideoEncoderServiceEPNS_4tipc12UniqueHandleE") __attribute__((weak));
extern Result nnCodecCreateEncV2(u32* out_handle)
    __asm__("_ZN2nn5codec5video6detail3ipc25CreateVideoEncoderServiceEPNS_4tipc12UniqueHandleE") __attribute__((weak));
extern bool nnAmIsInitializedAsApplication(void)
    __asm__("_ZN2nn2am26IsInitializedAsApplicationEv") __attribute__((weak));
extern u32 nnOeGetCurrentFocusState(void)
    __asm__("_ZN2nn2oe20GetCurrentFocusStateEv") __attribute__((weak));

#define S2_RELAY_CMD_POLL_VIEWER   1u
#define S2_RELAY_CMD_SUBMIT_H264   2u
#define S2_RELAY_CMD_ACQUIRE_TMEM  5u
#define S2_RELAY_CMD_WAIT_SLOT     6u
#define S2_RELAY_CMD_RELEASE_TMEM  7u
#define S2_RELAY_CMD_GET_CONFIG    8u
#define S2_WAIT_SLOT_FLAG_LIVE_CFG 0x80000000u
#define S2_NV12_STRIDE_CFG_DIRTY   0x80000000u

static inline u32 sw1_calc_vbv_bits(u32 bitrate_bps) {
    u32 vbv = bitrate_bps / 6u;
    if (vbv < 333333u)  vbv = 333333u;
    if (vbv > 8000000u) vbv = 8000000u;
    return vbv;
}

static u32 enc_set_dynamic_bitrate_7f(void* tls, Handle enc_svc, u32 bitrate_bps, bool force_idr) {
    if (enc_svc == INVALID_HANDLE || bitrate_bps == 0u) return 1u;
    PocEncoderDynamicConfig dyn;
    memset(&dyn, 0, sizeof(dyn));
    /* Verified via 0081:0xbf630 + 0081:0xb56e0:
     * - dyn.bitrate (+0x18, param_2[6]): target bitrate in bps
     * - dyn.force_idr (+0x1c, param_2[7] bit0): Force IDR on user change (+0x1d..+0x1f == 0)
     * - dyn.max_frame_bytes (+0x24, param_2[9]): VirtualBufferSize in bits (clamped [333333..8000000]) */
    dyn.bitrate         = bitrate_bps;
    dyn.force_idr       = force_idr ? 1u : 0u;
    dyn.max_frame_bytes = sw1_calc_vbv_bits(bitrate_bps);
    poc_pack_enc_dynamic_cfg(tls, &dyn);
    Result drc = svcSendSyncRequest(enc_svc);
    if (R_FAILED(drc)) return (u32)drc;
    return poc_parse_result(tls);
}

#define S2_ENC_RESULT_BUSY         0x001CEE6Fu
#define S2_CAP_W                   1920u
#define S2_CAP_H                   1080u
#define S2_BITRATE                 14000000u
#define S2_OUT_CSD_HEADROOM        0x1000u         /* 4 KiB CSD prepend headroom before 0x7e out_buf */
#define S2_OUT_STAGE_CAP           0x17C000u       /* > 1080p req_out_size (0x17BB00) */
#define S2_RELAY_MAX               0x17C000u       /* max H.264 packet relayed to 003a */

#define S2_GSV_POOL_MIN_BYTES      0x800000ULL
#define S2_GSV_POOL_MAX_BYTES      0x2000000ULL

static inline u64 sw1_get_tick(void) {
    u64 t;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t));
    return t;
}

static inline u64 sw1_get_tick_freq(void) {
    u64 f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return (f != 0ULL) ? f : 31250000ULL;
}

static inline u64 sw1_ticks_to_ns(u64 ticks, u64 freq_hz) {
    return (ticks / freq_hz) * 1000000000ULL + ((ticks % freq_hz) * 1000000000ULL) / freq_hz;
}

typedef struct {
    u16 flags;
    u16 width;
    u16 height;
    u16 reserved;
} S2RelayH264In;

typedef struct {
    u32 seq;
    u32 bytes;
    u16 width;
    u16 height;
    u32 stride;
} S2PullNv12Reply;

_Static_assert(sizeof(S2PullNv12Reply) == 16, "S2PullNv12Reply must be 16 bytes");

typedef struct {
    u32 work_size;
    u32 pool_size;
    u32 slot_stride;
    u32 num_slots;
} S2RelayTmemOut;

_Static_assert(sizeof(S2RelayTmemOut) == 16, "S2RelayTmemOut must be 16 bytes");

typedef struct {
    u32 last_seq;
    u32 target_slot;
} S2RelayWaitSlotIn;

_Static_assert(sizeof(S2RelayWaitSlotIn) == 8, "S2RelayWaitSlotIn must be 8 bytes");

static u8      g_bg_thread_obj[0x400] __attribute__((aligned(0x400)));
static u8      g_bg_stack[0x10000]    __attribute__((aligned(0x1000)));
static u8      g_out_stage[0x17D000]  __attribute__((aligned(0x1000)));
_Static_assert(S2_OUT_CSD_HEADROOM + S2_OUT_STAGE_CAP == sizeof(g_out_stage),
               "g_out_stage must equal CSD headroom + out cap");
static Handle  g_ro_handle            = INVALID_HANDLE;
static Handle  g_fs_root_h            = INVALID_HANDLE;
static Service g_relay_srv            = {0};

static u8      g_csd_buf[512];
static size_t  g_csd_len              = 0;
typedef void*  (*CompatGetSingletonFn)(void);
typedef Result (*CompatInitImplFn)(void* singleton);
typedef void   (*CompatFiniImplFn)(void* singleton);
typedef struct {
    bool                   valid;
    CompatGetSingletonFn   get_singleton;
    CompatInitImplFn       init_impl;
    CompatFiniImplFn       fini_impl;
    const volatile Handle* creator_handle_ptr;
} CompatCodecSingleton;

static CompatCodecSingleton g_compat_codec = {0};

static bool    g_logged_no_handle     = false;
static bool    g_logged_compat_probe  = false;
static u32     g_failed_scans         = 0;

__attribute__((visibility("hidden"))) void s2UniversalInit(void);

/* --- String formatting helpers (zero printf/stdio bloat) --- */

static char* append_str(char* p, const char* end, const char* s) {
    while (p < end && *s) *p++ = *s++;
    return p;
}

static char* append_u32(char* p, const char* end, u32 v) {
    char tmp[12];
    int n = 0;
    do { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v && n < 12);
    while (n > 0 && p < end) *p++ = tmp[--n];
    return p;
}

static char* append_hex32(char* p, const char* end, u32 v) {
    static const char H[] = "0123456789ABCDEF";
    p = append_str(p, end, "0x");
    int started = 0;
    for (int i = 28; i >= 0; i -= 4) {
        u32 d = (v >> i) & 0xFu;
        if (d || started || i == 0) { started = 1; if (p < end) *p++ = H[d]; }
    }
    return p;
}

static char* append_hex64(char* p, const char* end, u64 v) {
    static const char H[] = "0123456789ABCDEF";
    p = append_str(p, end, "0x");
    int started = 0;
    for (int i = 60; i >= 0; i -= 4) {
        u32 d = (u32)((v >> i) & 0xFu);
        if (d || started || i == 0) { started = 1; if (p < end) *p++ = H[d]; }
    }
    return p;
}

/* --- Focus guard (100% hookless) --- */

static u64  g_focus_cache_tick = 0ULL;
static bool g_focus_cache_val  = false;

static bool is_app_in_focus_uncached(void) {
    bool focused = true;
    if (nnAmIsInitializedAsApplication && !nnAmIsInitializedAsApplication()) {
        focused = false;
    } else if (nnOeGetCurrentFocusState) {
        focused = (nnOeGetCurrentFocusState() & 0xFFu) == 1u;
    }
    g_focus_cache_val  = focused;
    g_focus_cache_tick = sw1_get_tick();
    return focused;
}

/* Cached (~33 ms TTL = ~30 Hz) focus check for active streaming hot loop (avoids 480-1200/s Core 3 am IPC storm) */
static bool is_app_in_focus(void) {
    u64 now = sw1_get_tick();
    u64 ttl = sw1_get_tick_freq() / 30ULL;
    if (g_focus_cache_tick != 0ULL && now >= g_focus_cache_tick && (now - g_focus_cache_tick) < ttl) {
        return g_focus_cache_val;
    }
    return is_app_in_focus_uncached();
}

/* --- Low-level handle helpers --- */

static void close_tipc(Handle* h) {
    if (!h || *h == INVALID_HANDLE) return;
    u64* tls64 = (u64*)armGetTls();
    tls64[0] = 0x0fULL;
    svcSendSyncRequest(*h);
    svcCloseHandle(*h);
    *h = INVALID_HANDLE;
}

static void close_raw(Handle* h) {
    if (!h || *h == INVALID_HANDLE) return;
    svcCloseHandle(*h);
    *h = INVALID_HANDLE;
}

/* --- kaiHEN RO / SD logging / 003a Relay IPC --- */

static Result open_hen_from_ro(Service* out_hen) {
    if (g_ro_handle == INVALID_HANDLE) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    Service ro;
    serviceCreate(&ro, g_ro_handle);
    ro.own_handle = 0;
    Handle hen_h = INVALID_HANDLE;
    const u64 pid_ph = 0;
    Result rc = serviceDispatchIn(&ro, KaihenRoCommand_GetHomebrewSession, pid_ph,
        .in_send_pid = true,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &hen_h,
    );
    if (R_SUCCEEDED(rc) && hen_h != INVALID_HANDLE) {
        serviceCreate(out_hen, hen_h);
        return 0;
    }
    return R_FAILED(rc) ? rc : MAKERESULT(Module_Libnx, LibnxError_NotFound);
}

static void write_sd_log(const char* msg) {
    if (!msg || g_fs_root_h == INVALID_HANDLE) return;

    Service fs_srv;
    serviceCreate(&fs_srv, g_fs_root_h);
    fs_srv.own_handle = 0;
    Handle sd_h = INVALID_HANDLE;
    Result rc = serviceDispatch(&fs_srv, 18 /* OpenSdCardFileSystem */,
        .out_handle_attrs = { SfOutHandleAttr_HipcMove },
        .out_handles = &sd_h,
    );
    if (R_FAILED(rc) || sd_h == INVALID_HANDLE) return;

    Service sd;
    serviceCreate(&sd, sd_h);

    char path[0x301];
    memset(path, 0, sizeof(path));
    /* Ensure /OunceDVR and /OunceDVR/logs exist on fresh SD cards (ignore PathAlreadyExists) */
    memcpy(path, "/OunceDVR", 9);
    (void)serviceDispatch(&sd, 2 /* CreateDirectory */,
        .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In },
        .buffers = { { path, sizeof(path) } },
    );
    memcpy(path, "/OunceDVR/logs", 14);
    (void)serviceDispatch(&sd, 2 /* CreateDirectory */,
        .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In },
        .buffers = { { path, sizeof(path) } },
    );
    memcpy(path, "/OunceDVR/logs/nx-h264.log", 26);
    size_t len = strlen(msg);

    /* Create file if missing (ignore PathAlreadyExists), then open in Write|Append mode */
    const struct { u32 flags; u32 pad; u64 size; } cf = { 0u, 0u, 0ULL };
    serviceDispatchIn(&sd, 0 /* CreateFile */, cf,
        .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In },
        .buffers = { { path, sizeof(path) } },
    );

    u32 open_mode = 6u; /* FsOpenMode_Write (2) | FsOpenMode_Append (4) */
    Handle fh = INVALID_HANDLE;
    rc = serviceDispatchIn(&sd, 8 /* OpenFile */, open_mode,
        .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In },
        .buffers = { { path, sizeof(path) } },
        .out_handle_attrs = { SfOutHandleAttr_HipcMove },
        .out_handles = &fh,
    );
    if (R_SUCCEEDED(rc) && fh != INVALID_HANDLE) {
        Service file_s;
        serviceCreate(&file_s, fh);
        s64 cur_sz = 0;
        if (R_FAILED(serviceDispatchOut(&file_s, 4 /* GetSize */, cur_sz)) || cur_sz < 0) {
            cur_sz = 0;
        }
        if (cur_sz > (256 * 1024)) {
            const s64 zero_sz = 0;
            if (R_SUCCEEDED(serviceDispatchIn(&file_s, 3 /* SetSize */, zero_sz))) {
                cur_sz = 0;
            }
        }
        const struct { u32 option; u32 pad; u64 offset; u64 size; } wr = { 1u /* Flush */, 0, (u64)cur_sz, (u64)len };
        serviceDispatchIn(&file_s, 1 /* Write */, wr,
            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In | SfBufferAttr_HipcMapTransferAllowsNonSecure },
            .buffers = { { msg, len } },
        );
        serviceClose(&file_s);
    }
    serviceClose(&sd);
}

static Result relay_poll_viewer(u32* out_active) {
    *out_active = 0u;
    if (!serviceIsActive(&g_relay_srv)) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    return serviceDispatchOut(&g_relay_srv, S2_RELAY_CMD_POLL_VIEWER, *out_active);
}

static Result relay_acquire_tmem(S2RelayTmemOut* out_info, Handle* out_work, Handle* out_pool1) {
    memset(out_info, 0, sizeof(*out_info));
    *out_work  = INVALID_HANDLE;
    *out_pool1 = INVALID_HANDLE;
    if (!serviceIsActive(&g_relay_srv))
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    Handle handles[2] = { INVALID_HANDLE, INVALID_HANDLE };
    Result rc = serviceDispatchOut(&g_relay_srv, S2_RELAY_CMD_ACQUIRE_TMEM, *out_info,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy, SfOutHandleAttr_HipcCopy },
        .out_handles = handles,
    );
    if (R_SUCCEEDED(rc)) {
        *out_work  = handles[0];
        *out_pool1 = handles[1];
    } else {
        close_raw(&handles[0]);
        close_raw(&handles[1]);
    }
    return rc;
}

static Result relay_wait_slot(u32 last_seq, u32 target_slot, S2PullNv12Reply* out_reply) {
    memset(out_reply, 0, sizeof(*out_reply));
    if (!serviceIsActive(&g_relay_srv))
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    S2RelayWaitSlotIn in = { last_seq, target_slot };
    return serviceDispatchInOut(&g_relay_srv, S2_RELAY_CMD_WAIT_SLOT, in, *out_reply);
}

static Result relay_release_tmem(void) {
    if (!serviceIsActive(&g_relay_srv))
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    return serviceDispatch(&g_relay_srv, S2_RELAY_CMD_RELEASE_TMEM);
}

typedef struct {
    u32 bitrate_bps;
    u32 cfg_gen;
} S2RelayConfigOut;

static Result relay_get_config(S2RelayConfigOut* out_cfg) {
    memset(out_cfg, 0, sizeof(*out_cfg));
    if (!serviceIsActive(&g_relay_srv))
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    return serviceDispatchOut(&g_relay_srv, S2_RELAY_CMD_GET_CONFIG, *out_cfg);
}

static Result relay_submit_h264(u16 flags, u16 w, u16 h, const void* data, size_t size) {
    if (!serviceIsActive(&g_relay_srv) || !data || size == 0)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    S2RelayH264In in_hdr = { flags, w, h, 0u };
    return serviceDispatchIn(&g_relay_srv, S2_RELAY_CMD_SUBMIT_H264, in_hdr,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
        .buffers = { { data, size } },
    );
}

/* --- 0081 TIPC helpers --- */

static Result tipc_call_0(Handle h, u32 cmd) {
    u64* tls64 = (u64*)armGetTls();
    u32* tls32 = (u32*)armGetTls();
    tls64[0] = (u64)cmd;
    Result rc = svcSendSyncRequest(h);
    return R_FAILED(rc) ? rc : (Result)tls32[2];
}

static Result tipc_call_0_move(Handle h, u32 cmd, Handle* out_h) {
    *out_h = INVALID_HANDLE;
    u64* tls64 = (u64*)armGetTls();
    u32* tls32 = (u32*)armGetTls();
    tls64[0] = (u64)cmd;
    Result rc = svcSendSyncRequest(h);
    if (R_FAILED(rc)) return rc;
    if ((tls32[1] >> 31) & 1u) {
        Handle moved = (Handle)tls32[3];
        Result out_rc = (Result)tls32[4];
        if (R_SUCCEEDED(out_rc) && moved != INVALID_HANDLE) *out_h = moved;
        else if (moved != INVALID_HANDLE) svcCloseHandle(moved);
        return out_rc;
    }
    return (Result)tls32[2];
}

static Result tipc_enc_outsize_76(Handle enc, u32* out_req_size) {
    *out_req_size = 0;
    u64* tls64 = (u64*)armGetTls();
    u32* tls32 = (u32*)armGetTls();
    tls64[0] = (u64)0x76;
    Result rc = svcSendSyncRequest(enc);
    if (R_FAILED(rc)) return rc;
    Result out_rc = (Result)tls32[2];
    if (R_SUCCEEDED(out_rc)) {
        *out_req_size = tls32[3];
    }
    return out_rc;
}

static Result gsv1_get_pool_size_453(Handle gsv1, u32 w, u32 h, u32 count, u64* out_sz) {
    *out_sz = 0;
    u64* tls64 = (u64*)armGetTls();
    u32* tls32 = (u32*)armGetTls();
    u8*  tls8  = (u8*)armGetTls();
    memset(tls8, 0, 96);
    tls64[0] = (u64)0x453 | (0x11ULL << 32);
    u32 fmt = 4u; /* NV12 Pitch-Linear */
    u16 wm1 = (u16)(w - 1u), hm1 = (u16)(h - 1u);
    memcpy(tls8 + 12, &fmt,   4);
    memcpy(tls8 + 16, &wm1,   2);
    memcpy(tls8 + 18, &hm1,   2);
    memcpy(tls8 + 72, &count, 4);
    Result rc = svcSendSyncRequest(gsv1);
    if (R_FAILED(rc)) return rc;
    Result out_rc = (Result)tls32[2];
    if (R_SUCCEEDED(out_rc)) memcpy(out_sz, tls8 + 12, 8);
    return out_rc;
}

static Result gsv1_create_pool_403(Handle gsv1, u32 w, u32 h, u32 count, u32 mem_id, u32* out_img_id) {
    *out_img_id = 0;
    u64* tls64 = (u64*)armGetTls();
    u32* tls32 = (u32*)armGetTls();
    u8*  tls8  = (u8*)armGetTls();
    memset(tls8, 0, 96);
    tls64[0] = (u64)0x403 | (0x12ULL << 32);
    u32 fmt = 4u;
    u16 wm1 = (u16)(w - 1u), hm1 = (u16)(h - 1u);
    memcpy(tls8 + 12, &fmt,    4);
    memcpy(tls8 + 16, &wm1,    2);
    memcpy(tls8 + 18, &hm1,    2);
    memcpy(tls8 + 72, &count,  4);
    memcpy(tls8 + 76, &mem_id, 4);
    Result rc = svcSendSyncRequest(gsv1);
    if (R_FAILED(rc)) return rc;
    Result out_rc = (Result)tls32[2];
    if (R_SUCCEEDED(out_rc)) *out_img_id = tls32[3];
    return out_rc;
}

/* --- Safe 3-Tier In-Process 0081 (gsv1) Handle Finder --- */

typedef struct {
    u64 base;
    u64 size;
    u32 type;
} RxRegionSample;

#define S2_MAX_VERIFY_PROBES       16u

typedef struct {
    Handle         tested[S2_MAX_VERIFY_PROBES];
    u32            tested_count;
    u32            rx_regions;
    u32            pat7_hits;
    u32            pat1b_hits;
    u32            pat14_hits;
    Handle         last_h;
    Result         last_vrc;
    u64            last_psz;
    u32            first_rw_words[8];
    bool           has_first_rw;
    RxRegionSample samples[6];
    u32            sample_count;
    u64            found_rx_base;
    u64            found_rx_size;
} Gsv1ScanCtx;

static bool is_valid_horizon_handle(Handle h) {
    return h != 0u &&
           (h & 0xC0000000u) == 0u &&
           (h & 0x7FFFu) != 0u &&
           (h >> 15) != 0u;
}

static bool is_own_known_handle(Handle h) {
    if (h == g_ro_handle || h == g_fs_root_h) return true;
    if (serviceIsActive(&g_relay_srv) && h == g_relay_srv.session) return true;
    return false;
}

static bool verify_gsv1_candidate(Gsv1ScanCtx* ctx, Handle cand) {
    if (ctx->tested_count >= S2_MAX_VERIFY_PROBES) return false;
    if (!is_valid_horizon_handle(cand) || is_own_known_handle(cand)) return false;
    for (u32 i = 0; i < ctx->tested_count; i++) {
        if (ctx->tested[i] == cand) return false;
    }
    ctx->tested[ctx->tested_count++] = cand;
    u64 psz = 0;
    Result rc = gsv1_get_pool_size_453(cand, S2_CAP_W, S2_CAP_H, 3u, &psz);
    ctx->last_h   = cand;
    ctx->last_vrc = rc;
    ctx->last_psz = psz;
    /* 0x280F3 (module 0xF3) = 0081:0x89890 before 0x3fa admission: uniquely proves live 0081 UserSession */
    if (rc == 0x280F3u) return true;
    return R_SUCCEEDED(rc) && psz >= S2_GSV_POOL_MIN_BYTES && psz <= S2_GSV_POOL_MAX_BYTES;
}

static bool test_deref_struct_for_gsv1(Gsv1ScanCtx* ctx, u64 ptr, Handle* out_h) {
    if (ctx->tested_count >= S2_MAX_VERIFY_PROBES) return false;
    if (ptr == 0ULL || (ptr & 3ULL) != 0ULL) return false;
    MemoryInfo mi = {0};
    u32 pi = 0;
    if (R_FAILED(svcQueryMemory(&mi, &pi, ptr))) return false;
    if ((mi.perm & Perm_Rw) != Perm_Rw) return false;
    if (ptr < mi.addr || ptr + 8ULL > mi.addr + mi.size) return false;

    u64 avail = (mi.addr + mi.size) - ptr;
    const u32* p = (const u32*)(uintptr_t)ptr;
    static const u32 kOffs[] = { 0u, 1u, 2u, 4u }; /* +0, +4, +8, +0x10 */
    for (size_t i = 0; i < sizeof(kOffs) / sizeof(kOffs[0]); i++) {
        u32 idx = kOffs[i];
        if ((u64)(idx + 1u) * 4ULL > avail) break;
        Handle h = (Handle)p[idx];
        if (verify_gsv1_candidate(ctx, h)) { *out_h = h; return true; }
        if (ctx->tested_count >= S2_MAX_VERIFY_PROBES) return false;
    }
    return false;
}

static bool test_rw_addr_for_gsv1(Gsv1ScanCtx* ctx, u64 target, Handle* out_h) {
    if (ctx->tested_count >= S2_MAX_VERIFY_PROBES) return false;
    if ((target & 3ULL) != 0ULL) return false;
    MemoryInfo mi = {0};
    u32 pi = 0;
    if (R_FAILED(svcQueryMemory(&mi, &pi, target))) return false;
    if ((mi.perm & Perm_Rw) != Perm_Rw) return false;
    if (target < mi.addr || target + 8ULL > mi.addr + mi.size) return false;

    u64 avail = (mi.addr + mi.size) - target;
    const u32* p = (const u32*)(uintptr_t)target;

    if (!ctx->has_first_rw) {
        ctx->has_first_rw = true;
        u32 n_words = (avail >= 0x20ULL) ? 8u : (u32)(avail / 4ULL);
        for (u32 w = 0; w < n_words; w++) {
            ctx->first_rw_words[w] = p[w];
        }
    }

    Handle h0 = (Handle)p[0];
    if (verify_gsv1_candidate(ctx, h0)) { *out_h = h0; return true; }
    Handle h4 = (Handle)p[1];
    if (verify_gsv1_candidate(ctx, h4)) { *out_h = h4; return true; }

    if (avail >= 0x24ULL) {
        for (u32 idx = 2u; idx < 8u; idx++) {
            if (ctx->tested_count >= S2_MAX_VERIFY_PROBES) return false;
            Handle hx = (Handle)p[idx];
            if (verify_gsv1_candidate(ctx, hx)) { *out_h = hx; return true; }
        }
    }

    if (ctx->tested_count < S2_MAX_VERIFY_PROBES) {
        u64 ptr0 = 0ULL;
        memcpy(&ptr0, p, sizeof(ptr0));
        if (test_deref_struct_for_gsv1(ctx, ptr0, out_h)) return true;
    }
    if (avail >= 16ULL && ctx->tested_count < S2_MAX_VERIFY_PROBES) {
        u64 ptr8 = 0ULL;
        memcpy(&ptr8, p + 2, sizeof(ptr8));
        if (test_deref_struct_for_gsv1(ctx, ptr8, out_h)) return true;
    }

    return false;
}

static bool test_ptr_or_rw_addr(Gsv1ScanCtx* ctx, u64 target, bool allow_deref, Handle* out_h) {
    if (ctx->tested_count >= S2_MAX_VERIFY_PROBES) return false;
    if (test_rw_addr_for_gsv1(ctx, target, out_h)) return true;
    if (!allow_deref || (target & 7ULL) != 0ULL) return false;

    MemoryInfo mi = {0};
    u32 pi = 0;
    if (R_FAILED(svcQueryMemory(&mi, &pi, target))) return false;
    if ((mi.perm & Perm_R) == 0u) return false;
    if (target < mi.addr || target + 8ULL > mi.addr + mi.size) return false;

    u64 ptr = *(const u64*)(uintptr_t)target;
    if (ptr != 0ULL) {
        return test_rw_addr_for_gsv1(ctx, ptr, out_h);
    }
    return false;
}

static bool is_ret_insn(u32 insn) {
    return insn == 0xD65F03C0u; /* RET (do NOT stop on mid-function early-return RETAB in PAC compat NSO!) */
}

static bool is_bl_insn(u32 insn) {
    return (insn & 0xFC000000u) == 0x94000000u; /* BL */
}

static bool is_frame_prologue(u32 insn) {
    return (insn & 0xFFE07FFFu) == 0xA9A07BFDu; /* STP x29, x30, [sp, #-N]! */
}

static bool is_prologue_insn(u32 insn) {
    if (is_frame_prologue(insn)) return true;
    if ((insn & 0xFFC003FFu) == 0xD10003FFu) return true; /* SUB sp, sp, #imm */
    if ((insn & 0xFFC003E0u) == 0xA98003E0u && (insn & 0x00200000u) != 0u) return true; /* STP ..., [sp, #-imm]! */
    return false;
}

/* Returns true if insn writes GPR rd (0..30), or is BL/BLR clobbering x0..x18/x30 */
static bool insn_writes_gpr(u32 insn, u32 rd) {
    if (rd >= 31u) return false;
    /* BL / BLR clobber caller-saved x0..x18 and x30 */
    if (is_bl_insn(insn) || (insn & 0xFFFFFC1Fu) == 0xD63F0000u) {
        return rd < 19u || rd == 30u;
    }
    /* Non-call branches (B, B.cond, CBZ/CBNZ, TBZ/TBNZ, BR, RET) do not write GPRs */
    if ((insn & 0xFC000000u) == 0x14000000u || /* B */
        (insn & 0xFF000010u) == 0x54000000u || /* B.cond */
        (insn & 0x7E000000u) == 0x34000000u || /* CBZ/CBNZ */
        (insn & 0x7E000000u) == 0x36000000u || /* TBZ/TBNZ */
        (insn & 0xFE000000u) == 0xD6000000u) { /* BR/RET/etc */
        return false;
    }
    /* System hints / barriers / MSR / SYS (not MRS) do not write GPRs */
    if ((insn & 0xFFE00000u) == 0xD5000000u) {
        return false;
    }
    /* STP (L=0): does not write Rt/Rt2; writes Rn only on pre/post-index */
    if ((insn & 0x3E400000u) == 0x28000000u) {
        return ((insn & 0x00800000u) != 0u) && (((insn >> 5) & 0x1Fu) == rd);
    }
    /* LDP (L=1): writes Rt, Rt2, and Rn on pre/post-index */
    if ((insn & 0x3E400000u) == 0x28400000u) {
        if ((insn & 0x1Fu) == rd || ((insn >> 10) & 0x1Fu) == rd) return true;
        return ((insn & 0x00800000u) != 0u) && (((insn >> 5) & 0x1Fu) == rd);
    }
    /* STR/STUR/STRB/STRH (V=0, opc=00): does not write Rt; writes Rn only on pre/post-index */
    if ((insn & 0x3EC00000u) == 0x38000000u) {
        bool is_wb = (insn & 0x01200400u) == 0x00000400u;
        return is_wb && (((insn >> 5) & 0x1Fu) == rd);
    }
    /* LDR/LDUR pre/post-index also writes Rn */
    if ((insn & 0x3F200400u) == 0x38000400u) {
        if (((insn >> 5) & 0x1Fu) == rd) return true;
    }
    /* All other DP/LDR/ADRP/MOVZ/MOVK/ORR/ADD/SUB/MRS instructions write Rd in bits [4:0] */
    return (insn & 0x1Fu) == rd;
}

static void get_func_window(const u32* code, size_t n_insns, size_t center,
                            size_t max_back, size_t max_fwd,
                            size_t* out_start, size_t* out_end) {
    size_t min_start = (center > max_back) ? (center - max_back) : 0u;
    size_t s = center;
    while (s > min_start) {
        if (is_frame_prologue(code[s])) break;
        if (is_ret_insn(code[s - 1u])) break;
        s--;
    }

    size_t max_end = (center + max_fwd < n_insns) ? (center + max_fwd) : n_insns;
    size_t e = center + 1u;
    while (e < max_end) {
        if (is_ret_insn(code[e]) || is_frame_prologue(code[e])) break;
        e++;
    }

    *out_start = s;
    *out_end   = e;
}

static bool scan_window_adrp(Gsv1ScanCtx* ctx, const u32* code, u64 base, size_t n_insns,
                             size_t center, size_t back, size_t fwd, Handle* out_h) {
    if (ctx->tested_count >= S2_MAX_VERIFY_PROBES) return false;

    size_t start = 0, end = 0;
    get_func_window(code, n_insns, center, back, fwd, &start, &end);

    for (size_t i = start; i < end; i++) {
        if (ctx->tested_count >= S2_MAX_VERIFY_PROBES) return false;
        u32 insn = code[i];
        if ((insn & 0x9F000000u) != 0x90000000u) continue; /* ADRP xD, #imm */

        u32 rd = insn & 0x1Fu;
        if (rd == 31u) continue;
        s64 immhi = (s32)((insn >> 5) & 0x7FFFFu);
        if (immhi & 0x40000LL) immhi |= ~0x7FFFFLL;
        u64 immlo = (u64)((insn >> 29) & 3u);
        u64 pc    = base + (u64)i * 4ULL;
        u64 page  = (pc & ~0xFFFULL) + (u64)(((immhi << 2) | (s64)immlo) << 12);

        size_t j_end = (i + 12u < end) ? (i + 12u) : end;
        for (size_t j = i + 1u; j < j_end; j++) {
            u32 insn2 = code[j];
            if (is_ret_insn(insn2) || is_frame_prologue(insn2)) break;

            if ((insn2 & 0xFF800000u) == 0x91000000u && ((insn2 >> 5) & 0x1Fu) == rd) {
                /* ADD xT, xD, #imm12{, LSL #12} */
                u32 imm12 = (insn2 >> 10) & 0xFFFu;
                u32 shift = (insn2 >> 22) & 1u;
                u64 target = page + ((u64)imm12 << (shift ? 12u : 0u));
                if (test_rw_addr_for_gsv1(ctx, target, out_h)) return true;
            } else if ((insn2 & 0xFFC00000u) == 0xF9400000u && ((insn2 >> 5) & 0x1Fu) == rd) {
                /* LDR xT, [xD, #pimm*8] */
                u64 target = page + (((u64)((insn2 >> 10) & 0xFFFu)) << 3);
                if (test_ptr_or_rw_addr(ctx, target, true, out_h)) return true;
            } else if ((insn2 & 0xFFC00000u) == 0xB9400000u && ((insn2 >> 5) & 0x1Fu) == rd) {
                /* LDR wT, [xD, #pimm*4] */
                u64 target = page + (((u64)((insn2 >> 10) & 0xFFFu)) << 2);
                if (test_rw_addr_for_gsv1(ctx, target, out_h)) return true;
            }

            /* Stop tracking rd on ANY instruction that writes rd, or BL when rd < 19 */
            if (insn_writes_gpr(insn2, rd)) break;
        }
    }
    return false;
}

static size_t find_func_entry(const u32* code, size_t idx) {
    size_t min_i = (idx > 160u) ? (idx - 160u) : 0u;
    for (size_t k = idx; k > min_i; k--) {
        if (is_prologue_insn(code[k])) {
            /* Include preceding PACIBSP / PACIASP / BTI c if present */
            if (k > 0u && (code[k - 1u] == 0xD503237Fu ||
                           code[k - 1u] == 0xD503233Fu ||
                           code[k - 1u] == 0xD503245Fu)) {
                return k - 1u;
            }
            return k;
        }
        if (is_ret_insn(code[k - 1u])) {
            return k;
        }
    }
    return (size_t)-1;
}

/* Inspect ONLY ADRP + ADD/LDR targeting x0 in the 12 insns immediately preceding bl_idx */
static bool scan_caller_x0_adrp(Gsv1ScanCtx* ctx, const u32* code, u64 base,
                                size_t bl_idx, Handle* out_h) {
    if (ctx->tested_count >= S2_MAX_VERIFY_PROBES || bl_idx == 0u) return false;

    size_t min_s = (bl_idx > 12u) ? (bl_idx - 12u) : 0u;
    size_t start = bl_idx;
    while (start > min_s) {
        u32 prev = code[start - 1u];
        if (is_bl_insn(prev) || is_ret_insn(prev) || is_frame_prologue(prev)) break;
        start--;
    }

    for (size_t i = start; i < bl_idx; i++) {
        if (ctx->tested_count >= S2_MAX_VERIFY_PROBES) return false;
        u32 insn = code[i];
        if ((insn & 0x9F000000u) != 0x90000000u) continue; /* ADRP xD, #imm */

        u32 rd = insn & 0x1Fu;
        if (rd == 31u) continue;
        s64 immhi = (s32)((insn >> 5) & 0x7FFFFu);
        if (immhi & 0x40000LL) immhi |= ~0x7FFFFLL;
        u64 immlo = (u64)((insn >> 29) & 3u);
        u64 pc    = base + (u64)i * 4ULL;
        u64 page  = (pc & ~0xFFFULL) + (u64)(((immhi << 2) | (s64)immlo) << 12);

        for (size_t j = i + 1u; j < bl_idx; j++) {
            u32 insn2 = code[j];
            if ((insn2 & 0x1Fu) == 0u) { /* dst == x0 */
                bool matched_x0 = false;
                u64 target = 0;
                bool allow_deref = false;

                if ((insn2 & 0xFF800000u) == 0x91000000u && ((insn2 >> 5) & 0x1Fu) == rd) {
                    /* ADD x0, xD, #imm12{, LSL #12} */
                    u32 imm12 = (insn2 >> 10) & 0xFFFu;
                    u32 shift = (insn2 >> 22) & 1u;
                    target = page + ((u64)imm12 << (shift ? 12u : 0u));
                    matched_x0 = true;
                } else if ((insn2 & 0xFFC00000u) == 0xF9400000u && ((insn2 >> 5) & 0x1Fu) == rd) {
                    /* LDR x0, [xD, #pimm*8] */
                    target = page + (((u64)((insn2 >> 10) & 0xFFFu)) << 3);
                    matched_x0 = true;
                    allow_deref = true;
                } else if ((insn2 & 0xFFC00000u) == 0xB9400000u && ((insn2 >> 5) & 0x1Fu) == rd) {
                    /* LDR w0, [xD, #pimm*4] */
                    target = page + (((u64)((insn2 >> 10) & 0xFFFu)) << 2);
                    matched_x0 = true;
                }

                if (matched_x0) {
                    /* Ensure x0 is not overwritten before bl_idx */
                    bool x0_clobbered = false;
                    for (size_t k = j + 1u; k < bl_idx; k++) {
                        if (insn_writes_gpr(code[k], 0u)) {
                            x0_clobbered = true;
                            break;
                        }
                    }
                    if (!x0_clobbered) {
                        if (allow_deref ? test_ptr_or_rw_addr(ctx, target, true, out_h)
                                        : test_rw_addr_for_gsv1(ctx, target, out_h)) {
                            return true;
                        }
                    }
                }
            }
            if (insn_writes_gpr(insn2, rd)) break;
        }
    }
    return false;
}

/* Direct callers only (max depth = 1, no speculative grandparents) */
static bool find_callers(Gsv1ScanCtx* ctx, const u32* code, u64 base, size_t n_insns,
                         size_t func_idx, Handle* out_h) {
    if (func_idx >= n_insns || ctx->tested_count >= S2_MAX_VERIFY_PROBES) return false;
    u64 func_pc = base + (u64)func_idx * 4ULL;
    u32 callers_checked = 0u;

    for (size_t i = 0; i < n_insns; i++) {
        u32 insn = code[i];
        if ((insn & 0x7C000000u) != 0x14000000u) continue; /* B or BL */
        s32 imm26 = (s32)(insn & 0x03FFFFFFu);
        if (imm26 & 0x02000000) imm26 |= (s32)0xFC000000u;
        u64 target = base + (u64)i * 4ULL + (u64)((s64)imm26 << 2);
        if (target != func_pc) continue;

        if (scan_caller_x0_adrp(ctx, code, base, i, out_h)) return true;
        if (ctx->tested_count >= S2_MAX_VERIFY_PROBES) return false;
        if (++callers_checked >= 16u) break;
    }
    return false;
}

static bool has_mrs_tpidrro_in_func(const u32* code, size_t n_insns, size_t center) {
    size_t start = 0, end = 0;
    get_func_window(code, n_insns, center, 48u, 48u, &start, &end);
    for (size_t k = start; k < end; k++) {
        if ((code[k] & 0xFFFFFFE0u) == 0xD53BD060u) { /* MRS xN, tpidrro_el0 */
            return true;
        }
    }
    return false;
}

static bool has_pat7_in_range(const u32* code, size_t n_insns, size_t start, size_t end) {
    for (size_t k = start; k < end; k++) {
        u32 insn = code[k];
        if ((insn & 0xFFFFFFE0u) == 0xB2410FE0u) { /* ORR xN, xzr, #0x8000000000000007 */
            return true;
        }
        if ((insn & 0xFF000000u) == 0x58000000u) { /* LDR xT, literal */
            s32 imm19 = (s32)((insn >> 5) & 0x7FFFFu);
            if (imm19 & 0x40000) imm19 |= (s32)0xFFF80000u;
            s64 lit_idx = (s64)k + (s64)imm19;
            if (lit_idx >= 0 && (size_t)lit_idx + 1u < n_insns) {
                u64 val = (u64)code[lit_idx] | ((u64)code[lit_idx + 1u] << 32);
                if (val == 0x8000000000000007ULL) return true;
            }
        }
    }
    return false;
}

static bool has_pat7_in_func_or_caller(Gsv1ScanCtx* ctx, const u32* code, u64 base,
                                       size_t n_insns, size_t hit_idx) {
    size_t f_start = 0, f_end = 0;
    get_func_window(code, n_insns, hit_idx, 48u, 48u, &f_start, &f_end);
    if (has_pat7_in_range(code, n_insns, f_start, f_end)) {
        ctx->pat7_hits++;
        return true;
    }

    size_t entry = find_func_entry(code, hit_idx);
    if (entry == (size_t)-1) return false;
    u64 func_pc = base + (u64)entry * 4ULL;
    u32 callers_checked = 0u;

    for (size_t i = 0; i < n_insns; i++) {
        u32 insn = code[i];
        if ((insn & 0x7C000000u) != 0x14000000u) continue;
        s32 imm26 = (s32)(insn & 0x03FFFFFFu);
        if (imm26 & 0x02000000) imm26 |= (s32)0xFC000000u;
        u64 target = base + (u64)i * 4ULL + (u64)((s64)imm26 << 2);
        if (target != func_pc) continue;

        size_t c_start = 0, c_end = 0;
        get_func_window(code, n_insns, i, 48u, 48u, &c_start, &c_end);
        if (has_pat7_in_range(code, n_insns, c_start, c_end)) {
            ctx->pat7_hits++;
            return true;
        }
        if (++callers_checked >= 16u) break;
    }
    return false;
}

static bool handle_code_hit(Gsv1ScanCtx* ctx, const u32* code, u64 base, size_t n_insns,
                            size_t hit_idx, Handle* out_h) {
    if (scan_window_adrp(ctx, code, base, n_insns, hit_idx, 48u, 48u, out_h)) return true;
    size_t entry = find_func_entry(code, hit_idx);
    if (entry != (size_t)-1) {
        if (find_callers(ctx, code, base, n_insns, entry, out_h)) return true;
    }
    return false;
}

static bool handle_literal_hit(Gsv1ScanCtx* ctx, const u32* code, u64 base, size_t n_insns,
                               size_t lit_idx, bool require_pat7, Handle* out_h) {
    u64 lit_pc = base + (u64)lit_idx * 4ULL;
    /* LDR xT, <pc_rel> has +/- 1 MiB range = +/- 262144 insns */
    size_t start = (lit_idx > 262144u) ? (lit_idx - 262144u) : 0u;
    size_t end   = (lit_idx + 262144u < n_insns) ? (lit_idx + 262144u) : n_insns;

    for (size_t i = start; i < end; i++) {
        if (ctx->tested_count >= S2_MAX_VERIFY_PROBES) return false;
        u32 insn = code[i];
        if ((insn & 0xFF000000u) != 0x58000000u) continue; /* LDR xT, literal */
        s32 imm19 = (s32)((insn >> 5) & 0x7FFFFu);
        if (imm19 & 0x40000) imm19 |= (s32)0xFFF80000u;
        u64 target = base + (u64)i * 4ULL + (u64)((s64)imm19 << 2);
        if (target != lit_pc) continue;

        if (!has_mrs_tpidrro_in_func(code, n_insns, i)) continue;
        if (require_pat7) {
            if (!has_pat7_in_func_or_caller(ctx, code, base, n_insns, i)) continue;
            ctx->pat14_hits++;
        } else {
            ctx->pat1b_hits++;
        }
        if (handle_code_hit(ctx, code, base, n_insns, i, out_h)) return true;
    }
    return false;
}

static bool match_mov_movk_exact(const u32* code, size_t n_insns, size_t i,
                                 u32 rd, u32 movk_op) {
    size_t end = (i + 9u < n_insns) ? (i + 9u) : n_insns;
    for (size_t j = i + 1u; j < end; j++) {
        u32 insn2 = code[j];
        if (is_ret_insn(insn2) || is_frame_prologue(insn2)) break;
        if ((insn2 & 0x1Fu) == rd && (insn2 & 0xFFFFFFE0u) == movk_op) return true;
        if (insn_writes_gpr(insn2, rd)) break;
    }
    return false;
}

/* Exact 0x8000000c00000014 via MOVZ + 2x MOVK on the same rd */
static bool match_mov_exact_14(const u32* code, size_t n_insns, size_t i) {
    u32 insn = code[i];
    u32 rd   = insn & 0x1Fu;
    if (rd == 31u) return false;

    u32 seen = 0u;
    if ((insn & 0x7FFFFFE0u) == 0x52800280u)      seen = 1u; /* MOVZ wN/xN, #0x14 */
    else if ((insn & 0xFFFFFFE0u) == 0xD2C00180u) seen = 2u; /* MOVZ xN, #0xc, LSL #32 */
    else if ((insn & 0xFFFFFFE0u) == 0xD2F00000u) seen = 4u; /* MOVZ xN, #0x8000, LSL #48 */
    else return false;

    size_t end = (i + 12u < n_insns) ? (i + 12u) : n_insns;
    for (size_t j = i + 1u; j < end; j++) {
        u32 insn2 = code[j];
        if (is_ret_insn(insn2) || is_frame_prologue(insn2)) break;
        if ((insn2 & 0x1Fu) == rd) {
            u32 op = insn2 & 0xFFFFFFE0u;
            if (op == 0xF2800280u)      { seen |= 1u; if (seen == 7u) return true; continue; }
            else if (op == 0xF2C00180u) { seen |= 2u; if (seen == 7u) return true; continue; }
            else if (op == 0xF2F00000u) { seen |= 4u; if (seen == 7u) return true; continue; }
        }
        if (insn_writes_gpr(insn2, rd)) break;
    }
    return false;
}

static Handle find_gsv1_handle(const char** out_src, Gsv1ScanCtx* ctx) {
    memset(ctx, 0, sizeof(*ctx));
    if (out_src) *out_src = "NONE";

    /* Tier 1: weak _ZN2nn3gsv14GetUserSessionEv -> *(u32*)((u8*)sess + 4) */
    if (nnGsvGetUserSession) {
        void* sess = nnGsvGetUserSession();
        if (sess) {
            u64 saddr = (u64)(uintptr_t)sess;
            MemoryInfo mi = {0};
            u32 pi = 0;
            if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, saddr)) &&
                (mi.perm & Perm_R) != 0u &&
                saddr >= mi.addr && saddr + 8ULL <= mi.addr + mi.size) {
                Handle cand = *(const u32*)((const u8*)sess + 4);
                if (verify_gsv1_candidate(ctx, cand)) {
                    MemoryInfo rxm = {0};
                    u32 rxpi = 0;
                    if (R_SUCCEEDED(svcQueryMemory(&rxm, &rxpi, (u64)(uintptr_t)nnGsvGetUserSession)) &&
                        (rxm.perm & Perm_Rx) == Perm_Rx) {
                        ctx->found_rx_base = rxm.addr;
                        ctx->found_rx_size = rxm.size;
                    }
                    if (out_src) *out_src = "TIER1_SYM";
                    return cand;
                }
            }
        }
        /* Switch 2 native game exports nn::gsv::GetUserSession: NEVER fall through to SW1 Tier 2 RX scan! */
        return INVALID_HANDLE;
    }

    /* Tier 2: Safe RX code scan via svcQueryMemory (excluding our own NSO RX range) */
    MemoryInfo self_mi = {0};
    u32 self_pi = 0;
    svcQueryMemory(&self_mi, &self_pi, (u64)(uintptr_t)&s2UniversalInit);

    u64 addr = 0;
    while (ctx->tested_count < S2_MAX_VERIFY_PROBES) {
        MemoryInfo mi = {0};
        u32 pi = 0;
        if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) break;
        u64 next = mi.addr + mi.size;
        if (next <= addr) break;
        addr = next;

        if ((mi.type != MemType_CodeStatic && mi.type != MemType_ModuleCodeStatic) ||
            (mi.perm & Perm_Rx) != Perm_Rx) {
            continue;
        }
        if (self_mi.size != 0 && mi.addr == self_mi.addr) {
            continue;
        }

        ctx->rx_regions++;
        if (ctx->sample_count < 6u) {
            ctx->samples[ctx->sample_count].base = mi.addr;
            ctx->samples[ctx->sample_count].size = mi.size;
            ctx->samples[ctx->sample_count].type = mi.type;
            ctx->sample_count++;
        }

        const u32* code = (const u32*)(uintptr_t)mi.addr;
        size_t n_insns  = (size_t)(mi.size / 4ULL);
        Handle found    = INVALID_HANDLE;

        for (size_t i = 0; i < n_insns && ctx->tested_count < S2_MAX_VERIFY_PROBES; i++) {
            u32 insn = code[i];

            /* (a) Exact 0x800000000000001b + MRS tpidrro_el0 in same function */
            if ((insn & 0x7FFFFFE0u) == 0x52800360u) {
                u32 rd = insn & 0x1Fu;
                if (rd != 31u && match_mov_movk_exact(code, n_insns, i, rd, 0xF2F00000u) &&
                    has_mrs_tpidrro_in_func(code, n_insns, i)) {
                    ctx->pat1b_hits++;
                    if (handle_code_hit(ctx, code, mi.addr, n_insns, i, &found)) {
                        ctx->found_rx_base = mi.addr;
                        ctx->found_rx_size = mi.size;
                        if (out_src) *out_src = "TIER2_PAT1B";
                        return found;
                    }
                    continue;
                }
            } else if ((insn & 0xFFFFFFE0u) == 0xD2F00000u) {
                /* Reversed: MOVZ xN, #0x8000, LSL #48 + MOVK xN, #0x1b */
                u32 rd = insn & 0x1Fu;
                if (rd != 31u && match_mov_movk_exact(code, n_insns, i, rd, 0xF2800360u) &&
                    has_mrs_tpidrro_in_func(code, n_insns, i)) {
                    ctx->pat1b_hits++;
                    if (handle_code_hit(ctx, code, mi.addr, n_insns, i, &found)) {
                        ctx->found_rx_base = mi.addr;
                        ctx->found_rx_size = mi.size;
                        if (out_src) *out_src = "TIER2_PAT1B";
                        return found;
                    }
                    continue;
                }
            }

            /* (b) Exact 0x8000000c00000014 + MRS tpidrro_el0 + 0x8000000000000007 in func/caller */
            if (match_mov_exact_14(code, n_insns, i) &&
                has_mrs_tpidrro_in_func(code, n_insns, i) &&
                has_pat7_in_func_or_caller(ctx, code, mi.addr, n_insns, i)) {
                ctx->pat14_hits++;
                if (handle_code_hit(ctx, code, mi.addr, n_insns, i, &found)) {
                    ctx->found_rx_base = mi.addr;
                    ctx->found_rx_size = mi.size;
                    if (out_src) *out_src = "TIER2_PAT14";
                    return found;
                }
                continue;
            }

            /* (c) 64-bit literal pool entries for exact 0x800000000000001b / 0x8000000c00000014 */
            if (i + 1u < n_insns) {
                u32 lo = insn;
                if (lo == 0x0000001bu || lo == 0x00000014u) {
                    u64 val = (u64)lo | ((u64)code[i + 1u] << 32);
                    if (val == 0x800000000000001bULL) {
                        if (handle_literal_hit(ctx, code, mi.addr, n_insns, i, false, &found)) {
                            ctx->found_rx_base = mi.addr;
                            ctx->found_rx_size = mi.size;
                            if (out_src) *out_src = "TIER2_LIT1B";
                            return found;
                        }
                    } else if (val == 0x8000000c00000014ULL) {
                        if (handle_literal_hit(ctx, code, mi.addr, n_insns, i, true, &found)) {
                            ctx->found_rx_base = mi.addr;
                            ctx->found_rx_size = mi.size;
                            if (out_src) *out_src = "TIER2_LIT14";
                            return found;
                        }
                    }
                }
            }
        }
    }

    return INVALID_HANDLE;
}

static void log_no_gsv1_handle(const Gsv1ScanCtx* ctx) {
    if (g_logged_no_handle) return;
    g_logged_no_handle = true;

    char msg[768];
    char* p = msg;
    char* e = msg + sizeof(msg) - 1;
    p = append_str(p, e, "[s2-sw1-h264] NO_GSV1_HANDLE rx=");
    p = append_u32(p, e, ctx->rx_regions);
    p = append_str(p, e, " pat7=");
    p = append_u32(p, e, ctx->pat7_hits);
    p = append_str(p, e, " pat1b=");
    p = append_u32(p, e, ctx->pat1b_hits);
    p = append_str(p, e, " pat14=");
    p = append_u32(p, e, ctx->pat14_hits);
    p = append_str(p, e, " tested=");
    p = append_u32(p, e, ctx->tested_count);
    p = append_str(p, e, " h=");
    p = append_hex32(p, e, (u32)ctx->last_h);
    p = append_str(p, e, " vrc=");
    p = append_hex32(p, e, (u32)ctx->last_vrc);
    p = append_str(p, e, " psz=");
    p = append_hex64(p, e, ctx->last_psz);
    if (ctx->has_first_rw) {
        p = append_str(p, e, " rw=[");
        for (u32 i = 0; i < 8u; i++) {
            if (i > 0u) p = append_str(p, e, ",");
            p = append_hex32(p, e, ctx->first_rw_words[i]);
        }
        p = append_str(p, e, "]");
    }
    for (u32 i = 0; i < ctx->sample_count; i++) {
        p = append_str(p, e, " [");
        p = append_hex64(p, e, ctx->samples[i].base);
        p = append_str(p, e, "+");
        p = append_hex64(p, e, ctx->samples[i].size);
        p = append_str(p, e, " t=");
        p = append_u32(p, e, ctx->samples[i].type);
        p = append_str(p, e, "]");
    }
    p = append_str(p, e, "\n");
    *p = '\0';
    write_sd_log(msg);
}

/* Dynamically resolve Nintendo's Switch 1 compat refcounted nn::codec::video singleton
 * (zero hardcoded firmware offsets, zero hooks!) so Switch 1 in-game movies and our H.264
 * encoder share the single 0x3fa creator factory concurrently without 0x000200F3 aborts! */
static bool is_readable_range(u64 addr, u64 size) {
    if (addr == 0ULL || size == 0ULL) return false;
    MemoryInfo mi = {0};
    u32 pi = 0;
    if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) return false;
    return (mi.perm & Perm_R) != 0u && addr >= mi.addr && (addr + size) <= (mi.addr + mi.size);
}

static size_t find_paciasp_or_prologue(const u32* code, size_t idx, size_t max_back) {
    size_t min_k = (idx > max_back) ? (idx - max_back) : 0u;
    size_t k = idx;
    while (true) {
        if (code[k] == 0xD503237Fu) return k; /* PACIBSP */
        if (k == min_k) break;
        k--;
    }
    size_t e = find_func_entry(code, idx);
    if (e != (size_t)-1 && e > 0u && (code[e - 1u] == 0xD503237Fu || code[e - 1u] == 0xD503245Fu)) {
        e--;
    }
    return e;
}

static size_t find_branch_to_pc(const u32* code, u64 rx_base, size_t n_insns, u64 target_pc, size_t start_idx) {
    for (size_t c = start_idx; c < n_insns; c++) {
        u32 ci = code[c];
        if ((ci & 0x7C000000u) != 0x14000000u) continue; /* B or BL */
        s32 imm26 = (s32)(ci & 0x03FFFFFFu);
        if (imm26 & 0x02000000) imm26 |= (s32)0xFC000000u;
        if (rx_base + (u64)c * 4ULL + (u64)((s64)imm26 << 2) == target_pc) {
            return c;
        }
    }
    return (size_t)-1;
}

/* Verify exact 7-instruction 0-arg wrapper:
 *   paciasp; stp x29,x30,[sp,#-0x10]!; mov x29,sp; bl GetSingleton; ldp x29,x30,[sp],#0x10; autiasp; b Target */
static bool is_zero_arg_singleton_wrapper(const u32* code, size_t b_idx, size_t* out_entry, u64 rx_base, u64* out_get_singleton) {
    if (b_idx < 6u) return false;
    if ((code[b_idx] & 0xFC000000u) != 0x14000000u) return false;       /* B (unconditional tail-call) */
    if (code[b_idx - 1u] != 0xD50323FFu) return false;                  /* AUTIASP */
    if (code[b_idx - 2u] != 0xA8C17BFDu) return false;                  /* LDP x29, x30, [sp], #0x10 */
    if ((code[b_idx - 3u] & 0xFC000000u) != 0x94000000u) return false;  /* BL GetSingleton */
    if (code[b_idx - 4u] != 0x910003FDu) return false;                  /* MOV x29, sp */
    if (code[b_idx - 5u] != 0xA9BF7BFDu) return false;                  /* STP x29, x30, [sp, #-0x10]! */
    if (code[b_idx - 6u] != 0xD503237Fu) return false;                  /* PACIASP */
    *out_entry = b_idx - 6u;
    if (out_get_singleton) {
        s32 imm26 = (s32)(code[b_idx - 3u] & 0x03FFFFFFu);
        if (imm26 & 0x02000000) imm26 |= (s32)0xFC000000u;
        *out_get_singleton = rx_base + (u64)(b_idx - 3u) * 4ULL + (u64)((s64)imm26 << 2);
    }
    return true;
}

/* Verify exact 0-arg Initialize() shape:
 *   ... (no x0 read) ...; bl GetSingleton; bl InitializeImpl   (OR tail-call b InitializeImpl) */
static bool is_zero_arg_init_wrapper(const u32* code, size_t c_idx, u64 rx_base, u64 expected_get_singleton) {
    if (expected_get_singleton == 0ULL) return false;
    size_t dummy = 0;
    u64 gs = 0;
    if (is_zero_arg_singleton_wrapper(code, c_idx, &dummy, rx_base, &gs)) {
        return gs == expected_get_singleton;
    }
    /* Non-tail-call shape (verified on FW 23.0.1):
     *   paciasp; sub sp, sp, #imm; stp x29, x30, ...; add x29, sp, ...; bl GetSingleton; bl InitializeImpl */
    if (c_idx < 5u) return false;
    if ((code[c_idx] & 0xFC000000u) != 0x94000000u) return false;      /* BL InitializeImpl */
    if ((code[c_idx - 1u] & 0xFC000000u) != 0x94000000u) return false; /* BL GetSingleton */
    s32 imm26 = (s32)(code[c_idx - 1u] & 0x03FFFFFFu);
    if (imm26 & 0x02000000) imm26 |= (s32)0xFC000000u;
    u64 tgt = rx_base + (u64)(c_idx - 1u) * 4ULL + (u64)((s64)imm26 << 2);
    if (tgt != expected_get_singleton) return false;
    /* Confirm paciasp precedes within 6 instructions */
    for (size_t k = 2u; k <= 6u && c_idx >= k; k++) {
        if (code[c_idx - k] == 0xD503237Fu) return true;
    }
    return false;
}

static void resolve_compat_codec_singleton_once(u64 rx_base, u64 rx_size) {
    if (g_logged_compat_probe) return;
    g_logged_compat_probe = true;
    memset(&g_compat_codec, 0, sizeof(g_compat_codec));

    if (rx_base == 0ULL || rx_size < 16ULL || !is_readable_range(rx_base, rx_size)) return;
    const u32* code = (const u32*)(uintptr_t)rx_base;
    size_t n_insns = (size_t)(rx_size / 4ULL);

    size_t fn_3fa = (size_t)-1;
    size_t fn_3fb = (size_t)-1;
    for (size_t i = 0; i < n_insns && (fn_3fa == (size_t)-1 || fn_3fb == (size_t)-1); i++) {
        u32 insn = code[i];
        bool is_3fa = (fn_3fa == (size_t)-1 && (insn & 0x7FFFFFE0u) == 0x52807F40u);
        bool is_3fb = (fn_3fb == (size_t)-1 && (insn & 0x7FFFFFE0u) == 0x52807F60u);
        if (!is_3fa && !is_3fb) continue;
        if (!has_mrs_tpidrro_in_func(code, n_insns, i)) continue;
        size_t e = find_paciasp_or_prologue(code, i, 48u);
        if (e == (size_t)-1) continue;
        if (is_3fa) fn_3fa = e;
        else fn_3fb = e;
    }

    size_t fin_impl_entry  = (size_t)-1;
    size_t fini_wrap_entry = (size_t)-1;
    u64    get_sing_pc     = 0ULL;
    u64    creator_h_addr  = 0ULL;

    /* 1. Resolve FinalizeImpl & GetSingleton() from FN_3FB -> FinalizeImpl -> Finalize() */
    if (fn_3fb != (size_t)-1) {
        size_t bl_3fb = find_branch_to_pc(code, rx_base, n_insns, rx_base + (u64)fn_3fb * 4ULL, 0u);
        if (bl_3fb != (size_t)-1) {
            fin_impl_entry = find_paciasp_or_prologue(code, bl_3fb, 128u);
            if (fin_impl_entry != (size_t)-1) {
                size_t pos = 0u;
                while (pos < n_insns) {
                    size_t c = find_branch_to_pc(code, rx_base, n_insns, rx_base + (u64)fin_impl_entry * 4ULL, pos);
                    if (c == (size_t)-1) break;
                    if (is_zero_arg_singleton_wrapper(code, c, &fini_wrap_entry, rx_base, &get_sing_pc)) {
                        break;
                    }
                    pos = c + 1u;
                }
            }
        }
    }

    /* 2. Resolve creator_handle_ptr (ADRP+ADD right after bl FN_3FA) AND InitializeImpl (verified via 0-arg wrapper) */
    size_t init_impl_entry = (size_t)-1;
    bool   init_verified   = false;
    if (fn_3fa != (size_t)-1) {
        size_t bl_3fa = find_branch_to_pc(code, rx_base, n_insns, rx_base + (u64)fn_3fa * 4ULL, 0u);
        if (bl_3fa != (size_t)-1) {
            /* Extract global creator holder address: first ADRP xD + ADD xD, xD, #imm12 after bl_3fa */
            size_t a_end = (bl_3fa + 16u < n_insns) ? (bl_3fa + 16u) : n_insns;
            for (size_t k = bl_3fa + 1u; k + 1u < a_end; k++) {
                u32 insn = code[k];
                if ((insn & 0x9F000000u) != 0x90000000u) continue; /* ADRP */
                u32 rd = insn & 0x1Fu;
                if (rd == 31u) continue;
                u32 insn2 = code[k + 1u];
                if ((insn2 & 0xFF800000u) == 0x91000000u &&
                    ((insn2 >> 5) & 0x1Fu) == rd && (insn2 & 0x1Fu) == rd) {
                    s64 immhi = (s32)((insn >> 5) & 0x7FFFFu);
                    if (immhi & 0x40000LL) immhi |= ~0x7FFFFLL;
                    u64 immlo = (u64)((insn >> 29) & 3u);
                    u64 pc    = rx_base + (u64)k * 4ULL;
                    u64 page  = (pc & ~0xFFFULL) + (u64)(((immhi << 2) | (s64)immlo) << 12);
                    u32 imm12 = (insn2 >> 10) & 0xFFFu;
                    u32 shift = (insn2 >> 22) & 1u;
                    u64 holder = page + ((u64)imm12 << (shift ? 12u : 0u));
                    MemoryInfo rwm = {0};
                    u32 rwpi = 0;
                    if ((holder & 3ULL) == 0ULL &&
                        R_SUCCEEDED(svcQueryMemory(&rwm, &rwpi, holder + 4ULL)) &&
                        (rwm.perm & Perm_Rw) == Perm_Rw &&
                        holder + 4ULL >= rwm.addr &&
                        holder + 8ULL <= rwm.addr + rwm.size) {
                        creator_h_addr = holder + 4ULL;
                    }
                    break;
                }
            }

            /* FN_3FA -> DoFirstTimeOpen -> InitializeImpl -> verified by 0-arg Initialize() wrapper */
            size_t do_open = find_paciasp_or_prologue(code, bl_3fa, 256u);
            if (do_open != (size_t)-1) {
                size_t bl_open = find_branch_to_pc(code, rx_base, n_insns, rx_base + (u64)do_open * 4ULL, 0u);
                if (bl_open != (size_t)-1) {
                    init_impl_entry = find_paciasp_or_prologue(code, bl_open, 128u);
                    if (init_impl_entry != (size_t)-1 && get_sing_pc != 0ULL) {
                        size_t pos = 0u;
                        while (pos < n_insns) {
                            size_t c = find_branch_to_pc(code, rx_base, n_insns,
                                                         rx_base + (u64)init_impl_entry * 4ULL, pos);
                            if (c == (size_t)-1) break;
                            if (is_zero_arg_init_wrapper(code, c, rx_base, get_sing_pc)) {
                                init_verified = true;
                                break;
                            }
                            pos = c + 1u;
                        }
                    }
                }
            }
        }
    }

    bool get_sing_valid = (get_sing_pc >= rx_base &&
                           get_sing_pc < rx_base + rx_size &&
                           (get_sing_pc & 3ULL) == 0ULL);
    if (init_verified && init_impl_entry != (size_t)-1 && fin_impl_entry != (size_t)-1 &&
        get_sing_valid && creator_h_addr != 0ULL) {
        g_compat_codec.get_singleton      = (CompatGetSingletonFn)(uintptr_t)get_sing_pc;
        g_compat_codec.init_impl          = (CompatInitImplFn)(uintptr_t)(rx_base + (u64)init_impl_entry * 4ULL);
        g_compat_codec.fini_impl          = (CompatFiniImplFn)(uintptr_t)(rx_base + (u64)fin_impl_entry * 4ULL);
        g_compat_codec.creator_handle_ptr = (const volatile Handle*)(uintptr_t)creator_h_addr;
        g_compat_codec.valid              = true;
    }

    {
        char msg[256];
        char* p = msg;
        char* e = msg + sizeof(msg) - 1;
        p = append_str(p, e, "[s2-sw1-h264] COMPAT_SINGLETON ok=");
        p = append_u32(p, e, g_compat_codec.valid ? 1u : 0u);
        p = append_str(p, e, " gs=");
        p = append_hex32(p, e, get_sing_pc != 0ULL ? (u32)(get_sing_pc - rx_base) : 0u);
        p = append_str(p, e, " iimpl=");
        p = append_hex32(p, e, init_impl_entry != (size_t)-1 ? (u32)(init_impl_entry * 4u) : 0u);
        p = append_str(p, e, " fimpl=");
        p = append_hex32(p, e, fin_impl_entry != (size_t)-1 ? (u32)(fin_impl_entry * 4u) : 0u);
        p = append_str(p, e, " hptr=");
        p = append_hex64(p, e, creator_h_addr);
        p = append_str(p, e, "\n");
        *p = '\0';
        write_sd_log(msg);
    }
}

/* --- Drain 0x7e H.264 output & relay to 003a (cmd 2) --- */

#define S2_ENC_RESULT_EAGAIN        0x001CF06Fu
#define S2_ENC_RESULT_OUT_TOO_SMALL 0x000FA86Fu /* VIDENC_RESULT_OUTPUT_TOO_SMALL = MAKERESULT(111, 2004) */

static bool drain_and_relay_h264(void* tls, Handle enc_svc, u8* out_buf, size_t* enc_out_cap_io,
                                 u32* stat_too_small, u64* last_active_tick_io, u64 suspend_gap_ticks,
                                 bool* out_suspended, Result* out_relay_rc, bool* out_fatal) {
    *out_fatal = false;
    if (out_relay_rc) *out_relay_rc = 0;
    bool drained_any = false;
    for (int p = 0; p < 8; p++) {
        if (!is_app_in_focus()) {
            *out_fatal = true;
            break;
        }
        u64 t_before_7e = sw1_get_tick();
        if (last_active_tick_io && suspend_gap_ticks != 0ULL &&
            (t_before_7e < *last_active_tick_io || (t_before_7e - *last_active_tick_io) >= suspend_gap_ticks)) {
            if (out_suspended) *out_suspended = true;
            *out_fatal = true;
            break;
        }
        size_t cur_cap = *enc_out_cap_io;
        PocEncoderOutputMeta ometa = {0};
        poc_pack_enc_read_output(tls, out_buf, cur_cap);
        Result grc = svcSendSyncRequest(enc_svc);
        if (R_FAILED(grc)) {
            *out_fatal = true;
            break;
        }
        u32 gres = poc_parse_enc_read_output(tls, &ometa);
        if (gres == S2_ENC_RESULT_EAGAIN)
            break;
        if (gres == S2_ENC_RESULT_OUT_TOO_SMALL) {
            /* 0081:0xbf080 re-queues the oversized packet at the queue head when buffer < packet size.
             * Retry once at max staging cap if clamped; at max cap it is permanently stuck, so recycle. */
            if (cur_cap < S2_OUT_STAGE_CAP) {
                *enc_out_cap_io = S2_OUT_STAGE_CAP;
                continue;
            }
            if (stat_too_small) {
                if (*stat_too_small == 0u) {
                    write_sd_log("[s2-sw1-h264] DRAIN_TOO_SMALL ipc=0xFA86F\n");
                }
                (*stat_too_small)++;
            }
            *out_fatal = true;
            break;
        }
        if (gres != 0u) {
            *out_fatal = true;
            break;
        }
        if (ometa.actual_bytes == 0u || ometa.actual_bytes > cur_cap)
            break;
        drained_any = true;
        if (ometa.actual_bytes > S2_RELAY_MAX) {
            if (ometa.remaining_count == 0ULL)
                break;
            continue;
        }

        u64 t_after_7e = sw1_get_tick();
        if (!is_app_in_focus()) {
            *out_fatal = true;
            break;
        }
        if (last_active_tick_io && suspend_gap_ticks != 0ULL &&
            (t_after_7e < *last_active_tick_io || (t_after_7e - *last_active_tick_io) >= suspend_gap_ticks)) {
            if (out_suspended) *out_suspended = true;
            *out_fatal = true;
            break;
        }

        bool is_idr = (ometa.flags & POC_ENC_FLAG_IDR) != 0;
        bool is_csd = (ometa.flags & POC_ENC_FLAG_CSD) != 0;
        Result rrc = 0;
        if (is_csd) {
            if (ometa.actual_bytes <= sizeof(g_csd_buf)) {
                memcpy(g_csd_buf, out_buf, (size_t)ometa.actual_bytes);
                g_csd_len = (size_t)ometa.actual_bytes;
            }
            rrc = relay_submit_h264(2u, S2_CAP_W, S2_CAP_H, out_buf, (size_t)ometa.actual_bytes);
        } else if (is_idr && g_csd_len > 0 && g_csd_len <= S2_OUT_CSD_HEADROOM &&
                   (g_csd_len + (size_t)ometa.actual_bytes) <= S2_RELAY_MAX) {
            u8* merged = out_buf - g_csd_len;
            memcpy(merged, g_csd_buf, g_csd_len);
            rrc = relay_submit_h264(3u, S2_CAP_W, S2_CAP_H, merged, g_csd_len + (size_t)ometa.actual_bytes);
        } else {
            rrc = relay_submit_h264(is_idr ? 1u : 0u, S2_CAP_W, S2_CAP_H, out_buf, (size_t)ometa.actual_bytes);
        }
        if (R_FAILED(rrc)) {
            if (out_relay_rc) *out_relay_rc = rrc;
            *out_fatal = true;
            break;
        }
        if (last_active_tick_io) {
            *last_active_tick_io = sw1_get_tick();
        }
        /* 0081:0xbf080 reports exact remaining queued packets at tls+0x14; skip redundant EAGAIN IPC when 0. */
        if (ometa.remaining_count == 0ULL)
            break;
    }
    return drained_any;
}

static bool silent_drain_h264(void* tls, Handle enc_svc, u8* out_buf, size_t* enc_out_cap_io) {
    for (int p = 0; p < 16; p++) {
        size_t cur_cap = *enc_out_cap_io;
        PocEncoderOutputMeta ometa = {0};
        poc_pack_enc_read_output(tls, out_buf, cur_cap);
        Result grc = svcSendSyncRequest(enc_svc);
        if (R_FAILED(grc)) return false;
        u32 gres = poc_parse_enc_read_output(tls, &ometa);
        if (gres == S2_ENC_RESULT_EAGAIN) return true;
        if (gres == S2_ENC_RESULT_OUT_TOO_SMALL) {
            if (cur_cap < S2_OUT_STAGE_CAP) {
                *enc_out_cap_io = S2_OUT_STAGE_CAP;
                continue;
            }
            return false;
        }
        if (gres != 0u) return false;
        if (ometa.actual_bytes == 0u || ometa.actual_bytes > cur_cap) return true;
        if ((ometa.flags & POC_ENC_FLAG_CSD) != 0 && ometa.actual_bytes <= sizeof(g_csd_buf)) {
            memcpy(g_csd_buf, out_buf, (size_t)ometa.actual_bytes);
            g_csd_len = (size_t)ometa.actual_bytes;
        }
        if (ometa.remaining_count == 0ULL) return true;
    }
    return true;
}

/* In-Place Suspend Recovery: silently discard stale pre-HOME 0081 outputs, sleep 160 ms checking focus
 * (0 packets sent & 0 WAIT_SLOT calls -> 0 Kirby close flash), re-drain residual pre-HOME packets,
 * confirm viewer active, sync bitrate config, then force IDR via 0x7f. */
static bool recover_from_suspend_in_place(void* tls, Handle enc_svc, u8* out_buf, size_t* enc_out_cap_io,
                                          u32* active_bitrate_io, u32* cur_enc_bitrate_io,
                                          bool* bitrate_scaled_high_fps_io, u64* last_measured_fps_io,
                                          u32* last_seq_io, u64* last_active_tick_io,
                                          u32* fps_win_frames_io, u64* fps_win_start_tick_io,
                                          bool* out_fast_retry, const char** out_fail_stage) {
    *out_fast_retry = false;
    if (!silent_drain_h264(tls, enc_svc, out_buf, enc_out_cap_io)) {
        *out_fast_retry = true;
        *out_fail_stage = "SUSP_DRAIN";
        return false;
    }
    for (int i = 0; i < 16; i++) {
        if (!is_app_in_focus_uncached()) {
            *out_fail_stage = "FOCUS_LOST";
            return false;
        }
        svcSleepThread(10000000ULL);
    }
    if (!is_app_in_focus_uncached()) {
        *out_fail_stage = "FOCUS_LOST";
        return false;
    }
    if (!silent_drain_h264(tls, enc_svc, out_buf, enc_out_cap_io)) {
        *out_fast_retry = true;
        *out_fail_stage = "SUSP_DRAIN";
        return false;
    }
    /* Require cached SPS/PPS before in-place resume; if missing, force fresh cold 0081 CSD+IDR */
    if (g_csd_len == 0) {
        *out_fast_retry = true;
        *out_fail_stage = "SUSP_NO_CSD";
        return false;
    }
    u32 viewer_active = 0u;
    if (R_FAILED(relay_poll_viewer(&viewer_active)) || viewer_active == 0u) {
        *out_fail_stage = "VIEWER_DISC";
        return false;
    }
    {
        S2RelayConfigOut cfg;
        if (R_SUCCEEDED(relay_get_config(&cfg)) &&
            cfg.bitrate_bps >= 2000000u && cfg.bitrate_bps <= 100000000u) {
            *active_bitrate_io = cfg.bitrate_bps;
        }
    }
    u32 desired_bitrate = *active_bitrate_io;
    *bitrate_scaled_high_fps_io = false;
    *last_measured_fps_io       = 60ULL;
    if (enc_set_dynamic_bitrate_7f(tls, enc_svc, desired_bitrate, true) != 0u) {
        *out_fast_retry = true;
        *out_fail_stage = "SUSP_7F";
        return false;
    }
    *cur_enc_bitrate_io    = desired_bitrate;
    *last_seq_io           = 0u;
    *last_active_tick_io   = sw1_get_tick();
    *fps_win_frames_io     = 0u;
    *fps_win_start_tick_io = *last_active_tick_io;
    return true;
}

static inline bool sw1_is_transient_relay_rc(Result rrc) {
    return rrc == MAKERESULT(Module_Libnx, LibnxError_NotInitialized) ||
           rrc == MAKERESULT(Module_Libnx, LibnxError_IoError) ||
           rrc == MAKERESULT(Module_Libnx, LibnxError_Timeout);
}

/* --- Streaming session: 003a ACQUIRE_TMEM/WAIT_SLOT -> borrowed 0081 NVENC -> SUBMIT_H264 --- */

typedef enum {
    SW1_SESS_ERR          = 0,
    SW1_SESS_CLEAN        = 1,
    SW1_SESS_RES_MISMATCH = 2,
    SW1_SESS_SUSPENDED    = 3,
    SW1_SESS_FAST_RETRY   = 4,
} Sw1SessionExit;

static Sw1SessionExit stream_sw1_h264_session(Handle gsv1_user, const char* handle_src) {
    void* tls = armGetTls();
    Result rc = 0;
    u32 ipc_res = 0;
    const char* fail_stage = "OK";
    bool clean_disconnect = false;
    bool res_mismatch = false;
    bool suspended = false;
    bool fast_retry = false;

    Handle enc_creator = INVALID_HANDLE, enc_svc = INVALID_HANDLE, enc_ev = INVALID_HANDLE;
    Handle tmem_work = INVALID_HANDLE, tmem_pool1 = INVALID_HANDLE;
    S2RelayTmemOut tmem_info = {0};

    u32 mp_enc = 0, enc_img_id = 0, req_out_size = 0;
    u64 pool1_sz = 0;
    bool tmem_acquired = false, enc_opened = false, enc_inited = false, enc_started = false;
    bool enc_shared_singleton = false, enc_sw2_codec_inited = false;
    void* compat_singleton = NULL;

    u32 frame_idx = 0u;
    u32 stat_frames = 0u;
    u64 wait_us_sum = 0u;
    u64 enc_us_sum = 0u;
    u64 enc_us_min = ~0ULL;
    u64 enc_us_max = 0u;
    u32 stat_busy = 0u;
    u32 stat_too_small = 0u;

    /* 1. Lease zero-copy TransferMemory (24 MiB work + 10 MiB 3-slot pool1) from 003a */
    if (!is_app_in_focus_uncached()) {
        fail_stage = "FOCUS_LOST";
        clean_disconnect = true;
        goto cleanup;
    }
    rc = relay_acquire_tmem(&tmem_info, &tmem_work, &tmem_pool1);
    if (R_FAILED(rc)) {
        if (rc == MAKERESULT(Module_Libnx, LibnxError_NotInitialized)) {
            fail_stage = "VIEWER_DISC";
            clean_disconnect = true;
        } else if (rc == MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized)) {
            fail_stage = "ACQ_BUSY";
            fast_retry = true;
        } else {
            fail_stage = "ACQ_TMEM";
        }
        goto cleanup;
    }
    tmem_acquired = true;

    if (tmem_work == INVALID_HANDLE || tmem_pool1 == INVALID_HANDLE ||
        tmem_info.work_size == 0u || tmem_info.pool_size == 0u ||
        tmem_info.num_slots == 0u || tmem_info.slot_stride == 0u) {
        fail_stage = "TMEM_BAD";
        goto cleanup;
    }

    /* One-shot init breadcrumb so crashes inside 0x3fa/0x74/0x75 leave a trace in the appended log */
    {
        u64 pid_val = 0;
        svcGetInfo(&pid_val, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
        char msg[160];
        char* p = msg;
        char* e = msg + sizeof(msg) - 1;
        p = append_str(p, e, "[s2-sw1-h264] PRE_3FA tid=");
        p = append_hex32(p, e, (u32)(pid_val >> 32));
        p = append_str(p, e, "_");
        p = append_hex32(p, e, (u32)(pid_val & 0xFFFFFFFFu));
        p = append_str(p, e, " src=");
        p = append_str(p, e, handle_src ? handle_src : "NONE");
        p = append_str(p, e, "\n");
        *p = '\0';
        write_sd_log(msg);
    }

    /* 2. Open VideoEncoderService:
     *    (a) Switch 2 native refcounted nn::codec::video (matches s2-game-h264; shares 0x3fa with cutscenes!)
     *    (b) Switch 1 compat layer refcounted singleton (shares 0x3fa with SW1 movies!)
     *    (c) Raw 0x3fa + 0x11 fallback if neither SDK wrapper is present. */
    if (nnCodecVideoInitialize && nnCodecVideoFinalize && (nnCodecCreateEncV1 || nnCodecCreateEncV2)) {
        nnCodecVideoInitialize();
        enc_sw2_codec_inited = true;
        u32 enc_u32 = 0u;
        rc = nnCodecCreateEncV1 ? nnCodecCreateEncV1(&enc_u32) : nnCodecCreateEncV2(&enc_u32);
        enc_svc = (Handle)enc_u32;
        if (R_FAILED(rc) || enc_svc == INVALID_HANDLE) {
            fail_stage = "SW2_CODEC";
            goto cleanup;
        }
    } else if (g_compat_codec.valid) {
        compat_singleton = g_compat_codec.get_singleton();
        MemoryInfo smi = {0};
        u32 spi = 0;
        u64 saddr = (u64)(uintptr_t)compat_singleton;
        if (!compat_singleton || (saddr & 3ULL) != 0ULL ||
            R_FAILED(svcQueryMemory(&smi, &spi, saddr)) ||
            (smi.perm & Perm_Rw) != Perm_Rw ||
            saddr < smi.addr || saddr + 8ULL > smi.addr + smi.size) {
            compat_singleton = NULL;
            rc = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
            fail_stage = "COMPAT_SING";
            goto cleanup;
        }
        rc = g_compat_codec.init_impl(compat_singleton);
        if (R_FAILED(rc)) {
            fail_stage = "COMPAT_INIT";
            goto cleanup;
        }
        enc_shared_singleton = true;
        Handle shared_h = *g_compat_codec.creator_handle_ptr;
        if (is_valid_horizon_handle(shared_h)) {
            enc_creator = shared_h;
            rc = 0;
        } else {
            rc = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
            fail_stage = "COMPAT_CREATOR";
            goto cleanup;
        }
        if (R_FAILED(rc = tipc_call_0_move(enc_creator, 0x11, &enc_svc)) || enc_svc == INVALID_HANDLE) {
            fail_stage = "ENC_11";
            goto cleanup;
        }
    } else {
        for (int attempt = 0; attempt < 10; attempt++) {
            if (!is_app_in_focus()) {
                fail_stage = "FOCUS_LOST";
                clean_disconnect = true;
                goto cleanup;
            }
            rc = tipc_call_0_move(gsv1_user, 0x3fa, &enc_creator);
            if (R_SUCCEEDED(rc)) break;
            if ((u32)rc != 0x2f3u && (u32)rc != 0x280f3u) break;
            svcSleepThread(50000000ULL);
        }
        if (R_FAILED(rc) || enc_creator == INVALID_HANDLE) { fail_stage = "ENC_3FA"; goto cleanup; }
        enc_opened = true;
        if (R_FAILED(rc = tipc_call_0_move(enc_creator, 0x11, &enc_svc)) || enc_svc == INVALID_HANDLE) {
            fail_stage = "ENC_11";
            goto cleanup;
        }
    }

    /* 3. Attach 003a-owned work tmem (0x74), configure OunceDVR 1080p60 params (0x75), event (0x14), outsize (0x76), start (0x15) */
    poc_pack_enc_attach_tmem(tls, tmem_work, (size_t)tmem_info.work_size, 0u);
    rc = svcSendSyncRequest(enc_svc);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_result(tls) : 1u;
    if (R_FAILED(rc) || ipc_res != 0u) { fail_stage = "ENC_74"; goto cleanup; }
    close_raw(&tmem_work); /* 0081 & 003a hold their own KTransferMemory refs; free game handle immediately */
    enc_inited = true;

    u32 active_bitrate = S2_BITRATE;
    {
        S2RelayConfigOut cfg;
        if (R_SUCCEEDED(relay_get_config(&cfg)) && cfg.bitrate_bps >= 2000000u && cfg.bitrate_bps <= 100000000u) {
            active_bitrate = cfg.bitrate_bps;
        }
    }

    static const char kMimeAvc[16] __attribute__((aligned(16))) = "video/avc";
    PocEncoderConfig ecfg;
    memset(&ecfg, 0, sizeof(ecfg));
    ecfg.width           = S2_CAP_W;
    ecfg.height          = S2_CAP_H;
    ecfg.target_bitrate  = active_bitrate;
    ecfg.bitrate_mode    = 0u;
    ecfg.quality_qp      = 0;
    ecfg.profile         = 4u;                         /* High */
    ecfg.level           = 0x2000u;                    /* L4.2 / L5.0 */
    ecfg.hw_preset_level = 4u;                         /* UltraFast (Nintendo lrp 1080p60; 1 ref frame) */
    ecfg.idr_interval    = 60;                         /* GOP = 60 */
    ecfg.low_buffer      = 1u;
    /* 0081:0xbcdd0 param_2[0xe] (+0x38) = VirtualBufferSize in bits; cap <= 8 Mbits (1 MB) */
    ecfg.max_bitrate     = (int32_t)sw1_calc_vbv_bits(active_bitrate);
    poc_pack_enc_configure(tls, kMimeAvc, 10u, &ecfg);
    rc = svcSendSyncRequest(enc_svc);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_result(tls) : 1u;
    if (R_FAILED(rc) || ipc_res != 0u) { fail_stage = "ENC_75"; goto cleanup; }

    if (R_FAILED(rc = tipc_call_0_move(enc_svc, 0x14, &enc_ev)) || enc_ev == INVALID_HANDLE) {
        fail_stage = "ENC_14";
        goto cleanup;
    }
    close_raw(&enc_ev); /* 0x14 completed; busy-retry uses 2ms sleep fallback so we save a kernel handle */
    if (R_FAILED(rc = tipc_enc_outsize_76(enc_svc, &req_out_size))) { fail_stage = "ENC_76"; goto cleanup; }
    if (!is_app_in_focus_uncached()) { fail_stage = "FOCUS_LOST"; clean_disconnect = true; goto cleanup; }
    if (R_FAILED(rc = tipc_call_0(enc_svc, 0x15)))                  { fail_stage = "ENC_15"; goto cleanup; }
    enc_started = true;

    /* 4. Bind 003a-owned NV12 Pitch-Linear EncodeImagePool on 0081 (0x453 -> 0x7f -> 0x81 -> 0x403) */
    rc = gsv1_get_pool_size_453(gsv1_user, S2_CAP_W, S2_CAP_H, tmem_info.num_slots, &pool1_sz);
    if (R_FAILED(rc) || pool1_sz == 0ULL || pool1_sz > (u64)tmem_info.pool_size) {
        fail_stage = "POOL_SZ";
        goto cleanup;
    }

    poc_pack_alloc_mempool(tls, 3u, (size_t)tmem_info.pool_size);
    rc = svcSendSyncRequest(gsv1_user);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_u32_reply(tls, &mp_enc) : 1u;
    if (R_FAILED(rc) || ipc_res != 0u || mp_enc == 0u) { fail_stage = "MP_ENC"; goto cleanup; }

    poc_pack_map_mempool_tmem(tls, tmem_pool1, mp_enc, (size_t)tmem_info.pool_size, 0ULL);
    rc = svcSendSyncRequest(gsv1_user);
    ipc_res = R_SUCCEEDED(rc) ? poc_parse_result(tls) : 1u;
    if (R_FAILED(rc) || ipc_res != 0u) { fail_stage = "MAP_ENC"; goto cleanup; }
    close_raw(&tmem_pool1); /* 0081 & 003a hold their own KTransferMemory refs; free game handle immediately */

    if (R_FAILED(rc = gsv1_create_pool_403(gsv1_user, S2_CAP_W, S2_CAP_H, tmem_info.num_slots, mp_enc, &enc_img_id)) ||
        enc_img_id == 0u) {
        fail_stage = "ENC_403";
        goto cleanup;
    }

    /* 5. Static .bss output buffer (0 B dynamic heap; 4 KiB CSD prepend headroom before out_buf) */
    u8* out_buf = g_out_stage + S2_OUT_CSD_HEADROOM;
    size_t enc_out_cap = S2_OUT_STAGE_CAP;
    if (req_out_size > 0u) {
        size_t req_aligned = ((size_t)req_out_size + 0xFFFu) & ~(size_t)0xFFFu;
        if (req_aligned > 0u && req_aligned < enc_out_cap) {
            enc_out_cap = req_aligned;
        }
    }

    g_csd_len = 0;
    u32 last_seq = 0u;
    u32 slot_idx = 0u;
    u32 busy_streak = 0u;
    u64 tick_hz = sw1_get_tick_freq();
    u64 suspend_gap_ticks = tick_hz / 2ULL; /* 500 ms (HOME/X->Close in-place suspend guard) */
    u64 session_start_tick = sw1_get_tick();
    u64 last_active_tick = session_start_tick;
    bool use_live_cfg = true;
    u32 cur_enc_bitrate = active_bitrate;
    bool bitrate_scaled_high_fps = false;
    u64 last_measured_fps = 60ULL;
    u32 fps_win_frames = 0u;
    u64 fps_win_start_tick = session_start_tick;

    {
        char msg[224];
        char* p = msg;
        char* e = msg + sizeof(msg) - 1;
        p = append_str(p, e, "[s2-sw1-h264] STREAMING 1920x1080 src=");
        p = append_str(p, e, handle_src ? handle_src : "NONE");
        p = append_str(p, e, " tmem slots=");
        p = append_u32(p, e, tmem_info.num_slots);
        p = append_str(p, e, " work_mb=");
        p = append_u32(p, e, tmem_info.work_size >> 20);
        p = append_str(p, e, " pool_mb=");
        p = append_u32(p, e, tmem_info.pool_size >> 20);
        p = append_str(p, e, " req_out=");
        p = append_hex32(p, e, req_out_size);
        p = append_str(p, e, "\n");
        *p = '\0';
        write_sd_log(msg);
    }

    /* 6. Main loop: pre-drain -> 003a WAIT_SLOT (writes NV12 directly into pool1[slot]) -> pre-drain -> 0x7c -> drain & relay
     * Note on GsvNativeSync reuse fence (0x7c reply): 0081:0x44560 enforces a single SyncSession
     * per gsv1_user root (*(lVar33 + 0xac0), returning 0x200F3 on a second 0xda open), and 0081
     * exposes no direct counter-read command on gsv1_user or enc_svc. Because SW1 games borrow the
     * compat layer's gsv1_user, we must NEVER call 0xda on it; pre-drain + slot_idx++ across the
     * 3-slot NV12 ring keeps in-flight input slots protected. */
    while (is_app_in_focus()) {
        {
            u64 now_tick = sw1_get_tick();
            if (now_tick < last_active_tick || (now_tick - last_active_tick) >= suspend_gap_ticks) {
                if (recover_from_suspend_in_place(tls, enc_svc, out_buf, &enc_out_cap,
                                                  &active_bitrate, &cur_enc_bitrate,
                                                  &bitrate_scaled_high_fps, &last_measured_fps,
                                                  &last_seq, &last_active_tick,
                                                  &fps_win_frames, &fps_win_start_tick,
                                                  &fast_retry, &fail_stage)) {
                    continue;
                }
                if (!fast_retry) clean_disconnect = true;
                break;
            }
            last_active_tick = now_tick;
        }

        /* Drain completed H.264 packets BEFORE WAIT_SLOT so NVENC frees input slots first */
        if (!is_app_in_focus()) { fail_stage = "FOCUS_LOST"; clean_disconnect = true; break; }
        bool pre_wait_fatal = false;
        Result pre_wait_rrc = 0;
        drain_and_relay_h264(tls, enc_svc, out_buf, &enc_out_cap, &stat_too_small,
                             &last_active_tick, suspend_gap_ticks, &suspended, &pre_wait_rrc, &pre_wait_fatal);
        if (suspended) {
            suspended = false;
            if (recover_from_suspend_in_place(tls, enc_svc, out_buf, &enc_out_cap,
                                              &active_bitrate, &cur_enc_bitrate,
                                              &bitrate_scaled_high_fps, &last_measured_fps,
                                              &last_seq, &last_active_tick,
                                              &fps_win_frames, &fps_win_start_tick,
                                              &fast_retry, &fail_stage)) {
                continue;
            }
            if (!fast_retry) clean_disconnect = true;
            break;
        }
        if (pre_wait_fatal) {
            rc = pre_wait_rrc;
            if (!is_app_in_focus()) {
                fail_stage = "FOCUS_LOST";
                clean_disconnect = true;
            } else {
                fail_stage = "RELAY_END";
                if (sw1_is_transient_relay_rc(pre_wait_rrc) || stat_frames > 0u) fast_retry = true;
            }
            break;
        }
        if (!is_app_in_focus()) { fail_stage = "FOCUS_LOST"; clean_disconnect = true; break; }

        u32 enc_slot = slot_idx % tmem_info.num_slots;
        S2PullNv12Reply reply = {0};
        u64 t_wait0 = sw1_get_tick();
        u32 req_slot = use_live_cfg ? (enc_slot | S2_WAIT_SLOT_FLAG_LIVE_CFG) : enc_slot;
        Result prc = relay_wait_slot(last_seq, req_slot, &reply);
        if (use_live_cfg && prc == MAKERESULT(Module_Libnx, LibnxError_BadInput)) {
            use_live_cfg = false;
            prc = relay_wait_slot(last_seq, enc_slot, &reply);
        }
        u64 t_wait1 = sw1_get_tick();
        if (R_FAILED(prc)) {
            rc = prc;
            if (t_wait1 < last_active_tick || (t_wait1 - last_active_tick) >= suspend_gap_ticks) {
                if (recover_from_suspend_in_place(tls, enc_svc, out_buf, &enc_out_cap,
                                                  &active_bitrate, &cur_enc_bitrate,
                                                  &bitrate_scaled_high_fps, &last_measured_fps,
                                                  &last_seq, &last_active_tick,
                                                  &fps_win_frames, &fps_win_start_tick,
                                                  &fast_retry, &fail_stage)) {
                    rc = 0;
                    continue;
                }
                if (!fast_retry) clean_disconnect = true;
            } else if (prc == MAKERESULT(Module_Libnx, LibnxError_NotInitialized)) {
                fail_stage = "VIEWER_DISC";
                clean_disconnect = true;
            } else {
                fail_stage = "WAIT_FAIL";
                if (sw1_is_transient_relay_rc(prc) || stat_frames > 0u) fast_retry = true;
            }
            break;
        }
        if (!is_app_in_focus()) {
            fail_stage = "FOCUS_LOST";
            clean_disconnect = true;
            break;
        }
        if (t_wait1 < last_active_tick || (t_wait1 - last_active_tick) >= suspend_gap_ticks) {
            if (recover_from_suspend_in_place(tls, enc_svc, out_buf, &enc_out_cap,
                                              &active_bitrate, &cur_enc_bitrate,
                                              &bitrate_scaled_high_fps, &last_measured_fps,
                                              &last_seq, &last_active_tick,
                                              &fps_win_frames, &fps_win_start_tick,
                                              &fast_retry, &fail_stage)) {
                continue;
            }
            if (!fast_retry) clean_disconnect = true;
            break;
        }
        last_active_tick = t_wait1;

        /* CRITICAL: Handle live bitrate update BEFORE checking reply.bytes == 0u (avoids static-screen spin) */
        bool cfg_dirty = (reply.stride & S2_NV12_STRIDE_CFG_DIRTY) != 0u;
        reply.stride &= ~S2_NV12_STRIDE_CFG_DIRTY;
        if (cfg_dirty) {
            S2RelayConfigOut cfg;
            if (R_SUCCEEDED(relay_get_config(&cfg)) &&
                cfg.bitrate_bps >= 2000000u && cfg.bitrate_bps <= 100000000u) {
                active_bitrate = cfg.bitrate_bps;
                u32 desired_bitrate = active_bitrate;
                if (bitrate_scaled_high_fps && last_measured_fps > 70ULL) {
                    u64 scaled = ((u64)active_bitrate * 60ULL) / last_measured_fps;
                    if (scaled < 2000000ULL) scaled = 2000000ULL;
                    if (scaled > (u64)active_bitrate) scaled = (u64)active_bitrate;
                    desired_bitrate = (u32)scaled;
                }
                if (desired_bitrate != cur_enc_bitrate) {
                    if (enc_set_dynamic_bitrate_7f(tls, enc_svc, desired_bitrate, true) == 0u) {
                        cur_enc_bitrate = desired_bitrate;
                    }
                }
            }
        }

        if (reply.bytes != 0u && (reply.width != S2_CAP_W || reply.height != S2_CAP_H)) {
            fail_stage = "RES_MISMATCH";
            res_mismatch = true;
            break;
        }
        if (reply.bytes == 0u) {
            if (!is_app_in_focus()) { fail_stage = "FOCUS_LOST"; clean_disconnect = true; break; }
            bool idle_fatal = false;
            Result idle_rrc = 0;
            drain_and_relay_h264(tls, enc_svc, out_buf, &enc_out_cap, &stat_too_small,
                                 &last_active_tick, suspend_gap_ticks, &suspended, &idle_rrc, &idle_fatal);
            if (suspended) {
                suspended = false;
                if (recover_from_suspend_in_place(tls, enc_svc, out_buf, &enc_out_cap,
                                                  &active_bitrate, &cur_enc_bitrate,
                                                  &bitrate_scaled_high_fps, &last_measured_fps,
                                                  &last_seq, &last_active_tick,
                                                  &fps_win_frames, &fps_win_start_tick,
                                                  &fast_retry, &fail_stage)) {
                    continue;
                }
                if (!fast_retry) clean_disconnect = true;
                break;
            }
            if (idle_fatal) {
                rc = idle_rrc;
                if (!is_app_in_focus()) {
                    fail_stage = "FOCUS_LOST";
                    clean_disconnect = true;
                } else {
                    fail_stage = "RELAY_END";
                    if (sw1_is_transient_relay_rc(idle_rrc) || stat_frames > 0u) fast_retry = true;
                }
                break;
            }
            if (!is_app_in_focus()) { fail_stage = "FOCUS_LOST"; clean_disconnect = true; break; }
            svcSleepThread(5000000ULL);
            continue;
        }
        last_seq = reply.seq;

        u64 t_enc0 = sw1_get_tick();

        /* Pre-drain 0x7e before submit */
        if (!is_app_in_focus()) { fail_stage = "FOCUS_LOST"; clean_disconnect = true; break; }
        bool pre_fatal = false;
        Result pre_rrc = 0;
        drain_and_relay_h264(tls, enc_svc, out_buf, &enc_out_cap, &stat_too_small,
                             &last_active_tick, suspend_gap_ticks, &suspended, &pre_rrc, &pre_fatal);
        if (suspended) {
            suspended = false;
            if (recover_from_suspend_in_place(tls, enc_svc, out_buf, &enc_out_cap,
                                              &active_bitrate, &cur_enc_bitrate,
                                              &bitrate_scaled_high_fps, &last_measured_fps,
                                              &last_seq, &last_active_tick,
                                              &fps_win_frames, &fps_win_start_tick,
                                              &fast_retry, &fail_stage)) {
                continue;
            }
            if (!fast_retry) clean_disconnect = true;
            break;
        }
        if (pre_fatal) {
            rc = pre_rrc;
            if (!is_app_in_focus()) {
                fail_stage = "FOCUS_LOST";
                clean_disconnect = true;
            } else {
                fail_stage = "RELAY_END";
                if (sw1_is_transient_relay_rc(pre_rrc) || stat_frames > 0u) fast_retry = true;
            }
            break;
        }
        if (!is_app_in_focus()) { fail_stage = "FOCUS_LOST"; clean_disconnect = true; break; }

        u64 pts_ns = sw1_ticks_to_ns(sw1_get_tick() - session_start_tick, tick_hz);

        /* Submit 0x7c with 0x001CEE6F busy retry (drain + wait enc_ev 2ms, up to 8x) */
        bool submitted = false;
        bool fatal_enc = false;
        for (int tries = 0; tries < 8 && is_app_in_focus(); tries++) {
            PocEncoderSubmitFrame sub = {0};
            sub.base_surface_id = enc_img_id;
            sub.buf_idx         = enc_slot;
            sub.pts_ns          = pts_ns;
            poc_pack_enc_submit_frame(tls, &sub);
            Result src = svcSendSyncRequest(enc_svc);
            if (R_FAILED(src)) {
                rc = src;
                fail_stage = "ENC_7C_SVC";
                fatal_enc = true;
                break;
            }
            PocSyncFence reuse_fence = {0};
            u32 sres = poc_parse_fence_reply(tls, &reuse_fence);
            (void)reuse_fence;
            if (sres == 0u) {
                submitted = true;
                break;
            }
            if (sres == S2_ENC_RESULT_BUSY) {
                stat_busy++;
                bool drain_fatal = false;
                Result drain_rrc = 0;
                bool got = drain_and_relay_h264(tls, enc_svc, out_buf, &enc_out_cap, &stat_too_small,
                                                &last_active_tick, suspend_gap_ticks, &suspended, &drain_rrc, &drain_fatal);
                if (suspended) {
                    fatal_enc = true;
                    break;
                }
                if (drain_fatal) {
                    rc = drain_rrc;
                    if (!is_app_in_focus()) {
                        fail_stage = "FOCUS_LOST";
                        clean_disconnect = true;
                    } else {
                        fail_stage = "RELAY_END";
                        if (sw1_is_transient_relay_rc(drain_rrc) || stat_frames > 0u) fast_retry = true;
                    }
                    fatal_enc = true;
                    break;
                }
                if (!got) {
                    if (enc_ev != INVALID_HANDLE) {
                        if (R_SUCCEEDED(svcWaitSynchronizationSingle(enc_ev, 2000000ULL))) {
                            svcResetSignal(enc_ev);
                        }
                    } else {
                        svcSleepThread(2000000ULL);
                    }
                }
                continue;
            }
            ipc_res = sres;
            fail_stage = "ENC_7C_RES";
            fatal_enc = true;
            break;
        }
        if (suspended) {
            suspended = false;
            if (recover_from_suspend_in_place(tls, enc_svc, out_buf, &enc_out_cap,
                                              &active_bitrate, &cur_enc_bitrate,
                                              &bitrate_scaled_high_fps, &last_measured_fps,
                                              &last_seq, &last_active_tick,
                                              &fps_win_frames, &fps_win_start_tick,
                                              &fast_retry, &fail_stage)) {
                continue;
            }
            if (!fast_retry) clean_disconnect = true;
            break;
        }
        if (fatal_enc) break;
        {
            u64 now_tick = sw1_get_tick();
            if (now_tick < last_active_tick || (now_tick - last_active_tick) >= suspend_gap_ticks) {
                if (recover_from_suspend_in_place(tls, enc_svc, out_buf, &enc_out_cap,
                                                  &active_bitrate, &cur_enc_bitrate,
                                                  &bitrate_scaled_high_fps, &last_measured_fps,
                                                  &last_seq, &last_active_tick,
                                                  &fps_win_frames, &fps_win_start_tick,
                                                  &fast_retry, &fail_stage)) {
                    continue;
                }
                if (!fast_retry) clean_disconnect = true;
                break;
            }
            last_active_tick = now_tick;
        }
        if (!submitted) {
            if (!is_app_in_focus()) {
                fail_stage = "FOCUS_LOST";
                clean_disconnect = true;
                break;
            }
            busy_streak++;
            slot_idx++; /* Advance slot so next WAIT_SLOT never overwrites an in-flight NVENC input slot */
            if (busy_streak >= 60u) {
                fail_stage = "ENC_BUSY_STUCK";
                break;
            }
            continue;
        }
        busy_streak = 0u;
        slot_idx++;
        frame_idx++;

        /* Dynamically scale 0081 target bitrate via TIPC 0x7f when FPS > 70 (120Hz overshoot guard) */
        fps_win_frames++;
        if (fps_win_frames >= 60u) {
            u64 win_end_tick = sw1_get_tick();
            u64 win_ns = sw1_ticks_to_ns(win_end_tick - fps_win_start_tick, tick_hz);
            if (win_ns > 0ULL) {
                u64 measured_fps = ((u64)fps_win_frames * 1000000000ULL + (win_ns / 2ULL)) / win_ns;
                last_measured_fps = measured_fps;
                u32 desired_bitrate = cur_enc_bitrate;
                if (measured_fps > 70ULL) {
                    u64 scaled = ((u64)active_bitrate * 60ULL) / measured_fps;
                    if (scaled < 2000000ULL) scaled = 2000000ULL;
                    if (scaled > (u64)active_bitrate) scaled = (u64)active_bitrate;
                    desired_bitrate = (u32)scaled;
                    bitrate_scaled_high_fps = true;
                } else if (bitrate_scaled_high_fps && measured_fps <= 65ULL) {
                    desired_bitrate = active_bitrate;
                    bitrate_scaled_high_fps = false;
                }
                u32 diff = (desired_bitrate > cur_enc_bitrate)
                           ? (desired_bitrate - cur_enc_bitrate)
                           : (cur_enc_bitrate - desired_bitrate);
                if (desired_bitrate != cur_enc_bitrate &&
                    (desired_bitrate == active_bitrate || diff >= (cur_enc_bitrate / 20u))) {
                    if (enc_set_dynamic_bitrate_7f(tls, enc_svc, desired_bitrate, false) == 0u) {
                        cur_enc_bitrate = desired_bitrate;
                    }
                }
            }
            fps_win_frames = 0u;
            fps_win_start_tick = win_end_tick;
        }

        /* Drain ready H.264 packets and relay to 003a (:9091) */
        if (!is_app_in_focus()) { fail_stage = "FOCUS_LOST"; clean_disconnect = true; break; }
        bool drain_fatal = false;
        Result post_rrc = 0;
        drain_and_relay_h264(tls, enc_svc, out_buf, &enc_out_cap, &stat_too_small,
                             &last_active_tick, suspend_gap_ticks, &suspended, &post_rrc, &drain_fatal);
        if (suspended) {
            suspended = false;
            if (recover_from_suspend_in_place(tls, enc_svc, out_buf, &enc_out_cap,
                                              &active_bitrate, &cur_enc_bitrate,
                                              &bitrate_scaled_high_fps, &last_measured_fps,
                                              &last_seq, &last_active_tick,
                                              &fps_win_frames, &fps_win_start_tick,
                                              &fast_retry, &fail_stage)) {
                continue;
            }
            if (!fast_retry) clean_disconnect = true;
            break;
        }
        if (drain_fatal) {
            rc = post_rrc;
            if (!is_app_in_focus()) {
                fail_stage = "FOCUS_LOST";
                clean_disconnect = true;
            } else {
                fail_stage = "RELAY_END";
                if (sw1_is_transient_relay_rc(post_rrc) || stat_frames > 0u) fast_retry = true;
            }
            break;
        }
        if (!is_app_in_focus()) { fail_stage = "FOCUS_LOST"; clean_disconnect = true; break; }

        u64 t_enc1 = sw1_get_tick();
        last_active_tick = t_enc1;
        u64 wait_us = ((t_wait1 - t_wait0) * 1000000ULL) / tick_hz;
        u64 enc_us  = ((t_enc1  - t_enc0)  * 1000000ULL) / tick_hz;
        wait_us_sum += wait_us;
        enc_us_sum  += enc_us;
        if (enc_us < enc_us_min) enc_us_min = enc_us;
        if (enc_us > enc_us_max) enc_us_max = enc_us;
        stat_frames++;
    }

    if (!is_app_in_focus_uncached() && strcmp(fail_stage, "OK") == 0) {
        fail_stage = "FOCUS_LOST";
        clean_disconnect = true;
    }

cleanup:
    /* Strict teardown order (CRITICAL so 003a can free tmem cleanly; NEVER close borrowed gsv1_user!) */
    /* 1. Stop (0xde) -> Finalize (0x80) -> close enc_svc -> close enc_ev */
    if (enc_svc != INVALID_HANDLE) {
        if (enc_started) tipc_call_0(enc_svc, 0xde);
        if (enc_inited)  tipc_call_0(enc_svc, 0x80);
        close_tipc(&enc_svc);
    }
    close_raw(&enc_ev);

    /* 2. DestroyEncodeImagePool (0x404) -> free_mempool (0x80) */
    if (gsv1_user != INVALID_HANDLE) {
        if (enc_img_id != 0u) {
            poc_pack_cmd_u32(tls, 0x404, enc_img_id);
            svcSendSyncRequest(gsv1_user);
        }
        if (mp_enc != 0u) {
            poc_pack_cmd_u32(tls, 0x80, mp_enc);
            svcSendSyncRequest(gsv1_user);
        }
    }

    /* 3. Release VideoEncoder creator (Switch 2 refcounted Finalize, SW1 compat FinalizeImpl, or raw close + 0x3fb) */
    if (enc_sw2_codec_inited) {
        if (nnCodecVideoFinalize) nnCodecVideoFinalize();
    } else if (enc_shared_singleton) {
        enc_creator = INVALID_HANDLE; /* Owned by compat singleton; NEVER close directly! */
        if (compat_singleton) g_compat_codec.fini_impl(compat_singleton);
    } else {
        if (enc_creator != INVALID_HANDLE) {
            close_tipc(&enc_creator);
        }
        if (enc_opened && gsv1_user != INVALID_HANDLE) {
            tipc_call_0(gsv1_user, 0x3fb);
        }
    }

    /* 4. Drop our process's tmem handle refs */
    close_raw(&tmem_work);
    close_raw(&tmem_pool1);

    /* 5. LAST: Notify 003a to unmap & free buf_work and buf_pool1 */
    if (tmem_acquired) {
        relay_release_tmem();
    }

    if (stat_frames > 0u) {
        char msg[224];
        char* p = msg;
        char* e = msg + sizeof(msg) - 1;
        p = append_str(p, e, "[s2-sw1-h264] ENC_TIME f=");
        p = append_u32(p, e, frame_idx);
        p = append_str(p, e, " n=");
        p = append_u32(p, e, stat_frames);
        p = append_str(p, e, " wait_us=");
        p = append_u32(p, e, (u32)(wait_us_sum / stat_frames));
        p = append_str(p, e, " enc_us=");
        p = append_u32(p, e, (u32)(enc_us_sum / stat_frames));
        p = append_str(p, e, "(min=");
        p = append_u32(p, e, (u32)enc_us_min);
        p = append_str(p, e, ",max=");
        p = append_u32(p, e, (u32)enc_us_max);
        p = append_str(p, e, ") busy=");
        p = append_u32(p, e, stat_busy);
        p = append_str(p, e, " ots=");
        p = append_u32(p, e, stat_too_small);
        p = append_str(p, e, "\n");
        *p = '\0';
        write_sd_log(msg);
    }

    {
        u64 tot_mem = 0, used_mem = 0;
        svcGetInfo(&tot_mem,  InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&used_mem, InfoType_UsedMemorySize,  CUR_PROCESS_HANDLE, 0);
        size_t heap_sz = nnOsGetMemoryHeapSize ? nnOsGetMemoryHeapSize() : 0u;

        char msg[256];
        char* p = msg;
        char* e = msg + sizeof(msg) - 1;
        p = append_str(p, e, "[s2-sw1-h264] EXIT stage=");
        p = append_str(p, e, fail_stage);
        p = append_str(p, e, " src=");
        p = append_str(p, e, handle_src ? handle_src : "NONE");
        p = append_str(p, e, " rc=");
        p = append_hex32(p, e, (u32)rc);
        p = append_str(p, e, " ipc=");
        p = append_hex32(p, e, ipc_res);
        p = append_str(p, e, " mem=");
        p = append_u32(p, e, (u32)(used_mem >> 20));
        p = append_str(p, e, "/");
        p = append_u32(p, e, (u32)(tot_mem >> 20));
        p = append_str(p, e, "M heap=");
        p = append_u32(p, e, (u32)(heap_sz >> 20));
        p = append_str(p, e, "M\n");
        *p = '\0';
        write_sd_log(msg);
    }

    if (fast_retry) return SW1_SESS_FAST_RETRY;
    if (suspended) return SW1_SESS_SUSPENDED;
    if (res_mismatch) return SW1_SESS_RES_MISMATCH;
    return clean_disconnect ? SW1_SESS_CLEAN : SW1_SESS_ERR;
}

/* --- Background worker thread (all IPC happens here, zero DT_INIT IPC) --- */

static bool lazy_attach_ro(void) {
    if (g_ro_handle != INVALID_HANDLE) return true;
    if (!nnSmInitialize || !nnSmFinalize || !nnSmGetServiceHandle) return false;
    if (R_FAILED(nnSmInitialize())) return false;

    static const char kRo[] = "ldr:ro";
    Handle ro_h = INVALID_HANDLE;
    if (R_SUCCEEDED(nnSmGetServiceHandle(&ro_h, kRo, sizeof(kRo) - 1)) && ro_h != INVALID_HANDLE) {
        Service ro;
        serviceCreate(&ro, ro_h);
        const u64 pid_ph = 0;
        if (R_SUCCEEDED(serviceDispatchIn(&ro, KaihenRoCommand_AttachProcess, pid_ph,
                .in_send_pid = true,
                .in_num_handles = 1,
                .in_handles = { CUR_PROCESS_HANDLE }))) {
            g_ro_handle = ro_h;
        } else {
            svcCloseHandle(ro_h);
        }
    }
    nnSmFinalize();
    return g_ro_handle != INVALID_HANDLE;
}

static void bg_thread_main(void* arg) {
    (void)arg;

    /* 1.5s boot delay so the game finishes early init before any IPC */
    svcSleepThread(1500000000ULL);

    /* Switch 2 native game: wait until nn::gsv::GetUserSession() has a live handle before calling nn::oe / relay */
    if (nnGsvGetUserSession) {
        for (;;) {
            void* sess = nnGsvGetUserSession();
            if (sess) {
                u64 saddr = (u64)(uintptr_t)sess;
                MemoryInfo mi = {0};
                u32 pi = 0;
                if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, saddr)) &&
                    (mi.perm & Perm_R) != 0u &&
                    saddr >= mi.addr && saddr + 8ULL <= mi.addr + mi.size &&
                    *(const u32*)((const u8*)sess + 4) != 0u) {
                    break;
                }
            }
            svcSleepThread(200000000ULL);
        }
    }

    while (!lazy_attach_ro()) {
        svcSleepThread(500000000ULL);
    }

    Handle cached_gsv1 = INVALID_HANDLE;
    const char* cached_src = "NONE";

    bool logged_wait_focus = false;
    bool lost_focus = false;
    while (true) {
        if (!is_app_in_focus_uncached()) {
            if (serviceIsActive(&g_relay_srv)) {
                serviceClose(&g_relay_srv);
                memset(&g_relay_srv, 0, sizeof(g_relay_srv));
            }
            lost_focus = true;
            if (!logged_wait_focus) {
                logged_wait_focus = true;
                write_sd_log("[s2-sw1-h264] WAIT_FOCUS\n");
            }
            svcSleepThread(16000000ULL);
            continue;
        }
        logged_wait_focus = false;
        if (lost_focus) {
            /* Focus regained: reset fast-scan backoff so late-initialized 0081 handles are found promptly */
            lost_focus = false;
            g_failed_scans = 0u;
        }

        if (!serviceIsActive(&g_relay_srv)) {
            Service hen = {0};
            if (R_SUCCEEDED(open_hen_from_ro(&hen))) {
                /* Skip GetFilesystemRoot (g_fs_root_h) to keep tight SW1 donor handle tables (e.g. 145) free */
                HenPluginName pname;
                memset(&pname, 0, sizeof(pname));
                memcpy(pname.name, "OunceDVR", 8);
                Handle plug_h = INVALID_HANDLE;
                if (R_SUCCEEDED(serviceDispatchIn(&hen, HenHomebrewCommand_OpenPlugin, pname,
                        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
                        .out_handles = &plug_h)) && plug_h != INVALID_HANDLE) {
                    serviceCreate(&g_relay_srv, plug_h);
                }
                serviceClose(&hen);
            }
            if (!serviceIsActive(&g_relay_srv)) {
                svcSleepThread(500000000ULL);
                continue;
            }
        }

        u32 active = 0;
        if (R_FAILED(relay_poll_viewer(&active))) {
            serviceClose(&g_relay_srv);
            memset(&g_relay_srv, 0, sizeof(g_relay_srv));
            svcSleepThread(500000000ULL);
            continue;
        }

        if (active == 0u) {
            svcSleepThread(100000000ULL);
            continue;
        }

        /* Verify cached handle is still alive, or run 3-tier handle finder */
        if (cached_gsv1 != INVALID_HANDLE) {
            u64 psz = 0;
            Result vrc = gsv1_get_pool_size_453(cached_gsv1, S2_CAP_W, S2_CAP_H, 3u, &psz);
            bool alive = (vrc == 0x280F3u) ||
                         (R_SUCCEEDED(vrc) && psz >= S2_GSV_POOL_MIN_BYTES && psz <= S2_GSV_POOL_MAX_BYTES);
            if (!alive) {
                cached_gsv1 = INVALID_HANDLE;
                cached_src = "NONE";
            }
        }
        if (cached_gsv1 == INVALID_HANDLE) {
            Gsv1ScanCtx sctx;
            cached_gsv1 = find_gsv1_handle(&cached_src, &sctx);
            if (cached_gsv1 == INVALID_HANDLE) {
                if (g_failed_scans < 5u) g_failed_scans++;
                u32 wait_slices;
                if (g_failed_scans >= 5u) {
                    log_no_gsv1_handle(&sctx);
                    wait_slices = 150u; /* Back off to 15s polling instead of permanent exhaustion */
                } else {
                    wait_slices = g_failed_scans * 20u; /* 2s, 4s, 6s, 8s progressive backoff */
                }
                for (u32 i = 0; i < wait_slices && is_app_in_focus_uncached(); i++) {
                    svcSleepThread(100000000ULL);
                }
                continue;
            }
            g_failed_scans = 0u;
            if (!nnGsvGetUserSession) {
                resolve_compat_codec_singleton_once(sctx.found_rx_base, sctx.found_rx_size);
            }
        }

        Sw1SessionExit exit_kind = stream_sw1_h264_session(cached_gsv1, cached_src);
        if (exit_kind == SW1_SESS_FAST_RETRY) {
            /* Fast 150 ms retry for transient relay errors / TMEM unmap contention / 0x7f fallback */
            for (int i = 0; i < 15 && is_app_in_focus_uncached(); i++) {
                svcSleepThread(10000000ULL);
            }
        } else if (exit_kind == SW1_SESS_SUSPENDED) {
            /* Post-suspend settle (160 ms) so HOME / X->Close unfreeze never re-acquires TMEM or flashes */
            for (int i = 0; i < 16 && is_app_in_focus_uncached(); i++) {
                svcSleepThread(10000000ULL);
            }
        } else if (exit_kind == SW1_SESS_RES_MISMATCH) {
            /* 720p/res mismatch: sleep 1s with TMEM released so 003a falls back to MJPEG cleanly */
            for (int i = 0; i < 10 && is_app_in_focus_uncached(); i++) {
                svcSleepThread(100000000ULL);
            }
        } else if (exit_kind == SW1_SESS_ERR) {
            /* Back off 5s strictly on 0-frame 0081 init failures, waking early if focus drops */
            for (int i = 0; i < 50 && is_app_in_focus_uncached(); i++) {
                svcSleepThread(100000000ULL);
            }
        }
    }
}

__attribute__((visibility("hidden"))) void s2UniversalInit(void) {
    /* Zero DT_INIT IPC: ONLY spawn bg_thread_main via weak nn::os::CreateThread/StartThread.
     * Priority 20 (below nn::os::DefaultThreadPriority = 16) so encoder never competes with game's main am message loop. */
    if (nnOsCreateThread && nnOsStartThread) {
        memset(g_bg_thread_obj, 0, sizeof(g_bg_thread_obj));
        if (R_SUCCEEDED(nnOsCreateThread(g_bg_thread_obj, bg_thread_main, NULL,
                                         g_bg_stack, sizeof(g_bg_stack), 20))) {
            nnOsStartThread(g_bg_thread_obj);
        }
    }
}
