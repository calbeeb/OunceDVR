// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include "stream.h"

typedef struct __attribute__((packed)) {
    u32 magic;        // STREAM_H264_MAGIC ("SW2H") or STREAM_KEEP_MAGIC ("SW2K")
    u32 payload_size; // payload bytes following header
} TcpFrameHeader;

static bool send_all(int fd, const void* data, size_t len) {
    const u8* ptr = (const u8*)data;
    size_t sent = 0;
    int retry_count = 0;
    while (sent < len) {
        size_t chunk = len - sent;
        if (chunk > 131072) chunk = 131072;
        ssize_t n = send(fd, ptr + sent, chunk, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ENOBUFS || errno == ENOMEM) {
                retry_count++;
                if (retry_count > 500) {
                    char err_log[128];
                    snprintf(err_log, sizeof(err_log), "send() timed out after 5s retry (errno=%d): sent=%zu/%zu",
                             errno, sent, len);
                    stream_write_log(err_log);
                    return false;
                }
                svcSleepThread(10000000ULL);
                continue;
            }
            Result bsd_rc = socketGetLastResult();
            char err_log[160];
            snprintf(err_log, sizeof(err_log), "send() failed: n=%zd, errno=%d (%s), bsd_rc=0x%x, sent=%zu/%zu",
                     n, errno, strerror(errno), bsd_rc, sent, len);
            stream_write_log(err_log);
            return false;
        }
        if (n == 0) {
            stream_write_log("send() returned 0 (client EOF)");
            return false;
        }
        sent += (size_t)n;
        retry_count = 0;
    }
    return true;
}

static u32 query_current_ip(StreamContext* ctx) {
    if (!atomic_load(&ctx->nifm_inited)) return 1;
    u32 ip = 0;
    if (R_FAILED(nifmGetCurrentIpAddress(&ip))) {
        return 0;
    }
    return ip;
}

static int create_tcp_listener(u16 port, const char* tag) {
    static int last_sock_err = 0;
    static Result last_bsd_rc = 0;
    static u32 sock_err_streak = 0;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        int err = errno;
        Result bsd_rc = socketGetLastResult();
        if (err != last_sock_err || bsd_rc != last_bsd_rc || (sock_err_streak % 10u) == 0u) {
            char err_msg[128];
            snprintf(err_msg, sizeof(err_msg), "%s socket() failed: errno=%d bsd_rc=0x%x (streak=%u)",
                     tag, err, bsd_rc, sock_err_streak + 1u);
            stream_write_log(err_msg);
            last_sock_err = err;
            last_bsd_rc = bsd_rc;
        }
        sock_err_streak++;
        return -1;
    }
    sock_err_streak = 0;
    last_sock_err = 0;
    last_bsd_rc = 0;

    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in bind_addr = {0};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(port);

    if (bind(fd, (struct sockaddr*)&bind_addr, sizeof(bind_addr)) < 0) {
        char err_msg[128];
        snprintf(err_msg, sizeof(err_msg), "%s bind() failed on port %u: errno=%d", tag, port, errno);
        stream_write_log(err_msg);
        close(fd);
        return -1;
    }

    if (listen(fd, 1) < 0) {
        char err_msg[128];
        snprintf(err_msg, sizeof(err_msg), "%s listen() failed: errno=%d", tag, errno);
        stream_write_log(err_msg);
        close(fd);
        return -1;
    }

    return fd;
}

typedef struct {
    u8  buf[sizeof(TcpControlPacket)];
    u32 filled;
} CtrlRxState;

