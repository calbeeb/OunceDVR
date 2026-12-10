// SPDX-License-Identifier: MIT
// High-speed, zero-dependency NV12 (YUV 4:2:0) -> Baseline JPEG (SOF0) encoder
// with ARM64 NEON pixel load, 8x8 AAN FDCT, NEON quantization, and DRI/RST multi-core band encoding.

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
#define NV12_JPEG_USE_NEON 1
#else
#define NV12_JPEG_USE_NEON 0
#endif

static const uint8_t kJpegStdLumaQ[64] = {
    16, 11, 10, 16,  24,  40,  51,  61,
    12, 12, 14, 19,  26,  58,  60,  55,
    14, 13, 16, 24,  40,  57,  69,  56,
    14, 17, 22, 29,  51,  87,  80,  62,
    18, 22, 37, 56,  68, 109, 103,  77,
    24, 35, 55, 64,  81, 104, 113,  92,
    49, 64, 78, 87, 103, 121, 120, 101,
    72, 92, 95, 98, 112, 100, 103,  99
};

static const uint8_t kJpegStdChromaQ[64] = {
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99
};

static const uint8_t kJpegZigZag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

static const uint8_t kDcLumaBits[16]   = {0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0};
static const uint8_t kDcLumaVals[12]   = {0,1,2,3,4,5,6,7,8,9,10,11};
static const uint8_t kDcChromaBits[16] = {0,3,1,1,1,1,1,1,1,1,1,0,0,0,0,0};
static const uint8_t kDcChromaVals[12] = {0,1,2,3,4,5,6,7,8,9,10,11};

