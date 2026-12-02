#include "lib.hpp"
#include <lib/kaihen/stream_ipc.h>

#include <arm_neon.h>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace {

struct GsvImageLayoutView {
    u64 version;
    u32 size;               // (height - 1) << 16 | (width - 1)
    u32 reserved_xc;
    u8  block_height_log2;
    u8  reserved_x11[3];
    u32 pitch_gobs;
    u32 pixel_format;
    u8  block_format;
    u16 luminance;
    u8  reserved_x1f[33];
} __attribute__((packed));

struct SwapchainSlotInfo {
    bool  seen;
    u32   index;
    u32   image_id;
    u32   width;
    u32   height;
    u32   pixel_format;
    u32   pitch_gobs;
    u8    block_height_log2;
    u8    block_format;
    u16   luminance;
    s32   fd;
    u32   mem_size;
    u32   mem_off;
    u32   rc_import;
    u32   nvrm_h;
    void* cpu_va;
    u32   gpu_mem;
};

static constexpr size_t MaxTrackedSlots    = 8;
static constexpr u32    SpawnAtFrame       = 30u;         // spawn BG thread ~0.5s into rendering
static constexpr u64    TickFreqHz         = 19200000ULL;
static constexpr u64    FramePaceTicks     = 230400ULL;   // 12.0 ms: 60Hz (16.67ms) never drops on jitter; 120Hz (8.33ms) paces to 60Hz
static constexpr u64    PresentStallTicks  = 28800000ULL; // 1.5s no Present (HOME menu) -> graceful NVENC release
static constexpr u32    MaxOutW            = 1920u;
static constexpr u32    ResultEncBusy      = 0x001CEE6Fu; // gsv_s1 Submit: no free input buffer yet

static SwapchainSlotInfo s_Slots[MaxTrackedSlots] = {};
static std::atomic<u32> s_SlotSeq{0};
static void* s_WindowSelf = nullptr;
static std::atomic<u32> s_InDetile{0};
static std::atomic<u32> s_StopRequested{0};
static std::atomic<u32> s_EncRunning{0};
static std::atomic<size_t> s_AddedHeap{0};
static std::atomic<u32> s_FbcStripped{0};
static std::atomic<u32> s_GameSetHeapCalls{0};
static std::atomic<size_t> s_LastGameSetHeapReq{0};
static std::atomic<u32> s_InsertEvents{0};
static std::atomic<u32> s_TeardownEvents{0};
static std::atomic<u32> s_PresentCount{0};
static std::atomic<u32> s_PresentSeq{0};
static u32 s_LastSlotVal = 0;
static u8  s_LastSyncVal[16] = {};
static bool s_HasLastSync = false;
static std::atomic<u32> s_BgSpawned{0};
static std::atomic<u32> s_CropW{0};
static std::atomic<u32> s_CropH{0};
static std::atomic<u32> s_GsvHandle{0};

// active EncodeImagePool (TIPC 0x403, RGBA8888 Pitch-Linear)
static u32       s_PoolSlots     = 3u;
static u64       s_PoolSize      = 0;
static uintptr_t s_PoolBufAddr   = 0;
static size_t    s_PoolBufSize   = 0;
static u32       s_PoolNativeMem = 0;
static u32       s_PoolImgId     = 0;

static u32 s_XOff[MaxOutW];
static ShH264Encoder s_Enc = {};

extern "C" void* nnGsvGetUserSession(void)
    __asm__("_ZN2nn3gsv14GetUserSessionEv");

extern "C" u32 nnOsSetMemoryHeapSizeSym(size_t size)
    __asm__("_ZN2nn2os17SetMemoryHeapSizeEm");

extern "C" u32 nnWsiInsertTextureImplV2(void* self, u32 index, const void* tex_info_v2, const void* pref)
    __asm__("_ZN2nn3wsi5ounce6native12NativeWindow17InsertTextureImplEjPKNS0_2nv13TextureInfoV2ERKNS_3gsv7imgdesc4impl4user5ounce27GpuOunceUserImagePreferenceE")
    __attribute__((weak, visibility("default")));

extern "C" u32 nnWsiInsertTextureImplV1(void* self, u32 index, const void* tex_info_v1, const void* pref)
    __asm__("_ZN2nn3wsi5ounce6native12NativeWindow17InsertTextureImplEjPKNS0_2nv13TextureInfoV1ERKNS_3gsv27GpuOunceUserImagePreferenceE")
    __attribute__((weak, visibility("default")));

extern "C" void* nvnBootstrapLoaderSym(const char* name)
    __asm__("nvnBootstrapLoader")
    __attribute__((weak, visibility("default")));

extern "C" void* nvnDeviceGetProcAddressSym(const void* device, const char* name)
    __asm__("nvnDeviceGetProcAddress")
    __attribute__((weak, visibility("default")));

using NvnDevGetProcAddrFn   = void* (*)(const void* device, const char* name);
using NvnTexBuilderSetFlags = void  (*)(void* builder, int flags);

static NvnDevGetProcAddrFn   s_OrigNvnDevGetProcAddr   = nullptr;
static NvnTexBuilderSetFlags s_OrigNvnTexBuilderSetFlags = nullptr;

static void myNvnTexBuilderSetFlags(void* builder, int flags) {
    /* NVN_TEXTURE_FLAGS_DISPLAY_BIT = 0x1, NVN_TEXTURE_FLAGS_COMPRESSIBLE_BIT = 0x8.
     * Strip ROP framebuffer compression on the 2-3 display swapchain textures ONLY so CPU
     * detiling reads clean uncompressed pixels on solid/flat menus (e.g. Legends Z-A map). */
    if ((flags & 0x1) != 0 && (flags & 0x8) != 0) {
        flags &= ~0x8;
        s_FbcStripped.fetch_add(1u, std::memory_order_relaxed);
    }
    if (s_OrigNvnTexBuilderSetFlags) {
        s_OrigNvnTexBuilderSetFlags(builder, flags);
    }
}

static void* myNvnDevGetProcAddr(const void* device, const char* name) {
    void* fn = s_OrigNvnDevGetProcAddr ? s_OrigNvnDevGetProcAddr(device, name) : nullptr;
    if (fn && name && std::strcmp(name, "nvnTextureBuilderSetFlags") == 0) {
        s_OrigNvnTexBuilderSetFlags = reinterpret_cast<NvnTexBuilderSetFlags>(fn);
        return reinterpret_cast<void*>(&myNvnTexBuilderSetFlags);
    }
    return fn;
}

extern "C" bool nnGsTimedWaitNativeSync(const void* sync_16b, s64 timeout_ns)
    __asm__("_ZN2nn2gs19TimedWaitNativeSyncERKNS0_16NativeSyncHandleENS_8TimeSpanE")
    __attribute__((weak, visibility("default")));

extern "C" void nnWsiRemoveTextureImpl(void* self, u32 index, const void* native_sync)
    __asm__("_ZN2nn3wsi5ounce6native12NativeWindow17RemoveTextureImplEjRKNS_2gs16NativeSyncHandleE")
    __attribute__((weak, visibility("default")));

extern "C" void nnWsiFinalize(void* self)
    __asm__("_ZN2nn3wsi5ounce6native12NativeWindow8FinalizeEv")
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

extern "C" void nnDiagAbortRes(const u32* res)
    __asm__("_ZN2nn4diag6detail5AbortEPKNS_6ResultE")
    __attribute__((weak, visibility("default")));