static void apply_control_packet(StreamContext* ctx, const TcpControlPacket* pkt, bool* need_idr) {
    if (pkt->magic != STREAM_CTRL_MAGIC) {
        return;
    }

    u32 req_br = pkt->bitrate_bps;
    if (req_br < STREAM_MIN_BITRATE) req_br = STREAM_MIN_BITRATE;
    if (req_br > STREAM_MAX_BITRATE) req_br = STREAM_MAX_BITRATE;

    u32 cur_br = (u32)atomic_load(&ctx->target_bitrate_bps);
    bool force = (pkt->flags & 1u) != 0;

    if (req_br != cur_br || force) {
        atomic_store(&ctx->target_bitrate_bps, req_br);
        u32 new_gen = (u32)atomic_fetch_add(&ctx->config_gen, 1u) + 1u;

        // flush queued old-generation packets and wait for fresh SPS+IDR
        mutexLock(&ctx->pkt_mutex);
        ctx->ring_head = 0;
        ctx->ring_tail = 0;
        ctx->ring_count = 0;
        ctx->ring_overflow = false;
        ctx->sps_pps_size = 0;
        mutexUnlock(&ctx->pkt_mutex);

        *need_idr = true;

        char msg[160];
        snprintf(msg, sizeof(msg),
                 "[Ctrl] Applied PC bitrate: 1920x1080 @ %u kbps (gen=%u, force=%d)",
                 req_br / 1000u, new_gen, force ? 1 : 0);
        stream_write_log(msg);
    }
}

// non-blocking poll for incoming client --> switch control packets (and early EOF detection).
// returns false if the client closed the connection.
static bool poll_client_control(StreamContext* ctx, int fd, CtrlRxState* rx, bool* need_idr) {
    for (;;) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 0);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) {
            return true;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            return false;
        }
        if (!(pfd.revents & POLLIN)) {
            return true;
        }

        size_t need = sizeof(TcpControlPacket) - rx->filled;
        ssize_t n = recv(fd, rx->buf + rx->filled, need, MSG_DONTWAIT);
        if (n == 0) {
            return false; // client closed socket
        }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return true;
            }
            return false;
        }
        rx->filled += (u32)n;

        if (rx->filled == sizeof(TcpControlPacket)) {
            TcpControlPacket pkt = {0};
            memcpy(&pkt, rx->buf, sizeof(pkt));
            if (pkt.magic == STREAM_CTRL_MAGIC) {
                apply_control_packet(ctx, &pkt, need_idr);
                rx->filled = 0;
            } else {
                // re-sync by shifting 1 byte on corrupted input
                memmove(rx->buf, rx->buf + 1, sizeof(TcpControlPacket) - 1);
                rx->filled--;
            }
        }
    }
}

