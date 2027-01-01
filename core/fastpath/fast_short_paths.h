// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path for encoding short paths (kFastShortPaths): a path of up to 8 verbs is never split into groups nor kept
// among the last large ones, so it is encoded in a buffer on the stack and looked up from there. The bytes, their
// order and which paths share an encoding are the general encoder's (see compact.cpp for the format).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "displaylist/display_list.h"

namespace leyenda::fastpath {

struct ShortPaths {
    static constexpr uint32_t kMaxVerbs = 8;

    // Slots for the shared-geometry table so that n commands do not make it grow.
    template <class State>
    static void reserve(State& s, uint32_t n) {
        if (!s.seen.empty()) return;
        size_t slots = 1024;
        while (slots < size_t(n) * 2 && slots < State::kSeenMax) slots *= 2;
        s.seen.assign(slots, typename State::Seen{0, 0, 0, 0});
    }

    // Encodes the path of c, with verbs v and points pt, into s.g; false, with nothing done, for a longer one.
    template <class State>
    static bool encode(State& s, Cmd& c, const uint8_t* v, const float* pt, float fs) {
        if (c.b > kMaxVerbs) return false;
        uint8_t code[kMaxVerbs + kMaxVerbs * 3 * 9 + 8];  // a coordinate takes 4 bytes; two points, a control byte
        uint32_t np = 0;
        for (uint32_t k = 0; k < c.b; ++k) np += Verb(v[k]) == Verb::Cubic ? 3 : Verb(v[k]) == Verb::Close ? 0 : 1;
        const uint32_t len = uint32_t(write(code, v, c.b, pt, np, s) - code);
        uint32_t off = uint32_t(s.g.size());
        if (!shared(s, code, len, c.b, off)) s.g.insert(s.g.end(), code, code + len);
        c.a = off;
        c.c = np;
        DL::growBoxIn(c, s.q, fs);
        return true;
    }

private:
    template <class State>
    static uint8_t* write(uint8_t* o, const uint8_t* v, uint32_t nv, const float* pt, uint32_t np, const State& s) {
        for (uint32_t k = 0; k < nv;) {
            uint32_t n = 1;
            while (k + n < nv && v[k + n] == v[k]) ++n;
            *o++ = uint8_t(v[k] << 6 | (n - 1));
            k += n;
        }
        static constexpr uint8_t kLen[4] = {0, 1, 2, 4};
        const double iq = 1.0 / s.q;
        const auto quanta = [iq](float p) {
            constexpr double kLim = double(1 << 29);
            const double x = double(p) * iq;
            return int32_t(std::lrint(x >= -kLim ? (x <= kLim ? x : kLim) : (x < 0 ? -kLim : 0)));
        };
        const auto zigzag = [](int64_t d) {
            const int32_t t = int32_t(d);
            return (uint32_t(t) << 1) ^ uint32_t(t >> 31);
        };
        const auto classOf = [](uint32_t z) { return uint32_t(z != 0) + (z > 0xffu) + (z > 0xffffu); };
        int32_t px = s.ox, py = s.oy;
        uint8_t* control = nullptr;
        for (uint32_t k = 0; k < np; ++k) {
            const int32_t x = quanta(pt[2 * k]), y = quanta(pt[2 * k + 1]);
            const uint32_t zx = zigzag(int64_t(x) - px), zy = zigzag(int64_t(y) - py);
            const uint32_t lx = classOf(zx), ly = classOf(zy);
            if (k & 1) {
                *control |= uint8_t((lx | ly << 2) << 4);
            } else {
                control = o++;
                *control = uint8_t(lx | ly << 2);
            }
            std::memcpy(o, &zx, 4);
            o += kLen[lx];
            std::memcpy(o, &zy, 4);
            o += kLen[ly];
            px = x, py = y;
        }
        return o;
    }

    // Whether the same encoding is in s.g already (then 'off' is where); otherwise it is noted as being at 'off'.
    template <class State>
    static bool shared(State& s, const uint8_t* code, uint32_t len, uint32_t nv, uint32_t& off) {
        using Seen = typename State::Seen;
        uint64_t h = 0x9E3779B97F4A7C15ull ^ nv;
        uint32_t k = 0;
        for (; k + 8 <= len; k += 8) {
            uint64_t w;
            std::memcpy(&w, code + k, 8);
            h = (h ^ w) * 0xff51afd7ed558ccdull;
            h ^= h >> 29;
        }
        for (; k < len; ++k) h = (h ^ code[k]) * 0x100000001b3ull;
        const uint32_t h32 = uint32_t(h ^ (h >> 32));
        if (s.used * 2 >= s.seen.size() && s.seen.size() < State::kSeenMax) {
            DL::Vec<Seen> old(s.seen.size() * 2, Seen{0, 0, 0, 0});
            old.swap(s.seen);
            const size_t m = s.seen.size() - 1;
            for (const Seen& e : old) {
                if (!e.len) continue;
                size_t slot = e.h & m;
                while (s.seen[slot].len) slot = (slot + 1) & m;
                s.seen[slot] = e;
            }
        }
        const bool full = s.used * 2 >= s.seen.size();
        const size_t mask = s.seen.size() - 1;
        for (size_t slot = h32 & mask; len; slot = (slot + 1) & mask) {
            Seen& e = s.seen[slot];
            if (!e.len) {
                if (!full) {
                    e = Seen{h32, off, len, nv};
                    s.used++;
                }
                break;
            }
            if (e.h == h32 && e.len == len && e.nv == nv && std::memcmp(&s.g[e.off], code, len) == 0) {
                off = e.off;
                s.dedup++;
                return true;
            }
        }
        return false;
    }
};

}  // namespace leyenda::fastpath
