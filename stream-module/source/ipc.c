// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "stream.h"

#define KERNEL_RESULT_SESSION_CLOSED 0xF601u

static void fill_hook_config(StreamContext* ctx, HookEncoderConfig* out) {
    bool active = !atomic_load(&ctx->stop_requested) &&
                  atomic_load(&ctx->streaming_enabled) &&
                  atomic_load(&ctx->client_connected);
    out->active      = active ? 1u : 0u;
    out->config_gen  = (u32)atomic_load(&ctx->config_gen);
    out->width       = (u16)atomic_load(&ctx->target_width);
    out->height      = (u16)atomic_load(&ctx->target_height);
    out->fps         = STREAM_DEFAULT_FPS;
    out->bitrate_bps = (u32)atomic_load(&ctx->target_bitrate_bps);
    out->viewer_gen  = (u32)atomic_load(&ctx->viewer_gen);
}

static void classify_annexb_nals(const u8* buf, size_t len, bool* out_sps, bool* out_idr, bool* out_vcl) {
    bool has_sps = false;
    bool has_idr = false;
    bool has_vcl = false;

    size_t i = 0;
    while (i + 3 < len) {
        size_t sc_len = 0;
        if (buf[i] == 0 && buf[i + 1] == 0) {
            if (buf[i + 2] == 1) {
                sc_len = 3;
            } else if (i + 4 < len && buf[i + 2] == 0 && buf[i + 3] == 1) {
                sc_len = 4;
            }
        }
        if (sc_len > 0) {
            u8 nal_type = buf[i + sc_len] & 0x1Fu;
            if (nal_type == 7u || nal_type == 8u) {
                has_sps = true;
            } else if (nal_type == 5u) {
                has_idr = true;
                has_vcl = true;
            } else if (nal_type == 1u) {
                has_vcl = true;
            }
            i += sc_len + 1;
        } else {
            i++;
        }
    }

    *out_sps = has_sps;
    *out_idr = has_idr;
    *out_vcl = has_vcl;
}

