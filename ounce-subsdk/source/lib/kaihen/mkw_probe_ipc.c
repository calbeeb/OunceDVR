#include "mkw_probe_ipc.h"
#include "code_write.h"

#include <kaihen.h>
#include <string.h>

/* MKW sdk memory-block & thread APIs (real Nintendo SDK TLS/heap — ALL WEAK so no game ever fails rtld!). */
extern Result nnOsAllocateMemoryBlock(uintptr_t* out_addr, size_t size)
    __asm__("_ZN2nn2os19AllocateMemoryBlockEPmm") __attribute__((weak, visibility("default")));
extern void nnOsFreeMemoryBlock(uintptr_t addr, size_t size)
    __asm__("_ZN2nn2os15FreeMemoryBlockEmm") __attribute__((weak, visibility("default")));
extern size_t nnOsGetMemoryHeapSize(void)
    __asm__("_ZN2nn2os17GetMemoryHeapSizeEv") __attribute__((weak, visibility("default")));
extern Result nnOsSetMemoryHeapSize(size_t size)
    __asm__("_ZN2nn2os17SetMemoryHeapSizeEm") __attribute__((weak, visibility("default")));
extern Result nnOsCreateThread(void* thread_type, void (*fn)(void*), void* arg,
                               void* stack_base, size_t stack_size, int priority)
    __asm__("_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi") __attribute__((weak, visibility("default")));
extern void nnOsStartThread(void* thread_type)
    __asm__("_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE") __attribute__((weak, visibility("default")));

/* MKW sdk GSV/NvRm zero-copy memory helpers (ALL WEAK) */
extern Result nnGsExtCreateFromFd(u32* out_nvrm, s32 fd)
    __asm__("_ZN2nn2gs8external12CreateFromFdEPNS1_13NvRmMemHandleEi") __attribute__((weak, visibility("default")));
extern Result nnGsExtMapNvRmMem(void** out_va, u32 nvrm, size_t offset, size_t size)
    __asm__("_ZN2nn2gs8external10MapNvRmMemEPPvNS1_13NvRmMemHandleEmm") __attribute__((weak, visibility("default")));
extern u32 nnGsExtGetGpuMemHandle(u32 nvrm)
    __asm__("_ZN2nn2gs8external25GetNvRmMemGpuMemoryHandleENS1_13NvRmMemHandleE") __attribute__((weak, visibility("default")));
extern Result nnGsSdkCreateNativeMemGpu(u32* out_nmem, void* cpu_va, size_t size,
                                        u32 gpu_mem, size_t offset)
    __asm__("_ZN2nn2gs3sdk35CreateNativeMemoryWithGpukMemHandleEPNS0_18NativeMemoryHandleEPvmNS_4gpuk15GpuMemoryHandleENS5_10MemorySizeE") __attribute__((weak, visibility("default")));
extern Result nnGsSdkCreateNativeMemCpu(u32* out_nmem, void* cpu_va, size_t size,
                                        s32 perm, s32 cacheability)
    __asm__("_ZN2nn2gs3sdk18CreateNativeMemoryEPNS0_18NativeMemoryHandleEPvmNS_2os16MemoryPermissionENS0_3cpu18MemoryCacheabilityE") __attribute__((weak, visibility("default")));
extern void nnGsSdkDestroyNativeMem(u32 nmem)
    __asm__("_ZN2nn2gs3sdk19DestroyNativeMemoryENS0_18NativeMemoryHandleE") __attribute__((weak, visibility("default")));

/* NS2 SDK refcounted video codec service (avoids 0x000200F3 conflict when games call nn::codec::video::Initialize) */
extern void nnCodecVideoInitialize(void)
    __asm__("_ZN2nn5codec5video10InitializeEv") __attribute__((weak, visibility("default")));
extern void nnCodecVideoFinalize(void)
    __asm__("_ZN2nn5codec5video8FinalizeEv") __attribute__((weak, visibility("default")));
extern Result nnCodecCreateEncV1(u32* out_handle)
    __asm__("_ZN2nn5codec5video6detail25CreateVideoEncoderServiceEPNS_4tipc12UniqueHandleE") __attribute__((weak, visibility("default")));
extern Result nnCodecCreateEncV2(u32* out_handle)
    __asm__("_ZN2nn5codec5video6detail3ipc25CreateVideoEncoderServiceEPNS_4tipc12UniqueHandleE") __attribute__((weak, visibility("default")));

static inline u64* get_tls_u64(void) { return (u64*)armGetTls(); }
static inline u32* get_tls_u32(void) { return (u32*)armGetTls(); }
static inline u8*  get_tls_u8(void)  { return (u8*)armGetTls();  }

uint64_t mkwGetTick(void) {
    u64 t = 0;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t));
    return t;
}

void mkwSleepMs(uint32_t ms) {
    svcSleepThread((s64)ms * 1000000LL);
}

static u8 s_BgThreadObj[0x400] __attribute__((aligned(0x40)));
static u8 s_BgStack[0x10000]   __attribute__((aligned(0x1000)));

uint32_t mkwSpawnThread(void (*entry)(void*), void* arg) {
    if (!nnOsCreateThread || !nnOsStartThread)
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    memset(s_BgThreadObj, 0, sizeof(s_BgThreadObj));
    /* nn::os::DefaultThreadPriority = 16 */
    Result rc = nnOsCreateThread(s_BgThreadObj, entry, arg, s_BgStack, sizeof(s_BgStack), 16);
    if (R_FAILED(rc)) return rc;
    nnOsStartThread(s_BgThreadObj);
    return 0;
}

uint32_t mkwGetEncodePoolSize(uint32_t gsv_root_handle, uint32_t format,
                              uint32_t width, uint32_t height, uint32_t count,
                              uint64_t* out_size) {
    *out_size = 0;
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    u8*  tls8  = get_tls_u8();
    memset(tls8, 0, 96);

    tls64[0] = (u64)0x453 | (0x11ULL << 32); /* 17 u32 words: 64B pref + u32 count */
    u32 fmt_val = format;
    u16 wm1 = (u16)(width - 1u);
    u16 hm1 = (u16)(height - 1u);
    memcpy(tls8 + 12, &fmt_val, 4); /* pref+4 = format */
    memcpy(tls8 + 16, &wm1,     2); /* pref+8 = width - 1 */
    memcpy(tls8 + 18, &hm1,     2); /* pref+10 = height - 1 */
    memcpy(tls8 + 72, &count,   4);

    Result rc = svcSendSyncRequest((Handle)gsv_root_handle);
    if (R_FAILED(rc)) return rc;
    Result out_rc = (Result)tls32[2];
    if (R_SUCCEEDED(out_rc)) {
        u64 sz = 0;
        memcpy(&sz, tls8 + 12, 8);
        *out_size = sz;
    }
    return out_rc;
}

