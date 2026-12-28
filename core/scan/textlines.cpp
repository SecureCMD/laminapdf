// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "scan/textlines.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace leyenda::scan {

namespace {

// ---- binarisation ---------------------------------------------------------------------------------------
// Sauvola's threshold, T = m (1 + k (s / R - 1)) over a window of about 5 x 5 blocks of 16 px, from block sums
// (memory a few bytes per block); each pixel's threshold interpolated between the blocks' centres. R, the
// spread of black ink on white paper (128), is taken from the window's own contrast when that is lower (half
// its darkest to lightest range), so that light ink on paper is found as dark ink is: what counts is contrast
// with the paper, not darkness.
constexpr int kBlock = 16, kRadius = 2;
constexpr float kK = 0.3f, kR = 128.f, kMinR = 16.f;

struct Run {
    int x0, x1, y;  // [x0, x1) on row y
    int label;
};

int find(std::vector<int>& p, int i) {
    while (p[size_t(i)] != i) {
        p[size_t(i)] = p[size_t(p[size_t(i)])];
        i = p[size_t(i)];
    }
    return i;
}

void unite(std::vector<int>& p, int a, int b) {
    a = find(p, a), b = find(p, b);
    if (a != b) p[size_t(std::max(a, b))] = std::min(a, b);  // the smaller label stays: deterministic
}

// The dark runs of every row, labelled by 8-connected component (labels from 0, dense), and the count.
int darkRuns(const uint8_t* g, int w, int h, size_t stride, std::vector<Run>& runs) {
    const int gw = (w + kBlock - 1) / kBlock, gh = (h + kBlock - 1) / kBlock;
    // integral sums over blocks
    std::vector<double> S(size_t(gw + 1) * size_t(gh + 1), 0), Q(S.size(), 0), N(S.size(), 0);
    std::vector<uint8_t> lo(size_t(gw) * size_t(gh)), hi(lo.size());  // each block's darkest and lightest
    auto at = [&](std::vector<double>& v, int bx, int by) -> double& { return v[size_t(by) * size_t(gw + 1) + size_t(bx)]; };
    for (int by = 0; by < gh; ++by)
        for (int bx = 0; bx < gw; ++bx) {
            double s = 0, q = 0;
            uint8_t mn = 255, mx = 0;
            const int x1 = std::min(w, (bx + 1) * kBlock), y1 = std::min(h, (by + 1) * kBlock);
            for (int y = by * kBlock; y < y1; ++y) {
                const uint8_t* r = g + size_t(y) * stride;
                for (int x = bx * kBlock; x < x1; ++x) {
                    s += r[x], q += double(r[x]) * r[x];
                    mn = std::min(mn, r[x]), mx = std::max(mx, r[x]);
                }
            }
            lo[size_t(by) * size_t(gw) + size_t(bx)] = mn;
            hi[size_t(by) * size_t(gw) + size_t(bx)] = mx;
            const double n = double(x1 - bx * kBlock) * double(y1 - by * kBlock);
            at(S, bx + 1, by + 1) = s + at(S, bx, by + 1) + at(S, bx + 1, by) - at(S, bx, by);
            at(Q, bx + 1, by + 1) = q + at(Q, bx, by + 1) + at(Q, bx + 1, by) - at(Q, bx, by);
            at(N, bx + 1, by + 1) = n + at(N, bx, by + 1) + at(N, bx + 1, by) - at(N, bx, by);
        }
    std::vector<float> T(size_t(gw) * size_t(gh));
    for (int by = 0; by < gh; ++by)
        for (int bx = 0; bx < gw; ++bx) {
            const int ax = std::max(0, bx - kRadius), ay = std::max(0, by - kRadius);
            const int cx = std::min(gw, bx + kRadius + 1), cy = std::min(gh, by + kRadius + 1);
            auto box = [&](std::vector<double>& v) { return at(v, cx, cy) - at(v, ax, cy) - at(v, cx, ay) + at(v, ax, ay); };
            const double n = box(N), m = box(S) / n, var = std::max(0.0, box(Q) / n - m * m);
            int mn = 255, mx = 0;
            for (int yy = ay; yy < cy; ++yy)
                for (int xx = ax; xx < cx; ++xx) {
                    mn = std::min<int>(mn, lo[size_t(yy) * size_t(gw) + size_t(xx)]);
                    mx = std::max<int>(mx, hi[size_t(yy) * size_t(gw) + size_t(xx)]);
                }
            const float R = std::clamp(kR * float(mx - mn) / 255.f, kMinR, kR);
            T[size_t(by) * size_t(gw) + size_t(bx)] = float(m * (1 + kK * (std::sqrt(var) / R - 1)));
        }
    // Per row: the thresholds interpolated between block centres, then the runs below them.
    std::vector<float> row(static_cast<size_t>(w));
    std::vector<int> parent;
    runs.clear();
    size_t prev0 = 0, prev1 = 0;
    for (int y = 0; y < h; ++y) {
        const float fy = std::clamp((float(y) + 0.5f) / kBlock - 0.5f, 0.f, float(gh - 1));
        const int y0 = int(fy), y1 = std::min(gh - 1, y0 + 1);
        const float ty = fy - float(y0);
        for (int x = 0; x < w; ++x) {
            const float fx = std::clamp((float(x) + 0.5f) / kBlock - 0.5f, 0.f, float(gw - 1));
            const int x0 = int(fx), x1 = std::min(gw - 1, x0 + 1);
            const float tx = fx - float(x0);
            const float* t0 = &T[size_t(y0) * size_t(gw)];
            const float* t1 = &T[size_t(y1) * size_t(gw)];
            const float a = t0[x0] + (t0[x1] - t0[x0]) * tx, b = t1[x0] + (t1[x1] - t1[x0]) * tx;
            row[size_t(x)] = a + (b - a) * ty;
        }
        const uint8_t* r = g + size_t(y) * stride;
        const size_t cur0 = runs.size();
        for (int x = 0; x < w;) {
            if (float(r[x]) >= row[size_t(x)]) { ++x; continue; }
            int e = x + 1;
            while (e < w && float(r[e]) < row[size_t(e)]) ++e;
            const int label = int(parent.size());
            parent.push_back(label);
            runs.push_back({x, e, y, label});
            x = e;
        }
        // 8-connected to the runs of the row above that touch, diagonals included
        size_t p = prev0;
        for (size_t i = cur0; i < runs.size(); ++i) {
            while (p < prev1 && runs[p].x1 < runs[i].x0) ++p;
            for (size_t q = p; q < prev1 && runs[q].x0 <= runs[i].x1; ++q) unite(parent, runs[q].label, runs[i].label);
        }
        prev0 = cur0, prev1 = runs.size();
    }
    // dense labels in order of first appearance
    std::vector<int> dense(parent.size(), -1);
    int n = 0;
    for (Run& u : runs) {
        const int root = find(parent, u.label);
        if (dense[size_t(root)] < 0) dense[size_t(root)] = n++;
        u.label = dense[size_t(root)];
    }
    return n;
}

// ---- components and lines -------------------------------------------------------------------------------
struct Comp {
    int x0, y0, x1, y1;  // [x0, x1) x [y0, y1)
    int area, runs = 0;
    float cx() const { return 0.5f * float(x0 + x1); }
    float cy() const { return 0.5f * float(y0 + y1); }
    int w() const { return x1 - x0; }
    int h() const { return y1 - y0; }
};

float median(std::vector<float> v) {
    if (v.empty()) return 0;
    const size_t k = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + ptrdiff_t(k), v.end());
    return v[k];
}

