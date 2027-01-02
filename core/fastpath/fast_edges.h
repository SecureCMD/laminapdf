// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path kFastRepeatedEdges: a path of very many straight edges that goes over the same few again and again. Its
// signed area and its winding numbers are sums over its edges, so each different edge counts once with the times it is
// run one way less those it is run the other. Merged once for all the bands of a page.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include "displaylist/display_list.h"

namespace leyenda {

struct MergedEdge {
    float ax, ay, bx, by;  // in the path's own space
    int32_t net;           // times run from a to b, less those run from b to a
    uint32_t uses;         // times run either way
};

namespace edges {

inline constexpr uint32_t kMinVerbs = 1u << 16;
inline constexpr size_t kMost = size_t(1) << 18;  // different edges at most
inline constexpr size_t kLeastUses = 8;           // uses of each, on average, for the merge to pay
inline constexpr size_t kLeastUsesSplit = 64;     // the same for a path kept in groups, of which a band reads its own

// The edges a fill of the path runs, subpaths closed, merged into 'out'. False when the path has curves or its
// edges do not repeat enough; known after reading no more than it takes to find that out.
inline bool merge(const uint8_t* verbs, uint32_t nv, const float* p, bool split, std::vector<MergedEdge>& out) {
    out.clear();
    if (nv < kMinVerbs) return false;
    const size_t most = std::min(kMost, size_t(nv) / (split ? kLeastUsesSplit : kLeastUses));
    std::vector<uint32_t> table(size_t(1) << 12, 0);  // 1 + index into out
    auto hash = [](const float* k) {
        uint32_t w[4];
        std::memcpy(w, k, 16);
        uint64_t h = (uint64_t(w[0]) << 32 | w[1]) * 0x9E3779B97F4A7C15ull;
        h ^= (uint64_t(w[2]) << 32 | w[3]) * 0xC2B2AE3D27D4EB4Full + (h >> 31);
        h *= 0x165667B19E3779F9ull;
        return size_t(h ^ (h >> 32));
    };
    auto add = [&](float x0, float y0, float x1, float y1) {
        if (x0 == x1 && y0 == y1) return true;
        const bool back = x1 < x0 || (x1 == x0 && y1 < y0);
        const float k[4] = {back ? x1 : x0, back ? y1 : y0, back ? x0 : x1, back ? y0 : y1};
        size_t at = hash(k) & (table.size() - 1);
        for (; table[at]; at = (at + 1) & (table.size() - 1)) {
            MergedEdge& e = out[table[at] - 1];
            if (std::memcmp(&e, k, 16) != 0) continue;
            e.net += back ? -1 : 1;
            e.uses++;
            return true;
        }
        if (out.size() >= most) return false;
        out.push_back({k[0], k[1], k[2], k[3], back ? -1 : 1, 1});
        table[at] = uint32_t(out.size());
        if (out.size() * 2 > table.size()) {
            table.assign(table.size() * 2, 0);
            for (size_t i = 0; i < out.size(); ++i) {
                size_t t = hash(&out[i].ax) & (table.size() - 1);
                while (table[t]) t = (t + 1) & (table.size() - 1);
                table[t] = uint32_t(i + 1);
            }
        }
        return true;
    };
    float sx = 0, sy = 0, x = 0, y = 0;
    for (uint32_t i = 0; i < nv; ++i) {
        switch (Verb(verbs[i])) {
            case Verb::Move:
                if (!add(x, y, sx, sy)) return false;
                sx = x = p[0], sy = y = p[1];
                p += 2;
                break;
            case Verb::Line:
                if (!add(x, y, p[0], p[1])) return false;
                x = p[0], y = p[1];
                p += 2;
                break;
            case Verb::Close:
                if (!add(x, y, sx, sy)) return false;
                x = sx, y = sy;
                break;
            case Verb::Cubic: return false;
        }
    }
    return add(x, y, sx, sy);
}

}  // namespace edges
}  // namespace leyenda
