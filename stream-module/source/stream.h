// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stdatomic.h>
#include <switch.h>
#include <kaihen/plugin.h>

#define H264_RING_SLOTS        8
#define H264_MAX_PKT_SIZE      0x80000u   // 512 KB max single H.264 packet
#define H264_SPS_CACHE_MAX     512u       // cached SPS/PPS Annex-B bytes

#define STREAM_PORT            8080
#define AUDIO_STREAM_PORT      8081

#define STREAM_DEFAULT_WIDTH   1920u
#define STREAM_DEFAULT_HEIGHT  1080u
#define STREAM_DEFAULT_FPS     60u
#define STREAM_DEFAULT_BITRATE 12000000u  // 12 Mbps
#define STREAM_MIN_BITRATE     1000000u   // 1 Mbps
#define STREAM_MAX_BITRATE     25000000u  // 25 Mbps

#define STREAM_LOG_DIR         "sdmc:/switch/OunceDVR/logs"
#define STREAM_LOG_PATH        STREAM_LOG_DIR "/streamer.log"
#define STREAM_CFG_PATH        "sdmc:/switch/OunceDVR/streamer.cfg"

// Wire protocol magic numbers (little-endian)
#define STREAM_H264_MAGIC      0x53573248u // "SW2H" (switch --> client H.264 Annex-B packet)
#define STREAM_KEEP_MAGIC      0x5357324Bu // "SW2K" (switch --> client 0-byte keepalive)
#define STREAM_CTRL_MAGIC      0x53573243u // "SW2C" (client --> switch 16-byte config control)
#define AUDIO_STREAM_MAGIC     0x53573241u // "SW2A" (switch --> client 48kHz stereo PCM)

#define AUDIO_CHANNELS         2
#define AUDIO_SAMPLE_RATE      48000
#define AUDIO_BYTES_PER_SAMPLE 2
#define AUDIO_FRAME_BYTES      (AUDIO_CHANNELS * AUDIO_BYTES_PER_SAMPLE)
#define AUDIO_MAX_PKT_FRAMES   1920       // 40 ms max per packet (7680 bytes)

// status flags packed into StreamStatus.flags
#define STATUS_FLAG_RUNNING                (1u << 0) // hook actively encoding/pushing H.264
#define STATUS_FLAG_STREAMING_ENABLED      (1u << 1)
#define STATUS_FLAG_CLIENT_CONNECTED       (1u << 2)
#define STATUS_FLAG_NET_LISTENING          (1u << 3)
#define STATUS_FLAG_AUDIO_LISTENING        (1u << 4)
#define STATUS_FLAG_AUDIO_ENABLED          (1u << 5)
#define STATUS_FLAG_AUDIO_CLIENT_CONNECTED (1u << 6)
#define STATUS_FLAG_HOOK_CONNECTED         (1u << 7) // hooked game opened IPC recently

// plugin IPC command IDs
#define STREAM_CMD_GET_STATUS          0u
#define STREAM_CMD_STOP_PLUGIN         2u
#define STREAM_CMD_TOGGLE_STREAMING    3u
#define STREAM_CMD_TOGGLE_AUDIO        4u
#define STREAM_CMD_HOOK_GET_CONFIG     10u
#define STREAM_CMD_HOOK_PUSH_PACKET    11u
#define STREAM_CMD_HOOK_SET_STATUS     12u
#define STREAM_CMD_HOOK_LOG            13u

// hook state reported via STREAM_CMD_HOOK_SET_STATUS
#define HOOK_STATE_IDLE                0u
#define HOOK_STATE_STARTING            1u
#define HOOK_STATE_ENCODING            2u
#define HOOK_STATE_ERROR               3u

// packet flags passed via HookPacketMeta.flags
#define H264_PKT_FLAG_CONFIG           (1u << 0) // SPS/PPS codec config (OMX_BUFFERFLAG_CODECCONFIG)
#define H264_PKT_FLAG_KEYFRAME         (1u << 1) // IDR frame (OMX_BUFFERFLAG_SYNCFRAME)

// status struct returned by Cmd 0 (must fit in <= 64 bytes for scalar replies)
typedef struct {
    u32 flags;
    u32 enc_fps_x100;
    Result last_hook_rc;
    u32 net_fps_x100;
    u64 frames_captured;
    u64 last_frame_size;
    u32 target_bitrate_kbps;
    Result audio_last_rc;
    u16 active_width;
    u16 active_height;
    u16 stream_port;
    u16 audio_port;
    u8  hook_state;
    u8  reserved[3];
    u32 config_gen;
} StreamStatus;

_Static_assert(sizeof(StreamStatus) <= KAIHEN_PLUGIN_MESSAGE_SIZE, "StreamStatus must fit in 64-byte scalar reply");

// config struct returned to subsdk by Cmd 10 (HookGetConfig) and Cmd 11 (HookPushPacket)
typedef struct {
    u32 active;      // 1 = viewer connected & streaming enabled --> encode now; 0 = standby
    u32 config_gen;  // incremented whenever client changes resolution/bitrate or requests restart
    u16 width;       // 1280 or 1920
    u16 height;      // 720 or 1080
    u32 fps;         // 60
    u32 bitrate_bps; // 1,000,000 .. 25,000,000
    u32 viewer_gen;  // incremented on each new client viewer connection
} HookEncoderConfig;

_Static_assert(sizeof(HookEncoderConfig) == 24, "HookEncoderConfig layout");