extern "C" void nnDiagVAbortImpl(const char* expr, const char* func, const char* file, int line,
                                 const u32* res, const void* exc, const char* fmt, void* va)
    __asm__("_ZN2nn4diag6detail10VAbortImplEPKcS3_S3_iPKNS_6ResultEPKNS_2os17UserExceptionInfoES3_RSt9__va_list")
    __attribute__((weak, visibility("default")));

static void logAbortLine(const char* msg) {
    uint32_t h = 0;
    if (shPluginOpen(&h) == 0u && h != 0u) {
        shPluginLog(h, msg);
        shPluginClose(h);
    }
}

extern "C" void nnWsiPresent(void* self, u32 index, const void* native_sync)
    __asm__("_ZN2nn3wsi5ounce6native12NativeWindow7PresentEjRKNS_2gs16NativeSyncHandleE");

extern "C" void nnWsiUpdateCrop(void* self, const void* plugin_win_v2)
    __asm__("_ZN2nn3wsi5ounce6native12NativeWindow10UpdateCropEPK24NVNdisplayPluginWindowV2");

static bool readPresentSnapshot(u32& out_slot, u8 out_sync[16], bool& out_has_sync) {
    for (int tries = 0; tries < 8; tries++) {
        u32 seq0 = s_PresentSeq.load(std::memory_order_acquire);
        if (seq0 & 1u) continue;
        out_slot     = s_LastSlotVal;
        out_has_sync = s_HasLastSync;
        std::memcpy(out_sync, s_LastSyncVal, 16u);
        std::atomic_thread_fence(std::memory_order_acquire);
        u32 seq1 = s_PresentSeq.load(std::memory_order_acquire);
        if (seq0 == seq1) return true;
    }
    return false;
}

static void waitForDetileIdle() {
    while (s_InDetile.load(std::memory_order_seq_cst) != 0u) {
        shSleepMs(1u);
    }
}

static bool readSlotSnapshot(u32 idx, SwapchainSlotInfo& out) {
    if (idx >= MaxTrackedSlots) return false;
    for (int tries = 0; tries < 8; tries++) {
        u32 seq0 = s_SlotSeq.load(std::memory_order_acquire);
        if (seq0 & 1u) continue;
        out = s_Slots[idx];
        std::atomic_thread_fence(std::memory_order_acquire);
        u32 seq1 = s_SlotSeq.load(std::memory_order_acquire);
        if (seq0 == seq1) {
            return out.seen && out.cpu_va != nullptr;
        }
    }
    return false;
}

static inline u32 tegraXOff(u32 sx, u32 gob_log2) {
    u32 xb = sx << 2;
    u32 blk_shift = 9u + gob_log2;
    return ((xb >> 6) << blk_shift) | ((xb & 32u) << 3) | ((xb & 16u) << 2) | (xb & 15u);
}

static inline size_t tegraYOff(u32 sy, u32 pitch_gobs, u32 gob_log2) {
    u32 blk_shift = 9u + gob_log2;
    size_t row_block_stride = (size_t)pitch_gobs << blk_shift;
    u32 gob_mask = (1u << gob_log2) - 1u;
    return (size_t)(sy >> (3u + gob_log2)) * row_block_stride
         + ((size_t)((sy >> 3) & gob_mask) << 9)
         + ((size_t)(sy & 4u) << 5)
         + ((size_t)(sy & 3u) << 4);
}

// NEON 4->3 exact area filter on 4 RGBA8888 pixels -> 3 RGBA8888 pixels (12 bytes):
//   d0 = (3*p0 + 1*p1)/4, d1 = (p1 + p2)/2, d2 = (1*p2 + 3*p3)/4
static inline void downsample4To3RowNeon(uint8x16_t v, u8* dst) {
    uint8x16_t sh4   = vextq_u8(v, v, 4);
    uint8x16_t m     = vrhaddq_u8(v, sh4);
    uint8x16_t left  = vrhaddq_u8(v, m);
    uint8x16_t right = vrhaddq_u8(sh4, m);
    u64 d01 = (u64)vgetq_lane_u32(vreinterpretq_u32_u8(left), 0)
            | ((u64)vgetq_lane_u32(vreinterpretq_u32_u8(m), 1) << 32);
    u32 d2  = vgetq_lane_u32(vreinterpretq_u32_u8(right), 2);
    std::memcpy(dst + 0, &d01, 8u);
    std::memcpy(dst + 8, &d2,  4u);
}

// fast 512B GOB-sequential NEON 4x4->3x3 area-filtered detiler: 2560x1440 --> 1920x1080
static void detile1440pTo1080pFast(const u8* src_base, u32 pitch_gobs, u32 gob_log2, u8* dst_rgba) {
    const u32 gobs_per_blk      = 1u << gob_log2;
    const u32 blk_shift         = 9u + gob_log2;
    const u32 total_gobs        = 180u;
    const u32 num_blk_rows      = (total_gobs + gobs_per_blk - 1u) >> gob_log2;
    const size_t blk_row_stride = (size_t)pitch_gobs << blk_shift;
    const size_t dst_row_stride = 1920u * 4u;
    static constexpr u32 kChunkOff[4] = { 0u, 64u, 256u, 320u };
    alignas(64) u8 gob[512];

    for (u32 by = 0; by < num_blk_rows; by++) {
        const u32 gob_y0 = by << gob_log2;
        const u32 rem = total_gobs - gob_y0;
        const u32 gobs_in_blk = (rem < gobs_per_blk) ? rem : gobs_per_blk;
        const u8* blk_row = src_base + (size_t)by * blk_row_stride;
        for (u32 bx = 0; bx < 160u; bx++) {
            const u8* blk = blk_row + ((size_t)bx << blk_shift);
            const size_t dx_off = (size_t)bx * 48u;
            for (u32 g = 0; g < gobs_in_blk; g++) {
                if (g + 1u < gobs_in_blk) {
                    __builtin_prefetch(blk + ((size_t)(g + 1u) << 9), 0, 0);
                }
                std::memcpy(gob, blk + ((size_t)g << 9), 512u);
                const u32 dy0 = (gob_y0 + g) * 6u;
                for (u32 half = 0; half < 2u; half++) {
                    const u8* hb = gob + (size_t)half * 128u;
                    u8* dst0 = dst_rgba + (size_t)(dy0 + half * 3u + 0u) * dst_row_stride + dx_off;
                    u8* dst1 = dst0 + dst_row_stride;
                    u8* dst2 = dst1 + dst_row_stride;
                    for (u32 c = 0; c < 4u; c++) {
                        const u8* cb = hb + kChunkOff[c];
                        uint8x16_t r0 = vld1q_u8(cb +  0u);
                        uint8x16_t r1 = vld1q_u8(cb + 16u);
                        uint8x16_t r2 = vld1q_u8(cb + 32u);
                        uint8x16_t r3 = vld1q_u8(cb + 48u);

                        uint8x16_t v0 = vrhaddq_u8(r0, vrhaddq_u8(r0, r1));
                        uint8x16_t v1 = vrhaddq_u8(r1, r2);
                        uint8x16_t v2 = vrhaddq_u8(r3, vrhaddq_u8(r2, r3));

                        downsample4To3RowNeon(v0, dst0 + (size_t)c * 12u);
                        downsample4To3RowNeon(v1, dst1 + (size_t)c * 12u);
                        downsample4To3RowNeon(v2, dst2 + (size_t)c * 12u);
                    }
                }
            }
        }
    }
}

