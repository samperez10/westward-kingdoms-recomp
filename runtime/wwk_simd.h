#pragma once
/* Packed integer / single-precision helpers used by lifted Westward Kingdoms code.
 *
 * All helpers are static inline (with ARM64 NEON fast paths when __ARM_NEON is
 * available) so lifted MMX/SSE/3DNow hot paths compile down to single vector
 * instructions with zero call overhead.
 */
#include <stdint.h>
#include <string.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define WWK_HAVE_NEON 1
#else
#define WWK_HAVE_NEON 0
#endif

static inline int simd_shift_count(const void* s) {
    uint64_t v = 0;
    memcpy(&v, s, 8);
    return (v >= 64u) ? 64 : (int)v;
}

static inline void simd_pand(void* d, const void* s, int w) {
#if WWK_HAVE_NEON
    if (w == 8) {
        uint8x8_t a = vld1_u8((const uint8_t*)d);
        uint8x8_t b = vld1_u8((const uint8_t*)s);
        vst1_u8((uint8_t*)d, vand_u8(a, b));
        return;
    } else if (w == 16) {
        uint8x16_t a = vld1q_u8((const uint8_t*)d);
        uint8x16_t b = vld1q_u8((const uint8_t*)s);
        vst1q_u8((uint8_t*)d, vandq_u8(a, b));
        return;
    }
#endif
    uint8_t* a = (uint8_t*)d;
    const uint8_t* b = (const uint8_t*)s;
    for (int i = 0; i < w; i++) a[i] &= b[i];
}

static inline void simd_pandn(void* d, const void* s, int w) {
#if WWK_HAVE_NEON
    if (w == 8) {
        uint8x8_t a = vld1_u8((const uint8_t*)d);
        uint8x8_t b = vld1_u8((const uint8_t*)s);
        vst1_u8((uint8_t*)d, vbic_u8(b, a)); /* (~a) & b */
        return;
    } else if (w == 16) {
        uint8x16_t a = vld1q_u8((const uint8_t*)d);
        uint8x16_t b = vld1q_u8((const uint8_t*)s);
        vst1q_u8((uint8_t*)d, vbicq_u8(b, a));
        return;
    }
#endif
    uint8_t* a = (uint8_t*)d;
    const uint8_t* b = (const uint8_t*)s;
    for (int i = 0; i < w; i++) a[i] = (uint8_t)(~a[i] & b[i]);
}

static inline void simd_por(void* d, const void* s, int w) {
#if WWK_HAVE_NEON
    if (w == 8) {
        uint8x8_t a = vld1_u8((const uint8_t*)d);
        uint8x8_t b = vld1_u8((const uint8_t*)s);
        vst1_u8((uint8_t*)d, vorr_u8(a, b));
        return;
    } else if (w == 16) {
        uint8x16_t a = vld1q_u8((const uint8_t*)d);
        uint8x16_t b = vld1q_u8((const uint8_t*)s);
        vst1q_u8((uint8_t*)d, vorrq_u8(a, b));
        return;
    }
#endif
    uint8_t* a = (uint8_t*)d;
    const uint8_t* b = (const uint8_t*)s;
    for (int i = 0; i < w; i++) a[i] |= b[i];
}

static inline void simd_pxor(void* d, const void* s, int w) {
#if WWK_HAVE_NEON
    if (w == 8) {
        uint8x8_t a = vld1_u8((const uint8_t*)d);
        uint8x8_t b = vld1_u8((const uint8_t*)s);
        vst1_u8((uint8_t*)d, veor_u8(a, b));
        return;
    } else if (w == 16) {
        uint8x16_t a = vld1q_u8((const uint8_t*)d);
        uint8x16_t b = vld1q_u8((const uint8_t*)s);
        vst1q_u8((uint8_t*)d, veorq_u8(a, b));
        return;
    }
#endif
    uint8_t* a = (uint8_t*)d;
    const uint8_t* b = (const uint8_t*)s;
    for (int i = 0; i < w; i++) a[i] ^= b[i];
}

static inline void simd_paddb(void* d, const void* s, int w) {
#if WWK_HAVE_NEON
    if (w == 8) {
        vst1_u8((uint8_t*)d, vadd_u8(vld1_u8((const uint8_t*)d), vld1_u8((const uint8_t*)s)));
        return;
    } else if (w == 16) {
        vst1q_u8((uint8_t*)d, vaddq_u8(vld1q_u8((const uint8_t*)d), vld1q_u8((const uint8_t*)s)));
        return;
    }
#endif
    uint8_t* a = (uint8_t*)d;
    const uint8_t* b = (const uint8_t*)s;
    for (int i = 0; i < w; i++) a[i] = (uint8_t)(a[i] + b[i]);
}

