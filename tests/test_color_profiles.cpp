// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CMYK profile grids: the nodes computed on several threads are the bytes lcms's own transform gives.
#include <algorithm>
#include <lcms2.h>

#include <cstdint>
#include <vector>

#include "check.h"
#include "color/cmyk.h"
#include "color/color.h"
#include "cmyk_profile.h"

using namespace leyenda;
using leyenda::test::cmykProfile;

TEST_CASE("color: CMYK profile grids made on several threads are the bytes of lcms's transform") {
    // White, off-white and grey paper (lcms makes the no-ink node white) and near-black paper (too far off:
    // left as it is).
    for (double paper : {100.0, 96.0, 8.0, 1.0}) {
        const std::vector<uint8_t> icc = cmykProfile(paper, 70);
        std::vector<uint8_t> a(CmykGrid::kBytes, 1), b(CmykGrid::kBytes, 2);
        CHECK(color_detail::cmykProfileNodes(icc.data(), icc.size(), a.data(), false));
        CHECK(color_detail::cmykProfileNodes(icc.data(), icc.size(), b.data(), true));
        size_t diff = 0;
        for (size_t i = 0; i < a.size(); ++i) diff += a[i] != b[i];
        CHECK(diff == 0);
        CHECK((paper > 2) == (a[0] == 255 && a[1] == 255 && a[2] == 255));  // the no-ink node
    }
    const uint8_t junk[200] = {1, 2, 3};
    std::vector<uint8_t> n(CmykGrid::kBytes);
    CHECK(!color_detail::cmykProfileNodes(junk, sizeof junk, n.data(), true));
    CHECK(!color_detail::cmykProfileKeyNodes(junk, sizeof junk, n.data()));
}

TEST_CASE("color: a profile grid's K axis made alone is the same bytes, and gray takes it until the grid is made") {
    for (double paper : {100.0, 96.0, 8.0, 1.0}) {
        const auto icc = std::make_shared<std::vector<uint8_t>>(cmykProfile(paper, 70));
        std::vector<uint8_t> all(CmykGrid::kBytes);
        uint8_t key[CmykGrid::kN * 3];
        CHECK(color_detail::cmykProfileNodes(icc->data(), icc->size(), all.data(), true));
        CHECK(color_detail::cmykProfileKeyNodes(icc->data(), icc->size(), key));
        CHECK(std::equal(key, key + sizeof key, all.begin()));  // K fastest: the first 17 nodes
        int wholeBuilds = 0;
        auto g = CmykGrid::deferred(
            [&](uint8_t* nodes) { ++wholeBuilds; return color_detail::cmykProfileNodes(icc->data(), icc->size(), nodes, true); },
            [&](uint8_t* k) { return color_detail::cmykProfileKeyNodes(icc->data(), icc->size(), k); });
        const CmykGrid whole(all.data());
        std::vector<uint32_t> before;
        for (uint32_t k = 0; k < 256; ++k) before.push_back(g->toRGBA(0, 0, 0, k));
        CHECK(wholeBuilds == 0);  // gray alone: no grid
        CHECK(g->toRGBA(10, 0, 0, 7) == whole.toRGBA(10, 0, 0, 7));
        CHECK(wholeBuilds == 1);
        for (uint32_t k = 0; k < 256; ++k) {
            CHECK(before[k] == whole.toRGBA(0, 0, 0, k));
            CHECK(g->toRGBA(0, 0, 0, k) == before[k]);
        }
    }
}

TEST_CASE("cmyk grid: a colour is the weighted sum of the five nodes around it, to the bit") {
    // Nodes of noise, in a buffer of their exact size: a wrong node, weight or rounding shows, and so does a read
    // past either end under AddressSanitizer.
    uint32_t seed = 12345;
    const auto next = [&seed] { return (seed = seed * 1664525u + 1013904223u) >> 8; };
    std::vector<uint8_t> nodes(CmykGrid::kBytes);
    for (uint8_t& b : nodes) b = uint8_t(next());
    const CmykGrid grid(nodes);
    const auto slow = [&nodes](const int* ink) {
        int cell[4], part[4], order[4] = {0, 1, 2, 3};
        for (int a = 0; a < 4; ++a) {
            const int t = ink[a] * 16;
            cell[a] = std::min(t / 255, 15);
            part[a] = ((t - cell[a] * 255) * 256 + 127) / 255;
        }
        std::stable_sort(order, order + 4, [&](int a, int b) { return part[a] > part[b]; });
        int sum[3] = {128, 128, 128}, before = 256;
        for (int i = 0; i <= 4; ++i) {
            const int after = i < 4 ? part[order[i]] : 0;
            const size_t at = size_t(((cell[0] * 17 + cell[1]) * 17 + cell[2]) * 17 + cell[3]) * 3;
            for (size_t ch = 0; ch < 3 && before > after; ++ch) sum[ch] += nodes[at + ch] * (before - after);
            before = after;
            if (i < 4) ++cell[order[i]];
        }
        return 0xff000000u | uint32_t(sum[2] >> 8) << 16 | uint32_t(sum[1] >> 8) << 8 | uint32_t(sum[0] >> 8);
    };
    int wrong = 0;
    const auto check = [&](int c, int m, int y, int k) {
        const int ink[4] = {c, m, y, k};
        wrong += grid.toRGBA(uint32_t(c), uint32_t(m), uint32_t(y), uint32_t(k)) != slow(ink);
    };
    const int edge[] = {0, 1, 15, 16, 127, 128, 239, 240, 254, 255};
    for (int c : edge) for (int m : edge) for (int y : edge) for (int k : edge) check(c, m, y, k);
    for (int i = 0; i < 200000; ++i) check(int(next() & 255), int(next() & 255), int(next() & 255), int(next() & 255));
    CHECK(wrong == 0);
    // The portable sum and the one in use.
    for (int i = 0; i < 20000; ++i) {
        const uint8_t* q[5];
        for (size_t n = 0; n < 5; ++n) q[n] = &nodes[(n + next() % 80000) * 3];
        uint32_t cut[4] = {next() % 257, next() % 257, next() % 257, next() % 257};
        std::sort(cut, cut + 4);
        const uint32_t w[5] = {cut[0], cut[1] - cut[0], cut[2] - cut[1], cut[3] - cut[2], 256 - cut[3]};
        wrong += leyenda::cmyk_detail::blend(q, w) != leyenda::cmyk_detail::blendPlain(q, w);
    }
    CHECK(wrong == 0);
}
