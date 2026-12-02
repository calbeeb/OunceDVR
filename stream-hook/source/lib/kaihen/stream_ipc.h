#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// match stream-module/source/stream.h
#define SH_CMD_HOOK_GET_CONFIG  10u
#define SH_CMD_HOOK_PUSH_PACKET 11u
#define SH_CMD_HOOK_SET_STATUS  12u
#define SH_CMD_HOOK_LOG         13u

#define SH_HOOK_STATE_IDLE      0u
#define SH_HOOK_STATE_STARTING  1u
#define SH_HOOK_STATE_ENCODING  2u
#define SH_HOOK_STATE_ERROR     3u

#define SH_PKT_FLAG_CONFIG      (1u << 0)
#define SH_PKT_FLAG_KEYFRAME    (1u << 1)

typedef struct {
    uint32_t active;
    uint32_t config_gen;
    uint16_t width;
    uint16_t height;
    uint32_t fps;
    uint32_t bitrate_bps;
    uint32_t viewer_gen;
} ShEncoderConfig;

typedef struct {
    uint32_t gsv_root_handle;
    uint32_t creator_handle;
    uint32_t enc_svc_handle;
    uint32_t tmem_handle;
    uint32_t event_handle;
    uintptr_t work_addr;
    size_t    work_size;
    uintptr_t staging_addr;
    size_t    staging_size;
    uint32_t  req_out_size;
    uint32_t  last_rc;
    uint8_t   video_init_mode; // 0 = raw 0x3fa, 1 = SDK detail::, 2 = SDK detail::ipc::
    bool      initialized;
    bool      active;
} ShH264Encoder;

typedef void (*ShPreReleaseFn)(uint32_t gsv_root_handle);

// timing & background thread helpers
uint64_t shGetTick(void);
void     shSleepMs(uint32_t ms);
uint32_t shSpawnThread(void (*entry)(void*), void* arg);

// plugin IPC client
uint32_t shPluginOpen(uint32_t* out_handle);
void     shPluginClose(uint32_t handle);
uint32_t shPluginGetConfig(uint32_t handle, ShEncoderConfig* out_cfg);
uint32_t shPluginSetStatus(uint32_t handle, uint32_t state, uint32_t last_rc,
                           uint16_t width, uint16_t height);
void     shPluginLog(uint32_t handle, const char* msg);
void     shGetMemStats(uint64_t* out_total, uint64_t* out_used, size_t* out_heap);
uint32_t shPluginPushPacket(uint32_t handle, const void* data, uint32_t size,
                            uint32_t flags, uint16_t width, uint16_t height,
                            uint32_t config_gen, uint64_t pts_us,
                            ShEncoderConfig* out_cfg);

// H.264 hardware encoder lifecycle (gsv_s1 TIPC)
bool     shH264Start(ShH264Encoder* ctx, uint32_t gsv_root_handle,
                     uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_bps);
uint32_t shH264Submit(ShH264Encoder* ctx, uint32_t image_id, uint32_t img_idx, uint64_t pts_ns);
bool     shH264DrainPacket(ShH264Encoder* ctx, const void** out_ptr,
                           uint32_t* out_bytes, uint64_t* out_flags);
void     shH264Finish(ShH264Encoder* ctx, ShPreReleaseFn pre_release_cb);

// GSV/NvRm swapchain & encode pool helpers
uint32_t shGetEncodePoolSize(uint32_t gsv_root_handle, uint32_t format,
                             uint32_t width, uint32_t height, uint32_t count,
                             uint64_t* out_size);
uint32_t shCreateEncodeImagePool(uint32_t gsv_root_handle, uint32_t format,
                                 uint32_t width, uint32_t height, uint32_t count,
                                 uint32_t native_mem_handle, uint32_t* out_img_id);
uint32_t shDestroyEncodeImagePool(uint32_t gsv_root_handle, uint32_t enc_img_id);
uint32_t shImportSwapchainFd(int fd, uint32_t mem_size,
                             uint32_t* out_nvrm_h, void** out_cpu_va, uint32_t* out_gpu_mem);
uint32_t shCreateNativeMemCpu(uint32_t* out_native_mem, void* cpu_va, size_t size);
void     shDestroyNativeMem(uint32_t native_mem);
uint32_t shAllocBlock(uintptr_t* out_addr, size_t size);
void     shFreeBlock(uintptr_t addr, size_t size);
uint32_t shQueryMemInfo(uintptr_t addr, uint32_t* out_state, uint32_t* out_perm, uint64_t* out_avail_from_addr);
uint32_t shEnsureHeapHeadroom(size_t extra_bytes, size_t* out_added_bytes);
void     shSetRawSetMemoryHeapSizeFn(uint32_t (*fn)(size_t));

#ifdef __cplusplus
}
#endif
