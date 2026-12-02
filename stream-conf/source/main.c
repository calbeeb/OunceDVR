// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include "config.h"

static const char* hook_state_name(u8 st) {
    switch (st) {
        case HOOK_STATE_IDLE:     return "STANDBY";
        case HOOK_STATE_STARTING: return "STARTING";
        case HOOK_STATE_ENCODING: return "ENCODING";
        case HOOK_STATE_ERROR:    return "ERROR";
        default:                  return "UNKNOWN";
    }
}

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;

    consoleInit(NULL);

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    char ipStr[32];
    config_get_ip_str(ipStr, sizeof(ipStr));

    const char* plugin_name = "OunceDVR-module";
    Service pluginSrv = {0};
    bool connected = false;
    Result openRc = config_open_plugin(&pluginSrv, plugin_name);
    if (R_SUCCEEDED(openRc)) {
        connected = true;
    }

    char statusMsg[128] = "Ready!";
    if (!connected) {
        snprintf(statusMsg, sizeof(statusMsg), "Failed to open %s: 0x%x", plugin_name, openRc);
    }

    u64 lastPollTick = 0;
    StreamStatus st = {0};

    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 kDown = padGetButtonsDown(&pad);

        if (kDown & HidNpadButton_Plus) {
            break;
        }

        // [B] Toggle streaming on/off (Cmd 3)
        if ((kDown & HidNpadButton_B) && connected) {
            Result togRc = serviceDispatch(&pluginSrv, 3);
            if (R_SUCCEEDED(togRc)) {
                snprintf(statusMsg, sizeof(statusMsg), "Toggled streaming.");
            } else {
                snprintf(statusMsg, sizeof(statusMsg), "Toggle failed: 0x%x", togRc);
            }
        }

        // [R] Toggle audio streaming on/off (Cmd 4)
        if ((kDown & HidNpadButton_R) && connected) {
            Result audRc = serviceDispatch(&pluginSrv, 4);
            if (R_SUCCEEDED(audRc)) {
                snprintf(statusMsg, sizeof(statusMsg), "Toggled audio streaming.");
            } else {
                snprintf(statusMsg, sizeof(statusMsg), "Audio toggle failed: 0x%x", audRc);
            }
        }

        // [X] Stop & exit background plugin (Cmd 2)
        if ((kDown & HidNpadButton_X) && connected) {
            Result stopRc = serviceDispatch(&pluginSrv, 2);
            serviceClose(&pluginSrv);
            memset(&pluginSrv, 0, sizeof(pluginSrv));
            connected = false;
            memset(&st, 0, sizeof(st));
            snprintf(statusMsg, sizeof(statusMsg), "Stopped plugin (rc: 0x%x).", stopRc);
        }

        // [Y] Reconnect to background plugin
        if ((kDown & HidNpadButton_Y) && !connected) {
            openRc = config_open_plugin(&pluginSrv, plugin_name);
            if (R_SUCCEEDED(openRc)) {
                connected = true;
                snprintf(statusMsg, sizeof(statusMsg), "Reconnected to %s!", plugin_name);
            } else {
                snprintf(statusMsg, sizeof(statusMsg), "Open failed: 0x%x", openRc);
            }
        }

        // poll live telemetry (Cmd 0) every 250 ms
        u64 nowTick = armGetSystemTick();
        if (connected && armTicksToNs(nowTick - lastPollTick) >= 250000000ULL) {
            lastPollTick = nowTick;
            Result pollRc = serviceDispatchOut(&pluginSrv, 0, st);
            if (R_FAILED(pollRc)) {
                snprintf(statusMsg, sizeof(statusMsg), "Status poll error: 0x%x", pollRc);
            }
        }

        // render UI
        consoleClear();
        printf("=== OunceDVR Status ===\n\n");
        printf("Plugin IPC:  %s (open_rc: 0x%x)\n", connected ? "CONNECTED" : "DISCONNECTED", openRc);

        if (connected) {
            bool running    = (st.flags & STATUS_FLAG_RUNNING) != 0;
            bool stream_en  = (st.flags & STATUS_FLAG_STREAMING_ENABLED) != 0;
            bool tcp_conn   = (st.flags & STATUS_FLAG_CLIENT_CONNECTED) != 0;
            bool net_listen = (st.flags & STATUS_FLAG_NET_LISTENING) != 0;
            bool aud_listen = (st.flags & STATUS_FLAG_AUDIO_LISTENING) != 0;
            bool aud_en     = (st.flags & STATUS_FLAG_AUDIO_ENABLED) != 0;
            bool aud_conn   = (st.flags & STATUS_FLAG_AUDIO_CLIENT_CONNECTED) != 0;
            bool hook_conn  = (st.flags & STATUS_FLAG_HOOK_CONNECTED) != 0;

            printf("Game Hook:   %s (%s | rc: 0x%x)\n",
                   hook_conn ? "ATTACHED" : "WAITING FOR GAME",
                   running ? "H.264 LIVE" : hook_state_name(st.hook_state),
                   st.last_hook_rc);
            printf("Video Cfg:   %ux%u @ %.1f Mbps (set from PC client)\n",
                   (unsigned)(st.active_width ? st.active_width : 1920),
                   (unsigned)(st.active_height ? st.active_height : 1080),
                   (double)(st.target_bitrate_kbps ? st.target_bitrate_kbps : 12000) / 1000.0);
            printf("Live Speed:  %.2f FPS (Enc) | %.2f FPS (TCP)\n",
                   (double)st.enc_fps_x100 / 100.0,
                   (double)st.net_fps_x100 / 100.0);
            printf("Frames:      %lu | Last Pkt: %lu bytes (%.1f KB)\n",
                   st.frames_captured, st.last_frame_size, (double)st.last_frame_size / 1024.0);
            printf("TCP Video:   %s (Port %u | Viewer: %s)\n",
                   net_listen ? "LISTENING" : "OFF",
                   st.stream_port ? st.stream_port : 8080,
                   tcp_conn ? "CONNECTED" : "WAITING");
            printf("TCP Audio:   %s (Port %u %s/%s | rc: 0x%x)\n",
                   aud_en ? "ENABLED" : "PAUSED",
                   st.audio_port ? st.audio_port : 8081,
                   aud_listen ? "ON" : "OFF",
                   aud_conn ? "CONNECTED" : "WAITING",
                   st.audio_last_rc);
            printf("\nPC Client:   python ffplay-client.py %s\n", ipStr);
            printf("             python client-GUI.py\n");
            printf("Stream:      %s\n", stream_en ? "ENABLED" : "PAUSED");
        }

        printf("\n---------------------------------------\n");
        printf("Last Action: %s\n", statusMsg);
        printf("---------------------------------------\n\n");
        printf("[B] Toggle Stream\n");
        printf("[R] Toggle Audio Stream\n");
        printf("[X] Stop Background Plugin (cannot reboot without reloading kaiHEN)\n");
        printf("[Y] Reconnect to Plugin\n");
        printf("[+] Exit Config (keeps background stream running)\n");

        consoleUpdate(NULL);
    }

    if (connected) {
        serviceClose(&pluginSrv);
    }

    consoleExit(NULL);
    return 0;
}
