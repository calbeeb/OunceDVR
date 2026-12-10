// SPDX-License-Identifier: MIT
// Cross-Platform Switch 2 Live Viewer (Windows / macOS / Linux)
// Stack: Pure C11 + SDL2 (Video + Audio + Zero-Dependency Built-in GUI) + FFmpeg (+ optional libusb-1.0)
//
// Protocols:
//   - TCP :9091 / USB-C 1209:BEEB (S2ST):
//       codec=1 : Full Baseline MJPEG
//       codec=2 : Annex-B H.264 (Switch 2 / Switch 1 / hbmenu 1080p HW NVENC)
//       codec=3 : 1D Dirty-Strip Delta MJPEG
//       codec=4 : 8x6 2D Shared-Header Dirty-Tile Delta MJPEG (Home Screen & OS Overlays)
//   - TCP :9092 / USB-C 1209:BEEB (SW2A):
//       Raw interleaved 48 kHz 16-bit signed little-endian stereo PCM (ScoopVideo)
//
// Hotkeys (suppressed while Switch IP field is focused):
//   Tab           : Toggle live Settings Drawer
//   F / Alt+Enter : Toggle fullscreen
//   M             : Mute / unmute audio
//   Up / Down     : Increase / decrease audio volume (+/-5%)
//   R / 7         : Toggle Home Screen 720p / 1080p tiles (game H.264 stays 1080p)
//   [ / ] (- / =) : Decrease / increase game H.264 bitrate (4 / 6 / 8 / 10 / 14 / 20 / 30 / 50 / 75 / 100 Mbps)
//   V             : Toggle VSync
//   Esc           : Unfocus IP -> close Settings Drawer -> exit fullscreen -> quit
//   Q             : Quit

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define INVALID_SOCK INVALID_SOCKET
#define CLOSE_SOCK(s) closesocket(s)
#else
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
typedef int sock_t;
#define INVALID_SOCK (-1)
#define CLOSE_SOCK(s) close(s)
#endif

#define SDL_MAIN_HANDLED
#include <SDL.h>
#include "viewer_font_atlas.h"
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#ifdef HAVE_LIBUSB
#if defined(__has_include)
#if __has_include(<libusb-1.0/libusb.h>)
#include <libusb-1.0/libusb.h>
#else
#include <libusb.h>
#endif
#else
#include <libusb-1.0/libusb.h>
#endif
#endif

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define S2_MAGIC            0x54533253u /* "S2ST" */
#define SW2A_MAGIC          0x53573241u /* "SW2A" */
#define S2_USB_VID          0x1209u
#define S2_USB_PID          0xBEEBu
#define S2_USB_EP_OUT       0x01u
#define S2_USB_EP_IN        0x81u
#define S2_USB_CMD_START    0x54525453u /* "STRT" */
#define S2_USB_CMD_STOP     0x504F5453u /* "STOP" */
#define S2_USB_CMD_RES      0x20534552u /* "RES " */
#define S2_USB_CMD_BRAT     0x54415242u /* "BRAT" */
#define CODEC_MJPEG         1u
#define CODEC_H264          2u
#define CODEC_DELTA_STRIP   3u
#define CODEC_DELTA_TILE    4u

#define MAX_FRAME_DIM       4096
#define SWS_CACHE_SLOTS     4
#define AUDIO_RING_CAP      131072u     /* ~682 ms of 48 kHz stereo s16le (safe for 8192 B BT/PipeWire callbacks) */
#define AUDIO_BLOCK_BYTES   3840u       /* 20 ms (960 frames * 4 bytes) */
#define TCP_IDLE_TIMEOUT_MS 5000

static const int kBitratePresets[] = { 4, 6, 8, 10, 14, 20, 30, 50, 75, 100 };
#define NUM_BITRATE_PRESETS ((int)(sizeof(kBitratePresets) / sizeof(kBitratePresets[0])))

static int bitrate_nearest_idx(int mbps) {
    int best = 4; /* default 14 Mbps */
    int best_diff = INT_MAX;
    for (int i = 0; i < NUM_BITRATE_PRESETS; i++) {
        int d = abs(kBitratePresets[i] - mbps);
        if (d < best_diff) {
            best_diff = d;
            best = i;
        }
    }
    return best;
}

static uint16_t rd_u16le(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_u32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void interruptible_sleep(SDL_atomic_t* running, int total_ms) {
    int elapsed = 0;
    while (elapsed < total_ms && SDL_AtomicGet(running) != 0) {
        int step = (total_ms - elapsed > 50) ? 50 : (total_ms - elapsed);
        SDL_Delay((Uint32)step);
        elapsed += step;
    }
}

static void show_fatal_error(SDL_Window* win, const char* msg) {
    fprintf(stderr, "%s\n", msg);
    (void)SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "OunceDVR", msg, win);
}

/* --- Networking Helpers --- */

static bool set_sock_nonblocking(sock_t fd, bool nonblocking) {
#ifdef _WIN32
    u_long mode = nonblocking ? 1UL : 0UL;
    return ioctlsocket(fd, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    if (nonblocking) flags |= O_NONBLOCK;
    else flags &= ~O_NONBLOCK;
    return fcntl(fd, F_SETFL, flags) == 0;
#endif
}

static void set_sock_timeouts_ms(sock_t fd, int timeout_ms) {
#ifdef _WIN32
    DWORD tv = (DWORD)timeout_ms;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
#else
    struct timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

static SDL_atomic_t g_dns_inflight;

static bool dns_inflight_try_acquire(void) {
    for (;;) {
        int cur = SDL_AtomicGet(&g_dns_inflight);
        if (cur >= 4) return false;
        if (SDL_AtomicCAS(&g_dns_inflight, cur, cur + 1)) return true;
    }
}

typedef struct {
    SDL_mutex*       mtx;
    SDL_cond*        cv;
    char             host[128];
    char             port_str[16];
    struct addrinfo* res;
    int              rc;
    bool             done;
    bool             abandoned;
} AsyncResolveReq;

static void async_resolve_free(AsyncResolveReq* req) {
    if (!req) return;
    if (req->res) freeaddrinfo(req->res);
    if (req->cv)  SDL_DestroyCond(req->cv);
    if (req->mtx) SDL_DestroyMutex(req->mtx);
    free(req);
}

static int SDLCALL async_resolve_thread(void* varg) {
    AsyncResolveReq* req = (AsyncResolveReq*)varg;
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    struct addrinfo* out = NULL;
    int rc = getaddrinfo(req->host, req->port_str, &hints, &out);

    SDL_LockMutex(req->mtx);
    req->res  = out;
    req->rc   = rc;
    req->done = true;
    bool destroy_now = req->abandoned;
    SDL_CondSignal(req->cv);
    SDL_UnlockMutex(req->mtx);

    if (destroy_now) {
        async_resolve_free(req);
    }
    SDL_AtomicAdd(&g_dns_inflight, -1);
    return 0;
}

static struct addrinfo* resolve_host_interruptible(const char* host, const char* port_str, SDL_atomic_t* running) {
    char clean_host[128];
    size_t hlen = strlen(host);
    if (hlen >= 3u && host[0] == '[' && host[hlen - 1u] == ']') {
        size_t inner = hlen - 2u;
        if (inner >= sizeof(clean_host)) inner = sizeof(clean_host) - 1u;
        memcpy(clean_host, host + 1, inner);
        clean_host[inner] = '\0';
    } else {
        snprintf(clean_host, sizeof(clean_host), "%.127s", host);
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags    = AI_NUMERICHOST;

    /* Fast path: numeric IPv4/IPv6 literals never block on DNS/mDNS */
    struct addrinfo* res = NULL;
    if (getaddrinfo(clean_host, port_str, &hints, &res) == 0 && res) {
        return res;
    }
    if (SDL_AtomicGet(running) == 0) return NULL;
    if (!dns_inflight_try_acquire()) return NULL;

    AsyncResolveReq* req = (AsyncResolveReq*)calloc(1u, sizeof(*req));
    if (!req) {
        SDL_AtomicAdd(&g_dns_inflight, -1);
        return NULL;
    }
    req->mtx = SDL_CreateMutex();
    req->cv  = SDL_CreateCond();
    if (!req->mtx || !req->cv) {
        async_resolve_free(req);
        SDL_AtomicAdd(&g_dns_inflight, -1);
        return NULL;
    }
    snprintf(req->host, sizeof(req->host), "%.127s", clean_host);
    snprintf(req->port_str, sizeof(req->port_str), "%.15s", port_str);

    SDL_Thread* thr = SDL_CreateThread(async_resolve_thread, "s2_dns", req);
    if (!thr) {
        async_resolve_free(req);
        SDL_AtomicAdd(&g_dns_inflight, -1);
        return NULL;
    }
    SDL_DetachThread(thr);

    /* Wait up to 4000 ms in 100 ms slices so Disconnect/Quit is instant even on slow .local mDNS */
    SDL_LockMutex(req->mtx);
    for (int slice = 0; slice < 40 && !req->done && SDL_AtomicGet(running) != 0; slice++) {
        SDL_CondWaitTimeout(req->cv, req->mtx, 100u);
    }
    if (req->done) {
        res = (req->rc == 0) ? req->res : NULL;
        if (res) req->res = NULL;
        SDL_UnlockMutex(req->mtx);
        async_resolve_free(req);
        return res;
    }
    req->abandoned = true;
    SDL_UnlockMutex(req->mtx);
    return NULL;
}

static sock_t open_tcp_client(const char* host, uint16_t port, int rcvbuf_bytes, SDL_atomic_t* running) {
    if (!host || host[0] == '\0' || port == 0u) return INVALID_SOCK;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    struct addrinfo* res = resolve_host_interruptible(host, port_str, running);
    if (!res) return INVALID_SOCK;

    sock_t connected_fd = INVALID_SOCK;
    for (struct addrinfo* rp = res; rp != NULL && SDL_AtomicGet(running) != 0; rp = rp->ai_next) {
        sock_t fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd == INVALID_SOCK) continue;
#ifndef _WIN32
        if (fd >= FD_SETSIZE) {
            CLOSE_SOCK(fd);
            continue;
        }
#endif
        if (rcvbuf_bytes > 0) {
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char*)&rcvbuf_bytes, sizeof(rcvbuf_bytes));
        }
        if (!set_sock_nonblocking(fd, true)) {
            CLOSE_SOCK(fd);
            continue;
        }

#ifdef _WIN32
        int rc = connect(fd, rp->ai_addr, (int)rp->ai_addrlen);
#else
        int rc = connect(fd, rp->ai_addr, (socklen_t)rp->ai_addrlen);
#endif
        bool ok = false;
        if (rc == 0) {
            ok = true;
        } else {
#ifdef _WIN32
            int err = WSAGetLastError();
            bool in_progress = (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS);
#else
            int err = errno;
            bool in_progress = (err == EINPROGRESS || err == EWOULDBLOCK);
#endif
            if (in_progress) {
                /* Wait up to 3000 ms in 150 ms slices so Disconnect/Quit is immediate */
                for (int slice = 0; slice < 20 && SDL_AtomicGet(running) != 0; slice++) {
                    fd_set wfds, efds;
                    FD_ZERO(&wfds);
                    FD_ZERO(&efds);
                    FD_SET(fd, &wfds);
                    FD_SET(fd, &efds);
                    struct timeval tv = { .tv_sec = 0, .tv_usec = 150000 };
#ifdef _WIN32
                    int sr = select(0, NULL, &wfds, &efds, &tv);
#else
                    int sr = select(fd + 1, NULL, &wfds, &efds, &tv);
#endif
                    if (sr == 0) continue;
                    if (sr < 0) {
#ifdef _WIN32
                        if (WSAGetLastError() == WSAEINTR) continue;
#else
                        if (errno == EINTR) continue;
#endif
                        break;
                    }
                    int so_err = 0;
                    socklen_t so_len = (socklen_t)sizeof(so_err);
                    if (FD_ISSET(fd, &wfds) && !FD_ISSET(fd, &efds) &&
                        getsockopt(fd, SOL_SOCKET, SO_ERROR, (char*)&so_err, &so_len) == 0 && so_err == 0) {
                        ok = true;
                    }
                    break;
                }
            }
        }

        if (ok) {
            set_sock_nonblocking(fd, false);
            set_sock_timeouts_ms(fd, 250);
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
            setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, (const char*)&one, sizeof(one));
#ifdef _WIN32
            {
                struct tcp_keepalive ka;
                ka.onoff             = 1;
                ka.keepalivetime     = 5000;
                ka.keepaliveinterval = 2000;
                DWORD bytes_ret = 0;
                (void)WSAIoctl(fd, SIO_KEEPALIVE_VALS, &ka, (DWORD)sizeof(ka),
                               NULL, 0, &bytes_ret, NULL, NULL);
            }
#elif defined(__APPLE__)
            {
                int keepidle = 5, keepintvl = 2, keepcnt = 3;
#ifdef TCP_KEEPALIVE
                (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &keepidle, sizeof(keepidle));
#endif
#ifdef TCP_KEEPINTVL
                (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl, sizeof(keepintvl));
#endif
#ifdef TCP_KEEPCNT
                (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keepcnt, sizeof(keepcnt));
#endif
                (void)keepidle;
                (void)keepintvl;
                (void)keepcnt;
            }
#else
            {
                int keepidle = 5, keepintvl = 2, keepcnt = 3;
#ifdef TCP_KEEPIDLE
                (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &keepidle, sizeof(keepidle));
#endif
#ifdef TCP_KEEPINTVL
                (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl, sizeof(keepintvl));
#endif
#ifdef TCP_KEEPCNT
                (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keepcnt, sizeof(keepcnt));
#endif
                (void)keepidle;
                (void)keepintvl;
                (void)keepcnt;
            }
#endif
            connected_fd = fd;
            break;
        }
        CLOSE_SOCK(fd);
    }

    freeaddrinfo(res);
    return connected_fd;
}

static bool recv_exact(sock_t fd, uint8_t* dst, size_t len, SDL_atomic_t* running,
                       int idle_timeout_ms, SDL_atomic_t* cancel_gen, int expected_gen) {
    size_t got = 0;
    int idle_ms = 0;
    while (got < len && SDL_AtomicGet(running) != 0) {
        if (cancel_gen && SDL_AtomicGet(cancel_gen) != expected_gen) {
            return false;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
#ifdef _WIN32
        int sr = select(0, &rfds, NULL, NULL, &tv);
#else
        int sr = select(fd + 1, &rfds, NULL, NULL, &tv);
#endif
        if (sr == 0) {
            if (idle_timeout_ms > 0) {
                idle_ms += 200;
                if (idle_ms >= idle_timeout_ms) {
                    return false;
                }
            }
            continue;
        }
        if (sr < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEINTR) continue;
#else
            if (errno == EINTR) continue;
#endif
            return false;
        }

        size_t rem = len - got;
        if (rem > (size_t)INT_MAX) rem = (size_t)INT_MAX;
#ifdef _WIN32
        int n = recv(fd, (char*)(dst + got), (int)rem, 0);
        if (n == 0) return false;
        if (n < 0) {
            int err = WSAGetLastError();
            if (err == WSAEINTR || err == WSAEWOULDBLOCK || err == WSAETIMEDOUT) continue;
            return false;
        }
        got += (size_t)n;
        idle_ms = 0;
#else
        ssize_t n = recv(fd, dst + got, rem, 0);
        if (n == 0) return false;
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return false;
        }
        got += (size_t)n;
        idle_ms = 0;
#endif
    }
    return got == len;
}

/* --- Jitter-buffered 48 kHz s16le stereo audio (SDL2 Audio) --- */

typedef struct {
    SDL_mutex*        mtx;
    uint8_t           ring[AUDIO_RING_CAP];
    uint32_t          rpos;
    uint32_t          wpos;
    uint32_t          avail;
    uint32_t          cb_bytes;
    int               last_vol;
    bool              primed;
    bool              usb_mode;
    SDL_atomic_t      muted;
    SDL_atomic_t      volume_pct;
    SDL_atomic_t      dev_open;
    SDL_AudioDeviceID dev;
} AudioState;

static void audio_flush_ring(AudioState* a) {
    if (!a || !a->mtx) return;
    SDL_LockMutex(a->mtx);
    a->rpos     = 0u;
    a->wpos     = 0u;
    a->avail    = 0u;
    a->primed   = false;
    a->last_vol = 0;
    SDL_UnlockMutex(a->mtx);
}

static void audio_set_mode_and_flush(AudioState* a, bool usb_mode) {
    if (!a || !a->mtx) return;
    SDL_LockMutex(a->mtx);
    a->rpos     = 0u;
    a->wpos     = 0u;
    a->avail    = 0u;
    a->primed   = false;
    a->last_vol = 0;
    a->usb_mode = usb_mode;
    SDL_UnlockMutex(a->mtx);
}

static void SDLCALL audio_sdl_callback(void* userdata, Uint8* stream, int len) {
    AudioState* a = (AudioState*)userdata;
    if (len <= 0) return;
    uint32_t need = (uint32_t)len;
    SDL_LockMutex(a->mtx);
    if (need > a->cb_bytes) {
        a->cb_bytes = need;
    }
    if (!a->primed) {
        uint32_t prime_min = a->usb_mode ? AUDIO_BLOCK_BYTES : (AUDIO_BLOCK_BYTES * 2u);
        if (need > prime_min) prime_min = need;
        if (a->avail >= prime_min) {
            a->primed = true;
        } else {
            a->last_vol = 0;
            SDL_UnlockMutex(a->mtx);
            memset(stream, 0, need);
            return;
        }
    }
    bool is_muted = (SDL_AtomicGet(&a->muted) != 0);
    int vol = SDL_AtomicGet(&a->volume_pct);
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    int target_vol = is_muted ? 0 : vol;
    int start_vol  = a->last_vol;

    if (a->avail < need) {
        /* Gentle fade-out across any remaining buffered samples instead of a hard click */
        uint32_t rem = a->avail & ~3u;
        if (rem >= 4u && start_vol > 0) {
            uint32_t first = AUDIO_RING_CAP - a->rpos;
            if (first > rem) first = rem;
            memcpy(stream, a->ring + a->rpos, first);
            if (first < rem) {
                memcpy(stream + first, a->ring, rem - first);
            }
            memset(stream + rem, 0, need - rem);
            a->rpos     = 0u;
            a->wpos     = 0u;
            a->avail    = 0u;
            a->primed   = false;
            a->last_vol = 0;
            SDL_UnlockMutex(a->mtx);

            uint32_t nframes = rem / 4u;
            for (uint32_t f = 0u; f < nframes; f++) {
                int32_t gain = (int32_t)(((int64_t)start_vol * (int64_t)(nframes - f)) / (int64_t)nframes);
                for (uint32_t ch = 0u; ch < 2u; ch++) {
                    size_t off = (size_t)(f * 4u + ch * 2u);
                    uint16_t u = (uint16_t)stream[off] | ((uint16_t)stream[off + 1u] << 8);
                    int16_t s = (int16_t)u;
                    int16_t out = (int16_t)(((int32_t)s * gain) / 100);
                    uint16_t ou = (uint16_t)out;
                    stream[off]      = (uint8_t)(ou & 0xFFu);
                    stream[off + 1u] = (uint8_t)((ou >> 8) & 0xFFu);
                }
            }
            return;
        }
        a->rpos     = 0u;
        a->wpos     = 0u;
        a->avail    = 0u;
        a->primed   = false;
        a->last_vol = 0;
        SDL_UnlockMutex(a->mtx);
        memset(stream, 0, need);
        return;
    }

    uint32_t first = AUDIO_RING_CAP - a->rpos;
    if (first > need) first = need;
    bool need_scale = false;
    if (start_vol == 0 && target_vol == 0) {
        memset(stream, 0, need);
    } else {
        memcpy(stream, a->ring + a->rpos, first);
        if (first < need) {
            memcpy(stream + first, a->ring, need - first);
        }
        need_scale = (start_vol != 100 || target_vol != 100);
    }
    a->rpos = (a->rpos + need) % AUDIO_RING_CAP;
    a->avail -= need;
    a->last_vol = target_vol;
    SDL_UnlockMutex(a->mtx);

    if (need_scale) {
        uint32_t nframes = need / 4u;
        if (nframes == 0u) return;
        for (uint32_t f = 0u; f < nframes; f++) {
            int32_t gain = (start_vol == target_vol)
                ? (int32_t)target_vol
                : (int32_t)(start_vol + ((int64_t)(target_vol - start_vol) * (int64_t)f) / (int64_t)nframes);
            for (uint32_t ch = 0u; ch < 2u; ch++) {
                size_t off = (size_t)(f * 4u + ch * 2u);
                uint16_t u = (uint16_t)stream[off] | ((uint16_t)stream[off + 1u] << 8);
                int16_t s = (int16_t)u;
                int16_t out = (int16_t)(((int32_t)s * gain) / 100);
                uint16_t ou = (uint16_t)out;
                stream[off]      = (uint8_t)(ou & 0xFFu);
                stream[off + 1u] = (uint8_t)((ou >> 8) & 0xFFu);
            }
        }
    }
}

static void audio_push_pcm(AudioState* a, const uint8_t* pcm, uint32_t len) {
    uint32_t aligned = len & ~3u;
    if (!a || !a->mtx || aligned < 4u || SDL_AtomicGet(&a->dev_open) == 0) return;
    SDL_LockMutex(a->mtx);
    uint32_t min_keep    = (a->cb_bytes > 0u) ? (a->cb_bytes * 2u) : (AUDIO_BLOCK_BYTES * 2u);
    uint32_t keep_target = a->usb_mode ? ((AUDIO_BLOCK_BYTES * 3u) / 2u) : (AUDIO_BLOCK_BYTES * 3u); /* 30 ms / 60 ms */
    if (keep_target < min_keep) keep_target = min_keep;
    uint32_t max_target  = a->usb_mode ? (AUDIO_BLOCK_BYTES * 4u)        : (AUDIO_BLOCK_BYTES * 8u); /* 80 ms / 160 ms */
    if (max_target < keep_target + min_keep) max_target = keep_target + min_keep;
    if (max_target > AUDIO_RING_CAP - 4u)    max_target = AUDIO_RING_CAP - 4u;
    if (keep_target > max_target)            keep_target = max_target;
    if (a->avail + aligned > max_target) {
        uint32_t drop = (a->avail + aligned) - keep_target;
        drop &= ~3u;
        if (drop > a->avail) drop = a->avail;
        a->rpos = (a->rpos + drop) % AUDIO_RING_CAP;
        a->avail -= drop;
    }
    uint32_t to_write = AUDIO_RING_CAP - a->avail;
    if (to_write > aligned) to_write = aligned;
    if (to_write > 0u) {
        uint32_t first = AUDIO_RING_CAP - a->wpos;
        if (first > to_write) first = to_write;
        memcpy(a->ring + a->wpos, pcm, first);
        if (first < to_write) {
            memcpy(a->ring, pcm + first, to_write - first);
        }
        a->wpos = (a->wpos + to_write) % AUDIO_RING_CAP;
        a->avail += to_write;
    }
    SDL_UnlockMutex(a->mtx);
}

static bool audio_reopen_default(AudioState* a, bool muted, int volume_pct) {
    if (!a || !a->mtx) return false;
    if (a->dev != 0) {
        SDL_AudioDeviceID old_dev = a->dev;
        a->dev = 0;
        SDL_AtomicSet(&a->dev_open, 0);
        SDL_CloseAudioDevice(old_dev);
    }
    audio_flush_ring(a);
    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof(want));
    want.freq     = 48000;
    want.format   = AUDIO_S16LSB;
    want.channels = 2;
    want.samples  = 512;
    want.callback = audio_sdl_callback;
    want.userdata = a;
    SDL_AudioDeviceID nd = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (nd == 0) {
        return false;
    }
    SDL_LockMutex(a->mtx);
    a->cb_bytes = (have.size > 0u) ? (uint32_t)have.size : 2048u;
    a->last_vol = muted ? 0 : volume_pct;
    SDL_UnlockMutex(a->mtx);
    a->dev = nd;
    SDL_AtomicSet(&a->dev_open, 1);
    SDL_PauseAudioDevice(nd, 0);
    return true;
}

/* --- Shared Video Frame Store + Structured Telemetry --- */

typedef enum {
    CONN_DISCONNECTED = 0,
    CONN_CONNECTING   = 1,
    CONN_CONNECTED    = 2,
    CONN_ERROR        = 3
} ConnState;

typedef struct {
    ConnState conn_state;
    bool      is_usb;
    uint16_t  active_codec;
    int       active_bitrate_mbps;
    int       switch_home_720p;   /* -1 = unknown, 0 = 1080p, 1 = 720p */
    int       switch_usb_enabled; /* -1 = unknown, 0 = OFF, 1 = ON */
    int       stream_w;
    int       stream_h;
    double    fps;
    double    mbps;
    char      status_msg[256];
    char      title[160];
} TelemetrySnap;

typedef enum {
    FRAME_FMT_NONE = 0,
    FRAME_FMT_BGRA = 1,
    FRAME_FMT_IYUV = 2
} FramePixFmt;

typedef struct {
    SDL_mutex*   mtx;
    FramePixFmt  fmt;
    uint8_t*     bgra;
    int          bgra_w;
    int          bgra_h;
    uint8_t*     yuv;
    size_t       yuv_cap;
    int          width;
    int          height;
    uint64_t     seq;
    ConnState    conn_state;
    bool         is_usb;
    uint16_t     active_codec;
    int          active_bitrate_mbps;
    int          switch_home_720p;   /* -1 = unknown, 0 = 1080p, 1 = 720p */
    int          switch_usb_enabled; /* -1 = unknown, 0 = OFF, 1 = ON */
    int          stream_w;
    int          stream_h;
    double       fps;
    double       mbps;
    char         status_msg[256];
    char         title[160];
    SDL_atomic_t wakeup_pending;
    SDL_atomic_t video_reconnect_gen;
} FrameStore;

