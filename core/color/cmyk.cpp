// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "color/cmyk.h"

#include <algorithm>

namespace leyenda {
namespace {
#include "color/cmyk_table.inc"

constexpr int kN = CmykGrid::kN;
constexpr int kStride[4] = {kN * kN * kN * 3, kN * kN * 3, kN * 3, 3};  // C, M, Y, K

}  // namespace

// Per input byte: offset of its grid cell along one axis (in cells) and the position inside it (0..256).
struct AxisTable {
    uint8_t cell[256];
    uint16_t frac[256];
    AxisTable() {
        for (int v = 0; v < 256; ++v) {
            int t = v * 16, c = t / 255, f = t % 255;
            if (c == 16) { c = 15; f = 255; }
            cell[v] = uint8_t(c);
            frac[v] = uint16_t((f * 256 + 127) / 255);
        }
    }
};
const AxisTable kAxis;

uint32_t CmykGrid::toRGBA(uint32_t c, uint32_t m, uint32_t y, uint32_t k) const {
    auto node = [this](int off) { return g_ + off; };
    c = std::min(c, 255u); m = std::min(m, 255u); y = std::min(y, 255u); k = std::min(k, 255u);
    const int base = kAxis.cell[c] * kStride[0] + kAxis.cell[m] * kStride[1] + kAxis.cell[y] * kStride[2] + kAxis.cell[k] * kStride[3];
    // (fraction << 8 | axis): sorting the packed keys sorts by fraction and keeps the axis.
    int key[4] = {kAxis.frac[c] << 8 | 0, kAxis.frac[m] << 8 | 1, kAxis.frac[y] << 8 | 2, kAxis.frac[k] << 8 | 3};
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
        off += kStride[key[i] & 3];
        const uint8_t* q1 = node(off);
        acc0 += (int(q1[0]) - int(q0[0])) * f;
        acc1 += (int(q1[1]) - int(q0[1])) * f;
        acc2 += (int(q1[2]) - int(q0[2])) * f;
    }
    auto px = [](int a) { return uint32_t(std::clamp((a + 128) >> 8, 0, 255)); };
    return 0xff000000u | px(acc2) << 16 | px(acc1) << 8 | px(acc0);
}

uint32_t CmykGrid::toRGBAf(float c, float m, float y, float k) const {
    auto q = [](float v) { return uint32_t(std::clamp(v, 0.f, 1.f) * 255.f + 0.5f); };
    return toRGBA(q(c), q(m), q(y), q(k));
}

const CmykGrid& CmykGrid::reference() {
    static const CmykGrid g(kCmykGrid);
    return g;
}

std::shared_ptr<CmykGrid> CmykGrid::fromFunction(const std::function<void(const float*, uint8_t*)>& fn) {
    std::vector<uint8_t> nodes(kBytes);
    size_t o = 0;
    float v[4];
    for (int c = 0; c < kN; ++c)
        for (int m = 0; m < kN; ++m)
            for (int y = 0; y < kN; ++y)
                for (int k = 0; k < kN; ++k, o += 3) {
                    v[0] = c / 16.f; v[1] = m / 16.f; v[2] = y / 16.f; v[3] = k / 16.f;
                    fn(v, &nodes[o]);
                }
    return std::make_shared<CmykGrid>(std::move(nodes));
}

std::shared_ptr<CmykGrid> CmykGrid::fromBatch(const std::function<void(const uint16_t*, uint8_t*, size_t)>& fn) {
    const size_t n = kBytes / 3;
    std::vector<uint16_t> in(n * 4);
    std::vector<uint8_t> nodes(kBytes);
    size_t o = 0;
    auto b = [](int i) { return uint16_t((i * 65535 + 8) / 16); };
    for (int c = 0; c < kN; ++c)
        for (int m = 0; m < kN; ++m)
            for (int y = 0; y < kN; ++y)
                for (int k = 0; k < kN; ++k, o += 4) {
                    in[o] = b(c); in[o + 1] = b(m); in[o + 2] = b(y); in[o + 3] = b(k);
                }
    fn(in.data(), nodes.data(), n);
    return std::make_shared<CmykGrid>(std::move(nodes));
}

std::shared_ptr<CmykGrid> CmykGrid::naive() {
    return fromFunction([](const float* v, uint8_t* rgb) {
        for (int i = 0; i < 3; ++i) rgb[i] = uint8_t((1 - v[i]) * (1 - v[3]) * 255.f + 0.5f);
    });
}

}  // namespace leyenda
