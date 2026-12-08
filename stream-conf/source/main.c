// SPDX-License-Identifier: MIT
// S2 Streamer Settings (.nro) — Live on-Switch GUI for USB-C / 720p Home / H.264 Bitrate
// Pure libounce 1280x720 RGBA8888 Framebuffer GUI (zero SDL2/OpenGL/portlib bloat)
// Talks directly to running OunceDVR plugin via kaiHEN OpenPlugin (zero reboot needed!)

#include <arpa/inet.h>
#include <kaihen.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <switch.h>
#include "font_atlas.h"

#define S2_RELAY_CMD_SET_SETTINGS 9u
#define S2_RELAY_CMD_GET_SETTINGS 10u
#define S2_CTRL_PORT              9090u

#define FB_W 1280
#define FB_H 720

typedef struct {
    u32 usb_enabled;  /* 0 = Wi-Fi Only (frees usb:ds for ounce-mtp), 1 = Wi-Fi + USB-C */
    u32 home_720p;    /* 0 = 1080p, 1 = 720p */
    u32 bitrate_mbps; /* 2..100 */
    u32 usb_state;    /* UsbState (5 = Configured) */
} S2RelaySettings;
_Static_assert(sizeof(S2RelaySettings) == 16, "S2RelaySettings size");

static const u32 kBitrates[] = { 4, 6, 8, 10, 14, 20, 30, 50, 75, 100 };
#define NUM_BITRATES ((int)(sizeof(kBitrates) / sizeof(kBitrates[0])))

/* Neutral monochrome / dark-charcoal palette (zero blue/cyan tint) */
#define COL_BG           RGBA8_MAXALPHA(0x10, 0x10, 0x12)
#define COL_HEADER_BG    RGBA8_MAXALPHA(0x15, 0x15, 0x18)
#define COL_CARD_BG      RGBA8_MAXALPHA(0x1B, 0x1B, 0x1F)
#define COL_CARD_SEL_BG  RGBA8_MAXALPHA(0x25, 0x25, 0x2B)
#define COL_TRACK_BG     RGBA8_MAXALPHA(0x13, 0x13, 0x16)
#define COL_BADGE_BG     RGBA8_MAXALPHA(0x20, 0x20, 0x25)
#define COL_BORDER       RGBA8_MAXALPHA(0x2E, 0x2E, 0x34)
#define COL_BORDER_SEL   RGBA8_MAXALPHA(0xE8, 0xE8, 0xEE)
#define COL_TEXT_PRI     RGBA8_MAXALPHA(0xF5, 0xF5, 0xF7)
#define COL_TEXT_SEC     RGBA8_MAXALPHA(0x98, 0x98, 0xA0)
#define COL_TEXT_DIM     RGBA8_MAXALPHA(0x70, 0x70, 0x78)
#define COL_PILL_ACTIVE  RGBA8_MAXALPHA(0xF2, 0xF2, 0xF5)
#define COL_PILL_TEXT_ON RGBA8_MAXALPHA(0x10, 0x10, 0x12)
#define COL_BAR_STD      RGBA8_MAXALPHA(0xC6, 0xC6, 0xD0)
#define COL_BAR_HIGH     RGBA8_MAXALPHA(0xF2, 0xF2, 0xF5)
#define COL_TICK_ON      RGBA8_MAXALPHA(0x10, 0x10, 0x12)
#define COL_TICK_OFF     RGBA8_MAXALPHA(0x3A, 0x3A, 0x42)
#define COL_STEPPER_BG   RGBA8_MAXALPHA(0x2A, 0x2A, 0x31)
#define COL_STATUS_BG    RGBA8_MAXALPHA(0x17, 0x17, 0x1B)
#define COL_SILVER_DOT   RGBA8_MAXALPHA(0xC8, 0xC8, 0xD0)

/* Minimal restrained semantic accents */
#define COL_GREEN        RGBA8_MAXALPHA(0x34, 0xC7, 0x59)
#define COL_GREEN_BG     RGBA8_MAXALPHA(0x16, 0x22, 0x1A)
#define COL_GREEN_SEL    RGBA8_MAXALPHA(0x1B, 0x2B, 0x20)
#define COL_GREEN_BDR    RGBA8_MAXALPHA(0x2A, 0x5A, 0x37)
#define COL_RED          RGBA8_MAXALPHA(0xFF, 0x45, 0x3A)
#define COL_RED_TEXT     RGBA8_MAXALPHA(0xFF, 0x69, 0x61)
#define COL_DANGER_BG    RGBA8_MAXALPHA(0x1E, 0x18, 0x1A)
#define COL_DANGER_SEL   RGBA8_MAXALPHA(0x28, 0x1C, 0x1F)
#define COL_DANGER_ARMED RGBA8_MAXALPHA(0x34, 0x1A, 0x1D)
#define COL_DANGER_BDR   RGBA8_MAXALPHA(0x46, 0x26, 0x29)
#define COL_DANGER_BTN   RGBA8_MAXALPHA(0x2B, 0x19, 0x1B)

#define S2_PLUGIN_NAME   "OunceDVR"

typedef enum {
    STATUS_INFO = 0,
    STATUS_OK   = 1,
    STATUS_ERR  = 2,
} StatusKind;

typedef enum {
    CONFIRM_NONE          = 0,
    CONFIRM_STOP          = 1,
    CONFIRM_FORCE_STOP    = 2,
    CONFIRM_FORCE_RESTART = 3,
} ConfirmMode;

typedef struct {
    int x;
    int y;
    int w;
    int h;
} UiRect;

typedef struct {
    UiRect card[4];
    UiRect usb_on_btn;
    UiRect usb_off_btn;
    UiRect home_1080_btn;
    UiRect home_720_btn;
    UiRect br_minus_btn;
    UiRect br_plus_btn;
    UiRect br_bar;
    UiRect restart_btn;
    UiRect stop_btn;
    UiRect start_btn;
    UiRect status_bar;
} UiLayout;


/* --- Pure Software Framebuffer Drawing Primitives (100% bounds-checked, zero libm) --- */

