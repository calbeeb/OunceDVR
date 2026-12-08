// SPDX-License-Identifier: MIT
// Universal 100% Hookless Zero-Dynamic-RAM Switch 2 Live 1080p60 Hardware H.264 Streamer (subsdk9)
// - Zero NVN / NativeWindow / rendering / heap hooks (only ExitApplication + nnosExitProcess exit latches)
// - 0 B dynamic game heap: 003a owns 32 MiB work + 10 MiB 3-slot NV12 TransferMemory via ACQUIRE_TMEM/WAIT_SLOT
// - Encodes via 0081 NVENC (format=4 NV12_PL) and relays H.264 packets back to 003a :9091
// - 0 MB / 0% CPU when no viewer is connected to 003a :9091
#include "lib.hpp"
#include <lib/kaihen/mkw_probe_ipc.h>
#include <lib/kaihen/s2_relay_ipc.h>

#include <atomic>
#include <cstdio>
#include <cstring>

namespace {

static inline u64 getTickFreqHz() {
    u64 f = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return (f != 0ULL) ? f : 31250000ULL;
}

static inline u64 ticksToNs(u64 ticks, u64 freq_hz) {
    return (ticks / freq_hz) * 1000000000ULL + ((ticks % freq_hz) * 1000000000ULL) / freq_hz;
}

static constexpr u32 S2WaitSlotFlagLiveCfg = 0x80000000u;
static constexpr u32 S2Nv12StrideCfgDirty  = 0x80000000u;

static inline u32 calcVbvBits(u32 bitrate_bps) {
    u32 vbv = bitrate_bps / 6u;
    if (vbv < 333333u)  vbv = 333333u;
    if (vbv > 8000000u) vbv = 8000000u;
    return vbv;
}

static u32 encSetDynamicBitrate7f(u32 enc_svc_handle, u32 bitrate_bps, bool force_idr) {
    if (enc_svc_handle == 0u || bitrate_bps == 0u) return 1u;
    u8* tls8 = static_cast<u8*>(armGetTls());
    std::memset(tls8, 0, 0x48);
    u64 hdr = 0x000000100000007fULL;
    std::memcpy(tls8 + 0x00, &hdr, sizeof(hdr));
    /* Verified via 0081:0xbf630 + 0081:0xb56e0 (64B payload at tls+0x08..0x47):
     * - param_2[6] (+0x18 -> tls+0x20): bitrate_bps (units: bps)
     * - param_2[7] (+0x1c -> tls+0x24): force_idr bit0 (+0x1d..0x1f MUST be 0)
     * - param_2[8] (+0x20 -> tls+0x28): peak_bitrate_bps = 0 (ignored in CBR)
     * - param_2[9] (+0x24 -> tls+0x2c): vbv_size_bits (clamped [333333..8000000])
     * - param_2[10..15] (+0x28..0x3f -> tls+0x30..0x47): MUST be 0. */
    u32 vbv_bits = calcVbvBits(bitrate_bps);
    std::memcpy(tls8 + 0x20, &bitrate_bps, sizeof(bitrate_bps));
    tls8[0x24] = force_idr ? 1u : 0u;
    std::memcpy(tls8 + 0x2c, &vbv_bits, sizeof(vbv_bits));
    Result rc = svcSendSyncRequest(static_cast<Handle>(enc_svc_handle));
    if (R_FAILED(rc)) return static_cast<u32>(rc);
    u32 ipc_res = 0u;
    std::memcpy(&ipc_res, tls8 + 0x08, sizeof(ipc_res));
    return ipc_res;
}

enum StreamExit {
    StreamExit_Error           = 0,
    StreamExit_CleanDisconnect = 1,
    StreamExit_ResMismatch     = 2,
    StreamExit_Suspended       = 3,
    StreamExit_FastRetry       = 4,
};

static constexpr u32    ResultEncBusy   = 0x001CEE6Fu; /* gsv_s1 Submit: no free input buffer yet */
static constexpr u32    CapWidth        = 1920u;
static constexpr u32    CapHeight       = 1080u;
static constexpr u32    Bitrate1080p    = 14000000u;   /* 14 Mbps 1080p60 High L5.0 */
static constexpr size_t CsdHeadroom     = 0x1000u;     /* 4 KiB CSD prepend headroom before 0x7e out_buf */
static constexpr size_t OutStageCap     = 0x17C000u;   /* > 1080p req_out_size (0x17BB00) */
static constexpr size_t MaxRelayPktSize = 0x17C000u;

static std::atomic<u32> s_Exiting{0};
static std::atomic<u32> s_EncRunning{0};

/* Active EncodeImagePool backed by 003a-leased TransferMemory */
static u32 s_OutW      = CapWidth;
static u32 s_OutH      = CapHeight;
static u32 s_PoolSlots = 3u;
static u32 s_PoolMpId  = 0u;
static u32 s_PoolImgId = 0u;

/* Static .bss 0x7e output stage (0 B dynamic game heap; 4 KiB CSD prepend headroom before out_buf) */
static u8     s_OutStage[CsdHeadroom + OutStageCap] __attribute__((aligned(0x1000)));
static u8     s_CsdBuf[512];
static size_t s_CsdLen = 0;

static MkwH264Test s_Enc = {};

/* ALL external Nintendo SDK symbols are WEAK so no Switch 2 game can EVER fail rtld symbol resolution! */
extern "C" void* nnGsvGetUserSession(void)
    __asm__("_ZN2nn3gsv14GetUserSessionEv")
    __attribute__((weak, visibility("default")));

extern "C" bool nnAmIsInitializedAsApplication(void)
    __asm__("_ZN2nn2am26IsInitializedAsApplicationEv")
    __attribute__((weak, visibility("default")));

extern "C" u8 nnOeGetCurrentFocusState(void)
    __asm__("_ZN2nn2oe20GetCurrentFocusStateEv")
    __attribute__((weak, visibility("default")));

extern "C" void nnOeExitApplication(void)
    __asm__("_ZN2nn2oe15ExitApplicationEv")
    __attribute__((weak, visibility("default")));

extern "C" void nnOsExitProcessSym(void)
    __asm__("nnosExitProcess")
    __attribute__((weak, visibility("default")));

static u64  s_FocusCacheTick = 0ULL;
static bool s_FocusCacheVal  = false;

static bool isAppInFocusUncached() {
    bool focused = true;
    if (reinterpret_cast<uintptr_t>(&nnAmIsInitializedAsApplication) != 0u &&
        !nnAmIsInitializedAsApplication()) {
        focused = false;
    } else if (reinterpret_cast<uintptr_t>(&nnOeGetCurrentFocusState) != 0u) {
        focused = (nnOeGetCurrentFocusState() & 0xFFu) == 1u;
    }
    s_FocusCacheVal  = focused;
    s_FocusCacheTick = mkwGetTick();
    return focused;
}

/* Cached (~33 ms TTL = ~30 Hz) focus check for active streaming hot loop (avoids 480-1200/s Core 3 am IPC storm) */
static bool isAppInFocus() {
    u64 now = mkwGetTick();
    u64 ttl = getTickFreqHz() / 30ULL;
    if (s_FocusCacheTick != 0ULL && now >= s_FocusCacheTick && (now - s_FocusCacheTick) < ttl) {
        return s_FocusCacheVal;
    }
    return isAppInFocusUncached();
}

static u32 queryGsvHandle() {
    if (reinterpret_cast<uintptr_t>(&nnGsvGetUserSession) == 0u) return 0u;
    void* user_sess = nnGsvGetUserSession();
    if (!user_sess) return 0u;
    u32 h = 0u;
    std::memcpy(&h, static_cast<const u8*>(user_sess) + 4, sizeof(h));
    return h;
}

static void stopEncoderAndWait() {
    /* 800 ms cap covers stream-module's 600 ms Wi-Fi enqueue wait + graceful 0081/TMEM teardown */
    for (int i = 0; i < 800 && s_EncRunning.load(std::memory_order_seq_cst) != 0u; i++) {
        mkwSleepMs(1u);
    }
}

/* Lightweight BG-thread-only checkpoint logger */
static void logStatus(const char* msg) {
    char buf[256];
    int n = std::snprintf(buf, sizeof(buf),
        "[s2-game-h264] %s | %ux%u sl=%u vm=%u enc=0x%X rc3fa=0x%X rc11=0x%X rc74=0x%X rc75=0x%X f=%u p=%u ots=%u\n",
        msg, s_OutW, s_OutH, s_PoolSlots, s_Enc.video_init_mode, s_Enc.enc_svc_handle,
        s_Enc.rc_open_creator_3fa, s_Enc.rc_create_svc_11,
        s_Enc.rc_init_74, s_Enc.rc_configure_75,
        s_Enc.frames_submitted, s_Enc.packets_received, s_Enc.out_too_small_count);
    if (n > 0) {
        size_t len = (size_t)n;
        if (len >= sizeof(buf)) len = sizeof(buf) - 1;
        mkwWriteSdLog("/OunceDVR/logs/ounce-h264.log", buf, len);
    }
}

static void cleanupImagePools(u32 gsv_handle) {
    if (s_PoolImgId != 0u && gsv_handle != 0u) {
        mkwDestroyEncodeImagePool(gsv_handle, s_PoolImgId);
        s_PoolImgId = 0u;
    }
    if (s_PoolMpId != 0u && gsv_handle != 0u) {
        mkwFreeTmemPool(gsv_handle, s_PoolMpId);
        s_PoolMpId = 0u;
    }
}

static bool createTmemEncodePool(u32 gsv, u32 tmem_pool_h, size_t pool_size, u32 num_slots, u32 out_w, u32 out_h) {
    u64 psz = 0;
    if (mkwGetEncodePoolSize(gsv, 4u, out_w, out_h, num_slots, &psz) != 0u ||
        psz == 0u || psz > (u64)pool_size) {
        return false;
    }
    if (mkwBindTmemPool(gsv, tmem_pool_h, pool_size, &s_PoolMpId) != 0u || s_PoolMpId == 0u) {
        return false;
    }
    if (mkwCreateEncodeImagePool(gsv, 4u, out_w, out_h, num_slots, s_PoolMpId, &s_PoolImgId) != 0u ||
        s_PoolImgId == 0u) {
        cleanupImagePools(gsv);
        return false;
    }
    s_PoolSlots = num_slots;
    return true;
}

struct RelayStreamCtx {
    u16  width;
    u16  height;
    u64  last_active_tick;
    u64  suspend_gap_ticks;
    u32  last_relay_rc;
    bool suspended;
    bool silent_drain;
};

static bool onH264Packet(const void* data, size_t size, uint64_t flags, void* user) {
    RelayStreamCtx* sc = static_cast<RelayStreamCtx*>(user);
    if (!sc || !data || size == 0 || size > MaxRelayPktSize) return false;

    /* Verified via 0081:0xbf080: flags at tls8+28 have bit2=IDR(4), bit3=EOS(8), bit4=CSD(0x10) */
    bool is_idr = (flags & (1ULL << 2)) != 0;
    bool is_csd = (flags & (1ULL << 4)) != 0;

    if (sc->silent_drain) {
        /* Silently discard stale pre-HOME frames from 0081 (keep CSD cache fresh; ZERO SUBMIT_H264 calls!) */
        if (is_csd && size <= sizeof(s_CsdBuf)) {
            std::memcpy(s_CsdBuf, data, size);
            s_CsdLen = size;
        }
        return true;
    }

    if (s_Exiting.load(std::memory_order_acquire) != 0u || !isAppInFocus()) return false;

    /* Guard against stale frames drained after HOME suspend / X->Close unfreeze (>= 500 ms gap) */
    u64 now_tick = mkwGetTick();
    if (sc->suspend_gap_ticks != 0ULL &&
        (now_tick < sc->last_active_tick || (now_tick - sc->last_active_tick) >= sc->suspend_gap_ticks)) {
        sc->suspended = true;
        return false;
    }

    u32 rrc = 0u;
    if (is_csd) {
        if (size <= sizeof(s_CsdBuf)) {
            std::memcpy(s_CsdBuf, data, size);
            s_CsdLen = size;
        }
        rrc = s2RelaySubmitH264(2u, sc->width, sc->height, data, size);
    } else {
        /* Prepend cached SPS/PPS (CSD) into the 4 KiB headroom right before s_OutStage + CsdHeadroom */
        u8* out_base = s_OutStage + CsdHeadroom;
        if (is_idr && data == out_base && s_CsdLen > 0 && s_CsdLen <= CsdHeadroom &&
            (s_CsdLen + size) <= MaxRelayPktSize) {
            u8* merged = out_base - s_CsdLen;
            std::memcpy(merged, s_CsdBuf, s_CsdLen);
            rrc = s2RelaySubmitH264(3u /* IDR|CSD */, sc->width, sc->height,
                                    merged, s_CsdLen + size);
        } else {
            u16 pkt_flags = is_idr ? 1u : 0u;
            rrc = s2RelaySubmitH264(pkt_flags, sc->width, sc->height, data, size);
        }
    }
    if (rrc == 0u) {
        sc->last_relay_rc = 0u;
        sc->last_active_tick = mkwGetTick();
        return true;
    }
    sc->last_relay_rc = rrc;
    return false;
}

/* In-Place Suspend Recovery: silently discard stale pre-HOME 0081 outputs, wait 160 ms checking
 * s_Exiting + focus (0 packets & 0 WAIT_SLOT calls -> 0 Kirby close flash), re-drain residual
 * pre-HOME packets, sync viewer/config, then force IDR via 0x7f so warm NVENC + TMEM resume
 * immediately without ~1s teardown/re-init churn! */
static bool recoverFromSuspendInPlace(RelayStreamCtx& sc, u32& active_bitrate, u32& cur_enc_bitrate,
                                      bool& bitrate_scaled_high_fps, u64& last_measured_fps,
                                      u32& last_seq, u32& fps_win_frames, u64& fps_win_start_tick,
                                      bool& out_fast_retry) {
    out_fast_retry   = false;
    sc.suspended     = false;
    sc.last_relay_rc = 0u;
    s_Enc.pkt_error  = false;

    /* (a) Silently drain & discard all stale pre-HOME packets from 0081 (ZERO SUBMIT_H264 calls) */
    sc.silent_drain = true;
    for (int pass = 0; pass < 2 && !s_Enc.pkt_error; pass++) {
        mkwH264DrainOnly(&s_Enc);
    }
    sc.silent_drain = false;
    if (s_Enc.pkt_error) {
        out_fast_retry = true;
        return false;
    }

    /* (b) Sleep 160 ms in 10 ms slices checking s_Exiting + uncached isAppInFocusUncached() */
    for (int i = 0; i < 16; i++) {
        if (s_Exiting.load(std::memory_order_acquire) != 0u || !isAppInFocusUncached()) {
            return false;
        }
        mkwSleepMs(10u);
    }
    if (s_Exiting.load(std::memory_order_acquire) != 0u || !isAppInFocusUncached()) {
        return false;
    }

    /* (c) Silently discard any residual pre-HOME packet completed during wake */
    sc.silent_drain = true;
    mkwH264DrainOnly(&s_Enc);
    sc.silent_drain = false;
    if (s_Enc.pkt_error) {
        out_fast_retry = true;
        return false;
    }

    /* Require cached SPS/PPS before in-place resume; if missing, force fresh cold 0081 CSD+IDR */
    if (s_CsdLen == 0) {
        out_fast_retry = true;
        return false;
    }

    /* (d) Confirm viewer is still connected (if disconnected while suspended, tear down & release TMEM) */
    u32 viewer_active = 0u;
    if (s2RelayPollViewer(&viewer_active) != 0u || viewer_active == 0u) {
        return false;
    }

    /* (e) Sync any bitrate change made while suspended (user or Wi-Fi auto-stepdown) */
    {
        S2RelayConfigOut cfg = {};
        if (R_SUCCEEDED(s2RelayGetConfig(&cfg)) &&
            cfg.bitrate_bps >= 2000000u && cfg.bitrate_bps <= 100000000u) {
            active_bitrate = cfg.bitrate_bps;
        }
    }
    u32 desired_bitrate = active_bitrate;
    bitrate_scaled_high_fps = false;
    last_measured_fps = 60ULL;

    /* (f) Force immediate clean IDR via 0081 TIPC 0x7f (keeps NVENC + TMEM warm; CSD prepended on IDR) */
    if (encSetDynamicBitrate7f(s_Enc.enc_svc_handle, desired_bitrate, true) != 0u) {
        out_fast_retry = true;
        return false;
    }
    cur_enc_bitrate = desired_bitrate;

    /* (g) Reset last_seq = 0 so next WAIT_SLOT(0) skips stale g_nv12_seq, bypasses stale_wake, and refreshes lease */
    last_seq            = 0u;
    sc.last_active_tick = mkwGetTick();
    fps_win_frames      = 0u;
    fps_win_start_tick  = sc.last_active_tick;
    return true;
}

/* Returns StreamExit_CleanDisconnect on viewer disconnect, StreamExit_ResMismatch on 720p fallback, else StreamExit_Error. */
static StreamExit streamToRelay(u32 gsv) {
    if (gsv == 0u || s_Exiting.load(std::memory_order_acquire) != 0u || !isAppInFocusUncached()) {
        return StreamExit_Error;
    }

    s_EncRunning.store(1u, std::memory_order_seq_cst);
    if (s_Exiting.load(std::memory_order_seq_cst) != 0u) {
        s_EncRunning.store(0u, std::memory_order_seq_cst);
        return StreamExit_Error;
    }

    /* Clear stale frame count from previous session before acquire so failed acquire hits 3s backoff instead of 20x/s SD log writes */
    s_Enc.frames_submitted = 0u;

    /* 1. Lease 003a-owned TransferMemory (32 MiB work + 10 MiB 3-slot NV12 pool; 0 B game heap) */
    S2RelayTmemOut tmem_info = {};
    u32 tmem_work = INVALID_HANDLE;
    u32 tmem_pool = INVALID_HANDLE;
    u32 arc = s2RelayAcquireTmem(&tmem_info, &tmem_work, &tmem_pool);
    if (R_FAILED(arc)) {
        if (arc == MAKERESULT(Module_Libnx, LibnxError_NotInitialized)) {
            s_EncRunning.store(0u, std::memory_order_seq_cst);
            return StreamExit_CleanDisconnect;
        }
        if (arc == MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized)) {
            s_EncRunning.store(0u, std::memory_order_seq_cst);
            return StreamExit_FastRetry;
        }
        logStatus("ACQ_TMEM_FAILED");
        s_EncRunning.store(0u, std::memory_order_seq_cst);
        return StreamExit_Error;
    }