static const uint8_t kAcLumaBits[16]   = {0,2,1,3,3,2,4,3,5,5,4,4,0,0,1,0x7d};
static const uint8_t kAcLumaVals[162]  = {
    0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,
    0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,0x23,0x42,0xb1,0xc1,0x15,0x52,0xd1,0xf0,
    0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,
    0x29,0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,
    0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,
    0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x83,0x84,0x85,0x86,0x87,0x88,0x89,
    0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,
    0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,
    0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,
    0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

static const uint8_t kAcChromaBits[16] = {0,2,1,2,4,4,3,4,7,5,4,4,0,1,2,0x77};
static const uint8_t kAcChromaVals[162]= {
    0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,
    0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,
    0x15,0x62,0x72,0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,
    0x27,0x28,0x29,0x2a,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,
    0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,
    0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,0x85,0x86,0x87,
    0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,
    0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,
    0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,
    0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

typedef struct {
    uint8_t  q_luma[64];
    uint8_t  q_chroma[64];
    int32_t  q_luma_rcp[64] __attribute__((aligned(16)));
    int32_t  q_chroma_rcp[64] __attribute__((aligned(16)));
    uint16_t dc_luma_code[12];
    uint8_t  dc_luma_len[12];
    uint16_t dc_chroma_code[12];
    uint8_t  dc_chroma_len[12];
    uint16_t ac_luma_code[256];
    uint8_t  ac_luma_len[256];
    uint16_t ac_chroma_code[256];
    uint8_t  ac_chroma_len[256];
} Nv12JpegCtx;

static void nv12_jpeg_build_huff(const uint8_t bits[16], const uint8_t* vals,
                                 uint16_t* codes, uint8_t* lens, size_t table_sz) {
    memset(codes, 0, table_sz * sizeof(uint16_t));
    memset(lens, 0, table_sz);
    uint32_t code = 0;
    size_t k = 0;
    for (uint8_t len = 1; len <= 16; len++) {
        for (uint8_t i = 0; i < bits[len - 1]; i++) {
            uint8_t sym = vals[k++];
            if (sym < table_sz) {
                codes[sym] = (uint16_t)code;
                lens[sym]  = len;
            }
            code++;
        }
        code <<= 1;
    }
}

static void nv12_jpeg_init(Nv12JpegCtx* ctx, int quality) {
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    int scale = (quality < 50) ? (5000 / quality) : (200 - quality * 2);

    static const double kAanScale[8] = {
        1.0,
        1.3870398453221475,
        1.3065629648763766,
        1.1758756024193588,
        1.0,
        0.7856949583871022,
        0.5411961001461970,
        0.2758993792829431
    };

    uint8_t ql_nat[64], qc_nat[64];
    for (int i = 0; i < 64; i++) {
        int yl = (kJpegStdLumaQ[i] * scale + 50) / 100;
        int yc = (kJpegStdChromaQ[i] * scale + 50) / 100;
        if (yl < 1) yl = 1;
        if (yl > 255) yl = 255;
        if (yc < 1) yc = 1;
        if (yc > 255) yc = 255;
        ql_nat[i] = (uint8_t)yl;
        qc_nat[i] = (uint8_t)yc;
        int r = i >> 3, c = i & 7;
        double denom_l = 8.0 * kAanScale[r] * kAanScale[c] * (double)yl;
        double denom_c = 8.0 * kAanScale[r] * kAanScale[c] * (double)yc;
        /* Fold Limited-Range (Y 16..235, UV 16..240) -> Full-Range (0..255) into DCT reciprocals (zero per-pixel CPU cost) */
        ctx->q_luma_rcp[i]   = (int32_t)((32768.0 * (255.0 / 219.0)) / denom_l + 0.5);
        ctx->q_chroma_rcp[i] = (int32_t)((32768.0 * (255.0 / 224.0)) / denom_c + 0.5);
    }
    for (int i = 0; i < 64; i++) {
        ctx->q_luma[i]   = ql_nat[kJpegZigZag[i]];
        ctx->q_chroma[i] = qc_nat[kJpegZigZag[i]];
    }

    nv12_jpeg_build_huff(kDcLumaBits,   kDcLumaVals,   ctx->dc_luma_code,   ctx->dc_luma_len,   12);
    nv12_jpeg_build_huff(kDcChromaBits, kDcChromaVals, ctx->dc_chroma_code, ctx->dc_chroma_len, 12);
    nv12_jpeg_build_huff(kAcLumaBits,   kAcLumaVals,   ctx->ac_luma_code,   ctx->ac_luma_len,   256);
    nv12_jpeg_build_huff(kAcChromaBits, kAcChromaVals, ctx->ac_chroma_code, ctx->ac_chroma_len, 256);
}

typedef struct {
    uint8_t* out;
    size_t   pos;
    size_t   cap;
    uint64_t bitbuf;
    int      bitcnt;
    int      overflow;
} Nv12BitWriter;

static inline void bw_put_u8(Nv12BitWriter* bw, uint8_t b) {
    if (bw->pos < bw->cap) bw->out[bw->pos++] = b;
    else bw->overflow = 1;
}

static inline void bw_put_u16be(Nv12BitWriter* bw, uint16_t v) {
    bw_put_u8(bw, (uint8_t)(v >> 8));
    bw_put_u8(bw, (uint8_t)(v & 0xff));
}

static inline void bw_put_bits(Nv12BitWriter* bw, uint32_t code, int nbits) {
    bw->bitbuf = (bw->bitbuf << nbits) | (uint64_t)code;
    bw->bitcnt += nbits;
    if (bw->bitcnt >= 32) {
        if (bw->pos + 12 <= bw->cap) {
            uint8_t* p = bw->out + bw->pos;
            while (bw->bitcnt >= 8) {
                bw->bitcnt -= 8;
                uint8_t b = (uint8_t)((bw->bitbuf >> bw->bitcnt) & 0xffu);
                *p++ = b;
                if (b == 0xffu) *p++ = 0x00u;
            }
            bw->pos = (size_t)(p - bw->out);
        } else {
            while (bw->bitcnt >= 8) {
                bw->bitcnt -= 8;
                uint8_t b = (uint8_t)((bw->bitbuf >> bw->bitcnt) & 0xffu);
                bw_put_u8(bw, b);
                if (b == 0xffu) bw_put_u8(bw, 0x00u);
            }
        }
    }
}

static inline void bw_flush_bits(Nv12BitWriter* bw) {
    while (bw->bitcnt >= 8) {
        bw->bitcnt -= 8;
        uint8_t b = (uint8_t)((bw->bitbuf >> bw->bitcnt) & 0xffu);
        bw_put_u8(bw, b);
        if (b == 0xffu) bw_put_u8(bw, 0x00u);
    }
    if (bw->bitcnt > 0) {
        int pad = 8 - bw->bitcnt;
        bw->bitbuf = (bw->bitbuf << pad) | (uint64_t)((1u << pad) - 1u);
        bw->bitcnt = 0;
        uint8_t b = (uint8_t)(bw->bitbuf & 0xffu);
        bw_put_u8(bw, b);
        if (b == 0xffu) bw_put_u8(bw, 0x00u);
    }
}

static inline int nv12_bitlen(int v) {
    return (v == 0) ? 0 : (32 - __builtin_clz((unsigned int)v));
}

#define AAN_MUL(x, c) (((x) * (c) + 2048) >> 12)

#if NV12_JPEG_USE_NEON
// 16-bit NEON AAN FDCT (Q15 fixed-point via vqrdmulhq_s16).
// For 8-bit centered pixels in [-128..129], worst-case Pass 1 output is <= 1297 and
// worst-case Pass 2 intermediate/output is <= 13041 (< 32767 int16_t max, >2.5x headroom).
static inline int16x8_t neon_aan_mul16(int16x8_t x, int16_t c_q15) {
    return vqrdmulhq_s16(x, vdupq_n_s16(c_q15));
}

static inline void neon_aan_1d_8(int16x8_t* r0, int16x8_t* r1, int16x8_t* r2, int16x8_t* r3,
                                 int16x8_t* r4, int16x8_t* r5, int16x8_t* r6, int16x8_t* r7) {
    int16x8_t t0 = vaddq_s16(*r0, *r7);
    int16x8_t t7 = vsubq_s16(*r0, *r7);
    int16x8_t t1 = vaddq_s16(*r1, *r6);
    int16x8_t t6 = vsubq_s16(*r1, *r6);
    int16x8_t t2 = vaddq_s16(*r2, *r5);
    int16x8_t t5 = vsubq_s16(*r2, *r5);
    int16x8_t t3 = vaddq_s16(*r3, *r4);
    int16x8_t t4 = vsubq_s16(*r3, *r4);

    int16x8_t t10 = vaddq_s16(t0, t3);
    int16x8_t t13 = vsubq_s16(t0, t3);
    int16x8_t t11 = vaddq_s16(t1, t2);
    int16x8_t t12 = vsubq_s16(t1, t2);

    *r0 = vaddq_s16(t10, t11);
    *r4 = vsubq_s16(t10, t11);

    // c1 = 0.707106781 -> 23170 / 32768
    int16x8_t z1 = neon_aan_mul16(vaddq_s16(t12, t13), 23170);
    *r2 = vaddq_s16(t13, z1);
    *r6 = vsubq_s16(t13, z1);

    int16x8_t s10 = vaddq_s16(t4, t5);
    int16x8_t s11 = vaddq_s16(t5, t6);
    int16x8_t s12 = vaddq_s16(t6, t7);

    // c2 = 0.382683432 -> 12540 / 32768
    // c3 = 0.541196100 -> 17734 / 32768
    // c4 = 1.306562965 -> 1 + 10045 / 32768
    int16x8_t z5 = neon_aan_mul16(vsubq_s16(s10, s12), 12540);
    int16x8_t z2 = vaddq_s16(neon_aan_mul16(s10, 17734), z5);
    int16x8_t z4 = vaddq_s16(vaddq_s16(s12, neon_aan_mul16(s12, 10045)), z5);
    int16x8_t z3 = neon_aan_mul16(s11, 23170);

    int16x8_t z11 = vaddq_s16(t7, z3);
    int16x8_t z13 = vsubq_s16(t7, z3);

    *r5 = vaddq_s16(z13, z2);
    *r3 = vsubq_s16(z13, z2);
    *r1 = vaddq_s16(z11, z4);
    *r7 = vsubq_s16(z11, z4);
}

static inline void neon_transpose_8x8_s16(int16x8_t* r0, int16x8_t* r1, int16x8_t* r2, int16x8_t* r3,
                                          int16x8_t* r4, int16x8_t* r5, int16x8_t* r6, int16x8_t* r7) {
    int16x8x2_t t01 = vtrnq_s16(*r0, *r1);
    int16x8x2_t t23 = vtrnq_s16(*r2, *r3);
    int16x8x2_t t45 = vtrnq_s16(*r4, *r5);
    int16x8x2_t t67 = vtrnq_s16(*r6, *r7);

    int32x4x2_t u0 = vtrnq_s32(vreinterpretq_s32_s16(t01.val[0]), vreinterpretq_s32_s16(t23.val[0]));
    int32x4x2_t u1 = vtrnq_s32(vreinterpretq_s32_s16(t01.val[1]), vreinterpretq_s32_s16(t23.val[1]));
    int32x4x2_t u2 = vtrnq_s32(vreinterpretq_s32_s16(t45.val[0]), vreinterpretq_s32_s16(t67.val[0]));
    int32x4x2_t u3 = vtrnq_s32(vreinterpretq_s32_s16(t45.val[1]), vreinterpretq_s32_s16(t67.val[1]));

    int16x8_t u0_0 = vreinterpretq_s16_s32(u0.val[0]);
    int16x8_t u0_1 = vreinterpretq_s16_s32(u0.val[1]);
    int16x8_t u1_0 = vreinterpretq_s16_s32(u1.val[0]);
    int16x8_t u1_1 = vreinterpretq_s16_s32(u1.val[1]);
    int16x8_t u2_0 = vreinterpretq_s16_s32(u2.val[0]);
    int16x8_t u2_1 = vreinterpretq_s16_s32(u2.val[1]);
    int16x8_t u3_0 = vreinterpretq_s16_s32(u3.val[0]);
    int16x8_t u3_1 = vreinterpretq_s16_s32(u3.val[1]);

    *r0 = vcombine_s16(vget_low_s16(u0_0),  vget_low_s16(u2_0));
    *r1 = vcombine_s16(vget_low_s16(u1_0),  vget_low_s16(u3_0));
    *r2 = vcombine_s16(vget_low_s16(u0_1),  vget_low_s16(u2_1));
    *r3 = vcombine_s16(vget_low_s16(u1_1),  vget_low_s16(u3_1));
    *r4 = vcombine_s16(vget_high_s16(u0_0), vget_high_s16(u2_0));
    *r5 = vcombine_s16(vget_high_s16(u1_0), vget_high_s16(u3_0));
    *r6 = vcombine_s16(vget_high_s16(u0_1), vget_high_s16(u2_1));
    *r7 = vcombine_s16(vget_high_s16(u1_1), vget_high_s16(u3_1));
}

static inline int32x4_t neon_quant4_2x(int32x4_t v, int32x4_t rcp) {
    uint32x4_t neg = vcltq_s32(v, vdupq_n_s32(0));
    int32x4_t mag  = vabsq_s32(v);
    int32x4_t qv   = vshrq_n_s32(vaddq_s32(vmulq_s32(mag, rcp), vdupq_n_s32(32768)), 16);
    return vbslq_s32(neg, vnegq_s32(qv), qv);
}

static void nv12_fdct_quant_8x8(const int16_t b[64], const int32_t q_rcp[64], int32_t q[64]) {
    // 2x prescale (<< 1) adds 1 extra fractional bit through both 1D AAN passes.
    // Exact global supremum across all 8-bit centered blocks in [-128..129] is 25981.23 (< 32767).
    int16x8_t r[8];
    for (int i = 0; i < 8; i++) {
        r[i] = vshlq_n_s16(vld1q_s16(&b[i * 8]), 1);
    }

    neon_aan_1d_8(&r[0], &r[1], &r[2], &r[3], &r[4], &r[5], &r[6], &r[7]);
    neon_transpose_8x8_s16(&r[0], &r[1], &r[2], &r[3], &r[4], &r[5], &r[6], &r[7]);

    neon_aan_1d_8(&r[0], &r[1], &r[2], &r[3], &r[4], &r[5], &r[6], &r[7]);
    neon_transpose_8x8_s16(&r[0], &r[1], &r[2], &r[3], &r[4], &r[5], &r[6], &r[7]);

    for (int i = 0; i < 8; i++) {
        int32x4_t lo = vmovl_s16(vget_low_s16(r[i]));
        int32x4_t hi = vmovl_s16(vget_high_s16(r[i]));
        vst1q_s32(&q[i * 8 + 0], neon_quant4_2x(lo, vld1q_s32(&q_rcp[i * 8 + 0])));
        vst1q_s32(&q[i * 8 + 4], neon_quant4_2x(hi, vld1q_s32(&q_rcp[i * 8 + 4])));
    }
}
#else
static void nv12_fdct_quant_8x8(const int16_t b_in[64], const int32_t q_rcp[64], int32_t q[64]) {
    int32_t b[64];
    for (int i = 0; i < 64; i++) b[i] = (int32_t)b_in[i];
    for (int i = 0; i < 64; i += 8) {
        int32_t t0 = b[i+0] + b[i+7], t7 = b[i+0] - b[i+7];
        int32_t t1 = b[i+1] + b[i+6], t6 = b[i+1] - b[i+6];
        int32_t t2 = b[i+2] + b[i+5], t5 = b[i+2] - b[i+5];
        int32_t t3 = b[i+3] + b[i+4], t4 = b[i+3] - b[i+4];
        int32_t t10 = t0 + t3, t13 = t0 - t3;
        int32_t t11 = t1 + t2, t12 = t1 - t2;
        b[i+0] = t10 + t11; b[i+4] = t10 - t11;
        int32_t z1 = AAN_MUL(t12 + t13, 2896);
        b[i+2] = t13 + z1; b[i+6] = t13 - z1;
        int32_t s10 = t4 + t5, s11 = t5 + t6, s12 = t6 + t7;
        int32_t z5 = AAN_MUL(s10 - s12, 1567);
        int32_t z2 = AAN_MUL(s10, 2217) + z5;
        int32_t z4 = AAN_MUL(s12, 5352) + z5;
        int32_t z3 = AAN_MUL(s11, 2896);
        int32_t z11 = t7 + z3, z13 = t7 - z3;
        b[i+5] = z13 + z2; b[i+3] = z13 - z2;
        b[i+1] = z11 + z4; b[i+7] = z11 - z4;
    }
    for (int i = 0; i < 8; i++) {
        int32_t t0 = b[i+0]  + b[i+56], t7 = b[i+0]  - b[i+56];
        int32_t t1 = b[i+8]  + b[i+48], t6 = b[i+8]  - b[i+48];
        int32_t t2 = b[i+16] + b[i+40], t5 = b[i+16] - b[i+40];
        int32_t t3 = b[i+24] + b[i+32], t4 = b[i+24] - b[i+32];
        int32_t t10 = t0 + t3, t13 = t0 - t3;
        int32_t t11 = t1 + t2, t12 = t1 - t2;
        b[i+0]  = t10 + t11; b[i+32] = t10 - t11;
        int32_t z1 = AAN_MUL(t12 + t13, 2896);
        b[i+16] = t13 + z1; b[i+48] = t13 - z1;
        int32_t s10 = t4 + t5, s11 = t5 + t6, s12 = t6 + t7;
        int32_t z5 = AAN_MUL(s10 - s12, 1567);
        int32_t z2 = AAN_MUL(s10, 2217) + z5;
        int32_t z4 = AAN_MUL(s12, 5352) + z5;
        int32_t z3 = AAN_MUL(s11, 2896);
        int32_t z11 = t7 + z3, z13 = t7 - z3;
        b[i+40] = z13 + z2; b[i+24] = z13 - z2;
        b[i+8]  = z11 + z4; b[i+56] = z11 - z4;
    }
    for (int i = 0; i < 64; i++) {
        int32_t v = b[i];
        int32_t mag = (v < 0) ? -v : v;
        int32_t qv = (mag * q_rcp[i] + 16384) >> 15;
        q[i] = (v < 0) ? -qv : qv;
    }
}
#endif

static void nv12_encode_block(Nv12BitWriter* bw, const int16_t blk[64], const int32_t q_rcp[64],
                              const uint16_t* dc_code, const uint8_t* dc_len,
                              const uint16_t* ac_code, const uint8_t* ac_len,
                              int32_t* prev_dc) {
    int32_t q[64] __attribute__((aligned(16)));
    nv12_fdct_quant_8x8(blk, q_rcp, q);

    int32_t prev = *prev_dc;
    int32_t diff = q[0] - prev;
    if (diff > 2047) diff = 2047;
    else if (diff < -2047) diff = -2047;
    *prev_dc = prev + diff;
    if (diff == 0) {
        bw_put_bits(bw, dc_code[0], dc_len[0]);
    } else {
        int32_t ad = (diff < 0) ? -diff : diff;
        int s = nv12_bitlen(ad);
        bw_put_bits(bw, dc_code[s], dc_len[s]);
        uint32_t bits = (diff < 0) ? (uint32_t)(diff + ((1 << s) - 1)) : (uint32_t)diff;
        bw_put_bits(bw, bits & ((1u << s) - 1u), s);
    }

    int last_nz = 63;
    while (last_nz > 0 && q[kJpegZigZag[last_nz]] == 0) last_nz--;

    int run = 0;
    for (int i = 1; i <= last_nz; i++) {
        int32_t v = q[kJpegZigZag[i]];
        if (v == 0) {
            run++;
            if (run == 16) {
                bw_put_bits(bw, ac_code[0xf0], ac_len[0xf0]);
                run = 0;
            }
        } else {
            if (v > 1023) v = 1023;
            else if (v < -1023) v = -1023;
            int32_t av = (v < 0) ? -v : v;
            int s = nv12_bitlen(av);
            uint8_t sym = (uint8_t)((run << 4) | s);
            bw_put_bits(bw, ac_code[sym], ac_len[sym]);
            uint32_t bits = (v < 0) ? (uint32_t)(v + ((1 << s) - 1)) : (uint32_t)v;
            bw_put_bits(bw, bits & ((1u << s) - 1u), s);
            run = 0;
        }
    }
    if (last_nz < 63) {
        bw_put_bits(bw, ac_code[0x00], ac_len[0x00]);
    }
}

static void nv12_write_dqt(Nv12BitWriter* bw, uint8_t id, const uint8_t qt[64]) {
    bw_put_u16be(bw, 0xffdb);
    bw_put_u16be(bw, 67);
    bw_put_u8(bw, id);
    for (int i = 0; i < 64; i++) bw_put_u8(bw, qt[i]);
}

static void nv12_write_dht(Nv12BitWriter* bw, uint8_t tc_th, const uint8_t bits[16], const uint8_t* vals, size_t nvals) {
    bw_put_u16be(bw, 0xffc4);
    bw_put_u16be(bw, (uint16_t)(19 + nvals));
    bw_put_u8(bw, tc_th);
    for (int i = 0; i < 16; i++) bw_put_u8(bw, bits[i]);
    for (size_t i = 0; i < nvals; i++) bw_put_u8(bw, vals[i]);
}

// Write JPEG header (SOI..SOS), optionally including DRI marker if restart_interval_mcus > 0.
static size_t nv12_jpeg_write_header(const Nv12JpegCtx* ctx, uint32_t width, uint32_t height,
                                     uint16_t restart_interval_mcus, uint8_t* out_buf, size_t out_cap) {
    Nv12BitWriter bw = { out_buf, 0, out_cap, 0, 0, 0 };

    bw_put_u16be(&bw, 0xffd8); // SOI
    bw_put_u16be(&bw, 0xffe0); // APP0 JFIF
    bw_put_u16be(&bw, 16);
    bw_put_u8(&bw, 'J'); bw_put_u8(&bw, 'F'); bw_put_u8(&bw, 'I'); bw_put_u8(&bw, 'F'); bw_put_u8(&bw, 0);
    bw_put_u16be(&bw, 0x0101);
    bw_put_u8(&bw, 0); bw_put_u16be(&bw, 1); bw_put_u16be(&bw, 1);
    bw_put_u8(&bw, 0); bw_put_u8(&bw, 0);

    nv12_write_dqt(&bw, 0, ctx->q_luma);
    nv12_write_dqt(&bw, 1, ctx->q_chroma);

    bw_put_u16be(&bw, 0xffc0); // SOF0
    bw_put_u16be(&bw, 17);
    bw_put_u8(&bw, 8);
    bw_put_u16be(&bw, (uint16_t)height);
    bw_put_u16be(&bw, (uint16_t)width);
    bw_put_u8(&bw, 3);
    bw_put_u8(&bw, 1); bw_put_u8(&bw, 0x22); bw_put_u8(&bw, 0);
    bw_put_u8(&bw, 2); bw_put_u8(&bw, 0x11); bw_put_u8(&bw, 1);
    bw_put_u8(&bw, 3); bw_put_u8(&bw, 0x11); bw_put_u8(&bw, 1);

    if (restart_interval_mcus > 0) {
        bw_put_u16be(&bw, 0xffdd); // DRI
        bw_put_u16be(&bw, 4);
        bw_put_u16be(&bw, restart_interval_mcus);
    }

    nv12_write_dht(&bw, 0x00, kDcLumaBits,   kDcLumaVals,   12);
    nv12_write_dht(&bw, 0x10, kAcLumaBits,   kAcLumaVals,   162);
    nv12_write_dht(&bw, 0x01, kDcChromaBits, kDcChromaVals, 12);
    nv12_write_dht(&bw, 0x11, kAcChromaBits, kAcChromaVals, 162);

    bw_put_u16be(&bw, 0xffda); // SOS
    bw_put_u16be(&bw, 12);
    bw_put_u8(&bw, 3);
    bw_put_u8(&bw, 1); bw_put_u8(&bw, 0x00);
    bw_put_u8(&bw, 2); bw_put_u8(&bw, 0x11);
    bw_put_u8(&bw, 3); bw_put_u8(&bw, 0x11);
    bw_put_u8(&bw, 0); bw_put_u8(&bw, 63); bw_put_u8(&bw, 0);

    return bw.overflow ? 0 : bw.pos;
}

// Encode a horizontal band of MCU rows [mcu_row_start, mcu_row_end).
// If rst_marker_idx >= 0 (0..7), appends byte-aligned padding + 0xFFD0..0xFFD7;
// if rst_marker_idx < 0 (last band), appends byte-aligned padding + 0xFFD9 (EOI).
static size_t nv12_jpeg_encode_band(const Nv12JpegCtx* ctx,
                                    const uint8_t* y_plane, uint32_t y_stride,
                                    const uint8_t* uv_plane, uint32_t uv_stride,
                                    uint32_t width, uint32_t height,
                                    uint32_t mcu_row_start, uint32_t mcu_row_end,
                                    int rst_marker_idx,
                                    uint8_t* out_buf, size_t out_cap) {
    Nv12BitWriter bw = { out_buf, 0, out_cap, 0, 0, 0 };
    int32_t prev_y = 0, prev_u = 0, prev_v = 0;
    int16_t blk_y[64] __attribute__((aligned(16)));
    int16_t blk_u[64] __attribute__((aligned(16)));
    int16_t blk_v[64] __attribute__((aligned(16)));
    uint32_t uv_h = height >> 1;

    for (uint32_t mr = mcu_row_start; mr < mcu_row_end; mr++) {
        uint32_t mcu_y = mr * 16u;
        for (uint32_t mcu_x = 0; mcu_x < width; mcu_x += 16u) {
            for (uint32_t by = 0; by < 2u; by++) {
                for (uint32_t bx = 0; bx < 2u; bx++) {
                    uint32_t y0 = mcu_y + by * 8u;
                    uint32_t x0 = mcu_x + bx * 8u;
                    if (y0 + 8u <= height && x0 + 8u <= width) {
                        const uint8_t* row = y_plane + (size_t)y0 * y_stride + x0;
                        for (uint32_t r = 0; r < 8u; r++) {
#if NV12_JPEG_USE_NEON
                            uint8x8_t p8 = vld1_u8(row);
                            int16x8_t p16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(p8)), vdupq_n_s16(126));
                            vst1q_s16(&blk_y[r * 8], p16);
#else
                            int16_t* dst = &blk_y[r * 8];
                            for (uint32_t c = 0; c < 8u; c++) dst[c] = (int16_t)((int32_t)row[c] - 126);
#endif
                            row += y_stride;
                        }
                    } else {
                        for (uint32_t r = 0; r < 8u; r++) {
                            uint32_t yy = (y0 + r < height) ? (y0 + r) : (height - 1u);
                            int16_t* dst = &blk_y[r * 8];
                            for (uint32_t c = 0; c < 8u; c++) {
                                uint32_t xx = (x0 + c < width) ? (x0 + c) : (width - 1u);
                                dst[c] = (int16_t)((int32_t)y_plane[(size_t)yy * y_stride + xx] - 126);
                            }
                        }
                    }
                    nv12_encode_block(&bw, blk_y, ctx->q_luma_rcp,
                                      ctx->dc_luma_code, ctx->dc_luma_len,
                                      ctx->ac_luma_code, ctx->ac_luma_len, &prev_y);
                }
            }

            uint32_t cy0 = mcu_y >> 1;
            uint32_t cx0 = mcu_x;
            if (cy0 + 8u <= uv_h && cx0 + 16u <= width) {
                const uint8_t* uvr = uv_plane + (size_t)cy0 * uv_stride + cx0;
                for (uint32_t r = 0; r < 8u; r++) {
#if NV12_JPEG_USE_NEON
                    uint8x8x2_t uv8 = vld2_u8(uvr);
                    int16x8_t u16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uv8.val[0])), vdupq_n_s16(128));
                    int16x8_t v16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uv8.val[1])), vdupq_n_s16(128));
                    vst1q_s16(&blk_u[r * 8], u16);
                    vst1q_s16(&blk_v[r * 8], v16);
