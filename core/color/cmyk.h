// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "cpu/cpu.h"
#if defined(LEYENDA_CPU_ARM64) || (defined(LEYENDA_CPU_ARM32) && defined(__ARM_NEON))
#include <arm_neon.h>
#elif defined(LEYENDA_CPU_X86) && (defined(__SSE2__) || defined(_M_X64))
#include <emmintrin.h>
#endif

namespace leyenda {

// DeviceCMYK -> sRGB as a 17^4 grid of RGB nodes (C, M, Y, K from 0 to 1 in steps of 1/16, K fastest),
// sampled with 4D simplex interpolation (5 node lookups per colour). The grid can come from several
// sources: the built-in measured table, the naive formula, or any CMYK ICC profile (see ColorStore).
class CmykGrid {
public:
    static constexpr int kN = 17;
    static constexpr size_t kBytes = size_t(kN) * kN * kN * kN * 3;

    // Built-in table: sampled from PDFium's conversion (see cmyk_table.inc for its licence).
    static const CmykGrid& reference();
    // r = (1 - c)(1 - k), g = (1 - m)(1 - k), b = (1 - y)(1 - k).
    static std::shared_ptr<CmykGrid> naive();
    // Any conversion: fn(cmyk in [0,1], rgb out in [0,255]) evaluated at the 83521 nodes.
    static std::shared_ptr<CmykGrid> fromFunction(const std::function<void(const float*, uint8_t*)>& fn);
    // Same, with the nodes converted in one batch (cmyk: 4 x 16-bit per node, rgb: 3 bytes per node).
    static std::shared_ptr<CmykGrid> fromBatch(const std::function<void(const uint16_t*, uint8_t*, size_t)>& fn);
    // A grid whose nodes are made on first use: build(nodes) fills the kBytes of nodes, at most once, maybe on
    // another thread. Returns false to take the built-in table's nodes instead.
    static std::shared_ptr<CmykGrid> deferred(std::function<bool(uint8_t*)> build);
    // The same, with buildKey(nodes) filling only the 17 nodes of the K axis (C = M = Y = 0, 51 bytes), the same
    // bytes build gives them: colours without C, M and Y (gray drawn as ink) take those until the whole grid is
    // made for another colour. Returns false to make the whole grid instead.
    static std::shared_ptr<CmykGrid> deferred(std::function<bool(uint8_t*)> build, std::function<bool(uint8_t*)> buildKey);
    // The batch of nodes fromBatch converts (16-bit C, M, Y, K per node, K fastest): fn converts it into 'nodes'.
    static void fillBatch(const std::function<void(const uint16_t*, uint8_t*, size_t)>& fn, uint8_t* nodes);
    // That batch: 4 x 16-bit per node (kBytes / 3 nodes) into 'in'.
    static void nodeInputs(uint16_t* in);

    // Inputs 0..255 (0 = no ink); returns 0xAABBGGRR, opaque.
    uint32_t toRGBA(uint32_t c, uint32_t m, uint32_t y, uint32_t k) const;
    // Float inputs in [0,1] (clamped).
    uint32_t toRGBAf(float c, float m, float y, float k) const;
    // The inverse: inks in [0,1] that this conversion turns back into the given sRGB colour (0..1), the
    // nearest it can reach when out of gamut, with as little black as reaches it. From a table built on first use.
    // 'intent': the rendering intent (0 perceptual, 1 relative colorimetric, 2 saturation, 3 absolute
    // colorimetric), when the inverse comes from a profile (setInverse); otherwise one table serves all.
    void fromRGB(float r, float g, float b, float* cmyk, int intent = 1) const;
    // One ink (0 C .. 3 K) of the same, for 8-bit sRGB (0xAABBGGRR); 0..255, 0 = no ink.
    uint32_t inkFromRGB(uint32_t rgba, int ink, int intent = 1) const;
    // Takes the inverse from 'fn' (a profile's own conversion, with its black generation) instead of solving
    // for it: fn(intent, n 16-bit sRGB colours, n 16-bit inks out), called once per intent used, maybe on
    // another thread, while the grid lives. Before any use of the inverse.
    void setInverse(std::function<void(int, const uint16_t*, uint16_t*, size_t)> fn) { invFn_ = std::move(fn); }