uint32_t mkwCreateEncodeImagePool(uint32_t gsv_root_handle, uint32_t format,
                                  uint32_t width, uint32_t height, uint32_t count,
                                  uint32_t native_mem_handle, uint32_t* out_img_id) {
    *out_img_id = 0;
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    u8*  tls8  = get_tls_u8();
    memset(tls8, 0, 96);

    tls64[0] = (u64)0x403 | (0x12ULL << 32); /* 18 u32 words: 64B pref + count + native_mem */
    u32 fmt_val = format;
    u16 wm1 = (u16)(width - 1u);
    u16 hm1 = (u16)(height - 1u);
    memcpy(tls8 + 12, &fmt_val,           4); /* pref+4 = format */
    memcpy(tls8 + 16, &wm1,               2); /* pref+8 = width - 1 */
    memcpy(tls8 + 18, &hm1,               2); /* pref+10 = height - 1 */
    memcpy(tls8 + 72, &count,             4);
    memcpy(tls8 + 76, &native_mem_handle, 4);

    Result rc = svcSendSyncRequest((Handle)gsv_root_handle);
    if (R_FAILED(rc)) return rc;
    Result out_rc = (Result)tls32[2];
    if (R_SUCCEEDED(out_rc))
        *out_img_id = tls32[3];
    return out_rc;
}

uint32_t mkwDestroyEncodeImagePool(uint32_t gsv_root_handle, uint32_t enc_img_id) {
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    tls64[0] = (u64)0x404 | (1ULL << 32);
    tls32[2] = enc_img_id;
    Result rc = svcSendSyncRequest((Handle)gsv_root_handle);
    if (R_FAILED(rc)) return rc;
    return (Result)tls32[2];
}

uint32_t mkwRegisterAliasImagePool(uint32_t gsv_root_handle, uint32_t wsi_img_id, uint32_t count) {
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    tls64[0] = (u64)0x40d | (2ULL << 32);
    tls32[2] = wsi_img_id;
    tls32[3] = count;
    Result rc = svcSendSyncRequest((Handle)gsv_root_handle);
    if (R_FAILED(rc)) return rc;
    return (Result)tls32[2];
}

uint32_t mkwUnregisterAliasImagePool(uint32_t gsv_root_handle, uint32_t wsi_img_id) {
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    tls64[0] = (u64)0x40e | (1ULL << 32);
    tls32[2] = wsi_img_id;
    Result rc = svcSendSyncRequest((Handle)gsv_root_handle);
    if (R_FAILED(rc)) return rc;
    return (Result)tls32[2];
}

uint32_t mkwImportSwapchainFd(int fd, uint32_t mem_size,
                              uint32_t* out_nvrm_h, void** out_cpu_va, uint32_t* out_gpu_mem) {
    *out_nvrm_h  = 0;
    *out_cpu_va  = NULL;
    *out_gpu_mem = 0;
    if (!nnGsExtCreateFromFd || !nnGsExtMapNvRmMem)
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    u32 nvrm = 0;
    Result rc = nnGsExtCreateFromFd(&nvrm, (s32)fd);
    if (R_FAILED(rc)) return rc;
    void* va = NULL;
    rc = nnGsExtMapNvRmMem(&va, nvrm, 0, (size_t)mem_size);
    if (R_FAILED(rc)) return rc;
    *out_nvrm_h  = nvrm;
    *out_cpu_va  = va;
    *out_gpu_mem = nnGsExtGetGpuMemHandle ? nnGsExtGetGpuMemHandle(nvrm) : 0u;
    return 0;
}

uint32_t mkwCreateNativeMemGpu(uint32_t* out_native_mem, void* cpu_va, size_t size,
                               uint32_t gpu_mem, size_t offset) {
    *out_native_mem = 0;
    if (!nnGsSdkCreateNativeMemGpu)
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    return nnGsSdkCreateNativeMemGpu(out_native_mem, cpu_va, size, gpu_mem, offset);
}

uint32_t mkwCreateNativeMemCpu(uint32_t* out_native_mem, void* cpu_va, size_t size) {
    *out_native_mem = 0;
    if (!nnGsSdkCreateNativeMemCpu)
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    /* Perm_Rw = 3, Cacheable = 0 (exact args from InitializeEncoderImagePool 0x32bab4) */
    return nnGsSdkCreateNativeMemCpu(out_native_mem, cpu_va, size, 3, 0);
}

void mkwDestroyNativeMem(uint32_t native_mem) {
    if (native_mem != 0 && nnGsSdkDestroyNativeMem)
        nnGsSdkDestroyNativeMem(native_mem);
}

uint32_t mkwAllocBlock(uintptr_t* out_addr, size_t size) {
    *out_addr = 0;
    if (!nnOsAllocateMemoryBlock)
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    return nnOsAllocateMemoryBlock(out_addr, size);
}

void mkwFreeBlock(uintptr_t addr, size_t size) {
    if (addr != 0 && nnOsFreeMemoryBlock)
        nnOsFreeMemoryBlock(addr, size);
}

uint32_t mkwQueryMemInfo(uintptr_t addr, uint32_t* out_state, uint32_t* out_perm, uint64_t* out_avail_from_addr) {
    MemoryInfo mi = {0};
    u32 pi = 0;
    Result rc = svcQueryMemory(&mi, &pi, (u64)addr);
    if (out_state) *out_state = mi.type;
    if (out_perm)  *out_perm  = mi.perm;
    if (out_avail_from_addr) {
        u64 end = mi.addr + mi.size;
        *out_avail_from_addr = (R_SUCCEEDED(rc) && (u64)addr >= mi.addr && end > (u64)addr)
                             ? (end - (u64)addr) : 0ULL;
    }
    return rc;
}

static uint32_t (*s_RawSetMemoryHeapSize)(size_t) = NULL;

void mkwSetRawSetMemoryHeapSizeFn(uint32_t (*fn)(size_t)) {
    s_RawSetMemoryHeapSize = fn;
}