static void framestore_signal_wakeup(FrameStore* fs) {
    if (SDL_AtomicCAS(&fs->wakeup_pending, 0, 1)) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.type = SDL_USEREVENT;
        if (SDL_PushEvent(&ev) <= 0) {
            SDL_AtomicSet(&fs->wakeup_pending, 0);
        }
    }
}

static void framestore_set_status(FrameStore* fs, ConnState st, bool is_usb,
                                  const char* title, const char* status_msg) {
    SDL_LockMutex(fs->mtx);
    fs->conn_state = st;
    fs->is_usb     = is_usb;
    if (st != CONN_CONNECTED) {
        fs->fps  = 0.0;
        fs->mbps = 0.0;
    }
    if (title) {
        snprintf(fs->title, sizeof(fs->title), "%.159s", title);
    }
    if (status_msg) {
        snprintf(fs->status_msg, sizeof(fs->status_msg), "%.255s", status_msg);
    }
    SDL_UnlockMutex(fs->mtx);
    framestore_signal_wakeup(fs);
}

static void framestore_reset_telemetry(FrameStore* fs, bool is_usb) {
    SDL_LockMutex(fs->mtx);
    free(fs->bgra);
    fs->bgra          = NULL;
    fs->bgra_w        = 0;
    fs->bgra_h        = 0;
    free(fs->yuv);
    fs->yuv           = NULL;
    fs->yuv_cap       = 0u;
    fs->fmt           = FRAME_FMT_NONE;
    fs->width         = 0;
    fs->height        = 0;
    fs->conn_state          = CONN_DISCONNECTED;
    fs->is_usb              = is_usb;
    fs->active_codec        = 0u;
    fs->active_bitrate_mbps = 0;
    fs->switch_home_720p    = -1;
    fs->switch_usb_enabled  = -1;
    fs->stream_w            = 0;
    fs->stream_h      = 0;
    fs->fps           = 0.0;
    fs->mbps          = 0.0;
    fs->status_msg[0] = '\0';
    snprintf(fs->title, sizeof(fs->title), "OunceDVR");
    SDL_UnlockMutex(fs->mtx);
    framestore_signal_wakeup(fs);
}

static void framestore_ensure(FrameStore* fs, int w, int h) {
    if (w <= 0 || h <= 0 || w > MAX_FRAME_DIM || h > MAX_FRAME_DIM) return;
    if (fs->bgra && fs->bgra_w == w && fs->bgra_h == h) return;
    uint8_t* nb = (uint8_t*)calloc((size_t)w * (size_t)h * 4u, 1u);
    if (!nb) return;
    free(fs->bgra);
    fs->bgra   = nb;
    fs->bgra_w = w;
    fs->bgra_h = h;
}

static void framestore_publish(FrameStore* fs, const uint8_t* bgra, int w, int h,
                               uint16_t codec, bool is_usb, bool update_stats,
                               double fps, double mbps, const char* title) {
    SDL_LockMutex(fs->mtx);
    framestore_ensure(fs, w, h);
    if (fs->bgra && bgra && fs->bgra_w == w && fs->bgra_h == h) {
        memcpy(fs->bgra, bgra, (size_t)w * (size_t)h * 4u);
        fs->fmt    = FRAME_FMT_BGRA;
        fs->width  = w;
        fs->height = h;
        fs->seq++;
    }
    fs->conn_state   = CONN_CONNECTED;
    fs->is_usb       = is_usb;
    fs->active_codec = codec;
    fs->stream_w     = w;
    fs->stream_h     = h;
    if (update_stats) {
        fs->fps  = fps;
        fs->mbps = mbps;
    }
    fs->status_msg[0] = '\0';
    if (title) {
        snprintf(fs->title, sizeof(fs->title), "%.159s", title);
    }
    SDL_UnlockMutex(fs->mtx);
    framestore_signal_wakeup(fs);
}

static void framestore_publish_iyuv(FrameStore* fs, uint8_t** yuv_buf, size_t* yuv_cap,
                                    int w, int h, uint16_t codec, bool is_usb,
                                    bool update_stats, double fps, double mbps, const char* title) {
    SDL_LockMutex(fs->mtx);
    if (yuv_buf && *yuv_buf && yuv_cap && w > 0 && h > 0) {
        uint8_t* old_yuv = fs->yuv;
        size_t   old_cap = fs->yuv_cap;
        fs->yuv     = *yuv_buf;
        fs->yuv_cap = *yuv_cap;
        *yuv_buf    = old_yuv;
        *yuv_cap    = old_cap;
        fs->fmt     = FRAME_FMT_IYUV;
        fs->width   = w;
        fs->height  = h;
        fs->seq++;
    }
    fs->conn_state   = CONN_CONNECTED;
    fs->is_usb       = is_usb;
    fs->active_codec = codec;
    fs->stream_w     = w;
    fs->stream_h     = h;
    if (update_stats) {
        fs->fps  = fps;
        fs->mbps = mbps;
    }
    fs->status_msg[0] = '\0';
    if (title) {
        snprintf(fs->title, sizeof(fs->title), "%.159s", title);
    }
    SDL_UnlockMutex(fs->mtx);
    framestore_signal_wakeup(fs);
}

/* --- FFmpeg Decoders (H.264 Annex-B + MJPEG / 2D Tiles) --- */

typedef struct {
    struct SwsContext* ctx;
    int                w;
    int                h;
    enum AVPixelFormat fmt;
    bool               bt709_limited;
} SwsCacheSlot;

typedef struct {
    AVCodecContext* ctx;
    AVPacket*       pkt;
    AVFrame*        frm;
    SwsCacheSlot    sws_cache[SWS_CACHE_SLOTS];
    int             sws_next_evict;
    bool            need_idr;
} FfDecoder;

static void ffdec_close(FfDecoder* d) {
    for (int i = 0; i < SWS_CACHE_SLOTS; i++) {
        if (d->sws_cache[i].ctx) {
            sws_freeContext(d->sws_cache[i].ctx);
            d->sws_cache[i].ctx = NULL;
        }
        d->sws_cache[i].w = 0;
        d->sws_cache[i].h = 0;
        d->sws_cache[i].fmt = AV_PIX_FMT_NONE;
        d->sws_cache[i].bt709_limited = false;
    }
    d->sws_next_evict = 0;
    if (d->frm) { av_frame_free(&d->frm); }
    if (d->pkt) { av_packet_free(&d->pkt); }
    if (d->ctx) { avcodec_free_context(&d->ctx); }
    d->need_idr = true;
}

static bool ffdec_open(FfDecoder* d, enum AVCodecID id) {
    ffdec_close(d);
    const AVCodec* codec = avcodec_find_decoder(id);
    if (!codec) return false;
    d->ctx = avcodec_alloc_context3(codec);
    if (!d->ctx) return false;
    d->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    if (id == AV_CODEC_ID_H264) {
        d->ctx->thread_count = 4;
        d->ctx->thread_type  = FF_THREAD_SLICE;
    }
    if (avcodec_open2(d->ctx, codec, NULL) < 0) {
        ffdec_close(d);
        return false;
    }
    d->pkt = av_packet_alloc();
    d->frm = av_frame_alloc();
    if (!d->pkt || !d->frm) {
        ffdec_close(d);
        return false;
    }
    d->need_idr = (id == AV_CODEC_ID_H264);
    return true;
}

static void annexb_scan_nals(const uint8_t* data, size_t len, bool* has_idr, bool* has_csd) {
    *has_idr = false;
    *has_csd = false;
    for (size_t i = 0; i + 3 < len; i++) {
        if (data[i] == 0 && data[i + 1] == 0) {
            if (data[i + 2] == 1) {
                uint8_t nt = data[i + 3] & 0x1Fu;
                if (nt == 5u) *has_idr = true;
                else if (nt == 7u || nt == 8u) *has_csd = true;
                i += 2;
            } else if (i + 4 < len && data[i + 2] == 0 && data[i + 3] == 1) {
                uint8_t nt = data[i + 4] & 0x1Fu;
                if (nt == 5u) *has_idr = true;
                else if (nt == 7u || nt == 8u) *has_csd = true;
                i += 3;
            }
        }
    }
}

static enum AVPixelFormat normalize_pix_fmt(enum AVPixelFormat fmt) {
    switch (fmt) {
        case AV_PIX_FMT_YUVJ420P: return AV_PIX_FMT_YUV420P;
        case AV_PIX_FMT_YUVJ422P: return AV_PIX_FMT_YUV422P;
        case AV_PIX_FMT_YUVJ444P: return AV_PIX_FMT_YUV444P;
        case AV_PIX_FMT_YUVJ440P: return AV_PIX_FMT_YUV440P;
        default:                  return fmt;
    }
}

static bool ffdec_frame_to_bgra(FfDecoder* d, uint8_t* dst_bgra, int dst_stride, bool bt709_limited) {
    AVFrame* f = d->frm;
    if (!f || f->width <= 0 || f->height <= 0) return false;
    enum AVPixelFormat norm_fmt = normalize_pix_fmt((enum AVPixelFormat)f->format);

    struct SwsContext* sws = NULL;
    for (int i = 0; i < SWS_CACHE_SLOTS; i++) {
        SwsCacheSlot* s = &d->sws_cache[i];
        if (s->ctx && s->w == f->width && s->h == f->height &&
            s->fmt == norm_fmt && s->bt709_limited == bt709_limited) {
            sws = s->ctx;
            break;
        }
    }

    if (!sws) {
        int slot_idx = -1;
        for (int i = 0; i < SWS_CACHE_SLOTS; i++) {
            if (!d->sws_cache[i].ctx) { slot_idx = i; break; }
        }
        if (slot_idx < 0) {
            slot_idx = d->sws_next_evict;
            d->sws_next_evict = (d->sws_next_evict + 1) % SWS_CACHE_SLOTS;
            sws_freeContext(d->sws_cache[slot_idx].ctx);
            d->sws_cache[slot_idx].ctx = NULL;
        }

        sws = sws_getContext(
            f->width, f->height, norm_fmt,
            f->width, f->height, AV_PIX_FMT_BGRA,
            SWS_FAST_BILINEAR, NULL, NULL, NULL);
        if (!sws) return false;

        const int* coeffs = sws_getCoefficients(SWS_CS_ITU709);
        if (bt709_limited) {
            sws_setColorspaceDetails(sws, coeffs, 0 /* limited */, coeffs, 1 /* full */, 0, 1 << 16, 1 << 16);
        } else {
            sws_setColorspaceDetails(sws, coeffs, 1 /* full */, coeffs, 1 /* full */, 0, 1 << 16, 1 << 16);
        }

        d->sws_cache[slot_idx].ctx           = sws;
        d->sws_cache[slot_idx].w             = f->width;
        d->sws_cache[slot_idx].h             = f->height;
        d->sws_cache[slot_idx].fmt           = norm_fmt;
        d->sws_cache[slot_idx].bt709_limited = bt709_limited;
    }

    uint8_t* dst_planes[4] = { dst_bgra, NULL, NULL, NULL };
    int      dst_lines[4]  = { dst_stride, 0, 0, 0 };
    sws_scale(sws, (const uint8_t* const*)f->data, f->linesize, 0, f->height, dst_planes, dst_lines);
    return true;
}

static bool ffdec_frame_copy_iyuv(const AVFrame* f, uint8_t** dst_buf, size_t* dst_cap) {
    if (!f || !dst_buf || !dst_cap) return false;
    int w = f->width;
    int h = f->height;
    if (w <= 0 || h <= 0 || w > MAX_FRAME_DIM || h > MAX_FRAME_DIM || (w & 1) != 0 || (h & 1) != 0) {
        return false;
    }
    enum AVPixelFormat norm_fmt = normalize_pix_fmt((enum AVPixelFormat)f->format);
    if (norm_fmt != AV_PIX_FMT_YUV420P) return false;
    if (!f->data[0] || !f->data[1] || !f->data[2]) return false;

    int uv_w = w / 2;
    int uv_h = h / 2;
    size_t y_sz  = (size_t)w * (size_t)h;
    size_t uv_sz = (size_t)uv_w * (size_t)uv_h;
    size_t need  = y_sz + uv_sz * 2u;
    if (need > *dst_cap) {
        uint8_t* nb = (uint8_t*)malloc(need);
        if (!nb) return false;
        free(*dst_buf);
        *dst_buf = nb;
        *dst_cap = need;
    }

    uint8_t* yp = *dst_buf;
    uint8_t* up = yp + y_sz;
    uint8_t* vp = up + uv_sz;

    if (f->linesize[0] == w) {
        memcpy(yp, f->data[0], y_sz);
    } else {
        for (int row = 0; row < h; row++) {
            memcpy(yp + (size_t)row * (size_t)w, f->data[0] + (ptrdiff_t)row * (ptrdiff_t)f->linesize[0], (size_t)w);
        }
    }
    if (f->linesize[1] == uv_w) {
        memcpy(up, f->data[1], uv_sz);
    } else {
        for (int row = 0; row < uv_h; row++) {
            memcpy(up + (size_t)row * (size_t)uv_w, f->data[1] + (ptrdiff_t)row * (ptrdiff_t)f->linesize[1], (size_t)uv_w);
        }
    }
    if (f->linesize[2] == uv_w) {
        memcpy(vp, f->data[2], uv_sz);
    } else {
        for (int row = 0; row < uv_h; row++) {
            memcpy(vp + (size_t)row * (size_t)uv_w, f->data[2] + (ptrdiff_t)row * (ptrdiff_t)f->linesize[2], (size_t)uv_w);
        }
    }
    return true;
}

static bool ensure_canvas(uint8_t** canvas, int* can_w, int* can_h, int w, int h) {
    if (w <= 0 || h <= 0 || w > MAX_FRAME_DIM || h > MAX_FRAME_DIM) return false;
    if (*canvas && *can_w == w && *can_h == h) return true;
    uint8_t* nc = (uint8_t*)calloc((size_t)w * (size_t)h * 4u, 1u);
    if (!nc) return false;
    free(*canvas);
    *canvas = nc;
    *can_w  = w;
    *can_h  = h;
    return true;
}

/* --- Control Channel & Session Thread Types (by-value host strings) --- */

typedef struct {
    SDL_mutex*    mtx;
    SDL_cond*     cv;
    char          host[128];
    uint16_t      ctrl_port;
    SDL_atomic_t* running;
    bool          has_res;
    bool          want_720p;
    bool          has_br;
    int           want_br_mbps;
    bool          has_usb;
    bool          want_usb_en;
} CtrlState;

static void ctrl_send_one(const char* host, uint16_t ctrl_port, const char* cmd, SDL_atomic_t* running) {
    if (ctrl_port == 0u || !host || !host[0] || !cmd) return;
    sock_t fd = open_tcp_client(host, ctrl_port, 0, running);
    if (fd == INVALID_SOCK) return;
    set_sock_timeouts_ms(fd, 500);
    size_t len = strlen(cmd);
    size_t sent = 0;
    while (sent < len && SDL_AtomicGet(running) != 0) {
#ifdef _WIN32
        int n = send(fd, cmd + sent, (int)(len - sent), 0);
        if (n <= 0) break;
        sent += (size_t)n;
#else
        ssize_t n = send(fd, cmd + sent, len - sent, 0);
        if (n <= 0) break;
        sent += (size_t)n;
#endif
    }
    uint8_t rbuf[64];
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval tv = { .tv_sec = 0, .tv_usec = 150000 };
#ifdef _WIN32
    if (select(0, &rfds, NULL, NULL, &tv) > 0) (void)recv(fd, (char*)rbuf, sizeof(rbuf), 0);
#else
    if (select(fd + 1, &rfds, NULL, NULL, &tv) > 0) (void)recv(fd, rbuf, sizeof(rbuf), 0);
#endif
    CLOSE_SOCK(fd);
}

static int SDLCALL ctrl_thread_fn(void* varg) {
    CtrlState* c = (CtrlState*)varg;
    while (SDL_AtomicGet(c->running) != 0) {
        bool do_res = false, want_720 = false;
        bool do_br  = false;
        int  want_br = 14;
        bool do_usb = false, want_usb = true;

        SDL_LockMutex(c->mtx);
        while (SDL_AtomicGet(c->running) != 0 && !c->has_res && !c->has_br && !c->has_usb) {
            SDL_CondWaitTimeout(c->cv, c->mtx, 200u);
        }
        if (c->has_res) {
            do_res   = true;
            want_720 = c->want_720p;
            c->has_res = false;
        }
        if (c->has_br) {
            do_br   = true;
            want_br = c->want_br_mbps;
            c->has_br = false;
        }
        if (c->has_usb) {
            do_usb   = true;
            want_usb = c->want_usb_en;
            c->has_usb = false;
        }
        SDL_UnlockMutex(c->mtx);

        if (SDL_AtomicGet(c->running) == 0) break;
        if (do_res) {
            ctrl_send_one(c->host, c->ctrl_port, want_720 ? "RES 720\n" : "RES 1080\n", c->running);
        }
        if (do_br && SDL_AtomicGet(c->running) != 0) {
            char cmd[32];
            snprintf(cmd, sizeof(cmd), "BITRATE %d\n", want_br);
            ctrl_send_one(c->host, c->ctrl_port, cmd, c->running);
        }
        if (do_usb && SDL_AtomicGet(c->running) != 0) {
            ctrl_send_one(c->host, c->ctrl_port, want_usb ? "USB 1\n" : "USB 0\n", c->running);
        }
    }
    return 0;
}

static void ctrl_queue_res(CtrlState* c, bool want_720p) {
    if (!c || !c->mtx) return;
    SDL_LockMutex(c->mtx);
    c->want_720p = want_720p;
    c->has_res   = true;
    if (c->cv) SDL_CondSignal(c->cv);
    SDL_UnlockMutex(c->mtx);
}

static void ctrl_queue_bitrate(CtrlState* c, int mbps) {
    if (!c || !c->mtx) return;
    SDL_LockMutex(c->mtx);
    c->want_br_mbps = mbps;
    c->has_br       = true;
    if (c->cv) SDL_CondSignal(c->cv);
    SDL_UnlockMutex(c->mtx);
}

static void ctrl_queue_usb_enabled(CtrlState* c, bool want_usb_en) {
    if (!c || !c->mtx) return;
    SDL_LockMutex(c->mtx);
    c->want_usb_en = want_usb_en;
    c->has_usb     = true;
    if (c->cv) SDL_CondSignal(c->cv);
    SDL_UnlockMutex(c->mtx);
}

/* --- Network Threads --- */

typedef struct {
    char          host[128];
    uint16_t      port;
    SDL_atomic_t* running;
    FrameStore*   store;
    AudioState*   audio;
    CtrlState*    ctrl;
} ThreadArgs;

static int SDLCALL audio_thread_fn(void* varg) {
    ThreadArgs* a = (ThreadArgs*)varg;
    uint8_t hdr[8];
    uint8_t* pcm = NULL;
    size_t pcm_cap = 0;

    while (SDL_AtomicGet(a->running) != 0) {
        SDL_atomic_t* vgen_ptr = a->store ? &a->store->video_reconnect_gen : NULL;
        int seen_vgen = vgen_ptr ? SDL_AtomicGet(vgen_ptr) : 0;
        sock_t fd = open_tcp_client(a->host, a->port, 128 * 1024, a->running);
        if (fd == INVALID_SOCK) {
            interruptible_sleep(a->running, 500);
            continue;
        }
        audio_flush_ring(a->audio);
        while (SDL_AtomicGet(a->running) != 0) {
            /* No idle timeout waiting for the next SW2A header so silent menus don't churn :9092;
               cancel_gen wakes immediately if :9091 detects a half-open drop or hot-restart. */
            if (!recv_exact(fd, hdr, 8, a->running, 0, vgen_ptr, seen_vgen)) break;
            uint32_t magic = rd_u32le(hdr);
            uint32_t plen  = rd_u32le(hdr + 4);
            if (magic != SW2A_MAGIC || plen == 0 || plen > 256u * 1024u) break;
            if (plen > pcm_cap) {
                uint8_t* nb = (uint8_t*)realloc(pcm, plen);
                if (!nb) break;
                pcm = nb;
                pcm_cap = plen;
            }
            if (!recv_exact(fd, pcm, plen, a->running, TCP_IDLE_TIMEOUT_MS, vgen_ptr, seen_vgen)) break;
            audio_push_pcm(a->audio, pcm, plen);
        }
        CLOSE_SOCK(fd);
        audio_flush_ring(a->audio);
        interruptible_sleep(a->running, 500);
    }
    free(pcm);
    return 0;
}

typedef struct {
    FfDecoder   h264;
    FfDecoder   mjpg;
    uint8_t*    canvas;
    int         can_w;
    int         can_h;
    uint8_t*    yuv_buf;
    size_t      yuv_cap;
    uint8_t*    tile_tmp;
    size_t      tile_tmp_cap;
    uint16_t    last_codec;
    bool        codec_title_pending;
    bool        need_full_tile;
    uint64_t    need_full_tile_since;
    bool        h264_open_failed;
    bool        mjpg_open_failed;
    uint32_t    frames;
    uint64_t    bytes_acc;
    uint64_t    t0;
    double      freq;
    FrameStore* store;
    const char* mode_prefix;
    bool        is_usb;
    int         last_sw_mbps;
    int         last_sw_home_720p;
    int         last_sw_usb;
} VideoDecState;

static void videodec_reset_session(VideoDecState* vs) {
    ffdec_close(&vs->h264);
    vs->last_codec = 0;
    vs->codec_title_pending = false;
    vs->need_full_tile = true;
    vs->need_full_tile_since = SDL_GetPerformanceCounter();
    vs->h264_open_failed = false;
    vs->last_sw_mbps = 0;
    vs->last_sw_home_720p = -1;
    vs->last_sw_usb  = -1;
    vs->frames = 0;
    vs->bytes_acc = 0;
    vs->t0 = SDL_GetPerformanceCounter();
    vs->freq = (double)SDL_GetPerformanceFrequency();
}