    if (tmem_work == INVALID_HANDLE || tmem_pool == INVALID_HANDLE ||
        tmem_info.work_size == 0u || tmem_info.pool_size == 0u ||
        tmem_info.num_slots == 0u || tmem_info.slot_stride == 0u) {
        if (tmem_work != INVALID_HANDLE) svcCloseHandle(tmem_work);
        if (tmem_pool != INVALID_HANDLE) svcCloseHandle(tmem_pool);
        s2RelayReleaseTmem();
        logStatus("TMEM_BAD");
        s_EncRunning.store(0u, std::memory_order_seq_cst);
        return StreamExit_Error;
    }

    s_OutW   = CapWidth;
    s_OutH   = CapHeight;
    s_CsdLen = 0;

    u32 active_bitrate = Bitrate1080p;
    {
        S2RelayConfigOut cfg = {};
        if (R_SUCCEEDED(s2RelayGetConfig(&cfg)) && cfg.bitrate_bps >= 2000000u && cfg.bitrate_bps <= 100000000u) {
            active_bitrate = cfg.bitrate_bps;
        }
    }

    const u64 tick_freq          = getTickFreqHz();
    const u64 suspend_gap_ticks  = tick_freq / 2ULL; /* 500 ms (HOME/X->Close in-place suspend guard) */
    RelayStreamCtx sc = { CapWidth, CapHeight, mkwGetTick(), suspend_gap_ticks, 0u, false, false };
    if (!mkwH264StartTmem(&s_Enc, gsv, tmem_work, tmem_info.work_size,
                          s_OutStage + CsdHeadroom, OutStageCap,
                          CapWidth, CapHeight, 60u, active_bitrate, logStatus)) {
        svcCloseHandle(tmem_work);
        svcCloseHandle(tmem_pool);
        s2RelayReleaseTmem();
        logStatus("INIT_FAILED");
        s_EncRunning.store(0u, std::memory_order_seq_cst);
        return StreamExit_Error;
    }
    svcCloseHandle(tmem_work);
    tmem_work = INVALID_HANDLE;