uint32_t mkwEnsureHeapHeadroom(size_t extra_bytes, uint64_t* out_total, uint64_t* out_used,
                               uint64_t* out_heap_before, uint64_t* out_heap_after) {
    if (!nnOsGetMemoryHeapSize || (!s_RawSetMemoryHeapSize && !nnOsSetMemoryHeapSize))
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used,  InfoType_UsedMemorySize,  CUR_PROCESS_HANDLE, 0);
    size_t cur_heap = nnOsGetMemoryHeapSize();

    if (out_total)       *out_total       = total;
    if (out_used)        *out_used        = used;
    if (out_heap_before) *out_heap_before = cur_heap;
    if (out_heap_after)  *out_heap_after  = cur_heap;

    /* Leave at least 64 MiB kernel safety margin for the game's own allocations */
    u64 avail = (total > used + 0x4000000ULL) ? (total - used - 0x4000000ULL) : 0ULL;
    size_t grow = (extra_bytes <= (size_t)avail) ? extra_bytes : (size_t)avail;
    grow &= ~(size_t)0x1FFFFFu; /* 2 MiB align required by nn::os::SetMemoryHeapSize */
    if (grow == 0)
        return 0x00001003u; /* OutOfMemory */

    Result rc = s_RawSetMemoryHeapSize
              ? (Result)s_RawSetMemoryHeapSize(cur_heap + grow)
              : nnOsSetMemoryHeapSize(cur_heap + grow);
    if (out_heap_after)
        *out_heap_after = nnOsGetMemoryHeapSize();
    return rc;
}

/* ---------------- Raw TIPC helpers ---------------- */

static Result tipc_call_0(Handle h, u32 raw_type) {
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    tls64[0] = (u64)raw_type;
    Result rc = svcSendSyncRequest(h);
    if (R_FAILED(rc)) return rc;
    return (Result)tls32[2];
}

static Result tipc_call_0_move(Handle h, u32 raw_type, Handle* out_handle) {
    *out_handle = INVALID_HANDLE;
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    tls64[0] = (u64)raw_type;
    Result rc = svcSendSyncRequest(h);
    if (R_FAILED(rc)) return rc;
    u32 has_special = (tls32[1] >> 31) & 1u;
    if (has_special) {
        Handle moved = (Handle)tls32[3];
        Result out_rc = (Result)tls32[4];
        if (R_SUCCEEDED(out_rc) && moved != INVALID_HANDLE) {
            *out_handle = moved;
        } else if (moved != INVALID_HANDLE) {
            svcCloseHandle(moved);
        }
        return out_rc;
    }
    return (Result)tls32[2];
}

/* TIPC 0x74: Initialize(copy_handle tmem, u64 work_size, u32 pad=0) */
static Result tipc_enc_init_74(Handle enc, Handle tmem, u64 work_size) {
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    tls64[0] = (u64)0x74 | (3ULL << 32) | (1ULL << 63);
    tls32[2] = 0x2u; /* 1 copy handle */
    tls32[3] = (u32)tmem;
    tls64[2] = work_size;
    tls32[6] = 0;
    Result rc = svcSendSyncRequest(enc);
    if (R_FAILED(rc)) return rc;
    return (Result)tls32[2];
}

/* TIPC 0x75: Configure("video/avc" InBuf + 64-byte config struct) */
static Result tipc_enc_configure_75(Handle enc, u32 width, u32 height, u32 fps,
                                    u32 bitrate_bps, u32 gop) {
    static const char kMime[16] __attribute__((aligned(16))) = "video/avc";
    uintptr_t mime_addr = (uintptr_t)kMime;
    u32 mime_len = 10u; /* strlen("video/avc") + 1, exact value from mkw_sdk 0x32dae0 */

    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    u8*  tls8  = get_tls_u8();
    memset(tls8, 0, 96);

    /* Header: type=0x75, 1 send buffer (0x10 << 16), 16 in words (0x10 << 32) */
    tls64[0] = (u64)0x75 | (0x10ULL << 16) | (0x10ULL << 32);

    /* Send buffer descriptor at tls+8..19 (matches mkw_sdk 0x32dae8..0x32db00) */
    tls32[2] = mime_len;
    tls32[3] = (u32)(mime_addr & 0xFFFFFFFFu);
    tls32[4] = (u32)(((mime_addr >> 4) & 0xF0000000ULL) | ((mime_addr >> 34) & 0x3FFFFFFCULL));

    /* Match OunceDVR verified params: 1080p60 High L5.0, Fast HW preset (3->OMX Fast),
     * low_buf=1, VBV=bitrate/6; <=720p Baseline L3.1, Medium preset, low_buf=0, VBV=0. */
    bool is_hd_plus = (width > 1280u);
    u32 w_val       = width;
    u32 h_val       = height;
    u32 br_val      = bitrate_bps;
    u32 br_mode     = 0u;           /* CBR */
    u32 max_br      = 0u;           /* VBR only */
    u32 avc_profile = is_hd_plus ? 4u : 1u;
    u32 avc_level   = is_hd_plus ? 0x2000u : 0x200u;
    u32 hw_profile  = is_hd_plus ? 4u : 2u; /* UltraFast (Nintendo lrp 1080p60; 1 ref frame, 120Hz capable) */
    u32 param_32    = 0u;           /* default 60fps */
    u32 param_36    = 0u;
    u32 bframes     = 0u;
    u32 gop_val     = gop;
    u32 ref_frames  = 0u;
    u8  low_buf     = is_hd_plus ? 1u : 0u;
    /* 0081:0xbcdd0 param_2[0xe] (+0x38) = VirtualBufferSize in bits; cap <= 8 Mbits (1 MB)
     * so 50-100 Mbps IDRs stay strictly below OutStageCap (0x17C000 / req_out_size 0x17BB00). */
    u32 vbv         = 0u;
    if (is_hd_plus) {
        vbv = bitrate_bps / 6u;
        if (vbv < 333333u)  vbv = 333333u;
        if (vbv > 8000000u) vbv = 8000000u;
    }
    (void)fps;

    memcpy(tls8 + 20, &w_val,       4);
    memcpy(tls8 + 24, &h_val,       4);
    memcpy(tls8 + 28, &br_val,      4);
    memcpy(tls8 + 32, &br_mode,     4);
    memcpy(tls8 + 36, &max_br,      4);
    memcpy(tls8 + 40, &avc_profile, 4);
    memcpy(tls8 + 44, &avc_level,   4);
    memcpy(tls8 + 48, &hw_profile,  4);
    memcpy(tls8 + 52, &param_32,    4);
    memcpy(tls8 + 56, &param_36,    4);
    memcpy(tls8 + 60, &bframes,     4);
    memcpy(tls8 + 64, &gop_val,     4);
    memcpy(tls8 + 68, &ref_frames,  4);
    tls8[72] = 0u;
    tls8[73] = 0u;
    tls8[74] = low_buf;
    tls8[75] = 0u;
    memcpy(tls8 + 76, &vbv,         4);
    /* tls8[80..83] = 0 */

    Result rc = svcSendSyncRequest(enc);
    if (R_FAILED(rc)) return rc;
    return (Result)tls32[2];
}