static bool videodec_process_packet(VideoDecState* vs, uint16_t codec, uint16_t flags, int w, int h,
                                    uint8_t* payload, uint32_t plen) {
    char title[160];
    const char* set_title = NULL;
    const char* pfx = vs->mode_prefix ? vs->mode_prefix : "OunceDVR";

    /* Upper byte of S2StreamPacketHeader.flags carries Switch's live active bitrate in Mbps (2..100);
       bit 6 (0x0040) carries Switch's persistent home_720p setting (1=720p, 0=1080p);
       bit 7 (0x0080) carries Switch's persistent usb_enabled setting (1=ON, 0=OFF). */
    int sw_mbps = (int)((flags >> 8) & 0xFFu);
    int sw_home = ((flags & 0x0040u) != 0u) ? 1 : 0;
    int sw_usb  = ((flags & 0x0080u) != 0u) ? 1 : 0;
    flags &= 0x003Fu;
    if (vs->store && vs->store->mtx) {
        bool br_chg   = (sw_mbps >= 2 && sw_mbps <= 100 && sw_mbps != vs->last_sw_mbps);
        bool home_chg = (sw_home != vs->last_sw_home_720p);
        bool usb_chg  = (sw_usb != vs->last_sw_usb);
        if (br_chg || home_chg || usb_chg) {
            SDL_LockMutex(vs->store->mtx);
            if (br_chg) {
                vs->last_sw_mbps = sw_mbps;
                vs->store->active_bitrate_mbps = sw_mbps;
            }
            if (home_chg) {
                vs->last_sw_home_720p = sw_home;
                vs->store->switch_home_720p = sw_home;
            }
            if (usb_chg) {
                vs->last_sw_usb = sw_usb;
                vs->store->switch_usb_enabled = sw_usb;
            }
            SDL_UnlockMutex(vs->store->mtx);
            framestore_signal_wakeup(vs->store);
        }
    }

    if (codec == CODEC_H264) {
        bool feed_only_csd = ((flags & 2u) != 0u) && ((flags & 1u) == 0u);
        bool need_idr = (!vs->h264.ctx) || vs->h264.need_idr;
        if (need_idr) {
            bool has_idr = false, has_csd = false;
            annexb_scan_nals(payload, plen, &has_idr, &has_csd);
            if (!has_idr && !has_csd) {
                return true;
            }
            if (!vs->h264.ctx) {
                if (!ffdec_open(&vs->h264, AV_CODEC_ID_H264)) {
                    if (!vs->h264_open_failed) {
                        vs->h264_open_failed = true;
                        fprintf(stderr, "[DEC] Failed to open FFmpeg H.264 decoder (AV_CODEC_ID_H264)\n");
                        framestore_set_status(vs->store, CONN_ERROR, vs->is_usb,
                            "OunceDVR - H.264 Decoder Unavailable",
                            "FFmpeg H.264 decoder failed to open. On Fedora, install RPM Fusion "
                            "ffmpeg-devel (ffmpeg-free omits H.264).");
                    }
                    return true;
                }
            }
            if (has_idr) {
                vs->h264.need_idr = false;
                feed_only_csd = false;
            } else {
                feed_only_csd = true;
            }
        }
        if (!feed_only_csd) {
            if (vs->last_codec != CODEC_H264) {
                vs->last_codec = CODEC_H264;
                vs->codec_title_pending = true;
                vs->need_full_tile = false;
                vs->need_full_tile_since = 0;
                vs->frames = 0;
                vs->bytes_acc = 0;
                vs->t0 = SDL_GetPerformanceCounter();
            }
            vs->bytes_acc += plen;
        }

        uint64_t now = SDL_GetPerformanceCounter();
        double dt = (double)(now - vs->t0) / vs->freq;

        av_packet_unref(vs->h264.pkt);
        vs->h264.pkt->data = payload;
        vs->h264.pkt->size = (int)plen;
        int send_rc = avcodec_send_packet(vs->h264.ctx, vs->h264.pkt);
        av_packet_unref(vs->h264.pkt);
        if (send_rc < 0) {
            avcodec_flush_buffers(vs->h264.ctx);
            vs->h264.need_idr = true;
            return true;
        }
        while (avcodec_receive_frame(vs->h264.ctx, vs->h264.frm) == 0) {
            if (feed_only_csd) continue;
            int fw = vs->h264.frm->width;
            int fh = vs->h264.frm->height;
            bool use_iyuv = ffdec_frame_copy_iyuv(vs->h264.frm, &vs->yuv_buf, &vs->yuv_cap);
            bool ok_frame = use_iyuv ||
                (ensure_canvas(&vs->canvas, &vs->can_w, &vs->can_h, fw, fh) &&
                 ffdec_frame_to_bgra(&vs->h264, vs->canvas, vs->can_w * 4, true));
            if (ok_frame) {
                vs->frames++;
                bool upd_stats = false;
                double fps = 0.0, mbps = 0.0;
                if (vs->codec_title_pending) {
                    snprintf(title, sizeof(title), "%s [HW H.264] - %dx%d", pfx, fw, fh);
                    set_title = title;
                    vs->codec_title_pending = false;
                } else if (dt >= 1.0) {
                    fps  = (double)vs->frames / dt;
                    mbps = ((double)vs->bytes_acc * 8.0) / (dt * 1e6);
                    upd_stats = true;
                    snprintf(title, sizeof(title), "%s [HW H.264] - %dx%d @ %.1f FPS (%.1f Mbps)",
                             pfx, fw, fh, fps, mbps);
                    set_title = title;
                    vs->frames = 0; vs->bytes_acc = 0; vs->t0 = now; dt = 0.0;
                }
                if (use_iyuv) {
                    framestore_publish_iyuv(vs->store, &vs->yuv_buf, &vs->yuv_cap, fw, fh,
                                            CODEC_H264, vs->is_usb, upd_stats, fps, mbps, set_title);
                } else {
                    framestore_publish(vs->store, vs->canvas, vs->can_w, vs->can_h,
                                       CODEC_H264, vs->is_usb, upd_stats, fps, mbps, set_title);
                }
            }
        }
        return true;
    }

    if (codec != vs->last_codec) {
        /* Keep vs->h264.ctx warm across Tile/MJPEG packets so interleaved Tiles never force a 1-2 s IDR wait */
        if (codec == CODEC_DELTA_TILE) {
            if (!vs->need_full_tile) {
                vs->need_full_tile = true;
                vs->need_full_tile_since = SDL_GetPerformanceCounter();
            }
        } else {
            vs->need_full_tile = false;
            vs->need_full_tile_since = 0;
        }
        vs->last_codec = codec;
        vs->codec_title_pending = true;
        vs->frames = 0;
        vs->bytes_acc = 0;
        vs->t0 = SDL_GetPerformanceCounter();
    }

    if (codec == CODEC_DELTA_TILE && (!vs->canvas || vs->can_w != w || vs->can_h != h)) {
        if (!vs->need_full_tile) {
            vs->need_full_tile = true;
            vs->need_full_tile_since = SDL_GetPerformanceCounter();
        }
    }
    if (codec == CODEC_DELTA_TILE && vs->need_full_tile) {
        bool full_flag = (flags & 1u) != 0u;
        bool near_full = (plen >= 8u && rd_u16le(payload) >= 44u);
        bool timed_out = (vs->freq > 0.0 && vs->need_full_tile_since != 0u &&
                          ((double)(SDL_GetPerformanceCounter() - vs->need_full_tile_since) / vs->freq) >= 0.5);
        if (!full_flag && !near_full && !timed_out) {
            return true;
        }
        vs->need_full_tile = false;
        vs->need_full_tile_since = 0;
    }

    if (!vs->mjpg.ctx && !vs->mjpg_open_failed) {
        if (!ffdec_open(&vs->mjpg, AV_CODEC_ID_MJPEG)) {
            vs->mjpg_open_failed = true;
            fprintf(stderr, "[DEC] Failed to open FFmpeg MJPEG decoder (AV_CODEC_ID_MJPEG)\n");
            framestore_set_status(vs->store, CONN_ERROR, vs->is_usb,
                "OunceDVR - MJPEG Decoder Unavailable",
                "FFmpeg MJPEG decoder failed to open. Check your FFmpeg installation.");
            return true;
        }
    }

    if (!ensure_canvas(&vs->canvas, &vs->can_w, &vs->can_h, w, h)) return false;

    vs->bytes_acc += plen;
    uint64_t now = SDL_GetPerformanceCounter();
    double dt = (double)(now - vs->t0) / vs->freq;

    if (codec == CODEC_MJPEG && vs->mjpg.ctx) {
        av_packet_unref(vs->mjpg.pkt);
        vs->mjpg.pkt->data = payload;
        vs->mjpg.pkt->size = (int)plen;
        int sr = avcodec_send_packet(vs->mjpg.ctx, vs->mjpg.pkt);
        av_packet_unref(vs->mjpg.pkt);
        if (sr < 0) {
            avcodec_flush_buffers(vs->mjpg.ctx);
        } else if (avcodec_receive_frame(vs->mjpg.ctx, vs->mjpg.frm) == 0 &&
                   vs->mjpg.frm->width == vs->can_w && vs->mjpg.frm->height == vs->can_h &&
                   ffdec_frame_to_bgra(&vs->mjpg, vs->canvas, vs->can_w * 4, false)) {
            vs->frames++;
            bool upd_stats = false;
            double fps = 0.0, mbps = 0.0;
            if (vs->codec_title_pending) {
                snprintf(title, sizeof(title), "%s [Home MJPEG] - %dx%d", pfx, vs->can_w, vs->can_h);
                set_title = title;
                vs->codec_title_pending = false;
            } else if (dt >= 1.0) {
                fps  = (double)vs->frames / dt;
                mbps = ((double)vs->bytes_acc * 8.0) / (dt * 1e6);
                upd_stats = true;
                snprintf(title, sizeof(title), "%s [Home MJPEG] - %dx%d @ %.1f FPS (%u KB, %.1f Mbps)",
                         pfx, vs->can_w, vs->can_h, fps, plen / 1024u, mbps);
                set_title = title;
                vs->frames = 0; vs->bytes_acc = 0; vs->t0 = now;
            }
            framestore_publish(vs->store, vs->canvas, vs->can_w, vs->can_h,
                               CODEC_MJPEG, vs->is_usb, upd_stats, fps, mbps, set_title);
        }
    } else if (codec == CODEC_DELTA_STRIP && vs->mjpg.ctx && plen >= 4u) {
        uint16_t num_strips = rd_u16le(payload);
        size_t off = 4u;
        bool drew = false;
        for (uint16_t s = 0; s < num_strips && off + 8u <= plen; s++) {
            int y_px = (int)rd_u16le(payload + off);
            int h_px = (int)rd_u16le(payload + off + 2);
            uint32_t jlen = rd_u32le(payload + off + 4);
            off += 8u;
            if (jlen == 0u || jlen > plen - off) break;

            size_t need = (size_t)jlen + AV_INPUT_BUFFER_PADDING_SIZE;
            if (need > vs->tile_tmp_cap) {
                uint8_t* nt = (uint8_t*)realloc(vs->tile_tmp, need);
                if (!nt) break;
                vs->tile_tmp = nt;
                vs->tile_tmp_cap = need;
            }
            memcpy(vs->tile_tmp, payload + off, jlen);
            memset(vs->tile_tmp + jlen, 0, AV_INPUT_BUFFER_PADDING_SIZE);
            off += jlen;

            if (y_px >= 0 && h_px > 0 && y_px + h_px <= vs->can_h) {
                av_packet_unref(vs->mjpg.pkt);
                vs->mjpg.pkt->data = vs->tile_tmp;
                vs->mjpg.pkt->size = (int)jlen;
                int sr = avcodec_send_packet(vs->mjpg.ctx, vs->mjpg.pkt);
                av_packet_unref(vs->mjpg.pkt);
                if (sr < 0) {
                    avcodec_flush_buffers(vs->mjpg.ctx);
                } else if (avcodec_receive_frame(vs->mjpg.ctx, vs->mjpg.frm) == 0 &&
                           vs->mjpg.frm->width == vs->can_w && vs->mjpg.frm->height == h_px) {
                    if (ffdec_frame_to_bgra(&vs->mjpg, vs->canvas + (size_t)y_px * (size_t)vs->can_w * 4u, vs->can_w * 4, false)) {
                        drew = true;
                    }
                }
            }
        }
        if (drew) {
            vs->frames++;
            bool upd_stats = false;
            double fps = 0.0, mbps = 0.0;
            if (vs->codec_title_pending) {
                snprintf(title, sizeof(title), "%s [Home Delta] - %dx%d", pfx, vs->can_w, vs->can_h);
                set_title = title;
                vs->codec_title_pending = false;
            } else if (dt >= 1.0) {
                fps  = (double)vs->frames / dt;
                mbps = ((double)vs->bytes_acc * 8.0) / (dt * 1e6);
                upd_stats = true;
                snprintf(title, sizeof(title), "%s [Home Delta] - %dx%d @ %.1f FPS (%u KB, %.1f Mbps)",
                         pfx, vs->can_w, vs->can_h, fps, plen / 1024u, mbps);
                set_title = title;
                vs->frames = 0; vs->bytes_acc = 0; vs->t0 = now;
            }
            framestore_publish(vs->store, vs->canvas, vs->can_w, vs->can_h,
                               CODEC_DELTA_STRIP, vs->is_usb, upd_stats, fps, mbps, set_title);
        }
    } else if (codec == CODEC_DELTA_TILE && vs->mjpg.ctx && plen >= 8u) {
        uint16_t num_tiles = rd_u16le(payload + 0);
        uint16_t hdr_len   = rd_u16le(payload + 2);
        uint16_t sof_h_off = rd_u16le(payload + 4);
        if (hdr_len > 0u && (size_t)sof_h_off + 2u <= hdr_len && 8u + hdr_len <= plen) {
            size_t off = 8u + hdr_len;
            bool drew = false;
            for (uint16_t t = 0; t < num_tiles && off + 12u <= plen; t++) {
                int x_px = (int)rd_u16le(payload + off + 0);
                int y_px = (int)rd_u16le(payload + off + 2);
                int w_px = (int)rd_u16le(payload + off + 4);
                int h_px = (int)rd_u16le(payload + off + 6);
                uint32_t blen = rd_u32le(payload + off + 8);
                off += 12u;
                if (blen == 0u || blen > plen - off) break;

                size_t need = (size_t)hdr_len + (size_t)blen + AV_INPUT_BUFFER_PADDING_SIZE;
                if (need > vs->tile_tmp_cap) {
                    uint8_t* nt = (uint8_t*)realloc(vs->tile_tmp, need);
                    if (!nt) break;
                    vs->tile_tmp = nt;
                    vs->tile_tmp_cap = need;
                }
                memcpy(vs->tile_tmp, payload + 8u, hdr_len);
                vs->tile_tmp[sof_h_off]     = (uint8_t)((h_px >> 8) & 0xFF);
                vs->tile_tmp[sof_h_off + 1] = (uint8_t)(h_px & 0xFF);
                memcpy(vs->tile_tmp + hdr_len, payload + off, blen);
                memset(vs->tile_tmp + hdr_len + blen, 0, AV_INPUT_BUFFER_PADDING_SIZE);
                off += blen;

                if (x_px >= 0 && y_px >= 0 && w_px > 0 && h_px > 0 &&
                    x_px + w_px <= vs->can_w && y_px + h_px <= vs->can_h) {
                    av_packet_unref(vs->mjpg.pkt);
                    vs->mjpg.pkt->data = vs->tile_tmp;
                    vs->mjpg.pkt->size = (int)(hdr_len + blen);
                    int sr = avcodec_send_packet(vs->mjpg.ctx, vs->mjpg.pkt);
                    av_packet_unref(vs->mjpg.pkt);
                    if (sr < 0) {
                        avcodec_flush_buffers(vs->mjpg.ctx);
                    } else if (avcodec_receive_frame(vs->mjpg.ctx, vs->mjpg.frm) == 0 &&
                               vs->mjpg.frm->width == w_px && vs->mjpg.frm->height == h_px) {
                        uint8_t* dst_ptr = vs->canvas + ((size_t)y_px * (size_t)vs->can_w + (size_t)x_px) * 4u;
                        if (ffdec_frame_to_bgra(&vs->mjpg, dst_ptr, vs->can_w * 4, false)) {
                            drew = true;
                        }
                    }
                }
            }
            if (drew) {
                vs->frames++;
                bool upd_stats = false;
                double fps = 0.0, mbps = 0.0;
                if (vs->codec_title_pending) {
                    snprintf(title, sizeof(title), "%s [Home Tiles] - %dx%d", pfx, vs->can_w, vs->can_h);
                    set_title = title;
                    vs->codec_title_pending = false;
                } else if (dt >= 1.0) {
                    fps  = (double)vs->frames / dt;
                    mbps = ((double)vs->bytes_acc * 8.0) / (dt * 1e6);
                    upd_stats = true;
                    snprintf(title, sizeof(title), "%s [Home Tiles] - %dx%d @ %.1f FPS (%u KB, %.1f Mbps)",
                             pfx, vs->can_w, vs->can_h, fps, plen / 1024u, mbps);
                    set_title = title;
                    vs->frames = 0; vs->bytes_acc = 0; vs->t0 = now;
                }
                framestore_publish(vs->store, vs->canvas, vs->can_w, vs->can_h,
                                   CODEC_DELTA_TILE, vs->is_usb, upd_stats, fps, mbps, set_title);
            }
        }
    }
    return true;
}

static int SDLCALL video_thread_fn(void* varg) {
    ThreadArgs* a = (ThreadArgs*)varg;
    VideoDecState vs;
    memset(&vs, 0, sizeof(vs));
    vs.store       = a->store;
    vs.mode_prefix = "OunceDVR";
    vs.is_usb      = false;
    ffdec_open(&vs.mjpg, AV_CODEC_ID_MJPEG);

    uint8_t* payload = NULL;
    size_t   pay_cap = 0;
    uint8_t  hdr[16];
    bool     had_connected = false;

    while (SDL_AtomicGet(a->running) != 0) {
        char title_msg[160];
        char status_msg[256];
        snprintf(title_msg, sizeof(title_msg), "OunceDVR (%.96s:%u) - Connecting...", a->host, a->port);
        snprintf(status_msg, sizeof(status_msg), "Connecting to %.96s:%u over Wi-Fi...", a->host, a->port);
        framestore_set_status(a->store, CONN_CONNECTING, false, title_msg, status_msg);

        sock_t fd = open_tcp_client(a->host, a->port, 256 * 1024, a->running);
        if (fd == INVALID_SOCK) {
            if (SDL_AtomicGet(a->running) == 0) break;
            snprintf(status_msg, sizeof(status_msg),
                     "Could not reach %.96s:%u. Check Switch IP and streamer status; retrying...", a->host, a->port);
            framestore_set_status(a->store, CONN_ERROR, false, title_msg, status_msg);
            interruptible_sleep(a->running, 500);
            continue;
        }

        if (had_connected && a->store) {
            SDL_AtomicAdd(&a->store->video_reconnect_gen, 1);
        }
        had_connected = true;
        videodec_reset_session(&vs);
        snprintf(title_msg, sizeof(title_msg), "OunceDVR (%.96s:%u) - Connected", a->host, a->port);
        snprintf(status_msg, sizeof(status_msg), "Connected to %.96s:%u — waiting for video...", a->host, a->port);
        framestore_set_status(a->store, CONN_CONNECTED, false, title_msg, status_msg);

        while (SDL_AtomicGet(a->running) != 0) {
            if (!recv_exact(fd, hdr, 16, a->running, TCP_IDLE_TIMEOUT_MS, NULL, 0)) break;
            uint32_t magic = rd_u32le(hdr + 0);
            uint16_t codec = rd_u16le(hdr + 4);
            uint16_t flags = rd_u16le(hdr + 6);
            uint32_t plen  = rd_u32le(hdr + 8);
            uint32_t wh    = rd_u32le(hdr + 12);
            int w = (int)(wh >> 16);
            int h = (int)(wh & 0xFFFFu);

            if (magic != S2_MAGIC || codec < CODEC_MJPEG || codec > CODEC_DELTA_TILE ||
                plen == 0 || plen > 4u * 1024u * 1024u ||
                w <= 0 || h <= 0 || w > MAX_FRAME_DIM || h > MAX_FRAME_DIM) {
                break;
            }
            if (plen > pay_cap) {
                uint8_t* np = (uint8_t*)realloc(payload, (size_t)plen + AV_INPUT_BUFFER_PADDING_SIZE);
                if (!np) break;
                payload = np;
                pay_cap = plen;
            }
            if (!recv_exact(fd, payload, plen, a->running, TCP_IDLE_TIMEOUT_MS, NULL, 0)) break;
            memset(payload + plen, 0, AV_INPUT_BUFFER_PADDING_SIZE);

            if (!videodec_process_packet(&vs, codec, flags, w, h, payload, plen)) break;
        }

        CLOSE_SOCK(fd);
        if (a->store) {
            SDL_AtomicAdd(&a->store->video_reconnect_gen, 1);
        }
        interruptible_sleep(a->running, 500);
    }

    ffdec_close(&vs.h264);
    ffdec_close(&vs.mjpg);
    free(vs.tile_tmp);
    free(vs.canvas);
    free(vs.yuv_buf);
    free(payload);
    return 0;
}

#ifdef HAVE_LIBUSB
#define S2_USB_BULK_BUF_SZ 262144u
#define S2_USB_VQ_SLOTS    8u

typedef struct {
    libusb_device_handle* dev;
    uint8_t*              buf;
    size_t                buf_cap;
    size_t                pos;
    size_t                len;
    bool                  audio_active;
    bool                  device_gone;
    bool                  timeout_disconnect;
    bool                  io_error;
    int                   ctrl_res_retries;
    int                   ctrl_br_retries;
    CtrlState*            ctrl;
    SDL_atomic_t*         running;
} UsbReader;

typedef struct {
    uint8_t* data;
    size_t   cap;
    uint32_t plen;
    uint16_t codec;
    uint16_t flags;
    int      w;
    int      h;
    bool     reset_session;
} UsbVideoPkt;

typedef struct {
    UsbVideoPkt   slots[S2_USB_VQ_SLOTS];
    uint32_t      head;
    uint32_t      tail;
    uint32_t      count;
    bool          decoding;
    bool          stop;
    bool          decode_fatal;
    SDL_mutex*    mtx;
    SDL_cond*     cv_not_empty;
    SDL_cond*     cv_not_full;
    FrameStore*   store;
    SDL_atomic_t* running;
} UsbVideoQueue;

static void usb_vq_drain(UsbVideoQueue* q) {
    SDL_LockMutex(q->mtx);
    if (q->decoding) {
        if (q->count > 1u) {
            q->tail  = (q->head + 1u) % S2_USB_VQ_SLOTS;
            q->count = 1u;
        }
        while (q->decoding && !q->stop && SDL_AtomicGet(q->running) != 0) {
            SDL_CondWaitTimeout(q->cv_not_full, q->mtx, 20);
        }
    }
    q->head         = 0u;
    q->tail         = 0u;
    q->count        = 0u;
    q->decode_fatal = false;
    SDL_CondSignal(q->cv_not_full);
    SDL_UnlockMutex(q->mtx);
}

static int SDLCALL usb_decode_thread_fn(void* varg) {
    UsbVideoQueue* q = (UsbVideoQueue*)varg;
    VideoDecState vs;
    memset(&vs, 0, sizeof(vs));
    vs.store       = q->store;
    vs.mode_prefix = "OunceDVR USB";
    vs.is_usb      = true;
    ffdec_open(&vs.mjpg, AV_CODEC_ID_MJPEG);

    for (;;) {
        SDL_LockMutex(q->mtx);
        while (q->count == 0u && !q->stop && SDL_AtomicGet(q->running) != 0) {
            SDL_CondWaitTimeout(q->cv_not_empty, q->mtx, 50);
        }
        if (q->stop || SDL_AtomicGet(q->running) == 0) {
            SDL_UnlockMutex(q->mtx);
            break;
        }
        uint32_t idx = q->head;
        q->decoding  = true;
        SDL_UnlockMutex(q->mtx);

        UsbVideoPkt* p = &q->slots[idx];
        bool ok = true;
        if (p->reset_session) {
            videodec_reset_session(&vs);
        } else {
            ok = videodec_process_packet(&vs, p->codec, p->flags, p->w, p->h, p->data, p->plen);
        }

        SDL_LockMutex(q->mtx);
        q->decoding = false;
        if (q->count > 0u) {
            q->head = (q->head + 1u) % S2_USB_VQ_SLOTS;
            q->count--;
        }
        if (!ok) {
            q->decode_fatal = true;
        }
        SDL_CondSignal(q->cv_not_full);
        SDL_UnlockMutex(q->mtx);
    }

    ffdec_close(&vs.h264);
    ffdec_close(&vs.mjpg);
    free(vs.tile_tmp);
    free(vs.canvas);
    free(vs.yuv_buf);
    return 0;
}

static bool usb_vq_wait_slot(UsbVideoQueue* q, uint32_t* out_idx) {
    SDL_LockMutex(q->mtx);
    while (q->count >= S2_USB_VQ_SLOTS && !q->stop && !q->decode_fatal && SDL_AtomicGet(q->running) != 0) {
        SDL_CondWaitTimeout(q->cv_not_full, q->mtx, 50);
    }
    if (q->stop || q->decode_fatal || SDL_AtomicGet(q->running) == 0) {
        SDL_UnlockMutex(q->mtx);
        return false;
    }
    *out_idx = q->tail;
    SDL_UnlockMutex(q->mtx);
    return true;
}

static void usb_vq_commit_slot(UsbVideoQueue* q) {
    SDL_LockMutex(q->mtx);
    q->tail = (q->tail + 1u) % S2_USB_VQ_SLOTS;
    q->count++;
    SDL_CondSignal(q->cv_not_empty);
    SDL_UnlockMutex(q->mtx);
}

static bool usb_send_ctrl_pkt(libusb_device_handle* dev, uint32_t magic, uint32_t arg,
                              unsigned int timeout_ms, bool* device_gone) {
    uint8_t pkt[8];
    pkt[0] = (uint8_t)(magic & 0xFFu);
    pkt[1] = (uint8_t)((magic >> 8) & 0xFFu);
    pkt[2] = (uint8_t)((magic >> 16) & 0xFFu);
    pkt[3] = (uint8_t)((magic >> 24) & 0xFFu);
    pkt[4] = (uint8_t)(arg & 0xFFu);
    pkt[5] = (uint8_t)((arg >> 8) & 0xFFu);
    pkt[6] = (uint8_t)((arg >> 16) & 0xFFu);
    pkt[7] = (uint8_t)((arg >> 24) & 0xFFu);
    int xfer = 0;
    int rc = libusb_bulk_transfer(dev, S2_USB_EP_OUT, pkt, (int)sizeof(pkt), &xfer, timeout_ms);
    if (rc == LIBUSB_ERROR_PIPE) {
        (void)libusb_clear_halt(dev, S2_USB_EP_OUT);
        xfer = 0;
        rc = libusb_bulk_transfer(dev, S2_USB_EP_OUT, pkt, (int)sizeof(pkt), &xfer, timeout_ms);
    }
    if (rc != 0 || xfer != (int)sizeof(pkt)) {
        if (rc == LIBUSB_ERROR_NO_DEVICE && device_gone) {
            *device_gone = true;
        }
        fprintf(stderr, "[USB] ctrl 0x%08X failed rc=%d (%s) xfer=%d\n",
                magic, rc, libusb_strerror((enum libusb_error)rc), xfer);
        return false;
    }
    return true;
}

static bool usb_flush_pending_ctrl(UsbReader* r) {
    if (!r->ctrl || !r->ctrl->mtx) return true;
    bool do_res = false, want_720 = false;
    bool do_br  = false;
    int  want_br = 14;
    SDL_LockMutex(r->ctrl->mtx);
    if (r->ctrl->has_res) { do_res = true; want_720 = r->ctrl->want_720p; r->ctrl->has_res = false; }
    if (r->ctrl->has_br)  { do_br  = true; want_br  = r->ctrl->want_br_mbps; r->ctrl->has_br = false; }
    SDL_UnlockMutex(r->ctrl->mtx);
    if (do_res) {
        if (usb_send_ctrl_pkt(r->dev, S2_USB_CMD_RES, want_720 ? 720u : 1080u, 1000u, &r->device_gone)) {
            r->ctrl_res_retries = 0;
        } else {
            if (r->device_gone) return false;
            if (++r->ctrl_res_retries <= 3) {
                SDL_LockMutex(r->ctrl->mtx);
                if (!r->ctrl->has_res) {
                    r->ctrl->want_720p = want_720;
                    r->ctrl->has_res   = true;
                }
                SDL_UnlockMutex(r->ctrl->mtx);
            } else {
                r->ctrl_res_retries = 0;
            }
        }
    }
    if (do_br) {
        if (usb_send_ctrl_pkt(r->dev, S2_USB_CMD_BRAT, (uint32_t)want_br, 1000u, &r->device_gone)) {
            r->ctrl_br_retries = 0;
        } else {
            if (r->device_gone) return false;
            if (++r->ctrl_br_retries <= 3) {
                SDL_LockMutex(r->ctrl->mtx);
                if (!r->ctrl->has_br) {
                    r->ctrl->want_br_mbps = want_br;
                    r->ctrl->has_br       = true;
                }
                SDL_UnlockMutex(r->ctrl->mtx);
            } else {
                r->ctrl_br_retries = 0;
            }
        }
    }
    return true;
}

