// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#pragma once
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
    // The batch of nodes fromBatch converts (16-bit C, M, Y, K per node, K fastest): fn converts it into 'nodes'.
    static void fillBatch(const std::function<void(const uint16_t*, uint8_t*, size_t)>& fn, uint8_t* nodes);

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
            });
        return g_;
    }
    mutable std::vector<uint8_t> own_;
    mutable const uint8_t* g_;
    std::function<bool(uint8_t*)> build_;  // deferred: set before the grid is shared, never changed
    mutable std::once_flag built_;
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

// Built-in reference conversion (kept for code without a ColorStore).
inline uint32_t cmykToRGBA(uint32_t c, uint32_t m, uint32_t y, uint32_t k) { return CmykGrid::reference().toRGBA(c, m, y, k); }
inline uint32_t cmykToRGBAf(float c, float m, float y, float k) { return CmykGrid::reference().toRGBAf(c, m, y, k); }

}  // namespace leyenda
