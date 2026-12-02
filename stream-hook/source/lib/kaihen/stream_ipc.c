#include "stream_ipc.h"
#include "code_write.h"

#include <kaihen.h>
#include <string.h>

// standard NS2 SDK memory-block & thread APIs
extern Result nnOsAllocateMemoryBlock(uintptr_t* out_addr, size_t size)
    __asm__("_ZN2nn2os19AllocateMemoryBlockEPmm");
extern void nnOsFreeMemoryBlock(uintptr_t addr, size_t size)
    __asm__("_ZN2nn2os15FreeMemoryBlockEmm");
extern size_t nnOsGetMemoryHeapSize(void)
    __asm__("_ZN2nn2os17GetMemoryHeapSizeEv");
extern Result nnOsSetMemoryHeapSize(size_t size)
    __asm__("_ZN2nn2os17SetMemoryHeapSizeEm");
extern Result nnOsCreateThread(void* thread_type, void (*fn)(void*), void* arg,
                               void* stack_base, size_t stack_size, int priority)
    __asm__("_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi");
extern void nnOsStartThread(void* thread_type)
    __asm__("_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE");

// standard NS2 SDK GSV/NvRm helpers
extern Result nnGsExtCreateFromFd(u32* out_nvrm, s32 fd)
    __asm__("_ZN2nn2gs8external12CreateFromFdEPNS1_13NvRmMemHandleEi");
extern Result nnGsExtMapNvRmMem(void** out_va, u32 nvrm, size_t offset, size_t size)
    __asm__("_ZN2nn2gs8external10MapNvRmMemEPPvNS1_13NvRmMemHandleEmm");
extern u32 nnGsExtGetGpuMemHandle(u32 nvrm)
    __asm__("_ZN2nn2gs8external25GetNvRmMemGpuMemoryHandleENS1_13NvRmMemHandleE");
extern Result nnGsSdkCreateNativeMemCpu(u32* out_nmem, void* cpu_va, size_t size,
                                        s32 perm, s32 cacheability)
    __asm__("_ZN2nn2gs3sdk18CreateNativeMemoryEPNS0_18NativeMemoryHandleEPvmNS_2os16MemoryPermissionENS0_3cpu18MemoryCacheabilityE");
extern void nnGsSdkDestroyNativeMem(u32 nmem)
    __asm__("_ZN2nn2gs3sdk19DestroyNativeMemoryENS0_18NativeMemoryHandleE");

// NS2 SDK refcounted video codec service (avoids 0x000200F3 conflict when games call nn::codec::video::Initialize)
extern void nnCodecVideoInitialize(void)
    __asm__("_ZN2nn5codec5video10InitializeEv")
    __attribute__((weak, visibility("default")));
extern void nnCodecVideoFinalize(void)
    __asm__("_ZN2nn5codec5video8FinalizeEv")
    __attribute__((weak, visibility("default")));
extern Result nnCodecCreateEncV1(u32* out_handle)
    __asm__("_ZN2nn5codec5video6detail25CreateVideoEncoderServiceEPNS_4tipc12UniqueHandleE")
    __attribute__((weak, visibility("default")));
extern Result nnCodecCreateEncV2(u32* out_handle)
    __asm__("_ZN2nn5codec5video6detail3ipc25CreateVideoEncoderServiceEPNS_4tipc12UniqueHandleE")
    __attribute__((weak, visibility("default")));

static inline u64* get_tls_u64(void) { return (u64*)armGetTls(); }
static inline u32* get_tls_u32(void) { return (u32*)armGetTls(); }
static inline u8*  get_tls_u8(void)  { return (u8*)armGetTls();  }

uint64_t shGetTick(void) {
    u64 t = 0;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t));
    return t;
}

void shSleepMs(uint32_t ms) {
    svcSleepThread((s64)ms * 1000000LL);
}

static u8 s_BgThreadObj[0x400] __attribute__((aligned(0x40)));
static u8 s_BgStack[0x10000]   __attribute__((aligned(0x1000)));

