// SPDX-License-Identifier: MIT
// Zero-bsd kaiHEN Plugin IPC Client: forwards Hardware H.264 packets from subsdk9
// straight to 003a (gsv3-vi2-poc) over zero-copy kernel IPC (HipcMapAlias).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define S2_RELAY_CMD_PULL_NV12    4u
#define S2_RELAY_CMD_ACQUIRE_TMEM 5u
#define S2_RELAY_CMD_WAIT_SLOT    6u
#define S2_RELAY_CMD_RELEASE_TMEM 7u

typedef struct {
    uint32_t seq;
    uint32_t bytes;
    uint16_t width;
    uint16_t height;
    uint32_t stride;
} S2PullNv12Reply;

typedef struct {
    uint32_t work_size;
    uint32_t pool_size;
    uint32_t slot_stride;
    uint32_t num_slots;
} S2RelayTmemOut;

#ifdef __cplusplus
static_assert(sizeof(S2PullNv12Reply) == 16, "S2PullNv12Reply must be 16 bytes");
static_assert(sizeof(S2RelayTmemOut)  == 16, "S2RelayTmemOut must be 16 bytes");
#else
_Static_assert(sizeof(S2PullNv12Reply) == 16, "S2PullNv12Reply must be 16 bytes");
_Static_assert(sizeof(S2RelayTmemOut)  == 16, "S2RelayTmemOut must be 16 bytes");
#endif

/* Opens a session to 003a's published kaiHEN plugin ("gsv3-vi2-poc"). Returns 0 on success. */
uint32_t s2RelayOpen(void);

/* Closes the active relay session (safe to call if already closed). */
void s2RelayClose(void);

/* Returns true if the relay session is currently open. */
bool s2RelayIsOpen(void);

/* CMD 1: Polls whether a viewer is currently connected to 003a :9091.
 * Sets *out_active = 1 if viewer connected, 0 otherwise. Returns 0 on IPC success. */
uint32_t s2RelayPollViewer(uint32_t* out_active);

/* CMD 2: Submits one H.264 Annex-B packet to 003a's :9091 stream.
 * flags: bit0 = IDR, bit1 = CSD (SPS/PPS). Returns 0 on success. */
uint32_t s2RelaySubmitH264(uint16_t flags, uint16_t width, uint16_t height,
                           const void* data, size_t size);

/* CMD 4: Pulls the latest 1080p NV12 frame from 003a into plain Heap out_buf.
 * Returns 0 on success, or MAKERESULT(Module_Libnx, LibnxError_NotInitialized) on viewer disconnect. */
uint32_t s2RelayPullNv12(uint32_t last_seq, void* out_buf, size_t out_buf_size,
                         S2PullNv12Reply* out_reply);

/* CMD 5: Leases 003a-owned TransferMemory (32 MiB work + 10 MiB 3-slot NV12 pool). */
uint32_t s2RelayAcquireTmem(S2RelayTmemOut* out_info, uint32_t* out_work_h, uint32_t* out_pool_h);

/* CMD 6: Waits for next fresh NV12 frame and writes it zero-copy into leased pool[target_slot]. */
uint32_t s2RelayWaitSlot(uint32_t last_seq, uint32_t target_slot, S2PullNv12Reply* out_reply);

/* CMD 7: Releases leased TransferMemory back to 003a (call only after 0081 unmaps & local handles closed). */
uint32_t s2RelayReleaseTmem(void);

typedef struct {
    uint32_t bitrate_bps;
    uint32_t cfg_gen;
} S2RelayConfigOut;

/* CMD 8: Reads live H.264 encoder config (bitrate_bps + cfg_gen) from 003a. */
uint32_t s2RelayGetConfig(S2RelayConfigOut* out_cfg);

#ifdef __cplusplus
}
#endif
