// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The NEON build of the rasterizer kernels: arm64, and 32-bit ARM built with NEON (chosen there only when the
// CPU reports NEON). ARMv7 has no vector float divide (vdivq_f32) and a reciprocal multiply is not bit-exact
// with the portable division, so the masked kernels and the mask block are arm64 only.
#include "raster/rkernels.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <type_traits>
#include <utility>

#include <cstring>

#if defined(LEYENDA_CPU_ARM64) || (defined(LEYENDA_CPU_ARM32) && defined(__ARM_NEON))
#include <arm_neon.h>
#define LEYENDA_RK_NEON 1
#endif

namespace leyenda::rk {

#if defined(LEYENDA_RK_NEON)
namespace {
#include "raster/rkernels_scalar.inc"

// Any lane set? AArch64 has a horizontal max; ARMv7 combines the two halves with a pairwise max.
inline uint32_t anyLane(uint32x4_t v) {
#if defined(LEYENDA_CPU_ARM64)
    return vmaxvq_u32(v);
#else
    const uint32x2_t m = vpmax_u32(vget_low_u32(v), vget_high_u32(v));
    return vget_lane_u32(vpmax_u32(m, m), 0);
#endif
}

// The low byte of each 32-bit lane replicated over the lane's 4 bytes (a 16-entry table lookup: AArch64
// has vqtbl1q_u8, ARMv7 two 8-byte vtbl2_u8 over the same 16-byte table).
inline uint8x16_t spreadLowByte(uint32x4_t ai, uint8x16_t spread) {
#if defined(LEYENDA_CPU_ARM64)
    return vqtbl1q_u8(vreinterpretq_u8_u32(ai), spread);
#else
    const uint8x16_t bytes = vreinterpretq_u8_u32(ai);
    const uint8x8x2_t table = {{vget_low_u8(bytes), vget_high_u8(bytes)}};
    return vcombine_u8(vtbl2_u8(table, vget_low_u8(spread)), vtbl2_u8(table, vget_high_u8(spread)));
#endif
}

// floor(x) for non-negative x (the even-odd winding formula only uses |sum|). AArch64 rounds down in one
// instruction; ARMv7 truncates and converts back, exact below 2^23 where floats are all integral.
inline float32x4_t floorNonNegative(float32x4_t x) {
#if defined(LEYENDA_CPU_ARM64)
    return vrndmq_f32(x);
#else
    const uint32x4_t large = vcgeq_f32(x, vdupq_n_f32(8388608.f));
    const float32x4_t trunc = vcvtq_f32_s32(vcvtq_s32_f32(x));
    return vbslq_f32(large, x, trunc);
#endif
}

// d = (d * (256 - ai) + c * ai + 128) >> 8 per colour channel as blendChannel, alpha forced opaque; every term
// fits 16 bits.
inline uint8x16_t blend4(uint8x16_t d, uint8x16_t c, uint8x16_t ai) {
    const uint16x8_t k256 = vdupq_n_u16(256);
    uint16x8_t ail = vmovl_u8(vget_low_u8(ai)), aih = vmovl_u8(vget_high_u8(ai));
    uint16x8_t lo = vmulq_u16(vmovl_u8(vget_low_u8(d)), vsubq_u16(k256, ail));
    uint16x8_t hi = vmulq_u16(vmovl_u8(vget_high_u8(d)), vsubq_u16(k256, aih));
    lo = vmlaq_u16(lo, vmovl_u8(vget_low_u8(c)), ail);
    hi = vmlaq_u16(hi, vmovl_u8(vget_high_u8(c)), aih);
    uint8x16_t r = vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8));  // rounded to the nearest
    // unchanged though painted (ai > 0, c != d): one level toward c (blendChannel)
    const uint8x16_t still = vandq_u8(vceqq_u8(r, d), vtstq_u8(ai, ai));
    r = vsubq_u8(r, vandq_u8(still, vcgtq_u8(c, d)));  // + 1
    r = vaddq_u8(r, vandq_u8(still, vcgtq_u8(d, c)));  // - 1
    return vorrq_u8(r, vreinterpretq_u8_u32(vdupq_n_u32(0xff000000u)));
}

// Replicates the low byte of each 32-bit lane over the lane's 4 bytes.
const uint8_t kSpread[16] = {0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 12, 12};

void spanOpaque(uint32_t* p, int n, uint32_t c, float a) {
    int x = 0;
    if (a < 0.996f) {
        const uint8_t ai = uint8_t(uint32_t(a * 256.f + 0.5f));
        const uint8x16_t cv = vreinterpretq_u8_u32(vdupq_n_u32(c)), av = vdupq_n_u8(ai);
        for (; x + 4 <= n; x += 4)
            vst1q_u32(p + x, vreinterpretq_u32_u8(blend4(vreinterpretq_u8_u32(vld1q_u32(p + x)), cv, av)));
    }
    spanOpaqueTail(p, x, n, c, a);
}

bool blockOpaque(uint32_t* p, const float* sums, bool eo, uint32_t c, float alpha) {
    const float32x4_t one = vdupq_n_f32(1.f), two = vdupq_n_f32(2.f), half = vdupq_n_f32(0.5f);
    const float32x4_t minCov = vdupq_n_f32(kMinCov), full = vdupq_n_f32(0.996f), al = vdupq_n_f32(alpha);
    const uint8x16_t cv8 = vreinterpretq_u8_u32(vdupq_n_u32(c));
    const uint32x4_t cOpaque = vdupq_n_u32(c | 0xff000000u);
    const uint8x16_t spread = vld1q_u8(kSpread);
    for (int i = 0; i < 16; i += 4) {
        float32x4_t a = vabsq_f32(vld1q_f32(sums + i));
        if (eo) {
            a = vsubq_f32(a, vmulq_f32(two, floorNonNegative(vmulq_f32(a, half))));
            a = vbslq_f32(vcgtq_f32(a, one), vsubq_f32(two, a), a);
        } else {
            a = vminq_f32(one, a);
        }
        const uint32x4_t paint = vcgtq_f32(a, minCov);
        if (anyLane(paint) == 0) continue;
        a = vmulq_f32(a, al);
        const uint32x4_t opaque = vcgeq_f32(a, full);
        const uint32x4_t ai = vcvtq_u32_f32(vaddq_f32(vmulq_f32(a, vdupq_n_f32(256.f)), half));
        const uint8x16_t ai8 = spreadLowByte(ai, spread);
        const uint32x4_t d = vld1q_u32(p + i);
        uint32x4_t r = vreinterpretq_u32_u8(blend4(vreinterpretq_u8_u32(d), cv8, ai8));
        r = vbslq_u32(opaque, cOpaque, r);
        vst1q_u32(p + i, vbslq_u32(paint, r, d));
    }
    return true;
}

