// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "scan/handwriting.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

#include "scan/clean.h"
#include "scan/textlines.h"

namespace leyenda::scan {

namespace {

struct Comp {
    int x0, y0, x1, y1;  // [x0, x1) x [y0, y1)
    int area = 0;
    double chroma = 0;   // summed over its pixels
    int line = -1;
};

int root(std::vector<int>& p, int i) {
    while (p[size_t(i)] != i) i = p[size_t(i)] = p[size_t(p[size_t(i)])];
    return i;
}

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end());
    return v[v.size() / 2];
}

double clip01(double v) { return std::clamp(v, 0.0, 1.0); }

// The median distance, less a pixel's rounding, of points (bottoms of letters) from their own straight line found
// by Theil-Sen (slopes within 0.3), in units of 'unit'; -1 with fewer than three points.
double baselineSpread(const std::vector<double>& bx, const std::vector<double>& by, double unit) {
    if (bx.size() < 3 || !(unit > 0)) return -1;
    std::vector<double> slopes;
    const size_t step = std::max<size_t>(1, bx.size() / 40);
    for (size_t i = 0; i < bx.size(); i += step)
        for (size_t j = i + 1; j < bx.size(); j += step)
            if (std::fabs(bx[j] - bx[i]) > 0.5 * unit) slopes.push_back((by[j] - by[i]) / (bx[j] - bx[i]));
    const double slope = std::clamp(median(slopes), -0.3, 0.3);
    std::vector<double> icpt, resid;
    for (size_t i = 0; i < bx.size(); ++i) icpt.push_back(by[i] - slope * bx[i]);
    const double b0 = median(icpt);
    for (size_t i = 0; i < bx.size(); ++i) resid.push_back(std::max(0.0, std::fabs(by[i] - (b0 + slope * bx[i])) - 1) / unit);
    return median(resid);
}

// Calls f(i, j), i < j, for the boxes (x0, y0, x1, y1 each) that share a cell of a grid: every pair of boxes that
// overlap is among them, and few others, so the work grows with the boxes rather than with their pairs.
template <class F>
void nearPairs(const std::vector<std::array<double, 4>>& box, double cell, F&& f) {
    if (box.size() < 2) return;
    double X0 = 1e300, Y0 = 1e300, X1 = -1e300, Y1 = -1e300;
    for (const auto& b : box) X0 = std::min(X0, b[0]), Y0 = std::min(Y0, b[1]), X1 = std::max(X1, b[2]), Y1 = std::max(Y1, b[3]);
    const int gw = std::max(1, std::min(4096, int((X1 - X0) / cell) + 1)), gh = std::max(1, std::min(4096, int((Y1 - Y0) / cell) + 1));
    const double cx = (X1 - X0) / gw + 1e-9, cy = (Y1 - Y0) / gh + 1e-9;
    std::vector<std::vector<int>> grid(size_t(gw) * size_t(gh));
    std::vector<int> seen(box.size(), -1);
    for (size_t i = 0; i < box.size(); ++i) {
        const auto& b = box[i];
        const int a0 = std::clamp(int((b[0] - X0) / cx), 0, gw - 1), a1 = std::clamp(int((b[2] - X0) / cx), 0, gw - 1);
        const int b0 = std::clamp(int((b[1] - Y0) / cy), 0, gh - 1), b1 = std::clamp(int((b[3] - Y0) / cy), 0, gh - 1);
        for (int gy = b0; gy <= b1; ++gy)
            for (int gx = a0; gx <= a1; ++gx) {
                std::vector<int>& c = grid[size_t(gy) * size_t(gw) + size_t(gx)];
                for (int j : c)
                    if (seen[size_t(j)] != int(i)) {
                        seen[size_t(j)] = int(i);
                        f(size_t(j), i);
                    }
                c.push_back(int(i));
            }
    }
}

}  // namespace

