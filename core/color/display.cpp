// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "color/display.h"

#include <lcms2.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>

namespace leyenda {

namespace {

uint64_t fnv(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// sRGB as the profile describes it: the same primaries and white within a small tolerance, and the sRGB
// curve at a few points.
bool isSrgb(cmsHPROFILE p) {
    cmsHPROFILE s = cmsCreate_sRGBProfile();
    cmsHTRANSFORM t = cmsCreateTransform(s, TYPE_RGB_8, p, TYPE_RGB_8, INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE);
    cmsCloseProfile(s);
    if (!t) return false;
    bool same = true;
    for (int r = 0; r < 256 && same; r += 15)
        for (int g = 0; g < 256 && same; g += 15)
            for (int b = 0; b < 256 && same; b += 15) {
                const uint8_t in[3] = {uint8_t(r), uint8_t(g), uint8_t(b)};
                uint8_t out[3];
                cmsDoTransform(t, in, out, 1);
                for (int k = 0; k < 3; ++k)
                    if (std::abs(int(out[k]) - int(in[k])) > 1) same = false;
            }
    cmsDeleteTransform(t);
    return same;
}

}  // namespace

std::shared_ptr<const DisplayTransform> DisplayTransform::create(const uint8_t* icc, size_t size, std::string& err) {
    if (!icc || size < 128 || size > (64u << 20)) {
        err = "not an ICC profile";
        return nullptr;
    }
    cmsHPROFILE p = cmsOpenProfileFromMem(icc, cmsUInt32Number(size));
    if (!p) {
        err = "not an ICC profile";
        return nullptr;
    }
    if (cmsGetColorSpace(p) != cmsSigRgbData) {
        cmsCloseProfile(p);
        err = "not an RGB profile";
        return nullptr;
    }
    std::shared_ptr<DisplayTransform> d(new DisplayTransform);
    char desc[256] = {0};
    cmsGetProfileInfoASCII(p, cmsInfoDescription, "en", "US", desc, sizeof desc);
    d->name_ = desc;
    d->hash_ = fnv(icc, size);
    d->identity_ = isSrgb(p);
    cmsCloseProfile(p);
    if (!d->identity_ && !d->buildTables(icc, size)) {
        err = "the profile cannot be used for display";
        return nullptr;
    }
    return d;
}

namespace {

double srgbToLinear(double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); }
double linearToSrgb(double l) { return l <= 0.0031308 ? l * 12.92 : 1.055 * std::pow(l, 1 / 2.4) - 0.055; }

}  // namespace

// The tables: input curves, the grid and output curves.
bool DisplayTransform::buildTables(const uint8_t* icc, size_t size) {
    constexpr int G = kGrid;
    cmsHPROFILE s = cmsCreate_sRGBProfile();
    cmsHPROFILE p = cmsOpenProfileFromMem(icc, cmsUInt32Number(size));
    cmsHTRANSFORM t = p ? cmsCreateTransform(s, TYPE_RGB_FLT, p, TYPE_RGB_FLT, INTENT_RELATIVE_COLORIMETRIC,
                                             cmsFLAGS_BLACKPOINTCOMPENSATION | cmsFLAGS_NOOPTIMIZE)
                        : nullptr;
    cmsCloseProfile(s);
    if (p) cmsCloseProfile(p);
    if (!t) return false;
    // grey axis
    constexpr int R = 4097;
    std::vector<double> L(R), o[3];
    for (auto& v : o) v.resize(R);
    {
        std::vector<float> in(size_t(R) * 3), out(size_t(R) * 3);
        for (int i = 0; i < R; ++i) {
            const double v = double(i) / (R - 1);  // sRGB-encoded grey
            L[size_t(i)] = srgbToLinear(v);
            for (int k = 0; k < 3; ++k) in[size_t(i) * 3 + size_t(k)] = float(v);
        }
        cmsDoTransform(t, in.data(), out.data(), cmsUInt32Number(R));
        for (int i = 0; i < R; ++i)
            for (int k = 0; k < 3; ++k) o[k][size_t(i)] = std::clamp(double(out[size_t(i) * 3 + size_t(k)]), 0.0, 1.0);
    }
    bool shaped = true;
    for (int k = 0; k < 3 && shaped; ++k)
        for (int i = 1; i < R; ++i)
            if (o[k][size_t(i)] < o[k][size_t(i - 1)]) shaped = false;
    // display value -> linear light, per channel
    std::function<double(int, double)> toLinear = [&](int k, double v) -> double {
        if (!shaped) return v;
        const std::vector<double>& ok = o[k];
        if (v < 0) return -toLinear(k, -v);
        if (v <= ok.front()) return 0.0;
        if (v >= ok.back()) {
            const double slope = (L[R - 1] - L[R - 2]) / std::max(1e-12, ok[R - 1] - ok[R - 2]);
            return 1.0 + (v - ok.back()) * slope;
        }
        const size_t hi = size_t(std::upper_bound(ok.begin(), ok.end(), v) - ok.begin());
        const size_t lo = hi - 1;
        const double span = ok[hi] - ok[lo];
        return span > 0 ? L[lo] + (L[hi] - L[lo]) * (v - ok[lo]) / span : L[lo];
    };
    // matrix profiles
    double inv[9];
    bool matrix = false;
    cmsHTRANSFORM toXYZ = nullptr;
    {
        cmsHPROFILE dp = cmsOpenProfileFromMem(icc, cmsUInt32Number(size));
        if (dp && shaped && cmsIsMatrixShaper(dp)) {
            const auto* cr = static_cast<const cmsCIEXYZ*>(cmsReadTag(dp, cmsSigRedColorantTag));
            const auto* cg = static_cast<const cmsCIEXYZ*>(cmsReadTag(dp, cmsSigGreenColorantTag));
            const auto* cb = static_cast<const cmsCIEXYZ*>(cmsReadTag(dp, cmsSigBlueColorantTag));
            if (cr && cg && cb) {
                const double m[9] = {cr->X, cg->X, cb->X, cr->Y, cg->Y, cb->Y, cr->Z, cg->Z, cb->Z};
                const double det = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) +
                                   m[2] * (m[3] * m[7] - m[4] * m[6]);
                if (std::fabs(det) > 1e-12) {
                    inv[0] = (m[4] * m[8] - m[5] * m[7]) / det, inv[1] = (m[2] * m[7] - m[1] * m[8]) / det;
                    inv[2] = (m[1] * m[5] - m[2] * m[4]) / det, inv[3] = (m[5] * m[6] - m[3] * m[8]) / det;
                    inv[4] = (m[0] * m[8] - m[2] * m[6]) / det, inv[5] = (m[2] * m[3] - m[0] * m[5]) / det;
                    inv[6] = (m[3] * m[7] - m[4] * m[6]) / det, inv[7] = (m[1] * m[6] - m[0] * m[7]) / det;
                    inv[8] = (m[0] * m[4] - m[1] * m[3]) / det;
                    cmsHPROFILE s2 = cmsCreate_sRGBProfile(), xyz = cmsCreateXYZProfile();
                    toXYZ = cmsCreateTransform(s2, TYPE_RGB_DBL, xyz, TYPE_XYZ_DBL, INTENT_RELATIVE_COLORIMETRIC,
                                               cmsFLAGS_NOOPTIMIZE);
                    cmsCloseProfile(s2);
                    cmsCloseProfile(xyz);
                    matrix = toXYZ != nullptr;
                }
            }
        }
        if (dp) cmsCloseProfile(dp);
    }
    // grid nodes, in linear light both sides
    lut_.reset(new float[size_t(G) * G * G * 3]);
    std::vector<float> in(size_t(G) * 3), out(size_t(G) * 3);
    for (int r = 0; r < G; ++r)
        for (int g = 0; g < G; ++g) {
            for (int b = 0; b < G; ++b) {
                const int n[3] = {r, g, b};
                for (int k = 0; k < 3; ++k)
                    in[size_t(b) * 3 + size_t(k)] = float(linearToSrgb(double(n[k]) / (G - 1)));
            }
            float* dst = lut_.get() + (size_t(r) * G + g) * G * 3;
            if (matrix) {
                std::vector<double> rgb(size_t(G) * 3), xyz(size_t(G) * 3);
                for (int i = 0; i < G * 3; ++i) rgb[size_t(i)] = in[size_t(i)];
                cmsDoTransform(toXYZ, rgb.data(), xyz.data(), cmsUInt32Number(G));
                for (int b = 0; b < G; ++b) {
                    const double* x = &xyz[size_t(b) * 3];
                    for (int k = 0; k < 3; ++k)
                        dst[b * 3 + k] = float((inv[3 * k] * x[0] + inv[3 * k + 1] * x[1] + inv[3 * k + 2] * x[2]) * 65535);
                }
                continue;
            }
            cmsDoTransform(t, in.data(), out.data(), cmsUInt32Number(G));
            for (int i = 0; i < G * 3; ++i) dst[i] = float(toLinear(i % 3, double(out[size_t(i)])) * 65535);
        }
    cmsDeleteTransform(t);
    if (toXYZ) cmsDeleteTransform(toXYZ);
    // input: 8-bit sRGB -> cell and fraction of 256
    for (int v = 0; v < 256; ++v) {
        const double f = srgbToLinear(v / 255.0) * (G - 1);
        int i = int(f), frac = int(std::lround((f - i) * 256));
        if (frac == 256) ++i, frac = 0;
        if (i >= G - 1) i = G - 2, frac = 256;
        idx_[v] = uint16_t(i);
        frac_[v] = uint16_t(frac);
    }
    // output: 16-bit linear light -> 8-bit display value per channel
    enc_.reset(new uint8_t[size_t(3) << 16]);
    for (int k = 0; k < 3; ++k) {
        uint8_t* e = enc_.get() + (size_t(k) << 16);
        if (!shaped) {
            for (int v = 0; v < 65536; ++v) e[v] = uint8_t((v * 255 + 32767) / 65535);
            continue;
        }
        size_t j = 0;
        const std::vector<double>& ok = o[k];
        for (int v = 0; v < 65536; ++v) {
            const double l = v / 65535.0;
            while (j + 1 < L.size() && L[j + 1] < l) ++j;
            const size_t hi = std::min(j + 1, L.size() - 1);
            const double span = L[hi] - L[j];
            const double dv = span > 0 ? ok[j] + (ok[hi] - ok[j]) * (l - L[j]) / span : ok[j];
            e[v] = uint8_t(std::clamp(std::lround(dv * 255), 0L, 255L));
        }
    }
    return true;
}