// fast 512B GOB-sequential detiler: 1920x1080 --> 1920x1080
static void detile1080pTo1080pFast(const u8* src_base, u32 pitch_gobs, u32 gob_log2, u8* dst_rgba) {
    const u32 gobs_per_blk      = 1u << gob_log2;
    const u32 blk_shift         = 9u + gob_log2;
    const u32 total_gobs        = 135u;
    const u32 num_blk_rows      = (total_gobs + gobs_per_blk - 1u) >> gob_log2;
    const size_t blk_row_stride = (size_t)pitch_gobs << blk_shift;
    const size_t dst_row_stride = 1920u * 4u;
    alignas(64) u8 gob[512];

    for (u32 by = 0; by < num_blk_rows; by++) {
        const u32 gob_y0 = by << gob_log2;
        const u32 rem = total_gobs - gob_y0;
        const u32 gobs_in_blk = (rem < gobs_per_blk) ? rem : gobs_per_blk;
        const u8* blk_row = src_base + (size_t)by * blk_row_stride;
        for (u32 bx = 0; bx < 120u; bx++) {
            const u8* blk = blk_row + ((size_t)bx << blk_shift);
            const size_t dx_off = (size_t)bx * 64u;
            for (u32 g = 0; g < gobs_in_blk; g++) {
                std::memcpy(gob, blk + ((size_t)g << 9), 512u);
                const u32 dy0 = (gob_y0 + g) * 8u;
                for (u32 r = 0; r < 4u; r++) {
                    u8* d = dst_rgba + (size_t)(dy0 + r) * dst_row_stride + dx_off;
                    const u8* gr = gob + (size_t)r * 16u;
                    std::memcpy(d +  0, gr +   0, 16u);
                    std::memcpy(d + 16, gr +  64, 16u);
                    std::memcpy(d + 32, gr + 256, 16u);
                    std::memcpy(d + 48, gr + 320, 16u);
                }
                for (u32 r = 0; r < 4u; r++) {
                    u8* d = dst_rgba + (size_t)(dy0 + 4u + r) * dst_row_stride + dx_off;
                    const u8* gr = gob + 128u + (size_t)r * 16u;
                    std::memcpy(d +  0, gr +   0, 16u);
                    std::memcpy(d + 16, gr +  64, 16u);
                    std::memcpy(d + 32, gr + 256, 16u);
                    std::memcpy(d + 48, gr + 320, 16u);
                }
            }
        }
    }
}

// fast 512B GOB-sequential NEON 2x2 box-filtered detiler: 3840x2160 (4K) -> 1920x1080
static void detile4KTo1080pFast(const u8* src_base, u32 pitch_gobs, u32 gob_log2, u8* dst_rgba) {
    const u32 gobs_per_blk      = 1u << gob_log2;
    const u32 blk_shift         = 9u + gob_log2;
    const u32 total_gobs        = 270u; /* 2160 / 8 */
    const u32 num_blk_rows      = (total_gobs + gobs_per_blk - 1u) >> gob_log2;
    const size_t blk_row_stride = (size_t)pitch_gobs << blk_shift;
    const size_t dst_row_stride = 1920u * 4u;
    static constexpr u32 kPairOff[4]  = { 0u, 32u, 128u, 160u };
    static constexpr u32 kChunkOff[4] = { 0u, 64u, 256u, 320u };
    alignas(64) u8 gob[512];

    for (u32 by = 0; by < num_blk_rows; by++) {
        const u32 gob_y0 = by << gob_log2;
        const u32 rem = total_gobs - gob_y0;
        const u32 gobs_in_blk = (rem < gobs_per_blk) ? rem : gobs_per_blk;
        const u8* blk_row = src_base + (size_t)by * blk_row_stride;
        for (u32 bx = 0; bx < 240u; bx++) { /* 240 * 16 = 3840 -> 240 * 8 = 1920 */
            const u8* blk = blk_row + ((size_t)bx << blk_shift);
            const size_t dx_off = (size_t)bx * 32u;
            for (u32 g = 0; g < gobs_in_blk; g++) {
                std::memcpy(gob, blk + ((size_t)g << 9), 512u);
                const u32 dy0 = (gob_y0 + g) * 4u;
                for (u32 r = 0; r < 4u; r++) {
                    u8* d = dst_rgba + (size_t)(dy0 + r) * dst_row_stride + dx_off;
                    const u8* pr = gob + kPairOff[r];
                    for (u32 c = 0; c < 4u; c++) {
                        const u8* p = pr + kChunkOff[c];
                        uint8x16_t a   = vrhaddq_u8(vld1q_u8(p), vld1q_u8(p + 16u));
                        uint8x16_t avg = vrhaddq_u8(a, vextq_u8(a, a, 4));
                        uint32x4_t u   = vreinterpretq_u32_u8(avg);
                        u32 px0 = vgetq_lane_u32(u, 0);
                        u32 px1 = vgetq_lane_u32(u, 2);
                        std::memcpy(d + (size_t)c * 8u,      &px0, 4u);
                        std::memcpy(d + (size_t)c * 8u + 4u, &px1, 4u);
                    }
                }
            }
        }
    }
}

// locked 1080p60 output; fast GOB paths for 4K, 1440p & 1080p + general fallback

static void cleanupImagePools(u32 gsv_handle) {
    if (s_PoolImgId != 0u && gsv_handle != 0u) {
        shDestroyEncodeImagePool(gsv_handle, s_PoolImgId);
        s_PoolImgId = 0u;
    }
    if (s_PoolNativeMem != 0u) {
        shDestroyNativeMem(s_PoolNativeMem);
        s_PoolNativeMem = 0u;
    }
    if (s_PoolBufAddr != 0u) {
        shFreeBlock(s_PoolBufAddr, s_PoolBufSize);
        s_PoolBufAddr = 0u;
        s_PoolBufSize = 0u;
    }
}

static bool createEncodePool(u32 gsv, u32 out_w, u32 out_h) {
    for (u32 slots = 3u; slots >= 2u; slots--) {
        s_PoolSlots = slots;
        u64 psz = 0;
        if (shGetEncodePoolSize(gsv, 2u, out_w, out_h, slots, &psz) == 0u && psz > 0u) {
            size_t alloc_sz = ((size_t)psz + 0x1FFFFFu) & ~(size_t)0x1FFFFFu;
            if (shAllocBlock(&s_PoolBufAddr, alloc_sz) == 0u && s_PoolBufAddr != 0u) {
                s_PoolSize    = psz;
                s_PoolBufSize = alloc_sz;
                std::memset(reinterpret_cast<void*>(s_PoolBufAddr), 0, (size_t)psz);
                if (shCreateNativeMemCpu(&s_PoolNativeMem, reinterpret_cast<void*>(s_PoolBufAddr), (size_t)psz) == 0u &&
                    s_PoolNativeMem != 0u) {
                    if (shCreateEncodeImagePool(gsv, 2u, out_w, out_h, slots, s_PoolNativeMem, &s_PoolImgId) == 0u &&
                        s_PoolImgId != 0u) {
                        return true;
                    }
                }
                cleanupImagePools(gsv);
            }
        }
    }
    return false;
}