    s_Enc.pkt_cb    = onH264Packet;
    s_Enc.pkt_user  = &sc;
    s_Enc.pkt_error = false;

    if (!createTmemEncodePool(gsv, tmem_pool, tmem_info.pool_size, tmem_info.num_slots, CapWidth, CapHeight)) {
        mkwH264Finish(&s_Enc, cleanupImagePools, nullptr);
        svcCloseHandle(tmem_pool);
        s2RelayReleaseTmem();
        logStatus("POOL_FAILED");
        s_EncRunning.store(0u, std::memory_order_seq_cst);
        return StreamExit_Error;
    }
    svcCloseHandle(tmem_pool);
    tmem_pool = INVALID_HANDLE;

    if (s_Exiting.load(std::memory_order_seq_cst) != 0u || !isAppInFocusUncached()) {
        mkwH264Finish(&s_Enc, cleanupImagePools, nullptr);
        s2RelayReleaseTmem();
        s_EncRunning.store(0u, std::memory_order_seq_cst);
        return StreamExit_CleanDisconnect;
    }

    logStatus("STREAM_STARTED");

    const u64 session_start_tick = mkwGetTick();
    sc.last_active_tick          = session_start_tick;
    u32  last_seq                = 0u;
    u64  slot_idx                = 0u;
    u32  busy_streak             = 0u;
    bool clean_disconnect        = false;
    bool res_mismatch            = false;
    bool fast_retry              = false;
    bool use_live_cfg            = true;
    u32  cur_enc_bitrate         = active_bitrate;
    bool bitrate_scaled_high_fps = false;
    u64  last_measured_fps       = 60ULL;
    u32  fps_win_frames          = 0u;
    u64  fps_win_start_tick      = session_start_tick;