DisplayTransform::~DisplayTransform() = default;

void DisplayTransform::rows(uint32_t* px, int w, int h, int stride) const {
    constexpr int G = kGrid;
    constexpr int S = G * G * 3, T = G * 3;  // strides of r and g in the grid
    const float* L = lut_.get();
    const uint8_t* E = enc_.get();
    uint32_t lastIn = 0, lastOut = 0;
    bool have = false;
    for (int y = 0; y < h; ++y) {
        uint32_t* row = px + size_t(y) * size_t(stride);
        for (int x = 0; x < w; ++x) {
            const uint32_t c = row[x];
            if (have && (c & 0xffffff) == lastIn) {
                row[x] = (c & 0xff000000u) | lastOut;
                continue;
            }
            const uint32_t r8 = c & 0xff, g8 = c >> 8 & 0xff, b8 = c >> 16 & 0xff;
            const int ir = idx_[r8], ig = idx_[g8], ib = idx_[b8];
            const int dr = frac_[r8], dg = frac_[g8], db = frac_[b8];
            const float* c0 = L + ir * S + ig * T + ib * 3;
            const float* c1;
            const float* c2;
            int w0, w1, w2, w3;
            if (dr >= dg) {
                if (dg >= db) c1 = c0 + S, c2 = c0 + S + T, w0 = 256 - dr, w1 = dr - dg, w2 = dg - db, w3 = db;
                else if (dr >= db) c1 = c0 + S, c2 = c0 + S + 3, w0 = 256 - dr, w1 = dr - db, w2 = db - dg, w3 = dg;
                else c1 = c0 + 3, c2 = c0 + S + 3, w0 = 256 - db, w1 = db - dr, w2 = dr - dg, w3 = dg;
            } else {
                if (dr >= db) c1 = c0 + T, c2 = c0 + S + T, w0 = 256 - dg, w1 = dg - dr, w2 = dr - db, w3 = db;
                else if (dg >= db) c1 = c0 + T, c2 = c0 + T + 3, w0 = 256 - dg, w1 = dg - db, w2 = db - dr, w3 = dr;
                else c1 = c0 + 3, c2 = c0 + T + 3, w0 = 256 - db, w1 = db - dg, w2 = dg - dr, w3 = dr;
            }
            const float* c3 = c0 + S + T + 3;
            const float f0 = float(w0) / 256, f1 = float(w1) / 256, f2 = float(w2) / 256, f3 = float(w3) / 256;
            uint32_t out = 0;
            for (int k = 0; k < 3; ++k) {
                const float v = c0[k] * f0 + c1[k] * f1 + c2[k] * f2 + c3[k] * f3;  // linear light, 0..65535
                const uint32_t i = v <= 0 ? 0u : v >= 65535 ? 65535u : uint32_t(v + 0.5f);
                out |= uint32_t(E[(size_t(k) << 16) | i]) << (8 * k);
            }
            lastIn = c & 0xffffff, lastOut = out, have = true;
            row[x] = (c & 0xff000000u) | out;
        }
    }
}

