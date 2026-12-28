// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "scan/tinycnn.h"

#include <algorithm>

namespace leyenda::scan {

namespace {

// 3x3 convolution with zero padding, then ReLU. in: cin x n x n, out: cout x n x n.
void conv(const float* in, int cin, int n, const float* k, const float* b, int cout, float* out) {
    for (int o = 0; o < cout; ++o) {
        float* op = out + size_t(o) * n * n;
        for (int i = 0; i < n * n; ++i) op[i] = b[o];
        for (int c = 0; c < cin; ++c) {
            const float* ip = in + size_t(c) * n * n;
            const float* kk = k + (size_t(o) * cin + c) * 9;
            for (int y = 0; y < n; ++y)
                for (int dy = -1; dy <= 1; ++dy) {
                    const int sy = y + dy;
                    if (sy < 0 || sy >= n) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        const float kv = kk[(dy + 1) * 3 + dx + 1];
                        const int x0 = std::max(0, -dx), x1 = std::min(n, n - dx);
                        const float* src = ip + size_t(sy) * n + dx;
                        float* dst = op + size_t(y) * n;
                        for (int x = x0; x < x1; ++x) dst[x] += kv * src[x];
                    }
                }
        }
        for (int i = 0; i < n * n; ++i) op[i] = std::max(op[i], 0.f);
    }
}

// 2x2 max pooling: c x n x n to c x n/2 x n/2, with the index of each maximum.
void pool(const float* in, int c, int n, float* out, int* arg) {
    const int h = n / 2;
    for (int ch = 0; ch < c; ++ch)
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < h; ++x) {
                const size_t base = size_t(ch) * n * n;
                int best = int(base + size_t(2 * y) * n + 2 * x);
                for (int k = 1; k < 4; ++k) {
                    const int i = int(base + size_t(2 * y + k / 2) * n + 2 * x + k % 2);
                    if (in[i] > in[best]) best = i;
                }
                const size_t o = size_t(ch) * h * h + size_t(y) * h + x;
                out[o] = in[best];
                if (arg) arg[o] = best;
            }
}

// Gradient of conv(): dOut over the post-ReLU output 'out'; adds to dK, dB and (when dIn) dIn.
void convBack(const float* in, int cin, int n, const float* k, int cout, const float* out, float* dOut, float* dK,
              float* dB, float* dIn) {
    for (int o = 0; o < cout; ++o) {
        float* g = dOut + size_t(o) * n * n;
        const float* op = out + size_t(o) * n * n;
        for (int i = 0; i < n * n; ++i)
            if (op[i] <= 0.f) g[i] = 0.f;
        float sb = 0;
        for (int i = 0; i < n * n; ++i) sb += g[i];
        dB[o] += sb;
        for (int c = 0; c < cin; ++c) {
            const float* ip = in + size_t(c) * n * n;
            const float* kk = k + (size_t(o) * cin + c) * 9;
            float* dk = dK + (size_t(o) * cin + c) * 9;
            float* di = dIn ? dIn + size_t(c) * n * n : nullptr;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    const int x0 = std::max(0, -dx), x1 = std::min(n, n - dx);
                    const float kv = kk[(dy + 1) * 3 + dx + 1];
                    float acc = 0;
                    for (int y = 0; y < n; ++y) {
                        const int sy = y + dy;
                        if (sy < 0 || sy >= n) continue;
                        const float* src = ip + size_t(sy) * n + dx;
                        const float* gg = g + size_t(y) * n;
                        for (int x = x0; x < x1; ++x) acc += gg[x] * src[x];
                        if (di) {
                            float* d = di + size_t(sy) * n + dx;
                            for (int x = x0; x < x1; ++x) d[x] += gg[x] * kv;
                        }
                    }
                    dk[(dy + 1) * 3 + dx + 1] += acc;
                }
        }
    }
}

struct Layout {
    const float *k1, *b1, *k2, *b2, *k3, *b3, *wd, *bd, *wo, *bo;
};