    auto isTransientRelayRc = [](u32 rrc) -> bool {
        return rrc == MAKERESULT(Module_Libnx, LibnxError_NotInitialized) ||
               rrc == MAKERESULT(Module_Libnx, LibnxError_IoError) ||
               rrc == MAKERESULT(Module_Libnx, LibnxError_ShouldNotHappen + 1); /* LibnxError_Timeout (49) */
    };
    auto classifyPktError = [&]() {
        if (s_Exiting.load(std::memory_order_acquire) != 0u || !isAppInFocusUncached()) {
            clean_disconnect = true;
            return;
        }
        if (sc.last_relay_rc == MAKERESULT(Module_Libnx, LibnxError_NotInitialized) ||
            sc.last_relay_rc == MAKERESULT(Module_Libnx, LibnxError_IoError)) {
            u32 va = 0u;
            if (s2RelayPollViewer(&va) == 0u && va == 0u) {
                clean_disconnect = true;
                return;
            }
        }
        if (isTransientRelayRc(sc.last_relay_rc)) {
            fast_retry = true;
        }
    };

    while (!s_Enc.pkt_error &&
           s_Exiting.load(std::memory_order_acquire) == 0u) {
        if (!isAppInFocus()) {
            clean_disconnect = true;
            break;
        }
        {
            u64 now_tick = mkwGetTick();
            if (now_tick < sc.last_active_tick || (now_tick - sc.last_active_tick) >= suspend_gap_ticks) {
                if (recoverFromSuspendInPlace(sc, active_bitrate, cur_enc_bitrate,
                                              bitrate_scaled_high_fps, last_measured_fps, last_seq,
                                              fps_win_frames, fps_win_start_tick, fast_retry)) {
                    continue;
                }
                if (!fast_retry) clean_disconnect = true;
                break;
            }
            sc.last_active_tick = now_tick;
        }

        /* Drain completed H.264 packets BEFORE WAIT_SLOT so NVENC frees input slots first.
         * Note on GsvNativeSync reuse fence (0x7c reply): 0081:0x44560 enforces a single SyncSession
         * per gsv1_user root (*(lVar33 + 0xac0), returning 0x200F3 on a second 0xda open), and 0081
         * exposes no direct counter-read command on gsv1_user or enc_svc. Because we borrow the
         * game's nn::gsv::GetUserSession(), we must NEVER call 0xda on it; pre-drain + slot_idx++
         * across the 3-slot NV12 ring protects in-flight input slots cleanly. */
        if (!isAppInFocus()) { clean_disconnect = true; break; }
        mkwH264DrainOnly(&s_Enc);
        if (sc.suspended) {
            if (recoverFromSuspendInPlace(sc, active_bitrate, cur_enc_bitrate,
                                          bitrate_scaled_high_fps, last_measured_fps, last_seq,
                                          fps_win_frames, fps_win_start_tick, fast_retry)) {
                continue;
            }
            if (!fast_retry) clean_disconnect = true;
            break;
        }
        if (s_Enc.pkt_error) {
            classifyPktError();
            break;
        }
        if (!isAppInFocus()) { clean_disconnect = true; break; }
        {
            u64 now_tick = mkwGetTick();
            if (now_tick < sc.last_active_tick || (now_tick - sc.last_active_tick) >= suspend_gap_ticks) {
                if (recoverFromSuspendInPlace(sc, active_bitrate, cur_enc_bitrate,
                                              bitrate_scaled_high_fps, last_measured_fps, last_seq,
                                              fps_win_frames, fps_win_start_tick, fast_retry)) {
                    continue;
                }
                if (!fast_retry) clean_disconnect = true;
                break;
            }
            sc.last_active_tick = now_tick;
        }

        u32 enc_slot = (u32)(slot_idx % s_PoolSlots);
        S2PullNv12Reply reply = {};
        u32 req_slot = use_live_cfg ? (enc_slot | S2WaitSlotFlagLiveCfg) : enc_slot;
        u32 prc = s2RelayWaitSlot(last_seq, req_slot, &reply);
        if (use_live_cfg && prc == MAKERESULT(Module_Libnx, LibnxError_BadInput)) {
            use_live_cfg = false;
            prc = s2RelayWaitSlot(last_seq, enc_slot, &reply);
        }
        if (R_FAILED(prc)) {
            u64 fail_tick = mkwGetTick();
            if (fail_tick < sc.last_active_tick || (fail_tick - sc.last_active_tick) >= suspend_gap_ticks) {
                if (recoverFromSuspendInPlace(sc, active_bitrate, cur_enc_bitrate,
                                              bitrate_scaled_high_fps, last_measured_fps, last_seq,
                                              fps_win_frames, fps_win_start_tick, fast_retry)) {
                    continue;
                }
                if (!fast_retry) clean_disconnect = true;
            } else if (prc == MAKERESULT(Module_Libnx, LibnxError_NotInitialized)) {
                clean_disconnect = true;
            } else if (isTransientRelayRc(prc)) {
                fast_retry = true;
            }
            break;
        }
        if (s_Exiting.load(std::memory_order_acquire) != 0u || !isAppInFocus()) {
            clean_disconnect = true;
            break;
        }
        {
            u64 now_tick = mkwGetTick();
            if (now_tick < sc.last_active_tick || (now_tick - sc.last_active_tick) >= suspend_gap_ticks) {
                if (recoverFromSuspendInPlace(sc, active_bitrate, cur_enc_bitrate,
                                              bitrate_scaled_high_fps, last_measured_fps, last_seq,
                                              fps_win_frames, fps_win_start_tick, fast_retry)) {
                    continue;
                }
                if (!fast_retry) clean_disconnect = true;
                break;
            }
            sc.last_active_tick = now_tick;
        }

        /* CRITICAL: Handle live bitrate update BEFORE checking reply.bytes == 0u (avoids static-screen spin) */
        bool cfg_dirty = (reply.stride & S2Nv12StrideCfgDirty) != 0u;
        reply.stride &= ~S2Nv12StrideCfgDirty;
        if (cfg_dirty) {
            S2RelayConfigOut cfg = {};
            if (R_SUCCEEDED(s2RelayGetConfig(&cfg)) &&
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
                    if (encSetDynamicBitrate7f(s_Enc.enc_svc_handle, desired_bitrate, true) == 0u) {
                        cur_enc_bitrate = desired_bitrate;
                    }
                }
            }
        }