/* TIPC 0x14: GetOutputReadyEvent() -> copy/move handle at tls+12, rc at tls+16 when has_special=1 */
static Result tipc_enc_event_14(Handle enc, Handle* out_evt) {
    *out_evt = INVALID_HANDLE;
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    memset(tls32, 0, 32);
    tls64[0] = (u64)0x14;
    Result rc = svcSendSyncRequest(enc);
    if (R_FAILED(rc)) return rc;
    u32 has_special = (tls32[1] >> 31) & 1u;
    if (has_special) {
        Handle h = (Handle)tls32[3];
        Result out_rc = (Result)tls32[4];
        if (R_SUCCEEDED(out_rc) && h != INVALID_HANDLE) {
            *out_evt = h;
        } else if (h != INVALID_HANDLE) {
            svcCloseHandle(h);
        }
        return out_rc;
    }
    return (Result)tls32[2];
}

/* TIPC 0x76: GetOutputBufferSize() -> rc at tls+8, size at tls+12 */
static Result tipc_enc_outsize_76(Handle enc, u32* out_size) {
    *out_size = 0;
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    memset(tls32, 0, 32);
    tls64[0] = (u64)0x76;
    Result rc = svcSendSyncRequest(enc);
    if (R_FAILED(rc)) return rc;
    Result out_rc = (Result)tls32[2];
    if (R_SUCCEEDED(out_rc))
        *out_size = tls32[3];
    return out_rc;
}

#define MKW_ENC_RESULT_EAGAIN        0x001CF06Fu /* VIDENC_RESULT_NO_OUTPUT = MAKERESULT(111, 3704) */
#define MKW_ENC_RESULT_OUT_TOO_SMALL 0x000FA86Fu /* VIDENC_RESULT_OUTPUT_TOO_SMALL = MAKERESULT(111, 2004) */

/* TIPC 0x7c: SubmitInputBuffer(image_id, img_idx, sync[16], pts_ns, is_eos, crop[4])
 * Firmware 0081:0x27960 -> 0xb5310 -> 0xb8600 returns 16-byte GsvNativeSync reuse fence at tls+0x0c..0x1b. */
static Result tipc_enc_submit_7c(Handle enc, u32 image_id, u32 img_idx, const void* sync16,
                                 u64 pts_ns, bool is_eos,
                                 u16 crop_x, u16 crop_y, u16 crop_w, u16 crop_h,
                                 void* out_reuse_sync16) {
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    u8*  tls8  = get_tls_u8();
    memset(tls8, 0, 80);

    tls64[0] = (u64)0x7c | (0x10ULL << 32); /* 16 u32 words */
    memcpy(tls8 + 8,  &image_id, 4);
    memcpy(tls8 + 12, &img_idx,  4);
    if (sync16)
        memcpy(tls8 + 16, sync16, 16);
    memcpy(tls8 + 32, &pts_ns, 8);
    tls8[40] = is_eos ? 1u : 0u;
    tls8[41] = 0u;
    memcpy(tls8 + 42, &crop_x, 2);
    memcpy(tls8 + 44, &crop_y, 2);
    memcpy(tls8 + 46, &crop_w, 2);
    memcpy(tls8 + 48, &crop_h, 2);

    Result rc = svcSendSyncRequest(enc);
    if (R_FAILED(rc)) return rc;
    Result out_rc = (Result)tls32[2];
    if (R_SUCCEEDED(out_rc) && out_reuse_sync16) {
        memcpy(out_reuse_sync16, tls8 + 12, 16);
    }
    return out_rc;
}

/* TIPC 0x7e: GetOutputBuffer(out_buf, out_buf_size) -> bytes_written, remaining, flags
 * Firmware 0081:0x27960 -> 0xb54a0 -> 0xbf080: tls+0x0c=size, tls+0x14=remaining, tls+0x1c=flags. */
static Result tipc_enc_get_output_7e(Handle enc, void* out_buf, size_t out_buf_size,
                                     u64* out_bytes, u64* out_remaining, u64* out_flags) {
    *out_bytes     = 0;
    *out_remaining = 0;
    *out_flags     = 0;

    uintptr_t addr = (uintptr_t)out_buf;
    u64 sz = (u64)out_buf_size;

    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    u8*  tls8  = get_tls_u8();
    memset(tls8, 0, 48);

    /* Header: type=0x7e, 1 recv buffer (0x100 << 16), 0 in words */
    tls64[0] = (u64)0x7e | (0x100ULL << 16);
    tls32[2] = (u32)(sz & 0xFFFFFFFFu);
    tls32[3] = (u32)(addr & 0xFFFFFFFFu);
    tls32[4] = (u32)(((sz >> 8) & 0x0F000000ULL) |
                     ((addr >> 4) & 0xF0000000ULL) |
                     ((addr >> 34) & 0x3FFFFFFCULL));

    Result rc = svcSendSyncRequest(enc);
    if (R_FAILED(rc)) return rc;

    Result out_rc = (Result)tls32[2];
    if (R_SUCCEEDED(out_rc)) {
        memcpy(out_bytes,     tls8 + 12, 8);
        memcpy(out_remaining, tls8 + 20, 8);
        /* actual packet flags (bit2=IDR, bit3=EOS, bit4=CSD) are at tls8+28 */
        memcpy(out_flags,     tls8 + 28, 8);
    }
    return out_rc;
}

/* ---------------- Raw CMIF SD card writer via kaiHEN FS root ---------------- */