float quantile(std::vector<float> v, float q) {
    if (v.empty()) return 0;
    const size_t k = std::min(v.size() - 1, size_t(q * float(v.size())));
    std::nth_element(v.begin(), v.begin() + ptrdiff_t(k), v.end());
    return v[k];
}

struct Group {
    std::vector<int> comps;  // text-sized components
    float right, yc, h;      // right edge, centre and height near it
    int x0, y0, x1, y1;
};

void grow(Group& g, const Comp& c) {
    g.x0 = std::min(g.x0, c.x0), g.y0 = std::min(g.y0, c.y0), g.x1 = std::max(g.x1, c.x1), g.y1 = std::max(g.y1, c.y1);
}

// The quad of points (px, py) turned with a baseline of slope b: their extent along the line and across it.
Quad quadOf(const std::vector<float>& px, const std::vector<float>& py, float b) {
    const float n = std::sqrt(1 + b * b), ux = 1 / n, uy = b / n;  // along the line; across: (-uy, ux), downwards
    float t0 = 1e30f, t1 = -1e30f, s0 = 1e30f, s1 = -1e30f;
    for (size_t i = 0; i < px.size(); ++i) {
        const float t = px[i] * ux + py[i] * uy, s = -px[i] * uy + py[i] * ux;
        t0 = std::min(t0, t), t1 = std::max(t1, t), s0 = std::min(s0, s), s1 = std::max(s1, s);
    }
    auto pt = [&](float t, float s, float& x, float& y) { x = t * ux - s * uy, y = t * uy + s * ux; };
    Quad q;
    pt(t0, s1, q.x[0], q.y[0]);  // bottom-left
    pt(t1, s1, q.x[1], q.y[1]);  // bottom-right
    pt(t1, s0, q.x[2], q.y[2]);  // top-right
    pt(t0, s0, q.x[3], q.y[3]);  // top-left
    return q;
}