void DisplayTransform::apply(uint32_t* px, int w, int h, int stride, int threads) const {
    if (identity_ || !lut_ || w <= 0 || h <= 0) return;
    const int n = std::clamp(std::min(threads, int(size_t(w) * size_t(h) / 200000)), 1, 64);
    if (n <= 1) return rows(px, w, h, stride);
    std::vector<std::thread> ts;
    const int band = (h + n - 1) / n;
    for (int i = 1; i < n; ++i) {
        const int y0 = i * band, y1 = std::min(h, y0 + band);
        if (y0 < y1) ts.emplace_back([=, this] { rows(px + size_t(y0) * size_t(stride), w, y1 - y0, stride); });
    }
    rows(px, w, std::min(h, band), stride);
    for (auto& t : ts) t.join();
}

void DisplayTransform::applyAny(uint32_t* px, int w, int h, int stride, bool premultiplied) const {
    if (identity_ || !lut_ || w <= 0 || h <= 0) return;
    if (!premultiplied) return apply(px, w, h, stride);
    std::vector<uint32_t> row(static_cast<size_t>(w));
    for (int y = 0; y < h; ++y) {
        uint32_t* r = px + size_t(y) * size_t(stride);
        bool opaque = true;
        for (int x = 0; x < w; ++x) {
            const uint32_t c = r[x], a = c >> 24;
            if (a == 255) {
                row[size_t(x)] = c;
                continue;
            }
            opaque = false;
            if (a == 0) {
                row[size_t(x)] = 0;
                continue;
            }
            auto un = [&](uint32_t v) { return std::min<uint32_t>(255, (v * 255 + a / 2) / a); };
            row[size_t(x)] = un(c & 0xff) | un(c >> 8 & 0xff) << 8 | un(c >> 16 & 0xff) << 16 | a << 24;
        }
        if (opaque) {
            apply(r, w, 1, w);
            continue;
        }
        apply(row.data(), w, 1, w);
        for (int x = 0; x < w; ++x) {
            const uint32_t c = row[size_t(x)], a = c >> 24;
            auto pm = [&](uint32_t v) { return (v * a + 127) / 255; };
            r[x] = pm(c & 0xff) | pm(c >> 8 & 0xff) << 8 | pm(c >> 16 & 0xff) << 16 | a << 24;
        }
    }
}

}  // namespace leyenda