#if defined(LEYENDA_CPU_ARM64)
void spanMasked(uint32_t* p, const uint8_t* m, int n, uint32_t c, float a) {
    int x = 0;
    const float32x4_t av = vdupq_n_f32(a), k255 = vdupq_n_f32(255.f), k256 = vdupq_n_f32(256.f);
    const float32x4_t half = vdupq_n_f32(0.5f), full = vdupq_n_f32(0.996f);
    const uint8x16_t cv8 = vreinterpretq_u8_u32(vdupq_n_u32(c));
    const uint32x4_t cOpaque = vdupq_n_u32(c | 0xff000000u);
    const uint8x16_t spread = vld1q_u8(kSpread);
    for (; x + 4 <= n; x += 4) {
        uint32_t m4;
        memcpy(&m4, m + x, 4);
        if (!m4) continue;
        if (m4 == 0xffffffffu && a >= 0.9961f) { vst1q_u32(p + x, cOpaque); continue; }
        const uint32x4_t mi = vmovl_u16(vget_low_u16(vmovl_u8(vcreate_u8(m4))));
        const float32x4_t aa = vdivq_f32(vmulq_f32(av, vcvtq_f32_u32(mi)), k255);
        const uint32x4_t ai = vcvtq_u32_f32(vaddq_f32(vmulq_f32(aa, k256), half));
        const uint32x4_t d = vld1q_u32(p + x);
        uint32x4_t r = vreinterpretq_u32_u8(blend4(vreinterpretq_u8_u32(d), cv8, vqtbl1q_u8(vreinterpretq_u8_u32(ai), spread)));
        r = vbslq_u32(vcgeq_f32(aa, full), cOpaque, r);
        vst1q_u32(p + x, vbslq_u32(vtstq_u32(mi, mi), r, d));
    }
    spanMaskedTail(p, m, x, n, c, a);
}

bool blockMasked(uint32_t* p, const uint8_t* m, const float* sums, bool eo, uint32_t c, float alpha) {
    const float32x4_t one = vdupq_n_f32(1.f), two = vdupq_n_f32(2.f), half = vdupq_n_f32(0.5f);
    const float32x4_t minCov = vdupq_n_f32(kMinCov), full = vdupq_n_f32(0.996f), al = vdupq_n_f32(alpha);
    const float32x4_t k255 = vdupq_n_f32(255.f), k256 = vdupq_n_f32(256.f);
    const uint8x16_t cv8 = vreinterpretq_u8_u32(vdupq_n_u32(c));
    const uint32x4_t cOpaque = vdupq_n_u32(c | 0xff000000u);
    const uint8x16_t spread = vld1q_u8(kSpread);
    const uint8x16_t m16 = vld1q_u8(m);
    if (vmaxvq_u8(m16) == 0) return true;  // fully clipped out
    const uint16x8_t mlo = vmovl_u8(vget_low_u8(m16)), mhi = vmovl_high_u8(m16);
    const uint32x4_t mq[4] = {vmovl_u16(vget_low_u16(mlo)), vmovl_high_u16(mlo), vmovl_u16(vget_low_u16(mhi)),
                              vmovl_high_u16(mhi)};
    for (int i = 0; i < 16; i += 4) {
        float32x4_t a = vabsq_f32(vld1q_f32(sums + i));
        if (eo) {
            a = vsubq_f32(a, vmulq_f32(two, vrndmq_f32(vmulq_f32(a, half))));
            a = vbslq_f32(vcgtq_f32(a, one), vsubq_f32(two, a), a);
        } else {
            a = vminq_f32(one, a);
        }
        const uint32x4_t paint = vcgtq_f32(a, minCov);
        if (vmaxvq_u32(paint) == 0) continue;
        a = vmulq_f32(vmulq_f32(a, al), vdivq_f32(vcvtq_f32_u32(mq[i / 4]), k255));
        const uint32x4_t ai = vcvtq_u32_f32(vaddq_f32(vmulq_f32(a, k256), half));
        const uint32x4_t d = vld1q_u32(p + i);
        uint32x4_t r = vreinterpretq_u32_u8(blend4(vreinterpretq_u8_u32(d), cv8, vqtbl1q_u8(vreinterpretq_u8_u32(ai), spread)));
        r = vbslq_u32(vcgeq_f32(a, full), cOpaque, r);
        vst1q_u32(p + i, vbslq_u32(paint, r, d));
    }
    return true;
}