static bool drainAndPushPackets(uint32_t& plugin_h, u16 out_w, u16 out_h, u32 active_gen,
                                u64 pts_us, ShEncoderConfig& latest_cfg, bool& cfg_updated) {
    const void* pkt_ptr = nullptr;
    u32 pkt_bytes = 0;
    u64 pkt_flags = 0;
    for (int i = 0; i < 8; i++) {
        if (!shH264DrainPacket(&s_Enc, &pkt_ptr, &pkt_bytes, &pkt_flags)) {
            break;
        }
        u32 flags = 0u;
        if (pkt_flags & 1u) flags |= SH_PKT_FLAG_CONFIG;
        if (pkt_flags & 2u) flags |= SH_PKT_FLAG_KEYFRAME;

        ShEncoderConfig reply_cfg = {};
        u32 prc = shPluginPushPacket(plugin_h, pkt_ptr, pkt_bytes, flags,
                                     out_w, out_h, active_gen, pts_us, &reply_cfg);
        if (prc != 0u) {
            shPluginClose(plugin_h);
            plugin_h = 0u;
            return false;
        }
        latest_cfg  = reply_cfg;
        cfg_updated = true;
    }
    return true;
}

static bool isAppInFocus() {
    if (reinterpret_cast<uintptr_t>(&nnOeGetCurrentFocusState) == 0u) return true;
    return nnOeGetCurrentFocusState() == 1u; // 1 = FocusState_InFocus
}

static void stopEncoderAndWait() {
    s_StopRequested.store(1u, std::memory_order_seq_cst);
    waitForDetileIdle();
    for (int i = 0; i < 500 && s_EncRunning.load(std::memory_order_acquire) != 0u; i++) {
        shSleepMs(1u);
    }
}