static inline void simd_psubb(void* d, const void* s, int w) {
#if WWK_HAVE_NEON
    if (w == 8) {
        vst1_u8((uint8_t*)d, vsub_u8(vld1_u8((const uint8_t*)d), vld1_u8((const uint8_t*)s)));
        return;
    } else if (w == 16) {
        vst1q_u8((uint8_t*)d, vsubq_u8(vld1q_u8((const uint8_t*)d), vld1q_u8((const uint8_t*)s)));
        return;
    }
#endif
    uint8_t* a = (uint8_t*)d;
    const uint8_t* b = (const uint8_t*)s;
    for (int i = 0; i < w; i++) a[i] = (uint8_t)(a[i] - b[i]);
}

static inline void simd_paddw(void* d, const void* s, int w) {
    uint16_t a[8], b[8];
    memcpy(a, d, (size_t)w);
    memcpy(b, s, (size_t)w);
    int n = w / 2;
    for (int i = 0; i < n; i++) a[i] = (uint16_t)(a[i] + b[i]);
    memcpy(d, a, (size_t)w);
}

static inline void simd_psubw(void* d, const void* s, int w) {
    uint16_t a[8], b[8];
    memcpy(a, d, (size_t)w);
    memcpy(b, s, (size_t)w);
    int n = w / 2;
    for (int i = 0; i < n; i++) a[i] = (uint16_t)(a[i] - b[i]);
    memcpy(d, a, (size_t)w);
}

static inline void simd_paddd(void* d, const void* s, int w) {
    uint32_t a[4], b[4];
    memcpy(a, d, (size_t)w);
    memcpy(b, s, (size_t)w);
    int n = w / 4;
    for (int i = 0; i < n; i++) a[i] += b[i];
    memcpy(d, a, (size_t)w);
}

static inline void simd_psubd(void* d, const void* s, int w) {
    uint32_t a[4], b[4];
    memcpy(a, d, (size_t)w);
    memcpy(b, s, (size_t)w);
    int n = w / 4;
    for (int i = 0; i < n; i++) a[i] -= b[i];
    memcpy(d, a, (size_t)w);
}

static inline void simd_paddq(void* d, const void* s, int w) {
    uint64_t a[2], b[2];
    memcpy(a, d, (size_t)w);
    memcpy(b, s, (size_t)w);
    int n = w / 8;
    for (int i = 0; i < n; i++) a[i] += b[i];
    memcpy(d, a, (size_t)w);
}

static inline void simd_psubq(void* d, const void* s, int w) {
    uint64_t a[2], b[2];
    memcpy(a, d, (size_t)w);
    memcpy(b, s, (size_t)w);
    int n = w / 8;
    for (int i = 0; i < n; i++) a[i] -= b[i];
    memcpy(d, a, (size_t)w);
}

static inline void simd_pmullw(void* d, const void* s, int w) {
    uint16_t a[8], b[8];
    memcpy(a, d, (size_t)w);
    memcpy(b, s, (size_t)w);
    int n = w / 2;
    for (int i = 0; i < n; i++) a[i] = (uint16_t)(a[i] * b[i]);
    memcpy(d, a, (size_t)w);
}

static inline void simd_pmulhw(void* d, const void* s, int w) {
    int16_t a[8], b[8];
    memcpy(a, d, (size_t)w);
    memcpy(b, s, (size_t)w);
    int n = w / 2;
    for (int i = 0; i < n; i++) a[i] = (int16_t)(((int32_t)a[i] * b[i]) >> 16);
    memcpy(d, a, (size_t)w);
}

static inline void simd_pmaddwd(void* d, const void* s, int w) {
    int16_t a[8], b[8];
    int32_t out[4];
    memcpy(a, d, (size_t)w);
    memcpy(b, s, (size_t)w);
    int n = w / 4;
    for (int i = 0; i < n; i++) {
        out[i] = (int32_t)a[i * 2] * b[i * 2] + (int32_t)a[i * 2 + 1] * b[i * 2 + 1];
    }
    memcpy(d, out, (size_t)w);
}

static inline void simd_pcmpeqb(void* d, const void* s, int w) {
#if WWK_HAVE_NEON
    if (w == 8) {
        vst1_u8((uint8_t*)d, vceq_u8(vld1_u8((const uint8_t*)d), vld1_u8((const uint8_t*)s)));
        return;
    } else if (w == 16) {
        vst1q_u8((uint8_t*)d, vceqq_u8(vld1q_u8((const uint8_t*)d), vld1q_u8((const uint8_t*)s)));
        return;
    }
#endif
    uint8_t* a = (uint8_t*)d;
    const uint8_t* b = (const uint8_t*)s;
    for (int i = 0; i < w; i++) a[i] = (uint8_t)(a[i] == b[i] ? 0xFF : 0x00);
}