static Result handle_ipc_command(
    StreamContext* ctx,
    u32 command_id,
    const u8* in_data,
    size_t in_size,
    const u8* send_buf,
    size_t send_buf_size,
    u8* out_data,
    size_t* out_size
) {
    *out_size = 0;

    if (command_id == STREAM_CMD_GET_STATUS) {
        u64 now_tick = armGetSystemTick();
        u64 last_seen = atomic_load(&ctx->hook_last_seen_tick);
        u64 last_pkt  = atomic_load(&ctx->hook_last_pkt_tick);

        bool hook_connected = (last_seen != 0) && (armTicksToNs(now_tick - last_seen) < 3000000000ULL);
        bool hook_running   = (last_pkt  != 0) && (armTicksToNs(now_tick - last_pkt)  < 2000000000ULL);

        u32 flags = 0;
        if (hook_running)                              flags |= STATUS_FLAG_RUNNING;
        if (atomic_load(&ctx->streaming_enabled))      flags |= STATUS_FLAG_STREAMING_ENABLED;
        if (atomic_load(&ctx->client_connected))       flags |= STATUS_FLAG_CLIENT_CONNECTED;
        if (atomic_load(&ctx->net_listening))          flags |= STATUS_FLAG_NET_LISTENING;
        if (atomic_load(&ctx->audio_listening))        flags |= STATUS_FLAG_AUDIO_LISTENING;
        if (atomic_load(&ctx->audio_enabled))          flags |= STATUS_FLAG_AUDIO_ENABLED;
        if (atomic_load(&ctx->audio_client_connected)) flags |= STATUS_FLAG_AUDIO_CLIENT_CONNECTED;
        if (hook_connected)                            flags |= STATUS_FLAG_HOOK_CONNECTED;

        StreamStatus st = {
            .flags               = flags,
            .enc_fps_x100        = hook_running ? (u32)atomic_load(&ctx->enc_fps_x100) : 0u,
            .last_hook_rc        = (Result)atomic_load(&ctx->last_hook_rc),
            .net_fps_x100        = (u32)atomic_load(&ctx->net_fps_x100),
            .frames_captured     = atomic_load(&ctx->frames_captured),
            .last_frame_size     = atomic_load(&ctx->last_frame_size),
            .target_bitrate_kbps = (u32)(atomic_load(&ctx->target_bitrate_bps) / 1000u),
            .audio_last_rc       = (Result)atomic_load(&ctx->audio_last_rc),
            .active_width        = (u16)(hook_running ? atomic_load(&ctx->active_width) : atomic_load(&ctx->target_width)),
            .active_height       = (u16)(hook_running ? atomic_load(&ctx->active_height) : atomic_load(&ctx->target_height)),
            .stream_port         = ctx->video_port,
            .audio_port          = ctx->audio_port,
            .hook_state          = hook_connected ? (u8)atomic_load(&ctx->hook_state) : (u8)HOOK_STATE_IDLE,
            .reserved            = { 0, 0, 0 },
            .config_gen          = (u32)atomic_load(&ctx->config_gen),
        };
        memcpy(out_data, &st, sizeof(st));
        *out_size = sizeof(st);
        return 0;
    }

    if (command_id == STREAM_CMD_STOP_PLUGIN) {
        atomic_store(&ctx->stop_requested, true);
        if (ctx->listen_fd >= 0) {
            close(ctx->listen_fd);
            ctx->listen_fd = -1;
        }
        if (ctx->audio_listen_fd >= 0) {
            close(ctx->audio_listen_fd);
            ctx->audio_listen_fd = -1;
        }
        mutexLock(&ctx->pkt_mutex);
        condvarWakeAll(&ctx->pkt_cv);
        mutexUnlock(&ctx->pkt_mutex);
        return svcSignalEvent(ctx->exit_write);
    }

    if (command_id == STREAM_CMD_TOGGLE_STREAMING) {
        bool cur = atomic_load(&ctx->streaming_enabled);
        atomic_store(&ctx->streaming_enabled, !cur);
        mutexLock(&ctx->pkt_mutex);
        condvarWakeAll(&ctx->pkt_cv);
        mutexUnlock(&ctx->pkt_mutex);
        return 0;
    }

    if (command_id == STREAM_CMD_TOGGLE_AUDIO) {
        bool cur = atomic_load(&ctx->audio_enabled);
        atomic_store(&ctx->audio_enabled, !cur);
        return 0;
    }

    if (command_id == STREAM_CMD_HOOK_GET_CONFIG) {
        atomic_store(&ctx->hook_last_seen_tick, armGetSystemTick());
        HookEncoderConfig cfg = {0};
        fill_hook_config(ctx, &cfg);
        memcpy(out_data, &cfg, sizeof(cfg));
        *out_size = sizeof(cfg);
        return 0;
    }

    if (command_id == STREAM_CMD_HOOK_LOG) {
        if (in_size > 0) {
            char line[80];
            size_t n = in_size;
            if (n > 63u) n = 63u;
            memcpy(line, "[Hook] ", 7u);
            memcpy(line + 7u, in_data, n);
            line[7u + n] = '\0';
            stream_write_log(line);
        }
        return 0;
    }

    if (command_id == STREAM_CMD_HOOK_SET_STATUS) {
        if (in_size < sizeof(HookStatusReport)) {
            return MAKERESULT(Module_Libnx, LibnxError_BadInput);
        }
        HookStatusReport rep = {0};
        memcpy(&rep, in_data, sizeof(rep));
        u32 prev_state = (u32)atomic_load(&ctx->hook_state);
        Result prev_rc = (Result)atomic_load(&ctx->last_hook_rc);
        atomic_store(&ctx->hook_last_seen_tick, armGetSystemTick());
        atomic_store(&ctx->hook_state, rep.state);
        atomic_store(&ctx->last_hook_rc, rep.last_rc);
        if (rep.width > 0 && rep.height > 0) {
            atomic_store(&ctx->active_width, rep.width);
            atomic_store(&ctx->active_height, rep.height);
        }
        if (rep.state != prev_state || rep.last_rc != prev_rc) {
            char msg[144];
            snprintf(msg, sizeof(msg), "[Hook] state=%u rc=0x%x (%ux%u)",
                     (unsigned)rep.state, (unsigned)rep.last_rc,
                     (unsigned)rep.width, (unsigned)rep.height);
            stream_write_log(msg);
        }
        return 0;
    }

    if (command_id == STREAM_CMD_HOOK_PUSH_PACKET) {
        if (in_size < sizeof(HookPacketMeta)) {
            return MAKERESULT(Module_Libnx, LibnxError_BadInput);
        }
        HookPacketMeta meta = {0};
        memcpy(&meta, in_data, sizeof(meta));

        u64 now_tick = armGetSystemTick();
        atomic_store(&ctx->hook_last_seen_tick, now_tick);

        // always return latest HookEncoderConfig so the hook sees live res/bitrate/stop changes immediately
        HookEncoderConfig cfg = {0};
        fill_hook_config(ctx, &cfg);
        memcpy(out_data, &cfg, sizeof(cfg));
        *out_size = sizeof(cfg);

        u32 pkt_size = meta.payload_size;
        if (!send_buf || pkt_size == 0 || pkt_size > send_buf_size || pkt_size > H264_MAX_PKT_SIZE) {
            return 0;
        }

        // ignore stale packets encoded under an older config generation
        if (meta.config_gen != cfg.config_gen || !cfg.active) {
            return 0;
        }

        bool has_sps = false, has_idr = false, has_vcl = false;
        classify_annexb_nals(send_buf, pkt_size, &has_sps, &has_idr, &has_vcl);

        u32 flags = meta.flags;
        if (has_sps && !has_vcl) flags |= H264_PKT_FLAG_CONFIG;
        if (has_idr)             flags |= H264_PKT_FLAG_KEYFRAME;

        mutexLock(&ctx->pkt_mutex);

        // cache SPS/PPS Annex-B parameter sets for instant sync when a viewer joins or recovers
        if ((flags & H264_PKT_FLAG_CONFIG) && pkt_size <= H264_SPS_CACHE_MAX) {
            memcpy(ctx->sps_pps_buf, send_buf, pkt_size);
            ctx->sps_pps_size = pkt_size;
            ctx->sps_pps_gen  = meta.config_gen;
        }

        if (ctx->ring_count >= H264_RING_SLOTS) {
            // ring full (network stall): flush stale queued frames and require IDR resync
            ctx->ring_head = 0;
            ctx->ring_tail = 0;
            ctx->ring_count = 0;
            ctx->ring_overflow = true;
        }

        H264RingSlot* slot = &ctx->ring[ctx->ring_tail];
        memcpy(slot->payload, send_buf, pkt_size);
        slot->size       = pkt_size;
        slot->flags      = flags;
        slot->config_gen = meta.config_gen;
        slot->width      = meta.width;
        slot->height     = meta.height;

        ctx->ring_tail = (ctx->ring_tail + 1u) % H264_RING_SLOTS;
        ctx->ring_count++;
        condvarWakeAll(&ctx->pkt_cv);
        mutexUnlock(&ctx->pkt_mutex);

        atomic_store(&ctx->hook_last_pkt_tick, now_tick);
        atomic_store(&ctx->hook_state, HOOK_STATE_ENCODING);
        atomic_store(&ctx->last_hook_rc, 0);
        if (meta.width > 0 && meta.height > 0) {
            atomic_store(&ctx->active_width, meta.width);
            atomic_store(&ctx->active_height, meta.height);
        }
        atomic_store(&ctx->last_frame_size, pkt_size);

        if (has_vcl) {
            atomic_fetch_add(&ctx->frames_captured, 1);
            if (ctx->enc_window_start_tick == 0) {
                ctx->enc_window_start_tick = now_tick;
                ctx->enc_window_frames = 0;
            }
            ctx->enc_window_frames++;
            u64 elapsed_ns = armTicksToNs(now_tick - ctx->enc_window_start_tick);
            if (elapsed_ns >= 1000000000ULL) {
                double fps = ((double)ctx->enc_window_frames * 1000000000.0) / (double)elapsed_ns;
                atomic_store(&ctx->enc_fps_x100, (u32)(fps * 100.0));
                ctx->enc_window_frames = 0;
                ctx->enc_window_start_tick = now_tick;
            }
        }

        return 0;
    }

    return MAKERESULT(Module_Libnx, LibnxError_BadInput);
}