uint32_t mkwWriteSdLog(const char* path, const void* data, size_t size) {
    if (!path || path[0] != '/' || !data)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    Service* ro = (Service*)exlGetRoService();
    if (!ro)
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    Service hen = {0};
    Result rc = kaihenOpenHomebrewSession(ro, &hen);
    if (R_FAILED(rc)) return rc;

    Handle fs_root_h = INVALID_HANDLE;
    rc = henGetFilesystemRoot(&hen, &fs_root_h);
    serviceClose(&hen);
    if (R_FAILED(rc)) return rc;

    Service fs_proxy = {0};
    serviceCreate(&fs_proxy, fs_root_h);

    Service sd_fs = {0};
    rc = serviceDispatch(&fs_proxy, 18,
        .out_num_objects = 1,
        .out_objects = &sd_fs,
    );
    serviceClose(&fs_proxy);
    if (R_FAILED(rc)) return rc;

    char fs_path[0x301];
    memset(fs_path, 0, sizeof(fs_path));
    size_t plen = strlen(path);
    if (plen >= sizeof(fs_path)) plen = sizeof(fs_path) - 1;
    memcpy(fs_path, path, plen);

    /* Ensure parent directories (e.g. /OunceDVR and /OunceDVR/logs) exist on fresh SD cards */
    char dir_path[0x301];
    memset(dir_path, 0, sizeof(dir_path));
    for (size_t i = 1; i < plen; i++) {
        if (fs_path[i] == '/' && fs_path[i - 1] != '/') {
            memcpy(dir_path, fs_path, i);
            dir_path[i] = '\0';
            (void)serviceDispatch(&sd_fs, 2 /* CreateDirectory */,
                .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
                .buffers = {{dir_path, sizeof(dir_path)}},
            );
        }
    }

    (void)serviceDispatch(&sd_fs, 1,
        .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
        .buffers = {{fs_path, sizeof(fs_path)}},
    );

    const struct {
        u32 flags;
        u32 pad;
        s64 file_size;
    } create_in = {0, 0, (s64)size};
    rc = serviceDispatchIn(&sd_fs, 0, create_in,
        .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
        .buffers = {{fs_path, sizeof(fs_path)}},
    );
    if (R_FAILED(rc)) {
        serviceClose(&sd_fs);
        return rc;
    }

    Service file = {0};
    const u32 open_mode = 2; /* FsOpenMode_Write */
    rc = serviceDispatchIn(&sd_fs, 8, open_mode,
        .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
        .buffers = {{fs_path, sizeof(fs_path)}},
        .out_num_objects = 1,
        .out_objects = &file,
    );
    if (R_FAILED(rc)) {
        serviceClose(&sd_fs);
        return rc;
    }

    /* Write in <= 512 KiB chunks so large H.264 files write cleanly */
    const u8* ptr = (const u8*)data;
    size_t off = 0;
    while (R_SUCCEEDED(rc) && off < size) {
        size_t chunk = size - off;
        if (chunk > 0x80000u) chunk = 0x80000u;
        const struct {
            u32 option;
            u32 pad;
            s64 offset;
            u64 write_size;
        } write_in = {0, 0, (s64)off, (u64)chunk};
        rc = serviceDispatchIn(&file, 1, write_in,
            .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In |
                             SfBufferAttr_HipcMapTransferAllowsNonSecure},
            .buffers = {{ptr + off, chunk}},
        );
        off += chunk;
    }

    if (R_SUCCEEDED(rc))
        rc = serviceDispatch(&file, 2); /* Flush */

    serviceClose(&file);
    serviceClose(&sd_fs);
    return rc;
}

/* ---------------- End-to-End H.264 Zero-Copy Encode Test ---------------- */

bool mkwH264Start(MkwH264Test* ctx, uint32_t gsv_root_handle,
                  uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_bps,
                  MkwCheckpointFn cb) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->gsv_root_handle     = gsv_root_handle;
    ctx->rc_alloc_work       = 0xFFFFFFFFu;
    ctx->rc_alloc_out        = 0xFFFFFFFFu;
    ctx->rc_tmem_create      = 0xFFFFFFFFu;
    ctx->rc_open_creator_3fa = 0xFFFFFFFFu;
    ctx->rc_create_svc_11    = 0xFFFFFFFFu;
    ctx->rc_init_74          = 0xFFFFFFFFu;
    ctx->rc_configure_75     = 0xFFFFFFFFu;
    ctx->rc_event_14         = 0xFFFFFFFFu;
    ctx->rc_outsize_76       = 0xFFFFFFFFu;
    ctx->rc_start_15         = 0xFFFFFFFFu;
    ctx->first_submit_rc     = 0xFFFFFFFFu;
    ctx->last_submit_rc      = 0xFFFFFFFFu;
    ctx->first_getout_rc     = 0xFFFFFFFFu;
    ctx->last_getout_rc      = 0xFFFFFFFFu;
    ctx->rc_stop_de          = 0xFFFFFFFFu;
    ctx->rc_finalize_80      = 0xFFFFFFFFu;
    ctx->rc_release_3fb      = 0xFFFFFFFFu;
    ctx->rc_write_h264       = 0xFFFFFFFFu;

    if (gsv_root_handle == 0 || !nnOsAllocateMemoryBlock || !nnOsFreeMemoryBlock)
        return false;

    /* 1. Work memory matching OunceDVR (40/32/24 MiB) + 2 MiB single streaming staging buffer */
    static const size_t kWorkSizes[] = { 0x2800000u, 0x2000000u, 0x1800000u };
    for (size_t i = 0; i < 3; i++) {
        ctx->work_size = kWorkSizes[i];
        ctx->rc_alloc_work = nnOsAllocateMemoryBlock(&ctx->work_addr, ctx->work_size);
        if (R_SUCCEEDED(ctx->rc_alloc_work) && ctx->work_addr != 0)
            break;
    }
    if (R_FAILED(ctx->rc_alloc_work) || ctx->work_addr == 0)
        return false;

    ctx->out_capacity = 0x200000u; /* 2 MiB aligned 0x7e staging buffer (> 1080p req_out_size 0x17BB00) */
    ctx->rc_alloc_out = nnOsAllocateMemoryBlock(&ctx->out_addr, ctx->out_capacity);
    if (R_FAILED(ctx->rc_alloc_out) || ctx->out_addr == 0) {
        nnOsFreeMemoryBlock(ctx->work_addr, ctx->work_size);
        ctx->work_addr    = 0;
        ctx->work_size    = 0;
        ctx->out_capacity = 0;
        return false;
    }

    /* 2. Wrap work memory as TransferMemory (Perm_None = 0, exact match to mkw_sdk 0x331be8) */
    Handle tmem = INVALID_HANDLE;
    ctx->rc_tmem_create = svcCreateTransferMemory(&tmem, (void*)ctx->work_addr, ctx->work_size, Perm_None);
    ctx->tmem_handle = (uint32_t)tmem;
    if (R_FAILED(ctx->rc_tmem_create) || tmem == INVALID_HANDLE) {
        mkwH264Finish(ctx, NULL, NULL);
        return false;
    }

    /* 3. Open VideoEncoderService: prefer refcounted nn::codec::video (avoids 0x200F3 in games that already opened 0x3fa) */
    Handle enc = INVALID_HANDLE;
    if ((uintptr_t)&nnCodecVideoInitialize != 0 && (uintptr_t)&nnCodecVideoFinalize != 0 &&
        ((uintptr_t)&nnCodecCreateEncV1 != 0 || (uintptr_t)&nnCodecCreateEncV2 != 0)) {
        if (cb) cb("PRE_CODEC_INIT");
        nnCodecVideoInitialize();
        ctx->video_init_mode = ((uintptr_t)&nnCodecCreateEncV1 != 0) ? 1u : 2u;
        ctx->rc_open_creator_3fa = 0;
        u32 enc_u32 = 0;
        ctx->rc_create_svc_11 = (ctx->video_init_mode == 1u)
                              ? nnCodecCreateEncV1(&enc_u32)
                              : nnCodecCreateEncV2(&enc_u32);
        enc = (Handle)enc_u32;
        ctx->enc_svc_handle = enc_u32;
        if (R_FAILED(ctx->rc_create_svc_11) || enc == INVALID_HANDLE) {
            mkwH264Finish(ctx, NULL, NULL);
            return false;
        }
    } else {
        Handle creator = INVALID_HANDLE;
        ctx->rc_open_creator_3fa = tipc_call_0_move((Handle)gsv_root_handle, 0x3fa, &creator);
        ctx->creator_handle = (uint32_t)creator;
        if (R_FAILED(ctx->rc_open_creator_3fa) || creator == INVALID_HANDLE) {
            mkwH264Finish(ctx, NULL, NULL);
            return false;
        }

        ctx->rc_create_svc_11 = tipc_call_0_move(creator, 0x11, &enc);
        ctx->enc_svc_handle = (uint32_t)enc;
        if (R_FAILED(ctx->rc_create_svc_11) || enc == INVALID_HANDLE) {
            mkwH264Finish(ctx, NULL, NULL);
            return false;
        }
    }

    /* 4. 0x74 Initialize(tmem, work_size) */
    ctx->rc_init_74 = tipc_enc_init_74(enc, tmem, ctx->work_size);
    if (R_FAILED(ctx->rc_init_74)) {
        mkwH264Finish(ctx, NULL, NULL);
        return false;
    }
    ctx->initialized = true;

    if (cb) cb("PRE_CONFIGURE_75");

    /* 5. 0x75 Configure("video/avc", 1920x1080 @ 60fps, 14 Mbps, GOP=60) */
    ctx->rc_configure_75 = tipc_enc_configure_75(enc, width, height, fps, bitrate_bps, 60u);
    if (R_FAILED(ctx->rc_configure_75)) {
        mkwH264Finish(ctx, NULL, NULL);
        return false;
    }

    /* 6. 0x14 GetOutputReadyEvent & 0x76 GetOutputBufferSize (exact mkw_sdk sequence) */
    Handle evt = INVALID_HANDLE;
    ctx->rc_event_14 = tipc_enc_event_14(enc, &evt);
    ctx->event_handle = (uint32_t)evt;

    u32 req_sz = 0;
    ctx->rc_outsize_76 = tipc_enc_outsize_76(enc, &req_sz);
    ctx->req_out_size = req_sz;

    /* 7. 0x15 Start */
    ctx->rc_start_15 = tipc_call_0(enc, 0x15);
    if (R_FAILED(ctx->rc_start_15)) {
        mkwH264Finish(ctx, NULL, NULL);
        return false;
    }

    ctx->active = true;
    return true;
}