static inline u32 isqrt_u32(u32 v) {
    u32 res = 0u;
    u32 bit = 1u << 30;
    while (bit > v) bit >>= 2;
    while (bit != 0u) {
        if (v >= res + bit) {
            v -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

static inline int clamp_i32(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline u8 sdf_coverage(int dist_32, int radius_32) {
    int sd = dist_32 - radius_32;
    if (sd <= -16) return 255u;
    if (sd >= 16)  return 0u;
    return (u8)(((16 - sd) * 255) / 32);
}

static inline void fb_blend_pixel(u32* fb, u32 stride_px, int x, int y, u32 color, u8 alpha) {
    if (x < 0 || x >= FB_W || y < 0 || y >= FB_H || alpha == 0u) return;
    u32* dst = &fb[(u32)y * stride_px + (u32)x];
    if (alpha == 255u) {
        *dst = color;
        return;
    }
    u32 bg = *dst;
    u32 a  = (u32)alpha;
    u32 ia = 255u - a;
    u32 r  = (((color & 0xFFu) * a) + ((bg & 0xFFu) * ia) + 127u) / 255u;
    u32 g  = ((((color >> 8) & 0xFFu) * a) + (((bg >> 8) & 0xFFu) * ia) + 127u) / 255u;
    u32 b  = ((((color >> 16) & 0xFFu) * a) + (((bg >> 16) & 0xFFu) * ia) + 127u) / 255u;
    *dst   = RGBA8_MAXALPHA(r, g, b);
}

static void fb_fill_rect(u32* fb, u32 stride_px, int x, int y, int w, int h, u32 color) {
    if (w <= 0 || h <= 0) return;
    int x0 = clamp_i32(x, 0, FB_W);
    int y0 = clamp_i32(y, 0, FB_H);
    int x1 = clamp_i32(x + w, 0, FB_W);
    int y1 = clamp_i32(y + h, 0, FB_H);
    for (int py = y0; py < y1; py++) {
        u32* row = fb + (u32)py * stride_px;
        for (int px = x0; px < x1; px++) {
            row[px] = color;
        }
    }
}

static void fb_fill_rounded_rect(u32* fb, u32 stride_px, int x, int y, int w, int h, int r, u32 color) {
    if (w <= 0 || h <= 0) return;
    if (r < 0) r = 0;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (r == 0) {
        fb_fill_rect(fb, stride_px, x, y, w, h, color);
        return;
    }

    /* Fast solid interior bands */
    fb_fill_rect(fb, stride_px, x + r, y, w - 2 * r, h, color);
    fb_fill_rect(fb, stride_px, x, y + r, r, h - 2 * r, color);
    fb_fill_rect(fb, stride_px, x + w - r, y + r, r, h - 2 * r, color);

    /* Anti-aliased 4 corners (symmetric) */
    int r32 = r * 32;
    for (int dy = 0; dy < r; dy++) {
        int hy = 2 * r - (2 * dy + 1);
        for (int dx = 0; dx < r; dx++) {
            int hx = 2 * r - (2 * dx + 1);
            u32 d2 = (u32)(hx * hx + hy * hy) * 256u;
            u8 a   = sdf_coverage((int)isqrt_u32(d2), r32);
            if (a == 0u) continue;
            fb_blend_pixel(fb, stride_px, x + dx,         y + dy,         color, a);
            fb_blend_pixel(fb, stride_px, x + w - 1 - dx, y + dy,         color, a);
            fb_blend_pixel(fb, stride_px, x + dx,         y + h - 1 - dy, color, a);
            fb_blend_pixel(fb, stride_px, x + w - 1 - dx, y + h - 1 - dy, color, a);
        }
    }
}

static void fb_draw_rounded_rect_border(u32* fb, u32 stride_px, int x, int y, int w, int h, int r, int t, u32 color) {
    if (w <= 0 || h <= 0 || t <= 0) return;
    if (r < 0) r = 0;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (t > r && r > 0) t = r;

    /* Straight edge bands */
    fb_fill_rect(fb, stride_px, x + r,     y,         w - 2 * r, t,         color);
    fb_fill_rect(fb, stride_px, x + r,     y + h - t, w - 2 * r, t,         color);
    fb_fill_rect(fb, stride_px, x,         y + r,     t,         h - 2 * r, color);
    fb_fill_rect(fb, stride_px, x + w - t, y + r,     t,         h - 2 * r, color);

    if (r == 0) return;

    int r_out = r * 32;
    int r_in  = (r - t) * 32;
    for (int dy = 0; dy < r; dy++) {
        int hy = 2 * r - (2 * dy + 1);
        for (int dx = 0; dx < r; dx++) {
            int hx = 2 * r - (2 * dx + 1);
            u32 d2   = (u32)(hx * hx + hy * hy) * 256u;
            int dist = (int)isqrt_u32(d2);
            u8 a_out = sdf_coverage(dist, r_out);
            u8 a_in  = (r_in > 0) ? sdf_coverage(dist, r_in) : 0u;
            u8 a     = (a_out > a_in) ? (u8)(a_out - a_in) : 0u;
            if (a == 0u) continue;
            fb_blend_pixel(fb, stride_px, x + dx,         y + dy,         color, a);
            fb_blend_pixel(fb, stride_px, x + w - 1 - dx, y + dy,         color, a);
            fb_blend_pixel(fb, stride_px, x + dx,         y + h - 1 - dy, color, a);
            fb_blend_pixel(fb, stride_px, x + w - 1 - dx, y + h - 1 - dy, color, a);
        }
    }
}

static void fb_fill_circle(u32* fb, u32 stride_px, int cx, int cy, int r, u32 color) {
    if (r <= 0) return;
    int r32 = r * 32;
    int y0  = clamp_i32(cy - r - 1, 0, FB_H - 1);
    int y1  = clamp_i32(cy + r + 1, 0, FB_H - 1);
    int x0  = clamp_i32(cx - r - 1, 0, FB_W - 1);
    int x1  = clamp_i32(cx + r + 1, 0, FB_W - 1);
    for (int py = y0; py <= y1; py++) {
        int hy = (2 * py + 1) - (2 * cy);
        for (int px = x0; px <= x1; px++) {
            int hx = (2 * px + 1) - (2 * cx);
            u32 d2 = (u32)(hx * hx + hy * hy) * 256u;
            u8 a   = sdf_coverage((int)isqrt_u32(d2), r32);
            if (a != 0u) {
                fb_blend_pixel(fb, stride_px, px, py, color, a);
            }
        }
    }
}

static const S2FontFace* font_for_scale(int scale) {
    return (scale >= 2) ? &kFontSemi25 : &kFontRegular16;
}

static int text_width(const char* s, int scale) {
    if (!s || scale <= 0) return 0;
    const S2FontFace* face = font_for_scale(scale);
    int w = 0;
    for (const char* p = s; *p; p++) {
        unsigned char uc = (unsigned char)*p;
        if (uc >= 32u && uc <= 126u) {
            w += face->glyphs[uc - 32u].adv;
        }
    }
    return w;
}

static void fb_draw_text_clipped(u32* fb, u32 stride_px, int x, int y, int max_x,
                                 const char* text, int scale, u32 color) {
    if (!text || scale <= 0) return;
    const S2FontFace* face = font_for_scale(scale);
    int cx = x;
    for (const char* p = text; *p; p++) {
        unsigned char uc = (unsigned char)*p;
        if (uc < 32u || uc > 126u) continue;
        const S2FontGlyph* g = &face->glyphs[uc - 32u];
        if (cx + g->xoff >= max_x) break;
        if (g->w > 0u && g->h > 0u) {
            const uint8_t* src = face->alpha + g->off;
            int gx0 = cx + g->xoff;
            int gy0 = y + g->yoff;
            for (int row = 0; row < (int)g->h; row++) {
                int py = gy0 + row;
                if (py < 0 || py >= FB_H) continue;
                const uint8_t* srow = src + row * (int)g->w;
                for (int col = 0; col < (int)g->w; col++) {
                    uint8_t a = srow[col];
                    if (a == 0u) continue;
                    int px = gx0 + col;
                    if (px >= 0 && px < FB_W && px < max_x) {
                        fb_blend_pixel(fb, stride_px, px, py, color, a);
                    }
                }
            }
        }
        cx += g->adv;
    }
}

static void fb_draw_text(u32* fb, u32 stride_px, int x, int y, const char* text, int scale, u32 color) {
    fb_draw_text_clipped(fb, stride_px, x, y, FB_W, text, scale, color);
}

static void fb_draw_text_centered(u32* fb, u32 stride_px, UiRect r, const char* text, int scale, u32 color) {
    const S2FontFace* face = font_for_scale(scale);
    int tw = text_width(text, scale);
    int tx = r.x + (r.w - tw) / 2;
    int ty = r.y + (r.h - face->line_h) / 2;
    fb_draw_text_clipped(fb, stride_px, tx, ty, r.x + r.w, text, scale, color);
}

static bool rect_contains(UiRect r, int px, int py) {
    return (px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h);
}

static void build_layout(UiLayout* l) {
    const int pad_x = 56;
    const int cw    = FB_W - 2 * pad_x; /* 1168 */

    /* 4 main interactive cards */
    l->card[0] = (UiRect){ pad_x, 104, cw, 106 }; /* USB-C Streaming */
    l->card[1] = (UiRect){ pad_x, 226, cw, 106 }; /* Home Screen Resolution */
    l->card[2] = (UiRect){ pad_x, 348, cw, 128 }; /* Game H.264 Bitrate */
    l->card[3] = (UiRect){ pad_x, 492, cw,  96 }; /* Stop Streamer Plugin */

    /* Segmented toggle buttons on Cards 0 & 1 (260x50 track, right-aligned inside card) */
    const int seg_w = 260;
    const int seg_h = 50;
    const int seg_x = pad_x + cw - 28 - seg_w; /* 936 */
    const int seg_half = (seg_w - 10) / 2;     /* 125 */

    l->usb_on_btn    = (UiRect){ seg_x + 4,                l->card[0].y + (l->card[0].h - seg_h) / 2 + 4, seg_half, seg_h - 8 };
    l->usb_off_btn   = (UiRect){ seg_x + 6 + seg_half,     l->card[0].y + (l->card[0].h - seg_h) / 2 + 4, seg_half, seg_h - 8 };
    l->home_1080_btn = (UiRect){ seg_x + 4,                l->card[1].y + (l->card[1].h - seg_h) / 2 + 4, seg_half, seg_h - 8 };
    l->home_720_btn  = (UiRect){ seg_x + 6 + seg_half,     l->card[1].y + (l->card[1].h - seg_h) / 2 + 4, seg_half, seg_h - 8 };

    /* Bitrate steppers & interactive bar on Card 2 */
    const int step_sz = 38;
    const int step_y  = l->card[2].y + 18;
    l->br_plus_btn  = (UiRect){ pad_x + cw - 28 - step_sz,       step_y, step_sz, step_sz };
    l->br_minus_btn = (UiRect){ l->br_plus_btn.x - 160 - step_sz, step_y, step_sz, step_sz };
    l->br_bar       = (UiRect){ pad_x + 32, l->card[2].y + 72, cw - 60, 20 };

    /* Plugin lifecycle buttons on Card 3 (Restart + Stop when running; wide Start when stopped) */
    const int btn_h     = 46;
    const int btn_y     = l->card[3].y + (l->card[3].h - btn_h) / 2;
    const int pair_w    = 176;
    const int pair_gap  = 12;
    const int right_x   = pad_x + cw - 28;
    l->stop_btn         = (UiRect){ right_x - pair_w, btn_y, pair_w, btn_h };
    l->restart_btn      = (UiRect){ l->stop_btn.x - pair_gap - pair_w, btn_y, pair_w, btn_h };
    const int start_w   = 296;
    l->start_btn        = (UiRect){ right_x - start_w, btn_y, start_w, btn_h };

    /* Bottom status bar */
    l->status_bar = (UiRect){ pad_x, 606, cw, 44 };
}

/* --- IPC & Control Socket Backend (preserved intact + kaiHEN PR #63 hot-reload) --- */

static HenPluginName make_plugin_name(void) {
    HenPluginName req = {0};
    snprintf(req.name, sizeof(req.name), "%s", S2_PLUGIN_NAME);
    return req;
}

static Result open_hen_session(Service* out_hen) {
    Service ro = {0};
    Result rc = kaihenGetRoSession(&ro);
    if (R_FAILED(rc)) return rc;
    return kaihenOpenHomebrewSession(&ro, out_hen);
}

static Result open_streamer_plugin(Service* out_srv) {
    Service hen = {0};
    Result rc = open_hen_session(&hen);
    if (R_FAILED(rc)) return rc;

    HenPluginName req = make_plugin_name();
    rc = henOpenPlugin(&hen, &req, out_srv);
    serviceClose(&hen);
    return rc;
}

static bool is_hotreload_unsupported_rc(Result rc) {
    return rc == KAIHEN_RESULT_UNKNOWN_COMMAND ||
           rc == MAKERESULT(Module_Libnx, LibnxError_BadInput);
}

static void query_plugin_hotreload_state(HenPluginState* out_state, u64* out_pid, bool* out_supported) {
    if (out_state)     *out_state = HenPluginState_Stopped;
    if (out_pid)       *out_pid = 0;
    if (out_supported) *out_supported = false;

    Service hen = {0};
    if (R_FAILED(open_hen_session(&hen))) return;

    HenPluginName req = make_plugin_name();
    HenPluginProcess proc = {0};
    Result rc = henGetPluginProcess(&hen, &req, &proc);
    serviceClose(&hen);

    if (R_SUCCEEDED(rc)) {
        if (out_supported) *out_supported = true;
        if (out_state)     *out_state = (HenPluginState)proc.state;
        if (out_pid)       *out_pid = proc.process_id;
    } else if (rc == KAIHEN_RESULT_PLUGIN_BUSY || rc == KAIHEN_RESULT_PLUGIN_UNKNOWN) {
        if (out_supported) *out_supported = true;
    }
}

static bool run_plugin_hot_action(HenPluginAction action,
                                  char* out_msg, size_t cap,
                                  bool* out_still_running,
                                  bool* out_unsupported) {
    if (out_still_running) *out_still_running = false;
    if (out_unsupported)   *out_unsupported = false;

    Service hen = {0};
    Result rc = open_hen_session(&hen);
    if (R_FAILED(rc)) {
        snprintf(out_msg, cap, "Could not open kaiHEN session (0x%x)", rc);
        return false;
    }

    HenPluginName req = make_plugin_name();
    rc = henRunPluginAction(&hen, &req, action);
    if (is_hotreload_unsupported_rc(rc)) {
        serviceClose(&hen);
        if (out_unsupported) *out_unsupported = true;
        snprintf(out_msg, cap, "Running kaiHEN does not support plugin hot-reload (update kaiHEN)");
        return false;
    }
    if (R_FAILED(rc)) {
        serviceClose(&hen);
        snprintf(out_msg, cap, "Plugin action rejected (0x%x)", rc);
        return false;
    }

    const u64 deadline = armGetSystemTick() + armNsToTicks(25000000000ULL);
    HenPluginActionStatus st = {0};
    bool finished = false;
    while (armGetSystemTick() < deadline) {
        svcSleepThread(50000000ULL); /* 50ms sleep - never tight-poll HEN */
        rc = henGetPluginActionStatus(&hen, &st);
        if (R_FAILED(rc)) {
            serviceClose(&hen);
            snprintf(out_msg, cap, "Lost HEN while checking status (0x%x)", rc);
            return false;
        }
        if (st.phase == HenPluginActionPhase_Finished) {
            finished = true;
            break;
        }
        if (st.phase == HenPluginActionPhase_None) {
            serviceClose(&hen);
            snprintf(out_msg, cap, "kaiHEN reported no active plugin action (reloaded?)");
            return false;
        }
    }
    serviceClose(&hen);

    if (!finished) {
        snprintf(out_msg, cap, "Timed out waiting for kaiHEN plugin action");
        return false;
    }
    if (st.result == KAIHEN_RESULT_PLUGIN_STILL_RUNNING) {
        if (out_still_running) *out_still_running = true;
        snprintf(out_msg, cap, "Plugin still closing after 5s - press A again to force");
        return false;
    }
    if (R_FAILED(st.result)) {
        snprintf(out_msg, cap, "Plugin action failed (stage=%u, rc=0x%x)", st.stage, st.result);
        return false;
    }
    const bool expects_running = (action == HenPluginAction_Start ||
                                  action == HenPluginAction_Restart ||
                                  action == HenPluginAction_ForceRestart);
    if (expects_running) {
        if (st.outcome == HenPluginOutcome_NotReady) {
            snprintf(out_msg, cap, "Plugin started, but was not ready within 5s");
            return false;
        }
        if (st.outcome == HenPluginOutcome_TooManyServices) {
            snprintf(out_msg, cap, "Plugin started, but kaiHEN service list is full");
            return false;
        }
    }
    return true;
}

static void get_ip_str(char* out, size_t cap) {
    u32 ip = 0;
    if (R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
        nifmGetCurrentIpAddress(&ip);
        nifmExit();
    }
    if (ip != 0u) {
        struct in_addr a = { .s_addr = ip };
        snprintf(out, cap, "%s", inet_ntoa(a));
    } else {
        snprintf(out, cap, "Offline");
    }
}

static bool stop_streamer_plugin_via_ctrl(char* out_msg, size_t cap) {
    Result src = socketInitializeDefault();
    if (R_FAILED(src)) {
        snprintf(out_msg, cap, "socketInitializeDefault failed: 0x%x", src);
        return false;
    }

    bool ok = false;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family      = AF_INET;
        addr.sin_port        = htons(S2_CTRL_PORT);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            const char cmd[] = "QUIT\n";
            if (send(fd, cmd, sizeof(cmd) - 1, 0) == (ssize_t)(sizeof(cmd) - 1)) {
                char resp[32] = {0};
                ssize_t n = recv(fd, resp, sizeof(resp) - 1, 0);
                if (n > 0 && strncmp(resp, "BYE", 3) == 0) {
                    ok = true;
                } else {
                    ok = true; /* QUIT delivered; plugin is shutting down */
                }
            } else {
                snprintf(out_msg, cap, "Failed to send QUIT to 127.0.0.1:%u", S2_CTRL_PORT);
            }
        } else {
            snprintf(out_msg, cap, "Could not connect to 127.0.0.1:%u (plugin already stopped?)", S2_CTRL_PORT);
        }
        close(fd);
    } else {
        snprintf(out_msg, cap, "socket() failed");
    }

    socketExit();
    return ok;
}

static int find_bitrate_idx(u32 mbps) {
    int best = 4; /* 14 Mbps */
    u32 best_diff = 999u;
    for (int i = 0; i < NUM_BITRATES; i++) {
        u32 d = (kBitrates[i] > mbps) ? (kBitrates[i] - mbps) : (mbps - kBitrates[i]);
        if (d < best_diff) {
            best_diff = d;
            best = i;
        }
    }
    return best;
}

/* --- GUI Rendering --- */

static int draw_header_badge(u32* fb, u32 stride_px, int right_x, int y,
                             const char* label, bool has_dot, u32 dot_col) {
    const int h      = 34;
    const int pad_l  = has_dot ? 28 : 14;
    const int pad_r  = 14;
    const int tw     = text_width(label, 1);
    const int w      = pad_l + tw + pad_r;
    const int x      = right_x - w;

    fb_fill_rounded_rect(fb, stride_px, x, y, w, h, 17, COL_BADGE_BG);
    fb_draw_rounded_rect_border(fb, stride_px, x, y, w, h, 17, 1, COL_BORDER);
    if (has_dot) {
        fb_fill_circle(fb, stride_px, x + 15, y + h / 2, 4, dot_col);
    }
    int ty = y + (h - font_for_scale(1)->line_h) / 2;
    fb_draw_text(fb, stride_px, x + pad_l, ty, label, 1, COL_TEXT_PRI);
    return x - 12;
}

static void draw_segmented_toggle(u32* fb, u32 stride_px, UiRect left_btn, UiRect right_btn,
                                  const char* left_lbl, const char* right_lbl,
                                  bool left_active, bool enabled) {
    UiRect track = {
        left_btn.x - 4,
        left_btn.y - 4,
        (right_btn.x + right_btn.w) - left_btn.x + 8,
        left_btn.h + 8
    };
    fb_fill_rounded_rect(fb, stride_px, track.x, track.y, track.w, track.h, 12, COL_TRACK_BG);
    fb_draw_rounded_rect_border(fb, stride_px, track.x, track.y, track.w, track.h, 12, 1, COL_BORDER);

    u32 active_bg  = enabled ? COL_PILL_ACTIVE : COL_BORDER;
    u32 active_fg  = enabled ? COL_PILL_TEXT_ON : COL_TEXT_DIM;
    u32 passive_fg = enabled ? COL_TEXT_SEC : COL_TEXT_DIM;

    if (left_active) {
        fb_fill_rounded_rect(fb, stride_px, left_btn.x, left_btn.y, left_btn.w, left_btn.h, 9, active_bg);
    } else {
        fb_fill_rounded_rect(fb, stride_px, right_btn.x, right_btn.y, right_btn.w, right_btn.h, 9, active_bg);
    }

    fb_draw_text_centered(fb, stride_px, left_btn,  left_lbl,  2, left_active ? active_fg : passive_fg);
    fb_draw_text_centered(fb, stride_px, right_btn, right_lbl, 2, left_active ? passive_fg : active_fg);
}

static void render_ui_frame(u32* fb, u32 stride_px, const UiLayout* l,
                            const S2RelaySettings* cfg, int br_idx,
                            const char* ip_str, bool connected, bool settings_loaded,
                            bool has_hotreload, HenPluginState plugin_state,
                            int cursor, int card3_sub, ConfirmMode confirm_mode,
                            const char* status, StatusKind status_kind) {
    /* 1. Pure neutral dark backdrop (#101012) */
    fb_fill_rect(fb, stride_px, 0, 0, FB_W, FB_H, COL_BG);

    /* 2. Top Header Bar */
    fb_fill_rect(fb, stride_px, 0, 0, FB_W, 84, COL_HEADER_BG);
    fb_fill_rect(fb, stride_px, 0, 83, FB_W, 1, COL_BORDER);
    fb_draw_text(fb, stride_px, 56, 26, "OunceDVR", 2, COL_TEXT_PRI);

    /* Right-aligned status pills in header */
    int rx = FB_W - 56;
    const char* usb_badge = "USB-C Released";
    u32 usb_dot           = COL_TEXT_DIM;
    if (!connected) {
        usb_badge = "USB-C Released";
        usb_dot   = COL_TEXT_DIM;
    } else if (!cfg->usb_enabled) {
        usb_badge = "USB-C Released";
        usb_dot   = COL_TEXT_DIM;
    } else if (cfg->usb_state == 5u) {
        usb_badge = "USB-C Connected";
        usb_dot   = COL_GREEN;
    } else {
        usb_badge = "USB-C Ready";
        usb_dot   = COL_SILVER_DOT;
    }
    rx = draw_header_badge(fb, stride_px, rx, 25, usb_badge, true, usb_dot);

    char ip_badge[48];
    if (strcmp(ip_str, "Offline") == 0) {
        snprintf(ip_badge, sizeof(ip_badge), "Offline");
    } else {
        snprintf(ip_badge, sizeof(ip_badge), "IP %s", ip_str);
    }
    rx = draw_header_badge(fb, stride_px, rx, 25, ip_badge, false, 0u);

    const bool is_closing = (!connected &&
                             (plugin_state == HenPluginState_Closing ||
                              confirm_mode == CONFIRM_FORCE_STOP ||
                              confirm_mode == CONFIRM_FORCE_RESTART));
    draw_header_badge(fb, stride_px, rx, 25,
                      connected ? "Plugin Running" : (is_closing ? "Plugin Closing" : "Plugin Stopped"),
                      true, connected ? COL_GREEN : COL_RED);

    const bool controls_active = connected && settings_loaded;

    /* 3. Card 0: USB-C Streaming */
    {
        UiRect c = l->card[0];
        bool sel = (cursor == 0);
        fb_fill_rounded_rect(fb, stride_px, c.x, c.y, c.w, c.h, 14, sel ? COL_CARD_SEL_BG : COL_CARD_BG);
        fb_draw_rounded_rect_border(fb, stride_px, c.x, c.y, c.w, c.h, 14, sel ? 2 : 1,
                                    sel ? COL_BORDER_SEL : COL_BORDER);
        if (sel) {
            fb_fill_rounded_rect(fb, stride_px, c.x + 12, c.y + 20, 4, c.h - 40, 2, COL_TEXT_PRI);
        }
        fb_draw_text(fb, stride_px, c.x + 32, c.y + 22, "USB-C Streaming", 2,
                     controls_active ? COL_TEXT_PRI : COL_TEXT_SEC);
        fb_draw_text(fb, stride_px, c.x + 32, c.y + 66,
                     "Release bottom USB-C for ounce-mtp / Sphaira when OFF", 1, COL_TEXT_SEC);
        draw_segmented_toggle(fb, stride_px, l->usb_on_btn, l->usb_off_btn,
                              "ON", "OFF", cfg->usb_enabled != 0u, controls_active);
    }

    /* 4. Card 1: Home Screen Resolution */
    {
        UiRect c = l->card[1];
        bool sel = (cursor == 1);
        fb_fill_rounded_rect(fb, stride_px, c.x, c.y, c.w, c.h, 14, sel ? COL_CARD_SEL_BG : COL_CARD_BG);
        fb_draw_rounded_rect_border(fb, stride_px, c.x, c.y, c.w, c.h, 14, sel ? 2 : 1,
                                    sel ? COL_BORDER_SEL : COL_BORDER);
        if (sel) {
            fb_fill_rounded_rect(fb, stride_px, c.x + 12, c.y + 20, 4, c.h - 40, 2, COL_TEXT_PRI);
        }
        fb_draw_text(fb, stride_px, c.x + 32, c.y + 22, "Home Screen Resolution", 2,
                     controls_active ? COL_TEXT_PRI : COL_TEXT_SEC);
        fb_draw_text(fb, stride_px, c.x + 32, c.y + 66,
                     "1080p sharpest / 720p lowest bandwidth", 1, COL_TEXT_SEC);
        draw_segmented_toggle(fb, stride_px, l->home_1080_btn, l->home_720_btn,
                              "1080p", "720p", cfg->home_720p == 0u, controls_active);
    }

    /* 5. Card 2: Game H.264 Bitrate */
    {
        UiRect c = l->card[2];
        bool sel = (cursor == 2);
        fb_fill_rounded_rect(fb, stride_px, c.x, c.y, c.w, c.h, 14, sel ? COL_CARD_SEL_BG : COL_CARD_BG);
        fb_draw_rounded_rect_border(fb, stride_px, c.x, c.y, c.w, c.h, 14, sel ? 2 : 1,
                                    sel ? COL_BORDER_SEL : COL_BORDER);
        if (sel) {
            fb_fill_rounded_rect(fb, stride_px, c.x + 12, c.y + 20, 4, c.h - 40, 2, COL_TEXT_PRI);
        }
        fb_draw_text(fb, stride_px, c.x + 32, c.y + 20, "Game H.264 Bitrate", 2,
                     controls_active ? COL_TEXT_PRI : COL_TEXT_SEC);

        /* Subtle transport tag pill beside title */
        const char* tier_lbl = (cfg->bitrate_mbps <= 14u)
                                   ? "Wi-Fi + USB"
                                   : "Best on USB-C / Docked Ethernet";
        int tag_x = c.x + 32 + text_width("Game H.264 Bitrate", 2) + 20;
        int tag_w = text_width(tier_lbl, 1) + 24;
        int tag_y = c.y + 22;
        int tag_h = 28;
        fb_fill_rounded_rect(fb, stride_px, tag_x, tag_y, tag_w, tag_h, 14, COL_TRACK_BG);
        fb_draw_rounded_rect_border(fb, stride_px, tag_x, tag_y, tag_w, tag_h, 14, 1, COL_BORDER);
        fb_draw_text(fb, stride_px, tag_x + 12, tag_y + (tag_h - font_for_scale(1)->line_h) / 2, tier_lbl, 1,
                     (cfg->bitrate_mbps > 14u) ? COL_TEXT_PRI : COL_TEXT_SEC);

        /* [-]  XX Mbps  [+] stepper controls */
        bool can_dec = controls_active && (br_idx > 0);
        bool can_inc = controls_active && (br_idx + 1 < NUM_BITRATES);

        fb_fill_rounded_rect(fb, stride_px, l->br_minus_btn.x, l->br_minus_btn.y,
                             l->br_minus_btn.w, l->br_minus_btn.h, 10, COL_STEPPER_BG);
        fb_draw_rounded_rect_border(fb, stride_px, l->br_minus_btn.x, l->br_minus_btn.y,
                                    l->br_minus_btn.w, l->br_minus_btn.h, 10, 1, COL_BORDER);
        fb_draw_text_centered(fb, stride_px, l->br_minus_btn, "-", 2, can_dec ? COL_TEXT_PRI : COL_TEXT_DIM);

        fb_fill_rounded_rect(fb, stride_px, l->br_plus_btn.x, l->br_plus_btn.y,
                             l->br_plus_btn.w, l->br_plus_btn.h, 10, COL_STEPPER_BG);
        fb_draw_rounded_rect_border(fb, stride_px, l->br_plus_btn.x, l->br_plus_btn.y,
                                    l->br_plus_btn.w, l->br_plus_btn.h, 10, 1, COL_BORDER);
        fb_draw_text_centered(fb, stride_px, l->br_plus_btn, "+", 2, can_inc ? COL_TEXT_PRI : COL_TEXT_DIM);

        char br_val[24];
        snprintf(br_val, sizeof(br_val), "%u Mbps", cfg->bitrate_mbps);
        UiRect br_val_box = {
            l->br_minus_btn.x + l->br_minus_btn.w,
            l->br_minus_btn.y,
            l->br_plus_btn.x - (l->br_minus_btn.x + l->br_minus_btn.w),
            l->br_minus_btn.h
        };
        fb_draw_text_centered(fb, stride_px, br_val_box, br_val, 2,
                              controls_active ? COL_TEXT_PRI : COL_TEXT_DIM);

        /* Visual Bitrate Bar */
        UiRect bar = l->br_bar;
        fb_fill_rounded_rect(fb, stride_px, bar.x, bar.y, bar.w, bar.h, 10, COL_TRACK_BG);
        fb_draw_rounded_rect_border(fb, stride_px, bar.x, bar.y, bar.w, bar.h, 10, 1, COL_BORDER);

        int inner_x = bar.x + 3;
        int inner_y = bar.y + 3;
        int inner_w = bar.w - 6;
        int inner_h = bar.h - 6;
        int clamped_idx = clamp_i32(br_idx, 0, NUM_BITRATES - 1);
        int fill_w = (inner_w * (clamped_idx + 1)) / NUM_BITRATES;
        if (fill_w < inner_h) fill_w = inner_h;
        u32 fill_col = !controls_active ? COL_BORDER :
                       ((cfg->bitrate_mbps <= 14u) ? COL_BAR_STD : COL_BAR_HIGH);
        fb_fill_rounded_rect(fb, stride_px, inner_x, inner_y, fill_w, inner_h, 7, fill_col);

        /* Clean step ticks + scale labels under bar */
        for (int i = 0; i < NUM_BITRATES; i++) {
            int tx = inner_x + (inner_w * (i + 1)) / NUM_BITRATES - (inner_w / (NUM_BITRATES * 2));
            if (i > 0) {
                int div_x = inner_x + (inner_w * i) / NUM_BITRATES;
                u32 tcol  = (i <= clamped_idx && controls_active) ? COL_TICK_ON : COL_TICK_OFF;
                fb_fill_rect(fb, stride_px, div_x, inner_y + 3, 1, inner_h - 6, tcol);
            }
            char lbl[8];
            snprintf(lbl, sizeof(lbl), "%uM", kBitrates[i]);
            int lw = text_width(lbl, 1);
            u32 lcol = (i == clamped_idx && controls_active) ? COL_TEXT_PRI : COL_TEXT_DIM;
            fb_draw_text(fb, stride_px, tx - lw / 2, bar.y + bar.h + 8, lbl, 1, lcol);
        }
    }

    /* 6. Card 3: Plugin Control (Start / Restart / Stop via kaiHEN hot-reload) */
    {
        UiRect c = l->card[3];
        bool sel = (cursor == 3);
        bool armed = (confirm_mode != CONFIRM_NONE);
        bool force_or_closing = (confirm_mode == CONFIRM_FORCE_STOP ||
                                 confirm_mode == CONFIRM_FORCE_RESTART ||
                                 plugin_state == HenPluginState_Closing);

        if (!connected && has_hotreload && !force_or_closing) {
            u32 bg  = sel ? COL_GREEN_SEL : COL_GREEN_BG;
            u32 bdr = sel ? COL_GREEN : COL_GREEN_BDR;
            fb_fill_rounded_rect(fb, stride_px, c.x, c.y, c.w, c.h, 14, bg);
            fb_draw_rounded_rect_border(fb, stride_px, c.x, c.y, c.w, c.h, 14, sel ? 2 : 1, bdr);
            if (sel) {
                fb_fill_rounded_rect(fb, stride_px, c.x + 12, c.y + 18, 4, c.h - 36, 2, COL_GREEN);
            }
            fb_draw_text(fb, stride_px, c.x + 32, c.y + 18, "Start OunceDVR Plugin", 2, COL_TEXT_PRI);
            fb_draw_text(fb, stride_px, c.x + 32, c.y + 60,
                         "Hot-loads /kaihen/plugins/OunceDVR.nso without rebooting", 1, COL_TEXT_SEC);

            UiRect sb = l->start_btn;
            fb_fill_rounded_rect(fb, stride_px, sb.x, sb.y, sb.w, sb.h, 11, COL_GREEN);
            fb_draw_text_centered(fb, stride_px, sb, "Start Plugin", 1, COL_PILL_TEXT_ON);
        } else {
            bool danger_focus = armed || (sel && (card3_sub == 1 || !has_hotreload));
            u32 bg  = armed ? COL_DANGER_ARMED
                            : (danger_focus ? COL_DANGER_SEL
                                            : (sel ? COL_CARD_SEL_BG : COL_CARD_BG));
            u32 bdr = armed ? COL_RED
                            : (danger_focus ? COL_RED : (sel ? COL_BORDER_SEL : COL_BORDER));
            fb_fill_rounded_rect(fb, stride_px, c.x, c.y, c.w, c.h, 14, bg);
            fb_draw_rounded_rect_border(fb, stride_px, c.x, c.y, c.w, c.h, 14, (sel || armed) ? 2 : 1, bdr);
            if (sel || armed) {
                fb_fill_rounded_rect(fb, stride_px, c.x + 12, c.y + 18, 4, c.h - 36, 2,
                                     danger_focus ? COL_RED : COL_TEXT_PRI);
            }

            fb_draw_text(fb, stride_px, c.x + 32, c.y + 18,
                         has_hotreload ? "OunceDVR Plugin Control" : "Stop OunceDVR Plugin",
                         2, danger_focus ? COL_RED_TEXT : COL_TEXT_PRI);

            const char* sub = NULL;
            if (confirm_mode == CONFIRM_STOP) {
                sub = "Press A again to confirm stopping OunceDVR plugin";
            } else if (confirm_mode == CONFIRM_FORCE_STOP) {
                sub = "Plugin still closing - press A again to Force Stop";
            } else if (confirm_mode == CONFIRM_FORCE_RESTART) {
                sub = "Plugin still closing - press A again to Force Restart";
            } else if (!connected && force_or_closing) {
                sub = "Plugin still closing - Restart or Stop to wait/force";
            } else if (!connected) {
                sub = "Plugin not running (update kaiHEN for hot-start, or reboot Switch)";
            } else if (has_hotreload) {
                sub = "Hot-restart reloads /kaihen/plugins/OunceDVR.nso (Left/Right + A)";
            } else {
                sub = "Stops OunceDVR via local control socket (update kaiHEN for Restart/Start)";
            }
            fb_draw_text(fb, stride_px, c.x + 32, c.y + 60, sub, 1,
                         armed ? COL_RED_TEXT : COL_TEXT_SEC);

            if (has_hotreload && (connected || force_or_closing)) {
                /* Left button: Restart (or Force Restart) */
                UiRect rb = l->restart_btn;
                bool r_sel = sel && (card3_sub == 0);
                bool r_force = (confirm_mode == CONFIRM_FORCE_RESTART);
                u32 r_bg = r_force ? COL_RED : (r_sel ? COL_PILL_ACTIVE : COL_STEPPER_BG);
                u32 r_fg = (r_force || r_sel) ? COL_PILL_TEXT_ON : COL_TEXT_PRI;
                fb_fill_rounded_rect(fb, stride_px, rb.x, rb.y, rb.w, rb.h, 11, r_bg);
                if (!r_sel && !r_force) {
                    fb_draw_rounded_rect_border(fb, stride_px, rb.x, rb.y, rb.w, rb.h, 11, 1, COL_BORDER);
                }
                fb_draw_text_centered(fb, stride_px, rb,
                                      r_force ? "Force Restart" : "Restart Plugin", 1, r_fg);

                /* Right button: Stop (or Confirm Stop / Force Stop) */
                UiRect sb = l->stop_btn;
                bool s_armed = (confirm_mode == CONFIRM_STOP || confirm_mode == CONFIRM_FORCE_STOP);
                bool s_sel = sel && (card3_sub == 1);
                fb_fill_rounded_rect(fb, stride_px, sb.x, sb.y, sb.w, sb.h, 11,
                                     s_armed ? COL_RED : COL_DANGER_BTN);
                fb_draw_rounded_rect_border(fb, stride_px, sb.x, sb.y, sb.w, sb.h, 11,
                                            (s_sel || s_armed) ? 2 : 1, COL_RED);
                fb_draw_text_centered(fb, stride_px, sb,
                                      confirm_mode == CONFIRM_FORCE_STOP ? "Force Stop"
                                      : (confirm_mode == CONFIRM_STOP ? "Confirm Stop" : "Stop Plugin"),
                                      1, s_armed ? COL_PILL_TEXT_ON : COL_RED_TEXT);
            } else {
                UiRect sb = l->start_btn;
                if (armed) {
                    fb_fill_rounded_rect(fb, stride_px, sb.x, sb.y, sb.w, sb.h, 11, COL_RED);
                    fb_draw_text_centered(fb, stride_px, sb, "Confirm Stop (Press A)", 1, COL_PILL_TEXT_ON);
                } else {
                    fb_fill_rounded_rect(fb, stride_px, sb.x, sb.y, sb.w, sb.h, 11, COL_DANGER_BTN);
                    fb_draw_rounded_rect_border(fb, stride_px, sb.x, sb.y, sb.w, sb.h, 11, 1, COL_RED);
                    fb_draw_text_centered(fb, stride_px, sb,
                                          connected ? "Stop Plugin (No Reboot)" : "Reconnect",
                                          1, COL_RED_TEXT);
                }
            }
        }
    }

    /* 7. Bottom Status Pill (trimmed to fit text cleanly) */
    {
        UiRect sb = l->status_bar;
        int tw = text_width(status, 1);
        int pill_w = 38 + tw + 22;
        if (pill_w < 160) pill_w = 160;
        if (pill_w > sb.w) pill_w = sb.w;
        int pill_x = sb.x + (sb.w - pill_w) / 2;
        int rad = sb.h / 2;
        fb_fill_rounded_rect(fb, stride_px, pill_x, sb.y, pill_w, sb.h, rad, COL_STATUS_BG);
        fb_draw_rounded_rect_border(fb, stride_px, pill_x, sb.y, pill_w, sb.h, rad, 1, COL_BORDER);
        u32 dot_col = (status_kind == STATUS_OK) ? COL_GREEN :
                      ((status_kind == STATUS_ERR) ? COL_RED : COL_SILVER_DOT);
        fb_fill_circle(fb, stride_px, pill_x + 20, sb.y + sb.h / 2, 4, dot_col);
        fb_draw_text_clipped(fb, stride_px, pill_x + 34, sb.y + (sb.h - font_for_scale(1)->line_h) / 2,
                             pill_x + pill_w - 16, status, 1, COL_TEXT_PRI);
    }

    /* 8. Footer Control Hints */
    {
        const char* hints =
            "[D-Pad / Stick] Navigate   [Left / Right / A] Change   [Touch] Tap   [B / +] Exit";
        int hw = text_width(hints, 1);
        fb_draw_text(fb, stride_px, (FB_W - hw) / 2, 674, hints, 1, COL_TEXT_SEC);
    }
}

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;

    NWindow* win = nwindowGetDefault();
    if (!win) return 1;

    Framebuffer fb;
    memset(&fb, 0, sizeof(fb));
    if (R_FAILED(framebufferCreate(&fb, win, FB_W, FB_H, PIXEL_FORMAT_RGBA_8888, 2))) {
        return 1;
    }
    if (R_FAILED(framebufferMakeLinear(&fb))) {
        framebufferClose(&fb);
        return 1;
    }

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    hidInitializeTouchScreen();

    UiLayout layout;
    build_layout(&layout);

    char ip_str[32];
    get_ip_str(ip_str, sizeof(ip_str));

    Service srv = {0};
    HenPluginState plugin_state = HenPluginState_Stopped;
    u64 plugin_pid = 0;
    bool has_hotreload = false;
    query_plugin_hotreload_state(&plugin_state, &plugin_pid, &has_hotreload);

    bool connected = R_SUCCEEDED(open_streamer_plugin(&srv));

    S2RelaySettings cfg = { 1u, 0u, 14u, 0u };
    char status[160] = "Ready - changes apply instantly & save to SD.";
    StatusKind status_kind = STATUS_INFO;
    bool settings_loaded = false;

    if (connected) {
        Result grc = serviceDispatchOut(&srv, S2_RELAY_CMD_GET_SETTINGS, cfg);
        if (R_SUCCEEDED(grc)) {
            settings_loaded = true;
            status_kind = STATUS_OK;
            if (has_hotreload) {
                snprintf(status, sizeof(status),
                         "Connected (PID %lu) - hot Start/Restart/Stop enabled.",
                         (unsigned long)plugin_pid);
            }
        } else {
            snprintf(status, sizeof(status), "GET_SETTINGS failed (0x%x) - update OunceDVR.nso!", grc);
            status_kind = STATUS_ERR;
        }
    } else if (has_hotreload) {
        snprintf(status, sizeof(status),
                 plugin_state == HenPluginState_Closing
                     ? "Plugin is still closing - use Restart or Stop below to wait/force."
                     : "OunceDVR plugin is stopped - select Start Plugin below (no reboot!).");
        status_kind = STATUS_INFO;
    } else {
        snprintf(status, sizeof(status), "Could not open OunceDVR plugin (is kaiHEN running?)");
        status_kind = STATUS_ERR;
    }

    int br_idx = find_bitrate_idx(cfg.bitrate_mbps);
    int cursor = connected ? 0 : 3; /* 0 = USB-C, 1 = Home 720p, 2 = Bitrate, 3 = Plugin Control */
    int card3_sub = 0;              /* 0 = Restart, 1 = Stop (when connected & hotreload) */
    ConfirmMode confirm_mode = CONFIRM_NONE;
    bool touch_prev = false;
    bool dirty = true;
    u64 last_refresh_ns = armTicksToNs(armGetSystemTick());

    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 kDown = padGetButtonsDown(&pad);

        if (kDown & (HidNpadButton_Plus | HidNpadButton_B)) {
            break;
        }

        S2RelaySettings prev_cfg = cfg;
        int prev_br_idx = br_idx;
        bool changed = false;
        int changed_item = -1;
        bool trigger_start_action   = false;
        bool trigger_restart_action = false;
        bool trigger_stop_action    = false;

        /* Controller navigation */
        if (kDown & HidNpadButton_AnyUp) {
            cursor = (cursor + 3) % 4;
            if (confirm_mode != CONFIRM_NONE) {
                confirm_mode = CONFIRM_NONE;
                snprintf(status, sizeof(status), "Action cancelled.");
                status_kind = STATUS_INFO;
            }
            dirty = true;
        } else if (kDown & HidNpadButton_AnyDown) {
            cursor = (cursor + 1) % 4;
            if (confirm_mode != CONFIRM_NONE) {
                confirm_mode = CONFIRM_NONE;
                snprintf(status, sizeof(status), "Action cancelled.");
                status_kind = STATUS_INFO;
            }
            dirty = true;
        }

        if (cursor == 3) {
            bool force_or_closing = (confirm_mode == CONFIRM_FORCE_STOP ||
                                     confirm_mode == CONFIRM_FORCE_RESTART ||
                                     plugin_state == HenPluginState_Closing);
            if (has_hotreload && (connected || force_or_closing) &&
                (kDown & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight))) {
                card3_sub = (kDown & HidNpadButton_AnyLeft) ? 0 : 1;
                if (confirm_mode != CONFIRM_NONE) {
                    confirm_mode = CONFIRM_NONE;
                    snprintf(status, sizeof(status), "Action cancelled.");
                    status_kind = STATUS_INFO;
                }
                dirty = true;
            }
            if (kDown & HidNpadButton_A) {
                if (confirm_mode == CONFIRM_FORCE_RESTART) {
                    trigger_restart_action = true;
                } else if (confirm_mode == CONFIRM_FORCE_STOP) {
                    trigger_stop_action = true;
                } else if (has_hotreload && (connected || force_or_closing)) {
                    if (card3_sub == 0) trigger_restart_action = true;
                    else trigger_stop_action = true;
                } else if (!connected) {
                    trigger_start_action = true;
                } else {
                    trigger_stop_action = true;
                }
            }
        } else if (connected && settings_loaded &&
                   (kDown & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight | HidNpadButton_A))) {
            if (cursor == 0) {
                cfg.usb_enabled = cfg.usb_enabled ? 0u : 1u;
                changed = true;
                changed_item = 0;
            } else if (cursor == 1) {
                cfg.home_720p = cfg.home_720p ? 0u : 1u;
                changed = true;
                changed_item = 1;
            } else if (cursor == 2) {
                if (kDown & HidNpadButton_AnyLeft) {
                    if (br_idx > 0) { br_idx--; changed = true; changed_item = 2; }
                } else {
                    if (br_idx + 1 < NUM_BITRATES) { br_idx++; changed = true; changed_item = 2; }
                }
                cfg.bitrate_mbps = kBitrates[br_idx];
            }
        }

        /* Touchscreen tap handling (rising edge) */
        HidTouchScreenState touch = {0};
        size_t tcnt = hidGetTouchScreenStates(&touch, 1);
        bool touch_now = (tcnt > 0 && touch.count > 0);
        if (touch_now && !touch_prev) {
            int tx = (int)touch.touches[0].x;
            int ty = (int)touch.touches[0].y;
            if (tx >= 0 && tx < FB_W && ty >= 0 && ty < FB_H) {
                if (rect_contains(layout.card[0], tx, ty)) {
                    cursor = 0;
                    if (confirm_mode != CONFIRM_NONE) {
                        confirm_mode = CONFIRM_NONE;
                        snprintf(status, sizeof(status), "Action cancelled.");
                        status_kind = STATUS_INFO;
                    }
                    dirty = true;
                    if (connected && settings_loaded) {
                        if (rect_contains(layout.usb_on_btn, tx, ty)) {
                            if (cfg.usb_enabled != 1u) { cfg.usb_enabled = 1u; changed = true; changed_item = 0; }
                        } else if (rect_contains(layout.usb_off_btn, tx, ty)) {
                            if (cfg.usb_enabled != 0u) { cfg.usb_enabled = 0u; changed = true; changed_item = 0; }
                        } else {
                            cfg.usb_enabled = cfg.usb_enabled ? 0u : 1u;
                            changed = true;
                            changed_item = 0;
                        }
                    }
                } else if (rect_contains(layout.card[1], tx, ty)) {
                    cursor = 1;
                    if (confirm_mode != CONFIRM_NONE) {
                        confirm_mode = CONFIRM_NONE;
                        snprintf(status, sizeof(status), "Action cancelled.");
                        status_kind = STATUS_INFO;
                    }
                    dirty = true;
                    if (connected && settings_loaded) {
                        if (rect_contains(layout.home_1080_btn, tx, ty)) {
                            if (cfg.home_720p != 0u) { cfg.home_720p = 0u; changed = true; changed_item = 1; }
                        } else if (rect_contains(layout.home_720_btn, tx, ty)) {
                            if (cfg.home_720p != 1u) { cfg.home_720p = 1u; changed = true; changed_item = 1; }
                        } else {
                            cfg.home_720p = cfg.home_720p ? 0u : 1u;
                            changed = true;
                            changed_item = 1;
                        }
                    }
                } else if (rect_contains(layout.card[2], tx, ty)) {
                    cursor = 2;
                    if (confirm_mode != CONFIRM_NONE) {
                        confirm_mode = CONFIRM_NONE;
                        snprintf(status, sizeof(status), "Action cancelled.");
                        status_kind = STATUS_INFO;
                    }
                    dirty = true;
                    if (connected && settings_loaded) {
                        UiRect bar_hit = {
                            layout.br_bar.x - 10,
                            layout.br_bar.y - 14,
                            layout.br_bar.w + 20,
                            layout.br_bar.h + 36
                        };
                        if (rect_contains(layout.br_minus_btn, tx, ty)) {
                            if (br_idx > 0) {
                                br_idx--;
                                cfg.bitrate_mbps = kBitrates[br_idx];
                                changed = true;
                                changed_item = 2;
                            }
                        } else if (rect_contains(layout.br_plus_btn, tx, ty)) {
                            if (br_idx + 1 < NUM_BITRATES) {
                                br_idx++;
                                cfg.bitrate_mbps = kBitrates[br_idx];
                                changed = true;
                                changed_item = 2;
                            }
                        } else if (rect_contains(bar_hit, tx, ty)) {
                            int inner_x = layout.br_bar.x + 3;
                            int inner_w = layout.br_bar.w - 6;
                            int rel = clamp_i32(tx - inner_x, 0, inner_w - 1);
                            int new_idx = clamp_i32((rel * NUM_BITRATES) / inner_w, 0, NUM_BITRATES - 1);
                            if (new_idx != br_idx) {
                                br_idx = new_idx;
                                cfg.bitrate_mbps = kBitrates[br_idx];
                                changed = true;
                                changed_item = 2;
                            }
                        }
                    }
                } else if (rect_contains(layout.card[3], tx, ty)) {
                    cursor = 3;
                    dirty = true;
                    bool force_or_closing = (confirm_mode == CONFIRM_FORCE_STOP ||
                                             confirm_mode == CONFIRM_FORCE_RESTART ||
                                             plugin_state == HenPluginState_Closing);
                    if (has_hotreload && (connected || force_or_closing)) {
                        if (rect_contains(layout.restart_btn, tx, ty)) {
                            card3_sub = 0;
                            if (confirm_mode == CONFIRM_STOP || confirm_mode == CONFIRM_FORCE_STOP) {
                                confirm_mode = CONFIRM_NONE;
                            }
                            trigger_restart_action = true;
                        } else if (rect_contains(layout.stop_btn, tx, ty)) {
                            card3_sub = 1;
                            if (confirm_mode == CONFIRM_FORCE_RESTART) {
                                confirm_mode = CONFIRM_NONE;
                            }
                            trigger_stop_action = true;
                        }
                    } else if (rect_contains(layout.start_btn, tx, ty)) {
                        if (!connected) {
                            trigger_start_action = true;
                        } else {
                            trigger_stop_action = true;
                        }
                    }
                } else if (confirm_mode != CONFIRM_NONE) {
                    confirm_mode = CONFIRM_NONE;
                    snprintf(status, sizeof(status), "Action cancelled.");
                    status_kind = STATUS_INFO;
                    dirty = true;
                }
            }
        }
        touch_prev = touch_now;

        /* Plugin Start / Restart / Stop actions via kaiHEN PR #63 (with legacy fallback) */
        if (trigger_start_action) {
            confirm_mode = CONFIRM_NONE;
            if (has_hotreload) {
                query_plugin_hotreload_state(&plugin_state, &plugin_pid, &has_hotreload);
            }
            snprintf(status, sizeof(status),
                     has_hotreload ? "Starting OunceDVR plugin from SD..." : "Reconnecting to OunceDVR plugin...");
            status_kind = STATUS_INFO;
            {
                u32 stride = 0;
                u32* fb_ptr = (u32*)framebufferBegin(&fb, &stride);
                if (fb_ptr != NULL) {
                    if (stride >= (u32)(FB_W * 4) && (stride & 3u) == 0u) {
                        render_ui_frame(fb_ptr, stride / 4u, &layout,
                                        &cfg, br_idx, ip_str, connected, settings_loaded,
                                        has_hotreload, plugin_state, cursor, card3_sub, confirm_mode,
                                        status, status_kind);
                    }
                    framebufferEnd(&fb);
                }
            }
            bool ok = true;
            if (has_hotreload) {
                bool still_running = false, unsupported = false;
                char err_msg[140] = {0};
                HenPluginAction start_act = (plugin_state == HenPluginState_Stopped)
                                                ? HenPluginAction_Start
                                                : HenPluginAction_Restart;
                ok = run_plugin_hot_action(start_act, err_msg, sizeof(err_msg),
                                           &still_running, &unsupported);
                if (unsupported) has_hotreload = false;
                if (!ok) {
                    if (still_running) {
                        confirm_mode = CONFIRM_FORCE_RESTART;
                        card3_sub = 0;
                        plugin_state = HenPluginState_Closing;
                    } else if (has_hotreload) {
                        query_plugin_hotreload_state(&plugin_state, &plugin_pid, &has_hotreload);
                    }
                    snprintf(status, sizeof(status), "%s", err_msg);
                    status_kind = STATUS_ERR;
                }
            }
            if (ok) {
                for (int tries = 0; tries < 20; tries++) {
                    if (R_SUCCEEDED(open_streamer_plugin(&srv))) {
                        connected = true;
                        break;
                    }
                    svcSleepThread(50000000ULL);
                }
                if (connected) {
                    query_plugin_hotreload_state(&plugin_state, &plugin_pid, &has_hotreload);
                    if (R_SUCCEEDED(serviceDispatchOut(&srv, S2_RELAY_CMD_GET_SETTINGS, cfg))) {
                        settings_loaded = true;
                        br_idx = find_bitrate_idx(cfg.bitrate_mbps);
                        snprintf(status, sizeof(status),
                                 "OunceDVR started & connected (PID %lu)!", (unsigned long)plugin_pid);
                        status_kind = STATUS_OK;
                    } else {
                        snprintf(status, sizeof(status), "Started, but GET_SETTINGS failed");
                        status_kind = STATUS_ERR;
                    }
                    last_refresh_ns = armTicksToNs(armGetSystemTick());
                } else {
                    if (has_hotreload) {
                        query_plugin_hotreload_state(&plugin_state, &plugin_pid, &has_hotreload);
                    }
                    snprintf(status, sizeof(status), "Started plugin, but OpenPlugin timed out");
                    status_kind = STATUS_ERR;
                }
            }
            dirty = true;
        } else if (trigger_restart_action) {
            HenPluginAction act = (confirm_mode == CONFIRM_FORCE_RESTART)
                                      ? HenPluginAction_ForceRestart
                                      : HenPluginAction_Restart;
            confirm_mode = CONFIRM_NONE;
            snprintf(status, sizeof(status),
                     act == HenPluginAction_ForceRestart
                         ? "Force-restarting OunceDVR plugin..."
                         : "Restarting OunceDVR plugin from SD...");
            status_kind = STATUS_INFO;
            {
                u32 stride = 0;
                u32* fb_ptr = (u32*)framebufferBegin(&fb, &stride);
                if (fb_ptr != NULL) {
                    if (stride >= (u32)(FB_W * 4) && (stride & 3u) == 0u) {
                        render_ui_frame(fb_ptr, stride / 4u, &layout,
                                        &cfg, br_idx, ip_str, connected, settings_loaded,
                                        has_hotreload, plugin_state, cursor, card3_sub, confirm_mode,
                                        status, status_kind);
                    }
                    framebufferEnd(&fb);
                }
            }
            if (connected) {
                serviceClose(&srv);
                connected = false;
                settings_loaded = false;
            }
            bool still_running = false, unsupported = false;
            char err_msg[140] = {0};
            if (run_plugin_hot_action(act, err_msg, sizeof(err_msg), &still_running, &unsupported)) {
                for (int tries = 0; tries < 20; tries++) {
                    if (R_SUCCEEDED(open_streamer_plugin(&srv))) {
                        connected = true;
                        break;
                    }
                    svcSleepThread(50000000ULL);
                }
                if (connected) {
                    query_plugin_hotreload_state(&plugin_state, &plugin_pid, &has_hotreload);
                    if (R_SUCCEEDED(serviceDispatchOut(&srv, S2_RELAY_CMD_GET_SETTINGS, cfg))) {
                        settings_loaded = true;
                        br_idx = find_bitrate_idx(cfg.bitrate_mbps);
                        snprintf(status, sizeof(status),
                                 "Hot-restarted OunceDVR from SD (PID %lu)!", (unsigned long)plugin_pid);
                        status_kind = STATUS_OK;
                    } else {
                        snprintf(status, sizeof(status), "Restarted, but GET_SETTINGS failed");
                        status_kind = STATUS_ERR;
                    }
                    last_refresh_ns = armTicksToNs(armGetSystemTick());
                } else {
                    query_plugin_hotreload_state(&plugin_state, &plugin_pid, &has_hotreload);
                    snprintf(status, sizeof(status), "Restart finished, but OpenPlugin failed");
                    status_kind = STATUS_ERR;
                }
            } else {
                if (unsupported) has_hotreload = false;
                if (still_running) {
                    confirm_mode = CONFIRM_FORCE_RESTART;
                    card3_sub = 0;
                    plugin_state = HenPluginState_Closing;
                } else if (has_hotreload) {
                    query_plugin_hotreload_state(&plugin_state, &plugin_pid, &has_hotreload);
                }
                /* Re-open existing instance if it's still published */
                if (R_SUCCEEDED(open_streamer_plugin(&srv))) {
                    connected = true;
                    settings_loaded = R_SUCCEEDED(serviceDispatchOut(&srv, S2_RELAY_CMD_GET_SETTINGS, cfg));
                    if (settings_loaded) {
                        br_idx = find_bitrate_idx(cfg.bitrate_mbps);
                    }
                }
                snprintf(status, sizeof(status), "%s", err_msg);
                status_kind = STATUS_ERR;
            }
            dirty = true;
        } else if (trigger_stop_action) {
            if (confirm_mode != CONFIRM_STOP && confirm_mode != CONFIRM_FORCE_STOP) {
                confirm_mode = CONFIRM_STOP;
                snprintf(status, sizeof(status), "Press A again to confirm stopping OunceDVR");
                status_kind = STATUS_ERR;
                dirty = true;
            } else {
                HenPluginAction act = (confirm_mode == CONFIRM_FORCE_STOP)
                                          ? HenPluginAction_ForceStop
                                          : HenPluginAction_Stop;
                confirm_mode = CONFIRM_NONE;
                snprintf(status, sizeof(status),
                         act == HenPluginAction_ForceStop
                             ? "Force-stopping OunceDVR plugin..."
                             : "Stopping OunceDVR plugin cleanly...");
                status_kind = STATUS_INFO;
                {
                    u32 stride = 0;
                    u32* fb_ptr = (u32*)framebufferBegin(&fb, &stride);
                    if (fb_ptr != NULL) {
                        if (stride >= (u32)(FB_W * 4) && (stride & 3u) == 0u) {
                            render_ui_frame(fb_ptr, stride / 4u, &layout,
                                            &cfg, br_idx, ip_str, connected, settings_loaded,
                                            has_hotreload, plugin_state, cursor, card3_sub, confirm_mode,
                                            status, status_kind);
                        }
                        framebufferEnd(&fb);
                    }
                }
                if (connected) {
                    serviceClose(&srv);
                    connected = false;
                    settings_loaded = false;
                }
                bool stopped = false;
                if (has_hotreload) {
                    bool still_running = false, unsupported = false;
                    char err_msg[140] = {0};
                    stopped = run_plugin_hot_action(act, err_msg, sizeof(err_msg),
                                                    &still_running, &unsupported);
                    if (unsupported) {
                        has_hotreload = false;
                    } else if (stopped) {
                        plugin_state = HenPluginState_Stopped;
                        plugin_pid = 0;
                        snprintf(status, sizeof(status),
                                 "Plugin stopped cleanly! Press Start Plugin anytime to reload.");
                        status_kind = STATUS_OK;
                    } else {
                        if (still_running) {
                            confirm_mode = CONFIRM_FORCE_STOP;
                            card3_sub = 1;
                            plugin_state = HenPluginState_Closing;
                        } else {
                            query_plugin_hotreload_state(&plugin_state, &plugin_pid, &has_hotreload);
                        }
                        if (R_SUCCEEDED(open_streamer_plugin(&srv))) {
                            connected = true;
                            settings_loaded = R_SUCCEEDED(serviceDispatchOut(&srv, S2_RELAY_CMD_GET_SETTINGS, cfg));
                            if (settings_loaded) {
                                br_idx = find_bitrate_idx(cfg.bitrate_mbps);
                            }
                        }
                        snprintf(status, sizeof(status), "%s", err_msg);
                        status_kind = STATUS_ERR;
                    }
                }
                if (!has_hotreload && !stopped) {
                    char stop_err[128] = {0};
                    if (stop_streamer_plugin_via_ctrl(stop_err, sizeof(stop_err))) {
                        plugin_state = HenPluginState_Stopped;
                        plugin_pid = 0;
                        snprintf(status, sizeof(status),
                                 "Plugin stopped cleanly! (Update kaiHEN for Start without reboot)");
                        status_kind = STATUS_OK;
                    } else {
                        snprintf(status, sizeof(status), "%s", stop_err);
                        status_kind = STATUS_ERR;
                    }
                }
                dirty = true;
            }
        } else if (changed) {
            Result src = serviceDispatchIn(&srv, S2_RELAY_CMD_SET_SETTINGS, cfg);
            if (R_SUCCEEDED(src)) {
                status_kind = STATUS_OK;
                if (changed_item == 0 && !cfg.usb_enabled) {
                    snprintf(status, sizeof(status), "USB-C OFF (usb:ds released - ounce-mtp & Album USB ready!)");
                } else if (changed_item == 0 && cfg.usb_enabled) {
                    snprintf(status, sizeof(status), "USB-C ON (VID=1209 PID=BEEB active on bottom USB-C port)");
                } else {
                    snprintf(status, sizeof(status), "Saved! (USB=%s, Home=%s, Bitrate=%u Mbps)",
                             cfg.usb_enabled ? "ON" : "OFF",
                             cfg.home_720p ? "720p" : "1080p",
                             cfg.bitrate_mbps);
                }
                /* Refresh live state */
                S2RelaySettings live = {0};
                if (R_SUCCEEDED(serviceDispatchOut(&srv, S2_RELAY_CMD_GET_SETTINGS, live))) {
                    cfg.usb_state = live.usb_state;
                }
                last_refresh_ns = armTicksToNs(armGetSystemTick());
            } else {
                cfg = prev_cfg;
                br_idx = prev_br_idx;
                snprintf(status, sizeof(status), "SET_SETTINGS failed: 0x%x", src);
                status_kind = STATUS_ERR;
            }
            dirty = true;
        } else if (connected) {
            u64 now_ns = armTicksToNs(armGetSystemTick());
            if (now_ns - last_refresh_ns >= 500000000ULL) {
                last_refresh_ns = now_ns;
                S2RelaySettings live = {0};
                Result lrc = serviceDispatchOut(&srv, S2_RELAY_CMD_GET_SETTINGS, live);
                if (R_SUCCEEDED(lrc)) {
                    if (!settings_loaded ||
                        live.usb_state != cfg.usb_state ||
                        live.usb_enabled != cfg.usb_enabled ||
                        live.home_720p != cfg.home_720p ||
                        live.bitrate_mbps != cfg.bitrate_mbps) {
                        bool was_loaded = settings_loaded;
                        cfg = live;
                        br_idx = find_bitrate_idx(cfg.bitrate_mbps);
                        settings_loaded = true;
                        if (!was_loaded) {
                            status_kind = STATUS_OK;
                            snprintf(status, sizeof(status), "Connected - settings synced.");
                        }
                        dirty = true;
                    }
                } else if (lrc == KERNELRESULT(ConnectionClosed)) {
                    serviceClose(&srv);
                    connected = false;
                    settings_loaded = false;
                    if (has_hotreload) {
                        query_plugin_hotreload_state(&plugin_state, &plugin_pid, &has_hotreload);
                    } else {
                        plugin_state = HenPluginState_Stopped;
                        plugin_pid = 0;
                    }
                    snprintf(status, sizeof(status),
                             plugin_state == HenPluginState_Closing
                                 ? "OunceDVR plugin is closing - wait or Force Stop/Restart."
                                 : "OunceDVR plugin disconnected - press Start Plugin to reload.");
                    status_kind = STATUS_INFO;
                    dirty = true;
                }
            }
        }

        if (dirty) {
            dirty = false;
            u32 stride = 0;
            u32* fb_ptr = (u32*)framebufferBegin(&fb, &stride);
            if (fb_ptr != NULL) {
                if (stride >= (u32)(FB_W * 4) && (stride & 3u) == 0u) {
                    render_ui_frame(fb_ptr, stride / 4u, &layout,
                                    &cfg, br_idx, ip_str, connected, settings_loaded,
                                    has_hotreload, plugin_state, cursor, card3_sub, confirm_mode,
                                    status, status_kind);
                }
                framebufferEnd(&fb);
            }
        }

        svcSleepThread(16000000ULL);
    }

    if (connected) serviceClose(&srv);
    framebufferClose(&fb);
    return 0;
}
