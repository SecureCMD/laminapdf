// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Parallel inflate of large zlib streams.
//
// Deflate data has no index: a block starts wherever the previous one ends, and copies reach up to 32 KB back.
// The compressed data is cut into chunks; for each, a worker looks for the first bit at which a dynamic Huffman
// block header is valid (by the same rules zlib applies) and decodes from there with the 32 KB before it
// unknown: bytes copied from it are kept as markers (symbols 256 + their place in that window). Each chunk ends
// at the first block boundary past the start of the next one.
//
// The chunks are then joined in order. A chunk is used only when it starts exactly where the one before ended,
// which makes its decoding the stream's own; its markers are then replaced from the 32 KB before it. A chunk
// that does not fit (a block start missed or guessed wrong) is decoded in turn by zlib from where the stream
// stands, which also gives damaged or truncated data exactly the output of a plain inflate.
#include <zlib.h>

#include <algorithm>
#include <bit>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "syntax/filters.h"

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace leyenda {
namespace {

constexpr size_t kWin = 32768;
constexpr size_t kAutoMin = size_t(32) << 20;  // compressed size from which flateParallel works on its own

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
        // A complete code writes every entry; others leave places that decode as invalid.
        const bool complete = maxLen > 0 && left == 0;
        if (!complete) std::fill(t.begin(), t.begin() + (ptrdiff_t(1) << bits), entry(uint32_t(bits), kBad, 0, 0));
        if (maxLen == 0) return type != Code::Codes;
        if (left > 0 && (type == Code::Codes || maxLen != 1)) return false;  // incomplete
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

const Table& fixedLens() {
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
const Table& fixedDists() {
    static const Table t = [] {
        Table x;
        uint8_t l[30];
        std::fill(l, l + 30, 5);
        x.build(l, 30, 8, Code::Dists);
        return x;
    }();
    return t;
}

// ---- chunk decoder ---------------------------------------------------------------------------------------------
struct Decoder {
    Table lit, dist, codes;
    uint16_t* out = nullptr;  // symbols: bytes, or 256 + a place in the unknown window; cap + kSlack of them
    size_t o = 0, cap = 0;
    bool known = false;  // decoding from the start of the stream: nothing before it to copy from

    // Reads a dynamic block's code lengths (BFINAL and BTYPE already read). False as zlib's errors.
    bool dynamicHeader(Bits& b) {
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

    // Copies len symbols from d back, 8 at a time (out has slack). Below 8 the first 8 repeat the d symbols
    // before q; from there on the copy reads a whole number of periods back, at least 8.
    static void copyMatch(uint16_t* q, size_t d, size_t len) {
#if defined(__aarch64__)
        static constexpr uint8_t kRep[8][16] = {
            {0}, {0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1}, {0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3},
            {0, 1, 2, 3, 4, 5, 0, 1, 2, 3, 4, 5, 0, 1, 2, 3}, {0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7},
            {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 1, 2, 3, 4, 5}, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2, 3},
            {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 0, 1}};
        static constexpr uint8_t kPeriod[8] = {0, 8, 8, 9, 8, 10, 12, 14};
        const uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(q - d));
        size_t r = d;
        if (d < 8) {
            vst1q_u8(reinterpret_cast<uint8_t*>(q), vqtbl1q_u8(v, vld1q_u8(kRep[d])));
            r = kPeriod[d];
        } else {
            vst1q_u8(reinterpret_cast<uint8_t*>(q), v);
        }
        for (size_t j = 8; j < len; j += 8) memcpy(q + j, q + j - r, 16);
#else
        const uint16_t* src = q - d;
        if (d >= 8) {
            for (size_t j = 0; j < len; j += 8) memcpy(q + j, src + j, 16);
        } else {
            for (size_t j = 0; j < len; ++j) q[j] = src[j];
        }
#endif
    }

    // Decodes the symbols of one Huffman block, up to its end-of-block code. The bit reader and the output
    // position are worked on in locals (kept in registers) and stored back on the way out.
    bool huffBlock(Bits& bits, const Table& L, const Table& D) {
        Bits b = bits;
        size_t at = o;
        uint16_t* const w = out;
        const uint32_t* const lt = L.t.data();
        const uint32_t* const dt = D.t.data();
        const int lb = L.bits, db = D.bits;
        auto look = [&b](const uint32_t* t, int tb) {
            uint32_t e = t[b.peek(tb)];
            if (eKind(e) == kSub) {
                b.drop(tb);
                e = t[eVal(e) + b.peek(int(eExtra(e)))];
            }
            b.drop(int(eLen(e)));
            return e;
        };
        bool ok = false;
        for (;;) {
            if (at + 258 > cap) break;
            b.refill();  // 56+ bits: a length (15 + 5) and a distance code (15) need 35; its extra bits refill again
            uint32_t e = look(lt, lb);
            const Kind k = eKind(e);
            if (k == kLit) {
                w[at++] = uint16_t(eVal(e));
                if (eLen(e) <= 9) {  // short codes: a second literal while the buffer still has enough bits
                    e = lt[b.peek(lb)];
                    if (eKind(e) == kLit) {
                        b.drop(int(eLen(e)));
                        w[at++] = uint16_t(eVal(e));
                    }
                }
            } else if (k == kLen) {
                const size_t len = eVal(e) + b.take(int(eExtra(e)));
                const uint32_t de = look(dt, db);
                if (eKind(de) != kDist) break;
                b.refill();
                const size_t d = eVal(de) + b.take(int(eExtra(de)));
                uint16_t* q = w + at;
                if (d <= at) {
                    copyMatch(q, d, len);
                } else {
                    if (known) break;  // too far back
                    for (size_t j = 0; j < len; ++j) {
                        const ptrdiff_t from = ptrdiff_t(at + j) - ptrdiff_t(d);
                        q[j] = from < 0 ? uint16_t(256 + ptrdiff_t(kWin) + from) : w[from];
                    }
                }
                at += len;
            } else if (k == kEob) {
                ok = !b.over();
                break;
            } else {
                break;
            }
            if (b.over()) break;
        }
        bits = b;
        o = at;
        return ok;
    }

    bool storedBlock(Bits& b) {
        b.align();
        b.refill();
        const uint32_t len = b.take(16), nlen = b.take(16);
        if (len != (~nlen & 0xffff)) return false;
        if (o + len > cap) return false;
        for (uint32_t k = 0; k < len; ++k) {
            if (b.cnt < 8) b.refill();
            out[o++] = uint16_t(b.take(8));
        }
        return !b.over();
    }

    // Decodes blocks from 'start' until the first block boundary at or past 'stop', or the final block.
    // 'firstDynamic': the first block must be a dynamic one (a guessed start). Sets 'end' and 'final'.
    bool run(const uint8_t* in, size_t n, uint64_t start, uint64_t stop, bool firstDynamic, uint64_t& end,
             bool& final) {
        Bits b(in, n, start);
        o = 0;
        for (bool first = true;; first = false) {
            b.refill();
            const bool last = b.take(1);
            const uint32_t type = b.take(2);
            bool ok;
            if (first && firstDynamic && type != 2) return false;
            if (type == 0) ok = storedBlock(b);
            else if (type == 1) ok = huffBlock(b, fixedLens(), fixedDists());
            else if (type == 2) ok = dynamicHeader(b) && huffBlock(b, lit, dist);
            else ok = false;
            if (!ok) return false;
            if (last || b.pos() >= stop) {
                end = b.pos();
                final = last;
                return true;
            }
        }
    }
};

// A quick look at a guessed dynamic block header before decoding it: its type, its counts, and a complete code
// for the code lengths (zlib accepts no other), which few places in compressed data have by chance.
inline bool maybeDynamic(const uint8_t* in, size_t n, uint64_t bit) {
    const size_t p = size_t(bit >> 3);
    const int sh = int(bit & 7);
    if (p + 16 > n) return p + 4 <= n;  // near the end: left to the decoder
    uint64_t a, b;
    memcpy(&a, in + p, 8);
    memcpy(&b, in + p + 8, 8);
    const uint64_t v = sh ? (a >> sh) | (b << (64 - sh)) : a, v2 = b >> sh;  // bits 0..63, then 64.. (57+ of them)
    if (((v >> 1) & 3) != 2) return false;                            // BTYPE
    if (((v >> 3) & 31) > 29 || ((v >> 8) & 31) > 29) return false;  // HLIT, HDIST
    const int ncode = int((v >> 13) & 15) + 4;
    int kraft = 0;
    for (int i = 0; i < ncode; ++i) {
        const int off = 17 + 3 * i;
        const uint64_t w = off + 3 <= 64 ? v >> off : off >= 64 ? v2 >> (off - 64) : (v >> off) | (v2 << (64 - off));
        const int l = int(w & 7);
        if (l) kraft += 128 >> l;
    }
    return kraft == 128;
}

// The bits, of the 64 starting at byte p, where maybeDynamic can hold (bit i: the header at p * 8 + i): BTYPE 2,
// HLIT and HDIST at most 29. Needs 16 bytes at p.
inline uint64_t dynamicCandidates(const uint8_t* in, size_t p) {
    uint64_t a, b;
    memcpy(&a, in + p, 8);
    memcpy(&b, in + p + 8, 8);
    auto at = [a, b](int k) { return (a >> k) | (b << (64 - k)); };  // bit i: the bit at i + k (1 <= k < 64)
    const uint64_t btype = ~at(1) & at(2);                    // bit 1 clear, bit 2 set
    const uint64_t hlit = at(4) & at(5) & at(6) & at(7);      // HLIT 30 or 31
    const uint64_t hdist = at(9) & at(10) & at(11) & at(12);  // HDIST 30 or 31
    return btype & ~hlit & ~hdist;
}

// Symbol buffers: allocated without being written, so only the part a chunk uses takes memory.
constexpr size_t kSlack = 258 + 16;  // a copy may write past the chunk's cap (see Decoder::huffBlock)
using Syms = std::unique_ptr<uint16_t[]>;

struct Chunk {
    bool ok = false, final = false, resolved = false;
    uint64_t start = 0, end = 0;
    Syms sym;                    // the decoded symbols
    size_t len = 0;
    std::vector<uint8_t> prev;   // the 32 KB before the chunk, once known
    std::vector<uint8_t> bytes;  // the data, once resolved
};

// The last 32 KB of output, for markers and for zlib to continue from.
struct Window {
    uint8_t w[kWin] = {};
    size_t have = 0;
    void add(const uint8_t* d, size_t k) {
        if (k >= kWin) {
            memcpy(w, d + k - kWin, kWin);
        } else {
            memmove(w, w + k, kWin - k);
            memcpy(w + kWin - k, d, k);
        }
        have = std::min(kWin, have + k);
    }
};

// Bytes of symbols, markers taken from the window before them (full: every place has data). One table holds
// both: a symbol indexes it as it is.
void resolve(const uint16_t* sym, size_t len, const uint8_t* prev, uint8_t* out) {
    std::unique_ptr<uint8_t[]> t(new uint8_t[256 + kWin]);
    for (int i = 0; i < 256; ++i) t[size_t(i)] = uint8_t(i);
    memcpy(t.get() + 256, prev, kWin);
    const uint8_t* T = t.get();
    size_t k = 0;
    for (; k + 16 <= len; k += 16) {
        uint16_t any = 0;
        for (size_t j = 0; j < 16; ++j) any |= sym[k + j];
        if (any < 256) {  // no marker: narrowed as a vector
            for (size_t j = 0; j < 16; ++j) out[k + j] = uint8_t(sym[k + j]);
        } else {
            for (size_t j = 0; j < 16; ++j) out[k + j] = T[sym[k + j]];
        }
    }
    for (; k < len; ++k) out[k] = T[sym[k]];
}

}  // namespace

bool flateParallel(const uint8_t* in, size_t n, const std::function<bool(std::vector<uint8_t>&&)>& onBuffer,
                   size_t chunk, int threads, const std::function<void(size_t)>& consumed) {
    if (n < 2 || !((in[0] & 0x0f) == 8 && (in[0] >> 4) <= 7 && ((in[0] << 8) | in[1]) % 31 == 0 && !(in[1] & 0x20)))
        return false;
    if (threads <= 0) threads = int(std::min(std::thread::hardware_concurrency(), 16u));
    if (chunk == 0) {
        if (n < kAutoMin || threads < 2) return false;
        chunk = size_t(1) << 20;
    }
    in += 2;
    n -= 2;
    const size_t chunks = (n + chunk - 1) / chunk;
    const size_t ahead = size_t(threads) + 2;  // chunks decoded or decoding past the one being joined
    // Decoded output a chunk may hold, in symbols: well above what real data gives (about 1032 bytes per
    // compressed byte at most); a chunk beyond it is left to zlib.
    const size_t cap = std::clamp<size_t>(chunk * 16, size_t(1) << 20, size_t(1) << 30);

    using ChunkP = std::shared_ptr<Chunk>;
    std::mutex mu;
    std::condition_variable cv;
    std::deque<ChunkP> ready;      // decoded chunks base .. base + ready.size() - 1 (null: not yet)
    std::deque<ChunkP> toResolve;  // joined chunks whose bytes are still to make
    std::vector<Syms> spare;       // symbol buffers to reuse
    size_t base = 0, nextJob = 0;
    std::atomic<bool> stop{false};

    auto release = [&](Syms s) {  // under the lock
        if (s) spare.push_back(std::move(s));
    };

    auto worker = [&] {
        auto dp = std::make_unique<Decoder>();
        Decoder& dec = *dp;
        dec.cap = cap;
        Syms buf;
        std::unique_lock<std::mutex> lk(mu);
        for (;;) {
            cv.wait(lk, [&] { return stop || !toResolve.empty() || (nextJob < chunks && nextJob < base + ahead); });
            if (stop) return;
            if (!toResolve.empty()) {  // first: the reader waits for these
                ChunkP c = std::move(toResolve.front());
                toResolve.pop_front();
                lk.unlock();
                c->bytes.resize(c->len);
                resolve(c->sym.get(), c->len, c->prev.data(), c->bytes.data());
                c->prev = {};
                lk.lock();
                release(std::move(c->sym));
                c->resolved = true;
                cv.notify_all();
                continue;
            }
            const size_t i = nextJob++;
            if (!buf) {
                if (!spare.empty()) buf = std::move(spare.back()), spare.pop_back();
                else buf.reset(new uint16_t[cap + kSlack]);
            }
            lk.unlock();
            auto c = std::make_shared<Chunk>();
            dec.out = buf.get();
            const uint64_t lo = uint64_t(i) * chunk * 8;
            const uint64_t stopBit = std::min<uint64_t>(uint64_t(i + 1) * chunk, n) * 8;
            dec.known = i == 0;
            if (i == 0) {
                c->ok = dec.run(in, n, 0, stopBit, false, c->end, c->final);
            } else {
                auto tryAt = [&](uint64_t b) {  // false: stop asked
                    if (!maybeDynamic(in, n, b)) return true;
                    if (stop.load(std::memory_order_relaxed)) return false;
                    if (dec.run(in, n, b, stopBit, true, c->end, c->final)) {
                        c->ok = true;
                        c->start = b;
                    }
                    return true;
                };
                uint64_t b = lo;  // lo is a byte boundary
                for (; b < stopBit && !c->ok && size_t(b >> 3) + 24 <= n; b += 64) {  // every p of the 64: p + 16 <= n
                    uint64_t m = dynamicCandidates(in, size_t(b >> 3));
                    if (stopBit - b < 64) m &= (uint64_t(1) << (stopBit - b)) - 1;
                    for (; m && !c->ok; m &= m - 1)
                        if (!tryAt(b + uint64_t(std::countr_zero(m)))) return;
                }
                for (; b < stopBit && !c->ok; ++b)
                    if (!tryAt(b)) return;
            }
            if (c->ok) {
                c->sym = std::move(buf);
                c->len = dec.o;
            }
            lk.lock();
            if (i >= base) ready[i - base] = std::move(c);
            else if (c->sym) release(std::move(c->sym));
            cv.notify_all();
        }
    };

    {
        std::lock_guard<std::mutex> lk(mu);
        ready.resize(std::min(chunks, ahead + 1));
    }
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; ++t) pool.emplace_back(worker);

    // Joins the chunks in order. 'pos': where the stream stands, a block boundary.
    Window win;
    uint64_t pos = 0;
    bool more = true;
    std::deque<ChunkP> pending;  // joined, handed on once resolved
    std::vector<uint8_t> zbuf;   // zlib's output, handed on in pieces

    auto takeChunk = [&](bool wait) -> ChunkP {  // the next chunk in order (null when not waiting for it)
        std::unique_lock<std::mutex> lk(mu);
        if (wait) cv.wait(lk, [&] { return ready.front() != nullptr; });
        ChunkP c = std::move(ready.front());
        ready.pop_front();
        ready.emplace_back();  // room for the chunk 'ahead' further on
        ++base;
        cv.notify_all();
        return c;
    };
    // Hands on joined chunks: those resolved, or all of them (waiting) with 'all'; while 'more'.
    auto flush = [&](bool all, size_t keep) {
        while (more && pending.size() > keep) {
            {
                std::unique_lock<std::mutex> lk(mu);
                if (!all && !pending.front()->resolved) return;
                cv.wait(lk, [&] { return pending.front()->resolved; });
            }
            ChunkP c = std::move(pending.front());
            pending.pop_front();
            if (!c->bytes.empty()) more = onBuffer(std::move(c->bytes));
        }
    };

    // Decodes with zlib from 'pos' up to the first block boundary at or past 'stopBit'. False at the end of
    // the stream, at damaged data or when the reader stops.
    auto viaZlib = [&](uint64_t stopBit) -> bool {
        z_stream zs{};
        if (inflateInit2(&zs, -15) != Z_OK) return false;
        if (win.have) inflateSetDictionary(&zs, win.w + kWin - win.have, uInt(win.have));
        size_t p = size_t(pos >> 3);
        if (pos & 7) {
            if (p >= n) { inflateEnd(&zs); return false; }
            inflatePrime(&zs, int(8 - (pos & 7)), in[p] >> (pos & 7));
            ++p;
        }
        zs.next_in = const_cast<Bytef*>(in + p);
        zs.avail_in = uInt(std::min<size_t>(n - std::min(n, p), 1u << 30));
        size_t fed = zs.avail_in, have = 0;
        bool go = true, atBoundary = false;
        zbuf.resize(size_t(1) << 20);
        auto emit = [&] {
            if (!have) return true;
            win.add(zbuf.data(), have);
            zbuf.resize(have);
            const bool r = onBuffer(std::move(zbuf));
            zbuf.assign(size_t(1) << 20, 0);
            have = 0;
            return r;
        };
        for (;;) {
            if (zs.avail_in == 0 && p + fed < n) {
                const size_t k = std::min<size_t>(n - (p + fed), 1u << 30);
                zs.next_in = const_cast<Bytef*>(in + p + fed);
                zs.avail_in = uInt(k);
                fed += k;
            }
            // Z_BLOCK returns at each block boundary and does not move past one: a single byte without it
            // enters the next block (and may pass empty ones: any boundary further on serves as well).
            zs.next_out = zbuf.data() + have;
            zs.avail_out = uInt(atBoundary ? 1 : zbuf.size() - have);
            const int ret = inflate(&zs, atBoundary ? Z_NO_FLUSH : Z_BLOCK);
            have = size_t(zs.next_out - zbuf.data());
            const bool end = ret == Z_STREAM_END || (ret != Z_OK && ret != Z_BUF_ERROR) ||
                             (ret == Z_BUF_ERROR && zs.avail_in == 0 && p + fed >= n);
            if (end) {
                emit();
                go = false;
                break;
            }
            if (have == zbuf.size() && !emit()) { go = false; break; }
            atBoundary = (zs.data_type & 128) != 0;
            if (atBoundary && (zs.data_type & 64)) {  // the end of the final block: the end of the stream
                emit();
                go = false;
                break;
            }
            if (atBoundary) {
                const uint64_t at = uint64_t(zs.next_in - in) * 8 - uint64_t(zs.data_type & 7);
                if (at >= stopBit) {
                    pos = at;
                    go = emit();
                    break;
                }
            }
        }
        inflateEnd(&zs);
        return go;
    };

    for (size_t i = 0; i < chunks && more; ++i) {
        const uint64_t stopBit = std::min<uint64_t>(uint64_t(i + 1) * chunk, n) * 8;
        if (consumed && pos >= 8) consumed(2 + size_t(pos >> 3) - 1);  // nothing reads before the stream's place
        ChunkP c = takeChunk(pos < stopBit);  // past it already (zlib ran on): its decoding is not needed
        bool use = pos < stopBit && c->ok && c->start == pos;
        if (use && win.have < kWin) {  // near the start: markers may point before the data, which is an error
            const size_t gap = kWin - win.have;
            for (size_t k = 0; k < c->len && use; ++k)
                if (c->sym[k] >= 256 && size_t(c->sym[k] - 256) < gap) use = false;
        }
        if (!use) {
            if (c && c->sym) {
                std::lock_guard<std::mutex> lk(mu);
                release(std::move(c->sym));
            }
            if (pos >= stopBit) continue;
            flush(true, 0);
            if (more) more = viaZlib(stopBit);
            continue;
        }
        // The window after this chunk is all the next one needs: only its last 32 KB are resolved here.
        c->prev.assign(win.w, win.w + kWin);
        const size_t tail = std::min(c->len, kWin);
        uint8_t last[kWin];
        resolve(c->sym.get() + (c->len - tail), tail, c->prev.data(), last);
        win.add(last, tail);
        pos = c->end;
        {
            std::lock_guard<std::mutex> lk(mu);
            toResolve.push_back(c);
            cv.notify_all();
        }
        pending.push_back(c);
        flush(false, 0);
        flush(true, size_t(threads));  // a bounded number waiting to be handed on
        if (c->final) break;
    }
    flush(true, 0);
    {
        std::lock_guard<std::mutex> lk(mu);
        stop = true;
        cv.notify_all();
    }
    for (auto& th : pool) th.join();
    return true;
}

}  // namespace leyenda