// byte = min(1, coverage) * (parent / 255) * 255 rounded as the portable code rounds it on arm64, where the
// compiler fuses its last multiply and the + 0.5; 0 where coverage is at most kMinCov.
bool maskBlock(uint8_t* o, const uint8_t* q, const float* sums, bool eo) {
    const float32x4_t one = vdupq_n_f32(1.f), two = vdupq_n_f32(2.f), half = vdupq_n_f32(0.5f);
    const float32x4_t minCov = vdupq_n_f32(kMinCov), k255 = vdupq_n_f32(255.f);
    uint32x4_t out[4];
    uint32x4_t qv[4];
    if (q) {
        const uint8x16_t q16 = vld1q_u8(q);
        const uint16x8_t lo = vmovl_u8(vget_low_u8(q16)), hi = vmovl_high_u8(q16);
        qv[0] = vmovl_u16(vget_low_u16(lo)); qv[1] = vmovl_high_u16(lo);
        qv[2] = vmovl_u16(vget_low_u16(hi)); qv[3] = vmovl_high_u16(hi);
    }
    for (int i = 0; i < 16; i += 4) {
        float32x4_t a = vabsq_f32(vld1q_f32(sums + i));
        if (eo) {
            a = vsubq_f32(a, vmulq_f32(two, vrndmq_f32(vmulq_f32(a, half))));
            a = vbslq_f32(vcgtq_f32(a, one), vsubq_f32(two, a), a);
        } else {
            a = vminq_f32(one, a);
        }
        const uint32x4_t paint = vcgtq_f32(a, minCov);
        float32x4_t y = vminq_f32(one, a);
        y = q ? vmulq_f32(y, vdivq_f32(vcvtq_f32_u32(qv[i / 4]), k255)) : vmulq_f32(y, one);
        const uint32x4_t u = vcvtq_u32_f32(vfmaq_f32(half, y, k255));
        out[i / 4] = vandq_u32(u, paint);
    }
    const uint16x8_t lo = vcombine_u16(vmovn_u32(out[0]), vmovn_u32(out[1]));
    const uint16x8_t hi = vcombine_u16(vmovn_u32(out[2]), vmovn_u32(out[3]));
    vst1q_u8(o, vcombine_u8(vmovn_u16(lo), vmovn_u16(hi)));
    return true;
}
#else
void spanMasked(uint32_t* p, const uint8_t* m, int n, uint32_t c, float a) { spanMaskedTail(p, m, 0, n, c, a); }
bool blockMasked(uint32_t*, const uint8_t*, const float*, bool, uint32_t, float) { return false; }
bool maskBlock(uint8_t*, const uint8_t*, const float*, bool) { return false; }
#endif

float prefix16(float* row, float s, float* sums) {
    const float32x4_t z = vdupq_n_f32(0.f);
    float32x4_t carry = vdupq_n_f32(s);
    for (int i = 0; i < 16; i += 4) {
        float32x4_t v = vld1q_f32(row + i);
        v = vaddq_f32(v, vextq_f32(z, v, 3));  // a, a+b, b+c, c+d
        v = vaddq_f32(v, vextq_f32(z, v, 2));  // a, a+b, (b+c)+a, (c+d)+(a+b)
        v = vaddq_f32(carry, v);
        vst1q_f32(sums + i, v);
        vst1q_f32(row + i, z);
        carry = vdupq_n_f32(vgetq_lane_f32(v, 3));
    }
    return vgetq_lane_f32(carry, 0);
}

// Exact x / 255 of each 32-bit lane: (x * 0x80808081) >> 39, which holds for every 32-bit x.
inline uint32x4_t div255(uint32x4_t x) {
    const uint32x2_t k = vdup_n_u32(0x80808081u);
    const uint64x2_t lo = vshrq_n_u64(vmull_u32(vget_low_u32(x), k), 39);
    const uint64x2_t hi = vshrq_n_u64(vmull_u32(vget_high_u32(x), k), 39);
    return vcombine_u32(vmovn_u64(lo), vmovn_u64(hi));
}

// imageLerp of channel K for 4 pixels; every product fits 32 bits.
template <int K>
inline uint32x4_t lerp4(uint32x4_t q00, uint32x4_t q10, uint32x4_t q01, uint32x4_t q11, uint32x4_t fx,
                        uint32x4_t ifx, uint32x4_t fy, uint32x4_t ify) {
    const uint32x4_t ff = vdupq_n_u32(0xff);
    auto ch = [&](uint32x4_t q) { return vandq_u32(vshrq_n_u32(q, K), ff); };
    const uint32x4_t t0 = vmlaq_u32(vmulq_u32(ch(q00), ifx), ch(q10), fx);
    const uint32x4_t t1 = vmlaq_u32(vmulq_u32(ch(q01), ifx), ch(q11), fx);
    return vmlaq_u32(vmulq_u32(t0, ify), t1, fy);
}
template <>
inline uint32x4_t lerp4<0>(uint32x4_t q00, uint32x4_t q10, uint32x4_t q01, uint32x4_t q11, uint32x4_t fx,
                           uint32x4_t ifx, uint32x4_t fy, uint32x4_t ify) {
    const uint32x4_t ff = vdupq_n_u32(0xff);
    const uint32x4_t t0 = vmlaq_u32(vmulq_u32(vandq_u32(q00, ff), ifx), vandq_u32(q10, ff), fx);
    const uint32x4_t t1 = vmlaq_u32(vmulq_u32(vandq_u32(q01, ff), ifx), vandq_u32(q11, ff), fx);
    return vmlaq_u32(vmulq_u32(t0, ify), t1, fy);
}