        if (reply.bytes != 0u && (reply.width != CapWidth || reply.height != CapHeight)) {
            res_mismatch = true;
            break;
        }
        if (reply.bytes == 0u) {
            if (!isAppInFocus()) { clean_disconnect = true; break; }
            mkwH264DrainOnly(&s_Enc);
            if (sc.suspended) {
                if (recoverFromSuspendInPlace(sc, active_bitrate, cur_enc_bitrate,
                                              bitrate_scaled_high_fps, last_measured_fps, last_seq,
                                              fps_win_frames, fps_win_start_tick, fast_retry)) {
                    continue;
                }
                if (!fast_retry) clean_disconnect = true;
                break;
            }
            if (s_Enc.pkt_error) {
                classifyPktError();
                break;
            }
            if (!isAppInFocus()) { clean_disconnect = true; break; }
            mkwSleepMs(5u);
            continue;
        }

        last_seq = reply.seq;

        /* Pre-submit drain to keep NVENC's uselowbuffer input queue free */
        if (!isAppInFocus()) { clean_disconnect = true; break; }
        mkwH264DrainOnly(&s_Enc);
        if (sc.suspended) {
            if (recoverFromSuspendInPlace(sc, active_bitrate, cur_enc_bitrate,
                                          bitrate_scaled_high_fps, last_measured_fps, last_seq,
                                          fps_win_frames, fps_win_start_tick, fast_retry)) {
                continue;
            }
            if (!fast_retry) clean_disconnect = true;
            break;
        }
        if (s_Enc.pkt_error) {
            classifyPktError();
            break;
        }
        if (!isAppInFocus()) { clean_disconnect = true; break; }

