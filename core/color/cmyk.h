// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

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
// Per input byte: offset of its grid cell along one axis (in cells) and the position inside it (0..256).
struct AxisTable {
    uint8_t cell[256] = {};
    uint16_t frac[256] = {};
    constexpr AxisTable() {
        for (int v = 0; v < 256; ++v) {
            int t = v * 16, c = t / 255, f = t % 255;
            if (c == 16) { c = 15; f = 255; }
            cell[v] = uint8_t(c);
            frac[v] = uint16_t((f * 256 + 127) / 255);
        }
    }
};
inline constexpr AxisTable kAxis{};
inline constexpr int kStride[4] = {17 * 17 * 17 * 3, 17 * 17 * 3, 17 * 3, 3};  // C, M, Y, K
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
    auto node = [g](int off) { return g + off; };
    c = std::min(c, 255u); m = std::min(m, 255u); y = std::min(y, 255u); k = std::min(k, 255u);
    const int base = cmyk_detail::kAxis.cell[c] * cmyk_detail::kStride[0] + cmyk_detail::kAxis.cell[m] * cmyk_detail::kStride[1] + cmyk_detail::kAxis.cell[y] * cmyk_detail::kStride[2] + cmyk_detail::kAxis.cell[k] * cmyk_detail::kStride[3];
    // (fraction << 8 | axis): sorting the packed keys sorts by fraction and keeps the axis.
    int key[4] = {cmyk_detail::kAxis.frac[c] << 8 | 0, cmyk_detail::kAxis.frac[m] << 8 | 1, cmyk_detail::kAxis.frac[y] << 8 | 2, cmyk_detail::kAxis.frac[k] << 8 | 3};
    auto cs = [&](int a, int b) { if (key[a] < key[b]) std::swap(key[a], key[b]); };
    cs(0, 1); cs(2, 3); cs(0, 2); cs(1, 3); cs(1, 2);  // descending
    // Simplex (Kuhn) interpolation: walk the axes by decreasing fraction.
    const uint8_t* p = node(base);
    int acc0 = p[0] << 8, acc1 = p[1] << 8, acc2 = p[2] << 8;
    int off = base;
    for (int i = 0; i < 4; ++i) {
        const int f = key[i] >> 8;
        if (f == 0) break;
        const uint8_t* q0 = node(off);
        off += cmyk_detail::kStride[key[i] & 3];
        const uint8_t* q1 = node(off);
        acc0 += (int(q1[0]) - int(q0[0])) * f;
        acc1 += (int(q1[1]) - int(q0[1])) * f;
        acc2 += (int(q1[2]) - int(q0[2])) * f;
    }
    return 0xff000000u | px(acc2) << 16 | px(acc1) << 8 | px(acc0);
}

// Built-in reference conversion (kept for code without a ColorStore).
inline uint32_t cmykToRGBA(uint32_t c, uint32_t m, uint32_t y, uint32_t k) { return CmykGrid::reference().toRGBA(c, m, y, k); }
inline uint32_t cmykToRGBAf(float c, float m, float y, float k) { return CmykGrid::reference().toRGBAf(c, m, y, k); }

}  // namespace leyenda