static bool usb_read_exact(UsbReader* r, uint8_t* dst, size_t need) {
    size_t got = 0;
    int timeout_streak = 0;
    while (got < need && SDL_AtomicGet(r->running) != 0) {
        if (r->pos < r->len) {
            size_t avail = r->len - r->pos;
            size_t take  = (avail < (need - got)) ? avail : (need - got);
            memcpy(dst + got, r->buf + r->pos, take);
            r->pos += take;
            got    += take;
            continue;
        }
        if (!usb_flush_pending_ctrl(r)) return false;
        int xfer = 0;
        /* 1000 ms timeout avoids 5x/sec WinUSB/macOS AbortPipe races on static/silent screens */
        int rc = libusb_bulk_transfer(r->dev, S2_USB_EP_IN, r->buf, (int)r->buf_cap, &xfer, 1000);
        if (rc == 0) {
            if (xfer > 0) {
                r->pos = 0;
                r->len = (size_t)xfer;
                timeout_streak = 0;
            }
        } else if (rc == LIBUSB_ERROR_TIMEOUT) {
            if (xfer > 0) {
                r->pos = 0;
                r->len = (size_t)xfer;
                timeout_streak = 0;
            } else {
                const int max_timeouts = 10; /* 10s idle timeout (safe for silent loading screens) */
                if (++timeout_streak >= max_timeouts) {
                    r->timeout_disconnect = true;
                    return false;
                }
            }
            continue;
        } else if (rc == LIBUSB_ERROR_PIPE) {
            (void)libusb_clear_halt(r->dev, S2_USB_EP_IN);
            if (++timeout_streak >= 10) {
                fprintf(stderr, "[USB] EP1_IN persistent STALL (rc=-9)\n");
                r->io_error = true;
                return false;
            }
            SDL_Delay(20);
            continue;
        } else {
            if (rc == LIBUSB_ERROR_NO_DEVICE) {
                r->device_gone = true;
            } else {
                r->io_error = true;
            }
            fprintf(stderr, "[USB] EP1_IN err rc=%d (%s) xfer=%d\n",
                    rc, libusb_strerror((enum libusb_error)rc), xfer);
            return false;
        }
    }
    return got == need;
}

static libusb_device_handle* usb_open_switch2(libusb_context* uctx, int* out_err) {
    *out_err = LIBUSB_ERROR_NO_DEVICE;
    libusb_device** list = NULL;
    ssize_t cnt = libusb_get_device_list(uctx, &list);
    if (cnt < 0) {
        *out_err = (int)cnt;
        return NULL;
    }
    libusb_device_handle* handle = NULL;
    for (ssize_t i = 0; i < cnt; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) == 0 &&
            desc.idVendor == S2_USB_VID && desc.idProduct == S2_USB_PID) {
            int rc = libusb_open(list[i], &handle);
            if (rc == 0 && handle) {
                *out_err = 0;
                break;
            }
            *out_err = rc;
            handle = NULL;
        }
    }
    libusb_free_device_list(list, 1);
    return handle;
}

static void usb_format_error_hint(int rc, char* out, size_t cap) {
    if (rc == LIBUSB_ERROR_ACCESS) {
        snprintf(out, cap,
                 "USB permission denied (LIBUSB_ERROR_ACCESS). Linux: copy 99-ouncedvr.rules to "
                 "/etc/udev/rules.d/ then run: sudo udevadm control --reload-rules && sudo udevadm trigger");
    } else if (rc == LIBUSB_ERROR_NOT_SUPPORTED) {
        snprintf(out, cap,
                 "USB driver not bound (LIBUSB_ERROR_NOT_SUPPORTED). Windows: run Zadig, select "
                 "OunceDVR, and install the WinUSB driver.");
    } else if (rc == LIBUSB_ERROR_BUSY) {
        snprintf(out, cap,
                 "OunceDVR USB interface is busy (LIBUSB_ERROR_BUSY). Close any other viewer or USB tool.");
    } else if (rc == LIBUSB_ERROR_NO_DEVICE) {
        snprintf(out, cap, "Waiting for OunceDVR over USB-C...");
    } else {
        snprintf(out, cap, "USB error %d (%.96s). Replug USB-C cable or check streamer.",
                 rc, libusb_strerror((enum libusb_error)rc));
    }
}

static int SDLCALL usb_thread_fn(void* varg) {
    ThreadArgs* a = (ThreadArgs*)varg;
    libusb_context* uctx = NULL;
    if (libusb_init(&uctx) != 0) {
        framestore_set_status(a->store, CONN_ERROR, true,
                              "OunceDVR USB - libusb_init failed",
                              "libusb_init failed. USB-C streaming is unavailable.");
        return 0;
    }

    uint8_t* bulk_buf = (uint8_t*)malloc(S2_USB_BULK_BUF_SZ);
    UsbVideoQueue vq;
    memset(&vq, 0, sizeof(vq));
    vq.mtx          = SDL_CreateMutex();
    vq.cv_not_empty = SDL_CreateCond();
    vq.cv_not_full  = SDL_CreateCond();
    vq.store        = a->store;
    vq.running      = a->running;

    SDL_Thread* dec_thr = NULL;
    if (!bulk_buf || !vq.mtx || !vq.cv_not_empty || !vq.cv_not_full ||
        (dec_thr = SDL_CreateThread(usb_decode_thread_fn, "s2_usb_dec", &vq)) == NULL) {
        framestore_set_status(a->store, CONN_ERROR, true,
                              "OunceDVR USB - decoder init failed",
                              "Failed to initialize USB video decoder thread.");
        if (vq.cv_not_full)  SDL_DestroyCond(vq.cv_not_full);
        if (vq.cv_not_empty) SDL_DestroyCond(vq.cv_not_empty);
        if (vq.mtx)          SDL_DestroyMutex(vq.mtx);
        free(bulk_buf);
        libusb_exit(uctx);
        return 0;
    }

    uint8_t* pcm     = NULL;
    size_t   pcm_cap = 0;
    int      usb_io_fail_streak = 0;

    while (SDL_AtomicGet(a->running) != 0) {
        int open_err = 0;
        libusb_device_handle* dev = usb_open_switch2(uctx, &open_err);
        if (!dev) {
            if (open_err == LIBUSB_ERROR_NO_DEVICE) {
                usb_io_fail_streak = 0;
            }
            char hint[256];
            usb_format_error_hint(open_err, hint, sizeof(hint));
            ConnState st = (open_err == LIBUSB_ERROR_NO_DEVICE) ? CONN_CONNECTING : CONN_ERROR;
            const char* ttl = (open_err == LIBUSB_ERROR_NO_DEVICE)
                ? "OunceDVR USB - Waiting for device..."
                : "OunceDVR USB - Device Error";
            framestore_set_status(a->store, st, true, ttl, hint);
            interruptible_sleep(a->running, 500);
            continue;
        }
        (void)libusb_set_auto_detach_kernel_driver(dev, 1);
        int cur_cfg = 0;
        if (libusb_get_configuration(dev, &cur_cfg) != 0 || cur_cfg != 1) {
            int src = libusb_set_configuration(dev, 1);
            if (src != 0) {
                fprintf(stderr, "[USB] set_configuration(1) rc=%d (%s)\n",
                        src, libusb_strerror((enum libusb_error)src));
            }
        }
        int crc = libusb_claim_interface(dev, 0);
        if (crc != 0) {
            fprintf(stderr, "[USB] claim_interface(0) rc=%d (%s)\n",
                    crc, libusb_strerror((enum libusb_error)crc));
            char hint[256];
            usb_format_error_hint(crc, hint, sizeof(hint));
            framestore_set_status(a->store, CONN_ERROR, true, "OunceDVR USB - Interface Error", hint);
            libusb_close(dev);
            interruptible_sleep(a->running, 500);
            continue;
        }
        interruptible_sleep(a->running, 120);
        if (SDL_AtomicGet(a->running) == 0) {
            libusb_release_interface(dev, 0);
            libusb_close(dev);
            break;
        }

        (void)libusb_clear_halt(dev, S2_USB_EP_IN);
        (void)libusb_clear_halt(dev, S2_USB_EP_OUT);
        uint32_t flags = (a->audio && SDL_AtomicGet(&a->audio->dev_open) != 0) ? 3u : 1u;
        bool strt_gone = false;
        if (!usb_send_ctrl_pkt(dev, S2_USB_CMD_START, flags, 1500u, &strt_gone)) {
            if (!strt_gone && ++usb_io_fail_streak >= 2) {
                fprintf(stderr, "[USB] Consecutive STRT failures (%d); resetting USB device...\n",
                        usb_io_fail_streak);
                (void)libusb_reset_device(dev);
                usb_io_fail_streak = 0;
            }
            framestore_set_status(a->store, CONN_ERROR, true,
                                  "OunceDVR USB - Handshake failed",
                                  "USB STRT command timed out. Retrying...");
            libusb_release_interface(dev, 0);
            libusb_close(dev);
            interruptible_sleep(a->running, 500);
            continue;
        }
        fprintf(stderr, "[USB] STRT sent (flags=0x%x); reading EP1_IN...\n", flags);
        audio_flush_ring(a->audio);

        UsbReader r;
        memset(&r, 0, sizeof(r));
        r.dev          = dev;
        r.buf          = bulk_buf;
        r.buf_cap      = S2_USB_BULK_BUF_SZ;
        r.audio_active = (flags & 2u) != 0u;
        r.ctrl         = a->ctrl;
        r.running      = a->running;

        usb_vq_drain(&vq);
        uint32_t rst_idx = 0u;
        if (usb_vq_wait_slot(&vq, &rst_idx)) {
            vq.slots[rst_idx].reset_session = true;
            vq.slots[rst_idx].plen          = 0u;
            usb_vq_commit_slot(&vq);
        }
        framestore_set_status(a->store, CONN_CONNECTED, true,
                              "OunceDVR USB - Connected",
                              "Connected over USB-C — waiting for video...");

        bool logged_first_v = false, logged_first_a = false;
        while (SDL_AtomicGet(a->running) != 0) {
            if (!usb_flush_pending_ctrl(&r)) break;
            uint8_t m4[4];
            if (!usb_read_exact(&r, m4, 4)) {
                fprintf(stderr, "[USB] read_exact(magic) ended\n");
                break;
            }
            uint32_t magic = rd_u32le(m4);

            if (magic == S2_MAGIC) {
                uint8_t rest[12];
                if (!usb_read_exact(&r, rest, 12)) break;
                uint16_t codec     = rd_u16le(rest + 0);
                uint16_t hdr_flags = rd_u16le(rest + 2);
                uint32_t plen      = rd_u32le(rest + 4);
                uint32_t wh        = rd_u32le(rest + 8);
                int w = (int)(wh >> 16);
                int h = (int)(wh & 0xFFFFu);
                if (!logged_first_v) {
                    fprintf(stderr, "[USB] first S2ST: codec=%u flags=0x%x plen=%u %dx%d\n",
                            codec, hdr_flags, plen, w, h);
                    logged_first_v = true;
                }
                if (codec < CODEC_MJPEG || codec > CODEC_DELTA_TILE ||
                    plen == 0 || plen > 4u * 1024u * 1024u ||
                    w <= 0 || h <= 0 || w > MAX_FRAME_DIM || h > MAX_FRAME_DIM) {
                    fprintf(stderr, "[USB] bad S2ST hdr: codec=%u plen=%u %dx%d\n", codec, plen, w, h);
                    break;
                }
                uint32_t slot_idx = 0u;
                if (!usb_vq_wait_slot(&vq, &slot_idx)) break;
                UsbVideoPkt* slot = &vq.slots[slot_idx];
                if (plen > slot->cap) {
                    uint8_t* np = (uint8_t*)realloc(slot->data, (size_t)plen + AV_INPUT_BUFFER_PADDING_SIZE);
                    if (!np) break;
                    slot->data = np;
                    slot->cap  = plen;
                }
                if (!usb_read_exact(&r, slot->data, plen)) break;
                memset(slot->data + plen, 0, AV_INPUT_BUFFER_PADDING_SIZE);
                slot->plen          = plen;
                slot->codec         = codec;
                slot->flags         = hdr_flags;
                slot->w             = w;
                slot->h             = h;
                slot->reset_session = false;
                usb_vq_commit_slot(&vq);
            } else if (magic == SW2A_MAGIC) {
                uint8_t len4[4];
                if (!usb_read_exact(&r, len4, 4)) break;
                uint32_t plen = rd_u32le(len4);
                if (!logged_first_a) {
                    fprintf(stderr, "[USB] first SW2A: plen=%u\n", plen);
                    logged_first_a = true;
                }
                if (plen == 0 || plen > 256u * 1024u) {
                    fprintf(stderr, "[USB] bad SW2A plen=%u\n", plen);
                    break;
                }
                if (plen > pcm_cap) {
                    uint8_t* nb = (uint8_t*)realloc(pcm, plen);
                    if (!nb) break;
                    pcm = nb;
                    pcm_cap = plen;
                }
                if (!usb_read_exact(&r, pcm, plen)) break;
                if (a->audio) audio_push_pcm(a->audio, pcm, plen);
            } else {
                fprintf(stderr, "[USB] bad magic=0x%08X (desync)\n", magic);
                break;
            }
        }

        if (logged_first_v || logged_first_a) {
            usb_io_fail_streak = 0;
        }
        /* Skip STOP only when device is physically unplugged; send 200ms STOP on timeout/normal disconnect */
        if (!r.device_gone) {
            (void)usb_send_ctrl_pkt(dev, S2_USB_CMD_STOP, 0u, 200u, NULL);
            if ((r.io_error || r.timeout_disconnect) && SDL_AtomicGet(a->running) != 0) {
                if (++usb_io_fail_streak >= 2) {
                    fprintf(stderr, "[USB] Consecutive I/O/timeout errors (%d); resetting USB device...\n",
                            usb_io_fail_streak);
                    (void)libusb_reset_device(dev);
                    usb_io_fail_streak = 0;
                }
            }
        } else {
            usb_io_fail_streak = 0;
        }
        usb_vq_drain(&vq);
        audio_flush_ring(a->audio);
        libusb_release_interface(dev, 0);
        libusb_close(dev);
        interruptible_sleep(a->running, 500);
    }

    SDL_LockMutex(vq.mtx);
    vq.stop = true;
    SDL_CondBroadcast(vq.cv_not_empty);
    SDL_UnlockMutex(vq.mtx);
    SDL_WaitThread(dec_thr, NULL);
    for (uint32_t i = 0u; i < S2_USB_VQ_SLOTS; i++) {
        free(vq.slots[i].data);
    }
    SDL_DestroyCond(vq.cv_not_full);
    SDL_DestroyCond(vq.cv_not_empty);
    SDL_DestroyMutex(vq.mtx);
    free(bulk_buf);
    free(pcm);
    libusb_exit(uctx);
    return 0;
}
#endif

/* --- Race-Free StreamSession Lifecycle --- */

typedef struct {
    bool         active;
    bool         usb_mode;
    char         host[128];
    uint16_t     port;
    uint16_t     ctrl_port;
    SDL_atomic_t running;
    CtrlState    ctrl;
    ThreadArgs   vargs;
    ThreadArgs   aargs;
    SDL_Thread*  vthr;
    SDL_Thread*  athr;
    SDL_Thread*  cthr;
} StreamSession;

static void session_stop(StreamSession* sess, AudioState* audio, FrameStore* store) {
    if (!sess || !sess->active) return;
    SDL_AtomicSet(&sess->running, 0);
    if (sess->ctrl.mtx && sess->ctrl.cv) {
        SDL_LockMutex(sess->ctrl.mtx);
        SDL_CondBroadcast(sess->ctrl.cv);
        SDL_UnlockMutex(sess->ctrl.mtx);
    }
    if (sess->cthr) { SDL_WaitThread(sess->cthr, NULL); sess->cthr = NULL; }
    if (sess->vthr) { SDL_WaitThread(sess->vthr, NULL); sess->vthr = NULL; }
    if (sess->athr) { SDL_WaitThread(sess->athr, NULL); sess->athr = NULL; }
    if (sess->ctrl.cv)  { SDL_DestroyCond(sess->ctrl.cv);   sess->ctrl.cv  = NULL; }
    if (sess->ctrl.mtx) { SDL_DestroyMutex(sess->ctrl.mtx); sess->ctrl.mtx = NULL; }
    audio_flush_ring(audio);
    framestore_reset_telemetry(store, sess->usb_mode);
    sess->active = false;
}

static bool session_start(StreamSession* sess, AudioState* audio, FrameStore* store,
                          bool usb_mode, const char* host, uint16_t port,
                          int init_bitrate_mbps, bool init_home_720p,
                          bool push_br, bool push_res) {
    session_stop(sess, audio, store);
#ifndef HAVE_LIBUSB
    if (usb_mode) {
        framestore_set_status(store, CONN_ERROR, true,
                              "OunceDVR USB - Not Supported",
                              "This binary was compiled without libusb-1.0 support. Switch to Wi-Fi mode.");
        return false;
    }
#endif
    memset(sess, 0, sizeof(*sess));
    sess->usb_mode  = usb_mode;
    snprintf(sess->host, sizeof(sess->host), "%.127s", (host && host[0]) ? host : "");
    sess->port      = (port >= 1u && port <= 65534u) ? port : 9091u;
    sess->ctrl_port = (sess->port > 1u) ? (uint16_t)(sess->port - 1u) : 0u;
    SDL_AtomicSet(&sess->running, 1);

    audio_set_mode_and_flush(audio, usb_mode);

    sess->ctrl.mtx          = SDL_CreateMutex();
    sess->ctrl.cv           = SDL_CreateCond();
    snprintf(sess->ctrl.host, sizeof(sess->ctrl.host), "%.127s", sess->host);
    sess->ctrl.ctrl_port    = sess->ctrl_port;
    sess->ctrl.running      = &sess->running;
    sess->ctrl.want_br_mbps = init_bitrate_mbps;
    sess->ctrl.has_br       = push_br;
    sess->ctrl.want_720p    = init_home_720p;
    sess->ctrl.has_res      = push_res;
    sess->ctrl.has_usb      = false;

    snprintf(sess->vargs.host, sizeof(sess->vargs.host), "%.127s", sess->host);
    sess->vargs.port    = sess->port;
    sess->vargs.running = &sess->running;
    sess->vargs.store   = store;
    sess->vargs.audio   = audio;
    sess->vargs.ctrl    = &sess->ctrl;

    snprintf(sess->aargs.host, sizeof(sess->aargs.host), "%.127s", sess->host);
    sess->aargs.port    = (uint16_t)(sess->port + 1u);
    sess->aargs.running = &sess->running;
    sess->aargs.store   = store;
    sess->aargs.audio   = audio;
    sess->aargs.ctrl    = &sess->ctrl;

    if (usb_mode) {
        framestore_set_status(store, CONN_CONNECTING, true,
                              "OunceDVR USB - Connecting...",
                              "Waiting for OunceDVR over USB-C...");
#ifdef HAVE_LIBUSB
        sess->vthr = SDL_CreateThread(usb_thread_fn, "s2_usb", &sess->vargs);
#endif
    } else {
        char ttl[160], msg[256];
        snprintf(ttl, sizeof(ttl), "OunceDVR (%.96s:%u) - Connecting...", sess->host, sess->port);
        snprintf(msg, sizeof(msg), "Connecting to %.96s:%u over Wi-Fi...", sess->host, sess->port);
        framestore_set_status(store, CONN_CONNECTING, false, ttl, msg);
        sess->vthr = SDL_CreateThread(video_thread_fn, "s2_video", &sess->vargs);
        sess->athr = (SDL_AtomicGet(&audio->dev_open) != 0) ? SDL_CreateThread(audio_thread_fn, "s2_audio", &sess->aargs) : NULL;
        sess->cthr = (sess->ctrl.mtx && sess->ctrl.cv && sess->ctrl_port != 0u)
            ? SDL_CreateThread(ctrl_thread_fn, "s2_ctrl", &sess->ctrl) : NULL;
    }
    sess->active = true;
    return true;
}

/* --- Config Persistence (config.ini via SDL_RWFromFile) --- */

typedef enum {
    HUD_ALWAYS = 0,
    HUD_AUTO   = 1,
    HUD_OFF    = 2
} HudMode;

typedef struct {
    bool     usb_mode;
    char     host[128];
    uint16_t port;
    int      bitrate_mbps;
    bool     home_720p;
    bool     vsync;
    bool     muted;
    int      volume_pct;
    bool     fullscreen;
    HudMode  hud_mode;
} AppConfig;

static void config_set_defaults(AppConfig* cfg) {
    memset(cfg, 0, sizeof(*cfg));
#ifdef HAVE_LIBUSB
    cfg->usb_mode = true;
#else
    cfg->usb_mode = false;
#endif
    cfg->host[0]      = '\0';
    cfg->port         = 9091u;
    cfg->bitrate_mbps = cfg->usb_mode ? 30 : 14;
    cfg->home_720p    = false;
    cfg->vsync        = false;
    cfg->muted        = false;
    cfg->volume_pct   = 100;
    cfg->fullscreen   = false;
    cfg->hud_mode     = HUD_ALWAYS;
}

#if !defined(_WIN32) && !defined(__APPLE__)
static void ensure_dir_recursive(const char* dir) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%.511s", dir);
    size_t len = strlen(tmp);
    while (len > 1u && tmp[len - 1u] == '/') tmp[--len] = '\0';
    for (size_t i = 1u; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            (void)mkdir(tmp, 0700);
            tmp[i] = '/';
        }
    }
    (void)mkdir(tmp, 0700);
}
#endif

static bool config_build_path(char* out, size_t cap, bool create_dirs) {
#if defined(_WIN32) || defined(__APPLE__)
    (void)create_dirs;
    char* pref = SDL_GetPrefPath("OunceDVR", "OunceDVR");
    if (!pref) return false;
    int n = snprintf(out, cap, "%sconfig.ini", pref);
    SDL_free(pref);
    return n > 0 && (size_t)n < cap;
#else
    const char* xdg = getenv("XDG_CONFIG_HOME");
    char dir[512];
    if (xdg && xdg[0] != '\0') {
        int n = snprintf(dir, sizeof(dir), "%.440s/ouncedvr", xdg);
        if (n <= 0 || (size_t)n >= sizeof(dir)) return false;
    } else {
        const char* home = getenv("HOME");
        if (home && home[0] != '\0') {
            int n = snprintf(dir, sizeof(dir), "%.420s/.config/ouncedvr", home);
            if (n <= 0 || (size_t)n >= sizeof(dir)) return false;
        } else {
            char* pref = SDL_GetPrefPath("OunceDVR", "OunceDVR");
            if (!pref) return false;
            int n = snprintf(out, cap, "%sconfig.ini", pref);
            SDL_free(pref);
            return n > 0 && (size_t)n < cap;
        }
    }
    if (create_dirs) {
        ensure_dir_recursive(dir);
    }
    int n = snprintf(out, cap, "%s/config.ini", dir);
    return n > 0 && (size_t)n < cap;
#endif
}

static char* trim_ws(char* s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0u && isspace((unsigned char)s[n - 1u])) s[--n] = '\0';
    return s;
}

static void config_load(AppConfig* cfg) {
    config_set_defaults(cfg);
    char path[640];
    if (!config_build_path(path, sizeof(path), false)) return;
    SDL_RWops* rw = SDL_RWFromFile(path, "rb");
    if (!rw) return;

    Sint64 sz = SDL_RWsize(rw);
    if (sz <= 0 || sz > 65536) {
        SDL_RWclose(rw);
        return;
    }
    char* buf = (char*)malloc((size_t)sz + 1u);
    if (!buf) {
        SDL_RWclose(rw);
        return;
    }
    size_t rd = SDL_RWread(rw, buf, 1u, (size_t)sz);
    SDL_RWclose(rw);
    buf[rd] = '\0';

    char* line = buf;
    if (rd >= 3u &&
        (unsigned char)buf[0] == 0xEFu &&
        (unsigned char)buf[1] == 0xBBu &&
        (unsigned char)buf[2] == 0xBFu) {
        line += 3;
    }
    while (line && *line) {
        char* nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        char* eq = strchr(line, '=');
        if (eq) {
            *eq = '\0';
            char* k = trim_ws(line);
            char* v = trim_ws(eq + 1);
            if (strcmp(k, "mode") == 0) {
                cfg->usb_mode = (strcmp(v, "usb") == 0);
            } else if (strcmp(k, "host") == 0 && v[0] != '\0') {
                snprintf(cfg->host, sizeof(cfg->host), "%.127s", v);
            } else if (strcmp(k, "port") == 0) {
                long p = strtol(v, NULL, 10);
                if (p >= 1 && p <= 65534) cfg->port = (uint16_t)p;
            } else if (strcmp(k, "bitrate") == 0) {
                long b = strtol(v, NULL, 10);
                if (b >= 4 && b <= 200) cfg->bitrate_mbps = kBitratePresets[bitrate_nearest_idx((int)b)];
            } else if (strcmp(k, "home_720p") == 0) {
                cfg->home_720p = (atoi(v) != 0);
            } else if (strcmp(k, "vsync") == 0) {
                cfg->vsync = (atoi(v) != 0);
            } else if (strcmp(k, "muted") == 0) {
                cfg->muted = (atoi(v) != 0);
            } else if (strcmp(k, "volume") == 0) {
                char* endp = NULL;
                long vol = strtol(v, &endp, 10);
                if (endp && endp != v) {
                    if (vol < 0) vol = 0;
                    if (vol > 100) vol = 100;
                    cfg->volume_pct = (int)vol;
                }
            } else if (strcmp(k, "fullscreen") == 0) {
                cfg->fullscreen = (atoi(v) != 0);
            } else if (strcmp(k, "hud_mode") == 0) {
                if (strcmp(v, "auto") == 0) cfg->hud_mode = HUD_AUTO;
                else if (strcmp(v, "off") == 0) cfg->hud_mode = HUD_OFF;
                else cfg->hud_mode = HUD_ALWAYS;
            }
        }
        line = nl ? (nl + 1) : NULL;
    }
    free(buf);
#ifndef HAVE_LIBUSB
    cfg->usb_mode = false;
#endif
}

#ifdef _WIN32
static wchar_t* win_utf8_to_wide(const char* s) {
    if (!s) return NULL;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (wlen <= 0) return NULL;
    wchar_t* w = (wchar_t*)malloc((size_t)wlen * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, wlen) <= 0) {
        free(w);
        return NULL;
    }
    return w;
}
#endif