static void bgStreamThread(void* arg) {
    (void)arg;
    uint32_t plugin_h = 0;
    bool logged_init = false;

    for (;;) {
        // 1. ensure IPC connection to persistent OunceDVR-module.nso
        if (plugin_h == 0u) {
            if (shPluginOpen(&plugin_h) != 0u || plugin_h == 0u) {
                shSleepMs(500u);
                continue;
            }
            shPluginSetStatus(plugin_h, SH_HOOK_STATE_IDLE, 0u, 0u, 0u);
            if (!logged_init) {
                logged_init = true;
                char msg[64];
                std::snprintf(msg, sizeof(msg), "INIT v2=%u v1=%u nvn=%u sync=%u foc=%u fin=%u",
                              (unsigned)(reinterpret_cast<uintptr_t>(&nnWsiInsertTextureImplV2) != 0u),
                              (unsigned)(reinterpret_cast<uintptr_t>(&nnWsiInsertTextureImplV1) != 0u),
                              (unsigned)(reinterpret_cast<uintptr_t>(&nvnBootstrapLoaderSym) != 0u ||
                                         reinterpret_cast<uintptr_t>(&nvnDeviceGetProcAddressSym) != 0u),
                              (unsigned)(reinterpret_cast<uintptr_t>(&nnGsTimedWaitNativeSync) != 0u),
                              (unsigned)(reinterpret_cast<uintptr_t>(&nnOeGetCurrentFocusState) != 0u),
                              (unsigned)(reinterpret_cast<uintptr_t>(&nnWsiFinalize) != 0u));
                shPluginLog(plugin_h, msg);
            }
        }

        // 2. standby loop: 0 MB allocated & 0% CPU until client connects and game is actively presenting
        ShEncoderConfig cfg = {};
        if (shPluginGetConfig(plugin_h, &cfg) != 0u) {
            shPluginClose(plugin_h);
            plugin_h = 0u;
            shSleepMs(500u);
            continue;
        }

        u32 gsv = s_GsvHandle.load(std::memory_order_acquire);
        u32 sl_idx0 = 0;
        u8  dummy_sync[16] = {};
        bool dummy_has = false;
        SwapchainSlotInfo sl0_check = {};
        if (!cfg.active || gsv == 0u ||
            !readPresentSnapshot(sl_idx0, dummy_sync, dummy_has) ||
            !readSlotSnapshot(sl_idx0, sl0_check)) {
            shSleepMs(100u);
            continue;
        }

        // wait for foreground focus and at least one fresh Present before starting
        if (s_StopRequested.load(std::memory_order_acquire) != 0u || !isAppInFocus()) {
            shSleepMs(100u);
            continue;
        }
        u32 p0 = s_PresentCount.load(std::memory_order_acquire);
        shSleepMs(50u);
        if (s_PresentCount.load(std::memory_order_acquire) == p0 ||
            s_StopRequested.load(std::memory_order_acquire) != 0u ||
            !isAppInFocus()) {
            continue;
        }

        // Race-free handshake with HookWindowFinalize: mark active, then re-check s_StopRequested
        s_EncRunning.store(1u, std::memory_order_seq_cst);
        if (s_StopRequested.load(std::memory_order_seq_cst) != 0u) {
            s_EncRunning.store(0u, std::memory_order_seq_cst);
            continue;
        }

        const u32 out_w = 1920u;
        const u32 out_h = 1080u;
        u32 out_br = cfg.bitrate_bps;
        if (out_br < 1000000u)  out_br = 1000000u;
        if (out_br > 25000000u) out_br = 25000000u;
        u32 active_gen = cfg.config_gen;
        u32 active_vgen = cfg.viewer_gen;

        shPluginSetStatus(plugin_h, SH_HOOK_STATE_STARTING, 0u, (u16)out_w, (u16)out_h);

        // 3. start NVENC; auto-expand nn::os::MemoryHeap from unused kernel RAM on tight-heap games
        bool started = shH264Start(&s_Enc, gsv, out_w, out_h, 60u, out_br);
        if (!started) {
            size_t added = 0;
            if (shEnsureHeapHeadroom(0x3C00000u /* 60 MiB */, &added) == 0u) {
                s_AddedHeap.fetch_add(added, std::memory_order_acq_rel);
                started = shH264Start(&s_Enc, gsv, out_w, out_h, 60u, out_br);
            }
        }
        if (!started) {
            s_EncRunning.store(0u, std::memory_order_seq_cst);
            char msg[64];
            std::snprintf(msg, sizeof(msg), "ENC_FAIL rc=0x%X add=%uM",
                          s_Enc.last_rc, (unsigned)(s_AddedHeap.load(std::memory_order_relaxed) >> 20));
            shPluginLog(plugin_h, msg);
            shPluginSetStatus(plugin_h, SH_HOOK_STATE_ERROR, s_Enc.last_rc, (u16)out_w, (u16)out_h);
            shSleepMs(1000u);
            continue;
        }

        // 4. allocate 3-slot (fallback 2-slot) 1080p RGBA8888 Pitch-Linear EncodeImagePool
        if (!createEncodePool(gsv, out_w, out_h)) {
            size_t added = 0;
            if (shEnsureHeapHeadroom(0x1400000u /* 20 MiB */, &added) == 0u) {
                s_AddedHeap.fetch_add(added, std::memory_order_acq_rel);
                createEncodePool(gsv, out_w, out_h);
            }
        }
        if (s_PoolImgId == 0u) {
            shH264Finish(&s_Enc, cleanupImagePools);
            s_EncRunning.store(0u, std::memory_order_seq_cst);
            char msg[64];
            std::snprintf(msg, sizeof(msg), "POOL_FAIL add=%uM",
                          (unsigned)(s_AddedHeap.load(std::memory_order_relaxed) >> 20));
            shPluginLog(plugin_h, msg);
            shPluginSetStatus(plugin_h, SH_HOOK_STATE_ERROR, 0x00001003u, (u16)out_w, (u16)out_h);
            shSleepMs(1000u);
            continue;
        }

        shPluginSetStatus(plugin_h, SH_HOOK_STATE_ENCODING, 0u, (u16)out_w, (u16)out_h);
        {
            u64 mem_tot = 0, mem_used = 0;
            size_t mem_heap = 0;
            shGetMemStats(&mem_tot, &mem_used, &mem_heap);
            char msg[64];
            std::snprintf(msg, sizeof(msg), "ENC tot=%uM used=%uM hp=%uM fbc=%u vm=%u sl=%u",
                          (unsigned)(mem_tot >> 20), (unsigned)(mem_used >> 20),
                          (unsigned)(mem_heap >> 20), (unsigned)s_FbcStripped.load(std::memory_order_relaxed),
                          (unsigned)s_Enc.video_init_mode, (unsigned)s_PoolSlots);
            shPluginLog(plugin_h, msg);
        }

        // 5. live capture + encode + IPC push loop
        const size_t slot_stride = (size_t)(s_PoolSize / s_PoolSlots);
        u32 last_present_seen = s_PresentCount.load(std::memory_order_acquire);
        u64 last_present_tick = shGetTick();
        u64 last_submit_tick  = 0;
        u64 last_poll_tick    = last_present_tick;
        u64 frame_idx         = 0;
        const char* stop_reason = "unknown";
        u32 logged_heap_calls = s_GameSetHeapCalls.load(std::memory_order_relaxed);
        u32 logged_ins_ev     = s_InsertEvents.load(std::memory_order_relaxed);
        u32 logged_td_ev      = s_TeardownEvents.load(std::memory_order_relaxed);

        u32 cached_cw = 0, cached_ch = 0, cached_gob = 0xFFu;
        u32 detile_mode = 0; // 0 = none, 1 = 1440->1080, 2 = 1080->1080, 3 = general, 4 = 4K->1080
        u32 busy_streak = 0;
        u32 busy_total  = 0;
        u32 drop_total  = 0;
        u64 dt_sum_ticks = 0;
        u32 dt_samples   = 0;
        bool logged_skip = false;
        u64 last_focus_tick = last_present_tick;

        for (;;) {
            if (s_StopRequested.load(std::memory_order_acquire) != 0u) {
                stop_reason = "win_finalize";
                break;
            }
            u64 now_tick = shGetTick();
            if ((now_tick - last_focus_tick) >= (TickFreqHz / 10ULL)) {
                last_focus_tick = now_tick;
                if (!isAppInFocus()) {
                    stop_reason = "unfocused";
                    break;
                }
            }
            u32 cur_present = s_PresentCount.load(std::memory_order_acquire);

            if (cur_present == last_present_seen) {
                // drain any ready packets while waiting for next presented frame
                bool cfg_upd = false;
                if (!drainAndPushPackets(plugin_h, (u16)out_w, (u16)out_h, active_gen,
                                         frame_idx * 16667ULL, cfg, cfg_upd)) {
                    break;
                }
                if (cfg_upd && (!cfg.active || cfg.config_gen != active_gen || cfg.viewer_gen != active_vgen)) {
                    stop_reason = "cfg_or_disc";
                    break;
                }

                // periodically check plugin for stop / live reconfig when game is paused
                if ((now_tick - last_poll_tick) >= (TickFreqHz / 10ULL)) {
                    last_poll_tick = now_tick;
                    if (shPluginGetConfig(plugin_h, &cfg) != 0u) {
                        shPluginClose(plugin_h);
                        plugin_h = 0u;
                        stop_reason = "ipc_err";
                        break;
                    }
                    if (!cfg.active || cfg.config_gen != active_gen || cfg.viewer_gen != active_vgen) {
                        stop_reason = "cfg_or_disc";
                        break;
                    }
                }

                // if no Present for 1.5s (e.g. user pressed HOME), cleanly release NVENC
                if ((now_tick - last_present_tick) >= PresentStallTicks) {
                    stop_reason = "present_stall";
                    break;
                }

                shSleepMs(1u);
                continue;
            }

            last_present_seen = cur_present;
            last_present_tick = now_tick;

            // 60Hz pacing: 60fps games pass every frame; 120fps games cleanly sample at 60fps
            if (last_submit_tick != 0 && (now_tick - last_submit_tick) < FramePaceTicks) {
                continue;
            }
            last_submit_tick = now_tick;

            u32 sl_idx = 0;
            u8  frame_sync[16] = {};
            bool has_sync = false;
            if (!readPresentSnapshot(sl_idx, frame_sync, has_sync)) {
                continue;
            }

            /* Wait for GPU to finish rendering this swapchain slot (eliminates mid-frame UI flicker on 2-slot games) */
            if (has_sync && reinterpret_cast<uintptr_t>(&nnGsTimedWaitNativeSync) != 0u) {
                (void)nnGsTimedWaitNativeSync(frame_sync, 16000000LL /* 16 ms */);
            }

            /* Set s_InDetile BEFORE snapshotting slot so RemoveTextureImpl/Finalize cannot unmap mid-detile */
            s_InDetile.store(1u, std::memory_order_seq_cst);

            SwapchainSlotInfo sl = {};
            if (!readSlotSnapshot(sl_idx, sl)) {
                s_InDetile.store(0u, std::memory_order_seq_cst);
                continue;
            }

            u32 cw = s_CropW.load(std::memory_order_acquire);
            u32 ch = s_CropH.load(std::memory_order_acquire);
            if (cw == 0u || ch == 0u) {
                cw = sl.width;
                ch = sl.height;
            }
            if (sl.width > 0u && cw > sl.width)   cw = sl.width;
            if (sl.height > 0u && ch > sl.height) ch = sl.height;

            u32 gob_log2 = (sl.block_height_log2 >= 3u && sl.block_height_log2 <= 7u)
                         ? (u32)(sl.block_height_log2 - 3u) : 4u;

            if (sl.pitch_gobs == 0u || cw < 16u || ch < 16u) {
                s_InDetile.store(0u, std::memory_order_seq_cst);
                if (!logged_skip) {
                    logged_skip = true;
                    char msg[64];
                    std::snprintf(msg, sizeof(msg), "SKIP1 sl=%u p=%u cw=%u ch=%u", sl_idx, sl.pitch_gobs, cw, ch);
                    shPluginLog(plugin_h, msg);
                }
                continue;
            }

            // Per-frame kernel VMA readability check (handles multi-VMA NVN pools safely)
            size_t max_off = tegraYOff(ch - 1u, sl.pitch_gobs, gob_log2)
                           + tegraXOff(cw - 1u, gob_log2) + 4u;
            uintptr_t va = reinterpret_cast<uintptr_t>(sl.cpu_va) + sl.mem_off;
            u32 st = 0, perm = 0;
            u64 avail_bytes = 0;
            bool mem_ok = (shQueryMemInfo(va, &st, &perm, &avail_bytes) == 0u && (perm & 1u) != 0u);
            if (mem_ok && avail_bytes < (u64)max_off) {
                u32 st2 = 0, perm2 = 0;
                mem_ok = (shQueryMemInfo(va + max_off - 4u, &st2, &perm2, nullptr) == 0u && (perm2 & 1u) != 0u);
            }
            if (!mem_ok) {
                s_InDetile.store(0u, std::memory_order_seq_cst);
                if (!logged_skip) {
                    logged_skip = true;
                    char msg[64];
                    std::snprintf(msg, sizeof(msg), "SKIP2 sl=%u off=%X sz=%X max=%X av=%X p=%u",
                                  sl_idx, sl.mem_off, sl.mem_size, (unsigned)max_off,
                                  (unsigned)avail_bytes, perm);
                    shPluginLog(plugin_h, msg);
                }
                continue;
            }

            // Recompute detile mode / lookup table if crop or block height changed
            bool crop_changed = (cw != cached_cw || ch != cached_ch || gob_log2 != cached_gob || detile_mode == 0u);
            if (crop_changed) {
                cached_cw = cw;
                cached_ch = ch;
                cached_gob = gob_log2;
                if (cw == 3840u && ch == 2160u && sl.pitch_gobs >= 240u) {
                    detile_mode = 4u;
                } else if (cw == 2560u && ch == 1440u && sl.pitch_gobs >= 160u) {
                    detile_mode = 1u;
                } else if (cw == 1920u && ch == 1080u && sl.pitch_gobs >= 120u) {
                    detile_mode = 2u;
                } else {
                    detile_mode = 3u;
                    for (u32 dx = 0; dx < out_w; dx++) {
                        s_XOff[dx] = tegraXOff((dx * cw) / out_w, gob_log2);
                    }
                }
            }

            u32 img_idx = (u32)(frame_idx % s_PoolSlots);
            u8* dst = reinterpret_cast<u8*>(s_PoolBufAddr) + (size_t)img_idx * slot_stride;
            const u8* src = reinterpret_cast<const u8*>(va);

            u64 dt_t0 = shGetTick();
            if (detile_mode == 4u) {
                detile4KTo1080pFast(src, sl.pitch_gobs, gob_log2, dst);
            } else if (detile_mode == 1u) {
                detile1440pTo1080pFast(src, sl.pitch_gobs, gob_log2, dst);
            } else if (detile_mode == 2u) {
                detile1080pTo1080pFast(src, sl.pitch_gobs, gob_log2, dst);
            } else {
                u32* out_px = reinterpret_cast<u32*>(dst);
                for (u32 dy = 0; dy < out_h; dy++) {
                    u32 sy = (dy * ch) / out_h;
                    const u8* rb = src + tegraYOff(sy, sl.pitch_gobs, gob_log2);
                    u32* dr = out_px + (size_t)dy * out_w;
                    for (u32 dx = 0; dx < out_w; dx++) {
                        u32 px;
                        std::memcpy(&px, rb + s_XOff[dx], 4);
                        dr[dx] = px;
                    }
                }
            }
            dt_sum_ticks += (shGetTick() - dt_t0);
            dt_samples++;

            s_InDetile.store(0u, std::memory_order_seq_cst);

            if (crop_changed) {
                char msg[64];
                std::snprintf(msg, sizeof(msg), "CROP %ux%u sl=%ux%u p=%u g=%u m=%u",
                              cw, ch, sl.width, sl.height, sl.pitch_gobs, gob_log2, detile_mode);
                shPluginLog(plugin_h, msg);
            }

            u32 cur_heap_calls = s_GameSetHeapCalls.load(std::memory_order_relaxed);
            if (cur_heap_calls != logged_heap_calls) {
                logged_heap_calls = cur_heap_calls;
                char msg[64];
                std::snprintf(msg, sizeof(msg), "GAME SetHeap #%u req=%uM",
                              cur_heap_calls,
                              (unsigned)(s_LastGameSetHeapReq.load(std::memory_order_relaxed) >> 20));
                shPluginLog(plugin_h, msg);
            }
            u32 cur_ins = s_InsertEvents.load(std::memory_order_relaxed);
            u32 cur_td  = s_TeardownEvents.load(std::memory_order_relaxed);
            if (cur_ins != logged_ins_ev || cur_td != logged_td_ev) {
                logged_ins_ev = cur_ins;
                logged_td_ev  = cur_td;
                char msg[64];
                std::snprintf(msg, sizeof(msg), "WSI ins=%u td=%u", cur_ins, cur_td);
                shPluginLog(plugin_h, msg);
            }

            u64 pts_ns = frame_idx * 16666667ULL;

            // Drain any finished packets first to keep NVENC's uselowbuffer queue free before Submit
            bool pre_upd = false;
            if (!drainAndPushPackets(plugin_h, (u16)out_w, (u16)out_h, active_gen,
                                     pts_ns / 1000ULL, cfg, pre_upd)) {
                stop_reason = "push_err";
                break;
            }
            if (pre_upd) {
                last_poll_tick = now_tick;
                if (!cfg.active || cfg.config_gen != active_gen || cfg.viewer_gen != active_vgen) {
                    stop_reason = "cfg_or_disc";
                    break;
                }
            }

            u32 sub_rc = shH264Submit(&s_Enc, s_PoolImgId, img_idx, pts_ns);
            if (sub_rc == ResultEncBusy) {
                busy_total++;
                for (int retry = 0; retry < 8 && sub_rc == ResultEncBusy; retry++) {
                    if (s_StopRequested.load(std::memory_order_acquire) != 0u) break;
                    bool r_upd = false;
                    (void)drainAndPushPackets(plugin_h, (u16)out_w, (u16)out_h, active_gen,
                                              pts_ns / 1000ULL, cfg, r_upd);
                    shSleepMs(2u);
                    sub_rc = shH264Submit(&s_Enc, s_PoolImgId, img_idx, pts_ns);
                }
            }
            if (sub_rc == ResultEncBusy) {
                busy_streak++;
                drop_total++;
                if (busy_streak < 60u) {
                    continue; // drop single frame without tearing down NVENC
                }
            }
            if (sub_rc != 0u) {
                shPluginSetStatus(plugin_h, SH_HOOK_STATE_ERROR, sub_rc, (u16)out_w, (u16)out_h);
                stop_reason = "submit_err";
                break;
            }
            busy_streak = 0u;
            frame_idx++;
            if (dt_samples >= 300u) {
                u32 avg_us = (u32)((dt_sum_ticks * 1000000ULL) / (TickFreqHz * (u64)dt_samples));
                char msg[64];
                std::snprintf(msg, sizeof(msg), "TIMING dt=%uus busy=%u drop=%u",
                              avg_us, busy_total, drop_total);
                shPluginLog(plugin_h, msg);
                dt_sum_ticks = 0;
                dt_samples = 0;
                busy_total = 0;
                drop_total = 0;
            }

            bool cfg_upd = false;
            if (!drainAndPushPackets(plugin_h, (u16)out_w, (u16)out_h, active_gen,
                                     pts_ns / 1000ULL, cfg, cfg_upd)) {
                stop_reason = "push_err";
                break;
            }
            if (cfg_upd) {
                last_poll_tick = now_tick;
                if (!cfg.active || cfg.config_gen != active_gen || cfg.viewer_gen != active_vgen) {
                    stop_reason = "cfg_or_disc";
                    break;
                }
            }
        }

        // 6. clean teardown (Stop --> Finalize --> DestroyPool --> Release --> FreeMem)
        if (plugin_h != 0u) {
            char msg[64];
            std::snprintf(msg, sizeof(msg), "STOP reason=%s frames=%llu",
                          stop_reason, (unsigned long long)frame_idx);
            shPluginLog(plugin_h, msg);
        }
        shH264Finish(&s_Enc, cleanupImagePools);
        s_EncRunning.store(0u, std::memory_order_seq_cst);
        if (plugin_h != 0u) {
            shPluginSetStatus(plugin_h, SH_HOOK_STATE_IDLE, 0u, (u16)out_w, (u16)out_h);
        }
        shSleepMs(50u);
    }
}

} // namespace