    explicit CmykGrid(const uint8_t* nodes) : g_(nodes) {}
    explicit CmykGrid(std::vector<uint8_t> nodes) : own_(std::move(nodes)), g_(own_.data()) {}

private:
    CmykGrid() : g_(nullptr) {}
    const uint8_t* nodes() const {
        if (build_) std::call_once(built_, [this] {
                own_.resize(kBytes);
                g_ = build_(own_.data()) ? own_.data() : nullptr;
                if (!g_) own_.clear();
                if (!g_) g_ = reference().g_;
                whole_.store(true, std::memory_order_release);
            });
        return g_;
    }
    // The K axis's 17 nodes while the whole grid is not made, from buildKey_; null to use the whole grid.
    const uint8_t* keyNodes() const {
        if (!buildKey_ || whole_.load(std::memory_order_acquire)) return nullptr;
        std::call_once(keyBuilt_, [this] { keyOk_ = buildKey_(key_); });
        return keyOk_ ? key_ : nullptr;
    }
    mutable std::vector<uint8_t> own_;
    mutable const uint8_t* g_;
    std::function<bool(uint8_t*)> build_;  // deferred: set before the grid is shared, never changed
    mutable std::once_flag built_;
    mutable std::atomic<bool> whole_{false};  // the whole grid is made (g_ set)
    std::function<bool(uint8_t*)> buildKey_;  // like build_
    mutable std::once_flag keyBuilt_;
    mutable bool keyOk_ = false;
    mutable uint8_t key_[kN * 3] = {};
    struct Inverse {
        std::once_flag once;
        int n = 17;              // nodes per axis
        std::vector<float> f;    // kInvN^3 nodes x 4 inks, R slowest
        std::vector<uint8_t> b;  // the same in bytes
    };
    mutable Inverse inv_[4];  // by intent; without invFn_ only [1]
    std::function<void(int, const uint16_t*, uint16_t*, size_t)> invFn_;
    const Inverse& inverse(int intent) const;
    void buildInverse(Inverse& to) const;
    void buildInverse(Inverse& to, int intent) const;
};

namespace cmyk_detail {
inline constexpr uint32_t kStride[4] = {17 * 17 * 17 * 3, 17 * 17 * 3, 17 * 3, 3};  // C, M, Y, K
// Per axis and input byte, from the top: the position inside its grid cell (0..256), the axis (2 bits) and the offset
// of the cell in the grid (18 bits). The cell is never the last node of the axis: the next one along it is there.
struct AxisTable {
    uint32_t at[4][256] = {};
    uint8_t cell[256] = {};
    uint16_t frac[256] = {};
    constexpr AxisTable() {
        for (int v = 0; v < 256; ++v) {
            int t = v * 16, c = t / 255, f = t % 255;
            if (c == 16) { c = 15; f = 255; }
            cell[v] = uint8_t(c);
            frac[v] = uint16_t((f * 256 + 127) / 255);
            for (uint32_t a = 0; a < 4; ++a) at[a][v] = uint32_t(frac[v]) << 20 | a << 18 | uint32_t(c) * kStride[a];
        }
    }
};
inline constexpr AxisTable kAxis{};

// (the sum of node q[i] times w[i] + 128) >> 8 per channel, opaque; the weights sum to 256. The three channels are
// added up side by side in one word: a channel's sum stays below 2^17.
inline uint32_t blendPlain(const uint8_t* const q[5], const uint32_t w[5]) {
    uint64_t acc = uint64_t(128) | uint64_t(128) << 21 | uint64_t(128) << 42;
    for (int i = 0; i < 5; ++i) acc += (uint64_t(q[i][0]) | uint64_t(q[i][1]) << 21 | uint64_t(q[i][2]) << 42) * w[i];
    return 0xff000000u | uint32_t(acc >> 50 & 0xff) << 16 | uint32_t(acc >> 29 & 0xff) << 8 | uint32_t(acc >> 8 & 0xff);
}

// The same with vectors every processor of the architecture has. A node is read as four bytes: the first four with
// the byte after them, which is in the grid since a later node follows, and the last with the byte before it.
#if defined(LEYENDA_CPU_ARM64) || (defined(LEYENDA_CPU_ARM32) && defined(__ARM_NEON))
inline uint32_t blend(const uint8_t* const q[5], const uint32_t w[5]) {
    auto node = [](const uint8_t* p, int skip) {
        uint32_t x;
        std::memcpy(&x, p, 4);
        return vmovl_u8(vcreate_u8(x >> skip));
    };
    uint16x8_t a = vmlaq_n_u16(vdupq_n_u16(128), node(q[0], 0), uint16_t(w[0]));
    for (int i = 1; i < 4; ++i) a = vmlaq_n_u16(a, node(q[i], 0), uint16_t(w[i]));
    a = vmlaq_n_u16(a, node(q[4] - 1, 8), uint16_t(w[4]));
    return 0xff000000u | vget_lane_u32(vreinterpret_u32_u8(vshrn_n_u16(a, 8)), 0);
}
#elif defined(LEYENDA_CPU_X86) && (defined(__SSE2__) || defined(_M_X64))
inline uint32_t blend(const uint8_t* const q[5], const uint32_t w[5]) {
    const __m128i zero = _mm_setzero_si128();
    auto part = [&](const uint8_t* p, int skip, uint32_t weight) {
        uint32_t x;
        std::memcpy(&x, p, 4);
        return _mm_mullo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(int(x >> skip)), zero),
                               _mm_shufflelo_epi16(_mm_cvtsi32_si128(int(weight)), 0));
    };
    __m128i a = _mm_add_epi16(_mm_set1_epi16(128), part(q[4] - 1, 8, w[4]));
    for (int i = 0; i < 4; ++i) a = _mm_add_epi16(a, part(q[i], 0, w[i]));
    return 0xff000000u | uint32_t(_mm_cvtsi128_si32(_mm_packus_epi16(_mm_srli_epi16(a, 8), zero)));
}
#else
inline uint32_t blend(const uint8_t* const q[5], const uint32_t w[5]) { return blendPlain(q, w); }
#endif
}  // namespace cmyk_detail

