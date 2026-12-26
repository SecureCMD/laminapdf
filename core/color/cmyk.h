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

    // Inputs 0..255 (0 = no ink); returns 0xAABBGGRR, opaque.
    uint32_t toRGBA(uint32_t c, uint32_t m, uint32_t y, uint32_t k) const;
    // Float inputs in [0,1] (clamped).
    uint32_t toRGBAf(float c, float m, float y, float k) const;
    // The inverse: inks in [0,1] that this conversion turns back into the given sRGB colour (0..1), the
    // nearest it can reach when out of gamut, with as little black as reaches it. From a table built on first use.
    void fromRGB(float r, float g, float b, float* cmyk) const;
    // One ink (0 C .. 3 K) of the same, for 8-bit sRGB (0xAABBGGRR); 0..255, 0 = no ink.
    uint32_t inkFromRGB(uint32_t rgba, int ink) const;

    explicit CmykGrid(const uint8_t* nodes) : g_(nodes) {}
    explicit CmykGrid(std::vector<uint8_t> nodes) : own_(std::move(nodes)), g_(own_.data()) {}

private:
    std::vector<uint8_t> own_;
    const uint8_t* g_;
    mutable std::once_flag invOnce_;
    mutable std::vector<float> inv_;  // kInvN^3 nodes x 4 inks, R slowest
    mutable std::vector<uint8_t> inv8_;  // the same in bytes
    void buildInverse() const;
};

// Built-in reference conversion (kept for code without a ColorStore).
inline uint32_t cmykToRGBA(uint32_t c, uint32_t m, uint32_t y, uint32_t k) { return CmykGrid::reference().toRGBA(c, m, y, k); }
inline uint32_t cmykToRGBAf(float c, float m, float y, float k) { return CmykGrid::reference().toRGBAf(c, m, y, k); }

}  // namespace leyenda