        u64 pts_ns = ticksToNs(mkwGetTick() - session_start_tick, tick_freq);

        u32 sub_rc = mkwH264Submit(&s_Enc, s_PoolImgId, enc_slot, nullptr, pts_ns, false,
                                   0, 0, 0, 0, nullptr);
        if (sub_rc == ResultEncBusy) {
            for (int retry = 0; retry < 8 && sub_rc == ResultEncBusy; retry++) {
                if (s_Exiting.load(std::memory_order_acquire) != 0u || !isAppInFocus()) break;
                mkwH264DrainOnly(&s_Enc);
                if (s_Enc.pkt_error || sc.suspended) break;
                if (!isAppInFocus()) break;
                mkwSleepMs(2u);
                if (s_Exiting.load(std::memory_order_acquire) != 0u || !isAppInFocus()) break;
                sub_rc = mkwH264Submit(&s_Enc, s_PoolImgId, enc_slot, nullptr, pts_ns, false,
                                       0, 0, 0, 0, nullptr);
            }
        }
        if (sc.suspended) {
            if (recoverFromSuspendInPlace(sc, active_bitrate, cur_enc_bitrate,
                                          bitrate_scaled_high_fps, last_measured_fps, last_seq,
                                          fps_win_frames, fps_win_start_tick, fast_retry)) {
                continue;
            }
            if (!fast_retry) clean_disconnect = true;
            break;
        }
        if (s_Enc.pkt_error) {
            classifyPktError();
            break;
        }
        if (s_Exiting.load(std::memory_order_acquire) != 0u || !isAppInFocus()) {
            clean_disconnect = true;
            break;
        }
        {
            u64 now_tick = mkwGetTick();
            if (now_tick < sc.last_active_tick || (now_tick - sc.last_active_tick) >= suspend_gap_ticks) {
                if (recoverFromSuspendInPlace(sc, active_bitrate, cur_enc_bitrate,
                                              bitrate_scaled_high_fps, last_measured_fps, last_seq,
                                              fps_win_frames, fps_win_start_tick, fast_retry)) {
                    continue;
                }
                if (!fast_retry) clean_disconnect = true;
                break;
            }
            sc.last_active_tick = now_tick;
        }
        if (sub_rc == ResultEncBusy) {
            busy_streak++;
            slot_idx++; /* Advance slot so next WAIT_SLOT never overwrites an in-flight NVENC input slot */
            if (busy_streak < 60u) {
                continue; /* Drop single busy frame without tearing down NVENC */
            }
        }
        if (sub_rc != 0u) break;
        busy_streak = 0u;
        slot_idx++;