// Inline: it runs once per pixel of CMYK images.
inline uint32_t CmykGrid::toRGBA(uint32_t c, uint32_t m, uint32_t y, uint32_t k) const {
    auto px = [](int a) { return uint32_t(std::clamp((a + 128) >> 8, 0, 255)); };
    if ((c | m | y) == 0 && buildKey_) {
        if (const uint8_t* kn = keyNodes()) {  // the same walk as below, which takes only K-axis nodes here
            k = std::min(k, 255u);
            const uint8_t* p = kn + cmyk_detail::kAxis.cell[k] * 3;
            int acc0 = p[0] << 8, acc1 = p[1] << 8, acc2 = p[2] << 8;
            if (const int f = cmyk_detail::kAxis.frac[k]) {
                acc0 += (int(p[3]) - int(p[0])) * f;
                acc1 += (int(p[4]) - int(p[1])) * f;
                acc2 += (int(p[5]) - int(p[2])) * f;
            }
            return 0xff000000u | px(acc2) << 16 | px(acc1) << 8 | px(acc0);
        }
    }
    const uint8_t* g = nodes();
    c = std::min(c, 255u); m = std::min(m, 255u); y = std::min(y, 255u); k = std::min(k, 255u);
    const auto& at = cmyk_detail::kAxis.at;
    uint32_t e0 = at[0][c], e1 = at[1][m], e2 = at[2][y], e3 = at[3][k];
    constexpr uint32_t kOffset = (1u << 18) - 1;
    const uint8_t* p = g + (e0 & kOffset) + (e1 & kOffset) + (e2 & kOffset) + (e3 & kOffset);
    // Descending by position inside the cell; the order of equal ones does not matter.
    auto order = [](uint32_t& a, uint32_t& b) {
        const uint32_t hi = std::max(a, b), lo = std::min(a, b);
        a = hi, b = lo;
    };
    order(e0, e1), order(e2, e3), order(e0, e2), order(e1, e3), order(e1, e2);
    // Simplex (Kuhn) interpolation: walk the axes in that order. The weights of the five nodes sum to 256.
    const auto& stride = cmyk_detail::kStride;
    const uint8_t* q[5] = {p};
    q[1] = q[0] + stride[e0 >> 18 & 3], q[2] = q[1] + stride[e1 >> 18 & 3];
    q[3] = q[2] + stride[e2 >> 18 & 3], q[4] = q[3] + stride[e3 >> 18 & 3];
    const uint32_t f0 = e0 >> 20, f1 = e1 >> 20, f2 = e2 >> 20, f3 = e3 >> 20;
    const uint32_t w[5] = {256 - f0, f0 - f1, f1 - f2, f2 - f3, f3};
    return cmyk_detail::blend(q, w);
}

// Built-in reference conversion (kept for code without a ColorStore).
inline uint32_t cmykToRGBA(uint32_t c, uint32_t m, uint32_t y, uint32_t k) { return CmykGrid::reference().toRGBA(c, m, y, k); }
inline uint32_t cmykToRGBAf(float c, float m, float y, float k) { return CmykGrid::reference().toRGBAf(c, m, y, k); }

}  // namespace leyenda