static void remove_session_locked(StreamIpcServer* srv, Handle h) {
    for (int i = 0; i < KAIHEN_PLUGIN_MAX_SESSIONS; i++) {
        if (srv->sessions[i] == h) {
            srv->sessions[i] = INVALID_HANDLE;
            break;
        }
    }
}

static void control_thread_func(void* arg) {
    StreamIpcServer* srv = (StreamIpcServer*)arg;
    Handle handles[2] = { srv->stop_read, srv->control_session };

    for (;;) {
        s32 idx = -1;
        Result rc = svcReplyAndReceive(&idx, handles, 2, INVALID_HANDLE, UINT64_MAX);
        if (R_FAILED(rc)) {
            if (rc == KERNEL_RESULT_SESSION_CLOSED) {
                break;
            }
            continue;
        }
        if (idx == 0) {
            break;
        }
        if (idx != 1) {
            continue;
        }

        u8* tls = (u8*)armGetTls();
        HipcParsedRequest req = hipcParseRequest(tls);
        if (req.meta.type == CmifCommandType_Close) {
            break;
        }

        Result reply_rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
        Handle client_h = INVALID_HANDLE;

        if ((req.meta.type == CmifCommandType_Request || req.meta.type == CmifCommandType_LegacyRequest) &&
            req.data.data_words != NULL) {
            CmifInHeader* hdr = (CmifInHeader*)cmifGetAlignedDataStart(req.data.data_words, tls);
            if (hdr->magic == CMIF_IN_HEADER_MAGIC &&
                hdr->command_id == HEN_PLUGIN_CONTROL_CREATE_SESSION) {
                mutexLock(&srv->sessions_lock);
                int free_slot = -1;
                for (int i = 0; i < KAIHEN_PLUGIN_MAX_SESSIONS; i++) {
                    if (srv->sessions[i] == INVALID_HANDLE) {
                        free_slot = i;
                        break;
                    }
                }
                if (free_slot >= 0) {
                    Handle server_h = INVALID_HANDLE;
                    reply_rc = svcCreateSession(&server_h, &client_h, false, 0);
                    if (R_SUCCEEDED(reply_rc)) {
                        srv->sessions[free_slot] = server_h;
                    }
                } else {
                    reply_rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
                }
                mutexUnlock(&srv->sessions_lock);

                if (R_SUCCEEDED(reply_rc)) {
                    svcSignalEvent(srv->wake_write);
                }
            }
        }

        // write CMIF reply with optional copied client session handle
        HipcRequest resp = hipcMakeRequestInline(tls,
            .type             = 0,
            .num_data_words   = (16 + sizeof(CmifOutHeader)) / 4,
            .num_copy_handles = (R_SUCCEEDED(reply_rc) && client_h != INVALID_HANDLE) ? 1 : 0,
        );
        if (R_SUCCEEDED(reply_rc) && client_h != INVALID_HANDLE) {
            resp.copy_handles[0] = client_h;
        }
        CmifOutHeader* out_hdr = (CmifOutHeader*)cmifGetAlignedDataStart(resp.data_words, tls);
        *out_hdr = (CmifOutHeader){
            .magic   = CMIF_OUT_HEADER_MAGIC,
            .version = 0,
            .result  = reply_rc,
            .token   = 0,
        };

        s32 dummy_idx = 0;
        (void)svcReplyAndReceive(&dummy_idx, NULL, 0, srv->control_session, 0);

        if (client_h != INVALID_HANDLE) {
            svcCloseHandle(client_h);
        }
    }
}

