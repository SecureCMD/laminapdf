// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "scan/crop.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace leyenda::scan {

namespace {

struct Blob {
    int x0, y0, x1, y1;  // [x0, x1) x [y0, y1)
    int area = 0;
};

int root(std::vector<int>& p, int i) {
    while (p[size_t(i)] != i) i = p[size_t(i)] = p[size_t(p[size_t(i)])];
    return i;
}

}  // namespace

bool scanContent(const unsigned char* ink, int w, int h, double scale, double minSize, int box[4], int limit[4]) {
    if (!ink || w <= 0 || h <= 0 || !(scale > 0)) return false;
    const size_t N = size_t(w) * size_t(h);
    std::vector<int> label(N, -1), parent;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * size_t(w) + size_t(x);
            if (!ink[i]) continue;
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
    std::vector<Blob> blobs(parent.size(), Blob{w, h, -1, -1, 0});
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * size_t(w) + size_t(x);
            if (label[i] < 0) continue;
            Blob& b = blobs[size_t(label[i] = root(parent, label[i]))];
            b.x0 = std::min(b.x0, x), b.y0 = std::min(b.y0, y), b.x1 = std::max(b.x1, x + 1), b.y1 = std::max(b.y1, y + 1);
            ++b.area;
        }
    // Left out: what comes within 4 units of the edge (scanner borders, shadows, the next page); long thin lines
    // along an edge, near it (the paper's edge); and punch holes: round, solid, 3 to 12 mm across, near an edge.
    const int edge = std::max(1, int(std::lround(4 * scale)));
    const double thin = 2.5 * scale;
    const double holeMin = 8.5 * scale, holeMax = 34 * scale;
    std::vector<char> drop(blobs.size(), 0);  // 1: clutter a margin should keep out of; 2: a speck
    for (size_t k = 0; k < blobs.size(); ++k) {
        const Blob& b = blobs[k];
        if (b.area == 0) continue;
        if (b.x0 < edge || b.y0 < edge || b.x1 > w - edge || b.y1 > h - edge) {
            drop[k] = 1;
            continue;
        }
        const double bw = b.x1 - b.x0, bh = b.y1 - b.y0, d = std::max(bw, bh);
        if (d < 2 * scale) {  // specks: summed down a whole column they would pass for content
            drop[k] = 2;
            continue;
        }
        if ((bw <= thin && bh >= 0.3 * h && (b.x1 < 0.08 * w || b.x0 > 0.92 * w)) ||
            (bh <= thin && bw >= 0.3 * w && (b.y1 < 0.08 * h || b.y0 > 0.92 * h))) {
            drop[k] = 1;
            continue;
        }
        const bool nearEdge = b.x0 < 0.15 * w || b.x1 > 0.85 * w || b.y0 < 0.15 * h || b.y1 > 0.85 * h;
        if (nearEdge && d >= holeMin && d <= holeMax && std::fabs(bw - bh) <= 0.25 * d && b.area >= 0.6 * bw * bh)
            drop[k] = 1;
    }
    std::vector<int> rows(size_t(h), 0), cols(size_t(w), 0);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int l = label[size_t(y) * size_t(w) + size_t(x)];
            if (l < 0 || drop[size_t(l)]) continue;
            ++rows[size_t(y)], ++cols[size_t(x)];
        }
    const int minPx = std::max(1, int(std::ceil(minSize * scale - 1e-9)));
    auto first = [&](const std::vector<int>& v) {
        for (size_t i = 0; i < v.size(); ++i)
            if (v[i] >= minPx) return int(i);
        return -1;
    };
    auto last = [&](const std::vector<int>& v) {
        for (size_t i = v.size(); i-- > 0;)
            if (v[i] >= minPx) return int(i);
        return -1;
    };
    const int x0 = first(cols), y0 = first(rows);
    if (x0 < 0 || y0 < 0) return false;
    box[0] = x0, box[1] = y0, box[2] = last(cols) + 1, box[3] = last(rows) + 1;
    if (limit) {
        // 1.5 units of paper kept between the margin and what was left out beside the content: at the coarse
        // resolution used here an edge is found up to a pixel short
        const int gap = std::max(1, int(std::lround(1.5 * scale)));
        limit[0] = 0, limit[1] = 0, limit[2] = w, limit[3] = h;
        for (size_t k = 0; k < blobs.size(); ++k) {
            const Blob& b = blobs[k];
            if (drop[k] != 1) continue;
            const bool level = b.y0 < box[3] && b.y1 > box[1], beside = b.x0 < box[2] && b.x1 > box[0];
            if (level && b.x1 <= box[0]) limit[0] = std::max(limit[0], std::min(box[0], b.x1 + gap));
            if (level && b.x0 >= box[2]) limit[2] = std::min(limit[2], std::max(box[2], b.x0 - gap));
            if (beside && b.y1 <= box[1]) limit[1] = std::max(limit[1], std::min(box[1], b.y1 + gap));
            if (beside && b.y0 >= box[3]) limit[3] = std::min(limit[3], std::max(box[3], b.y0 - gap));
        }
    }
    return true;
}

}  // namespace leyenda::scan
