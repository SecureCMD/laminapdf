// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "raster/looks.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

namespace leyenda {

namespace {

inline uint8_t clamp8(float v) { return uint8_t(std::clamp(v, 0.f, 255.f) + 0.5f); }

uint8_t swapBlend(uint8_t b) {
    switch (b) {
        case kBlendMultiply: return kBlendScreen;
        case kBlendScreen: return kBlendMultiply;
        case kBlendDarken: return kBlendLighten;
        case kBlendLighten: return kBlendDarken;
        case kBlendColorDodge: return kBlendColorBurn;
        case kBlendColorBurn: return kBlendColorDodge;
        default: return b;
    }
}

struct MappedFunc final : Shading::Func {
    std::shared_ptr<const Shading::Func> f;
    ColorLook look;
    uint32_t color(const double* in) const override { return look.map(f->color(in)); }
    void colors(const double* in, int n, uint32_t* out) const override {
        f->colors(in, n, out);
        for (int i = 0; i < n; ++i) out[i] = look.map(out[i]);
    }
    double cost() const override { return f->cost(); }
    bool colorsAccel(const double* in, int n, uint32_t* out) const override {
        if (!f->colorsAccel(in, n, out)) return false;
        for (int i = 0; i < n; ++i) out[i] = look.map(out[i]);
        return true;
    }
};

template <class V>
void mapAll(V& v, const ColorLook& look) {
    for (auto& c : v) c = look.map(c);
}

constexpr uint8_t kBayer[64] = {0,  32, 8,  40, 2,  34, 10, 42, 48, 16, 56, 24, 50, 18, 58, 26, 12, 44, 4,  36, 14, 46,
                                6,  38, 60, 28, 52, 20, 62, 30, 54, 22, 3,  35, 11, 43, 1,  33, 9,  41, 51, 19, 59, 27,
                                49, 17, 57, 25, 15, 47, 7,  39, 13, 45, 5,  37, 63, 31, 55, 23, 61, 29, 53, 21};

inline float luma(float r, float g, float b) { return 0.299f * r + 0.587f * g + 0.114f * b; }

}  // namespace

uint64_t ColorLook::key() const {
    return uint64_t(night) | uint64_t(paper & 0xffffff) << 1 | uint64_t(std::clamp(int(textDarken * 1000 + 0.5f), 0, 1000)) << 25;
}

uint32_t ColorLook::map(uint32_t abgr, bool text) const {
    float c[3] = {float(abgr & 0xff), float(abgr >> 8 & 0xff), float(abgr >> 16 & 0xff)};
    if (text && textDarken > 0) {
        const float e = 1 + 3 * std::min(textDarken, 1.f);
        for (float& v : c) v = 255.f * std::pow(v / 255.f, e);
    }
    if (night) {
        const float d = 255.f - std::max({c[0], c[1], c[2]}) - std::min({c[0], c[1], c[2]});
        for (float& v : c) v += d;
    }
    if ((paper & 0xffffff) != 0xffffff) {
        const float p[3] = {float(paper >> 16 & 0xff), float(paper >> 8 & 0xff), float(paper & 0xff)};
        for (int i = 0; i < 3; ++i) c[i] = c[i] * p[i] / 255.f;
    }
    return (abgr & 0xff000000u) | uint32_t(clamp8(c[0])) | uint32_t(clamp8(c[1])) << 8 | uint32_t(clamp8(c[2])) << 16;
}

Recolor recolor(const PageDL& pd, const ColorLook& look) {
    Recolor r;
    r.paints.assign(pd.paints.begin(), pd.paints.end());
    for (Paint& p : r.paints) {
        p.fill = look.map(p.fill);
        p.stroke = look.map(p.stroke);
        if (look.night) p.blend = swapBlend(p.blend);
    }
    if (look.textDarken > 0) {
        r.glyphPaints.assign(pd.paints.begin(), pd.paints.end());
        for (Paint& p : r.glyphPaints) {
            p.fill = look.map(p.fill, true);
            p.stroke = look.map(p.stroke, true);
            if (look.night) p.blend = swapBlend(p.blend);
        }
    }
    r.shadings = pd.shadings;
    for (Shading& s : r.shadings) {
        if (s.type == Shading::kTiling) continue;
        s.background = look.map(s.background);
        mapAll(s.lut, look);
        mapAll(s.triC, look);
        for (auto& l : s.lattice) mapAll(l.c, look);
        if (s.func) {
            auto f = std::make_shared<MappedFunc>();
            f->f = s.func;
            f->look = look;
            s.func = std::move(f);
        }
    }
    r.groups = pd.groups;
    if (look.night)
        for (GroupInfo& g : r.groups) g.blend = swapBlend(g.blend);
    return r;
}

void widenDark(const uint32_t* src, int w, int h, int srcStride, uint32_t* dst, int dstStride, float amount) {
    const uint32_t k = uint32_t(std::clamp(amount, 0.f, 1.f) * 256.f + 0.5f);
    for (int y = 1; y + 1 < h; ++y) {
        const uint32_t* up = src + size_t(y - 1) * srcStride;
        const uint32_t* row = src + size_t(y) * srcStride;
        const uint32_t* down = src + size_t(y + 1) * srcStride;
        uint32_t* out = dst + size_t(y - 1) * dstStride;
        for (int x = 1; x + 1 < w; ++x) {
            const uint32_t c = row[x], n[4] = {up[x], down[x], row[x - 1], row[x + 1]};
            uint32_t r = c & 0xff000000u;
            for (int sh = 0; sh < 24; sh += 8) {
                const uint32_t v = c >> sh & 0xff;
                uint32_t m = v;
                for (uint32_t q : n) m = std::min(m, q >> sh & 0xff);
                r |= (v - (((v - m) * k + 128) >> 8)) << sh;
            }
            out[x - 1] = r;
        }
    }
}

void applyPanel(uint32_t* px, int w, int h, int stride, const PanelLook& look) {
    if (look.identity() || w <= 0 || h <= 0) return;
    const float f = 1 + 1.5f * std::clamp(look.contrast, 0.f, 1.f);
    const int L = look.levels > 0 ? std::clamp(look.levels, 2, 256) : (look.colorPanel ? 16 : 0);
    uint8_t con[256];
    for (int i = 0; i < 256; ++i) con[i] = clamp8(f == 1 ? float(i) : (float(i) - 128.f) * f + 128.f);
    if (!look.colorPanel) {
        // Grey.
        auto grey = [&](uint32_t p) {
            return (77u * con[p & 0xff] + 151u * con[p >> 8 & 0xff] + 28u * con[p >> 16 & 0xff] + 128u) >> 8;
        };
        auto put = [](uint32_t& p, uint32_t g) { p = (p & 0xff000000u) | g | g << 8 | g << 16; };
        if (L < 2) {
            for (int y = 0; y < h; ++y) {
                uint32_t* row = px + size_t(y) * stride;
                for (int x = 0; x < w; ++x) put(row[x], grey(row[x]));
            }
            return;
        }
        uint8_t out[256];
        for (int q = 0; q < L; ++q) out[q] = uint8_t((q * 255 * 2 + (L - 1)) / (2 * (L - 1)));
        if (!look.diffusion) {
            const uint32_t den = 255u * 128u;
            for (int y = 0; y < h; ++y) {
                uint32_t* row = px + size_t(y) * stride;
                const uint8_t* bay = kBayer + ((look.originY + y) & 7) * 8;
                for (int x = 0; x < w; ++x) {
                    const uint32_t t = (2u * bay[(look.originX + x) & 7] + 1u) * 255u;
                    const uint32_t q = std::min<uint32_t>((grey(row[x]) * uint32_t(L - 1) * 128u + t) / den, uint32_t(L - 1));
                    put(row[x], out[q]);
                }
            }
            return;
        }
        // Error diffusion within the bitmap.
        const float step = 255.f / float(L - 1);
        std::vector<float> cur(size_t(w) + 2, 0.f), nxt(size_t(w) + 2, 0.f);
        for (int y = 0; y < h; ++y) {
            uint32_t* row = px + size_t(y) * stride;
            const bool ltr = (y & 1) == 0;
            std::fill(nxt.begin(), nxt.end(), 0.f);
            for (int i = 0; i < w; ++i) {
                const int x = ltr ? i : w - 1 - i, dx = ltr ? 1 : -1;
                const float want = std::clamp(float(grey(row[x])) + cur[size_t(x + 1)], 0.f, 255.f);
                const int q = std::clamp(int(want / step + 0.5f), 0, L - 1);
                const float e = want - float(q) * step;
                put(row[x], out[q]);
                cur[size_t(x + 1 + dx)] += e * 7 / 16;
                nxt[size_t(x + 1 - dx)] += e * 3 / 16;
                nxt[size_t(x + 1)] += e * 5 / 16;
                nxt[size_t(x + 1 + dx)] += e * 1 / 16;
            }
            std::swap(cur, nxt);
        }
        return;
    }
    const int chans = 3;
    // Contrast, then the colour panel's colours and colour layer.
    std::vector<float> v(size_t(w) * h * chans);
    for (int y = 0; y < h; ++y) {
        const uint32_t* row = px + size_t(y) * stride;
        for (int x = 0; x < w; ++x) {
            const float c[3] = {float(con[row[x] & 0xff]), float(con[row[x] >> 8 & 0xff]), float(con[row[x] >> 16 & 0xff])};
            float* o = &v[(size_t(y) * w + x) * chans];
            if (chans == 1) {
                o[0] = luma(c[0], c[1], c[2]);
            } else {
                const float Y = luma(c[0], c[1], c[2]);
                for (int i = 0; i < 3; ++i) o[i] = Y + (c[i] - Y) * 1.4f;
            }
        }
    }
    if (look.colorPanel) {
        // Colour at half resolution: each 2x2 block of the whole page image shares its chroma; each pixel keeps
        // its own lightness.
        const int ox = look.originX & 1, oy = look.originY & 1;
        for (int by = -oy; by < h; by += 2)
            for (int bx = -ox; bx < w; bx += 2) {
                float sum[3] = {0, 0, 0};
                int n = 0;
                for (int y = std::max(0, by); y < std::min(h, by + 2); ++y)
                    for (int x = std::max(0, bx); x < std::min(w, bx + 2); ++x) {
                        const float* o = &v[(size_t(y) * w + x) * 3];
                        const float Y = luma(o[0], o[1], o[2]);
                        for (int i = 0; i < 3; ++i) sum[i] += o[i] - Y;
                        ++n;
                    }
                for (int y = std::max(0, by); y < std::min(h, by + 2); ++y)
                    for (int x = std::max(0, bx); x < std::min(w, bx + 2); ++x) {
                        float* o = &v[(size_t(y) * w + x) * 3];
                        const float Y = luma(o[0], o[1], o[2]);
                        for (int i = 0; i < 3; ++i) o[i] = std::clamp(Y + sum[i] / float(n), 0.f, 255.f);
                    }
            }
    }
    if (L >= 2) {
        const float step = 255.f / float(L - 1);
        if (look.diffusion) {
            // Error diffusion within the bitmap.
            std::vector<float> cur(size_t(w + 2) * chans, 0.f), nxt(size_t(w + 2) * chans, 0.f);
            for (int y = 0; y < h; ++y) {
                const bool ltr = (y & 1) == 0;
                std::fill(nxt.begin(), nxt.end(), 0.f);
                for (int i = 0; i < w; ++i) {
                    const int x = ltr ? i : w - 1 - i, dx = ltr ? 1 : -1;
                    for (int k = 0; k < chans; ++k) {
                        float& o = v[(size_t(y) * w + x) * chans + k];
                        const float want = std::clamp(o + cur[size_t(x + 1) * chans + k], 0.f, 255.f);
                        const float q = std::round(want / step) * step;
                        const float e = want - q;
                        o = q;
                        cur[size_t(x + 1 + dx) * chans + k] += e * 7 / 16;
                        nxt[size_t(x + 1 - dx) * chans + k] += e * 3 / 16;
                        nxt[size_t(x + 1) * chans + k] += e * 5 / 16;
                        nxt[size_t(x + 1 + dx) * chans + k] += e * 1 / 16;
                    }
                }
                std::swap(cur, nxt);
            }
        } else {
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const float t = (float(kBayer[((look.originY + y) & 7) * 8 + ((look.originX + x) & 7)]) + 0.5f) / 64.f;
                    for (int k = 0; k < chans; ++k) {
                        float& o = v[(size_t(y) * w + x) * chans + k];
                        o = std::clamp(std::floor(o / step + t), 0.f, float(L - 1)) * step;
                    }
                }
        }
    }
    for (int y = 0; y < h; ++y) {
        uint32_t* row = px + size_t(y) * stride;
        for (int x = 0; x < w; ++x) {
            const float* o = &v[(size_t(y) * w + x) * chans];
            const uint32_t r = clamp8(o[0]), g = clamp8(o[chans == 3 ? 1 : 0]), b = clamp8(o[chans == 3 ? 2 : 0]);
            row[x] = (row[x] & 0xff000000u) | r | g << 8 | b << 16;
        }
    }
}

}  // namespace leyenda