std::vector<Comp> compsOf(const std::vector<Run>& runs, int n, int w, int h) {
    std::vector<Comp> comps(size_t(n), Comp{w, h, -1, -1, 0, 0});
    for (const Run& u : runs) {
        Comp& c = comps[size_t(u.label)];
        c.x0 = std::min(c.x0, u.x0), c.x1 = std::max(c.x1, u.x1);
        c.y0 = std::min(c.y0, u.y), c.y1 = std::max(c.y1, u.y + 1);
        c.area += u.x1 - u.x0;
        ++c.runs;
    }
    return comps;
}

// Candidates for letters: not specks, not rules (long and thin), not larger than a fifth of the image.
std::vector<int> candidatesOf(const std::vector<Comp>& comps, int w, int h) {
    const int maxH = std::max(8, h / 5);
    std::vector<int> cand;
    for (int i = 0; i < int(comps.size()); ++i) {
        const Comp& c = comps[size_t(i)];
        if (c.area < 3 || c.h() < 2 || c.h() > maxH || c.w() > 20 * c.h() || c.w() > std::max(8, w / 2)) continue;
        // Letters are drawn with strokes thin for their height: the mean dark run across a row (about the
        // stroke width, more for bars) is under half the height. Blobs of pictures are not.
        if (c.h() >= 8 && 2 * c.area > c.runs * c.h()) continue;
        cand.push_back(i);
    }
    return cand;
}

// The slope of most text: the one along which the bottoms of the letters pile up most (a projection profile
// over slopes within about 15 degrees, bins a quarter of the usual letter height). 0 without letters.
float slopeOf(const std::vector<Comp>& comps, const std::vector<int>& cand, int w, int h) {
    if (cand.size() < 8) return 0;
    std::vector<float> hs;
    hs.reserve(cand.size());
    for (int i : cand) hs.push_back(float(comps[size_t(i)].h()));
    const float bin = std::max(1.f, 0.25f * median(hs));
    constexpr float kMax = 0.27f, kStep = 0.004f;
    const int steps = int(std::lround(kMax / kStep));
    const float span = float(h) + 2 * kMax * float(w) + 2;  // y - t x + kMax w + 1 for every slope t
    std::vector<int> count(size_t(span / bin) + 2);
    float best = 0;
    double bestScore = -1;
    for (int k = 0; k <= 2 * steps; ++k) {
        // 0 first, then outwards: on a tie the flatter slope stays
        const int j = (k + 1) / 2 * (k % 2 ? 1 : -1);
        const float t = float(j) * kStep;
        std::fill(count.begin(), count.end(), 0);
        double score = 0;
        for (int i : cand) {
            const Comp& c = comps[size_t(i)];
            const float y = float(c.y1) - t * c.cx() + kMax * float(w) + 1;
            int& m = count[size_t(std::clamp(int(y / bin), 0, int(count.size()) - 1))];
            score += 2 * m + 1;  // the sum of the squared counts, grown as it goes
            ++m;
        }
        if (score > bestScore) bestScore = score, best = t;
    }
    return best;
}