uint32_t shSpawnThread(void (*entry)(void*), void* arg) {
    memset(s_BgThreadObj, 0, sizeof(s_BgThreadObj));
    Result rc = nnOsCreateThread(s_BgThreadObj, entry, arg, s_BgStack, sizeof(s_BgStack), 16);
    if (R_FAILED(rc)) return rc;
    nnOsStartThread(s_BgThreadObj);
    return 0;
}

// OunceDVR plugin IPC client
uint32_t shPluginOpen(uint32_t* out_handle) {
    *out_handle = 0;
    Service* ro = (Service*)exlGetRoService();
    if (!ro) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    Service hen = {0};
    Result rc = kaihenOpenHomebrewSession(ro, &hen);
    if (R_FAILED(rc)) return rc;

    HenPluginName req = {0};
    static const char kName[] = "OunceDVR-module";
    memcpy(req.name, kName, sizeof(kName));

    Service plugin = {0};
    rc = henOpenPlugin(&hen, &req, &plugin);
    serviceClose(&hen);
    if (R_FAILED(rc)) return rc;

    *out_handle = (uint32_t)plugin.session;
    return 0;
}

void shPluginClose(uint32_t handle) {
    if (handle != 0) {
        svcCloseHandle((Handle)handle);
    }
}

uint32_t shPluginGetConfig(uint32_t handle, ShEncoderConfig* out_cfg) {
    if (handle == 0 || !out_cfg) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    Service srv = {0};
    serviceCreate(&srv, (Handle)handle);
    srv.own_handle = 0;
    return serviceDispatchOut(&srv, SH_CMD_HOOK_GET_CONFIG, *out_cfg);
}

uint32_t shPluginSetStatus(uint32_t handle, uint32_t state, uint32_t last_rc,
                           uint16_t width, uint16_t height) {
    if (handle == 0) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    const struct {
        u32 state;
        u32 last_rc;
        u16 width;
        u16 height;
        u32 reserved;
    } in = { state, last_rc, width, height, 0 };

    Service srv = {0};
    serviceCreate(&srv, (Handle)handle);
    srv.own_handle = 0;
    return serviceDispatchIn(&srv, SH_CMD_HOOK_SET_STATUS, in);
}

void shPluginLog(uint32_t handle, const char* msg) {
    if (handle == 0 || !msg) return;
    char buf[64];
    memset(buf, 0, sizeof(buf));
    size_t len = strlen(msg);
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    memcpy(buf, msg, len);

    Service srv = {0};
    serviceCreate(&srv, (Handle)handle);
    srv.own_handle = 0;
    (void)serviceDispatchIn(&srv, SH_CMD_HOOK_LOG, buf);
}

void shGetMemStats(uint64_t* out_total, uint64_t* out_used, size_t* out_heap) {
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used,  InfoType_UsedMemorySize,  CUR_PROCESS_HANDLE, 0);
    if (out_total) *out_total = total;
    if (out_used)  *out_used  = used;
    if (out_heap)  *out_heap  = nnOsGetMemoryHeapSize();
}

uint32_t shPluginPushPacket(uint32_t handle, const void* data, uint32_t size,
                            uint32_t flags, uint16_t width, uint16_t height,
                            uint32_t config_gen, uint64_t pts_us,
                            ShEncoderConfig* out_cfg) {
    if (handle == 0 || !data || size == 0 || !out_cfg) {
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }
    const struct {
        u32 flags;
        u32 payload_size;
        u16 width;
        u16 height;
        u32 config_gen;
        u64 pts_us;
    } in = { flags, size, width, height, config_gen, pts_us };

    Service srv = {0};
    serviceCreate(&srv, (Handle)handle);
    srv.own_handle = 0;
    return serviceDispatchInOut(&srv, SH_CMD_HOOK_PUSH_PACKET, in, *out_cfg,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In |
                          SfBufferAttr_HipcMapTransferAllowsNonSecure },
        .buffers = { { data, size } },
    );
}

