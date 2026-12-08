#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*MkwCheckpointFn)(const char* stage);
typedef bool (*MkwPacketFn)(const void* data, size_t size, uint64_t flags, void* user);

typedef struct {
    uint32_t gsv_root_handle;
    uint32_t creator_handle;
    uint32_t enc_svc_handle;
    uint32_t tmem_handle;
    uint32_t event_handle;
    uintptr_t work_addr;
    size_t    work_size;
    uintptr_t out_addr;
    size_t    out_capacity;
    size_t    out_used;

    uint32_t rc_alloc_work;
    uint32_t rc_alloc_out;
    uint32_t rc_tmem_create;
    uint32_t rc_open_creator_3fa;
    uint32_t rc_create_svc_11;
    uint32_t rc_init_74;
    uint32_t rc_configure_75;
    uint32_t rc_event_14;
    uint32_t rc_outsize_76;
    uint32_t req_out_size;
    uint32_t rc_start_15;

    uint32_t frames_submitted;
    uint32_t first_submit_rc;
    uint32_t last_submit_rc;
    uint32_t first_submit_img_id;
    uint64_t first_sync0;
    uint64_t first_sync1;
    uint32_t packets_received;
    uint32_t out_too_small_count;
    uint32_t first_getout_rc;
    uint32_t last_getout_rc;
    uint32_t first_pkt_size;
    uint64_t first_pkt_flags;
    uint8_t  first_pkt_head[16];
    uint8_t  last_reuse_sync[16]; /* 16-byte GsvNativeSync reuse fence returned by 0x7c Submit */

    uint32_t rc_stop_de;
    uint32_t rc_finalize_80;
    uint32_t rc_release_3fb;
    uint32_t rc_write_h264;
    uint64_t total_submit_ticks;
    uint64_t total_getout_ticks;
    MkwPacketFn pkt_cb;
    void*       pkt_user;
    bool        pkt_error;
    bool        out_cap_widened; /* widened from req_out_size to full out_capacity after 0xFA86F */
    bool        initialized;
    bool        active;
    bool        external_buffers; /* true when work tmem & out_buf are externally owned (0 B game heap) */
    uint32_t    video_init_mode; /* 0 = raw 0x3fa/0x3fb, 1 = nnCodecCreateEncV1, 2 = nnCodecCreateEncV2 */
} MkwH264Test;

/* Writes (overwrites) a file on SD card via kaiHEN's henGetFilesystemRoot.
 * path must start with '/' (e.g. "/mkw-probe.log"). Returns 0 on success. */
uint32_t mkwWriteSdLog(const char* path, const void* data, size_t size);

/* Opens VideoEncoderService using 003a-leased work TransferMemory and static .bss out_buf (0 B game heap). */
bool mkwH264StartTmem(MkwH264Test* ctx, uint32_t gsv_root_handle,
                      uint32_t tmem_work_handle, size_t work_size,
                      void* out_buf, size_t out_capacity,
                      uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_bps,
                      MkwCheckpointFn cb);

/* Raw 0081 TIPC 0x7f (AllocMemPool) + 0x81 (MapMemPoolTmem) for 003a-leased NV12 pool TransferMemory. */
uint32_t mkwBindTmemPool(uint32_t gsv_root_handle, uint32_t tmem_pool_handle,
                         size_t pool_size, uint32_t* out_mp_id);

/* Raw 0081 TIPC 0x80 (FreeMemPool). */
void mkwFreeTmemPool(uint32_t gsv_root_handle, uint32_t mp_id);

/* Opens VideoEncoderService, initializes 16 MiB TransferMemory work buffer,
 * configures 1080p60 H.264 (15 Mbps, GOP=60, 0 B-frames), calls 0x14 + 0x76,
 * and starts encoding. Calls cb(stage) before/after each critical IPC step. */
bool mkwH264Start(MkwH264Test* ctx, uint32_t gsv_root_handle,
                  uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_bps,
                  MkwCheckpointFn cb);

/* Submits one EncodeImagePool ID + slot index + optional 16-byte NativeSyncHandle to 0x7c
 * without draining output packets (caller handles pre-drain, ResultEncBusy retries, and post-drain). */
uint32_t mkwH264Submit(MkwH264Test* ctx, uint32_t image_id, uint32_t img_idx,
                       const void* native_sync_16b, uint64_t pts_ns, bool is_eos,
                       uint16_t crop_x, uint16_t crop_y, uint16_t crop_w, uint16_t crop_h,
                       MkwCheckpointFn cb);

/* Submits one EncodeImagePool ID + slot index + optional 16-byte NativeSyncHandle to 0x7c,
 * then drains any ready H.264 output packets via 0x7e into ctx->out_addr.
 * pts_ns is in NANOSECONDS (gsv_s1 divides by 1000 for OMX nTimeStamp).
 * is_eos sets OMX_BUFFERFLAG_EOS (MUST be false for normal frames!).
 * crop_x/y/w/h specify the hardware VIC source crop rectangle (0,0,0,0 = full surface).
 * Calls cb(stage) on frame 0 before/after submit and getout if cb != NULL. */
