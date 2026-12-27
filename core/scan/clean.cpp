// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "scan/clean.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "scan/textlines.h"

namespace leyenda::scan {

namespace {

// Radii in page units: the paper's brightness from the lightest pixel within kPaper (wider than the strokes of
// bold headings), smoothed over as much again; the threshold from the mean and spread within kWindow; specks
// (smaller than kSpeck across) kept when ink lies within kNear (dots, accents, decimal points).
constexpr double kPaper = 6, kWindow = 10, kSpeck = 1, kNear = 1.5;
constexpr double kK = 0.2, kR = 128;
constexpr uint32_t kMinPaper = 128;  // grey
constexpr int kSolid = 96;           // evened grey below this is ink whatever its surroundings

// Windows stop growing past kMaxScale pixels per unit: deep zooms cost no more, and every window sum of squares
// stays below 2^32, so 32-bit integral images (wrapping) give exact box sums.
constexpr double kMaxScale = 12;

int px(double units, double scale) { return std::max(1, int(std::ceil(units * std::min(scale, kMaxScale)))); }

// Lightest value within r along a line of n values, in[i * step] -> out[i * step].
void runMax(const uint8_t* in, uint8_t* out, int n, size_t step, int r, std::vector<int>& dq) {
    dq.resize(size_t(n));
    int head = 0, tail = 0, next = 0;
    for (int i = 0; i < n; ++i) {
        const int hi = std::min(n - 1, i + r);
        for (; next <= hi; ++next) {
            while (tail > head && in[size_t(dq[size_t(tail - 1)]) * step] <= in[size_t(next) * step]) --tail;
            dq[size_t(tail++)] = next;
        }
        while (dq[size_t(head)] < i - r) ++head;
        out[size_t(i) * step] = in[size_t(dq[size_t(head)]) * step];
    }
}

template <class T>
std::vector<T> integral(const std::vector<uint8_t>& g, int W, int H, bool square) {
    std::vector<T> s(size_t(W + 1) * size_t(H + 1), 0);
    for (int y = 0; y < H; ++y) {
        T row = 0;
        for (int x = 0; x < W; ++x) {
            const T v = g[size_t(y) * size_t(W) + size_t(x)];
            row += square ? v * v : v;
            s[size_t(y + 1) * size_t(W + 1) + size_t(x + 1)] = s[size_t(y) * size_t(W + 1) + size_t(x + 1)] + row;
        }
    }
    return s;
}

template <class T>
T boxSum(const std::vector<T>& s, int W, int x0, int y0, int x1, int y1) {  // [x0, x1) x [y0, y1)
    const size_t w = size_t(W + 1);
    return s[size_t(y1) * w + size_t(x1)] - s[size_t(y0) * w + size_t(x1)] - s[size_t(y1) * w + size_t(x0)] +
           s[size_t(y0) * w + size_t(x0)];
}

int findRoot(std::vector<int>& p, int i) {
    while (p[size_t(i)] != i) i = p[size_t(i)] = p[size_t(p[size_t(i)])];
    return i;
}

}  // namespace

double skewOf(const uint8_t* grey, int w, int h, size_t stride) {
    TextLines t;
    findTextLines(grey, w, h, stride, t);
    std::vector<std::pair<float, float>> v;  // slope, weight
    float all = 0;
    for (const Line& l : t.lines) {
        const float len = l.x1 - l.x0;
        if (l.words < 2 || len < 8 * l.xHeight) continue;
        v.emplace_back(l.b, len);
        all += len;
    }
    if (v.size() < 3) return 0;
    std::sort(v.begin(), v.end());
    float acc = 0;
    double b = 0;
    for (const auto& [s, wt] : v)
        if ((acc += wt) >= 0.5f * all) {
            b = s;
            break;
        }
    if (std::fabs(b) < 0.0009) return 0;
    return std::clamp(b, -0.14, 0.14);
}

int cleanMargin(double scale) { return px(kWindow + 2 * kPaper + kNear + kSpeck, scale) + 2; }

void cleanBW(const uint32_t* src, int W, int H, int srcStride, int margin, double scale, uint32_t* dst, int dstStride,
             const double* toSrc, const double* box) {
    const int w = W - 2 * margin, h = H - 2 * margin;
    if (w <= 0 || h <= 0) return;
    const size_t N = size_t(W) * size_t(H);
    std::vector<uint8_t> g(N);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const uint32_t c = src[size_t(y) * size_t(srcStride) + size_t(x)];
            g[size_t(y) * size_t(W) + size_t(x)] =
                uint8_t((299 * (c & 0xff) + 587 * (c >> 8 & 0xff) + 114 * (c >> 16 & 0xff) + 500) / 1000);
        }
    // Off the page: pixels whose page point lies outside the box (turned in by straightening).
    std::vector<uint8_t> off;
    if (toSrc && box) {
        const double a = toSrc[0], b = toSrc[1], c = toSrc[2], d = toSrc[3], det = a * d - b * c;
        if (std::fabs(det) > 0) {
            off.assign(N, 0);
            const double ia = d / det, ib = -b / det, ic = -c / det, id = a / det;
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    const double X = x + 0.5 - toSrc[4], Y = y + 0.5 - toSrc[5];
                    const double u = ia * X + ic * Y, v = ib * X + id * Y;
                    if (u < box[0] || u > box[2] || v < box[1] || v > box[3]) {
                        off[size_t(y) * size_t(W) + size_t(x)] = 1;
                        g[size_t(y) * size_t(W) + size_t(x)] = 0;  // never the lightest: not paper
                    }
                }
        }
    }
    // The paper: lightest within rp (rows then columns), smoothed by a box of the same radius.
    const int rp = px(kPaper, scale);
    std::vector<uint8_t> t(N), bg(N);
    std::vector<int> dq;
    for (int y = 0; y < H; ++y) runMax(&g[size_t(y) * size_t(W)], &t[size_t(y) * size_t(W)], W, 1, rp, dq);
    for (int x = 0; x < W; ++x) runMax(&t[size_t(x)], &bg[size_t(x)], H, size_t(W), rp, dq);
    {
        const std::vector<uint32_t> s = integral<uint32_t>(bg, W, H, false);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const int x0 = std::max(0, x - rp), x1 = std::min(W, x + rp + 1);
                const int y0 = std::max(0, y - rp), y1 = std::min(H, y + rp + 1);
                const uint32_t n = uint32_t((x1 - x0) * (y1 - y0));
                // never darker than mid grey: inside a large dark area the lightest pixel is not paper
                const uint32_t paper = std::max<uint32_t>(kMinPaper, (boxSum(s, W, x0, y0, x1, y1) + n / 2) / n);
                const size_t i = size_t(y) * size_t(W) + size_t(x);
                t[i] = !off.empty() && off[i] ? 255 : uint8_t(std::min<uint32_t>(255, (uint32_t(g[i]) * 255 + paper / 2) / paper));
            }
    }
    std::vector<uint8_t>().swap(g);
    std::vector<uint8_t>().swap(bg);
    // Sauvola on the evened grey: dark below m (1 + k (s / R - 1)) over the window, and below 200; very dark
    // pixels are ink even inside large dark areas, where the window sees no paper.
    const int rw = px(kWindow, scale);
    std::vector<uint8_t> ink(N, 0);
    {
        const std::vector<uint32_t> s1 = integral<uint32_t>(t, W, H, false), s2 = integral<uint32_t>(t, W, H, true);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const size_t i = size_t(y) * size_t(W) + size_t(x);
                if (t[i] >= 200) continue;
                if (t[i] < kSolid) {
                    ink[i] = 1;
                    continue;
                }
                const int x0 = std::max(0, x - rw), x1 = std::min(W, x + rw + 1);
                const int y0 = std::max(0, y - rw), y1 = std::min(H, y + rw + 1);
                const double n = double(x1 - x0) * double(y1 - y0);
                const double m = double(boxSum(s1, W, x0, y0, x1, y1)) / n;
                const double v = std::max(0.0, double(boxSum(s2, W, x0, y0, x1, y1)) / n - m * m);
                if (double(t[i]) < m * (1 + kK * (std::sqrt(v) / kR - 1))) ink[i] = 1;
            }
    }
    // Specks: components smaller than kSpeck across, with no larger ink within kNear, become paper.
    const double sc = std::min(scale, kMaxScale);
    const int speck = std::max(2, int(kSpeck * sc * kSpeck * sc));
    std::vector<int> label(N, -1), parent, area;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const size_t i = size_t(y) * size_t(W) + size_t(x);
            if (!ink[i]) continue;
            int l = -1;
            const int nx[4] = {x - 1, x - 1, x, x + 1}, ny[4] = {y, y - 1, y - 1, y - 1};
            for (int k = 0; k < 4; ++k) {
                if (nx[k] < 0 || nx[k] >= W || ny[k] < 0) continue;
                const int o = label[size_t(ny[k]) * size_t(W) + size_t(nx[k])];
                if (o < 0) continue;
                if (l < 0) l = findRoot(parent, o);
                else {
                    const int a = findRoot(parent, o);
                    if (a != l) parent[size_t(std::max(a, l))] = std::min(a, l), l = std::min(a, l);
                }
            }
            if (l < 0) l = int(parent.size()), parent.push_back(l);
            label[i] = l;
        }
    area.assign(parent.size(), 0);
    for (size_t i = 0; i < N; ++i)
        if (label[i] >= 0) ++area[size_t(label[i] = findRoot(parent, label[i]))];
    std::vector<uint8_t> big(N, 0);
    for (size_t i = 0; i < N; ++i) big[i] = label[i] >= 0 && area[size_t(label[i])] > speck;
    const int rn = px(kNear, scale);
    const std::vector<uint32_t> sb = integral<uint32_t>(big, W, H, false);
    std::vector<uint8_t> keep(parent.size(), 0);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const size_t i = size_t(y) * size_t(W) + size_t(x);
            if (label[i] < 0 || big[i] || keep[size_t(label[i])]) continue;
            const int x0 = std::max(0, x - rn), x1 = std::min(W, x + rn + 1);
            const int y0 = std::max(0, y - rn), y1 = std::min(H, y + rn + 1);
            if (boxSum(sb, W, x0, y0, x1, y1) > 0) keep[size_t(label[i])] = 1;
        }
    for (int y = 0; y < h; ++y) {
        uint32_t* out = dst + size_t(y) * size_t(dstStride);
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y + margin) * size_t(W) + size_t(x + margin);
            const bool black = label[i] >= 0 && (big[i] || keep[size_t(label[i])]);
            out[x] = black ? 0xff000000u : 0xffffffffu;
        }
    }
}

}  // namespace leyenda::scan