HOOK_DEFINE_TRAMPOLINE(HookDiagAbortRes) {
    static void Callback(const u32* res) {
        u32 rc = res ? *res : 0xFFFFFFFFu;
        uintptr_t lr = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        char msg[64];
        std::snprintf(msg, sizeof(msg), "ABORT rc=0x%08X mod=%u desc=%u lr=0x%llX",
                      rc, rc & 0x1FFu, (rc >> 9) & 0x1FFFu, (unsigned long long)(lr & 0xFFFFFFFULL));
        logAbortLine(msg);
        Orig(res);
    }
};

HOOK_DEFINE_TRAMPOLINE(HookDiagVAbortImpl) {
    static void Callback(const char* expr, const char* func, const char* file, int line,
                         const u32* res, const void* exc, const char* fmt, void* va) {
        u32 rc = res ? *res : 0xFFFFFFFFu;
        char msg[64];
        std::snprintf(msg, sizeof(msg), "VABORT rc=0x%08X m=%u d=%u L=%d",
                      rc, rc & 0x1FFu, (rc >> 9) & 0x1FFFu, line);
        logAbortLine(msg);
        if (func && func[0]) {
            std::snprintf(msg, sizeof(msg), "VABORT fn=%.50s", func);
            logAbortLine(msg);
        }
        if (expr && expr[0]) {
            std::snprintf(msg, sizeof(msg), "VABORT ex=%.50s", expr);
            logAbortLine(msg);
        }
        Orig(expr, func, file, line, res, exc, fmt, va);
    }
};