// Opaque samples replacing the pixels: the four channels of four pixels at once, 16-bit across a row (at most
// 255 * 256), 32-bit down; (v + 32768) >> 16 as the general path rounds.
void imageRowOpaque(uint32_t* p, int n, const ImageRow& s) {
    int x = 0;
    const uint16x4_t fy = vdup_n_u16(uint16_t(s.fy)), ify = vdup_n_u16(uint16_t(256 - s.fy));
    const uint16x8_t k256 = vdupq_n_u16(256);
    const uint32x4_t top = vdupq_n_u32(0xff000000u);
    for (; x + 4 <= n; x += 4) {
        const int32x4_t c0 = vld1q_s32(s.cx0 + x);
        const uint32x4_t in = vcgeq_s32(c0, vdupq_n_s32(0));
        if (anyLane(in) == 0) continue;
        uint32_t a0[4], a1[4];
        vst1q_u32(a0, vandq_u32(vreinterpretq_u32_s32(c0), in));
        vst1q_u32(a1, vandq_u32(vreinterpretq_u32_s32(vld1q_s32(s.cx1 + x)), in));
        const uint32_t q00a[4] = {s.r0[a0[0]], s.r0[a0[1]], s.r0[a0[2]], s.r0[a0[3]]};
        const uint32_t q10a[4] = {s.r0[a1[0]], s.r0[a1[1]], s.r0[a1[2]], s.r0[a1[3]]};
        const uint32_t q01a[4] = {s.r1[a0[0]], s.r1[a0[1]], s.r1[a0[2]], s.r1[a0[3]]};
        const uint32_t q11a[4] = {s.r1[a1[0]], s.r1[a1[1]], s.r1[a1[2]], s.r1[a1[3]]};
        const uint8x16_t q00 = vreinterpretq_u8_u32(vld1q_u32(q00a)), q10 = vreinterpretq_u8_u32(vld1q_u32(q10a));
        const uint8x16_t q01 = vreinterpretq_u8_u32(vld1q_u32(q01a)), q11 = vreinterpretq_u8_u32(vld1q_u32(q11a));
        // each pixel's fraction in its four channel lanes
        const uint16x4_t f4 = vld1_u16(s.cfx + x);
        const uint16x8_t fxl = vcombine_u16(vdup_lane_u16(f4, 0), vdup_lane_u16(f4, 1));
        const uint16x8_t fxh = vcombine_u16(vdup_lane_u16(f4, 2), vdup_lane_u16(f4, 3));
        const uint16x8_t ifxl = vsubq_u16(k256, fxl), ifxh = vsubq_u16(k256, fxh);
        const uint16x8_t t0l = vmlaq_u16(vmulq_u16(vmovl_u8(vget_low_u8(q00)), ifxl), vmovl_u8(vget_low_u8(q10)), fxl);
        const uint16x8_t t0h = vmlaq_u16(vmulq_u16(vmovl_u8(vget_high_u8(q00)), ifxh), vmovl_u8(vget_high_u8(q10)), fxh);
        const uint16x8_t t1l = vmlaq_u16(vmulq_u16(vmovl_u8(vget_low_u8(q01)), ifxl), vmovl_u8(vget_low_u8(q11)), fxl);
        const uint16x8_t t1h = vmlaq_u16(vmulq_u16(vmovl_u8(vget_high_u8(q01)), ifxh), vmovl_u8(vget_high_u8(q11)), fxh);
        const uint32x4_t v0 = vmlal_u16(vmull_u16(vget_low_u16(t0l), ify), vget_low_u16(t1l), fy);
        const uint32x4_t v1 = vmlal_u16(vmull_u16(vget_high_u16(t0l), ify), vget_high_u16(t1l), fy);
        const uint32x4_t v2 = vmlal_u16(vmull_u16(vget_low_u16(t0h), ify), vget_low_u16(t1h), fy);
        const uint32x4_t v3 = vmlal_u16(vmull_u16(vget_high_u16(t0h), ify), vget_high_u16(t1h), fy);
        const uint16x8_t lo = vcombine_u16(vrshrn_n_u32(v0, 16), vrshrn_n_u32(v1, 16));
        const uint16x8_t hi = vcombine_u16(vrshrn_n_u32(v2, 16), vrshrn_n_u32(v3, 16));
        const uint32x4_t col = vorrq_u32(vreinterpretq_u32_u8(vcombine_u8(vmovn_u16(lo), vmovn_u16(hi))), top);
        vst1q_u32(p + x, vbslq_u32(in, col, vld1q_u32(p + x)));
    }
    imageRowTail(p, x, n, s);
}

void imageRow(uint32_t* p, int n, const ImageRow& s) {
    if (s.opaque) return imageRowOpaque(p, n, s);
    int x = 0;
    if (s.ga <= 256) {  // (a16 * ga) fits 32 bits
        const uint32x4_t fy = vdupq_n_u32(s.fy), ify = vdupq_n_u32(256 - s.fy), ga = vdupq_n_u32(s.ga);
        const uint32x4_t k256 = vdupq_n_u32(256), thr = vdupq_n_u32((255u << 16) / 256), rnd = vdupq_n_u32(32768);
        const uint32x4_t fillv = vdupq_n_u32(s.fill), top = vdupq_n_u32(0xff000000u);
        const float32x4_t scale = vdupq_n_f32(1.f / (255.f * 65536.f)), full = vdupq_n_f32(0.996f);
        const float32x4_t k256f = vdupq_n_f32(256.f), half = vdupq_n_f32(0.5f);
        const uint8x16_t spread = vld1q_u8(kSpread);
        for (; x + 4 <= n; x += 4) {
            const int32x4_t c0 = vld1q_s32(s.cx0 + x);
            const uint32x4_t in = vcgeq_s32(c0, vdupq_n_s32(0));
            if (anyLane(in) == 0) continue;
            // pixels outside read column 0, and are not painted
            uint32_t a0[4], a1[4];
            vst1q_u32(a0, vandq_u32(vreinterpretq_u32_s32(c0), in));
            vst1q_u32(a1, vandq_u32(vreinterpretq_u32_s32(vld1q_s32(s.cx1 + x)), in));
            const uint32_t q00a[4] = {s.r0[a0[0]], s.r0[a0[1]], s.r0[a0[2]], s.r0[a0[3]]};
            const uint32_t q10a[4] = {s.r0[a1[0]], s.r0[a1[1]], s.r0[a1[2]], s.r0[a1[3]]};
            const uint32_t q01a[4] = {s.r1[a0[0]], s.r1[a0[1]], s.r1[a0[2]], s.r1[a0[3]]};
            const uint32_t q11a[4] = {s.r1[a1[0]], s.r1[a1[1]], s.r1[a1[2]], s.r1[a1[3]]};
            const uint32x4_t q00 = vld1q_u32(q00a), q10 = vld1q_u32(q10a), q01 = vld1q_u32(q01a), q11 = vld1q_u32(q11a);
            const uint32x4_t seen = vshrq_n_u32(vorrq_u32(vorrq_u32(q00, q10), vorrq_u32(q01, q11)), 24);
            const uint32x4_t fx = vmovl_u16(vld1_u16(s.cfx + x)), ifx = vsubq_u32(k256, fx);
            // All four samples opaque give 255 << 16 here too, as the portable shortcut does.
            uint32x4_t a = vshrq_n_u32(vmulq_u32(lerp4<24>(q00, q10, q01, q11, fx, ifx, fy, ify), ga), 8);
            if (s.m) {
                uint32_t m4;
                memcpy(&m4, s.m + x, 4);
                a = div255(vmulq_u32(a, vmovl_u16(vget_low_u16(vmovl_u8(vcreate_u8(m4))))));
            }
            const uint32x4_t paint = vandq_u32(vandq_u32(in, vtstq_u32(seen, seen)), vcgtq_u32(a, thr));
            if (anyLane(paint) == 0) continue;
            uint32x4_t col = fillv;
            if (!s.stencil) {
                const uint32x4_t r = vshrq_n_u32(vaddq_u32(lerp4<0>(q00, q10, q01, q11, fx, ifx, fy, ify), rnd), 16);
                const uint32x4_t g = vshrq_n_u32(vaddq_u32(lerp4<8>(q00, q10, q01, q11, fx, ifx, fy, ify), rnd), 16);
                const uint32x4_t b = vshrq_n_u32(vaddq_u32(lerp4<16>(q00, q10, q01, q11, fx, ifx, fy, ify), rnd), 16);
                col = vorrq_u32(r, vorrq_u32(vshlq_n_u32(g, 8), vshlq_n_u32(b, 16)));
            }
            const float32x4_t af = vmulq_f32(vcvtq_f32_u32(a), scale);
            const uint32x4_t opaque = vcgeq_f32(af, full);
            // af * 256 is exact, so the sum rounds once whether or not it is fused.
            const uint32x4_t ai = vcvtq_u32_f32(vaddq_f32(vmulq_f32(af, k256f), half));
            const uint32x4_t d = vld1q_u32(p + x);
            uint32x4_t out = vreinterpretq_u32_u8(
                blend4(vreinterpretq_u8_u32(d), vreinterpretq_u8_u32(col), spreadLowByte(ai, spread)));
            out = vbslq_u32(opaque, vorrq_u32(col, top), out);
            vst1q_u32(p + x, vbslq_u32(paint, out, d));
        }
    }
    imageRowTail(p, x, n, s);
}

