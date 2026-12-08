// SPDX-License-Identifier: MIT
#include "s2_relay_ipc.h"
#include <switch.h>
#include <string.h>

extern void* exlGetRoService(void);

#define KAIHEN_RO_CMD_GET_HOMEBREW_SESSION  65004u /* KaihenRoCommand_GetHomebrewSession */
#define HEN_HOMEBREW_CMD_OPEN_PLUGIN        22u    /* HenHomebrewCommand_OpenPlugin */
#define S2_RELAY_CMD_POLL_VIEWER            1u
#define S2_RELAY_CMD_SUBMIT_H264            2u

typedef struct {
    char name[64]; /* HEN_PLUGIN_NAME_SIZE = 64 */
} S2HenPluginName;

typedef struct {
    uint16_t flags;
    uint16_t width;
    uint16_t height;
    uint16_t reserved;
} S2RelayH264In;

static Service g_relay_srv = {0};

uint32_t s2RelayOpen(void) {
    if (serviceIsActive(&g_relay_srv)) return 0u;

    Service* ro = (Service*)exlGetRoService();
    if (!ro) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    /* Open HEN homebrew session via ldr:ro */
    Handle hen_h = INVALID_HANDLE;
    const u64 pid_placeholder = 0;
    Result rc = serviceDispatchIn(ro, KAIHEN_RO_CMD_GET_HOMEBREW_SESSION, pid_placeholder,
        .in_send_pid = true,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &hen_h,
    );
    if (R_FAILED(rc) || hen_h == INVALID_HANDLE) {
        return R_FAILED(rc) ? (uint32_t)rc : MAKERESULT(Module_Libnx, LibnxError_NotFound);
    }

    Service hen;
    serviceCreate(&hen, hen_h);

    /* Open session to 003a published plugin "OunceDVR" */
    S2HenPluginName pname;
    memset(&pname, 0, sizeof(pname));
    memcpy(pname.name, "OunceDVR", 12);

    Handle plug_h = INVALID_HANDLE;
    rc = serviceDispatchIn(&hen, HEN_HOMEBREW_CMD_OPEN_PLUGIN, pname,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &plug_h,
    );
    serviceClose(&hen);

    if (R_FAILED(rc) || plug_h == INVALID_HANDLE) {
        return R_FAILED(rc) ? (uint32_t)rc : MAKERESULT(Module_Libnx, LibnxError_NotFound);
    }

    serviceCreate(&g_relay_srv, plug_h);
    return 0u;
}

void s2RelayClose(void) {
    if (serviceIsActive(&g_relay_srv)) {
        serviceClose(&g_relay_srv);
        memset(&g_relay_srv, 0, sizeof(g_relay_srv));
    }
}

bool s2RelayIsOpen(void) {
    return serviceIsActive(&g_relay_srv);
}

uint32_t s2RelayPollViewer(uint32_t* out_active) {
    if (!out_active) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    *out_active = 0u;
    if (!serviceIsActive(&g_relay_srv)) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    u32 active = 0u;
    Result rc = serviceDispatchOut(&g_relay_srv, S2_RELAY_CMD_POLL_VIEWER, active);
    if (R_SUCCEEDED(rc)) {
        *out_active = active;
    }
    return (uint32_t)rc;
}

uint32_t s2RelaySubmitH264(uint16_t flags, uint16_t width, uint16_t height,
                           const void* data, size_t size) {
    if (!data || size == 0) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (!serviceIsActive(&g_relay_srv)) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    S2RelayH264In in_hdr;
    in_hdr.flags    = flags;
    in_hdr.width    = width;
    in_hdr.height   = height;
    in_hdr.reserved = 0u;

    Result rc = serviceDispatchIn(&g_relay_srv, S2_RELAY_CMD_SUBMIT_H264, in_hdr,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
        .buffers = { { data, size } },
    );
    return (uint32_t)rc;
}

uint32_t s2RelayPullNv12(uint32_t last_seq, void* out_buf, size_t out_buf_size,
                         S2PullNv12Reply* out_reply) {
    if (!out_reply) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    memset(out_reply, 0, sizeof(*out_reply));
    if (!out_buf || out_buf_size == 0) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (!serviceIsActive(&g_relay_srv)) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    u32 seq_in = last_seq;
    S2PullNv12Reply reply;
    memset(&reply, 0, sizeof(reply));
    Result rc = serviceDispatchInOut(&g_relay_srv, S2_RELAY_CMD_PULL_NV12, seq_in, reply,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out | SfBufferAttr_HipcMapTransferAllowsNonSecure },
        .buffers = { { out_buf, out_buf_size } },
    );
    if (R_SUCCEEDED(rc)) {
        *out_reply = reply;
    }
    return (uint32_t)rc;
}

typedef struct {
    uint32_t last_seq;
    uint32_t target_slot;
} S2RelayWaitSlotIn;

uint32_t s2RelayAcquireTmem(S2RelayTmemOut* out_info, uint32_t* out_work_h, uint32_t* out_pool_h) {
    if (!out_info || !out_work_h || !out_pool_h)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    memset(out_info, 0, sizeof(*out_info));
    *out_work_h = INVALID_HANDLE;
    *out_pool_h = INVALID_HANDLE;
    if (!serviceIsActive(&g_relay_srv))
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    Handle handles[2] = { INVALID_HANDLE, INVALID_HANDLE };
    S2RelayTmemOut info;
    memset(&info, 0, sizeof(info));
    Result rc = serviceDispatchOut(&g_relay_srv, S2_RELAY_CMD_ACQUIRE_TMEM, info,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy, SfOutHandleAttr_HipcCopy },
        .out_handles = handles,
    );
    if (R_SUCCEEDED(rc)) {
        *out_info   = info;
        *out_work_h = (uint32_t)handles[0];
        *out_pool_h = (uint32_t)handles[1];
    } else {
        if (handles[0] != INVALID_HANDLE) svcCloseHandle(handles[0]);
        if (handles[1] != INVALID_HANDLE) svcCloseHandle(handles[1]);
    }
    return (uint32_t)rc;
}

uint32_t s2RelayWaitSlot(uint32_t last_seq, uint32_t target_slot, S2PullNv12Reply* out_reply) {
    if (!out_reply) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    memset(out_reply, 0, sizeof(*out_reply));
    if (!serviceIsActive(&g_relay_srv))
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    S2RelayWaitSlotIn in = { last_seq, target_slot };
    S2PullNv12Reply reply;
    memset(&reply, 0, sizeof(reply));
    Result rc = serviceDispatchInOut(&g_relay_srv, S2_RELAY_CMD_WAIT_SLOT, in, reply);
    if (R_SUCCEEDED(rc)) {
        *out_reply = reply;
    }
    return (uint32_t)rc;
}

uint32_t s2RelayReleaseTmem(void) {
    if (!serviceIsActive(&g_relay_srv))
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    return (uint32_t)serviceDispatch(&g_relay_srv, S2_RELAY_CMD_RELEASE_TMEM);
}

uint32_t s2RelayGetConfig(S2RelayConfigOut* out_cfg) {
    if (!out_cfg) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    memset(out_cfg, 0, sizeof(*out_cfg));
    if (!serviceIsActive(&g_relay_srv))
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    S2RelayConfigOut cfg;
    memset(&cfg, 0, sizeof(cfg));
    Result rc = serviceDispatchOut(&g_relay_srv, 8u /* S2_RELAY_CMD_GET_CONFIG */, cfg);
    if (R_SUCCEEDED(rc)) {
        *out_cfg = cfg;
    }
    return (uint32_t)rc;
}