void network_thread_func(void* arg) {
    StreamContext* ctx = (StreamContext*)arg;
    stream_write_log("network_thread_func (H.264) started.");

    // local transmit buffer so ring slot can be released immediately under mutex
    u8* tx_raw = (u8*)malloc(8u + H264_MAX_PKT_SIZE);
    u8* sps_tx = (u8*)malloc(8u + H264_SPS_CACHE_MAX);
    if (!tx_raw || !sps_tx) {
        free(tx_raw);
        free(sps_tx);
        stream_write_log("TCP network thread OOM allocating tx buffers.");
        return;
    }

    int server_fd = -1;
    u32 bound_ip = 0;
    u64 last_link_check = 0;

    while (!atomic_load(&ctx->stop_requested)) {
        u64 now_tick = armGetSystemTick();

        if (server_fd < 0 || armTicksToNs(now_tick - last_link_check) >= 1000000000ULL) {
            last_link_check = now_tick;
            u32 cur_ip = query_current_ip(ctx);

            bool need_rebind = false;
            if (server_fd >= 0) {
                struct pollfd pfd = { .fd = server_fd, .events = POLLIN };
                int pr = poll(&pfd, 1, 0);
                if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                    need_rebind = true;
                } else if (cur_ip == 0 || cur_ip != bound_ip) {
                    need_rebind = true;
                }
            }

            if (need_rebind && server_fd >= 0) {
                close(server_fd);
                server_fd = -1;
                ctx->listen_fd = -1;
                bound_ip = 0;
                atomic_store(&ctx->net_listening, false);
            }

            if (server_fd < 0 && cur_ip != 0) {
                server_fd = create_tcp_listener(ctx->video_port, "TCP");
                if (server_fd >= 0) {
                    ctx->listen_fd = server_fd;
                    bound_ip = cur_ip;
                    atomic_store(&ctx->net_listening, true);
                    char listen_msg[96];
                    snprintf(listen_msg, sizeof(listen_msg),
                             "TCP H.264 streamer listening on port %u.",
                             (unsigned)ctx->video_port);
                    stream_write_log(listen_msg);
                } else {
                    svcSleepThread(500000000ULL);
                    continue;
                }
            }
        }

        if (server_fd < 0) {
            svcSleepThread(200000000ULL);
            continue;
        }

        struct sockaddr_in client_addr = {0};
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(server_fd, (struct sockaddr*)&client_addr, &client_len);
        if (client_fd < 0) {
            int err = errno;
            if (err != EAGAIN && err != EWOULDBLOCK && err != EINTR) {
                close(server_fd);
                server_fd = -1;
                ctx->listen_fd = -1;
                bound_ip = 0;
                atomic_store(&ctx->net_listening, false);
                svcSleepThread(250000000ULL);
                continue;
            }
            svcSleepThread(50000000ULL);
            continue;
        }

        if (!atomic_load(&ctx->streaming_enabled)) {
            close(client_fd);
            continue;
        }

        int cflags = fcntl(client_fd, F_GETFL, 0);
        fcntl(client_fd, F_SETFL, cflags & ~O_NONBLOCK);

        int nodelay = 1;
        setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
        setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        // drain any initial control packet sent right on connect (give client up to 80 ms)
        CtrlRxState ctrl_rx = {0};
        bool need_idr = true;
        {
            struct pollfd pfd = { .fd = client_fd, .events = POLLIN };
            if (poll(&pfd, 1, 80) > 0) {
                poll_client_control(ctx, client_fd, &ctrl_rx, &need_idr);
            }
        }

        // reset ring for clean viewer start
        mutexLock(&ctx->pkt_mutex);
        ctx->ring_head = 0;
        ctx->ring_tail = 0;
        ctx->ring_count = 0;
        ctx->ring_overflow = false;
        mutexUnlock(&ctx->pkt_mutex);

        atomic_fetch_add(&ctx->viewer_gen, 1u);
        atomic_store(&ctx->client_connected, true);
        stream_write_log("H.264 viewer connected via TCP.");

        u64 net_window_frames = 0;
        u64 net_window_start_tick = armGetSystemTick();
        u64 last_tx_tick = net_window_start_tick;
        u64 perf_log_start_tick = net_window_start_tick;

        while (!atomic_load(&ctx->stop_requested) && atomic_load(&ctx->streaming_enabled)) {
            if (!poll_client_control(ctx, client_fd, &ctrl_rx, &need_idr)) {
                stream_write_log("Client disconnected (control poll EOF).");
                break;
            }

            u32 pkt_size = 0;
            u32 pkt_flags = 0;
            u32 pkt_gen = 0;
            u32 sps_copy_sz = 0;

            mutexLock(&ctx->pkt_mutex);
            if (ctx->ring_count == 0) {
                condvarWaitTimeout(&ctx->pkt_cv, &ctx->pkt_mutex, 100000000ULL); // 100 ms
            }

            if (ctx->ring_overflow) {
                ctx->ring_overflow = false;
                need_idr = true;
            }

            if (ctx->ring_count > 0) {
                H264RingSlot* slot = &ctx->ring[ctx->ring_head];
                pkt_size  = slot->size;
                pkt_flags = slot->flags;
                pkt_gen   = slot->config_gen;
                memcpy(tx_raw + 8u, slot->payload, pkt_size);

                ctx->ring_head = (ctx->ring_head + 1u) % H264_RING_SLOTS;
                ctx->ring_count--;

                // if IDR sync needed and this is an IDR without bundled SPS, grab cached SPS/PPS
                if (need_idr && (pkt_flags & H264_PKT_FLAG_KEYFRAME) &&
                    !(pkt_flags & H264_PKT_FLAG_CONFIG) &&
                    ctx->sps_pps_size > 0 && ctx->sps_pps_gen == pkt_gen) {
                    sps_copy_sz = ctx->sps_pps_size;
                    memcpy(sps_tx + 8u, ctx->sps_pps_buf, sps_copy_sz);
                }
            }
            mutexUnlock(&ctx->pkt_mutex);

            if (pkt_size == 0) {
                // send 0-byte keepalive every 1.0 s while idle so client never times out
                u64 idle_tick = armGetSystemTick();
                if (armTicksToNs(idle_tick - last_tx_tick) >= 1000000000ULL) {
                    TcpFrameHeader ka = {
                        .magic        = STREAM_KEEP_MAGIC,
                        .payload_size = 0,
                    };
                    if (!send_all(client_fd, &ka, sizeof(ka))) {
                        stream_write_log("Client disconnected (keepalive failed).");
                        break;
                    }
                    last_tx_tick = idle_tick;
                    atomic_store(&ctx->net_fps_x100, 0);
                }
                continue;
            }

            // drop packets from superseded config generations
            if (pkt_gen != (u32)atomic_load(&ctx->config_gen)) {
                need_idr = true;
                continue;
            }

            if (need_idr) {
                if (pkt_flags & H264_PKT_FLAG_CONFIG) {
                    // forward SPS/PPS config packet, keep waiting for IDR frame
                } else if (pkt_flags & H264_PKT_FLAG_KEYFRAME) {
                    if (sps_copy_sz > 0) {
                        TcpFrameHeader shdr = {
                            .magic        = STREAM_H264_MAGIC,
                            .payload_size = sps_copy_sz,
                        };
                        memcpy(sps_tx, &shdr, sizeof(shdr));
                        if (!send_all(client_fd, sps_tx, sizeof(shdr) + sps_copy_sz)) {
                            stream_write_log("Client disconnected (SPS send failed).");
                            break;
                        }
                    }
                    need_idr = false;
                } else {
                    // skip non-IDR P-frame until sync point
                    continue;
                }
            }

            TcpFrameHeader hdr = {
                .magic        = STREAM_H264_MAGIC,
                .payload_size = pkt_size,
            };
            memcpy(tx_raw, &hdr, sizeof(hdr));

            if (!send_all(client_fd, tx_raw, sizeof(hdr) + pkt_size)) {
                stream_write_log("Client disconnected (H.264 send failed).");
                break;
            }

            u64 tx1 = armGetSystemTick();
            last_tx_tick = tx1;

            if (!(pkt_flags & H264_PKT_FLAG_CONFIG)) {
                net_window_frames++;
                u64 elapsed_ns = armTicksToNs(tx1 - net_window_start_tick);
                if (elapsed_ns >= 1000000000ULL) {
                    double nfps = ((double)net_window_frames * 1000000000.0) / (double)elapsed_ns;
                    atomic_store(&ctx->net_fps_x100, (u32)(nfps * 100.0));
                    net_window_frames = 0;
                    net_window_start_tick = tx1;
                }

                if (armTicksToNs(tx1 - perf_log_start_tick) >= 10000000000ULL) {
                    perf_log_start_tick = tx1;
                    char perf_msg[160];
                    snprintf(perf_msg, sizeof(perf_msg),
                             "[PERF] %ux%u @ %u kbps | enc=%.1ffps | net=%.1ffps | pkt=%uKB",
                             (unsigned)atomic_load(&ctx->active_width),
                             (unsigned)atomic_load(&ctx->active_height),
                             (unsigned)(atomic_load(&ctx->target_bitrate_bps) / 1000u),
                             (double)atomic_load(&ctx->enc_fps_x100) / 100.0,
                             (double)atomic_load(&ctx->net_fps_x100) / 100.0,
                             (unsigned)(pkt_size / 1024u));
                    stream_write_log(perf_msg);
                }
            }
        }

        atomic_store(&ctx->net_fps_x100, 0);
        atomic_store(&ctx->client_connected, false);
        close(client_fd);
    }

    free(tx_raw);
    free(sps_tx);

    atomic_store(&ctx->net_listening, false);
    if (ctx->listen_fd >= 0) {
        close(ctx->listen_fd);
        ctx->listen_fd = -1;
    }
    stream_write_log("TCP network thread stopped cleanly.");
}