// Three samples per pixel: the first two in one 8-byte load, the third alone; 16-bit products (each sum is at
// most 255 * 256).
inline uint16x8_t premul8(uint16x8_t v) {  // two pixels: colour lanes times their alpha, / 255 rounded
    const uint16x8_t al = vcombine_u16(vdup_lane_u16(vget_low_u16(v), 3), vdup_lane_u16(vget_high_u16(v), 3));
    const uint16x8_t t = vaddq_u16(vmulq_u16(v, al), vdupq_n_u16(128));
    const uint16x8_t q = vshrq_n_u16(vaddq_u16(t, vshrq_n_u16(t, 8)), 8);
    const uint16x8_t amask = vreinterpretq_u16_u64(vdupq_n_u64(0xffff000000000000ull));
    return vbslq_u16(amask, v, q);
}

void areaLine(uint16_t* o, int n, const AreaTap* t, const uint32_t* line, bool premul) {
    for (int x = 0; x < n; ++x) {
        const AreaTap& a = t[x];
        if (a.first < 0) { vst1_u16(o + size_t(x) * 4, vdup_n_u16(0)); continue; }
        const uint32_t* s = line + a.first;
        uint16x8_t s01 = vmovl_u8(vreinterpret_u8_u32(vld1_u32(s)));
        uint16x8_t s22 = vmovl_u8(vreinterpret_u8_u32(vld1_dup_u32(s + 2)));
        if (premul) { s01 = premul8(s01); s22 = premul8(s22); }
        uint16x4_t r = vmul_n_u16(vget_low_u16(s01), a.w[0]);
        r = vmla_n_u16(r, vget_high_u16(s01), a.w[1]);
        r = vmla_n_u16(r, vget_low_u16(s22), a.w[2]);
        vst1_u16(o + size_t(x) * 4, r);
    }
}

void areaRow(uint32_t* p, int n, const uint16_t* a, const uint16_t* b, const uint16_t* c, uint32_t w0, uint32_t w1,
             uint32_t w2) {
    int x = 0;
    const uint32x4_t half = vdupq_n_u32(32768u);
    for (; x + 2 <= n; x += 2) {
        const size_t i = size_t(x) * 4;
        const uint16x8_t va = vld1q_u16(a + i), vb = vld1q_u16(b + i), vc = vld1q_u16(c + i);
        uint32x4_t lo = vmlal_n_u16(vmlal_n_u16(vmlal_n_u16(half, vget_low_u16(va), uint16_t(w0)), vget_low_u16(vb), uint16_t(w1)),
                                    vget_low_u16(vc), uint16_t(w2));
        uint32x4_t hi = vmlal_n_u16(vmlal_n_u16(vmlal_n_u16(half, vget_high_u16(va), uint16_t(w0)), vget_high_u16(vb), uint16_t(w1)),
                                    vget_high_u16(vc), uint16_t(w2));
        const uint16x8_t q = vcombine_u16(vshrn_n_u32(lo, 16), vshrn_n_u32(hi, 16));
        vst1_u32(p + x, vreinterpret_u32_u8(vmovn_u16(q)));
    }
    areaRowTail(p, x, n, a, b, c, w0, w1, w2);
}