void linesIn(const uint8_t* grey, int w, int h, size_t stride, const std::vector<Run>& runs, int n,
             std::vector<Comp>& comps, TextLines& out) {
    std::vector<int> cand = candidatesOf(comps, w, h);
    std::sort(cand.begin(), cand.end(), [&](int a, int b) {
        const Comp &p = comps[size_t(a)], &q = comps[size_t(b)];
        return p.x0 != q.x0 ? p.x0 < q.x0 : p.y0 < q.y0;
    });
    // Left to right, each component joins the line it continues: a similar height, its centre near the line's,
    // the gap under 2.5 heights.
    std::vector<Group> groups;
    std::vector<size_t> live;  // groups a later component may still join (components come left to right)
    for (int i : cand) {
        const Comp& c = comps[size_t(i)];
        int best = -1;
        float bestD = 0;
        size_t keep = 0;
        for (size_t k : live)
            if (!(float(c.x0) - groups[k].right > 2.5f * groups[k].h)) live[keep++] = k;
        live.resize(keep);
        for (size_t k : live) {
            const Group& g = groups[k];
            const float ch = float(c.h());
            if (ch > 2.2f * g.h || ch < 0.45f * g.h) continue;
            const float hh = std::max(ch, g.h), d = std::fabs(c.cy() - g.yc);
            if (d >= 0.4f * hh) continue;
            const float gap = float(c.x0) - g.right;
            if (gap > 2.5f * g.h || gap < -1.5f * hh) continue;
            if (best < 0 || d < bestD) best = int(k), bestD = d;
        }
        if (best < 0) {
            groups.push_back({{i}, float(c.x1), c.cy(), float(c.h()), c.x0, c.y0, c.x1, c.y1});
            live.push_back(groups.size() - 1);
            continue;
        }
        Group& g = groups[size_t(best)];
        g.comps.push_back(i);
        g.right = std::max(g.right, float(c.x1));
        g.yc += 0.3f * (c.cy() - g.yc);
        g.h += 0.2f * (float(c.h()) - g.h);
        grow(g, c);
    }
    auto medH = [&](const Group& g) {
        std::vector<float> v;
        for (int i : g.comps) v.push_back(float(comps[size_t(i)].h()));
        return median(v);
    };
    // Pieces of one line split by a wide gap join again: of similar heights, overlapping a lot across, close along.
    // The first such pair left to right joins, then the search starts over. Median heights are kept with the groups
    // (they change only when a group grows), and the search along stops where the gaps get too wide to join.
    std::vector<float> hm(groups.size());
    for (size_t k = 0; k < groups.size(); ++k) hm[k] = groups[k].comps.size() < 2 ? 0.f : medH(groups[k]);
    std::vector<size_t> byLeft(groups.size());
    for (bool merged = true; merged;) {
        merged = false;
        for (size_t k = 0; k < byLeft.size(); ++k) byLeft[k] = k;
        std::sort(byLeft.begin(), byLeft.end(), [&](size_t i, size_t j) {
            const Group &a = groups[i], &b = groups[j];
            if (a.x0 != b.x0) return a.x0 < b.x0;
            return a.y0 != b.y0 ? a.y0 < b.y0 : a.comps.front() < b.comps.front();  // the same on every platform
        });
        for (size_t ia = 0; ia < byLeft.size() && !merged; ++ia) {
            Group& p = groups[byLeft[ia]];
            if (p.comps.size() < 2) continue;
            const float ha = hm[byLeft[ia]];
            for (size_t ib = ia + 1; ib < byLeft.size() && !merged; ++ib) {
                Group& q = groups[byLeft[ib]];
                // further on they start further away still (heights within 1.6 of each other)
                if (float(q.x0 - p.x1) > 2.5f * 1.6f * ha) break;
                if (q.comps.size() < 2) continue;
                const float hb = hm[byLeft[ib]];
                if (hb > 1.6f * ha || ha > 1.6f * hb) continue;
                const float ov = float(std::min(p.y1, q.y1) - std::max(p.y0, q.y0));
                const float hmin = float(std::min(p.y1 - p.y0, q.y1 - q.y0));
                const float gap = float(q.x0 - p.x1);
                if (ov < 0.6f * hmin || gap > 2.5f * std::max(ha, hb) || gap < -0.5f * float(std::min(p.x1 - p.x0, q.x1 - q.x0))) continue;
                p.comps.insert(p.comps.end(), q.comps.begin(), q.comps.end());
                p.x0 = std::min(p.x0, q.x0), p.y0 = std::min(p.y0, q.y0), p.x1 = std::max(p.x1, q.x1), p.y1 = std::max(p.y1, q.y1);
                hm[byLeft[ia]] = medH(p);
                const size_t last = groups.size() - 1, gone = byLeft[ib];
                if (gone != last) groups[gone] = std::move(groups[last]), hm[gone] = hm[last];
                groups.pop_back();
                hm.pop_back();
                byLeft.pop_back();
                merged = true;
            }
        }
    }
    {
        // left to right for what follows
        std::vector<size_t> o(groups.size());
        for (size_t k = 0; k < o.size(); ++k) o[k] = k;
        std::sort(o.begin(), o.end(), [&](size_t i, size_t j) {
            const Group &a = groups[i], &b = groups[j];
            if (a.x0 != b.x0) return a.x0 < b.x0;
            return a.y0 != b.y0 ? a.y0 < b.y0 : a.comps.front() < b.comps.front();
        });
        std::vector<Group> sorted;
        sorted.reserve(groups.size());
        for (size_t k : o) sorted.push_back(std::move(groups[k]));
        groups = std::move(sorted);
    }
    // Baselines: the bottoms of the components, those well below (descenders) left out, fitted three times.
    struct Fit { float a, b, hl; int on; };
    std::vector<Fit> fits(groups.size());
    for (size_t k = 0; k < groups.size(); ++k) {
        const Group& g = groups[k];
        const float Hl = medH(g);
        // a first slope, robust to descenders and accents: the median of the slopes between bottoms far apart
        // (Theil-Sen), then the median offset
        float b = 0;
        {
            std::vector<float> slopes;
            const size_t m = g.comps.size(), step = std::max<size_t>(1, m / 64);
            for (size_t i = 0; i < m; i += step)
                for (size_t j = i + step; j < m; j += step) {
                    const Comp &p = comps[size_t(g.comps[i])], &q = comps[size_t(g.comps[j])];
                    const float dx = q.cx() - p.cx();
                    if (std::fabs(dx) > 2 * Hl) slopes.push_back(float(q.y1 - p.y1) / dx);
                }
            if (!slopes.empty()) b = std::clamp(median(slopes), -0.25f, 0.25f);
        }
        std::vector<float> off;
        for (int i : g.comps) off.push_back(float(comps[size_t(i)].y1) - b * comps[size_t(i)].cx());
        float a = median(off);
        int on = 0;
        for (int it = 0; it < 3; ++it) {
            double sx = 0, sy = 0, sxx = 0, sxy = 0, m = 0, xmin = 1e30, xmax = -1e30;
            for (int i : g.comps) {
                const Comp& c = comps[size_t(i)];
                const float x = c.cx(), r = float(c.y1) - (a + b * x);
                if (std::fabs(r) > 0.15f * Hl + 0.5f) continue;
                sx += x, sy += c.y1, sxx += double(x) * x, sxy += double(x) * c.y1, ++m;
                xmin = std::min(xmin, double(x)), xmax = std::max(xmax, double(x));
            }
            on = int(m);
            if (m < 1) break;
            const double den = m * sxx - sx * sx;
            if (m >= 3 && xmax - xmin > 2 * Hl && std::fabs(den) > 1e-9) {
                const double bb = (m * sxy - sx * sy) / den;
                if (std::fabs(bb) > 0.25) break;  // steeper than 14 degrees: not one line of text
                b = float(bb);
                a = float((sy - bb * sx) / m);
            } else {
                b = 0;
                a = float(sy / m);
            }
        }
        fits[k] = {a, b, Hl, on};
    }
    // Lines of text: two pieces or more, most standing on the baseline, on a plain light ground with dark ink.
    std::vector<std::vector<int>> runsOf(static_cast<size_t>(n));
    for (size_t i = 0; i < runs.size(); ++i) runsOf[size_t(runs[i].label)].push_back(int(i));
    std::vector<char> real(groups.size(), 0);
    for (size_t k = 0; k < groups.size(); ++k) {
        const Group& g = groups[k];
        const Fit& f = fits[k];
        if (g.comps.size() < 2 || f.hl < 3 || f.on * 2 < int(g.comps.size()) || f.on < 2) continue;
        // A row of identical shapes (halftone dots, a dotted rule) is not text: letters differ in width.
        if (g.comps.size() >= 4) {
            double sw = 0, qw = 0, sh = 0, qh = 0;
            for (int i : g.comps) {
                const double cw = comps[size_t(i)].w(), ch = comps[size_t(i)].h();
                sw += cw, qw += cw * cw, sh += ch, qh += ch * ch;
            }
            const double m = double(g.comps.size()), mw = sw / m, mh = sh / m;
            const double vw = std::max(0.0, qw / m - mw * mw), vh = std::max(0.0, qh / m - mh * mh);
            if (std::sqrt(vw) < 0.1 * mw + 0.3 && std::sqrt(vh) < 0.1 * mh + 0.3) continue;
        }
        double ink = 0, inkN = 0;
        for (int i : g.comps)
            for (int r : runsOf[size_t(i)]) {
                const Run& u = runs[size_t(r)];
                const uint8_t* row = grey + size_t(u.y) * stride;
                for (int x = u.x0; x < u.x1; ++x) ink += row[x];
                inkN += u.x1 - u.x0;
            }
        ink /= std::max(1.0, inkN);
        // the ground: the box's pixels lighter than halfway between the ink and white
        const double cut = 0.5 * (ink + 255);
        double s = 0, q = 0, m = 0, all = 0;
        for (int y = g.y0; y < g.y1; ++y) {
            const uint8_t* row = grey + size_t(y) * stride;
            for (int x = g.x0; x < g.x1; ++x) {
                ++all;
                if (row[x] < cut) continue;
                s += row[x], q += double(row[x]) * row[x], ++m;
            }
        }
        if (m < 0.3 * all) continue;
        const double mean = s / m, sd = std::sqrt(std::max(0.0, q / m - mean * mean));
        if (mean - ink < 40 || sd > 0.25 * (mean - ink)) continue;
        real[k] = 1;
    }
    // A few marks no taller than a longer line whose band holds them (the dots of i's, accents, pieces of faint
    // letters) are part of it, not a line of their own: they join it with the other lone marks below.
    for (size_t s = 0; s < groups.size(); ++s) {
        if (!real[s] || groups[s].comps.size() > 6) continue;
        const Group& g = groups[s];
        const float cx = 0.5f * float(g.x0 + g.x1), cy = 0.5f * float(g.y0 + g.y1);
        for (size_t k = 0; k < groups.size(); ++k) {
            if (k == s || !real[k] || groups[k].comps.size() <= 2 * g.comps.size() || fits[k].hl < fits[s].hl) continue;
            if (cx < float(groups[k].x0) || cx > float(groups[k].x1)) continue;
            const float base = fits[k].a + fits[k].b * cx;
            if (cy < base - 1.6f * fits[k].hl || cy > base + 0.6f * fits[k].hl) continue;
            real[s] = 0;
            break;
        }
    }
    // Leaders and other runs of small marks carry a line on to the rest of it on the same baseline (tables of
    // contents, forms): the marks become the line's, and the line beyond joins it.
    std::vector<char> taken(size_t(n), 0);
    std::vector<std::vector<int>> extra(groups.size());
    {
        std::vector<int> pool;
        for (size_t k = 0; k < groups.size(); ++k)
            if (!real[k]) pool.insert(pool.end(), groups[k].comps.begin(), groups[k].comps.end());
        std::sort(pool.begin(), pool.end(), [&](int p, int q) { return comps[size_t(p)].x0 < comps[size_t(q)].x0; });
        std::vector<size_t> byX;
        for (size_t k = 0; k < groups.size(); ++k)
            if (real[k]) byX.push_back(k);
        std::sort(byX.begin(), byX.end(), [&](size_t p, size_t q) { return groups[p].x0 < groups[q].x0; });
        for (size_t k : byX) {
            if (!real[k]) continue;
            for (bool more = true; more;) {
                more = false;
                Group& g = groups[k];
                const Fit& f = fits[k];
                const float hl = f.hl;
                float cur = float(g.x1);
                std::vector<int> chain;
                for (int i : pool) {
                    const Comp& c = comps[size_t(i)];
                    if (taken[size_t(i)] || float(c.x0) < cur - 0.5f * hl) continue;
                    if (float(c.x0) - cur > 2.5f * hl) break;
                    const float base = f.a + f.b * c.cx();
                    if (float(c.h()) > 1.2f * hl || float(c.y1) < base - 0.9f * hl || float(c.y1) > base + 0.35f * hl) continue;
                    chain.push_back(i);
                    cur = std::max(cur, float(c.x1));
                }
                size_t join = groups.size();
                for (size_t j : byX) {
                    if (j == k || !real[j] || groups[j].x0 < g.x1) continue;
                    if (float(groups[j].x0) - cur > 2.5f * hl) continue;
                    if (fits[j].hl > 1.6f * hl || hl > 1.6f * fits[j].hl) continue;
                    const float x = float(groups[j].x0);
                    if (std::fabs((fits[j].a + fits[j].b * x) - (f.a + f.b * x)) > 0.25f * hl) continue;
                    join = j;
                    break;
                }
                if (join == groups.size()) {
                    // marks that only trail the line stay for the band rule below
                    break;
                }
                for (int i : chain) taken[size_t(i)] = 1, extra[k].push_back(i);
                Group& o = groups[join];
                g.comps.insert(g.comps.end(), o.comps.begin(), o.comps.end());
                for (int i : chain) {
                    const Comp& c = comps[size_t(i)];
                    g.x0 = std::min(g.x0, c.x0), g.y0 = std::min(g.y0, c.y0), g.x1 = std::max(g.x1, c.x1), g.y1 = std::max(g.y1, c.y1);
                }
                g.x0 = std::min(g.x0, o.x0), g.y0 = std::min(g.y0, o.y0), g.x1 = std::max(g.x1, o.x1), g.y1 = std::max(g.y1, o.y1);
                real[join] = 0;
                o.comps.clear();
                more = true;
            }
        }
    }
    // Components left alone (dots, accents, commas, quotes) join the line whose band (its baseline, up to 1.6
    // heights above, 0.6 below) holds them.
    for (size_t s = 0; s < groups.size(); ++s) {
        if (real[s]) continue;
        for (int i : groups[s].comps) {
            if (taken[size_t(i)]) continue;
            const Comp& c = comps[size_t(i)];
            int best = -1;
            float bestD = 0;
            for (size_t k = 0; k < groups.size(); ++k) {
                if (!real[k]) continue;
                const Group& g = groups[k];
                const float hl = fits[k].hl;
                if (float(c.h()) > 1.2f * hl || c.cx() < float(g.x0) - hl || c.cx() > float(g.x1) + hl) continue;
                const float base = fits[k].a + fits[k].b * c.cx(), top = base - 1.6f * hl, low = base + 0.6f * hl;
                if (c.cy() < top || c.cy() > low) continue;
                const float d = std::fabs(c.cy() - (base - 0.5f * hl));
                if (best < 0 || d < bestD) best = int(k), bestD = d;
            }
            if (best >= 0) extra[size_t(best)].push_back(i);
        }
    }
    // Lines in order: top to bottom by their baselines' middles, then left to right.
    std::vector<size_t> order;
    for (size_t k = 0; k < groups.size(); ++k)
        if (real[k]) order.push_back(k);
    auto mid = [&](size_t k) { return fits[k].a + fits[k].b * 0.5f * float(groups[k].x0 + groups[k].x1); };
    std::sort(order.begin(), order.end(), [&](size_t p, size_t q) {
        if (std::fabs(mid(p) - mid(q)) > 0.5f * std::min(fits[p].hl, fits[q].hl)) return mid(p) < mid(q);
        return groups[p].x0 < groups[q].x0;
    });
    for (size_t k : order) {
        const Group& g = groups[k];
        const Fit& f = fits[k];
        std::vector<int> all = g.comps;
        all.insert(all.end(), extra[k].begin(), extra[k].end());
        std::sort(all.begin(), all.end(), [&](int p, int q) { return comps[size_t(p)].x0 < comps[size_t(q)].x0; });
        // x-height: the heights above the baseline of the components standing on it, at the 35th percentile
        // (most lowercase letters are that high; ascenders and capitals are fewer).
        std::vector<float> up;
        for (int i : g.comps) {
            const Comp& c = comps[size_t(i)];
            const float base = f.a + f.b * c.cx();
            if (std::fabs(float(c.y1) - base) <= 0.15f * f.hl + 0.5f) up.push_back(base - float(c.y0));
        }
        const float xh = up.empty() ? 0.6f * f.hl : quantile(up, 0.35f);
        Line L{};
        L.a = f.a, L.b = f.b, L.xHeight = xh;
        L.x0 = float(w), L.y0 = float(h), L.x1 = 0, L.y1 = 0;
        L.firstWord = int(out.words.size());
        const int lineIndex = int(out.lines.size());
        std::vector<float> lx, ly, wx, wy;
        auto corners = [](const Comp& c, std::vector<float>& xs, std::vector<float>& ys) {
            const float X[2] = {float(c.x0), float(c.x1)}, Y[2] = {float(c.y0), float(c.y1)};
            for (float x : X)
                for (float y : Y) xs.push_back(x), ys.push_back(y);
        };
        Word cur{};
        bool open = false;
        float right = 0;
        const float space = std::max(2.f, 0.3f * xh);
        auto close = [&] {
            if (!open) return;
            cur.quad = quadOf(wx, wy, f.b);
            out.words.push_back(cur);
            wx.clear(), wy.clear();
            open = false;
        };
        for (int i : all) {
            const Comp& c = comps[size_t(i)];
            if (open && float(c.x0) - right > space) close();
            if (!open) {
                cur = Word{};
                cur.x0 = float(c.x0), cur.y0 = float(c.y0), cur.x1 = float(c.x1), cur.y1 = float(c.y1);
                cur.line = lineIndex;
                open = true;
                right = float(c.x1);
            }
            cur.x0 = std::min(cur.x0, float(c.x0)), cur.y0 = std::min(cur.y0, float(c.y0));
            cur.x1 = std::max(cur.x1, float(c.x1)), cur.y1 = std::max(cur.y1, float(c.y1));
            right = std::max(right, float(c.x1));
            corners(c, wx, wy);
            corners(c, lx, ly);
            L.x0 = std::min(L.x0, float(c.x0)), L.y0 = std::min(L.y0, float(c.y0));
            L.x1 = std::max(L.x1, float(c.x1)), L.y1 = std::max(L.y1, float(c.y1));
        }
        close();
        L.words = int(out.words.size()) - L.firstWord;
        L.quad = quadOf(lx, ly, f.b);
        out.lines.push_back(L);
    }
}

}  // namespace