HOOK_DEFINE_TRAMPOLINE(HookSetMemoryHeapSize) {
    static u32 Callback(size_t size) {
        s_LastGameSetHeapReq.store(size, std::memory_order_relaxed);
        s_GameSetHeapCalls.fetch_add(1u, std::memory_order_relaxed);
        size_t added = s_AddedHeap.load(std::memory_order_acquire);
        if (added > 0u) {
            u32 rc = Orig(size + added);
            if (rc == 0u) return 0u;
        }
        return Orig(size);
    }
};

HOOK_DEFINE_TRAMPOLINE(HookNvnBootstrapLoader) {
    static void* Callback(const char* name) {
        void* fn = Orig(name);
        if (fn && name && std::strcmp(name, "nvnDeviceGetProcAddress") == 0) {
            s_OrigNvnDevGetProcAddr = reinterpret_cast<NvnDevGetProcAddrFn>(fn);
            return reinterpret_cast<void*>(&myNvnDevGetProcAddr);
        }
        return fn;
    }
};

HOOK_DEFINE_TRAMPOLINE(HookNvnDeviceGetProcAddress) {
    static void* Callback(const void* device, const char* name) {
        void* fn = Orig(device, name);
        if (fn && name && std::strcmp(name, "nvnTextureBuilderSetFlags") == 0) {
            s_OrigNvnTexBuilderSetFlags = reinterpret_cast<NvnTexBuilderSetFlags>(fn);
            return reinterpret_cast<void*>(&myNvnTexBuilderSetFlags);
        }
        return fn;
    }
};

static void recordInsertedTexture(void* self, u32 index, const void* tex_info, const void* pref, bool is_v1) {
    if (!self || index >= MaxTrackedSlots) return;
    const u8* base = static_cast<const u8*>(self);
    u32 img_id = 0;
    std::memcpy(&img_id, base + (size_t)index * 32u + 24u, sizeof(img_id));

    s_SlotSeq.fetch_add(1u, std::memory_order_acq_rel); /* odd = writing */

    /* If a new NativeWindow is created or slot 0 is re-created, drop stale mappings */
    if (s_WindowSelf != self ||
        (index == 0u && s_Slots[0].seen && s_Slots[0].image_id != img_id)) {
        s_WindowSelf = self;
        for (size_t j = 0; j < MaxTrackedSlots; j++) {
            s_Slots[j].seen   = false;
            s_Slots[j].cpu_va = nullptr;
            s_Slots[j].fd     = -1;
        }
    }

    SwapchainSlotInfo& slot = s_Slots[index];
    slot.index    = index;
    slot.image_id = img_id;

    if (is_v1 && tex_info) {
        /* TextureInfoV1 (verified from Switch 2 Edition sdk 0x53fea8..0x540004):
         * +0=width, +4=height, +24=fd, +28=mem_size, +32=mem_off, +36=pitch_gobs, +40=gob_log2 */
        const u8* ti = static_cast<const u8*>(tex_info);
        u32 w = 0, h = 0, pitch = 0, gob_log2 = 4;
        std::memcpy(&w,        ti + 0,  4);
        std::memcpy(&h,        ti + 4,  4);
        std::memcpy(&pitch,    ti + 36, 4);
        std::memcpy(&gob_log2, ti + 40, 4);
        slot.width             = w;
        slot.height            = h;
        slot.pitch_gobs        = pitch;
        slot.block_height_log2 = (u8)(gob_log2 + 3u);
        slot.pixel_format      = 1u;
    } else if (pref) {
        const auto* layout = static_cast<const GsvImageLayoutView*>(pref);
        slot.width             = (layout->size & 0xFFFFu) + 1u;
        slot.height            = ((layout->size >> 16) & 0xFFFFu) + 1u;
        slot.pixel_format      = layout->pixel_format;
        slot.pitch_gobs        = layout->pitch_gobs;
        slot.block_height_log2 = layout->block_height_log2;
        slot.block_format      = layout->block_format;
        slot.luminance         = layout->luminance;
    }

    if (tex_info) {
        const u8* ti = static_cast<const u8*>(tex_info);
        const size_t fd_off = is_v1 ? 24u : 28u;
        s32 new_fd = -1;
        u32 new_sz = 0, new_off = 0;
        std::memcpy(&new_fd,  ti + fd_off,     4);
        std::memcpy(&new_sz,  ti + fd_off + 4, 4);
        std::memcpy(&new_off, ti + fd_off + 8, 4);
        slot.cpu_va   = nullptr;
        slot.fd       = new_fd;
        slot.mem_size = new_sz;
        slot.mem_off  = new_off;
        for (size_t j = 0; j < MaxTrackedSlots; j++) {
            if (j != index && s_Slots[j].seen &&
                s_Slots[j].fd == slot.fd && s_Slots[j].mem_size == slot.mem_size &&
                s_Slots[j].cpu_va != nullptr) {
                slot.rc_import = 0u;
                slot.nvrm_h    = s_Slots[j].nvrm_h;
                slot.cpu_va    = s_Slots[j].cpu_va;
                slot.gpu_mem   = s_Slots[j].gpu_mem;
                break;
            }
        }
        if (slot.fd >= 0 && slot.mem_size > 0u && slot.cpu_va == nullptr) {
            slot.rc_import = shImportSwapchainFd(slot.fd, slot.mem_size,
                                                 &slot.nvrm_h, &slot.cpu_va, &slot.gpu_mem);
        }
    }
    slot.seen = true;

    s_SlotSeq.fetch_add(1u, std::memory_order_release); /* even = stable */
    s_StopRequested.store(0u, std::memory_order_release);
    s_InsertEvents.fetch_add(1u, std::memory_order_relaxed);
}