// GSV / NvRm / Heap helpers
uint32_t shGetEncodePoolSize(uint32_t gsv_root_handle, uint32_t format,
                             uint32_t width, uint32_t height, uint32_t count,
                             uint64_t* out_size) {
    *out_size = 0;
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    u8*  tls8  = get_tls_u8();
    memset(tls8, 0, 96);

    tls64[0] = (u64)0x453 | (0x11ULL << 32);
    u32 fmt_val = format;
    u16 wm1 = (u16)(width - 1u);
    u16 hm1 = (u16)(height - 1u);
    memcpy(tls8 + 12, &fmt_val, 4);
    memcpy(tls8 + 16, &wm1,     2);
    memcpy(tls8 + 18, &hm1,     2);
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

uint32_t shCreateEncodeImagePool(uint32_t gsv_root_handle, uint32_t format,
                                 uint32_t width, uint32_t height, uint32_t count,
                                 uint32_t native_mem_handle, uint32_t* out_img_id) {
    *out_img_id = 0;
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    u8*  tls8  = get_tls_u8();
    memset(tls8, 0, 96);

    tls64[0] = (u64)0x403 | (0x12ULL << 32);
    u32 fmt_val = format;
    u16 wm1 = (u16)(width - 1u);
    u16 hm1 = (u16)(height - 1u);
    memcpy(tls8 + 12, &fmt_val,           4);
    memcpy(tls8 + 16, &wm1,               2);
    memcpy(tls8 + 18, &hm1,               2);
    memcpy(tls8 + 72, &count,             4);
    memcpy(tls8 + 76, &native_mem_handle, 4);

    Result rc = svcSendSyncRequest((Handle)gsv_root_handle);
    if (R_FAILED(rc)) return rc;
    Result out_rc = (Result)tls32[2];
    if (R_SUCCEEDED(out_rc))
        *out_img_id = tls32[3];
    return out_rc;
}

uint32_t shDestroyEncodeImagePool(uint32_t gsv_root_handle, uint32_t enc_img_id) {
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    tls64[0] = (u64)0x404 | (1ULL << 32);
    tls32[2] = enc_img_id;
    Result rc = svcSendSyncRequest((Handle)gsv_root_handle);
    if (R_FAILED(rc)) return rc;
    return (Result)tls32[2];
}

uint32_t shImportSwapchainFd(int fd, uint32_t mem_size,
                             uint32_t* out_nvrm_h, void** out_cpu_va, uint32_t* out_gpu_mem) {
    *out_nvrm_h  = 0;
    *out_cpu_va  = NULL;
    *out_gpu_mem = 0;
    u32 nvrm = 0;
    Result rc = nnGsExtCreateFromFd(&nvrm, (s32)fd);
    if (R_FAILED(rc)) return rc;
    void* va = NULL;
    rc = nnGsExtMapNvRmMem(&va, nvrm, 0, (size_t)mem_size);
    if (R_FAILED(rc)) return rc;
    *out_nvrm_h  = nvrm;
    *out_cpu_va  = va;
    *out_gpu_mem = nnGsExtGetGpuMemHandle(nvrm);
    return 0;
}

uint32_t shCreateNativeMemCpu(uint32_t* out_native_mem, void* cpu_va, size_t size) {
    *out_native_mem = 0;
    return nnGsSdkCreateNativeMemCpu(out_native_mem, cpu_va, size, 3, 0);
}

void shDestroyNativeMem(uint32_t native_mem) {
    if (native_mem != 0)
        nnGsSdkDestroyNativeMem(native_mem);
}

uint32_t shAllocBlock(uintptr_t* out_addr, size_t size) {
    *out_addr = 0;
    return nnOsAllocateMemoryBlock(out_addr, size);
}

void shFreeBlock(uintptr_t addr, size_t size) {
    if (addr != 0)
        nnOsFreeMemoryBlock(addr, size);
}

static uint32_t (*s_RawSetMemoryHeapSize)(size_t) = NULL;

void shSetRawSetMemoryHeapSizeFn(uint32_t (*fn)(size_t)) {
    s_RawSetMemoryHeapSize = fn;
}

uint32_t shQueryMemInfo(uintptr_t addr, uint32_t* out_state, uint32_t* out_perm, uint64_t* out_avail_from_addr) {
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

uint32_t shEnsureHeapHeadroom(size_t extra_bytes, size_t* out_added_bytes) {
    if (out_added_bytes) *out_added_bytes = 0;
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used,  InfoType_UsedMemorySize,  CUR_PROCESS_HANDLE, 0);
    size_t cur_heap = nnOsGetMemoryHeapSize();

    /* Leave at least 64 MiB kernel safety margin for the game's own allocations */
    u64 avail = (total > used + 0x4000000ULL) ? (total - used - 0x4000000ULL) : 0ULL;
    size_t grow = (extra_bytes <= (size_t)avail) ? extra_bytes : (size_t)avail;
    grow &= ~(size_t)0x1FFFFFu;
    if (grow == 0)
        return 0x00001003u;
    Result rc = s_RawSetMemoryHeapSize
              ? (Result)s_RawSetMemoryHeapSize(cur_heap + grow)
              : nnOsSetMemoryHeapSize(cur_heap + grow);
    if (R_SUCCEEDED(rc) && out_added_bytes) {
        *out_added_bytes = grow;
    }
    return rc;
}

// raw gsv_s1 TIPC VideoEncoder helpers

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

static Result tipc_enc_init_74(Handle enc, Handle tmem, u64 work_size) {
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    tls64[0] = (u64)0x74 | (3ULL << 32) | (1ULL << 63);
    tls32[2] = 0x2u;
    tls32[3] = (u32)tmem;
    tls64[2] = work_size;
    tls32[6] = 0;
    Result rc = svcSendSyncRequest(enc);
    if (R_FAILED(rc)) return rc;
    return (Result)tls32[2];
}

static Result tipc_enc_configure_75(Handle enc, u32 width, u32 height, u32 fps,
                                    u32 bitrate_bps, u32 gop) {
    static const char kMime[16] __attribute__((aligned(16))) = "video/avc";
    uintptr_t mime_addr = (uintptr_t)kMime;
    u32 mime_len = 10u;

    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    u8*  tls8  = get_tls_u8();
    memset(tls8, 0, 96);

    tls64[0] = (u64)0x75 | (0x10ULL << 16) | (0x10ULL << 32);
    tls32[2] = mime_len;
    tls32[3] = (u32)(mime_addr & 0xFFFFFFFFu);
    tls32[4] = (u32)(((mime_addr >> 4) & 0xF0000000ULL) | ((mime_addr >> 34) & 0x3FFFFFFCULL));

    // verified params: 1080p60 High L5.0, Fast HW preset (3->OMX Fast; 2=Medium capped at ~46fps, 4=UltraFast),
    // and generous VBV (bitrate/6 = 500 KB @ 24 Mbps, 5x larger than GameShare's /30 while staying <512 KiB slot)
    bool is_hd_plus = (width > 1280u);
    u32 w_val       = width;
    u32 h_val       = height;
    u32 br_val      = bitrate_bps;
    u32 br_mode     = 0u;
    u32 max_br      = 0u;
    u32 avc_profile = is_hd_plus ? 4u : 1u;
    u32 avc_level   = is_hd_plus ? 0x2000u : 0x200u;
    u32 hw_profile  = is_hd_plus ? 3u : 2u;
    u32 param_32    = 0u;
    u32 param_36    = 0u;
    u32 bframes     = 0u;
    u32 gop_val     = gop;
    u32 ref_frames  = 0u;
    u8  low_buf     = is_hd_plus ? 1u : 0u;
    u32 vbv         = is_hd_plus ? (bitrate_bps / 6u) : 0u;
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

    Result rc = svcSendSyncRequest(enc);
    if (R_FAILED(rc)) return rc;
    return (Result)tls32[2];
}

static Result tipc_enc_event_14(Handle enc, Handle* out_evt) {
    *out_evt = INVALID_HANDLE;
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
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

static Result tipc_enc_outsize_76(Handle enc, u32* out_req_size) {
    *out_req_size = 0;
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    tls64[0] = (u64)0x76;
    Result rc = svcSendSyncRequest(enc);
    if (R_FAILED(rc)) return rc;
    Result out_rc = (Result)tls32[2];
    if (R_SUCCEEDED(out_rc))
        *out_req_size = tls32[3];
    return out_rc;
}

static Result tipc_enc_submit_7c(Handle enc, u32 image_id, u32 img_idx, u64 pts_ns) {
    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    u8*  tls8  = get_tls_u8();
    memset(tls8, 0, 80);

    tls64[0] = (u64)0x7c | (0x10ULL << 32);
    memcpy(tls8 + 8,  &image_id, 4);
    memcpy(tls8 + 12, &img_idx,  4);
    memcpy(tls8 + 32, &pts_ns,   8);
    tls8[40] = 0u; // is_eos = false

    Result rc = svcSendSyncRequest(enc);
    if (R_FAILED(rc)) return rc;
    return (Result)tls32[2];
}

static Result tipc_enc_get_output_7e(Handle enc, void* out_buf, size_t out_cap,
                                     u64* out_bytes, u64* out_flags) {
    *out_bytes = 0;
    *out_flags = 0;
    uintptr_t addr = (uintptr_t)out_buf;
    u64 sz = (u64)out_cap;

    u64* tls64 = get_tls_u64();
    u32* tls32 = get_tls_u32();
    u8*  tls8  = get_tls_u8();
    memset(tls8, 0, 32);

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
        memcpy(out_bytes, tls8 + 12, 8);
        memcpy(out_flags, tls8 + 20, 8);
    }
    return out_rc;
}

bool shH264Start(ShH264Encoder* ctx, uint32_t gsv_root_handle,
                 uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_bps) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->gsv_root_handle = gsv_root_handle;
    if (gsv_root_handle == 0) {
        ctx->last_rc = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
        return false;
    }

    static const size_t kWorkSizes[] = { 0x2800000u, 0x2000000u, 0x1800000u };
    Result rc = 0xFFFFFFFFu;
    for (size_t i = 0; i < 3; i++) {
        rc = nnOsAllocateMemoryBlock(&ctx->work_addr, kWorkSizes[i]);
        if (R_SUCCEEDED(rc)) {
            ctx->work_size = kWorkSizes[i];
            break;
        }
    }
    if (R_FAILED(rc)) {
        ctx->last_rc = rc;
        return false;
    }

    // 2 MiB aligned staging buffer for 0x7e GetOutputBuffer (exceeds 1080p req_out_size 0x17BB00)
    ctx->staging_size = 0x200000u;
    rc = nnOsAllocateMemoryBlock(&ctx->staging_addr, ctx->staging_size);
    if (R_FAILED(rc)) {
        ctx->last_rc = rc;
        shH264Finish(ctx, NULL);
        return false;
    }

    Handle tmem = INVALID_HANDLE;
    rc = svcCreateTransferMemory(&tmem, (void*)ctx->work_addr, ctx->work_size, Perm_None);
    if (R_FAILED(rc)) {
        ctx->last_rc = rc;
        shH264Finish(ctx, NULL);
        return false;
    }
    ctx->tmem_handle = (uint32_t)tmem;

    Handle enc = INVALID_HANDLE;
    if ((uintptr_t)&nnCodecVideoInitialize != 0 &&
        (uintptr_t)&nnCodecVideoFinalize != 0 &&
        ((uintptr_t)&nnCodecCreateEncV1 != 0 || (uintptr_t)&nnCodecCreateEncV2 != 0)) {
        nnCodecVideoInitialize();
        ctx->video_init_mode = ((uintptr_t)&nnCodecCreateEncV1 != 0) ? 1u : 2u;
        u32 enc_u32 = 0;
        rc = (ctx->video_init_mode == 1u)
             ? nnCodecCreateEncV1(&enc_u32)
             : nnCodecCreateEncV2(&enc_u32);
        if (R_FAILED(rc) || enc_u32 == 0) {
            ctx->last_rc = R_FAILED(rc) ? rc : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
            shH264Finish(ctx, NULL);
            return false;
        }
        enc = (Handle)enc_u32;
    } else {
        Handle creator = INVALID_HANDLE;
        rc = tipc_call_0_move((Handle)gsv_root_handle, 0x3fa, &creator);
        if (R_FAILED(rc)) {
            ctx->last_rc = rc;
            shH264Finish(ctx, NULL);
            return false;
        }
        ctx->creator_handle = (uint32_t)creator;

        rc = tipc_call_0_move(creator, 0x11, &enc);
        if (R_FAILED(rc)) {
            ctx->last_rc = rc;
            shH264Finish(ctx, NULL);
            return false;
        }
    }
    ctx->enc_svc_handle = (uint32_t)enc;

    rc = tipc_enc_init_74(enc, tmem, (u64)ctx->work_size);
    if (R_FAILED(rc)) {
        ctx->last_rc = rc;
        shH264Finish(ctx, NULL);
        return false;
    }
    ctx->initialized = true;

    rc = tipc_enc_configure_75(enc, width, height, fps, bitrate_bps, 60u);
    if (R_FAILED(rc)) {
        ctx->last_rc = rc;
        shH264Finish(ctx, NULL);
        return false;
    }

    Handle evt = INVALID_HANDLE;
    if (R_SUCCEEDED(tipc_enc_event_14(enc, &evt))) {
        ctx->event_handle = (uint32_t)evt;
    }

    u32 req_sz = 0;
    if (R_SUCCEEDED(tipc_enc_outsize_76(enc, &req_sz))) {
        ctx->req_out_size = req_sz;
    }

    rc = tipc_call_0(enc, 0x15);
    if (R_FAILED(rc)) {
        ctx->last_rc = rc;
        shH264Finish(ctx, NULL);
        return false;
    }

    ctx->active = true;
    ctx->last_rc = 0;
    return true;
}

