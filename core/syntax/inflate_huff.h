// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Huffman tables, bit reader and dynamic block headers shared by the inflate decoders.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace leyenda::infl {

constexpr size_t kWin = 32768;

// ---- Huffman tables ------------------------------------------------------------------------------------------
// An entry: bits 0-7 bits to consume at this level, 8-11 kind, 12-15 extra bits (or subtable index bits),
// 16-31 value (literal, length or distance base, or subtable offset).
enum Kind : uint32_t { kLit, kLen, kEob, kSub, kBad, kDist, kCode };

constexpr uint32_t entry(uint32_t len, Kind k, uint32_t extra, uint32_t val) {
    return len | (uint32_t(k) << 8) | (extra << 12) | (val << 16);
}
inline uint32_t eLen(uint32_t e) { return e & 0xff; }
inline Kind eKind(uint32_t e) { return Kind((e >> 8) & 0xf); }
inline uint32_t eExtra(uint32_t e) { return (e >> 12) & 0xf; }
inline uint32_t eVal(uint32_t e) { return e >> 16; }

constexpr uint16_t kLenBase[29] = {3,  4,  5,  6,  7,  8,  9,   10,  11,  13,  15,  17, 19, 23, 27,
                                   31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                   2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr uint16_t kDistBase[30] = {1,    2,    3,    4,    5,    7,     9,     13,    17,    25,
                                    33,   49,   65,   97,   129,  193,   257,   385,   513,   769,
                                    1025, 1537, 2049, 3073, 4097, 6145,  8193,  12289, 16385, 24577};
constexpr uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
                                    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

enum class Code { Codes, Lens, Dists };  // as zlib's inflate_table: which incomplete codes are accepted

struct Table {
    static constexpr int kMaxEntries = 1 << 15;
    std::vector<uint32_t> t = std::vector<uint32_t>(kMaxEntries);
    int bits = 0;  // primary index bits
    // Entries are not cleared between builds: a prefix has its subtable in this build when its stamp is 'gen'.
    std::vector<uint32_t> stamp = std::vector<uint32_t>(size_t(1) << 11, 0);
    uint32_t gen = 0;

    // Builds the canonical code of lens[0..n). False when zlib would reject the code lengths; a code zlib
    // accepts but cannot use (no symbols) decodes every input as invalid.
    bool build(const uint8_t* lens, int n, int primary, Code type) {
        int count[16] = {};
        for (int i = 0; i < n; ++i) ++count[lens[i]];
        int maxLen = 15;
        while (maxLen > 0 && count[maxLen] == 0) --maxLen;
        bits = std::min(primary, std::max(maxLen, 1));
        int left = 1;
        for (int l = 1; l <= 15; ++l) {
            left = (left << 1) - count[l];
            if (left < 0) return false;  // over-subscribed
        }
        // Incomplete: refused before anything is written (guessed block headers are refused here often).
        if (maxLen > 0 && left > 0 && (type == Code::Codes || maxLen != 1)) return false;
        // A complete code writes every entry; others leave places that decode as invalid.
        const bool complete = maxLen > 0 && left == 0;
        if (!complete) std::fill(t.begin(), t.begin() + (ptrdiff_t(1) << bits), entry(uint32_t(bits), kBad, 0, 0));
        if (maxLen == 0) return type != Code::Codes;
        int next[16];
        next[1] = 0;
        for (int l = 1; l < 15; ++l) next[l + 1] = (next[l] + count[l]) << 1;
        const int sb = maxLen - bits;  // subtable index bits
        ++gen;
        size_t used = size_t(1) << bits;
        for (int s = 0; s < n; ++s) {
            const int L = lens[s];
            if (!L) continue;
            uint32_t code = uint32_t(next[L]++), r = 0;
            for (int k = 0; k < L; ++k) r |= ((code >> k) & 1) << (L - 1 - k);  // deflate codes are read LSB first
            const uint32_t v = value(s, type);
            if (L <= bits) {
                const uint32_t e =
                    (v & 0xffff0000u) == 0xffff0000u ? entry(uint32_t(L), kBad, 0, 0) : (v | uint32_t(L));
                for (uint32_t k = r; k < (1u << bits); k += 1u << L) t[k] = e;
                continue;
            }
            const uint32_t pre = r & ((1u << bits) - 1);
            if (stamp[pre] != gen) {
                stamp[pre] = gen;
                if (used + (size_t(1) << sb) > size_t(kMaxEntries)) return false;
                t[pre] = entry(uint32_t(bits), kSub, uint32_t(sb), uint32_t(used));
                if (!complete)
                    std::fill(t.begin() + ptrdiff_t(used), t.begin() + ptrdiff_t(used + (size_t(1) << sb)),
                              entry(uint32_t(sb), kBad, 0, 0));
                used += size_t(1) << sb;
            }
            uint32_t* sub = t.data() + eVal(t[pre]);
            const int Ls = L - bits;
            const uint32_t e = (v & 0xffff0000u) == 0xffff0000u ? entry(uint32_t(Ls), kBad, 0, 0) : (v | uint32_t(Ls));
            for (uint32_t k = r >> bits; k < (1u << sb); k += 1u << Ls) sub[k] = e;
        }
        return true;
    }

    // The entry of symbol s without its length; 0xffff.... for symbols that are invalid when decoded.
    static uint32_t value(int s, Code type) {
        switch (type) {
            case Code::Codes: return entry(0, kCode, 0, uint32_t(s));
            case Code::Lens:
                if (s < 256) return entry(0, kLit, 0, uint32_t(s));
                if (s == 256) return entry(0, kEob, 0, 0);
                if (s < 286) return entry(0, kLen, kLenExtra[s - 257], kLenBase[s - 257]);
                return 0xffff0000u;
            case Code::Dists:
                if (s < 30) return entry(0, kDist, kDistExtra[s], kDistBase[s]);
                return 0xffff0000u;
        }
        return 0xffff0000u;
    }
};

// ---- bit reader ----------------------------------------------------------------------------------------------
// Past the end of the data it reads zeros; 'over' then says the decoding has used bits that are not there.
struct Bits {
    const uint8_t* base;
    size_t n;
    size_t p = 0;      // next byte to load
    uint64_t buf = 0;  // bits not yet used, LSB first
    int cnt = 0;

    Bits(const uint8_t* d, size_t len, uint64_t bit) : base(d), n(len) {
        p = size_t(bit >> 3);
        refill();
        drop(int(bit & 7));
    }
    uint64_t pos() const { return uint64_t(p) * 8 - uint64_t(cnt); }
    bool over() const { return pos() > uint64_t(n) * 8; }
    void refill() {
        if (p + 8 <= n) {
            uint64_t v;
            memcpy(&v, base + p, 8);
            buf |= v << cnt;
            p += size_t(63 - cnt) >> 3;
            cnt |= 56;
            return;
        }
        while (cnt <= 56) {
            buf |= uint64_t(p < n ? base[p] : 0) << cnt;
            ++p;
            cnt += 8;
        }
    }
    uint32_t peek(int k) const { return uint32_t(buf & ((uint64_t(1) << k) - 1)); }
    void drop(int k) { buf >>= k; cnt -= k; }
    uint32_t take(int k) {  // k <= 32, after a refill that left enough bits
        const uint32_t v = peek(k);
        drop(k);
        return v;
    }
    uint32_t get(int k) {
        if (cnt < k) refill();
        return take(k);
    }
    void align() { drop(cnt & 7); }
};

inline uint32_t lookup(const Table& T, Bits& b) {
    uint32_t e = T.t[b.peek(T.bits)];
    if (eKind(e) == kSub) {
        b.drop(T.bits);
        e = T.t[eVal(e) + b.peek(int(eExtra(e)))];
    }
    b.drop(int(eLen(e)));
    return e;
}

inline const Table& fixedLens() {
    static const Table t = [] {
        Table x;
        uint8_t l[288];
        std::fill(l, l + 144, 8);
        std::fill(l + 144, l + 256, 9);
        std::fill(l + 256, l + 280, 7);
        std::fill(l + 280, l + 288, 8);
        x.build(l, 288, 10, Code::Lens);
        return x;
    }();
    return t;
}
inline const Table& fixedDists() {
    static const Table t = [] {
        Table x;
        uint8_t l[32];  // as zlib: 32 codes of 5 bits, a complete code; 30 and 31 decode as invalid
        std::fill(l, l + 32, 5);
        x.build(l, 32, 8, Code::Dists);
        return x;
    }();
    return t;
}

// Reads a dynamic block's code lengths (BFINAL and BTYPE already read) into lit and dist. False as zlib's errors.
inline bool dynamicHeader(Bits& b, Table& codes, Table& lit, Table& dist) {

        b.refill();
        const int nlen = int(b.take(5)) + 257, ndist = int(b.take(5)) + 1, ncode = int(b.take(4)) + 4;
        if (nlen > 286 || ndist > 30) return false;
        static constexpr uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        uint8_t cl[19] = {};
        b.refill();
        for (int i = 0; i < ncode; ++i) {
            if (i == 14) b.refill();  // 14 * 3 bits, then up to 15 more
            cl[order[i]] = uint8_t(b.take(3));
        }
        if (!codes.build(cl, 19, 7, Code::Codes)) return false;
        uint8_t lens[320];
        int i = 0;
        while (i < nlen + ndist) {
            b.refill();
            const uint32_t e = lookup(codes, b);
            if (eKind(e) != kCode) return false;
            const uint32_t s = eVal(e);
            if (s < 16) {
                lens[i++] = uint8_t(s);
                continue;
            }
            int rep;
            uint8_t v = 0;
            if (s == 16) {
                if (i == 0) return false;
                v = lens[i - 1];
                rep = 3 + int(b.take(2));
            } else if (s == 17) {
                rep = 3 + int(b.take(3));
            } else {
                rep = 11 + int(b.take(7));
            }
            if (i + rep > nlen + ndist) return false;
            std::fill(lens + i, lens + i + rep, v);
            i += rep;
        }
        if (b.over()) return false;
        if (lens[256] == 0) return false;
        if (!lit.build(lens, nlen, 11, Code::Lens)) return false;
        if (!dist.build(lens + nlen, ndist, 8, Code::Dists)) return false;
        return true;
}

}  // namespace leyenda::infl