HOOK_DEFINE_TRAMPOLINE(HookRemoveTexture) {
    static void Callback(void* self, u32 index, const void* native_sync) {
        s_SlotSeq.fetch_add(1u, std::memory_order_seq_cst);
        if (index < MaxTrackedSlots) {
            s_Slots[index].seen   = false;
            s_Slots[index].cpu_va = nullptr;
            s_Slots[index].fd     = -1;
        }
        s_SlotSeq.fetch_add(1u, std::memory_order_seq_cst);
        waitForDetileIdle();
        s_TeardownEvents.fetch_add(1u, std::memory_order_relaxed);
        Orig(self, index, native_sync);
    }
};

HOOK_DEFINE_TRAMPOLINE(HookWindowFinalize) {
    static void Callback(void* self) {
        s_StopRequested.store(1u, std::memory_order_seq_cst);
        s_SlotSeq.fetch_add(1u, std::memory_order_seq_cst);
        for (size_t j = 0; j < MaxTrackedSlots; j++) {
            s_Slots[j].seen   = false;
            s_Slots[j].cpu_va = nullptr;
            s_Slots[j].fd     = -1;
        }
        s_WindowSelf = nullptr;
        s_SlotSeq.fetch_add(1u, std::memory_order_seq_cst);
        stopEncoderAndWait();
        s_TeardownEvents.fetch_add(1u, std::memory_order_relaxed);
        Orig(self);
    }
};

HOOK_DEFINE_TRAMPOLINE(HookExitApplication) {
    static void Callback() {
        stopEncoderAndWait();
        Orig();
    }
};

HOOK_DEFINE_TRAMPOLINE(HookOsExitProcess) {
    static void Callback() {
        stopEncoderAndWait();
        Orig();
    }
};

HOOK_DEFINE_TRAMPOLINE(HookInsertTextureV2) {
    static u32 Callback(void* self, u32 index, const void* tex_info_v2, const void* pref) {
        u32 rc = Orig(self, index, tex_info_v2, pref);
        if (rc == 0) recordInsertedTexture(self, index, tex_info_v2, pref, false);
        return rc;
    }
};

HOOK_DEFINE_TRAMPOLINE(HookInsertTextureV1) {
    static u32 Callback(void* self, u32 index, const void* tex_info_v1, const void* pref) {
        u32 rc = Orig(self, index, tex_info_v1, pref);
        if (rc == 0) recordInsertedTexture(self, index, tex_info_v1, pref, true);
        return rc;
    }
};

HOOK_DEFINE_TRAMPOLINE(HookUpdateCrop) {
    static void Callback(void* self, const void* plugin_win_v2) {
        Orig(self, plugin_win_v2);
        if (plugin_win_v2) {
            const u8* w = static_cast<const u8*>(plugin_win_v2);
            u32 cw = 0, ch = 0;
            std::memcpy(&cw, w + 16, 4);
            std::memcpy(&ch, w + 20, 4);
            if (cw > 0u && ch > 0u) {
                s_CropW.store(cw, std::memory_order_release);
                s_CropH.store(ch, std::memory_order_release);
            }
        }
    }
};

HOOK_DEFINE_TRAMPOLINE(HookPresent) {
    static void Callback(void* self, u32 index, const void* native_sync) {
        Orig(self, index, native_sync);

        s_PresentSeq.fetch_add(1u, std::memory_order_acq_rel);
        s_LastSlotVal = index;
        if (native_sync) {
            std::memcpy(s_LastSyncVal, native_sync, 16u);
            s_HasLastSync = true;
        } else {
            s_HasLastSync = false;
        }
        s_PresentSeq.fetch_add(1u, std::memory_order_release);

        u32 frame = s_PresentCount.fetch_add(1, std::memory_order_release) + 1u;

        if (frame == SpawnAtFrame) {
            u32 expected = 0u;
            if (s_BgSpawned.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel)) {
                u32 gsv_handle = 0;
                void* user_sess = nnGsvGetUserSession();
                if (user_sess) {
                    std::memcpy(&gsv_handle, static_cast<const u8*>(user_sess) + 4, sizeof(gsv_handle));
                }
                s_GsvHandle.store(gsv_handle, std::memory_order_release);
                (void)shSpawnThread(bgStreamThread, nullptr);
            }
        }
    }
};

extern "C" void exl_main(void* x0, void* x1) {
    (void)x0;
    (void)x1;

    exl::hook::Initialize();

    if (reinterpret_cast<uintptr_t>(&nnDiagAbortRes) != 0u) {
        HookDiagAbortRes::InstallAtFuncPtr(nnDiagAbortRes);
    }
    if (reinterpret_cast<uintptr_t>(&nnDiagVAbortImpl) != 0u) {
        HookDiagVAbortImpl::InstallAtFuncPtr(nnDiagVAbortImpl);
    }
    HookSetMemoryHeapSize::InstallAtFuncPtr(nnOsSetMemoryHeapSizeSym);
    shSetRawSetMemoryHeapSizeFn(+[](size_t sz) -> uint32_t { return HookSetMemoryHeapSize::Orig(sz); });
    if (reinterpret_cast<uintptr_t>(&nvnBootstrapLoaderSym) != 0u) {
        HookNvnBootstrapLoader::InstallAtFuncPtr(nvnBootstrapLoaderSym);
    }
    if (reinterpret_cast<uintptr_t>(&nvnDeviceGetProcAddressSym) != 0u) {
        HookNvnDeviceGetProcAddress::InstallAtFuncPtr(nvnDeviceGetProcAddressSym);
    }
    if (reinterpret_cast<uintptr_t>(&nnWsiInsertTextureImplV2) != 0u) {
        HookInsertTextureV2::InstallAtFuncPtr(nnWsiInsertTextureImplV2);
    }
    if (reinterpret_cast<uintptr_t>(&nnWsiInsertTextureImplV1) != 0u) {
        HookInsertTextureV1::InstallAtFuncPtr(nnWsiInsertTextureImplV1);
    }
    if (reinterpret_cast<uintptr_t>(&nnWsiRemoveTextureImpl) != 0u) {
        HookRemoveTexture::InstallAtFuncPtr(nnWsiRemoveTextureImpl);
    }
    if (reinterpret_cast<uintptr_t>(&nnWsiFinalize) != 0u) {
        HookWindowFinalize::InstallAtFuncPtr(nnWsiFinalize);
    }
    if (reinterpret_cast<uintptr_t>(&nnOeExitApplication) != 0u) {
        HookExitApplication::InstallAtFuncPtr(nnOeExitApplication);
    }
    if (reinterpret_cast<uintptr_t>(&nnOsExitProcessSym) != 0u) {
        HookOsExitProcess::InstallAtFuncPtr(nnOsExitProcessSym);
    }
    HookUpdateCrop::InstallAtFuncPtr(nnWsiUpdateCrop);
    HookPresent::InstallAtFuncPtr(nnWsiPresent);
}

extern "C" NORETURN void exl_exception_entry() {
    EXL_ABORT("OunceDVR stream-hook exception!");
}