uint32_t shH264Submit(ShH264Encoder* ctx, uint32_t image_id, uint32_t img_idx, uint64_t pts_ns) {
    if (!ctx->active || ctx->enc_svc_handle == 0)
        return 0xFFFFFFFFu;
    Result rc = tipc_enc_submit_7c((Handle)ctx->enc_svc_handle, image_id, img_idx, pts_ns);
    if (R_FAILED(rc))
        ctx->last_rc = rc;
    return rc;
}

bool shH264DrainPacket(ShH264Encoder* ctx, const void** out_ptr,
                       uint32_t* out_bytes, uint64_t* out_flags) {
    *out_ptr   = NULL;
    *out_bytes = 0;
    *out_flags = 0;
    if (!ctx->active || ctx->enc_svc_handle == 0 || ctx->staging_addr == 0)
        return false;

    // pass page-aligned req_out_size (clamped to staging_size), minimise IPC map/flush cost
    size_t cap = ctx->staging_size;
    if (ctx->req_out_size > 0) {
        size_t req_aligned = ((size_t)ctx->req_out_size + 0xFFFu) & ~(size_t)0xFFFu;
        if (req_aligned > 0 && req_aligned < cap) {
            cap = req_aligned;
        }
    }

    u64 bytes = 0;
    u64 flags = 0;
    Result rc = tipc_enc_get_output_7e((Handle)ctx->enc_svc_handle,
                                       (void*)ctx->staging_addr, cap,
                                       &bytes, &flags);
    if (R_FAILED(rc) || bytes == 0 || bytes > cap) {
        return false;
    }

    *out_ptr   = (const void*)ctx->staging_addr;
    *out_bytes = (uint32_t)bytes;
    *out_flags = flags;
    return true;
}