static void worker_thread_func(void* arg) {
    StreamIpcServer* srv = (StreamIpcServer*)arg;
    Handle reply_target = INVALID_HANDLE;
    u8 out_buf[KAIHEN_PLUGIN_MESSAGE_SIZE];

    for (;;) {
        Handle handles[2 + KAIHEN_PLUGIN_MAX_SESSIONS];
        s32 count = 0;
        handles[count++] = srv->stop_read;
        handles[count++] = srv->wake_read;

        mutexLock(&srv->sessions_lock);
        for (int i = 0; i < KAIHEN_PLUGIN_MAX_SESSIONS; i++) {
            if (srv->sessions[i] != INVALID_HANDLE) {
                handles[count++] = srv->sessions[i];
            }
        }
        mutexUnlock(&srv->sessions_lock);

        s32 idx = -1;
        Result rc = svcReplyAndReceive(&idx, handles, count, reply_target, UINT64_MAX);
        if (R_FAILED(rc)) {
            if (rc == KERNEL_RESULT_SESSION_CLOSED) {
                Handle dead = (reply_target != INVALID_HANDLE)
                              ? reply_target
                              : ((idx >= 2 && idx < count) ? handles[idx] : INVALID_HANDLE);
                if (dead != INVALID_HANDLE) {
                    mutexLock(&srv->sessions_lock);
                    remove_session_locked(srv, dead);
                    mutexUnlock(&srv->sessions_lock);
                    svcCloseHandle(dead);
                }
            }
            reply_target = INVALID_HANDLE;
            continue;
        }

        reply_target = INVALID_HANDLE;

        if (idx == 0) {
            break;
        }
        if (idx == 1) {
            svcClearEvent(srv->wake_read);
            continue;
        }
        if (idx < 2 || idx >= count) {
            continue;
        }

        Handle sess = handles[idx];
        u8* tls = (u8*)armGetTls();
        HipcParsedRequest req = hipcParseRequest(tls);

        if (req.meta.type == CmifCommandType_Close) {
            mutexLock(&srv->sessions_lock);
            remove_session_locked(srv, sess);
            mutexUnlock(&srv->sessions_lock);
            svcCloseHandle(sess);
            continue;
        }

        Result cmd_rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
        size_t out_size = 0;

        if ((req.meta.type == CmifCommandType_Request || req.meta.type == CmifCommandType_LegacyRequest) &&
            req.data.data_words != NULL) {
            u8* data_start = (u8*)cmifGetAlignedDataStart(req.data.data_words, tls);
            u8* data_end   = (u8*)(req.data.data_words + req.meta.num_data_words);
            size_t avail   = (data_end > data_start) ? (size_t)(data_end - data_start) : 0;

            if (avail >= sizeof(CmifInHeader)) {
                CmifInHeader hdr = {0};
                memcpy(&hdr, data_start, sizeof(hdr));
                if (hdr.magic == CMIF_IN_HEADER_MAGIC) {
                    const u8* in_payload = data_start + sizeof(CmifInHeader);
                    size_t in_size       = avail - sizeof(CmifInHeader);

                    const u8* send_buf = NULL;
                    size_t send_buf_sz = 0;
                    if (req.meta.num_send_buffers >= 1 && req.data.send_buffers != NULL) {
                        send_buf    = (const u8*)hipcGetBufferAddress(&req.data.send_buffers[0]);
                        send_buf_sz = hipcGetBufferSize(&req.data.send_buffers[0]);
                    }

                    memset(out_buf, 0, sizeof(out_buf));
                    cmd_rc = handle_ipc_command(srv->ctx, hdr.command_id,
                                                in_payload, in_size,
                                                send_buf, send_buf_sz,
                                                out_buf, &out_size);
                    if (out_size > KAIHEN_PLUGIN_MESSAGE_SIZE) {
                        out_size = KAIHEN_PLUGIN_MESSAGE_SIZE;
                    }
                }
            }
        }

        u32 actual = 16u + (u32)sizeof(CmifOutHeader) + (u32)(R_SUCCEEDED(cmd_rc) ? out_size : 0u);
        HipcRequest resp = hipcMakeRequestInline(tls,
            .type           = 0,
            .num_data_words = (actual + 3u) / 4u,
        );
        CmifOutHeader* out_hdr = (CmifOutHeader*)cmifGetAlignedDataStart(resp.data_words, tls);
        *out_hdr = (CmifOutHeader){
            .magic   = CMIF_OUT_HEADER_MAGIC,
            .version = 0,
            .result  = cmd_rc,
            .token   = 0,
        };
        if (R_SUCCEEDED(cmd_rc) && out_size > 0) {
            memcpy(out_hdr + 1, out_buf, out_size);
        }

        reply_target = sess;
    }

    // close any remaining client sessions on shutdown
    mutexLock(&srv->sessions_lock);
    for (int i = 0; i < KAIHEN_PLUGIN_MAX_SESSIONS; i++) {
        if (srv->sessions[i] != INVALID_HANDLE) {
            svcCloseHandle(srv->sessions[i]);
            srv->sessions[i] = INVALID_HANDLE;
        }
    }
    mutexUnlock(&srv->sessions_lock);
}