void findTextLines(const uint8_t* grey, int w, int h, size_t stride, TextLines& out) {
    out.lines.clear();
    out.words.clear();
    if (!grey || w <= 0 || h <= 0 || stride < size_t(w)) return;
    std::vector<Run> runs;
    int n = darkRuns(grey, w, h, stride, runs);
    std::vector<Comp> comps = compsOf(runs, n, w, h);
    const std::vector<int> cand0 = candidatesOf(comps, w, h);
    const float b0 = slopeOf(comps, cand0, w, h);
    if (std::fabs(b0) < 0.026f) {  // within 1.5 degrees the lines are followed as they are
        linesIn(grey, w, h, stride, runs, n, comps, out);
        return;
    }
    // Slanted text is found in an image whose columns are moved up or down to level it (y' = y - b0 x + C), and
    // what is found is moved back.
    const float C = std::max(0.f, b0 * float(w - 1));
    const int H = h + int(std::ceil(std::fabs(b0) * float(w - 1))) + 1;
    std::vector<int> shift(static_cast<size_t>(w));
    for (int x = 0; x < w; ++x) shift[size_t(x)] = int(std::lround(b0 * float(x) - C));  // y = y' + shift
    std::vector<uint8_t> level(size_t(w) * size_t(H), 255);
    for (int y = 0; y < H; ++y) {
        uint8_t* row = &level[size_t(y) * size_t(w)];
        for (int x = 0; x < w; ++x) {
            const int sy = y + shift[size_t(x)];
            if (sy >= 0 && sy < h) row[x] = grey[size_t(sy) * stride + size_t(x)];
        }
    }
    const std::vector<Comp> comps0 = std::move(comps);
    n = darkRuns(level.data(), w, H, size_t(w), runs);
    comps = compsOf(runs, n, w, H);
    linesIn(level.data(), w, H, size_t(w), runs, n, comps, out);
    auto back = [&](Quad& q, float b, float& x0, float& y0, float& x1, float& y1) {
        std::vector<float> px(4), py(4);
        for (int k = 0; k < 4; ++k) px[size_t(k)] = q.x[k], py[size_t(k)] = q.y[k] + b0 * q.x[k] - C;
        q = quadOf(px, py, b);
        x0 = y0 = 1e30f, x1 = y1 = -1e30f;
        for (int k = 0; k < 4; ++k) {
            x0 = std::min(x0, q.x[k]), x1 = std::max(x1, q.x[k]);
            y0 = std::min(y0, q.y[k]), y1 = std::max(y1, q.y[k]);
        }
        x0 = std::max(0.f, x0), y0 = std::max(0.f, y0), x1 = std::min(float(w), x1), y1 = std::min(float(h), y1);
    };
    for (Line& L : out.lines) {
        L.a -= C;
        L.b += b0;
        // The baseline fitted again to the letters of the image itself (the levelled one is a pixel off here and
        // there): the bottoms of those near it, twice.
        for (int it = 0; it < 2; ++it) {
            double sx = 0, sy = 0, sxx = 0, sxy = 0, m = 0, xmin = 1e30, xmax = -1e30;
            for (int i : cand0) {
                const Comp& c = comps0[size_t(i)];
                const float x = c.cx();
                if (x < L.x0 || x > L.x1 || float(c.h()) > 3 * L.xHeight) continue;
                if (std::fabs(float(c.y1) - (L.a + L.b * x)) > 0.25f * L.xHeight + 0.5f) continue;
                sx += x, sy += c.y1, sxx += double(x) * x, sxy += double(x) * c.y1, ++m;
                xmin = std::min(xmin, double(x)), xmax = std::max(xmax, double(x));
            }
            const double den = m * sxx - sx * sx;
            if (m < 3 || xmax - xmin < 2 * L.xHeight || std::fabs(den) < 1e-9) break;
            const double bb = (m * sxy - sx * sy) / den;
            if (std::fabs(bb - L.b) > 0.02) break;
            L.b = float(bb);
            L.a = float((sy - bb * sx) / m);
        }
        back(L.quad, L.b, L.x0, L.y0, L.x1, L.y1);
        for (int k = L.firstWord; k < L.firstWord + L.words; ++k) {
            Word& wd = out.words[size_t(k)];
            back(wd.quad, L.b, wd.x0, wd.y0, wd.x1, wd.y1);
        }
    }
    // top to bottom by their baselines' middles, then left to right, as found on level text
    std::vector<size_t> order(out.lines.size());
    for (size_t k = 0; k < order.size(); ++k) order[k] = k;
    auto mid = [&](const Line& L) { return L.a + L.b * 0.5f * (L.x0 + L.x1); };
    std::stable_sort(order.begin(), order.end(), [&](size_t p, size_t q) {
        const Line &A = out.lines[p], &B = out.lines[q];
        if (std::fabs(mid(A) - mid(B)) > 0.5f * std::min(A.xHeight, B.xHeight) / 0.6f) return mid(A) < mid(B);
        return A.x0 < B.x0;
    });
    TextLines sorted;
    for (size_t k : order) {
        Line L = out.lines[k];
        const int first = int(sorted.words.size());
        for (int j = L.firstWord; j < L.firstWord + L.words; ++j) {
            sorted.words.push_back(out.words[size_t(j)]);
            sorted.words.back().line = int(sorted.lines.size());
        }
        L.firstWord = first;
        sorted.lines.push_back(L);
    }
    out = std::move(sorted);
}

}  // namespace leyenda::scan