#if defined(LEYENDA_CPU_ARM64)
// gradPoint four pixels at a time: the same operations in the same order, each branch a lane mask. kFused: the
// build contracts as clang does by default, a * b + c inside one expression into a fused multiply-add (the left
// product when both terms are products), so exactly those steps are fused here; otherwise none is. The colours
// are looked up one by one.
inline uint32x4_t notMask(uint32x4_t m) { return vmvnq_u32(m); }
template <bool kFused>
inline float32x4_t madd(float32x4_t acc, float32x4_t b, float32x4_t c) {  // acc + b * c
    if constexpr (kFused) return vfmaq_f32(acc, b, c);
    else return vaddq_f32(acc, vmulq_f32(b, c));
}
template <bool kFused>
inline float32x4_t msub(float32x4_t acc, float32x4_t b, float32x4_t c) {  // acc - b * c
    if constexpr (kFused) return vfmsq_f32(acc, b, c);
    else return vsubq_f32(acc, vmulq_f32(b, c));
}
template <bool kFused>
inline float64x2_t madd(float64x2_t acc, float64x2_t b, float64x2_t c) {
    if constexpr (kFused) return vfmaq_f64(acc, b, c);
    else return vaddq_f64(acc, vmulq_f64(b, c));
}

template <bool kFused>
void gradRowLanes(uint32_t* o, int x0, int n, float y, const Gradient& g) {
    const double cy = g.ic * y, dy = g.id * y;  // gradPoint's g.ic * y and g.id * y, the same for the row
    const float64x2_t ia = vdupq_n_f64(g.ia), ib = vdupq_n_f64(g.ib), ie = vdupq_n_f64(g.ie), ifn = vdupq_n_f64(g.ifn);
    const float64x2_t vcy = vdupq_n_f64(cy), vdy = vdupq_n_f64(dy);
    const float32x4_t zero = vdupq_n_f32(0.f), one = vdupq_n_f32(1.f), half = vdupq_n_f32(0.5f);
    const uint32x4_t no0 = vdupq_n_u32(g.extend0 ? 0u : ~0u), no1 = vdupq_n_u32(g.extend1 ? 0u : ~0u);
    const uint32x4_t box = vdupq_n_u32(g.hasBBox ? ~0u : 0u);
    const float32x4_t bx0 = vdupq_n_f32(g.bbox[0]), by0 = vdupq_n_f32(g.bbox[1]), bx1 = vdupq_n_f32(g.bbox[2]),
                      by1 = vdupq_n_f32(g.bbox[3]);
    const int32x4_t iota = {0, 1, 2, 3};
    // Radial constants, as gradPoint computes them.
    const float rx0 = g.c[0], ry0 = g.c[1], r0 = g.c[2];
    const float dcx = g.c[3] - rx0, dcy = g.c[4] - ry0, dr = g.c[5] - r0;
    const bool linear = std::fabs(g.ra) < 1e-9f * (dcx * dcx + dcy * dcy + dr * dr + 1e-30f);
    const float32x4_t vr0 = vdupq_n_f32(r0), vdr = vdupq_n_f32(dr), vra = vdupq_n_f32(g.ra);
    auto ok = [&](float32x4_t u) {  // r0 + u * dr < 0, u < 0 unextended, u > 1 unextended: not ok
        uint32x4_t bad = vcltq_f32(madd<kFused>(vr0, u, vdr), zero);
        bad = vorrq_u32(bad, vandq_u32(vcltq_f32(u, zero), no0));
        bad = vorrq_u32(bad, vandq_u32(vcgtq_f32(u, one), no1));
        return notMask(bad);
    };
    alignas(16) float tv[4];
    alignas(16) uint32_t outside[4], back[4];
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        const float32x4_t xf = vaddq_f32(vcvtq_f32_s32(vaddq_s32(vdupq_n_s32(x0 + i), iota)), half);
        const float64x2_t xl = vcvt_f64_f32(vget_low_f32(xf)), xh = vcvt_high_f64_f32(xf);
        const float32x4_t sx = vcvt_high_f32_f64(vcvt_f32_f64(vaddq_f64(madd<kFused>(vcy, ia, xl), ie)),
                                                 vaddq_f64(madd<kFused>(vcy, ia, xh), ie));
        const float32x4_t sy = vcvt_high_f32_f64(vcvt_f32_f64(vaddq_f64(madd<kFused>(vdy, ib, xl), ifn)),
                                                 vaddq_f64(madd<kFused>(vdy, ib, xh), ifn));
        uint32x4_t out = vorrq_u32(vorrq_u32(vcltq_f32(sx, bx0), vcgtq_f32(sx, bx1)),
                                   vorrq_u32(vcltq_f32(sy, by0), vcgtq_f32(sy, by1)));
        out = vandq_u32(out, box);
        float32x4_t t;
        uint32x4_t bg;
        if (g.type == 2) {
            const float32x4_t ax = vsubq_f32(sx, vdupq_n_f32(g.c[0])), ay = vsubq_f32(sy, vdupq_n_f32(g.c[1]));
            t = vmulq_f32(madd<kFused>(vmulq_f32(ay, vdupq_n_f32(g.dy)), ax, vdupq_n_f32(g.dx)), vdupq_n_f32(g.il2));
            const uint32x4_t lt = vcltq_f32(t, zero);
            bg = vandq_u32(lt, no0);
            t = vbslq_f32(lt, zero, t);
            const uint32x4_t gt = vcgtq_f32(t, one);
            bg = vorrq_u32(bg, vandq_u32(gt, no1));
            t = vbslq_f32(gt, one, t);
        } else {
            const float32x4_t px = vsubq_f32(sx, vdupq_n_f32(rx0)), py = vsubq_f32(sy, vdupq_n_f32(ry0));
            const float32x4_t b = madd<kFused>(madd<kFused>(vmulq_f32(py, vdupq_n_f32(dcy)), px, vdupq_n_f32(dcx)), vr0, vdr);
            const float32x4_t cc = msub<kFused>(madd<kFused>(vmulq_f32(py, py), px, px), vr0, vr0);
            if (linear) {
                bg = vcltq_f32(vabsq_f32(b), vdupq_n_f32(1e-12f));
                t = vdivq_f32(cc, vmulq_f32(vdupq_n_f32(2.f), b));
                bg = vorrq_u32(bg, notMask(ok(t)));
            } else {
                const float32x4_t disc = madd<kFused>(vnegq_f32(vmulq_f32(vra, cc)), b, b);
                bg = vcltq_f32(disc, zero);
                const float32x4_t sq = vsqrtq_f32(disc);
                float32x4_t t1 = vdivq_f32(vaddq_f32(b, sq), vra), t2 = vdivq_f32(vsubq_f32(b, sq), vra);
                const uint32x4_t sw = vcltq_f32(t1, t2);  // larger first
                const float32x4_t hi = vbslq_f32(sw, t2, t1), lo = vbslq_f32(sw, t1, t2);
                const uint32x4_t ok1 = ok(hi), ok2 = ok(lo);
                t = vbslq_f32(ok1, hi, lo);
                bg = vorrq_u32(bg, notMask(vorrq_u32(ok1, ok2)));
            }
            // std::clamp(t, 0, 1): t < 0 ? 0 : 1 < t ? 1 : t
            const uint32x4_t lt = vcltq_f32(t, zero), gt = vcltq_f32(one, t);
            t = vbslq_f32(lt, zero, vbslq_f32(gt, one, t));
        }
        vst1q_f32(tv, t);
        vst1q_u32(outside, out);
        vst1q_u32(back, bg);
        for (int k = 0; k < 4; ++k)
            o[i + k] = outside[k] ? 0 : back[k] ? g.bg : g.lut[lutIndex(tv[k])] | 0xff000000u;
    }
    gradRowTail(o, x0, i, n, y, g);
}