Result stream_ipc_start(StreamIpcServer* srv, Handle control_session, StreamContext* ctx) {
    memset(srv, 0, sizeof(*srv));
    srv->control_session = control_session;
    srv->stop_write      = INVALID_HANDLE;
    srv->stop_read       = INVALID_HANDLE;
    srv->wake_write      = INVALID_HANDLE;
    srv->wake_read       = INVALID_HANDLE;
    srv->ctx             = ctx;
    mutexInit(&srv->sessions_lock);
    for (int i = 0; i < KAIHEN_PLUGIN_MAX_SESSIONS; i++) {
        srv->sessions[i] = INVALID_HANDLE;
    }

    Result rc = svcCreateEvent(&srv->stop_write, &srv->stop_read);
    if (R_FAILED(rc)) goto fail;

    rc = svcCreateEvent(&srv->wake_write, &srv->wake_read);
    if (R_FAILED(rc)) goto fail;

    rc = threadCreate(&srv->worker_thread, worker_thread_func, srv, NULL, 0x10000, 0x26, -2);
    if (R_FAILED(rc)) {
        rc = threadCreate(&srv->worker_thread, worker_thread_func, srv, NULL, 0x10000, 0x2C, -2);
    }
    if (R_FAILED(rc)) goto fail;

    rc = threadCreate(&srv->control_thread, control_thread_func, srv, NULL, 0x8000, 0x2C, -2);
    if (R_FAILED(rc)) {
        threadClose(&srv->worker_thread);
        goto fail;
    }

    rc = threadStart(&srv->worker_thread);
    if (R_FAILED(rc)) {
        threadClose(&srv->control_thread);
        threadClose(&srv->worker_thread);
        goto fail;
    }

    rc = threadStart(&srv->control_thread);
    if (R_FAILED(rc)) {
        svcSignalEvent(srv->stop_write);
        threadWaitForExit(&srv->worker_thread);
        threadClose(&srv->worker_thread);
        threadClose(&srv->control_thread);
        goto fail;
    }

    srv->started = true;
    return 0;

fail:
    if (srv->wake_read  != INVALID_HANDLE) svcCloseHandle(srv->wake_read);
    if (srv->wake_write != INVALID_HANDLE) svcCloseHandle(srv->wake_write);
    if (srv->stop_read  != INVALID_HANDLE) svcCloseHandle(srv->stop_read);
    if (srv->stop_write != INVALID_HANDLE) svcCloseHandle(srv->stop_write);
    srv->wake_read = srv->wake_write = srv->stop_read = srv->stop_write = INVALID_HANDLE;
    return rc;
}

void stream_ipc_stop(StreamIpcServer* srv) {
    if (!srv->started) return;

    svcSignalEvent(srv->stop_write);
    threadWaitForExit(&srv->control_thread);
    threadClose(&srv->control_thread);
    threadWaitForExit(&srv->worker_thread);
    threadClose(&srv->worker_thread);

    if (srv->wake_read  != INVALID_HANDLE) svcCloseHandle(srv->wake_read);
    if (srv->wake_write != INVALID_HANDLE) svcCloseHandle(srv->wake_write);
    if (srv->stop_read  != INVALID_HANDLE) svcCloseHandle(srv->stop_read);
    if (srv->stop_write != INVALID_HANDLE) svcCloseHandle(srv->stop_write);
    srv->wake_read = srv->wake_write = srv->stop_read = srv->stop_write = INVALID_HANDLE;
    srv->started = false;
}