static inline void simd_pcmpgtw(void* d, const void* s, int w) {
    int16_t a[8], b[8];
    memcpy(a, d, (size_t)w);
    memcpy(b, s, (size_t)w);
    int n = w / 2;
    for (int i = 0; i < n; i++) a[i] = (int16_t)(a[i] > b[i] ? 0xFFFF : 0x0000);
    memcpy(d, a, (size_t)w);
}

static inline int16_t wwk_sat_i32_to_i16(int32_t v) {
    return (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
}

static inline uint8_t wwk_sat_i16_to_u8(int32_t v) {
    return (uint8_t)(v > 255 ? 255 : (v < 0 ? 0 : v));
}

static inline void simd_packssdw(void* d, const void* s, int w) {
    int32_t src[4], dst[4];
    memcpy(dst, d, (size_t)w);
    memcpy(src, s, (size_t)w);
    int n = w / 4;
    int16_t out[8];
    for (int i = 0; i < n; i++) out[i] = wwk_sat_i32_to_i16(dst[i]);
    for (int i = 0; i < n; i++) out[n + i] = wwk_sat_i32_to_i16(src[i]);
    memcpy(d, out, (size_t)w);
}

static inline void simd_packuswb(void* d, const void* s, int w) {
    int16_t src[8], dst[8];
    memcpy(dst, d, (size_t)w);
    memcpy(src, s, (size_t)w);
    int n = w / 2;
    uint8_t out[16];
    for (int i = 0; i < n; i++) out[i] = wwk_sat_i16_to_u8(dst[i]);
    for (int i = 0; i < n; i++) out[n + i] = wwk_sat_i16_to_u8(src[i]);
    memcpy(d, out, (size_t)w);
}

static inline void simd_unpack(void* d, const void* s, int w, int lane, int high) {
    uint8_t tmp[16];
    const uint8_t* a = (const uint8_t*)d;
    const uint8_t* b = (const uint8_t*)s;
    int n = w / lane;
    int half = n / 2;
    int base = high ? half : 0;
    for (int i = 0; i < half; i++) {
        memcpy(tmp + (2 * i) * lane, a + (base + i) * lane, (size_t)lane);
        memcpy(tmp + (2 * i + 1) * lane, b + (base + i) * lane, (size_t)lane);
    }
    memcpy(d, tmp, (size_t)w);
}

static inline void simd_psllw(void* d, int imm, int w) {
    if (imm >= 16) { memset(d, 0, (size_t)w); return; }
    uint16_t a[8]; memcpy(a, d, (size_t)w);
    int n = w / 2; for (int i = 0; i < n; i++) a[i] = (uint16_t)(a[i] << imm);
    memcpy(d, a, (size_t)w);
}

static inline void simd_pslld(void* d, int imm, int w) {
    if (imm >= 32) { memset(d, 0, (size_t)w); return; }
    uint32_t a[4]; memcpy(a, d, (size_t)w);
    int n = w / 4; for (int i = 0; i < n; i++) a[i] <<= imm;
    memcpy(d, a, (size_t)w);
}

static inline void simd_psllq(void* d, int imm, int w) {
    if (imm >= 64) { memset(d, 0, (size_t)w); return; }
    uint64_t a[2]; memcpy(a, d, (size_t)w);
    int n = w / 8; for (int i = 0; i < n; i++) a[i] <<= imm;
    memcpy(d, a, (size_t)w);
}

static inline void simd_psrlw(void* d, int imm, int w) {
    if (imm >= 16) { memset(d, 0, (size_t)w); return; }
    uint16_t a[8]; memcpy(a, d, (size_t)w);
    int n = w / 2; for (int i = 0; i < n; i++) a[i] = (uint16_t)(a[i] >> imm);
    memcpy(d, a, (size_t)w);
}

static inline void simd_psrld(void* d, int imm, int w) {
    if (imm >= 32) { memset(d, 0, (size_t)w); return; }
    uint32_t a[4]; memcpy(a, d, (size_t)w);
    int n = w / 4; for (int i = 0; i < n; i++) a[i] >>= imm;
    memcpy(d, a, (size_t)w);
}

static inline void simd_psrlq(void* d, int imm, int w) {
    if (imm >= 64) { memset(d, 0, (size_t)w); return; }
    uint64_t a[2]; memcpy(a, d, (size_t)w);
    int n = w / 8; for (int i = 0; i < n; i++) a[i] >>= imm;
    memcpy(d, a, (size_t)w);
}

static inline void simd_psraw(void* d, int imm, int w) {
    int16_t a[8]; memcpy(a, d, (size_t)w);
    int n = w / 2;
    if (imm >= 16) {
        for (int i = 0; i < n; i++) a[i] = (int16_t)(a[i] < 0 ? -1 : 0);
    } else {
        for (int i = 0; i < n; i++) a[i] = (int16_t)(a[i] >> imm);
    }
    memcpy(d, a, (size_t)w);
}

static inline void simd_psrad(void* d, int imm, int w) {
    int32_t a[4]; memcpy(a, d, (size_t)w);
    int n = w / 4;
    if (imm >= 32) {
        for (int i = 0; i < n; i++) a[i] = (a[i] < 0) ? -1 : 0;
    } else {
        for (int i = 0; i < n; i++) a[i] >>= imm;
    }
    memcpy(d, a, (size_t)w);
}

static inline void simd_addps(void* d, const void* s, int w) {
#if WWK_HAVE_NEON
    if (w == 16) {
        float32x4_t a = vreinterpretq_f32_u8(vld1q_u8((const uint8_t*)d));
        float32x4_t b = vreinterpretq_f32_u8(vld1q_u8((const uint8_t*)s));
        vst1q_u8((uint8_t*)d, vreinterpretq_u8_f32(vaddq_f32(a, b)));
        return;
    } else if (w == 8) {
        float32x2_t a = vreinterpret_f32_u8(vld1_u8((const uint8_t*)d));
        float32x2_t b = vreinterpret_f32_u8(vld1_u8((const uint8_t*)s));
        vst1_u8((uint8_t*)d, vreinterpret_u8_f32(vadd_f32(a, b)));
        return;
    }
#endif
    float a[4], b[4]; memcpy(a, d, (size_t)w); memcpy(b, s, (size_t)w);
    int n = w / 4; for (int i = 0; i < n; i++) a[i] += b[i];
    memcpy(d, a, (size_t)w);
}

static inline void simd_mulps(void* d, const void* s, int w) {
#if WWK_HAVE_NEON
    if (w == 16) {
        float32x4_t a = vreinterpretq_f32_u8(vld1q_u8((const uint8_t*)d));
        float32x4_t b = vreinterpretq_f32_u8(vld1q_u8((const uint8_t*)s));
        vst1q_u8((uint8_t*)d, vreinterpretq_u8_f32(vmulq_f32(a, b)));
        return;
    } else if (w == 8) {
        float32x2_t a = vreinterpret_f32_u8(vld1_u8((const uint8_t*)d));
        float32x2_t b = vreinterpret_f32_u8(vld1_u8((const uint8_t*)s));
        vst1_u8((uint8_t*)d, vreinterpret_u8_f32(vmul_f32(a, b)));
        return;
    }
#endif
    float a[4], b[4]; memcpy(a, d, (size_t)w); memcpy(b, s, (size_t)w);
    int n = w / 4; for (int i = 0; i < n; i++) a[i] *= b[i];
    memcpy(d, a, (size_t)w);
}

static inline void simd_shufps(void* d, const void* s, int imm) {
    float a[4], b[4], res[4];
    memcpy(a, d, 16);
    memcpy(b, s, 16);
    res[0] = a[imm & 3];
    res[1] = a[(imm >> 2) & 3];
    res[2] = b[(imm >> 4) & 3];
    res[3] = b[(imm >> 6) & 3];
    memcpy(d, res, 16);
}

static inline void simd_pfadd(void* d, const void* s, int w) { simd_addps(d, s, w); }
static inline void simd_pfmul(void* d, const void* s, int w) { simd_mulps(d, s, w); }

static inline void simd_movd(void* d, const void* s, int dw) {
    memcpy(d, s, 4);
    if (dw > 4) memset((uint8_t*)d + 4, 0, (size_t)(dw - 4));
}

static inline void simd_movq(void* d, const void* s, int dw) {
    memcpy(d, s, 8);
    if (dw > 8) memset((uint8_t*)d + 8, 0, (size_t)(dw - 8));
}

static inline void simd_movss(void* d, const void* s, int dw) {
    memcpy(d, s, 4);
    if (dw > 4) memset((uint8_t*)d + 4, 0, (size_t)(dw - 4));
}

static inline void simd_movups(void* d, const void* s, int dw) {
    memcpy(d, s, (size_t)dw);
}

static inline void simd_movlps(void* d, const void* s, int dw) {
    memcpy(d, s, 8);
    if (dw > 8) memset((uint8_t*)d + 8, 0, (size_t)(dw - 8));
}

static inline void simd_movhps(void* d, const void* s, int dw) {
    if (dw >= 16) {
        memcpy((uint8_t*)d + 8, s, 8);
    } else {
        memcpy(d, (const uint8_t*)s + 8, 8);
    }
}