// Fused steps are where clang puts them; another compiler that fuses (GCC in GNU mode contracts across
// statements) gets the portable row.
void gradRow(uint32_t* o, int x0, int n, float y, const Gradient& g) {
#if defined(__clang__)
    constexpr bool kKnownFusion = true;
#else
    constexpr bool kKnownFusion = false;
#endif
    static const int mode = !fusesMulAdd() ? 0 : kKnownFusion ? 1 : -1;
    if (mode == 0) gradRowLanes<false>(o, x0, n, y, g);
    else if (mode == 1) gradRowLanes<true>(o, x0, n, y, g);
    else gradRowTail(o, x0, 0, n, y, g);
}
constexpr auto kGradRow = &gradRow;
#else
// 32-bit ARM: this unit is compiled with -mfpu=neon, the portable one with the target's own floating-point options;
// the portable row's own compiled code is used, not a copy built here.
constexpr auto kGradRow = &gradRowPortable;
#endif

#if defined(LEYENDA_CPU_ARM64)
// Channel 8 * K of four samples, as floats.
template <int K>
inline float32x4_t channel(uint32x4_t q) {
    if constexpr (K == 0) return vcvtq_f32_u32(vandq_u32(q, vdupq_n_u32(0xff)));
    else if constexpr (K == 3) return vcvtq_f32_u32(vshrq_n_u32(q, 24));
    else return vcvtq_f32_u32(vandq_u32(vshrq_n_u32(q, 8 * K), vdupq_n_u32(0xff)));
}

// x * (1 - f) + y * f, as the portable code writes it (fused, the left product, where the build fuses).
template <bool Fused>
inline float32x4_t mix(float32x4_t x, float32x4_t y, float32x4_t f, float32x4_t omf) {
    return Fused ? vfmaq_f32(vmulq_f32(y, f), x, omf) : vaddq_f32(vmulq_f32(x, omf), vmulq_f32(y, f));
}

// sharpenFraction over four fractions, in doubles two at a time.
template <bool Fused>
inline float32x4_t sharpen4(float32x4_t f, double mag) {
    const float64x2_t m = vdupq_n_f64(mag), h = vdupq_n_f64(0.5), z = vdupq_n_f64(0), one = vdupq_n_f64(1);
    auto two = [&](float64x2_t x) {
        const float64x2_t t = vsubq_f64(x, h);
        const float64x2_t r = Fused ? vfmaq_f64(h, t, m) : vaddq_f64(vmulq_f64(t, m), h);
        return vbslq_f64(vcltq_f64(r, z), z, vbslq_f64(vcgtq_f64(r, one), one, r));  // std::clamp(r, 0, 1)
    };
    return vcvt_high_f32_f64(vcvt_f32_f64(two(vcvt_f64_f32(vget_low_f32(f)))), two(vcvt_high_f64_f32(f)));
}