static void config_save(const AppConfig* cfg) {
    char path[640];
    if (!config_build_path(path, sizeof(path), true)) return;
    char tmp_path[656];
    int tn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (tn <= 0 || (size_t)tn >= sizeof(tmp_path)) return;

    SDL_RWops* rw = SDL_RWFromFile(tmp_path, "wb");
    if (!rw) return;

    const char* hud_s = (cfg->hud_mode == HUD_AUTO) ? "auto" : (cfg->hud_mode == HUD_OFF ? "off" : "always");
    char out[512];
    int n = snprintf(out, sizeof(out),
                     "mode=%s\n"
                     "host=%.127s\n"
                     "port=%u\n"
                     "bitrate=%d\n"
                     "home_720p=%d\n"
                     "vsync=%d\n"
                     "muted=%d\n"
                     "volume=%d\n"
                     "fullscreen=%d\n"
                     "hud_mode=%s\n",
                     cfg->usb_mode ? "usb" : "wifi",
                     cfg->host,
                     (unsigned)cfg->port,
                     cfg->bitrate_mbps,
                     cfg->home_720p ? 1 : 0,
                     cfg->vsync ? 1 : 0,
                     cfg->muted ? 1 : 0,
                     cfg->volume_pct,
                     cfg->fullscreen ? 1 : 0,
                     hud_s);
    bool wrote_ok = (n > 0) && (n < (int)sizeof(out)) &&
                    (SDL_RWwrite(rw, out, 1u, (size_t)n) == (size_t)n);
    SDL_RWclose(rw);
    if (!wrote_ok) {
#ifdef _WIN32
        wchar_t* wtmp = win_utf8_to_wide(tmp_path);
        if (wtmp) {
            (void)DeleteFileW(wtmp);
            free(wtmp);
        }
#else
        (void)remove(tmp_path);
#endif
        return;
    }
#ifdef _WIN32
    {
        wchar_t* wtmp = win_utf8_to_wide(tmp_path);
        wchar_t* wdst = win_utf8_to_wide(path);
        if (wtmp && wdst) {
            if (!MoveFileExW(wtmp, wdst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                (void)DeleteFileW(wdst);
                if (!MoveFileExW(wtmp, wdst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                    (void)DeleteFileW(wtmp);
                }
            }
        } else if (wtmp) {
            (void)DeleteFileW(wtmp);
        }
        free(wtmp);
        free(wdst);
    }
#else
    if (rename(tmp_path, path) != 0) {
        (void)remove(tmp_path);
    }
#endif
}

/* --- Embedded 8x16 ASCII Bitmap Font (32..126, Zero External Files) --- */


/* --- Pure C11 Immediate-Mode SDL2 GUI --- */

typedef enum {
    UI_MODE_LAUNCHER  = 0,
    UI_MODE_STREAMING = 1
} UiMode;

typedef struct {
    char     buf[128];
    int      len;
    int      cursor;
    bool     focused;
    bool     sel_all;
    uint64_t blink_t0;
    bool     caret_vis;
} TextBox;

typedef struct {
    SDL_Texture* font_tex_1x;
    SDL_Texture* font_tex_2x;
    SDL_Texture* corner_tex;
    int          win_w;
    int          win_h;
    int          ren_w;
    int          ren_h;
    float        dpi_sx;
    float        dpi_sy;
    int          mouse_x;
    int          mouse_y;
    bool         mouse_down;
    bool         mouse_clicked;
    bool         clicked_textbox;
    uint64_t     last_mouse_move;
    float        hover_alpha;
    UiMode       mode;
    bool         drawer_open;
    int          drawer_scroll;
    int          drawer_max_scroll;
    int          input_clip_min_y;   /* >=0: ignore pointer hit-tests above this logical Y (fixed drawer header) */
    bool         draft_usb_mode;
    int          bitrate_mbps;
    int          pending_br_mbps;
    uint64_t     pending_br_set_tick;
    int          pending_home_720p;   /* -1 = none, 0 = 1080p pending, 1 = 720p pending */
    uint64_t     pending_home_set_tick;
    int          pending_usb_enabled; /* -1 = none, 0 = OFF pending, 1 = ON pending */
    uint64_t     pending_usb_set_tick;
    int          last_synced_sw_mbps;
    int          last_synced_home_720p;
    int          last_synced_usb;    /* last usb_enabled value reported by Switch (-1 = unknown) */
    int          switch_usb_enabled; /* -1 = unknown, 0 = OFF, 1 = ON */
    bool         vol_dragging;
    bool         vol_drag_dirty;
    TextBox      ip_box;
    char         launcher_err[256];
} GuiState;

static void textbox_set(TextBox* tb, const char* s) {
    snprintf(tb->buf, sizeof(tb->buf), "%.127s", s ? s : "");
    tb->len    = (int)strlen(tb->buf);
    tb->cursor = tb->len;
    tb->sel_all = false;
}

static void textbox_focus(TextBox* tb, bool focus, const SDL_Rect* logical_rect) {
    if (tb->focused == focus) return;
    tb->focused   = focus;
    tb->sel_all   = false;
    tb->blink_t0  = SDL_GetPerformanceCounter();
    tb->caret_vis = true;
    if (focus) {
        if (logical_rect) {
            SDL_Rect r = *logical_rect;
            SDL_SetTextInputRect(&r);
        }
        SDL_StartTextInput();
    } else {
        SDL_StopTextInput();
    }
}

static bool is_valid_host_char(char c) {
    unsigned char uc = (unsigned char)c;
    return isalnum(uc) || c == '.' || c == ':' || c == '-' || c == '_' || c == '%' || c == '[' || c == ']';
}

static void textbox_insert_str(TextBox* tb, const char* s) {
    if (!s || !*s) return;
    if (tb->sel_all) {
        tb->buf[0]  = '\0';
        tb->len     = 0;
        tb->cursor  = 0;
        tb->sel_all = false;
    }
    for (const char* p = s; *p; p++) {
        if (!is_valid_host_char(*p)) continue;
        if (tb->len >= (int)sizeof(tb->buf) - 1) break;
        memmove(tb->buf + tb->cursor + 1, tb->buf + tb->cursor, (size_t)(tb->len - tb->cursor + 1));
        tb->buf[tb->cursor] = *p;
        tb->cursor++;
        tb->len++;
    }
    tb->blink_t0  = SDL_GetPerformanceCounter();
    tb->caret_vis = true;
}

static void textbox_handle_keydown(TextBox* tb, SDL_Keycode k, Uint16 mod) {
    bool accel = ((mod & KMOD_CTRL) != 0) || ((mod & KMOD_GUI) != 0);
    if (accel && k == SDLK_a) {
        tb->sel_all = (tb->len > 0);
        tb->cursor  = tb->len;
        return;
    }
    if (accel && k == SDLK_c) {
        if (tb->len > 0) (void)SDL_SetClipboardText(tb->buf);
        return;
    }
    if (accel && k == SDLK_v) {
        char* clip = SDL_GetClipboardText();
        if (clip) {
            textbox_insert_str(tb, clip);
            SDL_free(clip);
        }
        return;
    }
    if (k == SDLK_BACKSPACE) {
        if (tb->sel_all) {
            tb->buf[0] = '\0'; tb->len = 0; tb->cursor = 0; tb->sel_all = false;
        } else if (tb->cursor > 0) {
            memmove(tb->buf + tb->cursor - 1, tb->buf + tb->cursor, (size_t)(tb->len - tb->cursor + 1));
            tb->cursor--;
            tb->len--;
        }
    } else if (k == SDLK_DELETE) {
        if (tb->sel_all) {
            tb->buf[0] = '\0'; tb->len = 0; tb->cursor = 0; tb->sel_all = false;
        } else if (tb->cursor < tb->len) {
            memmove(tb->buf + tb->cursor, tb->buf + tb->cursor + 1, (size_t)(tb->len - tb->cursor));
            tb->len--;
        }
    } else if (k == SDLK_LEFT) {
        tb->sel_all = false;
        if (tb->cursor > 0) tb->cursor--;
    } else if (k == SDLK_RIGHT) {
        tb->sel_all = false;
        if (tb->cursor < tb->len) tb->cursor++;
    } else if (k == SDLK_HOME) {
        tb->sel_all = false;
        tb->cursor = 0;
    } else if (k == SDLK_END) {
        tb->sel_all = false;
        tb->cursor = tb->len;
    }
    tb->blink_t0  = SDL_GetPerformanceCounter();
    tb->caret_vis = true;
}

static void gui_destroy_textures(GuiState* g) {
    if (g->font_tex_1x) { SDL_DestroyTexture(g->font_tex_1x); g->font_tex_1x = NULL; }
    if (g->font_tex_2x) { SDL_DestroyTexture(g->font_tex_2x); g->font_tex_2x = NULL; }
    if (g->corner_tex)  { SDL_DestroyTexture(g->corner_tex);  g->corner_tex  = NULL; }
}

static SDL_Texture* gui_upload_alpha_atlas(SDL_Renderer* ren, const uint8_t* alpha, int aw, int ah, bool linear) {
    uint32_t* pix = (uint32_t*)malloc((size_t)aw * (size_t)ah * sizeof(uint32_t));
    if (!pix) return NULL;
    for (size_t i = 0; i < (size_t)aw * (size_t)ah; i++) {
        uint32_t a = (uint32_t)alpha[i];
        pix[i] = (a << 24) | 0x00FFFFFFu;
    }
    SDL_Texture* tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, aw, ah);
    if (tex) {
        SDL_UpdateTexture(tex, NULL, pix, aw * 4);
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
#if SDL_VERSION_ATLEAST(2, 0, 12)
        SDL_SetTextureScaleMode(tex, linear ? SDL_ScaleModeBest : SDL_ScaleModeNearest);
#endif
    }
    free(pix);
    return tex;
}

static void gui_ensure_textures(GuiState* g, SDL_Renderer* ren) {
    if (!g->font_tex_1x) {
        /* 1x native 14px DIN Alternate Bold atlas (crisp 1:1 on 100%-DPI Windows/Linux) */
        g->font_tex_1x = gui_upload_alpha_atlas(ren, kVFontAlpha_1X, S2_VFONT_1X_ATLAS_W, S2_VFONT_1X_ATLAS_H, true);
    }
    if (!g->font_tex_2x) {
        /* 2x native 28px DIN Alternate Bold atlas (crisp 1:1 on Retina macOS / HiDPI Windows) */
        g->font_tex_2x = gui_upload_alpha_atlas(ren, kVFontAlpha_2X, S2_VFONT_2X_ATLAS_W, S2_VFONT_2X_ATLAS_H, true);
    }
    if (!g->corner_tex) {
        /* 16x16 top-left quarter circle (anti-aliased) for smooth 9-slice rounded rects */
        const int sz = 16;
        uint32_t pix[16 * 16];
        const float r = (float)sz;
        for (int y = 0; y < sz; y++) {
            for (int x = 0; x < sz; x++) {
                float dx = r - ((float)x + 0.5f);
                float dy = r - ((float)y + 0.5f);
                float dist = sqrtf(dx * dx + dy * dy);
                float cov = r - dist + 0.5f;
                if (cov < 0.0f) cov = 0.0f;
                if (cov > 1.0f) cov = 1.0f;
                uint32_t a = (uint32_t)lroundf(cov * 255.0f);
                pix[y * sz + x] = (a << 24) | 0x00FFFFFFu;
            }
        }
        g->corner_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, sz, sz);
        if (g->corner_tex) {
            SDL_UpdateTexture(g->corner_tex, NULL, pix, sz * 4);
            SDL_SetTextureBlendMode(g->corner_tex, SDL_BLENDMODE_BLEND);
        }
    }
}

static SDL_Rect gui_to_phys(const GuiState* g, SDL_Rect r) {
    int x0 = (int)lroundf((float)r.x * g->dpi_sx);
    int y0 = (int)lroundf((float)r.y * g->dpi_sy);
    int x1 = (int)lroundf((float)(r.x + r.w) * g->dpi_sx);
    int y1 = (int)lroundf((float)(r.y + r.h) * g->dpi_sy);
    SDL_Rect out = { x0, y0, (x1 > x0) ? (x1 - x0) : 0, (y1 > y0) ? (y1 - y0) : 0 };
    return out;
}

static bool pt_in_rect(int x, int y, SDL_Rect r) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void gui_fill_rect(SDL_Renderer* ren, const GuiState* g, SDL_Rect r, SDL_Color c) {
    SDL_Rect pr = gui_to_phys(g, r);
    if (pr.w <= 0 || pr.h <= 0) return;
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    SDL_RenderFillRect(ren, &pr);
}

