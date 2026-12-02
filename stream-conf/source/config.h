// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <switch.h>

#define STATUS_FLAG_RUNNING                (1u << 0)
#define STATUS_FLAG_STREAMING_ENABLED      (1u << 1)
#define STATUS_FLAG_CLIENT_CONNECTED       (1u << 2)
#define STATUS_FLAG_NET_LISTENING          (1u << 3)
#define STATUS_FLAG_AUDIO_LISTENING        (1u << 4)
#define STATUS_FLAG_AUDIO_ENABLED          (1u << 5)
#define STATUS_FLAG_AUDIO_CLIENT_CONNECTED (1u << 6)
#define STATUS_FLAG_HOOK_CONNECTED         (1u << 7)

#define HOOK_STATE_IDLE                    0u
#define HOOK_STATE_STARTING                1u
#define HOOK_STATE_ENCODING                2u
#define HOOK_STATE_ERROR                   3u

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

Result config_open_plugin(Service* out_plugin, const char* plugin_name);
void config_get_ip_str(char* out_str, size_t max_len);
