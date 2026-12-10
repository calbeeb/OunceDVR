// SPDX-License-Identifier: MIT
// Switch 2 System Audio Capture ("ScoopVideo" via auddmg:u + audsmx:u) -> TCP :9092 ("SW2A")
// Streams raw 48 kHz 16-bit signed little-endian stereo PCM (192 KB/s) for Home + SW2 + SW1 + hbmenu.
#pragma once

#include <switch.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#define S2_AUDIO_PORT        9092u
#define S2_AUDIO_MAGIC       0x53573241u /* "SW2A" */
#define S2_AUDIO_SAMPLE_RATE 48000u
#define S2_AUDIO_CHANNELS    2u
#define S2_AUDIO_FRAME_BYTES 4u          /* 2 ch * 2 bytes (s16le) */
#define S2_AUDIO_FORMAT_Q15  2u
#define S2_AUDIO_DEV_NAME    "ScoopVideo"

typedef struct __attribute__((packed)) {
    u32 magic;        /* S2_AUDIO_MAGIC ("SW2A") */
    u32 payload_size; /* Raw interleaved 48kHz s16le stereo PCM bytes */
} S2AudioPacketHeader;
_Static_assert(sizeof(S2AudioPacketHeader) == 8, "S2AudioPacketHeader size");

typedef struct {
    u32 sample_format;
    u32 channel_count;
    u32 sample_rate;
} S2AudioFormat;
_Static_assert(sizeof(S2AudioFormat) == 12, "S2AudioFormat size");

typedef struct {
    Service dmg_sess;
    Service smx_mgr;
    Service smx_sess;
    Service smx_stream;
    Event   ev;
    bool    has_ev;
    bool    started;
    u32     stream_id;
    u8*     ring_base;
    size_t  ring_size;
    u32     ring_frames;
    u32     ring_slots;
} S2AudioSession;

static Result s2_auddmg_open_user_session(Service* mgr, Service* out_sess) {
    const struct { u32 client_type; u32 pad; u64 arg1; u64 arg2; } in = { 2, 0, 0, 0 };
    return serviceDispatchIn(mgr, 0, in,
        .in_send_pid = true,
        .out_num_objects = 1,
        .out_objects = out_sess,
    );
}

static Result s2_auddmg_set_format(Service* sess, const char* dev_name, const S2AudioFormat* fmt) {
    return serviceDispatchIn(sess, 2000, *fmt,
        .buffer_attrs = { SfBufferAttr_In | SfBufferAttr_HipcMapAlias },
        .buffers = { { dev_name, strlen(dev_name) } },
    );
}

static Result s2_auddmg_get_device_info(Service* sess, const char* dev_name, u8 out_info[0x120]) {
    memset(out_info, 0, 0x120);
    return serviceDispatch(sess, 2301,
        .buffer_attrs = {
            SfBufferAttr_Out | SfBufferAttr_HipcMapAlias,
            SfBufferAttr_In  | SfBufferAttr_HipcMapAlias,
        },
        .buffers = {
            { out_info, 0x120 },
            { dev_name, strlen(dev_name) },
        },
    );
}

static Result s2_auddmg_start_stream(Service* sess, const char* dev_name, u32 stream_id) {
    return serviceDispatchIn(sess, 2100, stream_id,
        .buffer_attrs = { SfBufferAttr_In | SfBufferAttr_HipcMapAlias },
        .buffers = { { dev_name, strlen(dev_name) } },
    );
}

static Result s2_auddmg_stop_stream(Service* sess, u32 stream_id) {
    return serviceDispatchIn(sess, 800, stream_id);
}

static Result s2_audsmx_open_user_session(Service* mgr_dom, Service* out_sess) {
    const struct { u32 mode; u32 pad; u64 arg; } in = { 1, 0, 0 };
    return serviceDispatchIn(mgr_dom, 0, in,
        .in_send_pid = true,
        .in_num_handles = 1,
        .in_handles = { CUR_PROCESS_HANDLE },
        .out_num_objects = 1,
        .out_objects = out_sess,
    );
}

static Result s2_audsmx_open_external_stream(Service* smx_sess, u32 endpoint_id, u32 mode,
                                             const char* name, void* ringbuf_va, size_t ringbuf_size,
                                             u32* out_stream_id, Service* out_stream) {
    const struct {
        u32 endpoint_id;
        u32 mode;
        u64 reserved;
        u64 ringbuf_va;
        u64 ringbuf_size;
    } in = { endpoint_id, mode, 0, (u64)(uintptr_t)ringbuf_va, (u64)ringbuf_size };
    return serviceDispatchInOut(smx_sess, 1, in, *out_stream_id,
        .in_send_pid = true,
        .buffer_attrs = { SfBufferAttr_In | SfBufferAttr_HipcMapAlias },
        .buffers = { { name, strlen(name) } },
        .out_num_objects = 1,
        .out_objects = out_stream,
    );
}