uint32_t mkwH264SubmitAndDrain(MkwH264Test* ctx, uint32_t image_id, uint32_t img_idx,
                               const void* native_sync_16b, uint64_t pts_ns, bool is_eos,
                               uint16_t crop_x, uint16_t crop_y, uint16_t crop_w, uint16_t crop_h,
                               MkwCheckpointFn cb);

/* Drains any remaining output packets via 0x7e without submitting new input. */
void mkwH264DrainOnly(MkwH264Test* ctx);

/* Writes /mkw-test.h264 first (if bytes > 0), then stops encoder (0xde), finalizes (0x80),
 * invokes optional pre_release_cb before releasing encoder access (0x3fb), and frees buffers. */
typedef void (*MkwPreReleaseFn)(uint32_t gsv_root_handle);
void mkwH264Finish(MkwH264Test* ctx, MkwPreReleaseFn pre_release_cb, MkwCheckpointFn cb);

/* Returns current ARM64 system tick counter (cntpct_el0). */
uint64_t mkwGetTick(void);

/* Sleeps the calling thread for ms milliseconds via svcSleepThread. */
void mkwSleepMs(uint32_t ms);

/* Spawns a detached background thread using nn::os::CreateThread + nn::os::StartThread.
 * Returns 0 on success. */
uint32_t mkwSpawnThread(void (*entry)(void*), void* arg);

/* TIPC 0x453: GetEncodeImagePoolSize(format: 1=NV12_BL, 2=RGBA_PL, 3=RGBA_BL, 4=NV12_PL) */
uint32_t mkwGetEncodePoolSize(uint32_t gsv_root_handle, uint32_t format,
                              uint32_t width, uint32_t height, uint32_t count,
                              uint64_t* out_size);

/* TIPC 0x403: CreateEncodeImagePool(pref_64B, count, native_mem_handle) -> enc_img_id */
uint32_t mkwCreateEncodeImagePool(uint32_t gsv_root_handle, uint32_t format,
                                  uint32_t width, uint32_t height, uint32_t count,
                                  uint32_t native_mem_handle, uint32_t* out_img_id);

/* TIPC 0x404: DestroyEncodeImagePool(enc_img_id) */
uint32_t mkwDestroyEncodeImagePool(uint32_t gsv_root_handle, uint32_t enc_img_id);

/* TIPC 0x40d: InitializeEncoderAliasImagePool(wsi_image_id, count) -> TRUE ZERO-COPY! */
uint32_t mkwRegisterAliasImagePool(uint32_t gsv_root_handle, uint32_t wsi_img_id, uint32_t count);

/* TIPC 0x40e: FinalizeEncoderAliasImagePool(wsi_image_id) */
uint32_t mkwUnregisterAliasImagePool(uint32_t gsv_root_handle, uint32_t wsi_img_id);

/* Wrappers around mkw_sdk NvRm/GSV memory helpers for zero-copy swapchain aliasing. */
uint32_t mkwImportSwapchainFd(int fd, uint32_t mem_size,
                              uint32_t* out_nvrm_h, void** out_cpu_va, uint32_t* out_gpu_mem);
uint32_t mkwCreateNativeMemGpu(uint32_t* out_native_mem, void* cpu_va, size_t size,
                               uint32_t gpu_mem, size_t offset);
uint32_t mkwCreateNativeMemCpu(uint32_t* out_native_mem, void* cpu_va, size_t size);
void     mkwDestroyNativeMem(uint32_t native_mem);
uint32_t mkwAllocBlock(uintptr_t* out_addr, size_t size);
void     mkwFreeBlock(uintptr_t addr, size_t size);
uint32_t mkwQueryMemInfo(uintptr_t addr, uint32_t* out_state, uint32_t* out_perm, uint64_t* out_avail_from_addr);

/* Queries kernel TotalMemorySize/UsedMemorySize + nn::os::GetMemoryHeapSize, and if
 * free kernel RAM allows (leaving 64 MiB safety margin), grows nn::os::SetMemoryHeapSize
 * by up to extra_bytes (2 MiB aligned). */
uint32_t mkwEnsureHeapHeadroom(size_t extra_bytes, uint64_t* out_total, uint64_t* out_used,
                               uint64_t* out_heap_before, uint64_t* out_heap_after);
void     mkwSetRawSetMemoryHeapSizeFn(uint32_t (*fn)(size_t));

/* Clean & invalidate ARM64 data cache over [addr, addr + size) before GPU/NVENC DMA. */
void mkwDCacheFlush(const void* addr, size_t size);

#ifdef __cplusplus
}
#endif