// scalar input to Cmd 11 (HookPushPacket) alongside 1 HipcMapAlias send buffer
typedef struct {
    u32 flags;       // H264_PKT_FLAG_*
    u32 payload_size;
    u16 width;
    u16 height;
    u32 config_gen;  // generation this packet was encoded under (drops stale packets on reconfig)
    u64 pts_us;
} HookPacketMeta;

_Static_assert(sizeof(HookPacketMeta) == 24, "HookPacketMeta layout");

// scalar input to Cmd 12 (HookSetStatus)
typedef struct {
    u32 state;       // HOOK_STATE_*
    Result last_rc;
    u16 width;
    u16 height;
    u32 reserved;
} HookStatusReport;

_Static_assert(sizeof(HookStatusReport) == 16, "HookStatusReport layout");

// client -> switch live control packet on TCP video socket (16 bytes)
typedef struct __attribute__((packed)) {
    u32 magic;       // STREAM_CTRL_MAGIC ("SW2C")
    u16 width;       // 1280 or 1920
    u16 height;      // 720 or 1080
    u32 bitrate_bps; // clamped to [STREAM_MIN_BITRATE, STREAM_MAX_BITRATE]
    u32 flags;       // bit 0: force encoder restart / keyframe
} TcpControlPacket;

_Static_assert(sizeof(TcpControlPacket) == 16, "TcpControlPacket layout");

typedef struct {
    Service dmg_sess;
    Service smx_mgr;
    Service smx_sess;
    Service smx_stream;
    Event   ev;
    bool    has_ev;
    bool    started;
    u32     stream_id;
    u32     ring_frames;
    u32     ring_slots;
    u8*     ring_base;
    size_t  ring_size;
} AudioCaptureSession;

typedef struct {
    bool streaming_enabled;
    bool audio_enabled;
    u16  video_port;
    u16  audio_port;
} StreamConfig;

typedef struct {
    u8* raw;         // 8-byte header prefix + H264_MAX_PKT_SIZE payload
    u8* payload;     // raw + 8
    u32 size;
    u32 flags;
    u32 config_gen;
    u16 width;
    u16 height;
} H264RingSlot;

typedef struct {
    Handle exit_write;

    // H.264 FIFO packet ring (producer = IPC worker thread from subsdk9, consumer = TCP net thread)
    Mutex   pkt_mutex;
    CondVar pkt_cv;
    H264RingSlot ring[H264_RING_SLOTS];
    u32 ring_head;      // consumer read index (0..H264_RING_SLOTS-1)
    u32 ring_tail;      // producer write index (0..H264_RING_SLOTS-1)
    u32 ring_count;     // queued packets
    bool ring_overflow; // set if producer had to drop; consumer waits for next IDR

    // cached SPS/PPS Annex-B parameter sets for instant decoder sync on IDR
    u8  sps_pps_buf[H264_SPS_CACHE_MAX];
    u32 sps_pps_size;
    u32 sps_pps_gen;

    // target encoder configuration (controlled live by client)
    atomic_uint_fast32_t target_width;
    atomic_uint_fast32_t target_height;
    atomic_uint_fast32_t target_bitrate_bps;
    atomic_uint_fast32_t config_gen;
    atomic_uint_fast32_t viewer_gen;

    // Network sockets & ports
    int listen_fd;
    int audio_listen_fd;
    u16 video_port;
    u16 audio_port;

    // lifecycle & status flags
    atomic_bool stop_requested;
    atomic_bool streaming_enabled;
    atomic_bool client_connected;
    atomic_bool net_listening;
    atomic_bool audio_enabled;
    atomic_bool audio_listening;
    atomic_bool audio_client_connected;
    atomic_bool nifm_inited;

    // hook telemetry
    atomic_uint_fast32_t hook_state;
    atomic_uint_fast32_t last_hook_rc;
    atomic_uint_fast32_t active_width;
    atomic_uint_fast32_t active_height;
    atomic_uint_fast64_t hook_last_seen_tick;
    atomic_uint_fast64_t hook_last_pkt_tick;

    // performance counters
    atomic_uint_fast32_t audio_last_rc;
    atomic_uint_fast32_t enc_fps_x100;
    atomic_uint_fast32_t net_fps_x100;
    atomic_uint_fast64_t frames_captured;
    atomic_uint_fast64_t last_frame_size;

    // enc FPS sliding window (accessed only by IPC worker thread)
    u64 enc_window_frames;
    u64 enc_window_start_tick;
} StreamContext;

// custom CMIF server (supports both 64-byte scalar commands and HipcMapAlias send buffers)
typedef struct {
    Handle control_session;
    Handle stop_write;
    Handle stop_read;
    Handle wake_write;
    Handle wake_read;
    Thread worker_thread;
    Thread control_thread;
    Mutex  sessions_lock;
    Handle sessions[KAIHEN_PLUGIN_MAX_SESSIONS];
    StreamContext* ctx;
    bool started;
} StreamIpcServer;

void stream_ensure_log_dir(void);
void stream_write_log(const char* msg);
void stream_config_defaults(StreamConfig* cfg);
void stream_config_load(StreamConfig* cfg, bool sd_mounted);

Result stream_ipc_start(StreamIpcServer* srv, Handle control_session, StreamContext* ctx);
void   stream_ipc_stop(StreamIpcServer* srv);

void network_thread_func(void* arg);
void audio_thread_func(void* arg);

Result audio_capture_open(AudioCaptureSession* s);
void   audio_capture_close(AudioCaptureSession* s);
size_t audio_capture_read_pcm(AudioCaptureSession* s, u8* out_pcm, u32 max_frames, bool* out_error);