bool mkwH264StartTmem(MkwH264Test* ctx, uint32_t gsv_root_handle,
                      uint32_t tmem_work_handle, size_t work_size,
                      void* out_buf, size_t out_capacity,
                      uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_bps,
                      MkwCheckpointFn cb) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->gsv_root_handle     = gsv_root_handle;
    ctx->rc_open_creator_3fa = 0xFFFFFFFFu;
    ctx->rc_create_svc_11    = 0xFFFFFFFFu;
    ctx->rc_init_74          = 0xFFFFFFFFu;
    ctx->rc_configure_75     = 0xFFFFFFFFu;
    ctx->rc_event_14         = 0xFFFFFFFFu;
    ctx->rc_outsize_76       = 0xFFFFFFFFu;
    ctx->rc_start_15         = 0xFFFFFFFFu;
    ctx->first_submit_rc     = 0xFFFFFFFFu;
    ctx->last_submit_rc      = 0xFFFFFFFFu;
    ctx->first_getout_rc     = 0xFFFFFFFFu;
    ctx->last_getout_rc      = 0xFFFFFFFFu;
    ctx->rc_stop_de          = 0xFFFFFFFFu;
    ctx->rc_finalize_80      = 0xFFFFFFFFu;
    ctx->rc_release_3fb      = 0xFFFFFFFFu;
    ctx->rc_write_h264       = 0xFFFFFFFFu;

    if (gsv_root_handle == 0 || tmem_work_handle == 0 || work_size == 0 ||
        !out_buf || out_capacity < 0x17C000u)
        return false;

    ctx->external_buffers = true;
    ctx->work_size        = work_size;
    ctx->out_addr         = (uintptr_t)out_buf;
    ctx->out_capacity     = out_capacity;

    /* Open VideoEncoderService: prefer refcounted nn::codec::video (avoids 0x200F3 if game already opened 0x3fa) */
    Handle enc = INVALID_HANDLE;
    if ((uintptr_t)&nnCodecVideoInitialize != 0 && (uintptr_t)&nnCodecVideoFinalize != 0 &&
        ((uintptr_t)&nnCodecCreateEncV1 != 0 || (uintptr_t)&nnCodecCreateEncV2 != 0)) {
        if (cb) cb("PRE_CODEC_INIT");
        nnCodecVideoInitialize();
        ctx->video_init_mode = ((uintptr_t)&nnCodecCreateEncV1 != 0) ? 1u : 2u;
        ctx->rc_open_creator_3fa = 0;
        u32 enc_u32 = 0;
        ctx->rc_create_svc_11 = (ctx->video_init_mode == 1u)
                              ? nnCodecCreateEncV1(&enc_u32)
                              : nnCodecCreateEncV2(&enc_u32);
        enc = (Handle)enc_u32;
        ctx->enc_svc_handle = enc_u32;
        if (R_FAILED(ctx->rc_create_svc_11) || enc == INVALID_HANDLE) {
            mkwH264Finish(ctx, NULL, NULL);
            return false;
        }
    } else {
        Handle creator = INVALID_HANDLE;
        ctx->rc_open_creator_3fa = tipc_call_0_move((Handle)gsv_root_handle, 0x3fa, &creator);
        ctx->creator_handle = (uint32_t)creator;
        if (R_FAILED(ctx->rc_open_creator_3fa) || creator == INVALID_HANDLE) {
            mkwH264Finish(ctx, NULL, NULL);
            return false;
        }
        ctx->rc_create_svc_11 = tipc_call_0_move(creator, 0x11, &enc);
        ctx->enc_svc_handle = (uint32_t)enc;
        if (R_FAILED(ctx->rc_create_svc_11) || enc == INVALID_HANDLE) {
            mkwH264Finish(ctx, NULL, NULL);
            return false;
        }
    }

    /* 0x74 Initialize(003a-owned tmem_work, work_size) */
    ctx->rc_init_74 = tipc_enc_init_74(enc, (Handle)tmem_work_handle, ctx->work_size);
    if (R_FAILED(ctx->rc_init_74)) {
        mkwH264Finish(ctx, NULL, NULL);
        return false;
    }
    ctx->initialized = true;

    if (cb) cb("PRE_CONFIGURE_75");
    ctx->rc_configure_75 = tipc_enc_configure_75(enc, width, height, fps, bitrate_bps, 60u);
    if (R_FAILED(ctx->rc_configure_75)) {
        mkwH264Finish(ctx, NULL, NULL);
        return false;
    }

    Handle evt = INVALID_HANDLE;
    ctx->rc_event_14 = tipc_enc_event_14(enc, &evt);
    ctx->event_handle = (uint32_t)evt;

    u32 req_sz = 0;
    ctx->rc_outsize_76 = tipc_enc_outsize_76(enc, &req_sz);
    ctx->req_out_size = req_sz;

    ctx->rc_start_15 = tipc_call_0(enc, 0x15);
    if (R_FAILED(ctx->rc_start_15)) {
        mkwH264Finish(ctx, NULL, NULL);
        return false;
    }

    ctx->active = true;
    return true;
}