        /* Dynamically scale 0081 target bitrate via TIPC 0x7f when FPS > 70 (120Hz overshoot guard) */
        fps_win_frames++;
        if (fps_win_frames >= 60u) {
            u64 win_end_tick = mkwGetTick();
            u64 win_ns = ticksToNs(win_end_tick - fps_win_start_tick, tick_freq);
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
                    if (encSetDynamicBitrate7f(s_Enc.enc_svc_handle, desired_bitrate, false) == 0u) {
                        cur_enc_bitrate = desired_bitrate;
                    }
                }
            }
            fps_win_frames = 0u;
            fps_win_start_tick = win_end_tick;
        }

        if (!isAppInFocus()) { clean_disconnect = true; break; }
        mkwH264DrainOnly(&s_Enc);
        if (sc.suspended) {
            if (recoverFromSuspendInPlace(sc, active_bitrate, cur_enc_bitrate,
                                          bitrate_scaled_high_fps, last_measured_fps, last_seq,
                                          fps_win_frames, fps_win_start_tick, fast_retry)) {
                continue;
            }
            if (!fast_retry) clean_disconnect = true;
            break;
        }
        if (s_Enc.pkt_error) {
            classifyPktError();
            break;
        }
        if (!isAppInFocus()) { clean_disconnect = true; break; }
        sc.last_active_tick = mkwGetTick();
    }

    /* Strict teardown order: stop/finalize/unmap 0081 -> release lease on 003a (tmem handles already closed) */
    mkwH264Finish(&s_Enc, cleanupImagePools, nullptr);
    if (tmem_work != INVALID_HANDLE) svcCloseHandle(tmem_work);
    if (tmem_pool != INVALID_HANDLE) svcCloseHandle(tmem_pool);
    s2RelayReleaseTmem();
    if (!clean_disconnect && s_Exiting.load(std::memory_order_acquire) == 0u) {
        logStatus(fast_retry ? "FAST_RETRY" : (sc.suspended ? "SUSPENDED" : (res_mismatch ? "RES_MISMATCH" : "STREAM_STOPPING")));
    }
    s_EncRunning.store(0u, std::memory_order_seq_cst);
    if (fast_retry) return StreamExit_FastRetry;
    if (sc.suspended) return StreamExit_Suspended;
    if (res_mismatch) return StreamExit_ResMismatch;
    return clean_disconnect ? StreamExit_CleanDisconnect : StreamExit_Error;
}

