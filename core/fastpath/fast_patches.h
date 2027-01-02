// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path kFastMeshSplit: the triangles of a mesh (types 4, 6 and 7) made on several threads. The records are of
// two lengths at most, told by their flag: a first pass reads the flags alone and finds where each begins. Runs of
// them are then decoded by the general path's own code, once to count the triangles each makes and once to write them
// in their place: what the general path makes, bit for bit.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "cpu/fork_join.h"
#include "cpu/thread_limit.h"
#include "displaylist/display_list.h"

namespace leyenda {

struct MeshSplit {
    static constexpr size_t kMin = 256;     // records from which the work is split
    static constexpr size_t kRecords = 64;  // records a thread takes at a time, at least

    static int threads(size_t records) {
        return records < kMin ? 1 : std::min(ThreadLimit::threads(8), int(std::min<size_t>(records / (kMin / 2), 8)));
    }

    // Appends to S the vertices of the records k = 0 .. n - 1, in order, until S holds maxV or more (looked at after
    // each record, as the general path does): room(k, state) says how many record k makes, and make(k, state, at)
    // writes them from vertex 'at' on; both leave the state as the next record needs it, and begin(k) makes that of
    // the record a thread begins at. Returns whether the limit was reached.
    template <class Begin, class Room, class Make>
    static bool append(Shading& S, size_t n, size_t maxV, int nt, const Begin& begin, const Room& room, const Make& make) {
        const size_t each = std::max(kRecords, (n + size_t(nt) * 8 - 1) / (size_t(nt) * 8));
        auto runs = [&](size_t count, auto&& body) {  // body(a, b) over the records, some at a time
            std::atomic<size_t> next{0};
            const size_t parts = (count + each - 1) / each;
            forkJoin(int(std::clamp<size_t>(parts, 1, size_t(nt))), [&](int) {
                for (size_t p; (p = next.fetch_add(1)) < parts;) body(p * each, std::min(count, (p + 1) * each));
            });
        };
        std::vector<size_t> at(n + 1);  // the vertices of each record, then where they begin
        runs(n, [&](size_t a, size_t b) {
            auto state = begin(a);
            for (size_t k = a; k < b; ++k) at[k + 1] = room(k, state);
        });
        at[0] = S.tri.size() / 2;
        size_t used = 0;
        for (; used < n && at[used] < maxV; ++used) at[used + 1] += at[used];
        S.tri.resize(at[used] * 2);
        if (S.useT) S.triT.resize(at[used]);
        else S.triC.resize(at[used]);
        runs(used, [&](size_t a, size_t b) {
            auto state = begin(a);
            for (size_t k = a; k < b; ++k) make(k, state, at[k]);
        });
        return at[used] >= maxV;
    }
};

}  // namespace leyenda