uint32_t mkwBindTmemPool(uint32_t gsv_root_handle, uint32_t tmem_pool_handle,
                         size_t pool_size, uint32_t* out_mp_id) {
    if (!out_mp_id || gsv_root_handle == 0 || tmem_pool_handle == 0 || pool_size == 0)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    *out_mp_id = 0u;

    /* 0x7f: AllocMemPool(mem_type=3, pool_size) -> mp_id */
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    u8*  tls8  = get_tls_u8();
    memset(tls8, 0, 0x28);
    tls64[0] = 0x000000030000007fULL;
    tls8[8]  = 3u;
    u64 sz64 = (u64)pool_size;
    memcpy(tls8 + 12, &sz64, 8);
    Result rc = svcSendSyncRequest((Handle)gsv_root_handle);
    if (R_FAILED(rc)) return (uint32_t)rc;
    Result out_rc = (Result)tls32[2];
    u32 mp_id = tls32[3];
    if (R_FAILED(out_rc) || mp_id == 0u)
        return R_FAILED(out_rc) ? (uint32_t)out_rc : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);

    /* 0x81: MapMemPoolTmem(tmem_pool_handle, mp_id, pool_size, offset=0) */
    memset(tls8, 0, 0x28);
    tls64[0] = 0x8000000500000081ULL;
    tls32[2] = 2u; /* 1 copy handle */
    tls32[3] = tmem_pool_handle;
    tls32[4] = mp_id;
    u64 zero64 = 0ULL;
    memcpy(tls8 + 0x14, &sz64, 8);
    memcpy(tls8 + 0x1c, &zero64, 8);
    rc = svcSendSyncRequest((Handle)gsv_root_handle);
    if (R_SUCCEEDED(rc)) out_rc = (Result)tls32[2];
    else out_rc = rc;
    if (R_FAILED(out_rc)) {
        mkwFreeTmemPool(gsv_root_handle, mp_id);
        return (uint32_t)out_rc;
    }

    *out_mp_id = mp_id;
    return 0u;
}

void mkwFreeTmemPool(uint32_t gsv_root_handle, uint32_t mp_id) {
    if (gsv_root_handle == 0 || mp_id == 0u) return;
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    tls64[0] = (1ULL << 32) | 0x80ULL;
    tls32[2] = mp_id;
    svcSendSyncRequest((Handle)gsv_root_handle);
}

void mkwH264DrainOnly(MkwH264Test* ctx) {
    if (!ctx->active || ctx->enc_svc_handle == 0 || ctx->out_addr == 0 || ctx->out_capacity < 0x17C000u)
        return;

    u8* staging = (u8*)ctx->out_addr;
    /* Clamp cap to page-aligned req_out_size (<= out_capacity) to minimize IPC map/flush cost,
     * unless previously widened to full out_capacity after 0xFA86F (OUTPUT_TOO_SMALL). */
    size_t cap = ctx->out_capacity;
    if (!ctx->out_cap_widened && ctx->req_out_size > 0) {
        size_t req_aligned = ((size_t)ctx->req_out_size + 0xFFFu) & ~(size_t)0xFFFu;
        if (req_aligned > 0 && req_aligned < cap) {
            cap = req_aligned;
        }
    }

    Handle enc = (Handle)ctx->enc_svc_handle;
    for (int i = 0; i < 8; i++) {
        if (ctx->pkt_error)
            break;

        u64 t0 = mkwGetTick();
        u64 bytes = 0;
        u64 remaining = 0;
        u64 flags = 0;
        Result rc = tipc_enc_get_output_7e(enc, staging, cap, &bytes, &remaining, &flags);
        ctx->total_getout_ticks += (mkwGetTick() - t0);

        if (ctx->first_getout_rc == 0xFFFFFFFFu)
            ctx->first_getout_rc = rc;
        ctx->last_getout_rc = rc;

        if (R_FAILED(rc)) {
            if ((u32)rc == MKW_ENC_RESULT_EAGAIN) {
                break;
            }
            if ((u32)rc == MKW_ENC_RESULT_OUT_TOO_SMALL) {
                /* 0081:0xbf080 re-queues the oversized packet at the queue head when buffer < packet size.
                 * Retry once at full out_capacity if clamped; at max cap it is permanently stuck, so recycle. */
                if (cap < ctx->out_capacity) {
                    ctx->out_cap_widened = true;
                    cap = ctx->out_capacity;
                    continue;
                }
                ctx->out_too_small_count++;
                ctx->pkt_error = true;
                break;
            }
            ctx->pkt_error = true;
            break;
        }
        if (bytes == 0 || bytes > cap)
            break;

        if (ctx->packets_received == 0) {
            ctx->first_pkt_size  = (uint32_t)bytes;
            ctx->first_pkt_flags = flags;
            size_t head_n = (bytes < 16u) ? (size_t)bytes : 16u;
            memcpy(ctx->first_pkt_head, staging, head_n);
        }
        ctx->out_used += (size_t)bytes;
        ctx->packets_received++;

        if (ctx->pkt_cb) {
            if (!ctx->pkt_cb(staging, (size_t)bytes, flags, ctx->pkt_user)) {
                ctx->pkt_error = true;
                break;
            }
        }
        /* 0081:0xbf080 reports exact remaining queued packets at tls+0x14; skip redundant EAGAIN IPC when 0. */
        if (remaining == 0ULL)
            break;
    }
}

