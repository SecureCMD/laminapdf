// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path: images box-filtered while decoding (ImageEntry::decodeAt). The mean of a full block without a division
// per channel, and the rows of blocks of a large image split over threads. The level is the general code's.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include "cpu/fork_join.h"

namespace leyenda {

struct FastReduce {
    // (s + n / 2) / n for sums s of n samples of 8 bits, n <= kMaxN: s + n / 2 stays under 2^16, and with
    // m = floor(2^32 / n) + 1 the product exceeds the quotient by under 2^16 * n / (n * 2^32), less than 1 / n.
    static constexpr uint32_t kMaxN = 256;
    static uint32_t inverse(uint32_t n) { return n > 1 ? uint32_t((uint64_t(1) << 32) / n) + 1 : 0; }
    static uint32_t quotient(uint32_t s, uint32_t n, uint32_t m) {
        return n > 1 ? uint32_t(uint64_t(s + n / 2) * m >> 32) : s;
    }

    // The means of 'count' blocks of n samples each, from their four sums.
    static void means(uint32_t* __restrict o, const uint32_t* __restrict s, int count, uint32_t n) {
        if (n == 4) {  // the usual halving
            for (int i = 0; i < count; ++i)
                o[i] = ((s[4 * i] + 2) >> 2) | ((s[4 * i + 1] + 2) >> 2) << 8 | ((s[4 * i + 2] + 2) >> 2) << 16 |
                       ((s[4 * i + 3] + 2) >> 2) << 24;
            return;
        }
        const uint32_t m = inverse(n);
        for (int i = 0; i < count; ++i, s += 4)
            o[i] = quotient(s[0], n, m) | quotient(s[1], n, m) << 8 | quotient(s[2], n, m) << 16 | quotient(s[3], n, m) << 24;
    }

    // Two colours: the mean of a block of n samples with k = 0 .. n of them c1 and the others c0.
    static void twoColourMeans(std::vector<uint32_t>& table, uint32_t n, const uint32_t* c0, const uint32_t* c1) {
        if (table.size() == size_t(n) + 1) return;
        table.resize(size_t(n) + 1);
        for (uint32_t k = 0; k <= n; ++k) {
            uint32_t v = 0;
            for (int ch = 0; ch < 4; ++ch) v |= ((k * c1[ch] + (n - k) * c0[ch] + n / 2) / n) << (8 * ch);
            table[k] = v;
        }
    }

    static constexpr int64_t kParallelMin = int64_t(1) << 21;  // source pixels from which the rows are split
    static constexpr int64_t kRespanMin = int64_t(1) << 18;    // level pixels from which respanBlocks is split too
    static constexpr size_t kBatchBytes = size_t(4) << 20;     // source rows gathered before they are split

    static constexpr size_t kCodedBytes = size_t(4) << 20;     // the same, for rows handed over still filtered

    static int cut(int blocks, int n, int i) { return int(int64_t(blocks) * i / n); }  // where split's part i starts
    static int threads(int64_t pixels) {
        return pixels < kParallelMin ? 1 : int(std::clamp(std::thread::hardware_concurrency(), 1u, 8u));
    }
    // piece(worker, first, last) over parts 0 .. blocks - 1 on n threads.
    template <class F>
    static void split(int blocks, int n, F&& piece) {
        n = std::min(n, blocks);
        forkJoin(n, [&](int i) { piece(i, cut(blocks, n, i), cut(blocks, n, i + 1)); });
    }
};

}  // namespace leyenda