void shH264Finish(ShH264Encoder* ctx, ShPreReleaseFn pre_release_cb) {
    if (ctx->enc_svc_handle != 0) {
        if (ctx->active) {
            (void)tipc_call_0((Handle)ctx->enc_svc_handle, 0xde);
        }
        if (ctx->initialized) {
            (void)tipc_call_0((Handle)ctx->enc_svc_handle, 0x80);
            ctx->initialized = false;
        }
        svcCloseHandle((Handle)ctx->enc_svc_handle);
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
        svcCloseHandle((Handle)ctx->creator_handle);
        ctx->creator_handle = 0;
        if (ctx->gsv_root_handle != 0) {
            (void)tipc_call_0((Handle)ctx->gsv_root_handle, 0x3fb);
        }
    }

    if (ctx->staging_addr != 0) {
        nnOsFreeMemoryBlock(ctx->staging_addr, ctx->staging_size);
        ctx->staging_addr = 0;
        ctx->staging_size = 0;
    }

    if (ctx->work_addr != 0) {
        MemoryInfo mi = {0};
        u32 pi = 0;
        if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, ctx->work_addr)) && mi.perm == Perm_Rw) {
            nnOsFreeMemoryBlock(ctx->work_addr, ctx->work_size);
            ctx->work_addr = 0;
            ctx->work_size = 0;
        }
    }
}
