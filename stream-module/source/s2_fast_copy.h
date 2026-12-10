// SPDX-License-Identifier: MIT
// Switch 2 (Cortex-A78C / AArch64) SIMD & Cache-Maintenance Fast Paths for OunceDVR:
//   1. s2_nv12_stream_copy_flush        - Single-pass row-wise dc civac -> ldnp/stnp -> dc cvac
//                                         NV12 copy skipping dead (stride - width) padding.
//   2. s2_tile_crc32_hash               - 4-way unrolled ARMv8 hardware CRC32 tile dirty hash
//                                         (0xFC noise mask matching vi2 +/-1..3 LSB dithering).
//   3. s2_downsample_nv12_tile_3to2_neon - Bit-exact NEON 3:2 NV12 tile downscaler (240->160).

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#if defined(__aarch64__) || defined(__ARM_NEON)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wmissing-braces"
#include <arm_neon.h>
#pragma GCC diagnostic pop
#define S2_FAST_USE_NEON 1
#else
#define S2_FAST_USE_NEON 0
#endif

#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#define S2_FAST_USE_CRC32 1
#else
#define S2_FAST_USE_CRC32 0
#endif

// EL0 cache-maintenance ops (dc civac / dc cvac) are enabled on Switch / Switch 2 targets
// where CTR_EL0.DminLine == 64 bytes and EL0 cache maintenance is permitted.
// NEVER emit EL1-only `dc ivac` in EL0 code.
#if defined(__aarch64__) && (defined(__SWITCH__) || defined(__SWITCH2__))
#define S2_FAST_USE_DC_MAINT 1
#else
#define S2_FAST_USE_DC_MAINT 0
#endif

// ---------------------------------------------------------------------------
// 1. Fused Row-Wise Non-Temporal NV12 Copy + Cache Maintenance
// ---------------------------------------------------------------------------

static inline void s2_stream_copy_plane_rows(uint8_t* dst_plane, const uint8_t* src_plane,
                                             uint32_t width, uint32_t rows, uint32_t stride) {
    // Process in 16-row chunks so dc civac -> dsb sy -> ldnp/stnp -> dc cvac amortizes
    // full-SoC dsb sy barriers (~103/frame at 1080p instead of 1,621) while staying L1/L2 friendly.
    for (uint32_t r0 = 0u; r0 < rows; r0 += 16u) {
        uint32_t r_end = r0 + 16u;
        if (r_end > rows) r_end = rows;

#if S2_FAST_USE_DC_MAINT
        // Clean+invalidate active source cache lines (64 B granularity) across the 16-row chunk
        // so ldnp reads fresh GPU/DMA-written pitch-linear NV12 pixels without touching dead padding.
        for (uint32_t r = r0; r < r_end; r++) {
            const uint8_t* srow = src_plane + (size_t)r * stride;
            uintptr_t s_cur = (uintptr_t)srow & ~(uintptr_t)63u;
            uintptr_t s_end = ((uintptr_t)(srow + width) + 63u) & ~(uintptr_t)63u;
            for (; s_cur < s_end; s_cur += 64u) {
                __asm__ volatile("dc civac, %0" :: "r"(s_cur) : "memory");
            }
        }
        __asm__ volatile("dsb sy" ::: "memory");
#endif

        for (uint32_t r = r0; r < r_end; r++) {
            uint8_t* drow       = dst_plane + (size_t)r * stride;
            const uint8_t* srow = src_plane + (size_t)r * stride;

#if defined(__aarch64__)
            uint32_t off = 0u;
            if ((((uintptr_t)srow | (uintptr_t)drow) & 15u) == 0u) {
                uint32_t main_len = width & ~63u;
                for (; off < main_len; off += 64u) {
                    const uint8_t* sp = srow + off;
                    uint8_t* dp       = drow + off;
                    __asm__ volatile(
                        "ldnp q0, q1, [%[s], #0]\n\t"
                        "ldnp q2, q3, [%[s], #32]\n\t"
                        "stnp q0, q1, [%[d], #0]\n\t"
                        "stnp q2, q3, [%[d], #32]\n\t"
                        :
                        : [s] "r"(sp), [d] "r"(dp)
                        : "v0", "v1", "v2", "v3", "memory"
                    );
                }
            }
            if (off < width) {
                memcpy(drow + off, srow + off, (size_t)(width - off));
            }
#else
            memcpy(drow, srow, (size_t)width);
#endif
        }

#if S2_FAST_USE_DC_MAINT
        // Clean active destination cache lines to PoC across the 16-row chunk.
        for (uint32_t r = r0; r < r_end; r++) {
            uint8_t* drow   = dst_plane + (size_t)r * stride;
            uintptr_t d_cur = (uintptr_t)drow & ~(uintptr_t)63u;
            uintptr_t d_end = ((uintptr_t)(drow + width) + 63u) & ~(uintptr_t)63u;
            for (; d_cur < d_end; d_cur += 64u) {
                __asm__ volatile("dc cvac, %0" :: "r"(d_cur) : "memory");
            }
        }
#endif
    }
}