std::vector<InkRegion> findInkRegions(const uint32_t* rgba, int w, int h, int stride, double scale) {
    std::vector<InkRegion> out;
    if (!rgba || w <= 0 || h <= 0 || stride < w || !(scale > 0)) return out;
    const size_t N = size_t(w) * size_t(h);
    // ink: the clean black and white (paper evened, specks gone)
    std::vector<uint32_t> bw(N);
    cleanBW(rgba, w, h, stride, 0, scale, bw.data(), w);
    std::vector<uint8_t> grey(N);
    for (size_t i = 0; i < N; ++i) grey[i] = uint8_t(bw[i] & 0xff);
    TextLines tl;
    findTextLines(grey.data(), w, h, size_t(w), tl);

    // components of the ink, with their colour (chroma of the original pixels)
    std::vector<int> label(N, -1), parent;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * size_t(w) + size_t(x);
            if (grey[i] >= 128) continue;
            int l = -1;
            const int nx[4] = {x - 1, x - 1, x, x + 1}, ny[4] = {y, y - 1, y - 1, y - 1};
            for (int k = 0; k < 4; ++k) {
                if (nx[k] < 0 || nx[k] >= w || ny[k] < 0) continue;
                const int o = label[size_t(ny[k]) * size_t(w) + size_t(nx[k])];
                if (o < 0) continue;
                const int a = root(parent, o);
                if (l < 0) l = a;
                else if (a != l) parent[size_t(std::max(a, l))] = std::min(a, l), l = std::min(a, l);
            }
            if (l < 0) l = int(parent.size()), parent.push_back(l);
            label[i] = l;
        }
    std::vector<Comp> comps(parent.size(), Comp{w, h, -1, -1});
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * size_t(w) + size_t(x);
            if (label[i] < 0) continue;
            Comp& c = comps[size_t(label[i] = root(parent, label[i]))];
            c.x0 = std::min(c.x0, x), c.y0 = std::min(c.y0, y), c.x1 = std::max(c.x1, x + 1), c.y1 = std::max(c.y1, y + 1);
            ++c.area;
            const uint32_t p = rgba[size_t(y) * size_t(stride) + size_t(x)];
            const int r = p & 0xff, g = p >> 8 & 0xff, b = p >> 16 & 0xff;
            c.chroma += std::max({r, g, b}) - std::min({r, g, b});
        }
    // left out: specks and what is too large to be writing (pictures, rules, borders)
    const double minSize = 0.8 * scale, maxSize = 40 * scale;
    std::vector<size_t> keep;
    std::vector<std::array<double, 4>> pictures;  // boxes of what is too large or too solid to be writing
    for (size_t k = 0; k < comps.size(); ++k) {
        const Comp& c = comps[k];
        if (c.area == 0) continue;
        const int cw = c.x1 - c.x0, ch = c.y1 - c.y0;
        if (std::max(cw, ch) < minSize) continue;
        const bool solid = c.area > 0.6 * double(cw) * ch && std::min(cw, ch) > 3 * scale;
        if (ch > maxSize || cw > 6 * maxSize || solid) {
            // a frame or a long rule is not a picture: only what fills a fair part of its box marks one
            if (c.area > 0.15 * double(cw) * ch) pictures.push_back({double(c.x0), double(c.y0), double(c.x1), double(c.y1)});
            continue;
        }
        keep.push_back(k);
    }
    // ink inside a picture is part of it (windows, textures, labels on a map): not judged
    auto inPicture = [&](double x0, double y0, double x1, double y1) {
        const double cx = 0.5 * (x0 + x1), cy = 0.5 * (y0 + y1);
        for (const auto& b : pictures)
            if (cx >= b[0] && cx <= b[2] && cy >= b[1] && cy <= b[3]) return true;
        return false;
    };
    // each component to the printed-looking line whose band holds its middle (lines indexed by rows of 8 pixels)
    {
        const int rows = (h + 7) / 8;
        std::vector<std::vector<int>> byRow(static_cast<size_t>(rows));
        for (size_t li = 0; li < tl.lines.size(); ++li) {
            const Line& L = tl.lines[li];
            const double lo = std::min(L.a + L.b * L.x0, L.a + L.b * L.x1) - 2.2 * L.xHeight;
            const double hi = std::max(L.a + L.b * L.x0, L.a + L.b * L.x1) + 0.6 * L.xHeight;
            for (int r = std::clamp(int(lo / 8), 0, rows - 1); r <= std::clamp(int(hi / 8), 0, rows - 1); ++r)
                byRow[size_t(r)].push_back(int(li));
        }
        for (size_t k : keep) {
            Comp& c = comps[k];
            const double mx = 0.5 * (c.x0 + c.x1), my = 0.5 * (c.y0 + c.y1);
            for (int li : byRow[size_t(std::clamp(int(my / 8), 0, rows - 1))]) {
                const Line& L = tl.lines[size_t(li)];
                if (mx < L.x0 - L.xHeight || mx > L.x1 + L.xHeight) continue;
                const double base = L.a + L.b * mx;
                if (my <= base + 0.6 * L.xHeight && my >= base - 2.2 * L.xHeight && (c.line < 0 || li < c.line)) c.line = li;
            }
        }
    }
    auto colour = [&](const std::vector<size_t>& ks) {
        double chroma = 0, area = 0;
        for (size_t k : ks) chroma += comps[k].chroma, area += comps[k].area;
        return area > 0 ? chroma / area : 0;  // mean chroma of the ink, 0-255
    };

    // over the ink of components ks inside a box: edge count, edges level or upright, strokes met per pixel row
    struct StrokeStats {
        double edges = 0, aligned = 0, oriented = 0, crossings = 0, rows = 0;
        double level() const { return oriented > 0 ? aligned / oriented : 1; }
    };
    auto strokeStats = [&](const std::vector<size_t>& ks, int x0, int y0, int x1, int y1) {
        StrokeStats r;
        {
            std::vector<int> ids;
            for (size_t k : ks) ids.push_back(int(k));
            std::sort(ids.begin(), ids.end());
            auto ours = [&](int x, int y) {
                if (x < 0 || y < 0 || x >= w || y >= h) return false;
                const int l = label[size_t(y) * size_t(w) + size_t(x)];
                return l >= 0 && std::binary_search(ids.begin(), ids.end(), l);
            };
            auto ink = [&](int x, int y) {
                return x >= 0 && y >= 0 && x < w && y < h && grey[size_t(y) * size_t(w) + size_t(x)] < 128 ? 1.0 : 0.0;
            };
            for (int y = y0; y < y1; ++y) {
                int runs = 0;
                for (int x = x0; x < x1; ++x) runs += ours(x, y) && !ours(x - 1, y);
                if (runs) r.crossings += runs, ++r.rows;
            }
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) {
                    if (!ours(x, y)) continue;
                    const double e = (1 - ink(x - 1, y)) + (1 - ink(x + 1, y)) + (1 - ink(x, y - 1)) + (1 - ink(x, y + 1));
                    if (e == 0) continue;
                    r.edges += e;
                    const double gx = ink(x + 1, y - 1) + 2 * ink(x + 1, y) + ink(x + 1, y + 1) - ink(x - 1, y - 1) - 2 * ink(x - 1, y) - ink(x - 1, y + 1);
                    const double gy = ink(x - 1, y + 1) + 2 * ink(x, y + 1) + ink(x + 1, y + 1) - ink(x - 1, y - 1) - 2 * ink(x, y - 1) - ink(x + 1, y - 1);
                    if (gx == 0 && gy == 0) continue;
                    ++r.oriented;
                    const double ax = std::fabs(gx), ay = std::fabs(gy);
                    if (std::min(ax, ay) < 0.2 * std::max(ax, ay)) ++r.aligned;  // within about 11 degrees
                }
        }
        return r;
    };

    // lines: how printed they look
    std::vector<std::vector<size_t>> byLine(tl.lines.size());
    for (size_t k : keep)
        if (comps[k].line >= 0) byLine[size_t(comps[k].line)].push_back(k);
    for (size_t li = 0; li < tl.lines.size(); ++li) {
        const Line& L = tl.lines[li];
        const std::vector<size_t>& ks = byLine[li];
        // below 6 pixels of x-height a pixel's rounding looks like a wandering hand: too small to say
        if (ks.size() < 2 || !(L.xHeight >= 6)) continue;
        if (inPicture(L.x0, L.y0, L.x1, L.y1)) continue;
        std::vector<double> heights, bx, by;  // by: the letters' bottoms at their middles bx
        int joined = 0, letters = 0;
        double fill = 0;
        int wide = 0;  // letters wide enough for their fill to say something (not l, i, 1)
        for (size_t k : ks) {
            const Comp& c = comps[k];
            const double ch = c.y1 - c.y0, cw = c.x1 - c.x0;
            if (ch < 0.5 * L.xHeight) continue;  // dots, accents, punctuation
            ++letters;
            if (std::min(cw, ch) >= 0.6 * L.xHeight) fill += c.area / (cw * ch), ++wide;
            if (ch <= 1.3 * L.xHeight) bx.push_back(0.5 * (c.x0 + c.x1)), by.push_back(c.y1);  // no descender
            if (ch <= 1.3 * L.xHeight) heights.push_back(ch / L.xHeight);
            if (cw > 2.5 * L.xHeight) ++joined;
        }
        if (letters < 5 && joined < 3) continue;  // too little to say
        if (wide >= 3 && fill / wide > 0.6) continue;  // solid shapes (blocks on a map, bullets), not strokes
        // the line's own baseline (Theil-Sen), not the line finder's: a slanted or bent page leaves print straight
        // in pieces, and the finder's slope then would make type look wobbly
        const double res = baselineSpread(bx, by, L.xHeight);
        if (res < 0) continue;
        if (res > 0.45) continue;  // letters that do not share a baseline at all: not a line (a column, a table)
        double mean = 0, var = 0;
        for (double v : heights) mean += v;
        mean = heights.empty() ? 1 : mean / double(heights.size());
        for (double v : heights) var += (v - mean) * (v - mean);
        // less the spread a pixel's rounding gives
        const double noise = 0.6 / L.xHeight;
        const double hcv = heights.size() > 1 ? std::sqrt(std::max(0.0, var / double(heights.size()) / (mean * mean) - noise * noise)) : 0;
        const double join = double(joined) / letters;
        // printed type sits on its baseline with alike x-heights in separate letters; handwriting does not
        const double score = 0.4 * clip01((res - 0.04) / 0.12) + 0.3 * clip01((hcv - 0.08) / 0.2) +
                             0.5 * clip01((join - 0.1) / 0.3);  // colour says little: print and pictures have it too
        // edges mostly level or upright: type (CJK above all), rules and dashes rather than a hand
        const double level = strokeStats(ks, int(L.x0), int(L.y0), int(std::ceil(L.x1)), int(std::ceil(L.y1))).level();
        InkRegion r{L.x0, L.y0, L.x1, L.y1, score >= 0.45 && level < 0.6, 0};
        r.confidence = float(0.5 + std::min(0.5, std::fabs(score - 0.45) * 1.2));
        out.push_back(r);
    }

    // ink outside the lines: grouped with its neighbours; writing when it is made of strokes, not a picture
    std::vector<size_t> loose;
    for (size_t k : keep)
        if (comps[k].line < 0) loose.push_back(k);
    std::vector<int> group(loose.size());
    for (size_t i = 0; i < loose.size(); ++i) group[i] = int(i);
    const double gap = 3 * scale, gapY = gap;
    {
        std::vector<std::array<double, 4>> boxes;
        boxes.reserve(loose.size());
        for (size_t k : loose) {
            const Comp& c = comps[k];
            boxes.push_back({c.x0 - gap, c.y0 - gapY, double(c.x1), double(c.y1)});
        }
        nearPairs(boxes, 8 * scale, [&](size_t i, size_t j) {
            const Comp &a = comps[loose[i]], &b = comps[loose[j]];
            if (a.x0 - gap > b.x1 || b.x0 - gap > a.x1 || a.y0 - gapY > b.y1 || b.y0 - gapY > a.y1) return;
            const int ra = root(group, int(i)), rb = root(group, int(j));
            if (ra != rb) group[size_t(std::max(ra, rb))] = std::min(ra, rb);
        });
    }
    std::vector<std::vector<size_t>> groups(loose.size());
    for (size_t i = 0; i < loose.size(); ++i) groups[size_t(root(group, int(i)))].push_back(loose[i]);
    for (const auto& g : groups) {
        if (g.empty()) continue;
        int x0 = w, y0 = h, x1 = 0, y1 = 0;
        double area = 0, longest = 0;
        for (size_t k : g) {
            const Comp& c = comps[k];
            x0 = std::min(x0, c.x0), y0 = std::min(y0, c.y0), x1 = std::max(x1, c.x1), y1 = std::max(y1, c.y1);
            area += c.area;
            longest = std::max(longest, double(std::max(c.x1 - c.x0, c.y1 - c.y0)));
        }
        const double bw2 = x1 - x0, bh = y1 - y0;
        if (std::max(bw2, bh) < 6 * scale || bh < 2.5 * scale) continue;  // a mark too small to say
        if (bw2 < 0.8 * bh) continue;  // upright: a column of small print or a rule's piece more than a hand
        if (inPicture(x0, y0, x1, y1)) continue;
        const double fill = area / (bw2 * bh);
        // strokes cover little of their box and run long; a picture or a stamp fills it
        if (fill > 0.3 || longest < 3 * scale) continue;
        // print the line finder let go (a heading, a table cell): letters of alike heights on one bottom line
        {
            std::vector<double> hs;
            for (size_t k : g) {
                const Comp& c = comps[k];
                if (c.y1 - c.y0 >= 1.2 * scale) hs.push_back(c.y1 - c.y0);
            }
            if (hs.size() >= 3) {
                const double mh = median(hs);
                std::vector<double> bx, by, hd;
                for (size_t k : g) {
                    const Comp& c = comps[k];
                    const double ch = c.y1 - c.y0;
                    if (ch < 1.2 * scale) continue;
                    hd.push_back(std::fabs(ch - mh) / mh);
                    if (ch <= 1.3 * mh) bx.push_back(0.5 * (c.x0 + c.x1)), by.push_back(c.y1);
                }
                const double spread = baselineSpread(bx, by, mh);
                if (spread >= 0 && spread < 0.1 && median(hd) < 0.15) {
                    out.push_back(InkRegion{float(x0), float(y0), float(x1), float(y1), false, 0.6f});
                    continue;
                }
            }
        }
        const double chroma = colour(g);
        const double score = 0.55 + 0.25 * clip01((chroma - 40) / 60) + 0.2 * clip01((longest / scale - 6) / 20);
        out.push_back(InkRegion{float(x0), float(y0), float(x1), float(y1), true, float(std::min(1.0, score))});
    }
    // handwritten words of one row as one region: alike heights, mostly overlapping, a gap under three heights
    {
        std::vector<size_t> hw;
        std::vector<std::array<double, 4>> boxes;
        for (size_t i = 0; i < out.size(); ++i)
            if (out[i].handwritten) {
                const InkRegion& r = out[i];
                const double reach = 3 * double(r.y1 - r.y0);
                hw.push_back(i);
                boxes.push_back({r.x0 - reach, double(r.y0), r.x1 + reach, double(r.y1)});
            }
        std::vector<int> g(hw.size());
        for (size_t i = 0; i < g.size(); ++i) g[i] = int(i);
        nearPairs(boxes, 16 * scale, [&](size_t i, size_t j) {
            const InkRegion &p = out[hw[i]], &q = out[hw[j]];
            const float hp = p.y1 - p.y0, hq = q.y1 - q.y0, hm = std::max(hp, hq);
            const float overlap = std::min(p.y1, q.y1) - std::max(p.y0, q.y0);
            const float gapX = std::max(p.x0, q.x0) - std::min(p.x1, q.x1);
            if (overlap < 0.6f * std::min(hp, hq) || std::min(hp, hq) < 0.5f * hm || gapX > 3 * hm) return;
            const int ra = root(g, int(i)), rb = root(g, int(j));
            if (ra != rb) g[size_t(std::max(ra, rb))] = std::min(ra, rb);
        });
        std::vector<InkRegion> merged;
        std::vector<int> at(hw.size(), -1);
        for (size_t i = 0; i < out.size(); ++i)
            if (!out[i].handwritten) merged.push_back(out[i]);
        for (size_t i = 0; i < hw.size(); ++i) {
            const InkRegion& r = out[hw[i]];
            const int rt = root(g, int(i));
            if (at[size_t(rt)] < 0) {
                at[size_t(rt)] = int(merged.size());
                merged.push_back(r);
                continue;
            }
            InkRegion& m = merged[size_t(at[size_t(rt)])];
            m.x0 = std::min(m.x0, r.x0), m.y0 = std::min(m.y0, r.y0), m.x1 = std::max(m.x1, r.x1), m.y1 = std::max(m.y1, r.y1);
            m.confidence = std::min(m.confidence, r.confidence);
        }
        out.swap(merged);
    }
    std::sort(out.begin(), out.end(), [](const InkRegion& a, const InkRegion& b) {
        return a.y0 != b.y0 ? a.y0 < b.y0 : a.x0 < b.x0;
    });
    return out;
}

}  // namespace leyenda::scan