// imagePixel four pixels a step. u and v are summed one pixel at a time, as the portable row sums them; the
// samples are fetched one by one; the arithmetic is the portable arithmetic lane by lane.
template <bool Fused>
void sampleRowLanes(uint32_t* col, float* a, int n, const ImageSample& s) {
    double u = s.u, v = s.v;
    const float64x2_t dlw = vdupq_n_f64(double(s.lw)), dlh = vdupq_n_f64(double(s.lh));
    const float64x2_t z = vdupq_n_f64(0), one = vdupq_n_f64(1), h = vdupq_n_f64(0.5), nh = vdupq_n_f64(-0.5);
    const int32x4_t wmax = vdupq_n_s32(s.lw - 1), hmax = vdupq_n_s32(s.lh - 1), z32 = vdupq_n_s32(0), one32 = vdupq_n_s32(1);
    const float32x4_t onef = vdupq_n_f32(1), k255 = vdupq_n_f32(255), ga = vdupq_n_f32(s.alpha);
    const float32x4_t minCov = vdupq_n_f32(kMinCov), halff = vdupq_n_f32(.5f);
    const bool shU = s.crisp && s.magU > 1, shV = s.crisp && s.magV > 1;
    const uint32x4_t fill = vdupq_n_u32(s.fill);
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        alignas(16) double us[4], vs[4];
        for (int k = 0; k < 4; ++k, u += s.du, v += s.dv) us[k] = u, vs[k] = v;
        const float64x2_t u0 = vld1q_f64(us), u1 = vld1q_f64(us + 2), v0 = vld1q_f64(vs), v1 = vld1q_f64(vs + 2);
        auto out2 = [&](float64x2_t uu, float64x2_t vv) {  // u < 0 || u >= 1 || v < 0 || v >= 1
            return vorrq_u64(vorrq_u64(vcltq_f64(uu, z), vcgeq_f64(uu, one)), vorrq_u64(vcltq_f64(vv, z), vcgeq_f64(vv, one)));
        };
        const uint32x4_t outside = vcombine_u32(vmovn_u64(out2(u0, v0)), vmovn_u64(out2(u1, v1)));
        if (vminvq_u32(outside) != 0) {
            vst1q_u32(col + i, vdupq_n_u32(0));
            vst1q_f32(a + i, vdupq_n_f32(0));
            continue;
        }
        auto sx2 = [&](float64x2_t uu) { return Fused ? vfmaq_f64(nh, uu, dlw) : vsubq_f64(vmulq_f64(uu, dlw), h); };
        auto sy2 = [&](float64x2_t vv) {
            const float64x2_t t = vsubq_f64(one, vv);
            return Fused ? vfmaq_f64(nh, t, dlh) : vsubq_f64(vmulq_f64(t, dlh), h);
        };
        const float32x4_t sx = vcvt_high_f32_f64(vcvt_f32_f64(sx2(u0)), sx2(u1));
        const float32x4_t sy = vcvt_high_f32_f64(vcvt_f32_f64(sy2(v0)), sy2(v1));
        const int32x4_t ix = vcvtmq_s32_f32(sx), iy = vcvtmq_s32_f32(sy);
        float32x4_t fx = vsubq_f32(sx, vcvtq_f32_s32(ix)), fy = vsubq_f32(sy, vcvtq_f32_s32(iy));
        if (shU) fx = sharpen4<Fused>(fx, s.magU);
        if (shV) fy = sharpen4<Fused>(fy, s.magV);
        alignas(16) int32_t x0[4], x1[4], y0[4], y1[4];
        vst1q_s32(x0, vmaxq_s32(vminq_s32(ix, wmax), z32));
        vst1q_s32(x1, vmaxq_s32(vminq_s32(vaddq_s32(ix, one32), wmax), z32));
        vst1q_s32(y0, vmaxq_s32(vminq_s32(iy, hmax), z32));
        vst1q_s32(y1, vmaxq_s32(vminq_s32(vaddq_s32(iy, one32), hmax), z32));
        alignas(16) uint32_t t00[4], t10[4], t01[4], t11[4];
        for (int k = 0; k < 4; ++k) {
            const uint32_t* r0 = s.src + size_t(y0[k]) * size_t(s.lw);
            const uint32_t* r1 = s.src + size_t(y1[k]) * size_t(s.lw);
            t00[k] = r0[x0[k]], t10[k] = r0[x1[k]], t01[k] = r1[x0[k]], t11[k] = r1[x1[k]];
        }
        const uint32x4_t q00 = vld1q_u32(t00), q10 = vld1q_u32(t10), q01 = vld1q_u32(t01), q11 = vld1q_u32(t11);
        const float32x4_t omfx = vsubq_f32(onef, fx), omfy = vsubq_f32(onef, fy);
        auto ch = [&](auto k) {
            constexpr int K = decltype(k)::value;
            const float32x4_t ta = mix<Fused>(channel<K>(q00), channel<K>(q10), fx, omfx);
            const float32x4_t tb = mix<Fused>(channel<K>(q01), channel<K>(q11), fx, omfx);
            return mix<Fused>(ta, tb, fy, omfy);
        };
        float32x4_t al = vmulq_f32(vdivq_f32(ch(std::integral_constant<int, 3>{}), k255), ga);
        if (s.m) {
            uint32_t mb;
            std::memcpy(&mb, s.m + i, 4);
            const uint32x4_t mw = vmovl_u16(vget_low_u16(vmovl_u8(vcreate_u8(uint64_t(mb)))));
            al = vmulq_f32(al, vdivq_f32(vcvtq_f32_u32(mw), k255));
        }
        const uint32x4_t keep = vbicq_u32(vmvnq_u32(vcleq_f32(al, minCov)), outside);
        uint32x4_t c = fill;
        if (!s.stencil) {
            auto byte = [&](float32x4_t x) { return vcvtq_u32_f32(vaddq_f32(x, halff)); };
            c = vorrq_u32(vorrq_u32(byte(ch(std::integral_constant<int, 0>{})),
                                    vshlq_n_u32(byte(ch(std::integral_constant<int, 1>{})), 8)),
                          vshlq_n_u32(byte(ch(std::integral_constant<int, 2>{})), 16));
        }
        vst1q_u32(col + i, vandq_u32(c, keep));
        vst1q_f32(a + i, vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(al), keep)));
    }
    sampleRowTail(col, a, i, n, u, v, s);
}

// As gradRow: the fused lanes where the build is known to fuse as clang does, the portable row where it fuses
// some other way.
void sampleRow(uint32_t* col, float* a, int n, const ImageSample& s) {
#if defined(__clang__)
    constexpr bool kKnownFusion = true;
#else
    constexpr bool kKnownFusion = false;
#endif
    static const int mode = !fusesMulAdd() ? 0 : kKnownFusion ? 1 : -1;
    if (mode == 0) sampleRowLanes<false>(col, a, n, s);
    else if (mode == 1) sampleRowLanes<true>(col, a, n, s);
    else sampleRowPortable(col, a, n, s);
}
constexpr auto kSampleRow = &sampleRow;
#else
// 32-bit ARM: no vector doubles, floor or float divide; the portable row.
constexpr auto kSampleRow = &sampleRowPortable;
#endif

const Kernels kNeon{spanOpaque, blockOpaque, spanMasked, blockMasked, maskBlock, prefix16, imageRow, areaLine, areaRow, kGradRow, kSampleRow};

}  // namespace

const Kernels* neonKernels() { return &kNeon; }
#else
const Kernels* neonKernels() { return nullptr; }
#endif

}  // namespace leyenda::rk
