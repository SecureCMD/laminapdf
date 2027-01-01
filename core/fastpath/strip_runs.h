// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Items (triangles, cells of a lattice) sorted into strips of device rows, kept as runs of consecutive item
// indices, so that a band reads only the items that may reach its rows, in their order.
#pragma once
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace leyenda {

struct StripRuns {
    static constexpr int kRows = 16;  // device rows per strip
    std::vector<uint32_t> stripRun;   // per strip: its first run in 'runs' (one more entry at the end)
    std::vector<uint32_t> runs;       // first, end, first, end ...
    std::vector<uint32_t> any;        // runs of items whose rows cannot be bounded (not finite): every strip
    int strips = 0;
    bool empty() const { return stripRun.empty(); }
};

// Fills r for n items read in order, each with the device rows it may reach from yRange(k, lo, hi) (false: not
// finite). Rows are bounded with a pixel to spare on each side. Leaves r empty when the page height is unknown,
// or when the runs come to more than a quarter of the items: reading every item is then about as quick.
template <class F>
void buildStripRuns(StripRuns& r, size_t n, int pageH, F&& yRange) {
    const int rows = StripRuns::kRows;
    if (pageH <= 0 || pageH == INT_MAX || n > UINT32_MAX) return;
    const int strips = pageH / rows + 1;  // every band's rows lie in [0, pageH)
    if (strips > (1 << 20)) return;
    std::vector<std::vector<uint32_t>> per(static_cast<size_t>(strips));
    std::vector<uint32_t> any;
    const size_t cap = std::max<size_t>(1024, n / 4);
    size_t total = 0;
    auto add = [&](std::vector<uint32_t>& v, uint32_t k) {
        if (!v.empty() && v.back() == k) v.back() = k + 1;
        else v.push_back(k), v.push_back(k + 1), ++total;
    };
    const float last = float(strips * rows - 1);
    for (size_t k = 0; k < n; ++k) {
        if (total > cap) return;
        float lo, hi;
        if (!yRange(k, lo, hi)) {
            add(any, uint32_t(k));
            continue;
        }
        if (hi < -1.f || lo > last + 2.f) continue;  // reaches no row of the page
        const int a = int(std::clamp(std::floor(lo) - 1.f, 0.f, last)) / rows;
        const int e = int(std::clamp(std::ceil(hi) + 1.f, 0.f, last)) / rows;
        for (int s = a; s <= e; ++s) add(per[size_t(s)], uint32_t(k));
    }
    if (total > cap) return;
    r.strips = strips;
    r.stripRun.reserve(size_t(strips) + 1);
    r.runs.reserve(total * 2);
    for (auto& v : per) {
        r.stripRun.push_back(uint32_t(r.runs.size() / 2));
        r.runs.insert(r.runs.end(), v.begin(), v.end());
    }
    r.stripRun.push_back(uint32_t(r.runs.size() / 2));
    r.any = std::move(any);
}

// Calls f(k) once for each item of the strips that rows [y0, y1) lie in, in increasing order. 'scratch' is the
// caller's, reused between calls.
template <class F>
void forStripRuns(const StripRuns& r, int y0, int y1, std::vector<std::pair<uint32_t, uint32_t>>& scratch, F&& f) {
    const int rows = StripRuns::kRows;
    const int s0 = std::clamp(y0 / rows, 0, r.strips - 1), s1 = std::clamp((y1 - 1) / rows, 0, r.strips - 1);
    scratch.clear();
    for (int k = s0; k <= s1; ++k)
        for (uint32_t i = r.stripRun[size_t(k)]; i < r.stripRun[size_t(k) + 1]; ++i)
            scratch.push_back({r.runs[2 * size_t(i)], r.runs[2 * size_t(i) + 1]});
    for (size_t i = 0; i + 1 < r.any.size(); i += 2) scratch.push_back({r.any[i], r.any[i + 1]});
    std::sort(scratch.begin(), scratch.end());
    uint32_t done = 0;  // items before this one are done or not needed
    for (const auto& [a, e] : scratch)
        for (uint32_t k = std::max(a, done); k < e; ++k) f(k), done = k + 1;
}

}  // namespace leyenda