#else
                    int16_t* du = &blk_u[r * 8];
                    int16_t* dv = &blk_v[r * 8];
                    for (uint32_t c = 0; c < 8u; c++) {
                        du[c] = (int16_t)((int32_t)uvr[c * 2 + 0] - 128);
                        dv[c] = (int16_t)((int32_t)uvr[c * 2 + 1] - 128);
                    }
#endif
                    uvr += uv_stride;
                }
            } else {
                for (uint32_t r = 0; r < 8u; r++) {
                    uint32_t cy = (cy0 + r < uv_h) ? (cy0 + r) : (uv_h - 1u);
                    int16_t* du = &blk_u[r * 8];
                    int16_t* dv = &blk_v[r * 8];
                    for (uint32_t c = 0; c < 8u; c++) {
                        uint32_t xx = (cx0 + c * 2u < width) ? (cx0 + c * 2u) : (width - 2u);
                        du[c] = (int16_t)((int32_t)uv_plane[(size_t)cy * uv_stride + xx + 0] - 128);
                        dv[c] = (int16_t)((int32_t)uv_plane[(size_t)cy * uv_stride + xx + 1] - 128);
                    }
                }
            }
            nv12_encode_block(&bw, blk_u, ctx->q_chroma_rcp,
                              ctx->dc_chroma_code, ctx->dc_chroma_len,
                              ctx->ac_chroma_code, ctx->ac_chroma_len, &prev_u);
            nv12_encode_block(&bw, blk_v, ctx->q_chroma_rcp,
                              ctx->dc_chroma_code, ctx->dc_chroma_len,
                              ctx->ac_chroma_code, ctx->ac_chroma_len, &prev_v);
        }
    }

    bw_flush_bits(&bw);
    if (rst_marker_idx >= 0) {
        bw_put_u16be(&bw, (uint16_t)(0xffd0u + (uint16_t)(rst_marker_idx & 7)));
    } else {
        bw_put_u16be(&bw, 0xffd9u); // EOI
    }
    return bw.overflow ? 0 : bw.pos;
}