static void bgRelayStreamThread(void* arg) {
    (void)arg;

    /* Let the game complete early boot & GSV initialization (~1s) */
    for (int i = 0; i < 20 && s_Exiting.load(std::memory_order_acquire) == 0u; i++) {
        mkwSleepMs(50u);
    }
    if (s_Exiting.load(std::memory_order_acquire) != 0u) return;

    logStatus("RELAY_THREAD_READY");

    /* Wait until the game has initialized nn::gsv (and thus nn::oe/nn::am) before calling isAppInFocus() */
    while (s_Exiting.load(std::memory_order_acquire) == 0u && queryGsvHandle() == 0u) {
        mkwSleepMs(200u);
    }
    if (s_Exiting.load(std::memory_order_acquire) != 0u) return;

    while (s_Exiting.load(std::memory_order_acquire) == 0u) {
        if (!isAppInFocusUncached()) {
            if (s2RelayIsOpen()) {
                s2RelayClose();
            }
            mkwSleepMs(16u);
            continue;
        }
        if (!s2RelayIsOpen()) {
            if (s2RelayOpen() != 0u) {
                mkwSleepMs(500u);
                continue;
            }
        }

        u32 viewer_active = 0u;
        u32 prc = s2RelayPollViewer(&viewer_active);
        if (prc != 0u) {
            s2RelayClose();
            mkwSleepMs(500u);
            continue;
        }

        if (viewer_active == 0u) {
            mkwSleepMs(100u);
            continue;
        }

        u32 gsv = queryGsvHandle();
        if (s_Exiting.load(std::memory_order_acquire) != 0u) break;
        if (gsv == 0u || !isAppInFocusUncached()) {
            mkwSleepMs(50u);
            continue;
        }

        StreamExit exit_kind = streamToRelay(gsv);
        if (s_Exiting.load(std::memory_order_acquire) != 0u) break;

        /* FastRetry (transient relay error / TMEM unmap contention / 0x7f fallback): 150 ms.
         * Suspended: 160 ms settle. Resolution mismatch: 1 s. Repeated 0-frame 0081 init failure: 3 s. */
        if (exit_kind == StreamExit_FastRetry) {
            for (int i = 0; i < 15 && s_Exiting.load(std::memory_order_acquire) == 0u && isAppInFocusUncached(); i++) {
                mkwSleepMs(10u);
            }
        } else if (exit_kind == StreamExit_Suspended) {
            for (int i = 0; i < 16 && s_Exiting.load(std::memory_order_acquire) == 0u && isAppInFocusUncached(); i++) {
                mkwSleepMs(10u);
            }
        } else if (exit_kind == StreamExit_ResMismatch) {
            for (int i = 0; i < 20 && s_Exiting.load(std::memory_order_acquire) == 0u && isAppInFocusUncached(); i++) {
                mkwSleepMs(50u);
            }
        } else if (exit_kind == StreamExit_CleanDisconnect || s_Enc.frames_submitted != 0u) {
            mkwSleepMs(50u);
        } else {
            for (int i = 0; i < 60 && s_Exiting.load(std::memory_order_acquire) == 0u && isAppInFocusUncached(); i++) {
                mkwSleepMs(50u);
            }
        }
    }
    if (s2RelayIsOpen()) s2RelayClose();
}

} // namespace

HOOK_DEFINE_TRAMPOLINE(HookExitApplication) {
    static void Callback() {
        s_Exiting.store(1u, std::memory_order_seq_cst);
        stopEncoderAndWait();
        Orig();
    }
};

HOOK_DEFINE_TRAMPOLINE(HookOsExitProcess) {
    static void Callback() {
        s_Exiting.store(1u, std::memory_order_seq_cst);
        stopEncoderAndWait();
        Orig();
    }
};

extern "C" void exl_main(void* x0, void* x1) {
    (void)x0;
    (void)x1;

    exl::hook::Initialize();

    if (reinterpret_cast<uintptr_t>(&nnOeExitApplication) != 0u)
        HookExitApplication::InstallAtFuncPtr(nnOeExitApplication);
    if (reinterpret_cast<uintptr_t>(&nnOsExitProcessSym) != 0u)
        HookOsExitProcess::InstallAtFuncPtr(nnOsExitProcessSym);

    (void)mkwSpawnThread(bgRelayStreamThread, nullptr);
}

extern "C" NORETURN void exl_exception_entry() {
    EXL_ABORT("Default exception handler called!");
}