uint32_t mkwH264Submit(MkwH264Test* ctx, uint32_t image_id, uint32_t img_idx,
                       const void* native_sync_16b, uint64_t pts_ns, bool is_eos,
                       uint16_t crop_x, uint16_t crop_y, uint16_t crop_w, uint16_t crop_h,
                       MkwCheckpointFn cb) {
    if (!ctx->active || ctx->enc_svc_handle == 0)
        return 0xFFFFFFFFu;

    bool is_first = (ctx->first_submit_rc == 0xFFFFFFFFu);
    if (is_first) {
        ctx->first_submit_img_id = image_id;
        if (native_sync_16b) {
            memcpy(&ctx->first_sync0, (const u8*)native_sync_16b,     8);
            memcpy(&ctx->first_sync1, (const u8*)native_sync_16b + 8, 8);
        }
        if (cb) cb("PRE_SUBMIT_0");
    }

    u64 t0 = mkwGetTick();
    Result rc = tipc_enc_submit_7c((Handle)ctx->enc_svc_handle, image_id, img_idx,
                                   native_sync_16b, pts_ns, is_eos,
                                   crop_x, crop_y, crop_w, crop_h,
                                   ctx->last_reuse_sync);
    ctx->total_submit_ticks += (mkwGetTick() - t0);

    if (is_first) {
        ctx->first_submit_rc = rc;
        if (cb) cb("POST_SUBMIT_0");
    }
    ctx->last_submit_rc = rc;

    if (R_SUCCEEDED(rc)) {
        ctx->frames_submitted++;
    }
    return rc;
}

uint32_t mkwH264SubmitAndDrain(MkwH264Test* ctx, uint32_t image_id, uint32_t img_idx,
                               const void* native_sync_16b, uint64_t pts_ns, bool is_eos,
                               uint16_t crop_x, uint16_t crop_y, uint16_t crop_w, uint16_t crop_h,
                               MkwCheckpointFn cb) {
    bool is_first = (ctx->first_submit_rc == 0xFFFFFFFFu);
    Result rc = mkwH264Submit(ctx, image_id, img_idx, native_sync_16b, pts_ns, is_eos,
                              crop_x, crop_y, crop_w, crop_h, cb);
    if (R_SUCCEEDED(rc)) {
        mkwH264DrainOnly(ctx);
        if (is_first && cb)
            cb("POST_GETOUT_0");
    }
    return rc;
}

static void tipc_close_session(Handle h) {
    if (h == 0 || h == INVALID_HANDLE) return;
    u64* tls64 = get_tls_u64();
    tls64[0] = 0x0fULL; /* TIPC Close */
    svcSendSyncRequest(h);
    svcCloseHandle(h);
}

void mkwDCacheFlush(const void* addr, size_t size) {
    if (!addr || size == 0) return;
    uintptr_t start = (uintptr_t)addr & ~(uintptr_t)63u;
    uintptr_t end   = ((uintptr_t)addr + size + 63u) & ~(uintptr_t)63u;
    for (uintptr_t p = start; p < end; p += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void mkwH264Finish(MkwH264Test* ctx, MkwPreReleaseFn pre_release_cb, MkwCheckpointFn cb) {
    if (ctx->enc_svc_handle != 0) {
        if (ctx->active) {
            ctx->rc_stop_de = tipc_call_0((Handle)ctx->enc_svc_handle, 0xde);
            if (cb) cb("POST_STOP_DE");
        }
        if (ctx->initialized) {
            ctx->rc_finalize_80 = tipc_call_0((Handle)ctx->enc_svc_handle, 0x80);
            ctx->initialized = false;
            if (cb) cb("POST_FINALIZE_80");
        }
        tipc_close_session((Handle)ctx->enc_svc_handle);
        ctx->enc_svc_handle = 0;
    }
    ctx->active = false;

    if (ctx->event_handle != 0) {
        svcCloseHandle((Handle)ctx->event_handle);
        ctx->event_handle = 0;
    }

    if (ctx->tmem_handle != 0) {
        svcCloseHandle((Handle)ctx->tmem_handle);
        ctx->tmem_handle = 0;
    }

    if (pre_release_cb && ctx->gsv_root_handle != 0) {
        pre_release_cb(ctx->gsv_root_handle);
    }

    if (ctx->video_init_mode != 0u) {
        ctx->video_init_mode = 0u;
        if ((uintptr_t)&nnCodecVideoFinalize != 0) {
            nnCodecVideoFinalize();
        }
    } else if (ctx->creator_handle != 0) {
        tipc_close_session((Handle)ctx->creator_handle);
        ctx->creator_handle = 0;
        if (ctx->gsv_root_handle != 0) {
            ctx->rc_release_3fb = tipc_call_0((Handle)ctx->gsv_root_handle, 0x3fb);
        }
    }

    if (ctx->out_addr != 0) {
        if (!ctx->external_buffers) {
            nnOsFreeMemoryBlock(ctx->out_addr, ctx->out_capacity);
        }
        ctx->out_addr     = 0;
        ctx->out_capacity = 0;
    }

    /* Poll up to 500ms (100x5ms) for 0081 async cleanup to restore Perm_Rw after tmem close */
    if (ctx->work_addr != 0) {
        for (int tries = 0; tries < 100; tries++) {
            MemoryInfo mi = {0};
            u32 pi = 0;
            if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, ctx->work_addr)) &&
                mi.type == MemType_Heap && (mi.perm & Perm_Rw) == Perm_Rw) {
                nnOsFreeMemoryBlock(ctx->work_addr, ctx->work_size);
                ctx->work_addr = 0;
                ctx->work_size = 0;
                break;
            }
            svcSleepThread(5000000ULL);
        }
    }
}