static inline void s2_nv12_stream_copy_flush(uint8_t* dst, const uint8_t* src,
                                             uint32_t width, uint32_t height, uint32_t stride) {
    if (!dst || !src || width == 0u || height == 0u || stride < width) {
        return;
    }

    // Match Switch 2 pitch-linear NV12 (0083/0081) UV plane offset:
    //   y_sz      = stride * ((height + 3) & ~3)
    //   uv_offset = (y_sz + 0x3FF) & ~0x3FF
    size_t y_sz      = (size_t)stride * (size_t)((height + 3u) & ~3u);
    size_t uv_offset = (y_sz + 0x3ffu) & ~(size_t)0x3ffu;
    uint32_t uv_rows = (height + 1u) >> 1;

    s2_stream_copy_plane_rows(dst, src, width, height, stride);
    s2_stream_copy_plane_rows(dst + uv_offset, src + uv_offset, width, uv_rows, stride);

#if S2_FAST_USE_DC_MAINT
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

// ---------------------------------------------------------------------------
// 2. 4-Way Unrolled ARMv8 Hardware CRC32 Tile Dirty Hash
// ---------------------------------------------------------------------------

static inline uint64_t s2_tile_crc32_hash(const uint8_t* y_plane, const uint8_t* uv_plane,
                                          uint32_t stride, uint32_t tx, uint32_t ty,
                                          uint32_t tw, uint32_t th) {
    const uint64_t mask = 0xFCFCFCFCFCFCFCFCULL;
    const uint8_t* y_src  = y_plane  + (size_t)ty * stride + tx;
    const uint8_t* uv_src = uv_plane + (size_t)(ty >> 1) * stride + tx;
    uint32_t uv_h = th >> 1;

#if S2_FAST_USE_CRC32
    uint32_t h0 = 0x811c9dc5u;
    uint32_t h1 = 0x9e3779b9u;
    uint32_t h2 = 0x85ebca6bu;
    uint32_t h3 = 0xc2b2ae35u;

    // Hash Y plane
    for (uint32_t r = 0u; r < th; r++) {
        const uint8_t* row = y_src + (size_t)r * stride;
        uint32_t off = 0u;
        for (; off + 32u <= tw; off += 32u) {
            uint64_t w0, w1, w2, w3;
            memcpy(&w0, row + off +  0u, 8u);
            memcpy(&w1, row + off +  8u, 8u);
            memcpy(&w2, row + off + 16u, 8u);
            memcpy(&w3, row + off + 24u, 8u);
            h0 = __crc32cd(h0, w0 & mask);
            h1 = __crc32cd(h1, w1 & mask);
            h2 = __crc32cd(h2, w2 & mask);
            h3 = __crc32cd(h3, w3 & mask);
        }
        for (; off + 8u <= tw; off += 8u) {
            uint64_t w;
            memcpy(&w, row + off, 8u);
            h0 = __crc32cd(h0, w & mask);
        }
        for (; off < tw; off++) {
            h1 = __crc32cb(h1, (uint8_t)(row[off] & 0xFCu));
        }
    }

    // Hash UV plane
    for (uint32_t r = 0u; r < uv_h; r++) {
        const uint8_t* row = uv_src + (size_t)r * stride;
        uint32_t off = 0u;
        for (; off + 32u <= tw; off += 32u) {
            uint64_t w0, w1, w2, w3;
            memcpy(&w0, row + off +  0u, 8u);
            memcpy(&w1, row + off +  8u, 8u);
            memcpy(&w2, row + off + 16u, 8u);
            memcpy(&w3, row + off + 24u, 8u);
            h0 = __crc32cd(h0, w0 & mask);
            h1 = __crc32cd(h1, w1 & mask);
            h2 = __crc32cd(h2, w2 & mask);
            h3 = __crc32cd(h3, w3 & mask);
        }
        for (; off + 8u <= tw; off += 8u) {
            uint64_t w;
            memcpy(&w, row + off, 8u);
            h0 = __crc32cd(h0, w & mask);
        }
        for (; off < tw; off++) {
            h1 = __crc32cb(h1, (uint8_t)(row[off] & 0xFCu));
        }
    }

    uint32_t lo  = __crc32cw(h0, h2);
    uint32_t hi  = __crc32cw(h1, h3);
    uint64_t res = ((uint64_t)hi << 32) | (uint64_t)lo;
    return (res == 0ULL) ? 1ULL : res;
#else
    uint64_t h0 = 0xcbf29ce484222325ULL;
    uint64_t h1 = 0x84222325cbf29ce4ULL;
    uint64_t h2 = 0x9e3779b97f4a7c15ULL;
    uint64_t h3 = 0xbf58476d1ce4e5b9ULL;
    const uint64_t prime = 0x100000001b3ULL;

    for (uint32_t r = 0u; r < th; r++) {
        const uint8_t* row = y_src + (size_t)r * stride;
        uint32_t off = 0u;
        for (; off + 32u <= tw; off += 32u) {
            uint64_t w0, w1, w2, w3;
            memcpy(&w0, row + off +  0u, 8u);
            memcpy(&w1, row + off +  8u, 8u);
            memcpy(&w2, row + off + 16u, 8u);
            memcpy(&w3, row + off + 24u, 8u);
            h0 = (h0 ^ (w0 & mask)) * prime;
            h1 = (h1 ^ (w1 & mask)) * prime;
            h2 = (h2 ^ (w2 & mask)) * prime;
            h3 = (h3 ^ (w3 & mask)) * prime;
        }
        for (; off + 8u <= tw; off += 8u) {
            uint64_t w;
            memcpy(&w, row + off, 8u);
            h0 = (h0 ^ (w & mask)) * prime;
        }
        for (; off < tw; off++) {
            h1 = (h1 ^ (uint64_t)(row[off] & 0xFCu)) * prime;
        }
    }

    for (uint32_t r = 0u; r < uv_h; r++) {
        const uint8_t* row = uv_src + (size_t)r * stride;
        uint32_t off = 0u;
        for (; off + 32u <= tw; off += 32u) {
            uint64_t w0, w1, w2, w3;
            memcpy(&w0, row + off +  0u, 8u);
            memcpy(&w1, row + off +  8u, 8u);
            memcpy(&w2, row + off + 16u, 8u);
            memcpy(&w3, row + off + 24u, 8u);
            h0 = (h0 ^ (w0 & mask)) * prime;
            h1 = (h1 ^ (w1 & mask)) * prime;
            h2 = (h2 ^ (w2 & mask)) * prime;
            h3 = (h3 ^ (w3 & mask)) * prime;
        }
        for (; off + 8u <= tw; off += 8u) {
            uint64_t w;
            memcpy(&w, row + off, 8u);
            h0 = (h0 ^ (w & mask)) * prime;
        }
        for (; off < tw; off++) {
            h1 = (h1 ^ (uint64_t)(row[off] & 0xFCu)) * prime;
        }
    }

    uint64_t res = (h0 ^ (h1 >> 17) ^ (h2 << 13) ^ (h3 >> 7)) * prime;
    return (res == 0ULL) ? 1ULL : res;
#endif
}

// ---------------------------------------------------------------------------
// 3. Bit-Exact NEON 3:2 NV12 Tile Downscaler (240 x src_h -> 160 x src_h*2/3)
// ---------------------------------------------------------------------------

#if S2_FAST_USE_NEON
static inline uint8x8_t s2_w31_u8(uint8x8_t a, uint8x8_t b) {
    // Exact (3 * a + b + 2) >> 2 using widening multiply-add + rounding shift narrow
    uint16x8_t sum = vmlal_u8(vmovl_u8(b), a, vdup_n_u8(3u));
    return vrshrn_n_u16(sum, 2);
}
#endif

static inline void s2_downsample_nv12_tile_3to2_neon(const uint8_t* y_src, const uint8_t* uv_src,
                                                     uint32_t stride, uint32_t src_h,
                                                     uint8_t* y_dst, uint8_t* uv_dst) {
    uint32_t y_groups  = src_h / 3u;
    uint32_t uv_groups = (src_h >> 1) / 3u;

#if S2_FAST_USE_NEON
    // Luma Y: 240 px (80 groups of 3 = 10 iterations of 8 groups) -> 160 px
    for (uint32_t gy = 0u; gy < y_groups; gy++) {
        const uint8_t* s0 = y_src + (size_t)(gy * 3u + 0u) * stride;
        const uint8_t* s1 = y_src + (size_t)(gy * 3u + 1u) * stride;
        const uint8_t* s2 = y_src + (size_t)(gy * 3u + 2u) * stride;
        uint8_t* d0       = y_dst + (size_t)(gy * 2u + 0u) * 160u;
        uint8_t* d1       = y_dst + (size_t)(gy * 2u + 1u) * 160u;

        for (uint32_t gx = 0u; gx < 80u; gx += 8u) {
            uint8x8x3_t p0 = vld3_u8(s0 + gx * 3u);
            uint8x8x3_t p1 = vld3_u8(s1 + gx * 3u);
            uint8x8x3_t p2 = vld3_u8(s2 + gx * 3u);

            uint8x8_t r00 = s2_w31_u8(p0.val[0], p0.val[1]);
            uint8x8_t r01 = s2_w31_u8(p0.val[2], p0.val[1]);
            uint8x8_t r10 = s2_w31_u8(p1.val[0], p1.val[1]);
            uint8x8_t r11 = s2_w31_u8(p1.val[2], p1.val[1]);
            uint8x8_t r20 = s2_w31_u8(p2.val[0], p2.val[1]);
            uint8x8_t r21 = s2_w31_u8(p2.val[2], p2.val[1]);

            uint8x8x2_t o0, o1;
            o0.val[0] = s2_w31_u8(r00, r10);
            o0.val[1] = s2_w31_u8(r01, r11);
            o1.val[0] = s2_w31_u8(r20, r10);
            o1.val[1] = s2_w31_u8(r21, r11);

            vst2_u8(d0 + gx * 2u, o0);
            vst2_u8(d1 + gx * 2u, o1);
        }
    }

    // Chroma UV: 120 interleaved (U,V) pairs (40 groups of 3 = 10 iterations of 4 groups) -> 80 pairs
    for (uint32_t gy = 0u; gy < uv_groups; gy++) {
        const uint8_t* s0 = uv_src + (size_t)(gy * 3u + 0u) * stride;
        const uint8_t* s1 = uv_src + (size_t)(gy * 3u + 1u) * stride;
        const uint8_t* s2 = uv_src + (size_t)(gy * 3u + 2u) * stride;
        uint8_t* d0       = uv_dst + (size_t)(gy * 2u + 0u) * 160u;
        uint8_t* d1       = uv_dst + (size_t)(gy * 2u + 1u) * 160u;

        for (uint32_t gx = 0u; gx < 40u; gx += 4u) {
            uint16x4x3_t p0 = vld3_u16((const uint16_t*)(const void*)(s0 + gx * 6u));
            uint16x4x3_t p1 = vld3_u16((const uint16_t*)(const void*)(s1 + gx * 6u));
            uint16x4x3_t p2 = vld3_u16((const uint16_t*)(const void*)(s2 + gx * 6u));

            uint8x8_t a0 = vreinterpret_u8_u16(p0.val[0]);
            uint8x8_t b0 = vreinterpret_u8_u16(p0.val[1]);
            uint8x8_t c0 = vreinterpret_u8_u16(p0.val[2]);
            uint8x8_t a1 = vreinterpret_u8_u16(p1.val[0]);
            uint8x8_t b1 = vreinterpret_u8_u16(p1.val[1]);
            uint8x8_t c1 = vreinterpret_u8_u16(p1.val[2]);
            uint8x8_t a2 = vreinterpret_u8_u16(p2.val[0]);
            uint8x8_t b2 = vreinterpret_u8_u16(p2.val[1]);
            uint8x8_t c2 = vreinterpret_u8_u16(p2.val[2]);

            uint8x8_t r00 = s2_w31_u8(a0, b0);
            uint8x8_t r01 = s2_w31_u8(c0, b0);
            uint8x8_t r10 = s2_w31_u8(a1, b1);
            uint8x8_t r11 = s2_w31_u8(c1, b1);
            uint8x8_t r20 = s2_w31_u8(a2, b2);
            uint8x8_t r21 = s2_w31_u8(c2, b2);

            uint16x4x2_t o0, o1;
            o0.val[0] = vreinterpret_u16_u8(s2_w31_u8(r00, r10));
            o0.val[1] = vreinterpret_u16_u8(s2_w31_u8(r01, r11));
            o1.val[0] = vreinterpret_u16_u8(s2_w31_u8(r20, r10));
            o1.val[1] = vreinterpret_u16_u8(s2_w31_u8(r21, r11));

            vst2_u16((uint16_t*)(void*)(d0 + gx * 4u), o0);
            vst2_u16((uint16_t*)(void*)(d1 + gx * 4u), o1);
        }
    }
#else
    for (uint32_t gy = 0u; gy < y_groups; gy++) {
        const uint8_t* s0 = y_src + (size_t)(gy * 3u + 0u) * stride;
        const uint8_t* s1 = y_src + (size_t)(gy * 3u + 1u) * stride;
        const uint8_t* s2 = y_src + (size_t)(gy * 3u + 2u) * stride;
        uint8_t* d0       = y_dst + (size_t)(gy * 2u + 0u) * 160u;
        uint8_t* d1       = y_dst + (size_t)(gy * 2u + 1u) * 160u;
        for (uint32_t gx = 0u; gx < 80u; gx++) {
            uint32_t sx = gx * 3u;
            uint32_t dx = gx * 2u;
            uint32_t r00 = (3u * s0[sx + 0u] + s0[sx + 1u] + 2u) >> 2;
            uint32_t r01 = (s0[sx + 1u] + 3u * s0[sx + 2u] + 2u) >> 2;
            uint32_t r10 = (3u * s1[sx + 0u] + s1[sx + 1u] + 2u) >> 2;
            uint32_t r11 = (s1[sx + 1u] + 3u * s1[sx + 2u] + 2u) >> 2;
            uint32_t r20 = (3u * s2[sx + 0u] + s2[sx + 1u] + 2u) >> 2;
            uint32_t r21 = (s2[sx + 1u] + 3u * s2[sx + 2u] + 2u) >> 2;
            d0[dx + 0u] = (uint8_t)((3u * r00 + r10 + 2u) >> 2);
            d0[dx + 1u] = (uint8_t)((3u * r01 + r11 + 2u) >> 2);
            d1[dx + 0u] = (uint8_t)((r10 + 3u * r20 + 2u) >> 2);
            d1[dx + 1u] = (uint8_t)((r11 + 3u * r21 + 2u) >> 2);
        }
    }
    for (uint32_t gy = 0u; gy < uv_groups; gy++) {
        const uint8_t* s0 = uv_src + (size_t)(gy * 3u + 0u) * stride;
        const uint8_t* s1 = uv_src + (size_t)(gy * 3u + 1u) * stride;
        const uint8_t* s2 = uv_src + (size_t)(gy * 3u + 2u) * stride;
        uint8_t* d0       = uv_dst + (size_t)(gy * 2u + 0u) * 160u;
        uint8_t* d1       = uv_dst + (size_t)(gy * 2u + 1u) * 160u;
        for (uint32_t gx = 0u; gx < 40u; gx++) {
            uint32_t sx = gx * 6u;
            uint32_t dx = gx * 4u;
            for (uint32_t ch = 0u; ch < 2u; ch++) {
                uint32_t r00 = (3u * s0[sx + ch] + s0[sx + 2u + ch] + 2u) >> 2;
                uint32_t r01 = (s0[sx + 2u + ch] + 3u * s0[sx + 4u + ch] + 2u) >> 2;
                uint32_t r10 = (3u * s1[sx + ch] + s1[sx + 2u + ch] + 2u) >> 2;
                uint32_t r11 = (s1[sx + 2u + ch] + 3u * s1[sx + 4u + ch] + 2u) >> 2;
                uint32_t r20 = (3u * s2[sx + ch] + s2[sx + 2u + ch] + 2u) >> 2;
                uint32_t r21 = (s2[sx + 2u + ch] + 3u * s2[sx + 4u + ch] + 2u) >> 2;
                d0[dx + ch]      = (uint8_t)((3u * r00 + r10 + 2u) >> 2);
                d0[dx + 2u + ch] = (uint8_t)((3u * r01 + r11 + 2u) >> 2);
                d1[dx + ch]      = (uint8_t)((r10 + 3u * r20 + 2u) >> 2);
                d1[dx + 2u + ch] = (uint8_t)((r11 + 3u * r21 + 2u) >> 2);
            }
        }
    }
#endif
}