static Result s2_audsmx_stream_configure(Service* stream, const S2AudioFormat* fmt,
                                         u32 ring_frames, u32 initial_write, u32 enable_ts) {
    const struct {
        S2AudioFormat fmt;
        u32 ring_frames;
        u32 initial_write;
        u32 enable_ts;
    } in = { *fmt, ring_frames, initial_write, enable_ts };
    return serviceDispatchIn(stream, 0, in);
}

static Result s2_audsmx_stream_register_event(Service* stream, u32 ev_type, u32 thresh_frames, Event* out_ev) {
    const struct { u32 ev_type; u32 thresh_frames; } in = { ev_type, thresh_frames };
    Handle h = INVALID_HANDLE;
    Result rc = serviceDispatchIn(stream, 7, in,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &h,
    );
    if (R_SUCCEEDED(rc)) {
        eventLoadRemote(out_ev, h, true);
    }
    return rc;
}

static void s2_audio_session_close(S2AudioSession* s) {
    if (s->started) {
        s2_auddmg_stop_stream(&s->dmg_sess, s->stream_id);
        s->started = false;
    }
    if (s->has_ev) {
        serviceDispatch(&s->smx_stream, 8); /* UnregisterEvent */
        eventClose(&s->ev);
        s->has_ev = false;
    }
    if (serviceIsActive(&s->smx_stream)) {
        serviceDispatch(&s->smx_stream, 1); /* Unconfigure */
        serviceClose(&s->smx_stream);
    }
    if (serviceIsActive(&s->smx_sess)) serviceClose(&s->smx_sess);
    if (serviceIsActive(&s->smx_mgr))  serviceClose(&s->smx_mgr);
    if (serviceIsActive(&s->dmg_sess)) serviceClose(&s->dmg_sess);
    free(s->ring_base);
    s->ring_base = NULL;
    s->ring_size = 0;
}

static Result s2_audio_sm_open(Service* out_srv, const char* name) {
    memset(out_srv, 0, sizeof(*out_srv));
    Handle h = INVALID_HANDLE;
    Result rc = smGetServiceOriginal(&h, smEncodeName(name));
    if (R_SUCCEEDED(rc) && h != INVALID_HANDLE) {
        serviceCreate(out_srv, h);
        return 0;
    }
    return smGetService(out_srv, name);
}