template <class F>
Layout layout(F* w) {
    Layout l;
    using T = TinyCnn;
    const float* p = w;
    l.k1 = p, p += T::kC1 * 9;
    l.b1 = p, p += T::kC1;
    l.k2 = p, p += T::kC2 * T::kC1 * 9;
    l.b2 = p, p += T::kC2;
    l.k3 = p, p += T::kC3 * T::kC2 * 9;
    l.b3 = p, p += T::kC3;
    l.wd = p, p += T::kHidden * T::kC3 * 16;
    l.bd = p, p += T::kHidden;
    l.wo = p, p += T::kHidden;
    l.bo = p;
    return l;
}

}  // namespace

float TinyCnn::forward(const float* w, const float* in, Trace* t) {
    Trace local;
    Trace& r = t ? *t : local;
    const Layout L = layout(w);
    r.in.assign(in, in + kIn * kIn);
    r.a1.resize(size_t(kC1) * 32 * 32), r.p1.resize(size_t(kC1) * 16 * 16), r.m1.resize(r.p1.size());
    r.a2.resize(size_t(kC2) * 16 * 16), r.p2.resize(size_t(kC2) * 8 * 8), r.m2.resize(r.p2.size());
    r.a3.resize(size_t(kC3) * 8 * 8), r.p3.resize(size_t(kC3) * 4 * 4), r.m3.resize(r.p3.size());
    r.h.resize(kHidden);
    conv(r.in.data(), 1, 32, L.k1, L.b1, kC1, r.a1.data());
    pool(r.a1.data(), kC1, 32, r.p1.data(), r.m1.data());
    conv(r.p1.data(), kC1, 16, L.k2, L.b2, kC2, r.a2.data());
    pool(r.a2.data(), kC2, 16, r.p2.data(), r.m2.data());
    conv(r.p2.data(), kC2, 8, L.k3, L.b3, kC3, r.a3.data());
    pool(r.a3.data(), kC3, 8, r.p3.data(), r.m3.data());
    const int nd = kC3 * 16;
    float out = L.bo[0];
    for (int j = 0; j < kHidden; ++j) {
        float s = L.bd[j];
        const float* wr = L.wd + size_t(j) * nd;
        for (int i = 0; i < nd; ++i) s += wr[i] * r.p3[size_t(i)];
        r.h[size_t(j)] = std::max(s, 0.f);
        out += L.wo[j] * r.h[size_t(j)];
    }
    r.out = out;
    return out;
}

void TinyCnn::backward(const float* w, const Trace& t, float dOut, float* grad) {
    const Layout L = layout(w);
    Layout G = layout(static_cast<const float*>(grad));
    auto mut = [](const float* p) { return const_cast<float*>(p); };
    const int nd = kC3 * 16;
    mut(G.bo)[0] += dOut;
    std::vector<float> dp3(size_t(nd), 0.f);
    for (int j = 0; j < kHidden; ++j) {
        mut(G.wo)[j] += dOut * t.h[size_t(j)];
        if (t.h[size_t(j)] <= 0.f) continue;
        const float dh = dOut * L.wo[j];
        mut(G.bd)[j] += dh;
        const float* wr = L.wd + size_t(j) * nd;
        float* gw = mut(G.wd) + size_t(j) * nd;
        for (int i = 0; i < nd; ++i) {
            gw[i] += dh * t.p3[size_t(i)];
            dp3[size_t(i)] += dh * wr[i];
        }
    }
    std::vector<float> da3(t.a3.size(), 0.f), dp2(t.p2.size(), 0.f), da2(t.a2.size(), 0.f), dp1(t.p1.size(), 0.f),
        da1(t.a1.size(), 0.f);
    for (size_t i = 0; i < dp3.size(); ++i) da3[size_t(t.m3[i])] += dp3[i];
    convBack(t.p2.data(), kC2, 8, L.k3, kC3, t.a3.data(), da3.data(), mut(G.k3), mut(G.b3), dp2.data());
    for (size_t i = 0; i < dp2.size(); ++i) da2[size_t(t.m2[i])] += dp2[i];
    convBack(t.p1.data(), kC1, 16, L.k2, kC2, t.a2.data(), da2.data(), mut(G.k2), mut(G.b2), dp1.data());
    for (size_t i = 0; i < dp1.size(); ++i) da1[size_t(t.m1[i])] += dp1[i];
    convBack(t.in.data(), 1, 32, L.k1, kC1, t.a1.data(), da1.data(), mut(G.k1), mut(G.b1), nullptr);
}

}  // namespace leyenda::scan
