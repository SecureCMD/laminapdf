// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "color/cmyk.h"

#include <algorithm>
#include <cmath>

namespace leyenda {
namespace {
#include "color/cmyk_table.inc"
#include "color/cmyk_inverse.inc"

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
    const uint8_t* g = nodes();
    auto node = [g](int off) { return g + off; };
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
    std::vector<uint8_t> nodes(kBytes);
    fillBatch(fn, nodes.data());
    return std::make_shared<CmykGrid>(std::move(nodes));
}

std::shared_ptr<CmykGrid> CmykGrid::deferred(std::function<bool(uint8_t*)> build) {
    std::shared_ptr<CmykGrid> g(new CmykGrid());
    g->build_ = std::move(build);
    return g;
}

void CmykGrid::fillBatch(const std::function<void(const uint16_t*, uint8_t*, size_t)>& fn, uint8_t* nodes) {
    const size_t n = kBytes / 3;
    std::vector<uint16_t> in(n * 4);
    size_t o = 0;
    auto b = [](int i) { return uint16_t((i * 65535 + 8) / 16); };
    for (int c = 0; c < kN; ++c)
        for (int m = 0; m < kN; ++m)
            for (int y = 0; y < kN; ++y)
                for (int k = 0; k < kN; ++k, o += 4) {
                    in[o] = b(c); in[o + 1] = b(m); in[o + 2] = b(y); in[o + 3] = b(k);
                }
    fn(in.data(), nodes, n);
}

std::shared_ptr<CmykGrid> CmykGrid::naive() {
    return fromFunction([](const float* v, uint8_t* rgb) {
        for (int i = 0; i < 3; ++i) rgb[i] = uint8_t((1 - v[i]) * (1 - v[3]) * 255.f + 0.5f);
    });
}

namespace {
constexpr int kInvN = 17;
static_assert(sizeof(kCmykInverse) == size_t(kInvN) * kInvN * kInvN * 4);

// Inks that 'g' turns into 'want' (0..255 per channel): for each amount of black from full downwards, Gauss-Newton
// on C, M, Y; the first that lands within a level or two, else the closest. As much black as the colour allows
// (grey component replacement), as separations for print do: neutrals are mostly black, and inks overprinted on
// them do not pile up on three others.
void solveInks(const CmykGrid& g, const float* want0, float* best) {
    // Nothing darker than black ink alone: below it only the other three inks under it would get there, and
    // those pile up on the edges of anti-aliased text (each ink's partial coverage darkens the rest), so black
    // text would turn bold.
    const uint32_t kb = g.toRGBA(0, 0, 0, 255);
    const float want[3] = {std::max(want0[0], float(kb & 0xff)), std::max(want0[1], float(kb >> 8 & 0xff)),
                           std::max(want0[2], float(kb >> 16 & 0xff))};
    auto eval = [&](const float* x, float* rgb) {
        const uint32_t p = g.toRGBAf(x[0], x[1], x[2], x[3]);
        rgb[0] = float(p & 0xff); rgb[1] = float(p >> 8 & 0xff); rgb[2] = float(p >> 16 & 0xff);
    };
    float bestErr = 1e30f;
    int worse = 0;
    for (int kk = 16; kk >= 0; --kk) {
        const float k = float(kk) / 16.f;
        float x[4], rgb[3];
        for (int i = 0; i < 3; ++i) x[i] = std::clamp(1.f - want[i] / (255.f * std::max(0.05f, 1.f - k)), 0.f, 1.f);
        x[3] = k;
        float err = 0;
        for (int it = 0; it < 12; ++it) {
            eval(x, rgb);
            float r[3], J[3][3];
            err = 0;
            for (int i = 0; i < 3; ++i) { r[i] = rgb[i] - want[i]; err += r[i] * r[i]; }
            if (err < 3.f) break;  // within a level per channel
            for (int j = 0; j < 3; ++j) {  // one grid cell each way: the conversion is piecewise linear
                float a[4] = {x[0], x[1], x[2], x[3]}, b[4] = {x[0], x[1], x[2], x[3]}, ra[3], rb[3];
                a[j] = std::max(0.f, x[j] - 1.f / 32.f); b[j] = std::min(1.f, x[j] + 1.f / 32.f);
                eval(a, ra); eval(b, rb);
                for (int i = 0; i < 3; ++i) J[i][j] = (rb[i] - ra[i]) / std::max(1e-6f, b[j] - a[j]);
            }
            // Solve J d = -r (3x3, Cramer), damped when singular.
            const float det = J[0][0] * (J[1][1] * J[2][2] - J[1][2] * J[2][1]) - J[0][1] * (J[1][0] * J[2][2] - J[1][2] * J[2][0]) +
                              J[0][2] * (J[1][0] * J[2][1] - J[1][1] * J[2][0]);
            float d[3];
            if (std::fabs(det) < 1e-3f) {
                for (int j = 0; j < 3; ++j) d[j] = r[j] / 255.f * 0.5f;  // too light: more of the opposite ink
            } else {
                float M[3][3];
                for (int c = 0; c < 3; ++c) {
                    for (int i = 0; i < 3; ++i)
                        for (int j = 0; j < 3; ++j) M[i][j] = j == c ? -r[i] : J[i][j];
                    d[c] = (M[0][0] * (M[1][1] * M[2][2] - M[1][2] * M[2][1]) - M[0][1] * (M[1][0] * M[2][2] - M[1][2] * M[2][0]) +
                            M[0][2] * (M[1][0] * M[2][1] - M[1][1] * M[2][0])) / det;
                }
            }
            for (int j = 0; j < 3; ++j) x[j] = std::clamp(x[j] + std::clamp(d[j], -0.25f, 0.25f), 0.f, 1.f);
        }
        eval(x, rgb);
        err = 0;
        for (int i = 0; i < 3; ++i) err += (rgb[i] - want[i]) * (rgb[i] - want[i]);
        if (err < bestErr) {
            bestErr = err;
            std::copy(x, x + 4, best);
            worse = 0;
        } else if (++worse == 3) {
            return;  // out of gamut: more black only moves away
        }
        if (bestErr < 6.f) return;  // within a level or two per channel
    }
}
}  // namespace

const CmykGrid::Inverse& CmykGrid::inverse(int intent) const {
    const int i = invFn_ ? std::clamp(intent, 0, 3) : 1;
    Inverse& v = inv_[i];
    std::call_once(v.once, [&] {
        if (invFn_) buildInverse(v, i);
        else buildInverse(v);
    });
    return v;
}

// A profile's inverse bends sharply near the edge of its gamut: finer than the solved one.
constexpr int kProfileInvN = 33;

void CmykGrid::buildInverse(Inverse& to, int intent) const {
    const int N = kProfileInvN;
    to.n = N;
    const size_t nodes = size_t(N) * N * N;
    std::vector<uint16_t> in(nodes * 3), out(nodes * 4);
    size_t q = 0;
    for (int i = 0; i < N; ++i)
        for (int j = 0; j < N; ++j)
            for (int l = 0; l < N; ++l) {
                in[q++] = uint16_t(i * 65535 / (N - 1));
                in[q++] = uint16_t(j * 65535 / (N - 1));
                in[q++] = uint16_t(l * 65535 / (N - 1));
            }
    invFn_(intent, in.data(), out.data(), nodes);
    to.f.resize(out.size());
    to.b.resize(out.size());
    for (size_t k = 0; k < out.size(); ++k) {
        to.f[k] = float(out[k]) / 65535.f;
        to.b[k] = uint8_t((uint32_t(out[k]) * 255 + 32767) / 65535);
    }
}

void CmykGrid::buildInverse(Inverse& to) const {
    to.n = kInvN;
    std::vector<float>& f = to.f;
    std::vector<uint8_t>& f8 = to.b;
    f.resize(size_t(kInvN) * kInvN * kInvN * 4);
    if (nodes() == kCmykGrid) {  // the built-in table: its inverse is built in too
        for (size_t i = 0; i < f.size(); ++i) f[i] = float(kCmykInverse[i]) / 255.f;
        f8.assign(kCmykInverse, kCmykInverse + f.size());
        return;
    }
    float* o = f.data();
    for (int i = 0; i < kInvN; ++i)
        for (int j = 0; j < kInvN; ++j)
            for (int l = 0; l < kInvN; ++l, o += 4) {
                const float want[3] = {float(i) * 255.f / (kInvN - 1), float(j) * 255.f / (kInvN - 1), float(l) * 255.f / (kInvN - 1)};
                solveInks(*this, want, o);
            }
    f8.resize(f.size());
    for (size_t i = 0; i < f.size(); ++i) f8[i] = uint8_t(std::lround(std::clamp(f[i], 0.f, 1.f) * 255.f));
}

void CmykGrid::fromRGB(float r, float g, float b, float* cmyk, int intent) const {
    const Inverse& inv = inverse(intent);
    const std::vector<float>& tab = inv.f;
    const int N = inv.n;
    // Trilinear between the eight nodes around the colour.
    float t[3] = {std::clamp(r, 0.f, 1.f) * float(N - 1), std::clamp(g, 0.f, 1.f) * float(N - 1),
                  std::clamp(b, 0.f, 1.f) * float(N - 1)};
    int c0[3];
    float f[3];
    for (int i = 0; i < 3; ++i) {
        c0[i] = std::min(int(t[i]), N - 2);
        f[i] = t[i] - float(c0[i]);
    }
    std::fill(cmyk, cmyk + 4, 0.f);
    for (int corner = 0; corner < 8; ++corner) {
        float w = 1;
        size_t idx = 0;
        for (int i = 0; i < 3; ++i) {
            const int bit = corner >> (2 - i) & 1;
            w *= bit ? f[i] : 1 - f[i];
            idx = idx * size_t(N) + size_t(c0[i] + bit);
        }
        if (w == 0) continue;
        const float* n = tab.data() + idx * 4;
        for (int k = 0; k < 4; ++k) cmyk[k] += w * n[k];
    }
}

uint32_t CmykGrid::inkFromRGB(uint32_t rgba, int ink, int intent) const {
    const Inverse& inv = inverse(intent);
    const std::vector<uint8_t>& tab = inv.b;
    const int N = inv.n;
    // Trilinear in fixed point: N - 1 cells per axis, 8 bits of position inside each.
    int c0[3], f[3];
    for (int i = 0; i < 3; ++i) {
        const int t = int(rgba >> (8 * i) & 0xff) * (N - 1) * 256 / 255;
        c0[i] = std::min(t >> 8, N - 2);
        f[i] = t - c0[i] * 256;
    }
    const size_t sB = 4, sG = size_t(N) * 4, sR = size_t(N) * size_t(N) * 4;
    const uint8_t* n = tab.data() + (size_t(c0[0]) * sR + size_t(c0[1]) * sG + size_t(c0[2]) * sB) + size_t(ink);
    auto lerp = [](int a, int b, int t) { return a * 256 + (b - a) * t; };  // x256
    const int g0 = lerp(n[0], n[sB], f[2]), g1 = lerp(n[sG], n[sG + sB], f[2]);
    const int g2 = lerp(n[sR], n[sR + sB], f[2]), g3 = lerp(n[sR + sG], n[sR + sG + sB], f[2]);
    const int64_t r0 = int64_t(g0) * 256 + int64_t(g1 - g0) * f[1], r1 = int64_t(g2) * 256 + int64_t(g3 - g2) * f[1];
    const int64_t v = r0 * 256 + (r1 - r0) * f[0];  // x2^24
    return uint32_t(std::clamp<int64_t>((v + (int64_t(1) << 23)) >> 24, 0, 255));
}

}  // namespace leyenda