static Result s2_audio_session_open(S2AudioSession* s) {
    memset(s, 0, sizeof(*s));

    Service dmg_mgr = {0};
    Result rc = s2_audio_sm_open(&dmg_mgr, "auddmg:u");
    if (R_FAILED(rc)) return rc;

    rc = s2_auddmg_open_user_session(&dmg_mgr, &s->dmg_sess);
    serviceClose(&dmg_mgr);
    if (R_FAILED(rc)) goto fail;

    S2AudioFormat fmt = {
        .sample_format = S2_AUDIO_FORMAT_Q15,
        .channel_count = S2_AUDIO_CHANNELS,
        .sample_rate   = S2_AUDIO_SAMPLE_RATE,
    };
    rc = s2_auddmg_set_format(&s->dmg_sess, S2_AUDIO_DEV_NAME, &fmt);
    if (R_FAILED(rc)) goto fail;

    u8 dev_info[0x120];
    rc = s2_auddmg_get_device_info(&s->dmg_sess, S2_AUDIO_DEV_NAME, dev_info);
    if (R_FAILED(rc)) goto fail;

    u64 min_dur_ns = 0;
    u32 endpoint_id = 0;
    memcpy(&min_dur_ns, dev_info + 0x110, sizeof(min_dur_ns));
    memcpy(&endpoint_id, dev_info + 0x118, sizeof(endpoint_id));

    u32 min_frames = (u32)((min_dur_ns * (u64)S2_AUDIO_SAMPLE_RATE + 999999999ULL) / 1000000000ULL);
    u32 period_frames = (min_frames > 480u) ? min_frames : 480u; /* 10 ms wakeup */
    u32 ring_frames   = period_frames * 16u;
    if (ring_frames < 9600u) ring_frames = 9600u;                /* >= 200 ms ring */
    u32 ring_slots    = ring_frames + 1u;

    size_t pcm_bytes = ((size_t)ring_slots * S2_AUDIO_FRAME_BYTES + 0x3Fu) & ~(size_t)0x3Fu;
    size_t ring_size = (0x10C0u + pcm_bytes + 0x1FFFu) & ~(size_t)0xFFFu;

    s->ring_base = (u8*)aligned_alloc(0x1000, ring_size);
    if (!s->ring_base) {
        rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        goto fail;
    }
    s->ring_size   = ring_size;
    s->ring_frames = ring_frames;
    s->ring_slots  = ring_slots;
    memset(s->ring_base, 0, ring_size);
    armDCacheFlush(s->ring_base, ring_size);

    rc = s2_audio_sm_open(&s->smx_mgr, "audsmx:u");
    if (R_FAILED(rc)) goto fail;

    rc = serviceConvertToDomain(&s->smx_mgr);
    if (R_FAILED(rc)) goto fail;

    rc = s2_audsmx_open_user_session(&s->smx_mgr, &s->smx_sess);
    if (R_FAILED(rc)) goto fail;

    const char* stream_name = "OutputRecorder-0<=2ch48kQ15<=ScoopVideo";
    rc = s2_audsmx_open_external_stream(&s->smx_sess, endpoint_id, 2u, stream_name,
                                        s->ring_base, s->ring_size, &s->stream_id, &s->smx_stream);
    if (R_FAILED(rc)) goto fail;

    memset(s->ring_base, 0, s->ring_size);
    s->ring_base[0x0000] = 1u;
    armDCacheFlush(s->ring_base, s->ring_size);

    rc = s2_audsmx_stream_configure(&s->smx_stream, &fmt, s->ring_frames, 0u, 1u);
    if (R_FAILED(rc)) goto fail;

    if (R_SUCCEEDED(s2_audsmx_stream_register_event(&s->smx_stream, 1u, period_frames, &s->ev))) {
        s->has_ev = true;
    }

    const char* full_name = "OutputRecorder-0<=2ch48kQ15<=ScoopVideo|S2Stream";
    serviceDispatch(&s->smx_stream, 12,
        .buffer_attrs = { SfBufferAttr_In | SfBufferAttr_HipcMapAlias },
        .buffers = { { full_name, strlen(full_name) } },
    );

    rc = s2_auddmg_start_stream(&s->dmg_sess, S2_AUDIO_DEV_NAME, s->stream_id);
    if (R_FAILED(rc)) goto fail;

    s->started = true;
    return 0;

fail:
    s2_audio_session_close(s);
    return rc;
}

static size_t s2_audio_read_pcm(S2AudioSession* s, u8* out_pcm, u32 max_frames,
                                bool* out_err, bool* out_idle) {
    if (out_err)  *out_err  = false;
    if (out_idle) *out_idle = false;
    if (!s->started || !s->ring_base) return 0;

    armDCacheFlush(s->ring_base + 0x1000, 0x40);
    u32 write_idx = *(volatile u32*)(s->ring_base + 0x1004);
    u8  idle_flag = *(volatile u8* )(s->ring_base + 0x1008);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    u32 read_idx  = *(volatile u32*)(s->ring_base + 0x0044);

    if (write_idx >= s->ring_slots || read_idx >= s->ring_slots) {
        if (out_err) *out_err = true;
        return 0;
    }
    if (idle_flag & 1u) {
        if (out_idle) *out_idle = true;
        return 0;
    }

    u32 avail = (write_idx >= read_idx) ? (write_idx - read_idx) : (write_idx + s->ring_slots - read_idx);
    if (avail == 0u) return 0;

    u32 take  = (avail > max_frames) ? max_frames : avail;
    u32 first = s->ring_slots - read_idx;
    if (first > take) first = take;
    u32 second = take - first;

    u8* pcm_ring = s->ring_base + 0x10C0;
    size_t copied = 0;
    if (first > 0u) {
        u8* src = pcm_ring + (size_t)read_idx * S2_AUDIO_FRAME_BYTES;
        size_t bytes = (size_t)first * S2_AUDIO_FRAME_BYTES;
        armDCacheFlush(src, bytes);
        memcpy(out_pcm, src, bytes);
        copied += bytes;
    }
    if (second > 0u) {
        size_t bytes = (size_t)second * S2_AUDIO_FRAME_BYTES;
        armDCacheFlush(pcm_ring, bytes);
        memcpy(out_pcm + copied, pcm_ring, bytes);
        copied += bytes;
    }

    read_idx += take;
    if (read_idx >= s->ring_slots) read_idx -= s->ring_slots;
    __atomic_store_n((u32*)(s->ring_base + 0x0044), read_idx, __ATOMIC_RELEASE);
    armDCacheFlush(s->ring_base + 0x0040, 0x40);
    return copied;
}