static void gui_draw_rounded_rect(SDL_Renderer* ren, const GuiState* g, SDL_Rect r, int radius, SDL_Color c) {
    SDL_Rect pr = gui_to_phys(g, r);
    if (pr.w <= 0 || pr.h <= 0 || c.a == 0) return;
    int rad = (int)lroundf((float)radius * g->dpi_sx);
    if (rad > pr.w / 2) rad = pr.w / 2;
    if (rad > pr.h / 2) rad = pr.h / 2;
    if (rad <= 1 || !g->corner_tex) {
        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
        SDL_RenderFillRect(ren, &pr);
        return;
    }

    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    SDL_Rect mid = { pr.x, pr.y + rad, pr.w, pr.h - rad * 2 };
    SDL_Rect top = { pr.x + rad, pr.y, pr.w - rad * 2, rad };
    SDL_Rect bot = { pr.x + rad, pr.y + pr.h - rad, pr.w - rad * 2, rad };
    if (mid.h > 0) SDL_RenderFillRect(ren, &mid);
    if (top.w > 0) SDL_RenderFillRect(ren, &top);
    if (bot.w > 0) SDL_RenderFillRect(ren, &bot);

    SDL_SetTextureColorMod(g->corner_tex, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(g->corner_tex, c.a);
    SDL_Rect tl = { pr.x, pr.y, rad, rad };
    SDL_Rect tr = { pr.x + pr.w - rad, pr.y, rad, rad };
    SDL_Rect bl = { pr.x, pr.y + pr.h - rad, rad, rad };
    SDL_Rect br = { pr.x + pr.w - rad, pr.y + pr.h - rad, rad, rad };
    SDL_RenderCopyEx(ren, g->corner_tex, NULL, &tl, 0.0, NULL, SDL_FLIP_NONE);
    SDL_RenderCopyEx(ren, g->corner_tex, NULL, &tr, 0.0, NULL, SDL_FLIP_HORIZONTAL);
    SDL_RenderCopyEx(ren, g->corner_tex, NULL, &bl, 0.0, NULL, SDL_FLIP_VERTICAL);
    SDL_RenderCopyEx(ren, g->corner_tex, NULL, &br, 0.0, NULL, (SDL_RendererFlip)(SDL_FLIP_HORIZONTAL | SDL_FLIP_VERTICAL));
}

static void gui_draw_card(SDL_Renderer* ren, const GuiState* g, SDL_Rect r, int radius,
                          SDL_Color bg, SDL_Color border) {
    if (border.a > 0) {
        SDL_Rect outer = { r.x - 1, r.y - 1, r.w + 2, r.h + 2 };
        gui_draw_rounded_rect(ren, g, outer, radius + 1, border);
    }
    gui_draw_rounded_rect(ren, g, r, radius, bg);
}

static void gui_draw_dot(SDL_Renderer* ren, const GuiState* g, int cx, int cy, int rad, SDL_Color c) {
    SDL_Rect r = { cx - rad, cy - rad, rad * 2, rad * 2 };
    gui_draw_rounded_rect(ren, g, r, rad, c);
}

static void gui_draw_text_ex(SDL_Renderer* ren, const GuiState* g, int x, int y,
                             const char* text, SDL_Color c, float scale, int max_px_w) {
    if (!text || !*text || c.a == 0) return;
    float eff = scale * g->dpi_sx;
    bool use_1x = (eff < 1.35f) && (g->font_tex_1x != NULL);
    SDL_Texture* tex = use_1x ? g->font_tex_1x : g->font_tex_2x;
    const S2VFontGlyph* glyphs = use_1x ? kVFontGlyphs_1X : kVFontGlyphs_2X;
    float base_sc = use_1x ? 1.0f : 0.5f;
    if (!tex) return;

    SDL_SetTextureColorMod(tex, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(tex, c.a);

    float sc = scale * base_sc;
    float phys_sx = sc * g->dpi_sx;
    float phys_sy = sc * g->dpi_sy;
    bool exact_1to1 = (fabsf(phys_sx - 1.0f) < 0.02f && fabsf(phys_sy - 1.0f) < 0.02f);

    float cur_x = (float)x;
    int y_phys_base = (int)lroundf((float)y * g->dpi_sy);
    for (const unsigned char* p = (const unsigned char*)text; *p; p++) {
        unsigned char ch = *p;
        if (ch < 32u || ch > 126u) continue;
        const S2VFontGlyph* gl = &glyphs[ch - 32u];
        float adv_l = (float)gl->adv * sc;
        if (max_px_w > 0 && (cur_x - (float)x) + adv_l > (float)max_px_w) break;
        if (gl->w > 0u && gl->h > 0u) {
            SDL_Rect src = { (int)gl->u, (int)gl->v, (int)gl->w, (int)gl->h };
            SDL_Rect dst;
            if (exact_1to1) {
                dst.x = (int)lroundf(cur_x * g->dpi_sx) + (int)gl->xoff;
                dst.y = y_phys_base + (int)gl->yoff;
                dst.w = (int)gl->w;
                dst.h = (int)gl->h;
            } else {
                dst.x = (int)lroundf((cur_x + (float)gl->xoff * sc) * g->dpi_sx);
                dst.y = y_phys_base + (int)lroundf((float)gl->yoff * phys_sy);
                dst.w = (int)lroundf((float)gl->w * phys_sx);
                dst.h = (int)lroundf((float)gl->h * phys_sy);
                if (dst.w < 1) dst.w = 1;
                if (dst.h < 1) dst.h = 1;
            }
            SDL_RenderCopy(ren, tex, &src, &dst);
        }
        cur_x += adv_l;
    }
}

static int gui_text_width_n(const GuiState* g, const char* text, int n, float scale) {
    if (!text || n <= 0) return 0;
    bool use_1x = (g != NULL) && ((scale * g->dpi_sx) < 1.35f) && (g->font_tex_1x != NULL);
    const S2VFontGlyph* glyphs = use_1x ? kVFontGlyphs_1X : kVFontGlyphs_2X;
    float sc = scale * (use_1x ? 1.0f : 0.5f);
    float w = 0.0f;
    for (int i = 0; i < n && text[i]; i++) {
        unsigned char ch = (unsigned char)text[i];
        if (ch >= 32u && ch <= 126u) {
            w += (float)glyphs[ch - 32u].adv * sc;
        }
    }
    return (int)lroundf(w);
}

static int gui_text_width(const GuiState* g, const char* text, float scale) {
    if (!text) return 0;
    return gui_text_width_n(g, text, (int)strlen(text), scale);
}

static void gui_draw_text_centered(SDL_Renderer* ren, const GuiState* g, SDL_Rect r,
                                   const char* text, SDL_Color c, float scale) {
    int tw = gui_text_width(g, text, scale);
    int th = (int)lroundf((float)S2_VFONT_2X_LINE_H * scale * 0.5f);
    int tx = r.x + (r.w - tw) / 2;
    int ty = r.y + (r.h - th) / 2;
    gui_draw_text_ex(ren, g, tx, ty, text, c, scale, r.w - 4);
}

static int gui_draw_text_wrapped(SDL_Renderer* ren, const GuiState* g, int x, int y,
                                 int max_w, int max_lines, const char* text, SDL_Color c, float scale) {
    if (!text || !*text || max_w < 16) return 0;
    int line_h = (int)lroundf(((float)S2_VFONT_2X_LINE_H * 0.5f + 4.0f) * scale);
    const char* p = text;
    int lines = 0;
    while (*p && lines < max_lines) {
        while (*p == ' ') p++;
        if (!*p) break;
        int len = (int)strlen(p);
        int take = 0;
        int last_sp = -1;
        while (take < len) {
            if (p[take] == ' ') last_sp = take;
            int w = gui_text_width_n(g, p, take + 1, scale);
            if (w > max_w && take > 0) break;
            take++;
        }
        if (take < len && last_sp > 0) take = last_sp;
        if (take <= 0) take = 1;
        char line[256];
        if (take >= (int)sizeof(line)) take = (int)sizeof(line) - 1;
        memcpy(line, p, (size_t)take);
        line[take] = '\0';
        gui_draw_text_ex(ren, g, x, y + lines * line_h, line, c, scale, max_w);
        p += take;
        lines++;
    }
    return lines * line_h;
}

typedef enum {
    BTN_DEFAULT = 0,
    BTN_PRIMARY = 1,
    BTN_ACTIVE  = 2,
    BTN_DANGER  = 3,
    BTN_SUBTLE  = 4
} BtnStyle;

static bool gui_button(SDL_Renderer* ren, const GuiState* g, SDL_Rect r,
                       const char* label, BtnStyle style, bool enabled, float alpha_mul) {
    bool hit_ok  = enabled && (g->mouse_y >= g->input_clip_min_y);
    bool hovered = hit_ok && pt_in_rect(g->mouse_x, g->mouse_y, r);
    bool pressed = hovered && g->mouse_down;
    bool clicked = hovered && g->mouse_clicked;

    SDL_Color bg, border, fg;
    if (!enabled) {
        bg     = (SDL_Color){ 24, 24, 28, 175 };
        border = (SDL_Color){ 42, 42, 48, 120 };
        fg     = (SDL_Color){ 104, 104, 112, 200 };
    } else if (style == BTN_PRIMARY) {
        bg     = pressed ? (SDL_Color){ 210, 210, 216, 255 }
               : hovered ? (SDL_Color){ 255, 255, 255, 255 }
                         : (SDL_Color){ 242, 242, 245, 255 };
        border = (SDL_Color){ 242, 242, 245, 220 };
        fg     = (SDL_Color){ 16, 16, 18, 255 };
    } else if (style == BTN_ACTIVE) {
        bg     = pressed ? (SDL_Color){ 216, 216, 222, 255 }
               : hovered ? (SDL_Color){ 255, 255, 255, 255 }
                         : (SDL_Color){ 242, 242, 245, 255 };
        border = (SDL_Color){ 242, 242, 245, 240 };
        fg     = (SDL_Color){ 16, 16, 18, 255 };
    } else if (style == BTN_DANGER) {
        bg     = pressed ? (SDL_Color){ 156, 38, 46, 245 }
               : hovered ? (SDL_Color){ 224, 58, 66, 245 }
                         : (SDL_Color){ 192, 44, 52, 235 };
        border = (SDL_Color){ 255, 105, 97, 190 };
        fg     = (SDL_Color){ 255, 245, 246, 255 };
    } else if (style == BTN_SUBTLE) {
        bg     = pressed ? (SDL_Color){ 36, 36, 42, 230 }
               : hovered ? (SDL_Color){ 46, 46, 54, 235 }
                         : (SDL_Color){ 22, 22, 26, 215 };
        border = hovered ? (SDL_Color){ 120, 120, 130, 175 }
                         : (SDL_Color){ 255, 255, 255, 40 };
        fg     = (SDL_Color){ 240, 240, 244, 255 };
    } else {
        bg     = pressed ? (SDL_Color){ 44, 44, 52, 245 }
               : hovered ? (SDL_Color){ 52, 52, 60, 245 }
                         : (SDL_Color){ 37, 37, 43, 235 };
        border = hovered ? (SDL_Color){ 116, 116, 126, 180 }
                         : (SDL_Color){ 56, 56, 64, 190 };
        fg     = (SDL_Color){ 236, 236, 240, 255 };
    }

    if (alpha_mul < 0.999f) {
        bg.a     = (Uint8)lroundf((float)bg.a * alpha_mul);
        border.a = (Uint8)lroundf((float)border.a * alpha_mul);
        fg.a     = (Uint8)lroundf((float)fg.a * alpha_mul);
    }

    gui_draw_card(ren, g, r, 6, bg, border);
    gui_draw_text_centered(ren, g, r, label, fg, 1.0f);
    return clicked;
}

static void gui_draw_textbox(SDL_Renderer* ren, GuiState* g, SDL_Rect r, TextBox* tb,
                             bool enabled, const char* placeholder) {
    int pad_x = 10;
    int max_w = r.w - pad_x * 2;
    int view_start = 0;
    while (view_start < tb->cursor &&
           gui_text_width_n(g, tb->buf + view_start, tb->cursor - view_start, 1.0f) > max_w - 8) {
        view_start++;
    }

    bool hovered = enabled && (g->mouse_y >= g->input_clip_min_y) && pt_in_rect(g->mouse_x, g->mouse_y, r);
    if (hovered && g->mouse_clicked) {
        g->clicked_textbox = true;
        textbox_focus(tb, true, &r);
        int rel_x = g->mouse_x - (r.x + pad_x);
        int best = view_start;
        for (int i = view_start; i <= tb->len; i++) {
            int w = gui_text_width_n(g, tb->buf + view_start, i - view_start, 1.0f);
            if (w <= rel_x + 3) best = i;
            else break;
        }
        tb->cursor  = best;
        tb->sel_all = false;
        tb->blink_t0  = SDL_GetPerformanceCounter();
        tb->caret_vis = true;
    }

    SDL_Color bg     = enabled ? (SDL_Color){ 16, 16, 18, 245 } : (SDL_Color){ 22, 22, 26, 175 };
    SDL_Color border = !enabled     ? (SDL_Color){ 42, 42, 48, 100 }
                     : tb->focused  ? (SDL_Color){ 232, 232, 238, 240 }
                     : hovered      ? (SDL_Color){ 116, 116, 126, 195 }
                                    : (SDL_Color){ 56, 56, 64, 180 };
    gui_draw_card(ren, g, r, 6, bg, border);

    int th = (int)lroundf((float)S2_VFONT_2X_LINE_H * 0.5f);
    int ty = r.y + (r.h - th) / 2;

    if (tb->len > 0) {
        if (tb->focused && tb->sel_all) {
            int sel_w = gui_text_width(g, tb->buf + view_start, 1.0f);
            if (sel_w > max_w) sel_w = max_w;
            SDL_Rect sr = { r.x + pad_x, ty, sel_w, th };
            gui_fill_rect(ren, g, sr, (SDL_Color){ 90, 90, 102, 175 });
        }
        SDL_Color tc = enabled ? (SDL_Color){ 245, 245, 247, 255 } : (SDL_Color){ 112, 112, 120, 210 };
        gui_draw_text_ex(ren, g, r.x + pad_x, ty, tb->buf + view_start, tc, 1.0f, max_w);
    } else if (placeholder && *placeholder) {
        gui_draw_text_ex(ren, g, r.x + pad_x, ty, placeholder, (SDL_Color){ 112, 112, 120, 195 }, 1.0f, max_w);
    }

    if (enabled && tb->focused && tb->caret_vis) {
        int cx = r.x + pad_x + gui_text_width_n(g, tb->buf + view_start, tb->cursor - view_start, 1.0f);
        if (cx >= r.x + pad_x && cx <= r.x + r.w - pad_x) {
            SDL_Rect caret = { cx, ty - 1, 2, th + 2 };
            gui_fill_rect(ren, g, caret, (SDL_Color){ 245, 245, 247, 255 });
        }
    }
}

static const char* codec_short_name(uint16_t codec) {
    switch (codec) {
        case CODEC_H264:        return "H.264";
        case CODEC_MJPEG:       return "MJPEG";
        case CODEC_DELTA_STRIP: return "Delta";
        case CODEC_DELTA_TILE:  return "Tiles";
        default:                return "Video";
    }
}

/* --- Main Application Actions --- */

typedef struct {
    bool do_connect;
    bool do_disconnect;
    bool do_toggle_mute;
    bool do_toggle_fullscreen;
    bool do_toggle_vsync;
    bool do_set_bitrate;
    bool do_set_auto_br;
    int  new_br_idx;
    bool do_set_home_720p;
    bool new_home_720p;
    bool do_set_switch_usb;
    bool new_switch_usb;
    bool do_set_hud_mode;
    HudMode new_hud_mode;
    bool do_toggle_drawer;
    bool do_set_volume;
    int  new_volume_pct;
    bool save_volume;
    bool do_redraw;
} UiActions;

static void gui_volume_slider(SDL_Renderer* ren, GuiState* g, SDL_Rect hit_r,
                              int vol_pct, bool muted, UiActions* act) {
    if (vol_pct < 0) vol_pct = 0;
    if (vol_pct > 100) vol_pct = 100;

    int pad     = 8;
    int track_x = hit_r.x + pad;
    int track_w = hit_r.w - pad * 2;
    if (track_w < 16) track_w = 16;
    int track_h = 6;
    int track_y = hit_r.y + (hit_r.h - track_h) / 2;

    bool in_hit = (g->mouse_y >= g->input_clip_min_y) && pt_in_rect(g->mouse_x, g->mouse_y, hit_r);
    bool started_now = g->mouse_clicked && in_hit;
    if (started_now) {
        g->vol_dragging = g->mouse_down;
    }
    if (started_now || g->vol_dragging) {
        float t = (float)(g->mouse_x - track_x) / (float)track_w;
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        int next_vol = (int)lroundf(t * 100.0f);
        if (next_vol < 0) next_vol = 0;
        if (next_vol > 100) next_vol = 100;
        if (next_vol != vol_pct) {
            act->do_set_volume  = true;
            act->new_volume_pct = next_vol;
            if (g->mouse_down) {
                g->vol_drag_dirty = true;
            } else {
                act->save_volume  = true;
                g->vol_drag_dirty = false;
            }
            vol_pct = next_vol;
        }
        if (!g->mouse_down) {
            g->vol_dragging = false;
        }
    }

    bool hot = g->vol_dragging || in_hit;
    SDL_Rect track_r = { track_x, track_y, track_w, track_h };
    gui_draw_card(ren, g, track_r, 3,
                  (SDL_Color){ 32, 32, 37, 235 },
                  hot ? (SDL_Color){ 116, 116, 126, 180 } : (SDL_Color){ 52, 52, 58, 160 });

    int fill_w = (track_w * vol_pct) / 100;
    if (fill_w > 0) {
        SDL_Rect fill_r = { track_x, track_y, fill_w, track_h };
        SDL_Color fill_c = (muted || vol_pct == 0)
            ? (SDL_Color){ 156, 68, 82, 220 }
            : (SDL_Color){ 242, 242, 245, 245 };
        gui_draw_rounded_rect(ren, g, fill_r, 3, fill_c);
    }

    int kx = track_x + fill_w;
    int ky = hit_r.y + hit_r.h / 2;
    SDL_Color halo_c = muted ? (SDL_Color){ 214, 92, 108, 235 } : (SDL_Color){ 180, 180, 190, 210 };
    gui_draw_dot(ren, g, kx, ky, hot ? 9 : 8, halo_c);
    gui_draw_dot(ren, g, kx, ky, hot ? 6 : 5, (SDL_Color){ 245, 245, 247, 255 });
}

static void gui_render_launcher(SDL_Renderer* ren, GuiState* g, const AppConfig* cfg,
                                int br_idx, UiActions* act) {
    /* Deep slate backdrop */
    SDL_SetRenderDrawColor(ren, 16, 16, 18, 255);
    SDL_RenderClear(ren);

    int cw = 560;
    int ch = 532;
    if (cw > g->win_w - 24) cw = g->win_w - 24;
    if (ch > g->win_h - 24) ch = g->win_h - 24;
    if (cw < 360) cw = 360;
    if (ch < 456) ch = 456;
    int cx = (g->win_w - cw) / 2;
    int cy = (g->win_h - ch) / 2;
    if (cx < 8) cx = 8;
    if (cy < 8) cy = 8;

    SDL_Rect card = { cx, cy, cw, ch };
    gui_draw_card(ren, g, card, 12,
                  (SDL_Color){ 27, 27, 31, 248 },
                  (SDL_Color){ 46, 46, 52, 255 });

    /* Accent top strip */
    SDL_Rect accent = { cx + 24, cy + 1, cw - 48, 3 };
    gui_fill_rect(ren, g, accent, (SDL_Color){ 242, 242, 245, 220 });

    int px = cx + 26;
    int pw = cw - 52;
    int y  = cy + 18;

    gui_draw_text_ex(ren, g, px, y, "OunceDVR", (SDL_Color){ 245, 245, 247, 255 }, 1.25f, pw);
    y += 22;
    gui_draw_text_ex(ren, g, px, y, "USB-C & Wi-Fi / LAN Capture Client", (SDL_Color){ 152, 152, 160, 255 }, 1.0f, pw);
    y += 24;

    /* Transport mode */
    gui_draw_text_ex(ren, g, px, y, "CONNECTION MODE", (SDL_Color){ 152, 152, 160, 255 }, 1.0f, pw);
    y += 18;
    int half_w = (pw - 10) / 2;
    SDL_Rect btn_usb  = { px, y, half_w, 32 };
    SDL_Rect btn_wifi = { px + half_w + 10, y, pw - half_w - 10, 32 };
#ifdef HAVE_LIBUSB
    bool usb_avail = true;
    const char* usb_lbl = "USB-C";
#else
    bool usb_avail = false;
    const char* usb_lbl = "USB-C (N/A)";
#endif
    if (gui_button(ren, g, btn_usb, usb_lbl, g->draft_usb_mode ? BTN_ACTIVE : BTN_DEFAULT, usb_avail, 1.0f)) {
        if (!g->draft_usb_mode && kBitratePresets[br_idx] <= 14) {
            br_idx              = bitrate_nearest_idx(30);
            act->do_set_auto_br = true;
            act->new_br_idx     = br_idx;
        }
        g->draft_usb_mode = true;
        textbox_focus(&g->ip_box, false, NULL);
        g->launcher_err[0] = '\0';
    }
    if (gui_button(ren, g, btn_wifi, "Wi-Fi / LAN", !g->draft_usb_mode ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
        if (g->draft_usb_mode && kBitratePresets[br_idx] > 14) {
            br_idx              = bitrate_nearest_idx(14);
            act->do_set_auto_br = true;
            act->new_br_idx     = br_idx;
        }
        g->draft_usb_mode = false;
        g->launcher_err[0] = '\0';
    }
    y += 42;

    /* Switch IP field */
    gui_draw_text_ex(ren, g, px, y,
                     g->draft_usb_mode ? "SWITCH IP (used in Wi-Fi / LAN mode)" : "SWITCH IP ADDRESS",
                     (SDL_Color){ 152, 152, 160, 255 }, 1.0f, pw);
    y += 18;
    SDL_Rect ip_rect = { px, y, pw, 32 };
    gui_draw_textbox(ren, g, ip_rect, &g->ip_box, !g->draft_usb_mode, "e.g. 192.168.1.100");
    y += 42;

    /* Bitrate selector (4, 6, 8, 10, 14, 20, 30, 50, 75, 100 Mbps) */
    char br_hdr[64];
    bool wifi_exp = (!g->draft_usb_mode && kBitratePresets[br_idx] > 20);
    snprintf(br_hdr, sizeof(br_hdr), "GAME H.264 BITRATE (%d Mbps)%s",
             kBitratePresets[br_idx], wifi_exp ? "  [LAN / 5GHz]" : "");
    gui_draw_text_ex(ren, g, px, y, br_hdr,
                     wifi_exp ? (SDL_Color){ 245, 182, 66, 255 } : (SDL_Color){ 152, 152, 160, 255 },
                     1.0f, pw);
    y += 18;
    int gap = 6;
    int cols_r1 = 5;
    int bw1 = (pw - gap * (cols_r1 - 1)) / cols_r1;
    for (int i = 0; i < 5; i++) {
        char lbl[16];
        snprintf(lbl, sizeof(lbl), "%dM", kBitratePresets[i]);
        SDL_Rect br_r = { px + i * (bw1 + gap), y, (i == 4) ? (pw - 4 * (bw1 + gap)) : bw1, 26 };
        if (gui_button(ren, g, br_r, lbl, (br_idx == i) ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
            act->do_set_bitrate = true;
            act->new_br_idx     = i;
        }
    }
    y += 32;
    int cols_r2 = 5;
    int bw2 = (pw - gap * (cols_r2 - 1)) / cols_r2;
    for (int i = 0; i < 5; i++) {
        int idx = 5 + i;
        char lbl[16];
        snprintf(lbl, sizeof(lbl), "%dM", kBitratePresets[idx]);
        SDL_Rect br_r = { px + i * (bw2 + gap), y, (i == 4) ? (pw - 4 * (bw2 + gap)) : bw2, 26 };
        if (gui_button(ren, g, br_r, lbl, (br_idx == idx) ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
            act->do_set_bitrate = true;
            act->new_br_idx     = idx;
        }
    }
    y += 36;

    /* Home Res + Quick Toggles */
    gui_draw_text_ex(ren, g, px, y, "HOME SCREEN RES & OPTIONS", (SDL_Color){ 152, 152, 160, 255 }, 1.0f, pw);
    y += 18;
    int chip_w = (pw - gap * 4) / 5;
    SDL_Rect r_1080 = { px + 0 * (chip_w + gap), y, chip_w, 28 };
    SDL_Rect r_720  = { px + 1 * (chip_w + gap), y, chip_w, 28 };
    SDL_Rect r_vs   = { px + 2 * (chip_w + gap), y, chip_w, 28 };
    SDL_Rect r_mu   = { px + 3 * (chip_w + gap), y, chip_w, 28 };
    SDL_Rect r_fs   = { px + 4 * (chip_w + gap), y, pw - 4 * (chip_w + gap), 28 };

    if (gui_button(ren, g, r_1080, "1080p", !cfg->home_720p ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
        act->do_set_home_720p = true;
        act->new_home_720p    = false;
    }
    if (gui_button(ren, g, r_720, "720p", cfg->home_720p ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
        act->do_set_home_720p = true;
        act->new_home_720p    = true;
    }
#if SDL_VERSION_ATLEAST(2, 0, 18)
    bool vsync_ok = true;
#else
    bool vsync_ok = false;
#endif
    if (gui_button(ren, g, r_vs, "VSync", cfg->vsync ? BTN_ACTIVE : BTN_DEFAULT, vsync_ok, 1.0f)) {
        act->do_toggle_vsync = true;
    }
    if (gui_button(ren, g, r_mu, cfg->muted ? "Muted" : "Audio", cfg->muted ? BTN_DANGER : BTN_DEFAULT, true, 1.0f)) {
        act->do_toggle_mute = true;
    }
    if (gui_button(ren, g, r_fs, "Fullscreen", cfg->fullscreen ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
        act->do_toggle_fullscreen = true;
    }
    y += 38;

    /* Draggable Volume Slider (0%..100%) */
    int vol_show = act->do_set_volume ? act->new_volume_pct : cfg->volume_pct;
    char vol_lbl[64];
    snprintf(vol_lbl, sizeof(vol_lbl), "AUDIO VOLUME (%d%%%s)", vol_show, cfg->muted ? " - Muted" : "");
    gui_draw_text_ex(ren, g, px, y, vol_lbl,
                     cfg->muted ? (SDL_Color){ 248, 120, 134, 255 } : (SDL_Color){ 152, 152, 160, 255 },
                     1.0f, pw);
    y += 18;
    SDL_Rect r_vol = { px, y, pw, 24 };
    gui_volume_slider(ren, g, r_vol, vol_show, cfg->muted, act);
    y += 34;

    /* Primary Connect Button */
    SDL_Rect btn_conn = { px, y, pw, 40 };
    if (gui_button(ren, g, btn_conn, "Connect", BTN_PRIMARY, true, 1.0f)) {
        act->do_connect = true;
    }
    y += 48;

    if (g->launcher_err[0] != '\0') {
        gui_draw_text_wrapped(ren, g, px, y, pw, 2, g->launcher_err, (SDL_Color){ 248, 120, 134, 255 }, 1.0f);
    } else {
        gui_draw_text_ex(ren, g, px, y + 4,
                         "Tab:Menu  F:Full  M:Mute  Up/Dn:Vol  R:720p  [/]:Bitrate",
                         (SDL_Color){ 116, 116, 124, 230 }, 1.0f, pw);
    }
}

static void gui_render_streaming_overlay(SDL_Renderer* ren, GuiState* g, const AppConfig* cfg,
                                         const TelemetrySnap* tel, bool has_video_tex,
                                         bool active_usb_mode, const char* active_host, uint16_t active_port,
                                         int br_idx, UiActions* act) {
    /* 1. Top-Left Telemetry Pill */
    bool show_pill = (cfg->hud_mode == HUD_ALWAYS)
                  || (cfg->hud_mode == HUD_AUTO && (g->hover_alpha > 0.05f || g->drawer_open))
                  || (tel->conn_state != CONN_CONNECTED)
                  || !has_video_tex;

    int br_show = (g->bitrate_mbps >= 2) ? g->bitrate_mbps : kBitratePresets[br_idx];
    const char* audio_tag = cfg->muted ? " | MUTED"
                          : (cfg->volume_pct == 0 ? " | VOL 0%" : "");

    if (show_pill) {
        char pill[160];
        const char* mode_s = active_usb_mode ? "USB-C" : "Wi-Fi";
        if (tel->conn_state == CONN_CONNECTED && tel->stream_w > 0 && tel->stream_h > 0) {
            if (tel->fps > 0.05) {
                snprintf(pill, sizeof(pill), "%s | %s %dp | %.1f FPS | %.1f Mbps (%dM)%s",
                         mode_s, codec_short_name(tel->active_codec), tel->stream_h,
                         tel->fps, tel->mbps, br_show, audio_tag);
            } else {
                snprintf(pill, sizeof(pill), "%s | %s %dp | %dM%s",
                         mode_s, codec_short_name(tel->active_codec), tel->stream_h,
                         br_show, audio_tag);
            }
        } else if (tel->conn_state == CONN_ERROR) {
            snprintf(pill, sizeof(pill), "%s | Connection Error%s", mode_s, audio_tag);
        } else {
            snprintf(pill, sizeof(pill), "%s | Connecting...%s", mode_s, audio_tag);
        }

        float palpha = (cfg->hud_mode == HUD_AUTO && !g->drawer_open && tel->conn_state == CONN_CONNECTED && has_video_tex)
            ? g->hover_alpha : 1.0f;
        int pw = gui_text_width(g, pill, 1.0f) + 34;
        if (pw > g->win_w - 280) pw = g->win_w - 280;
        if (pw < 120) pw = 120;
        SDL_Rect pr = { 14, 14, pw, 30 };

        SDL_Color pbg  = { 18, 18, 21, (Uint8)lroundf(204.0f * palpha) };
        SDL_Color pbdr = { 255, 255, 255, (Uint8)lroundf(38.0f * palpha) };
        gui_draw_card(ren, g, pr, 8, pbg, pbdr);

        SDL_Color dot_c = (tel->conn_state == CONN_CONNECTED) ? (SDL_Color){ 46, 204, 113, 255 }
                        : (tel->conn_state == CONN_ERROR)     ? (SDL_Color){ 238, 82, 98, 255 }
                                                              : (SDL_Color){ 245, 166, 35, 255 };
        dot_c.a = (Uint8)lroundf(255.0f * palpha);
        gui_draw_dot(ren, g, pr.x + 14, pr.y + 15, 4, dot_c);

        SDL_Color txt_c = { 245, 245, 247, (Uint8)lroundf(255.0f * palpha) };
        gui_draw_text_ex(ren, g, pr.x + 25, pr.y + 7, pill, txt_c, 1.0f, pr.w - 30);
    }

    /* 2. Centered Connecting / Error Card when no video frame is drawn yet */
    if (!has_video_tex) {
        int cw = 520;
        int ch = 228;
        if (cw > g->win_w - 32) cw = g->win_w - 32;
        int avail_w = g->drawer_open ? (g->win_w - 344) : g->win_w;
        int cx = (avail_w - cw) / 2;
        if (cx < 14) cx = 14;
        int cy = (g->win_h - ch) / 2;
        if (cy < 56) cy = 56;

        SDL_Rect card = { cx, cy, cw, ch };
        gui_draw_card(ren, g, card, 10,
                      (SDL_Color){ 27, 27, 31, 240 },
                      (tel->conn_state == CONN_ERROR) ? (SDL_Color){ 230, 74, 92, 165 }
                                                      : (SDL_Color){ 46, 46, 52, 240 });

        int px = cx + 22;
        int pw = cw - 44;
        int y  = cy + 20;

        SDL_Color dot_c = (tel->conn_state == CONN_ERROR)     ? (SDL_Color){ 238, 82, 98, 255 }
                        : (tel->conn_state == CONN_CONNECTED) ? (SDL_Color){ 46, 204, 113, 255 }
                                                              : (SDL_Color){ 245, 166, 35, 255 };
        gui_draw_dot(ren, g, px + 6, y + 8, 5, dot_c);

        char hdr[160];
        if (active_usb_mode) {
            snprintf(hdr, sizeof(hdr), "USB-C Stream");
        } else {
            snprintf(hdr, sizeof(hdr), "Wi-Fi Stream (%.96s:%u)", active_host, active_port);
        }
        gui_draw_text_ex(ren, g, px + 20, y, hdr, (SDL_Color){ 245, 245, 247, 255 }, 1.0f, pw - 20);
        y += 30;

        const char* body = (tel->status_msg[0] != '\0') ? tel->status_msg : "Waiting for OunceDVR stream...";
        SDL_Color body_c = (tel->conn_state == CONN_ERROR) ? (SDL_Color){ 252, 152, 162, 255 }
                                                           : (SDL_Color){ 168, 168, 176, 255 };
        gui_draw_text_wrapped(ren, g, px, y, pw, 5, body, body_c, 1.0f);

        int by = cy + ch - 48;
        int bw = (pw - 12) / 2;
        SDL_Rect r_back = { px, by, bw, 32 };
        SDL_Rect r_set  = { px + bw + 12, by, pw - bw - 12, 32 };
        int dr_w = (g->win_w - 16 < 344) ? (g->win_w - 16) : 344;
        int dr_x = g->win_w - dr_w;
        int saved_clip_y = g->input_clip_min_y;
        if (g->drawer_open && g->mouse_x >= dr_x) {
            g->input_clip_min_y = g->win_h + 1;
        }
        if (gui_button(ren, g, r_back, "Back to Menu", BTN_DEFAULT, true, 1.0f)) {
            act->do_disconnect = true;
        }
        if (gui_button(ren, g, r_set, g->drawer_open ? "Close Settings" : "Settings (Tab)", BTN_ACTIVE, true, 1.0f)) {
            act->do_toggle_drawer = true;
        }
        g->input_clip_min_y = saved_clip_y;
    } else if (tel->conn_state == CONN_ERROR && tel->status_msg[0] != '\0' && !g->drawer_open) {
        /* Compact error banner while last frame remains visible */
        int bw = 540;
        if (bw > g->win_w - 40) bw = g->win_w - 40;
        SDL_Rect br = { (g->win_w - bw) / 2, 54, bw, 50 };
        gui_draw_card(ren, g, br, 8, (SDL_Color){ 48, 16, 24, 228 }, (SDL_Color){ 235, 82, 98, 190 });
        gui_draw_text_wrapped(ren, g, br.x + 12, br.y + 8, br.w - 24, 2,
                              tel->status_msg, (SDL_Color){ 255, 214, 218, 255 }, 1.0f);
    }

    /* 3. Auto-Hiding Top-Right Hover Bar */
    float bar_alpha = g->drawer_open ? 1.0f : g->hover_alpha;
    if (bar_alpha > 0.02f && !g->drawer_open) {
        int b_set_w  = 134;
        int b_fs_w   = 96;
        int b_mute_w = 72;
        int gap      = 8;
        int right_x  = g->win_w - 14;

        SDL_Rect r_set  = { right_x - b_set_w, 14, b_set_w, 30 };
        SDL_Rect r_fs   = { r_set.x - gap - b_fs_w, 14, b_fs_w, 30 };
        SDL_Rect r_mute = { r_fs.x - gap - b_mute_w, 14, b_mute_w, 30 };

        if (gui_button(ren, g, r_mute, cfg->muted ? "Muted" : "Mute",
                       cfg->muted ? BTN_DANGER : BTN_SUBTLE, true, bar_alpha)) {
            act->do_toggle_mute = true;
        }
        if (gui_button(ren, g, r_fs, cfg->fullscreen ? "Windowed" : "Fullscreen",
                       cfg->fullscreen ? BTN_ACTIVE : BTN_SUBTLE, true, bar_alpha)) {
            act->do_toggle_fullscreen = true;
        }
        if (gui_button(ren, g, r_set, "Settings (Tab)", BTN_SUBTLE, true, bar_alpha)) {
            act->do_toggle_drawer = true;
        }
    }

    /* 4. Right-Side Live Settings Drawer (fixed header + scrollable body) */
    if (g->drawer_open) {
        int dw = 344;
        if (dw > g->win_w - 16) dw = g->win_w - 16;
        SDL_Rect dr = { g->win_w - dw, 0, dw, g->win_h };
        gui_fill_rect(ren, g, dr, (SDL_Color){ 21, 21, 24, 244 });
        SDL_Rect div = { dr.x, 0, 2, g->win_h };
        gui_fill_rect(ren, g, div, (SDL_Color){ 54, 54, 62, 220 });

        int px = dr.x + 18;
        int pw = dw - 36;

        /* Fixed Header */
        int header_h = 48;
        g->input_clip_min_y = 0;
        gui_draw_text_ex(ren, g, px, 20, "LIVE SETTINGS", (SDL_Color){ 245, 245, 247, 255 }, 1.0f, pw - 36);
        SDL_Rect r_close = { dr.x + dw - 44, 16, 28, 26 };
        if (gui_button(ren, g, r_close, "X", BTN_DEFAULT, true, 1.0f)) {
            act->do_toggle_drawer = true;
        }
        SDL_Rect hsep = { dr.x + 2, header_h - 1, dw - 2, 1 };
        gui_fill_rect(ren, g, hsep, (SDL_Color){ 46, 46, 54, 200 });

        /* Clipped Scrollable Body */
        if (g->drawer_scroll < 0) g->drawer_scroll = 0;
        if (g->drawer_scroll > g->drawer_max_scroll) g->drawer_scroll = g->drawer_max_scroll;
        SDL_Rect body_log  = { dr.x + 2, header_h, dw - 2, (g->win_h > header_h) ? (g->win_h - header_h) : 0 };
        SDL_Rect body_phys = gui_to_phys(g, body_log);
        SDL_RenderSetClipRect(ren, &body_phys);
        g->input_clip_min_y = header_h;

        int y_start = header_h + 8;
        int y = y_start - g->drawer_scroll;

        /* Connection Status Card */
        bool has_err_msg = (tel->conn_state == CONN_ERROR && tel->status_msg[0] != '\0');
        int st_lines = has_err_msg ? 4 : (tel->status_msg[0] != '\0' ? 2 : 0);
        int st_h = (st_lines == 4) ? 110 : (st_lines == 2 ? 72 : 34);
        SDL_Rect st_r = { px, y, pw, st_h };
        gui_draw_card(ren, g, st_r, 6, (SDL_Color){ 27, 27, 31, 235 },
                      (tel->conn_state == CONN_ERROR) ? (SDL_Color){ 230, 74, 92, 165 }
                                                      : (SDL_Color){ 46, 46, 52, 220 });
        SDL_Color dot_c = (tel->conn_state == CONN_CONNECTED) ? (SDL_Color){ 46, 204, 113, 255 }
                        : (tel->conn_state == CONN_ERROR)     ? (SDL_Color){ 238, 82, 98, 255 }
                                                              : (SDL_Color){ 245, 166, 35, 255 };
        gui_draw_dot(ren, g, px + 14, y + 17, 4, dot_c);
        char st_line[128];
        snprintf(st_line, sizeof(st_line), "%s - %s",
                 active_usb_mode ? "USB-C" : "Wi-Fi / LAN",
                 (tel->conn_state == CONN_CONNECTED) ? "Connected"
                 : (tel->conn_state == CONN_ERROR)   ? "Error"
                                                     : "Connecting...");
        gui_draw_text_ex(ren, g, px + 26, y + 9, st_line, (SDL_Color){ 245, 245, 247, 255 }, 1.0f, pw - 34);
        if (st_lines > 0) {
            gui_draw_text_wrapped(ren, g, px + 10, y + 30, pw - 20, st_lines, tel->status_msg,
                                  (tel->conn_state == CONN_ERROR) ? (SDL_Color){ 252, 152, 162, 255 }
                                                                  : (SDL_Color){ 152, 152, 160, 255 },
                                  1.0f);
        }
        y += st_h + 10;

        /* Transport Switch */
        gui_draw_text_ex(ren, g, px, y, "TRANSPORT", (SDL_Color){ 152, 152, 160, 255 }, 1.0f, pw);
        y += 18;
        int hw = (pw - 8) / 2;
        SDL_Rect r_usb  = { px, y, hw, 30 };
        SDL_Rect r_wifi = { px + hw + 8, y, pw - hw - 8, 30 };
#ifdef HAVE_LIBUSB
        bool usb_ok = true;
#else
        bool usb_ok = false;
#endif
        if (gui_button(ren, g, r_usb, "USB-C", g->draft_usb_mode ? BTN_ACTIVE : BTN_DEFAULT, usb_ok, 1.0f)) {
            g->draft_usb_mode = true;
            textbox_focus(&g->ip_box, false, NULL);
            g->launcher_err[0] = '\0';
        }
        if (gui_button(ren, g, r_wifi, "Wi-Fi / LAN", !g->draft_usb_mode ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
            g->draft_usb_mode = false;
            g->launcher_err[0] = '\0';
        }
        y += 36;

        /* Switch IP Box */
        gui_draw_text_ex(ren, g, px, y, "SWITCH IP", (SDL_Color){ 152, 152, 160, 255 }, 1.0f, pw);
        y += 18;
        SDL_Rect r_ip = { px, y, pw, 30 };
        gui_draw_textbox(ren, g, r_ip, &g->ip_box, !g->draft_usb_mode, "e.g. 192.168.1.100");
        y += 38;

        /* Apply / Reconnect & Disconnect */
        int ap_w = (pw * 60) / 100;
        SDL_Rect r_apply = { px, y, ap_w, 30 };
        SDL_Rect r_disc  = { px + ap_w + 8, y, pw - ap_w - 8, 30 };
        if (gui_button(ren, g, r_apply, "Apply / Reconnect", BTN_PRIMARY, true, 1.0f)) {
            act->do_connect = true;
        }
        if (gui_button(ren, g, r_disc, "Disconnect", BTN_DANGER, true, 1.0f)) {
            act->do_disconnect = true;
        }
        if (g->launcher_err[0] != '\0') {
            int err_h = gui_draw_text_wrapped(ren, g, px, y + 34, pw, 2,
                                              g->launcher_err, (SDL_Color){ 248, 120, 134, 255 }, 1.0f);
            y += 36 + err_h + 4;
        } else {
            y += 40;
        }

        /* Live Bitrate */
        bool wifi_exp = (!active_usb_mode && br_show > 20);
        char br_lbl[64];
        snprintf(br_lbl, sizeof(br_lbl), "BITRATE (%d Mbps)%s",
                 br_show, wifi_exp ? " [LAN / 5GHz]" : "");
        gui_draw_text_ex(ren, g, px, y, br_lbl,
                         wifi_exp ? (SDL_Color){ 245, 182, 66, 255 } : (SDL_Color){ 152, 152, 160, 255 },
                         1.0f, pw);
        y += 18;
        int gap = 5;
        int bw1 = (pw - gap * 4) / 5;
        for (int i = 0; i < 5; i++) {
            char btxt[12];
            snprintf(btxt, sizeof(btxt), "%dM", kBitratePresets[i]);
            SDL_Rect br_r = { px + i * (bw1 + gap), y, (i == 4) ? (pw - 4 * (bw1 + gap)) : bw1, 26 };
            if (gui_button(ren, g, br_r, btxt, (br_show == kBitratePresets[i]) ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
                act->do_set_bitrate = true;
                act->new_br_idx     = i;
            }
        }
        y += 31;
        int bw2 = (pw - gap * 4) / 5;
        for (int i = 0; i < 5; i++) {
            int idx = 5 + i;
            char btxt[12];
            snprintf(btxt, sizeof(btxt), "%dM", kBitratePresets[idx]);
            SDL_Rect br_r = { px + i * (bw2 + gap), y, (i == 4) ? (pw - 4 * (bw2 + gap)) : bw2, 26 };
            if (gui_button(ren, g, br_r, btxt, (br_show == kBitratePresets[idx]) ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
                act->do_set_bitrate = true;
                act->new_br_idx     = idx;
            }
        }
        y += 35;

        /* Live Home Res */
        gui_draw_text_ex(ren, g, px, y, "HOME SCREEN TILES", (SDL_Color){ 152, 152, 160, 255 }, 1.0f, pw);
        y += 18;
        SDL_Rect r_1080 = { px, y, hw, 26 };
        SDL_Rect r_720  = { px + hw + 8, y, pw - hw - 8, 26 };
        if (gui_button(ren, g, r_1080, "1080p", !cfg->home_720p ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
            act->do_set_home_720p = true;
            act->new_home_720p    = false;
        }
        if (gui_button(ren, g, r_720, "720p", cfg->home_720p ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
            act->do_set_home_720p = true;
            act->new_home_720p    = true;
        }
        y += 35;

        /* Display & Audio toggles */
        gui_draw_text_ex(ren, g, px, y, "DISPLAY & AUDIO", (SDL_Color){ 152, 152, 160, 255 }, 1.0f, pw);
        y += 18;
        int tw = (pw - gap * 2) / 3;
        SDL_Rect r_vs = { px, y, tw, 26 };
        SDL_Rect r_mu = { px + tw + gap, y, tw, 26 };
        SDL_Rect r_fs = { px + 2 * (tw + gap), y, pw - 2 * (tw + gap), 26 };
#if SDL_VERSION_ATLEAST(2, 0, 18)
        bool vsync_ok = true;
#else
        bool vsync_ok = false;
#endif
        if (gui_button(ren, g, r_vs, "VSync", cfg->vsync ? BTN_ACTIVE : BTN_DEFAULT, vsync_ok, 1.0f)) {
            act->do_toggle_vsync = true;
        }
        if (gui_button(ren, g, r_mu, cfg->muted ? "Muted" : "Mute", cfg->muted ? BTN_DANGER : BTN_DEFAULT, true, 1.0f)) {
            act->do_toggle_mute = true;
        }
        if (gui_button(ren, g, r_fs, "Fullscreen", cfg->fullscreen ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
            act->do_toggle_fullscreen = true;
        }
        y += 35;

        /* Draggable Volume Slider (0%..100%) */
        int vol_show = act->do_set_volume ? act->new_volume_pct : cfg->volume_pct;
        char vol_lbl[64];
        snprintf(vol_lbl, sizeof(vol_lbl), "VOLUME (%d%%%s)", vol_show, cfg->muted ? " - Muted" : "");
        gui_draw_text_ex(ren, g, px, y, vol_lbl,
                         cfg->muted ? (SDL_Color){ 248, 120, 134, 255 } : (SDL_Color){ 152, 152, 160, 255 },
                         1.0f, pw);
        y += 18;
        SDL_Rect r_vol = { px, y, pw, 22 };
        gui_volume_slider(ren, g, r_vol, vol_show, cfg->muted, act);
        y += 30;

        /* HUD Mode */
        gui_draw_text_ex(ren, g, px, y, "TELEMETRY PILL (HUD)", (SDL_Color){ 152, 152, 160, 255 }, 1.0f, pw);
        y += 18;
        SDL_Rect r_ha = { px, y, tw, 26 };
        SDL_Rect r_ht = { px + tw + gap, y, tw, 26 };
        SDL_Rect r_ho = { px + 2 * (tw + gap), y, pw - 2 * (tw + gap), 26 };
        if (gui_button(ren, g, r_ha, "Always", (cfg->hud_mode == HUD_ALWAYS) ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
            act->do_set_hud_mode = true;
            act->new_hud_mode    = HUD_ALWAYS;
        }
        if (gui_button(ren, g, r_ht, "Auto", (cfg->hud_mode == HUD_AUTO) ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
            act->do_set_hud_mode = true;
            act->new_hud_mode    = HUD_AUTO;
        }
        if (gui_button(ren, g, r_ho, "Off", (cfg->hud_mode == HUD_OFF) ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
            act->do_set_hud_mode = true;
            act->new_hud_mode    = HUD_OFF;
        }
        y += 35;

        /* Switch USB-C toggle (Wi-Fi / LAN only: auto-released while Wi-Fi streams; OFF keeps USB free when idle) */
        if (!active_usb_mode) {
            bool usb_known = (g->switch_usb_enabled >= 0);
            bool usb_on    = (g->switch_usb_enabled != 0);
            gui_draw_text_ex(ren, g, px, y, "SWITCH USB-C (WHEN IDLE)", (SDL_Color){ 152, 152, 160, 255 }, 1.0f, pw);
            y += 18;
            SDL_Rect r_uon  = { px, y, hw, 26 };
            SDL_Rect r_uoff = { px + hw + 8, y, pw - hw - 8, 26 };
            if (gui_button(ren, g, r_uon, "USB-C ON", (usb_known && usb_on) ? BTN_ACTIVE : BTN_DEFAULT, true, 1.0f)) {
                act->do_set_switch_usb = true;
                act->new_switch_usb    = true;
            }
            if (gui_button(ren, g, r_uoff, "USB-C OFF", (usb_known && !usb_on) ? BTN_DANGER : BTN_DEFAULT, true, 1.0f)) {
                act->do_set_switch_usb = true;
                act->new_switch_usb    = false;
            }
            y += 34;
        }

        int content_h = (y + g->drawer_scroll) - y_start + 12;
        int view_h    = (g->win_h > y_start) ? (g->win_h - y_start) : 1;
        g->drawer_max_scroll = (content_h > view_h) ? (content_h - view_h) : 0;
        if (g->drawer_scroll > g->drawer_max_scroll) {
            g->drawer_scroll = g->drawer_max_scroll;
            act->do_redraw   = true;
        }

        /* Subtle vertical scrollbar thumb when drawer overflows window height */
        if (g->drawer_max_scroll > 0 && view_h > 24) {
            int track_h = view_h - 12;
            int thumb_h = (track_h * view_h) / content_h;
            if (thumb_h < 24) thumb_h = 24;
            if (thumb_h > track_h) thumb_h = track_h;
            int thumb_y = y_start + 4 + ((track_h - thumb_h) * g->drawer_scroll) / g->drawer_max_scroll;
            SDL_Rect sb = { dr.x + dw - 6, thumb_y, 4, thumb_h };
            gui_draw_rounded_rect(ren, g, sb, 2, (SDL_Color){ 120, 120, 132, 160 });
        }

        g->input_clip_min_y = 0;
        SDL_RenderSetClipRect(ren, NULL);
    }
}

/* --- Entry Point --- */

int main(int argc, char** argv) {
    /* Load persisted user configuration first; CLI arguments override for this session */
    AppConfig cfg;
    config_load(&cfg);

    bool cli_usb        = false;
    bool cli_host       = false;
    bool cli_set_vsync  = false;
    bool cli_vsync_val  = false;
    char cli_host_str[128] = "";
    uint16_t cli_port   = cfg.port;
    int pos_arg         = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--usb") == 0 || strcmp(argv[i], "usb") == 0) {
            cli_usb = true;
        } else if (strcmp(argv[i], "--vsync") == 0) {
            cli_set_vsync = true;
            cli_vsync_val = true;
        } else if (strcmp(argv[i], "--no-vsync") == 0) {
            cli_set_vsync = true;
            cli_vsync_val = false;
        } else if (pos_arg == 0) {
            snprintf(cli_host_str, sizeof(cli_host_str), "%.127s", argv[i]);
            cli_host = true;
            pos_arg  = 1;
        } else if (pos_arg == 1) {
            char* endp = NULL;
            long pval = strtol(argv[i], &endp, 10);
            if (!endp || *endp != '\0' || pval < 1 || pval > 65534) {
                char msg[160];
                snprintf(msg, sizeof(msg), "Invalid port '%.64s' (must be 1..65534).", argv[i]);
                show_fatal_error(NULL, msg);
                return 1;
            }
            cli_port = (uint16_t)pval;
            pos_arg  = 2;
        }
    }

#ifndef HAVE_LIBUSB
    if (cli_usb) {
        show_fatal_error(NULL, "This build was compiled without libusb-1.0 support.");
        return 1;
    }
#endif

    bool auto_connect = (cli_usb || cli_host);
    if (cli_usb) {
        cfg.usb_mode = true;
    } else if (cli_host) {
        cfg.usb_mode = false;
        snprintf(cfg.host, sizeof(cfg.host), "%.127s", cli_host_str);
        cfg.port = cli_port;
    }
    if (cli_set_vsync) {
        cfg.vsync = cli_vsync_val;
    }

#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        show_fatal_error(NULL, "WSAStartup failed.");
        return 1;
    }
#else
    signal(SIGPIPE, SIG_IGN);
#endif

    av_log_set_level(AV_LOG_ERROR);

    SDL_SetMainReady();

    /* OS-specific hints BEFORE SDL_Init() */
#ifdef _WIN32
#ifdef SDL_HINT_WINDOWS_DPI_AWARENESS
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
#endif
#ifdef SDL_HINT_WINDOWS_DPI_SCALING
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_SCALING, "1");
#endif
#endif

#ifdef __APPLE__
#ifdef SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
#endif
#endif

#if !defined(_WIN32) && !defined(__APPLE__)
#ifdef SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
#endif
#endif

#ifdef SDL_HINT_APP_NAME
    SDL_SetHint(SDL_HINT_APP_NAME, "OunceDVR");
#endif
#ifdef SDL_HINT_AUDIO_DEVICE_APP_NAME
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_APP_NAME, "OunceDVR");
#endif

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0) {
        char msg[256];
        snprintf(msg, sizeof(msg), "SDL_Init failed: %.192s", SDL_GetError());
        show_fatal_error(NULL, msg);
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_Window* win = SDL_CreateWindow(
        "OunceDVR",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        1280, 720,
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    SDL_Renderer* ren = NULL;
    if (win) {
        Uint32 ren_flags = SDL_RENDERER_ACCELERATED | (cfg.vsync ? SDL_RENDERER_PRESENTVSYNC : 0u);
#ifdef _WIN32
        SDL_SetHint(SDL_HINT_RENDER_DRIVER, "direct3d11");
        ren = SDL_CreateRenderer(win, -1, ren_flags);
        if (!ren) {
            SDL_SetHint(SDL_HINT_RENDER_DRIVER, "");
            ren = SDL_CreateRenderer(win, -1, ren_flags);
        }
#else
        ren = SDL_CreateRenderer(win, -1, ren_flags);
#endif
        if (!ren) {
            cfg.vsync = false;
            ren = SDL_CreateRenderer(win, -1, 0);
        }
    }
    if (!win || !ren) {
        char msg[256];
        snprintf(msg, sizeof(msg), "SDL window/renderer creation failed: %.180s", SDL_GetError());
        show_fatal_error(win, msg);
        if (ren) SDL_DestroyRenderer(ren);
        if (win) SDL_DestroyWindow(win);
        SDL_Quit();
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    SDL_SetWindowMinimumSize(win, 640, 540);
    if (cfg.fullscreen) {
        SDL_SetWindowFullscreen(win, SDL_WINDOW_FULLSCREEN_DESKTOP);
    }
#if SDL_VERSION_ATLEAST(2, 0, 8)
    SDL_SetYUVConversionMode(SDL_YUV_CONVERSION_BT709);
#endif

    FrameStore store;
    memset(&store, 0, sizeof(store));
    store.mtx = SDL_CreateMutex();
    store.switch_home_720p   = -1;
    store.switch_usb_enabled = -1;
    snprintf(store.title, sizeof(store.title), "OunceDVR");

    AudioState audio;
    memset(&audio, 0, sizeof(audio));
    audio.mtx      = SDL_CreateMutex();
    audio.usb_mode = cfg.usb_mode;
    SDL_AtomicSet(&audio.muted, cfg.muted ? 1 : 0);
    SDL_AtomicSet(&audio.volume_pct, cfg.volume_pct);
    SDL_AtomicSet(&audio.dev_open, 0);

    if (!store.mtx || !audio.mtx) {
        show_fatal_error(win, "Failed to create SDL synchronization mutexes.");
        if (audio.mtx) SDL_DestroyMutex(audio.mtx);
        if (store.mtx) SDL_DestroyMutex(store.mtx);
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_Quit();
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    /* Open default playback device at startup (512 samples ~10.67ms); hot-swapped via SDL_AUDIODEVICE* events */
    (void)audio_reopen_default(&audio, cfg.muted, cfg.volume_pct);

    StreamSession sess;
    memset(&sess, 0, sizeof(sess));

    int br_idx = bitrate_nearest_idx(cfg.bitrate_mbps);
    cfg.bitrate_mbps = kBitratePresets[br_idx];

    GuiState gui;
    memset(&gui, 0, sizeof(gui));
    gui.mode               = auto_connect ? UI_MODE_STREAMING : UI_MODE_LAUNCHER;
    gui.draft_usb_mode     = cfg.usb_mode;
    gui.bitrate_mbps       = cfg.bitrate_mbps;
    gui.pending_home_720p  = -1;
    gui.pending_usb_enabled = -1;
    gui.last_synced_sw_mbps = 0;
    gui.last_synced_home_720p = -1;
    gui.last_synced_usb       = -1;
    gui.switch_usb_enabled    = -1;
    gui.last_mouse_move    = SDL_GetPerformanceCounter();
    gui.hover_alpha        = 1.0f;
    textbox_set(&gui.ip_box, cfg.host);
    gui_ensure_textures(&gui, ren);

    bool launcher_edited_br  = false;
    bool launcher_edited_res = false;

    if (auto_connect) {
        (void)session_start(&sess, &audio, &store, cfg.usb_mode, cfg.host, cfg.port,
                            cfg.bitrate_mbps, cfg.home_720p, false, false);
    }

    SDL_atomic_t app_running;
    SDL_AtomicSet(&app_running, 1);

    SDL_Texture* tex = NULL;
    int tex_w = 0, tex_h = 0;
    FramePixFmt tex_fmt = FRAME_FMT_NONE;
    uint8_t* stage_bgra = NULL;
    int stage_bgra_w = 0, stage_bgra_h = 0;
    uint8_t* stage_yuv = NULL;
    size_t stage_yuv_cap = 0u;
    FramePixFmt stage_fmt = FRAME_FMT_NONE;
    int stage_w = 0, stage_h = 0;
    uint64_t shown_seq = 0;
    char shown_title[256] = "";
    bool need_redraw = true;
    const double perf_freq = (double)SDL_GetPerformanceFrequency();

    while (SDL_AtomicGet(&app_running) != 0) {
        /* Compute hover fade and caret blink without busy-spinning */
        uint64_t now_t = SDL_GetPerformanceCounter();
        bool ui_animating = false;
        if (gui.mode == UI_MODE_STREAMING && !gui.drawer_open) {
            bool over_hover_bar = (gui.win_w > 0 && gui.mouse_x >= gui.win_w - 340 && gui.mouse_y <= 56);
            if (over_hover_bar) {
                gui.last_mouse_move = now_t;
            }
            double idle_s = (double)(now_t - gui.last_mouse_move) / perf_freq;
            float target_a = 1.0f;
            if (idle_s >= 2.5) {
                target_a = 0.0f;
            } else if (idle_s > 2.2) {
                target_a = (float)((2.5 - idle_s) / 0.3);
                ui_animating = true;
            }
            if (fabsf(target_a - gui.hover_alpha) > 0.01f) {
                gui.hover_alpha = target_a;
                need_redraw = true;
            }
        } else {
            if (gui.hover_alpha < 0.99f) {
                gui.hover_alpha = 1.0f;
                need_redraw = true;
            }
        }

        if (gui.ip_box.focused) {
            double bt = (double)(now_t - gui.ip_box.blink_t0) / perf_freq;
            bool vis = (((int)(bt * 2.0)) % 2) == 0;
            if (vis != gui.ip_box.caret_vis) {
                gui.ip_box.caret_vis = vis;
                need_redraw = true;
            }
        }

        int wait_ms = ui_animating ? 16
                    : gui.ip_box.focused ? 100
                    : (gui.mode == UI_MODE_LAUNCHER) ? 200
                    : (gui.hover_alpha > 0.01f && !gui.drawer_open) ? 50
                    : 250;
        SDL_Event ev;
        bool has_ev = need_redraw
            ? (SDL_PollEvent(&ev) != 0)
            : (SDL_WaitEventTimeout(&ev, wait_ms) != 0);

        gui.mouse_clicked = false;
        UiActions act;
        memset(&act, 0, sizeof(act));

        while (has_ev) {
            if (ev.type == SDL_USEREVENT) {
                /* coalesced wakeup from framestore_publish / framestore_set_status */
                need_redraw = true;
            } else if (ev.type == SDL_QUIT) {
                SDL_AtomicSet(&app_running, 0);
            } else if (ev.type == SDL_RENDER_DEVICE_RESET || ev.type == SDL_RENDER_TARGETS_RESET) {
                /* Windows D3D / GPU device loss: destroy and recreate video + GUI atlas textures */
                if (tex) { SDL_DestroyTexture(tex); tex = NULL; tex_w = 0; tex_h = 0; tex_fmt = FRAME_FMT_NONE; }
                gui_destroy_textures(&gui);
                gui_ensure_textures(&gui, ren);
                need_redraw = true;
            } else if (ev.type == SDL_AUDIODEVICEREMOVED) {
                if (!ev.adevice.iscapture && audio.dev != 0 && ev.adevice.which == audio.dev) {
                    fprintf(stderr, "[AUD] Output device %u removed; reopening default device...\n",
                            (unsigned)audio.dev);
                    (void)audio_reopen_default(&audio, cfg.muted, cfg.volume_pct);
                }
            } else if (ev.type == SDL_AUDIODEVICEADDED) {
                if (!ev.adevice.iscapture && audio.dev == 0) {
                    if (audio_reopen_default(&audio, cfg.muted, cfg.volume_pct)) {
                        fprintf(stderr, "[AUD] Playback device %u opened.\n", (unsigned)audio.dev);
                        if (sess.active && !sess.usb_mode && !sess.athr) {
                            sess.athr = SDL_CreateThread(audio_thread_fn, "s2_audio", &sess.aargs);
                        }
                    }
                }
            } else if (ev.type == SDL_WINDOWEVENT) {
                if (ev.window.event == SDL_WINDOWEVENT_EXPOSED ||
                    ev.window.event == SDL_WINDOWEVENT_RESIZED ||
                    ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
                    ev.window.event == SDL_WINDOWEVENT_RESTORED ||
                    ev.window.event == SDL_WINDOWEVENT_SHOWN
#if SDL_VERSION_ATLEAST(2, 0, 18)
                    || ev.window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED
#endif
                    ) {
                    if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                        bool win_fs = (SDL_GetWindowFlags(win) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) != 0u;
                        cfg.fullscreen = win_fs;
                    }
                    need_redraw = true;
                } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                    gui.mouse_down = false;
                    if (gui.vol_dragging) {
                        gui.vol_dragging = false;
                        if (gui.vol_drag_dirty) {
                            act.save_volume = true;
                            gui.vol_drag_dirty = false;
                        }
                        need_redraw = true;
                    }
                }
            } else if (ev.type == SDL_MOUSEMOTION) {
                gui.mouse_x = ev.motion.x;
                gui.mouse_y = ev.motion.y;
                gui.last_mouse_move = SDL_GetPerformanceCounter();
                gui.hover_alpha = 1.0f;
                need_redraw = true;
            } else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT) {
                gui.mouse_x = ev.button.x;
                gui.mouse_y = ev.button.y;
                gui.mouse_down = true;
                gui.mouse_clicked = true;
                gui.last_mouse_move = SDL_GetPerformanceCounter();
                gui.hover_alpha = 1.0f;
                need_redraw = true;
            } else if (ev.type == SDL_MOUSEBUTTONUP && ev.button.button == SDL_BUTTON_LEFT) {
                gui.mouse_x = ev.button.x;
                gui.mouse_y = ev.button.y;
                gui.mouse_down = false;
                if (gui.vol_dragging) {
                    gui.vol_dragging = false;
                    if (gui.vol_drag_dirty) {
                        act.save_volume = true;
                        gui.vol_drag_dirty = false;
                    }
                }
                need_redraw = true;
            } else if (ev.type == SDL_MOUSEWHEEL) {
                if (gui.mode == UI_MODE_STREAMING && gui.drawer_open && gui.drawer_max_scroll > 0) {
                    int dw = (gui.win_w - 16 < 344) ? (gui.win_w - 16) : 344;
                    if (gui.mouse_x >= gui.win_w - dw) {
                        int dy = ev.wheel.y;
#if SDL_VERSION_ATLEAST(2, 0, 4)
                        if (ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) dy = -dy;
#endif
                        gui.drawer_scroll -= dy * 28;
                        if (gui.drawer_scroll < 0) gui.drawer_scroll = 0;
                        if (gui.drawer_scroll > gui.drawer_max_scroll) gui.drawer_scroll = gui.drawer_max_scroll;
                        need_redraw = true;
                    }
                }
            } else if (ev.type == SDL_TEXTINPUT) {
                if (gui.ip_box.focused) {
                    textbox_insert_str(&gui.ip_box, ev.text.text);
                    gui.launcher_err[0] = '\0';
                    need_redraw = true;
                }
            } else if (ev.type == SDL_KEYDOWN) {
                SDL_Keycode k = ev.key.keysym.sym;
                Uint16 mod    = ev.key.keysym.mod;
                bool no_mod   = ((mod & (KMOD_CTRL | KMOD_GUI | KMOD_ALT)) == 0);

                if (gui.ip_box.focused) {
                    /* Hotkey Conflict Guard: suppress all single-letter hotkeys while IP box is focused */
                    if (k == SDLK_ESCAPE) {
                        textbox_focus(&gui.ip_box, false, NULL);
                    } else if (k == SDLK_RETURN || k == SDLK_KP_ENTER) {
                        textbox_focus(&gui.ip_box, false, NULL);
                        act.do_connect = true;
                    } else if (k == SDLK_TAB) {
                        textbox_focus(&gui.ip_box, false, NULL);
                    } else {
                        textbox_handle_keydown(&gui.ip_box, k, mod);
                        gui.launcher_err[0] = '\0';
                    }
                    need_redraw = true;
                } else if (no_mod && (k == SDLK_UP || k == SDLK_DOWN)) {
                    int cur = act.do_set_volume ? act.new_volume_pct : cfg.volume_pct;
                    int nv  = cur + ((k == SDLK_UP) ? 5 : -5);
                    if (nv < 0) nv = 0;
                    if (nv > 100) nv = 100;
                    if (nv != cfg.volume_pct || act.do_set_volume) {
                        act.do_set_volume  = true;
                        act.new_volume_pct = nv;
                        act.save_volume    = true;
                    }
                    need_redraw = true;
                } else if (ev.key.repeat == 0) {
                    if (k == SDLK_q && (no_mod || ((mod & KMOD_GUI) != 0 && (mod & (KMOD_CTRL | KMOD_ALT)) == 0))) {
                        SDL_AtomicSet(&app_running, 0);
                    } else if ((k == SDLK_RETURN || k == SDLK_KP_ENTER) && (mod & KMOD_ALT)) {
                        act.do_toggle_fullscreen = true;
                    } else if (no_mod && k == SDLK_ESCAPE) {
                        bool win_fs = (SDL_GetWindowFlags(win) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) != 0u;
                        if (win_fs != cfg.fullscreen) {
                            cfg.fullscreen = win_fs;
                        }
                        if (gui.drawer_open) {
                            act.do_toggle_drawer = true;
                            need_redraw = true;
                        } else if (cfg.fullscreen) {
                            act.do_toggle_fullscreen = true;
                            need_redraw = true;
                        } else {
                            SDL_AtomicSet(&app_running, 0);
                        }
                    } else if (no_mod && k == SDLK_TAB && gui.mode == UI_MODE_STREAMING) {
                        act.do_toggle_drawer = true;
                        need_redraw = true;
                    } else if (no_mod && (k == SDLK_RETURN || k == SDLK_KP_ENTER) && gui.mode == UI_MODE_LAUNCHER) {
                        act.do_connect = true;
                    } else if (no_mod && k == SDLK_f) {
                        act.do_toggle_fullscreen = true;
                    } else if (no_mod && k == SDLK_m) {
                        act.do_toggle_mute = true;
                    } else if (no_mod && (k == SDLK_r || k == SDLK_7)) {
                        act.do_set_home_720p = true;
                        act.new_home_720p    = !cfg.home_720p;
                    } else if (no_mod && (k == SDLK_LEFTBRACKET || k == SDLK_MINUS)) {
                        if (br_idx > 0) {
                            act.do_set_bitrate = true;
                            act.new_br_idx     = br_idx - 1;
                        }
                    } else if (no_mod && (k == SDLK_RIGHTBRACKET || k == SDLK_EQUALS)) {
                        if (br_idx + 1 < NUM_BITRATE_PRESETS) {
                            act.do_set_bitrate = true;
                            act.new_br_idx     = br_idx + 1;
                        }
                    } else if (no_mod && k == SDLK_v) {
                        act.do_toggle_vsync = true;
                    }
                }
            }
            has_ev = (SDL_PollEvent(&ev) != 0);
        }

        if (SDL_AtomicGet(&app_running) == 0) break;

        SDL_AtomicSet(&store.wakeup_pending, 0);

        /* macOS / Cross-Platform: avoid Metal/VSync stall and 60 Hz spin when minimized OR hidden */
        if (SDL_GetWindowFlags(win) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) {
            if (act.save_volume) {
                config_save(&cfg);
            }
            need_redraw = false;
            SDL_Delay(50);
            continue;
        }

        /* Snapshot FrameStore telemetry + swap new IYUV/BGRA frame zero-copy */
        TelemetrySnap tel;
        memset(&tel, 0, sizeof(tel));
        bool has_new_frame = false;

        SDL_LockMutex(store.mtx);
        tel.conn_state          = store.conn_state;
        tel.is_usb              = store.is_usb;
        tel.active_codec        = store.active_codec;
        tel.active_bitrate_mbps = store.active_bitrate_mbps;
        tel.switch_home_720p    = store.switch_home_720p;
        tel.switch_usb_enabled  = store.switch_usb_enabled;
        tel.stream_w            = store.stream_w;
        tel.stream_h            = store.stream_h;
        tel.fps                 = store.fps;
        tel.mbps                = store.mbps;
        snprintf(tel.status_msg, sizeof(tel.status_msg), "%.255s", store.status_msg);
        snprintf(tel.title, sizeof(tel.title), "%.159s", store.title);

        if (gui.mode == UI_MODE_STREAMING && store.seq != shown_seq &&
            store.width > 0 && store.height > 0) {
            if (store.fmt == FRAME_FMT_IYUV && store.yuv) {
                uint8_t* old_yuv = stage_yuv;
                size_t   old_cap = stage_yuv_cap;
                stage_yuv        = store.yuv;
                stage_yuv_cap    = store.yuv_cap;
                store.yuv        = old_yuv;
                store.yuv_cap    = old_cap;
                stage_fmt        = FRAME_FMT_IYUV;
                stage_w          = store.width;
                stage_h          = store.height;
                shown_seq        = store.seq;
                has_new_frame    = true;
            } else if (store.fmt == FRAME_FMT_BGRA && store.bgra &&
                       store.bgra_w == store.width && store.bgra_h == store.height) {
                uint8_t* old_stage = stage_bgra;
                int      old_w     = stage_bgra_w;
                int      old_h     = stage_bgra_h;
                stage_bgra         = store.bgra;
                stage_bgra_w       = store.bgra_w;
                stage_bgra_h       = store.bgra_h;
                store.bgra         = old_stage;
                store.bgra_w       = old_w;
                store.bgra_h       = old_h;
                stage_fmt          = FRAME_FMT_BGRA;
                stage_w            = store.width;
                stage_h            = store.height;
                shown_seq          = store.seq;
                has_new_frame      = true;
            }
        }
        SDL_UnlockMutex(store.mtx);

        bool sync_config_dirty = false;
        /* Keep pending ACK timers anchored until actually connected (never expire during USB replug / Wi-Fi handshake) */
        if (gui.mode == UI_MODE_STREAMING && tel.conn_state != CONN_CONNECTED) {
            uint64_t hold_tick = SDL_GetPerformanceCounter();
            if (gui.pending_br_mbps > 0)      gui.pending_br_set_tick   = hold_tick;
            if (gui.pending_home_720p >= 0)   gui.pending_home_set_tick = hold_tick;
            if (gui.pending_usb_enabled >= 0) gui.pending_usb_set_tick  = hold_tick;
        }
        /* Sync live Switch-reported bitrate into UI with 2.5 s pending-change grace window */
        if (gui.mode == UI_MODE_STREAMING &&
            tel.active_bitrate_mbps >= 2 && tel.active_bitrate_mbps <= 100) {
            bool accept_sw_br = true;
            if (gui.pending_br_mbps > 0) {
                double pending_age = (double)(SDL_GetPerformanceCounter() - gui.pending_br_set_tick) / perf_freq;
                if (tel.active_bitrate_mbps == gui.pending_br_mbps) {
                    gui.pending_br_mbps     = 0;
                    gui.pending_br_set_tick = 0;
                    gui.last_synced_sw_mbps = tel.active_bitrate_mbps;
                } else if (pending_age < 2.5) {
                    accept_sw_br = false;
                } else {
                    gui.pending_br_mbps     = 0;
                    gui.pending_br_set_tick = 0;
                    gui.last_synced_sw_mbps = 0;
                }
            }
            if (accept_sw_br && tel.active_bitrate_mbps != gui.last_synced_sw_mbps) {
                gui.last_synced_sw_mbps = tel.active_bitrate_mbps;
                gui.bitrate_mbps        = tel.active_bitrate_mbps;
                cfg.bitrate_mbps        = tel.active_bitrate_mbps;
                br_idx                  = bitrate_nearest_idx(tel.active_bitrate_mbps);
                shown_title[0]          = '\0';
                sync_config_dirty       = true;
                need_redraw             = true;
            }
        }
        /* Sync live Switch Home Screen resolution (bit 6 of flags, works in both H.264 & Home Tiles) */
        if (gui.mode == UI_MODE_STREAMING) {
            int sw_home_720p = tel.switch_home_720p;
            if (sw_home_720p < 0 && tel.active_codec != 0u && tel.active_codec != CODEC_H264 && tel.stream_h > 0) {
                sw_home_720p = (tel.stream_h <= 720) ? 1 : 0;
            }
            if (sw_home_720p >= 0) {
                bool accept_sw_home = true;
                if (gui.pending_home_720p >= 0) {
                    double pending_age = (double)(SDL_GetPerformanceCounter() - gui.pending_home_set_tick) / perf_freq;
                    if (sw_home_720p == gui.pending_home_720p) {
                        gui.pending_home_720p     = -1;
                        gui.pending_home_set_tick = 0;
                        gui.last_synced_home_720p = sw_home_720p;
                    } else if (pending_age < 2.5) {
                        accept_sw_home = false;
                    } else {
                        gui.pending_home_720p     = -1;
                        gui.pending_home_set_tick = 0;
                        gui.last_synced_home_720p = -1;
                    }
                }
                if (accept_sw_home && sw_home_720p != gui.last_synced_home_720p) {
                    gui.last_synced_home_720p = sw_home_720p;
                    cfg.home_720p             = (sw_home_720p != 0);
                    shown_title[0]            = '\0';
                    sync_config_dirty         = true;
                    need_redraw               = true;
                }
            }
        }
        /* Sync live Switch USB-C enabled setting (bit 7 of flags) with 2.5 s pending-change grace window */
        if (gui.mode == UI_MODE_STREAMING && tel.switch_usb_enabled >= 0) {
            bool accept_sw_usb = true;
            if (gui.pending_usb_enabled >= 0) {
                double pending_age = (double)(SDL_GetPerformanceCounter() - gui.pending_usb_set_tick) / perf_freq;
                if (tel.switch_usb_enabled == gui.pending_usb_enabled) {
                    gui.pending_usb_enabled  = -1;
                    gui.pending_usb_set_tick = 0;
                    gui.last_synced_usb      = tel.switch_usb_enabled;
                } else if (pending_age < 2.5) {
                    accept_sw_usb = false;
                } else {
                    gui.pending_usb_enabled  = -1;
                    gui.pending_usb_set_tick = 0;
                    gui.last_synced_usb      = -1;
                }
            }
            if (accept_sw_usb && tel.switch_usb_enabled != gui.last_synced_usb) {
                gui.last_synced_usb    = tel.switch_usb_enabled;
                gui.switch_usb_enabled = tel.switch_usb_enabled;
                need_redraw            = true;
            }
        }

        /* Update window title */
        char want_title[256];
        if (gui.mode == UI_MODE_LAUNCHER) {
            snprintf(want_title, sizeof(want_title), "OunceDVR");
        } else {
            int br_disp = (gui.bitrate_mbps >= 2) ? gui.bitrate_mbps : kBitratePresets[br_idx];
            bool exp_wifi = (!sess.usb_mode && br_disp > 20);
            snprintf(want_title, sizeof(want_title), "%.150s%s [BR:%dM%s]%s%s",
                     tel.title,
                     cfg.home_720p ? " [Home:720p]" : "",
                     br_disp,
                     exp_wifi ? " Exp" : "",
                     cfg.vsync ? " [VSync]" : "",
                     cfg.muted ? " [MUTED]" : "");
        }
        if (strcmp(want_title, shown_title) != 0) {
            snprintf(shown_title, sizeof(shown_title), "%.255s", want_title);
            SDL_SetWindowTitle(win, shown_title);
        }

        /* Upload decoded video frame (or re-upload after D3D device reset) */
        if (gui.mode == UI_MODE_STREAMING &&
            (has_new_frame || (!tex && stage_fmt != FRAME_FMT_NONE && stage_w > 0 && stage_h > 0))) {
            Uint32 want_sdl_fmt = (stage_fmt == FRAME_FMT_IYUV) ? SDL_PIXELFORMAT_IYUV : SDL_PIXELFORMAT_BGRA32;
            if (!tex || tex_w != stage_w || tex_h != stage_h || tex_fmt != stage_fmt) {
                if (tex) SDL_DestroyTexture(tex);
                tex = SDL_CreateTexture(ren, want_sdl_fmt,
                                        SDL_TEXTUREACCESS_STREAMING, stage_w, stage_h);
                tex_w   = stage_w;
                tex_h   = stage_h;
                tex_fmt = stage_fmt;
            }
            if (tex) {
                if (stage_fmt == FRAME_FMT_IYUV && stage_yuv) {
                    int uv_w = stage_w / 2;
                    int uv_h = stage_h / 2;
                    const Uint8* yp = stage_yuv;
                    const Uint8* up = yp + (size_t)stage_w * (size_t)stage_h;
                    const Uint8* vp = up + (size_t)uv_w * (size_t)uv_h;
                    SDL_UpdateYUVTexture(tex, NULL, yp, stage_w, up, uv_w, vp, uv_w);
                } else if (stage_fmt == FRAME_FMT_BGRA && stage_bgra) {
                    SDL_UpdateTexture(tex, NULL, stage_bgra, stage_w * 4);
                }
            }
            need_redraw = true;
        }

        /* Render frame + immediate-mode GUI */
        if (need_redraw) {
            int ww = 0, wh = 0, rw = 0, rh = 0;
            SDL_GetWindowSize(win, &ww, &wh);
            SDL_GetRendererOutputSize(ren, &rw, &rh);
            if (ww > 0 && wh > 0 && rw > 0 && rh > 0) {
                gui.win_w  = ww;
                gui.win_h  = wh;
                gui.ren_w  = rw;
                gui.ren_h  = rh;
                gui.dpi_sx = (float)rw / (float)ww;
                gui.dpi_sy = (float)rh / (float)wh;
                gui_ensure_textures(&gui, ren);
                gui.clicked_textbox = false;

                if (gui.mode == UI_MODE_LAUNCHER) {
                    gui_render_launcher(ren, &gui, &cfg, br_idx, &act);
                } else {
                    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
                    SDL_RenderClear(ren);
                    if (tex && tex_w > 0 && tex_h > 0) {
                        double sx = (double)rw / (double)tex_w;
                        double sy = (double)rh / (double)tex_h;
                        double sc = (sx < sy) ? sx : sy;
                        int dw = (int)((double)tex_w * sc);
                        int dh = (int)((double)tex_h * sc);
                        SDL_Rect dst = { (rw - dw) / 2, (rh - dh) / 2, dw, dh };
                        SDL_RenderCopy(ren, tex, NULL, &dst);
                    }
                    gui_render_streaming_overlay(ren, &gui, &cfg, &tel, (tex != NULL),
                                                 sess.usb_mode, sess.host, sess.port, br_idx, &act);
                }

                bool post_render_redraw = false;
                if (gui.mouse_clicked && !gui.clicked_textbox && gui.ip_box.focused) {
                    textbox_focus(&gui.ip_box, false, NULL);
                    post_render_redraw = true;
                }

                SDL_RenderPresent(ren);
                need_redraw = post_render_redraw || act.do_redraw;
            } else {
                need_redraw = false;
            }
        }

        /* Apply UI / Hotkey Actions cleanly */
        bool config_dirty = sync_config_dirty;

        if (act.do_toggle_drawer && gui.mode == UI_MODE_STREAMING) {
            gui.drawer_open       = !gui.drawer_open;
            gui.drawer_scroll     = 0;
            gui.drawer_max_scroll = 0;
            gui.launcher_err[0]   = '\0';
            if (!gui.drawer_open) {
                if (gui.ip_box.focused) {
                    textbox_focus(&gui.ip_box, false, NULL);
                }
                if (gui.vol_dragging) {
                    gui.vol_dragging = false;
                    if (gui.vol_drag_dirty) {
                        config_dirty = true;
                        gui.vol_drag_dirty = false;
                    }
                }
            } else {
                gui.draft_usb_mode = sess.usb_mode;
                textbox_set(&gui.ip_box, cfg.host);
            }
            need_redraw = true;
        }
        if (act.do_toggle_mute) {
            cfg.muted = !cfg.muted;
            SDL_AtomicSet(&audio.muted, cfg.muted ? 1 : 0);
            shown_title[0] = '\0';
            config_dirty   = true;
            need_redraw    = true;
        }
        if (act.do_set_volume) {
            int nv = act.new_volume_pct;
            if (nv < 0) nv = 0;
            if (nv > 100) nv = 100;
            if (nv != cfg.volume_pct) {
                cfg.volume_pct = nv;
                SDL_AtomicSet(&audio.volume_pct, cfg.volume_pct);
                need_redraw = true;
            }
        }
        if (act.save_volume) {
            config_dirty = true;
        }
        if (act.do_toggle_fullscreen) {
            bool win_fs = (SDL_GetWindowFlags(win) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) != 0u;
            cfg.fullscreen = !win_fs;
            SDL_SetWindowFullscreen(win, cfg.fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
            config_dirty = true;
            need_redraw  = true;
        }
        if (act.do_toggle_vsync) {
#if SDL_VERSION_ATLEAST(2, 0, 18)
            bool next_vs = !cfg.vsync;
            if (SDL_RenderSetVSync(ren, next_vs ? 1 : 0) == 0) {
                cfg.vsync      = next_vs;
                shown_title[0] = '\0';
                config_dirty   = true;
                need_redraw    = true;
            }
#endif
        }
        if (act.do_set_home_720p && act.new_home_720p != cfg.home_720p) {
            cfg.home_720p = act.new_home_720p;
            if (sess.active) {
                gui.pending_home_720p     = cfg.home_720p ? 1 : 0;
                gui.pending_home_set_tick = SDL_GetPerformanceCounter();
                ctrl_queue_res(&sess.ctrl, cfg.home_720p);
            } else if (gui.mode == UI_MODE_LAUNCHER) {
                launcher_edited_res = true;
            }
            shown_title[0] = '\0';
            config_dirty   = true;
            need_redraw    = true;
        }
        if (act.do_set_auto_br && act.new_br_idx >= 0 && act.new_br_idx < NUM_BITRATE_PRESETS) {
            br_idx           = act.new_br_idx;
            cfg.bitrate_mbps = kBitratePresets[br_idx];
            gui.bitrate_mbps = cfg.bitrate_mbps;
            need_redraw      = true;
        }
        if (act.do_set_bitrate && act.new_br_idx >= 0 && act.new_br_idx < NUM_BITRATE_PRESETS) {
            br_idx           = act.new_br_idx;
            cfg.bitrate_mbps = kBitratePresets[br_idx];
            gui.bitrate_mbps = cfg.bitrate_mbps;
            if (sess.active) {
                gui.pending_br_mbps     = cfg.bitrate_mbps;
                gui.pending_br_set_tick = SDL_GetPerformanceCounter();
                ctrl_queue_bitrate(&sess.ctrl, cfg.bitrate_mbps);
            } else if (gui.mode == UI_MODE_LAUNCHER) {
                launcher_edited_br = true;
            }
            shown_title[0] = '\0';
            config_dirty   = true;
            need_redraw    = true;
        }
        if (act.do_set_hud_mode) {
            cfg.hud_mode = act.new_hud_mode;
            config_dirty = true;
            need_redraw  = true;
        }
        if (act.do_set_switch_usb && sess.active && !sess.usb_mode) {
            int want_v = act.new_switch_usb ? 1 : 0;
            if (want_v != gui.switch_usb_enabled) {
                gui.switch_usb_enabled   = want_v;
                gui.pending_usb_enabled  = want_v;
                gui.pending_usb_set_tick = SDL_GetPerformanceCounter();
                ctrl_queue_usb_enabled(&sess.ctrl, act.new_switch_usb);
                need_redraw = true;
            }
        }
        if (act.do_disconnect) {
            textbox_focus(&gui.ip_box, false, NULL);
            if (gui.vol_dragging) {
                gui.vol_dragging = false;
                if (gui.vol_drag_dirty) {
                    config_dirty = true;
                    gui.vol_drag_dirty = false;
                }
            }
            session_stop(&sess, &audio, &store);
            if (tex) { SDL_DestroyTexture(tex); tex = NULL; tex_w = 0; tex_h = 0; tex_fmt = FRAME_FMT_NONE; }
            free(stage_bgra); stage_bgra = NULL;
            stage_bgra_w = 0; stage_bgra_h = 0;
            free(stage_yuv);  stage_yuv  = NULL;
            stage_yuv_cap = 0u;
            stage_fmt = FRAME_FMT_NONE;
            stage_w = 0; stage_h = 0;
            gui.drawer_open         = false;
            gui.drawer_scroll       = 0;
            gui.drawer_max_scroll   = 0;
            gui.mode                = UI_MODE_LAUNCHER;
            gui.draft_usb_mode      = cfg.usb_mode;
            gui.pending_br_mbps       = 0;
            gui.pending_br_set_tick   = 0;
            gui.pending_home_720p     = -1;
            gui.pending_home_set_tick = 0;
            gui.pending_usb_enabled   = -1;
            gui.pending_usb_set_tick  = 0;
            gui.last_synced_sw_mbps   = 0;
            gui.last_synced_home_720p = -1;
            gui.last_synced_usb       = -1;
            gui.switch_usb_enabled    = -1;
            br_idx                  = bitrate_nearest_idx(cfg.bitrate_mbps);
            gui.bitrate_mbps        = cfg.bitrate_mbps;
            launcher_edited_br      = false;
            launcher_edited_res     = false;
            textbox_set(&gui.ip_box, cfg.host);
            gui.launcher_err[0] = '\0';
            shown_title[0] = '\0';
            need_redraw    = true;
        }
        if (act.do_connect) {
            textbox_focus(&gui.ip_box, false, NULL);
            if (!gui.draft_usb_mode && gui.ip_box.len == 0) {
                snprintf(gui.launcher_err, sizeof(gui.launcher_err),
                         "Please enter the Switch IP address for Wi-Fi / LAN mode.");
                need_redraw = true;
            } else {
                bool from_launcher = (gui.mode == UI_MODE_LAUNCHER);
                cfg.usb_mode = gui.draft_usb_mode;
                if (gui.ip_box.len > 0) {
                    snprintf(cfg.host, sizeof(cfg.host), "%.127s", gui.ip_box.buf);
                }
                config_save(&cfg);
                config_dirty = false;

                bool push_br  = from_launcher && launcher_edited_br;
                bool push_res = from_launcher && launcher_edited_res;
                launcher_edited_br  = false;
                launcher_edited_res = false;

                if (tex) { SDL_DestroyTexture(tex); tex = NULL; tex_w = 0; tex_h = 0; tex_fmt = FRAME_FMT_NONE; }
                free(stage_bgra); stage_bgra = NULL;
                stage_bgra_w = 0; stage_bgra_h = 0;
                free(stage_yuv);  stage_yuv  = NULL;
                stage_yuv_cap = 0u;
                stage_fmt = FRAME_FMT_NONE;
                stage_w = 0; stage_h = 0;
                gui.launcher_err[0]     = '\0';
                gui.mode                = UI_MODE_STREAMING;
                gui.drawer_scroll       = 0;
                gui.drawer_max_scroll   = 0;
                gui.pending_br_mbps       = push_br ? cfg.bitrate_mbps : 0;
                gui.pending_br_set_tick   = push_br ? SDL_GetPerformanceCounter() : 0;
                gui.pending_home_720p     = push_res ? (cfg.home_720p ? 1 : 0) : -1;
                gui.pending_home_set_tick = push_res ? SDL_GetPerformanceCounter() : 0;
                gui.pending_usb_enabled   = -1;
                gui.pending_usb_set_tick  = 0;
                gui.last_synced_sw_mbps   = 0;
                gui.last_synced_home_720p = -1;
                gui.last_synced_usb       = -1;
                gui.switch_usb_enabled    = -1;
                gui.last_mouse_move     = SDL_GetPerformanceCounter();
                gui.hover_alpha         = 1.0f;
                shown_title[0]          = '\0';
                (void)session_start(&sess, &audio, &store, cfg.usb_mode, cfg.host, cfg.port,
                                    cfg.bitrate_mbps, cfg.home_720p, push_br, push_res);
                need_redraw = true;
            }
        }

        if (config_dirty) {
            config_save(&cfg);
        }
    }

    textbox_focus(&gui.ip_box, false, NULL);
    session_stop(&sess, &audio, &store);

    if (audio.dev != 0) SDL_CloseAudioDevice(audio.dev);
    SDL_DestroyMutex(audio.mtx);
    SDL_DestroyMutex(store.mtx);
    free(stage_bgra);
    free(stage_yuv);
    free(store.bgra);
    free(store.yuv);
    if (tex) SDL_DestroyTexture(tex);
    gui_destroy_textures(&gui);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
#ifdef _WIN32
    if (SDL_AtomicGet(&g_dns_inflight) == 0) {
        WSACleanup();
    }
#endif
    return 0;
}
