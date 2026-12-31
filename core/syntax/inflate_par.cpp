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
#include <array>
#include <bit>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <type_traits>

#include "syntax/filters.h"
#include "syntax/inflate_copy.h"
#include "syntax/inflate_huff.h"

namespace leyenda {
namespace {

using namespace infl;
constexpr size_t kAutoMin = size_t(32) << 20;  // compressed size from which flateParallel works on its own
// How far into its chunk a thread looks for a block to start from. Past it the chunk is left to zlib at once:
// inside one long block (or a run of fixed-code blocks, which have no header to find) there is nothing to find,
// and the joining thread would otherwise wait for the whole chunk to be searched before decoding it itself.
constexpr size_t kSearchMax = size_t(256) << 10;
// Bytes that may follow the final block of a stream: its checksum, and some to spare.
constexpr size_t kFinalTail = 64;

// ---- chunk decoder ---------------------------------------------------------------------------------------------
// Copies len bytes from d back to q (overlapping forward: each byte may be one written by this copy). Writes up to
// 15 bytes past q + len.
inline void copyBytes(uint8_t* q, size_t d, size_t len) {
    const uint8_t* s = q - d;
    if (d >= 16) {
        for (size_t k = 0; k < len; k += 16) memcpy(q + k, s + k, 16);
    } else if (d == 1) {
        memset(q, *s, len);
    } else if (d >= 8) {
        for (size_t k = 0; k < len; k += 8) memcpy(q + k, s + k, 8);
    } else {
        for (size_t k = 0; k < len; ++k) q[k] = s[k];
    }
}

struct Decoder {
    Table lit, dist, codes;
    uint16_t* out = nullptr;  // symbols: bytes, or 256 + a place in the unknown window; cap + kSlack of them
    // Bytes from 'split' on, once the 32 KB before a block boundary hold no marker: no later match can copy one,
    // so the rest of the chunk is decoded as plain bytes. They go in the same buffer, right after the symbols
    // (bout, at out + split), starting with the 32 KB before split; o and cap then count from there (base
    // places before it).
    uint8_t* bout = nullptr;
    size_t o = 0, cap = 0;
    size_t total = 0;  // places out holds (cap + kSlack symbols)
    size_t base = 0;
    size_t split = 0;  // where bytes start (the length when there are none)
    size_t dirty = 0;  // symbols from here on hold no marker, as far as this decoder can tell
    bool bytes = false, mayBytes = true;
    size_t length() const { return bytes ? base + o : o; }
    bool known = false;  // decoding from the start of the stream: nothing before it to copy from

    bool dynamicHeader(Bits& b) { return infl::dynamicHeader(b, codes, lit, dist); }

    // Copies len symbols from d back (the CPU's build, chosen when the decoder is made).
    flatecopy::CopyFn copy = flatecopy::bestCopy();

    // A match of len from d back at 'at', as symbols (markers for what lies before the chunk) or as bytes. False
    // when it reaches too far back.
    template <bool kBytes>
    bool place(std::conditional_t<kBytes, uint8_t, uint16_t>* w, size_t at, size_t d, size_t len) {
        if constexpr (kBytes) {
            if (d > at) return false;
            copyBytes(w + at, d, len);
            return true;
        } else {
            uint16_t* q = w + at;
            if (d <= at) {
                if (at - d < dirty) dirty = at + len;  // it may copy markers
                copy(q, d, len);
                return true;
            }
            if (known) return false;
            for (size_t j = 0; j < len; ++j) {
                const ptrdiff_t from = ptrdiff_t(at + j) - ptrdiff_t(d);
                q[j] = from < 0 ? uint16_t(256 + ptrdiff_t(kWin) + from) : w[from];
            }
            dirty = at + len;
            return true;
        }
    }

    // Decodes one Huffman block, up to its end-of-block code, as symbols or (kBytes) as bytes. The bit reader and
    // the output position are worked on in locals (kept in registers) and stored back on the way out.
    template <bool kBytes>
    bool huffBlock(Bits& bits, const Table& L, const Table& D) {
        using Out = std::conditional_t<kBytes, uint8_t, uint16_t>;
        Bits b = bits;
        size_t at = o;
        Out* const w = [this] {
            if constexpr (kBytes) return bout;
            else return out;
        }();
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
        // Fast loop: with 16 input bytes left a refill reads 8 at once and cannot pass the end, so neither needs a
        // test. The next symbol's entry is read before a match is copied, and up to three literals share a refill.
        auto refill = [&b] {
            uint64_t v;
            memcpy(&v, b.base + b.p, 8);
            b.buf |= v << b.cnt;
            b.p += size_t(63 - b.cnt) >> 3;
            b.cnt |= 56;
        };
        if (b.p + 16 <= b.n) {
            refill();
            uint32_t e = lt[b.peek(lb)];
            while (b.p + 16 <= b.n && at + 258 <= cap) {
                refill();
                if (eKind(e) == kLit) {
                    b.drop(int(eLen(e)));
                    w[at++] = Out(eVal(e));
                    e = lt[b.peek(lb)];
                    if (eKind(e) != kLit) continue;
                    b.drop(int(eLen(e)));
                    w[at++] = Out(eVal(e));
                    e = lt[b.peek(lb)];
                    if (eKind(e) != kLit) continue;
                    b.drop(int(eLen(e)));
                    w[at++] = Out(eVal(e));
                    e = lt[b.peek(lb)];
                    continue;
                }
                if (eKind(e) == kSub) {
                    b.drop(lb);
                    e = lt[eVal(e) + b.peek(int(eExtra(e)))];
                }
                const Kind k = eKind(e);
                if (k == kLen) {
                    uint64_t saved = b.buf;  // code and extra bits in one shift; the value from the bits before it
                    int cl = int(eLen(e)), x = int(eExtra(e));
                    b.drop(cl + x);
                    const size_t len = eVal(e) + size_t((saved >> cl) & ((uint64_t(1) << x) - 1));
                    uint32_t de = dt[b.peek(db)];
                    if (eKind(de) == kSub) {
                        b.drop(db);
                        de = dt[eVal(de) + b.peek(int(eExtra(de)))];
                    }
                    if (eKind(de) != kDist) {
                        bits = b;
                        o = at;
                        return false;
                    }
                    refill();  // the distance code's rest and extra bits (15 + 13), then the next entry's 11
                    saved = b.buf;
                    cl = int(eLen(de)), x = int(eExtra(de));
                    b.drop(cl + x);
                    const size_t d = eVal(de) + size_t((saved >> cl) & ((uint64_t(1) << x) - 1));
                    e = lt[b.peek(lb)];
                    if (!place<kBytes>(w, at, d, len)) {  // too far back
                        bits = b;
                        o = at;
                        return false;
                    }
                    at += len;
                } else if (k == kLit) {
                    b.drop(int(eLen(e)));
                    w[at++] = Out(eVal(e));
                    e = lt[b.peek(lb)];
                } else {
                    b.drop(int(eLen(e)));
                    bits = b;
                    o = at;
                    return k == kEob;  // inside the data: not over
                }
            }
        }
        for (;;) {
            if (at + 258 > cap) break;
            b.refill();  // 56+ bits: a length (15 + 5) and a distance code (15) need 35; its extra bits refill again
            uint32_t e = look(lt, lb);
            const Kind k = eKind(e);
            if (k == kLit) {
                w[at++] = Out(eVal(e));
                if (eLen(e) <= 9) {  // short codes: a second literal while the buffer still has enough bits
                    e = lt[b.peek(lb)];
                    if (eKind(e) == kLit) {
                        b.drop(int(eLen(e)));
                        w[at++] = Out(eVal(e));
                    }
                }
            } else if (k == kLen) {
                const size_t len = eVal(e) + b.take(int(eExtra(e)));
                const uint32_t de = look(dt, db);
                if (eKind(de) != kDist) break;
                b.refill();
                const size_t d = eVal(de) + b.take(int(eExtra(de)));
                if (!place<kBytes>(w, at, d, len)) break;  // too far back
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

    template <bool kBytes>
    bool storedBlock(Bits& b) {
        b.align();
        b.refill();
        const uint32_t len = b.take(16), nlen = b.take(16);
        if (len != (~nlen & 0xffff)) return false;
        if (o + len > cap) return false;
        if (b.over() || b.pos() / 8 + len > b.n) return false;
        uint32_t k = 0;
        if constexpr (kBytes) {
            for (; b.cnt >= 8 && k < len; ++k) bout[o++] = uint8_t(b.take(8));  // bytes already in the bit buffer
        } else {
            for (; b.cnt >= 8 && k < len; ++k) out[o++] = uint16_t(b.take(8));
        }
        const uint8_t* p = b.base + b.pos() / 8;
        if constexpr (kBytes) {
            memcpy(bout + o, p, len - k);
            o += len - k;
        } else {
            for (uint32_t r = k; r < len; ++r) out[o++] = p[r - k];
        }
        b = Bits(b.base, b.n, (uint64_t(p - b.base) + (len - k)) * 8);
        return true;
    }

    // Decodes blocks from 'start' until the first block boundary at or past 'stop', or the final block.
    // 'firstDynamic': the first block must be a dynamic one (a guessed start; a guessed stored block passes false).
    // Sets 'end' and 'final'.
    bool run(const uint8_t* in, size_t n, uint64_t start, uint64_t stop, bool firstDynamic, uint64_t& end,
             bool& final) {
        Bits b(in, n, start);
        o = 0;
        cap = total;
        base = 0;
        dirty = 0;
        bytes = false;
        for (bool first = true;; first = false) {
            b.refill();
            const bool last = b.take(1);
            const uint32_t type = b.take(2);
            bool ok;
            if (first && firstDynamic && type != 2) return false;
            if (bytes) {
                if (type == 0) ok = storedBlock<true>(b);
                else if (type == 1) ok = huffBlock<true>(b, fixedLens(), fixedDists());
                else if (type == 2) ok = dynamicHeader(b) && huffBlock<true>(b, lit, dist);
                else ok = false;
            } else {
                if (type == 0) ok = storedBlock<false>(b);
                else if (type == 1) ok = huffBlock<false>(b, fixedLens(), fixedDists());
                else if (type == 2) ok = dynamicHeader(b) && huffBlock<false>(b, lit, dist);
                else ok = false;
            }
            if (!ok) return false;
            if (last || b.pos() >= stop) {
                end = b.pos();
                final = last;
                if (!bytes) split = o;
                return true;
            }
            // The window is clean: bytes. The byte part (cap - base + kSlack bytes from out + split) fits in the
            // buffer as long as split + kWin <= total.
            if (!bytes && mayBytes && o >= kWin && o + kWin <= total && o - std::min(o, dirty) >= kWin) {
                bout = reinterpret_cast<uint8_t*>(out + o);
                for (size_t k = 0; k < kWin; ++k) bout[k] = uint8_t(out[o - kWin + k]);
                split = o;
                base = o - kWin;
                cap = total - base;
                o = kWin;
                bytes = true;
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
    // The code lengths' lengths, 3 bits each from bit 17 (57 bits at most), four at a time.
    static const auto kraft4 = [] {
        std::array<uint16_t, 4096> t{};
        for (int x = 0; x < 4096; ++x)
            for (int k = 0; k < 4; ++k)
                if (const int l = (x >> (3 * k)) & 7) t[size_t(x)] = uint16_t(t[size_t(x)] + (128 >> l));
        return t;
    }();
    const uint64_t w = ((v >> 17) | (v2 << 47)) & ((uint64_t(1) << (3 * ncode)) - 1);
    const int kraft = kraft4[w & 4095] + kraft4[(w >> 12) & 4095] + kraft4[(w >> 24) & 4095] +
                      kraft4[(w >> 36) & 4095] + kraft4[(w >> 48) & 4095];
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

// The bits, of the 64 starting at byte p, where a stored block's header can begin: the four bytes after its byte
// hold LEN and its complement NLEN (byte aligned), and the header (BFINAL, BTYPE 00) lies in its last six bits
// with nothing but padding after it. Of the places in a byte the last one is taken; the joining thread treats the
// others as the same block (storedSame). Needs 12 bytes at p.
inline uint64_t storedCandidates(const uint8_t* in, size_t p) {
    uint64_t m = 0;
    for (size_t q = p + 1; q <= p + 8; ++q) {
        if ((uint32_t(in[q]) | uint32_t(in[q + 1]) << 8) != (~(uint32_t(in[q + 2]) | uint32_t(in[q + 3]) << 8) & 0xffff))
            continue;
        const uint8_t h = in[q - 1];
        for (int k = 5; k >= 0; --k)
            if (((h >> (k + 1)) & 3) == 0) {
                m |= uint64_t(1) << ((q - 1 - p) * 8 + size_t(k));
                break;
            }
    }
    return m;
}

// For a stored block guessed at 'bit' (its LEN and NLEN agree): whether what follows its data can be a block
// header (unless it is the final block): not the reserved type, and a stored one with its own LEN and NLEN.
// Checked before its data is read, which costs up to 64 KB for each such guess; most of them are bytes of data
// that happen to agree.
inline bool storedFollowed(const uint8_t* in, size_t n, uint64_t bit) {
    if ((in[bit >> 3] >> (bit & 7)) & 1) return true;  // final: nothing follows but the checksum
    const size_t q = size_t(bit >> 3) + 1;  // LEN, NLEN: the four bytes after the header's byte
    if (q + 4 > n) return true;
    const size_t len = size_t(in[q]) | size_t(in[q + 1]) << 8;
    const size_t next = q + 4 + len;  // the next header, byte aligned
    if (next + 5 > n) return true;    // near the end: left to the decoder
    const uint8_t h = in[next];
    const unsigned type = (h >> 1) & 3;
    if (type == 3) return false;
    if (type == 0)
        return (uint32_t(in[next + 1]) | uint32_t(in[next + 2]) << 8) ==
               (~(uint32_t(in[next + 3]) | uint32_t(in[next + 4]) << 8) & 0xffff);
    return true;
}

// Whether a stored block found at 'found' is the one whose header the stream has at 'at': the same byte, BTYPE 00
// at 'at' and the same BFINAL. Both then lead to the same LEN and the same data.
inline bool storedSame(const uint8_t* in, uint64_t at, uint64_t found) {
    if ((at >> 3) != (found >> 3) || (at & 7) > 5) return false;
    const uint8_t h = in[at >> 3];
    const int a = int(at & 7), f = int(found & 7);
    return ((h >> (a + 1)) & 3) == 0 && ((h >> a) & 1) == ((h >> f) & 1);
}

// Symbol buffers: allocated without being written, so only the part a chunk uses takes memory.
constexpr size_t kSlack = 258 + 16;  // a copy may write past the chunk's cap (see Decoder::huffBlock)
using Syms = std::unique_ptr<uint16_t[]>;

struct Chunk {
    bool ok = false, final = false, resolved = false, stored = false;
    uint64_t start = 0, end = 0;
    Syms sym;                    // the decoded symbols up to split; then (hasBytes) the bytes from 32 KB before it
    size_t len = 0, split = 0;
    bool hasBytes = false;
    // Once resolved, the chunk's len bytes lie at this byte offset in sym: after the symbols (hasBytes: where
    // the bytes already are, split - kWin of them before).
    size_t outAt() const { return hasBytes ? split + kWin : len; }
    const uint8_t* byteAt(size_t p) const {  // (hasBytes) the byte at place p >= split - kWin
        return reinterpret_cast<const uint8_t*>(sym.get() + split) + (p - (split - kWin));
    }
    std::vector<uint8_t> prev;   // the 32 KB before the chunk, once known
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
// As resolve, in place: the bytes of the len symbols at 'buf' go to (uint8_t*)buf + at (at >= len, so that each
// byte is written where the symbols still to read are not), last first.
void resolveInPlace(uint16_t* buf, size_t len, size_t at, const uint8_t* prev) {
    std::unique_ptr<uint8_t[]> t(new uint8_t[256 + kWin]);
    for (int i = 0; i < 256; ++i) t[size_t(i)] = uint8_t(i);
    memcpy(t.get() + 256, prev, kWin);
    const uint8_t* T = t.get();
    uint8_t* out = reinterpret_cast<uint8_t*>(buf) + at;
    size_t k = len;
    for (; k % 16; --k) out[k - 1] = T[buf[k - 1]];
    for (; k; k -= 16) {
        uint16_t s[16];
        memcpy(s, buf + k - 16, sizeof s);  // all read before any is written: the bytes may land on them
        uint16_t any = 0;
        for (size_t j = 0; j < 16; ++j) any |= s[j];
        uint8_t b[16];
        if (any < 256) {
            for (size_t j = 0; j < 16; ++j) b[j] = uint8_t(s[j]);
        } else {
            for (size_t j = 0; j < 16; ++j) b[j] = T[s[j]];
        }
        memcpy(out + k - 16, b, 16);
    }
}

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

std::atomic<uint64_t> g_flateZlibRuns{0};
std::atomic<uint64_t> g_flateRedone{0};
std::atomic<uint64_t> g_flateByteChunks{0};

bool flateParallel(const uint8_t* in, size_t n, const std::function<bool(FlateBuf&&)>& onBuffer,
                   size_t chunk, int threads, const std::function<void(size_t)>& consumed, bool bytes) {
    if (n < 2 || !((in[0] & 0x0f) == 8 && (in[0] >> 4) <= 7 && ((in[0] << 8) | in[1]) % 31 == 0 && !(in[1] & 0x20)))
        return false;
    if (threads <= 0) threads = int(std::min(std::thread::hardware_concurrency(), 16u));
    if (chunk == 0) {
        if (n < kAutoMin || threads < 2) return false;
        chunk = size_t(2) << 20;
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
    // Buffers to reuse. A chunk's buffer goes to the reader with its bytes in it, and comes back here when the
    // reader drops it (also after this function returns: the store lives as long as a buffer out).
    struct Store {
        std::mutex mu;
        std::vector<Syms> spare;
    };
    auto store = std::make_shared<Store>();
    size_t base = 0, nextJob = 0;
    std::atomic<bool> stop{false};
    // What each chunk's decoding found, and the chunks decoded again from where the one before them ends.
    // A guessed start can be a header found by chance that still decodes to the end of the chunk (the data falls
    // back into step at a real block boundary): the chunk before ends at a real boundary all the same, which is
    // where this one starts. A chunk that starts elsewhere, or found no start (a fixed-code block, a header too
    // far in), is decoded again from there, by another thread, before the joining one gets to it.
    std::vector<uint8_t> state(chunks, 0);  // 0 not decoded yet, 1 decoded, 2 no start found
    std::vector<uint8_t> fixing(chunks, 0);
    std::vector<uint8_t> storedAt(chunks, 0);
    std::vector<uint64_t> startOf(chunks, 0), endOf(chunks, 0);
    std::deque<std::pair<size_t, uint64_t>> fixups;  // chunk, start
    auto stopOf = [&](size_t i) { return std::min<uint64_t>(uint64_t(i + 1) * chunk, n) * 8; };

    auto release = [&](Syms s) {
        if (!s) return;
        std::lock_guard<std::mutex> lk(store->mu);
        store->spare.push_back(std::move(s));
    };
    auto drop = [&](Chunk& c) {  // under the lock: its buffer back
        release(std::move(c.sym));
    };
    auto check = [&](size_t j) {  // under the lock: chunk j + 1 against where chunk j ends
        const size_t k = j + 1;
        if (k >= chunks || k < base || k - base >= ready.size()) return;
        if (state[j] != 1 || state[k] == 0 || fixing[k]) return;
        const uint64_t e = endOf[j];
        if (e >= stopOf(k)) return;  // not needed: the stream is past it at that point
        if (startOf[k] == e) return;  // started there (and, if it failed from there, zlib takes it)
        if (state[k] == 1 && storedAt[k] && storedSame(in, e, startOf[k])) return;
        fixing[k] = 1;
        g_flateRedone.fetch_add(1, std::memory_order_relaxed);
        fixups.emplace_back(k, e);
    };
    auto publish = [&](size_t i, ChunkP c, bool fix) {  // under the lock
        if (fix) fixing[i] = 0;
        if (i < base || i - base >= ready.size()) {  // the joining thread is past it
            drop(*c);
            return;
        }
        if (ChunkP& old = ready[i - base]; old) drop(*old);
        state[i] = c->ok ? 1 : 2;
        startOf[i] = c->start;
        storedAt[i] = c->stored;
        endOf[i] = c->end;
        ready[i - base] = std::move(c);
        if (i > 0) check(i - 1);
        check(i);
    };

    auto worker = [&] {
        auto dp = std::make_unique<Decoder>();
        Decoder& dec = *dp;
        dec.total = cap;
        dec.mayBytes = bytes;
        Syms buf;
        // The buffers of a chunk decoded well go with it; the next chunk takes others.
        auto keep = [&](Chunk& c) {
            c.sym = std::move(buf);
            c.len = dec.length();
            c.split = dec.split;
            c.hasBytes = dec.bytes;
            if (dec.bytes) g_flateByteChunks.fetch_add(1, std::memory_order_relaxed);
        };
        std::unique_lock<std::mutex> lk(mu);
        for (;;) {
            cv.wait(lk, [&] {
                return stop || !toResolve.empty() || !fixups.empty() || (nextJob < chunks && nextJob < base + ahead);
            });
            if (stop) return;
            if (!toResolve.empty()) {  // first: the reader waits for these
                ChunkP c = std::move(toResolve.front());
                toResolve.pop_front();
                lk.unlock();
                // The bytes after the symbols: those from split - kWin on are there already (no marker in them).
                resolveInPlace(c->sym.get(), c->hasBytes ? c->split - kWin : c->len, c->outAt(), c->prev.data());
                c->prev = {};
                lk.lock();
                c->resolved = true;
                cv.notify_all();
                continue;
            }
            if (!buf) {
                {
                    std::lock_guard<std::mutex> sl(store->mu);
                    if (!store->spare.empty()) buf = std::move(store->spare.back()), store->spare.pop_back();
                }
                if (!buf) buf.reset(new uint16_t[cap + kSlack]);
            }
            if (!fixups.empty()) {  // a chunk to decode again from a known start: no search
                const auto [i, at] = fixups.front();
                fixups.pop_front();
                lk.unlock();
                auto c = std::make_shared<Chunk>();
                dec.out = buf.get();
                dec.known = false;
                c->start = at;
                c->ok = dec.run(in, n, at, stopOf(i), false, c->end, c->final);
                if (c->ok) keep(*c);
                lk.lock();
                publish(i, std::move(c), true);
                cv.notify_all();
                continue;
            }
            const size_t i = nextJob++;
            lk.unlock();
            auto c = std::make_shared<Chunk>();
            dec.out = buf.get();
            const uint64_t lo = uint64_t(i) * chunk * 8;
            const uint64_t stopBit = std::min<uint64_t>(uint64_t(i + 1) * chunk, n) * 8;
            dec.known = i == 0;
            if (i == 0) {
                c->ok = dec.run(in, n, 0, stopBit, false, c->end, c->final);
            } else {
                auto tryAt = [&](uint64_t b, bool stored) {  // false: stop asked
                    if (stored ? !storedFollowed(in, n, b) : !maybeDynamic(in, n, b)) return true;
                    if (stop.load(std::memory_order_relaxed)) return false;
                    // A final block far before the end of the data is no place the stream has reached from a
                    // real start: such guesses (a stored header in the data, marked final) ended the search early.
                    if (dec.run(in, n, b, stopBit, !stored, c->end, c->final) &&
                        (!c->final || uint64_t(n) * 8 - c->end <= kFinalTail * 8)) {
                        c->ok = true;
                        c->start = b;
                        c->stored = stored;
                    }
                    return true;
                };
                const uint64_t until = std::min<uint64_t>(stopBit, lo + uint64_t(kSearchMax) * 8);  // starts looked at
                uint64_t b = lo;  // lo is a byte boundary
                for (; b < until && !c->ok && size_t(b >> 3) + 24 <= n; b += 64) {  // every p of the 64: p + 16 <= n
                    uint64_t m = dynamicCandidates(in, size_t(b >> 3));
                    uint64_t sm = storedCandidates(in, size_t(b >> 3));
                    if (until - b < 64) {
                        m &= (uint64_t(1) << (until - b)) - 1;
                        sm &= (uint64_t(1) << (until - b)) - 1;
                    }
                    for (uint64_t all = m | sm; all && !c->ok; all &= all - 1) {
                        const int k = std::countr_zero(all);
                        if (!tryAt(b + uint64_t(k), ((sm >> k) & 1) != 0)) return;
                    }
                }
                for (; b < until && !c->ok; ++b)
                    if (!tryAt(b, false)) return;
            }
            if (c->ok) keep(*c);
            lk.lock();
            publish(i, std::move(c), false);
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
        if (wait) cv.wait(lk, [&] { return ready.front() != nullptr && !fixing[base]; });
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
            if (!c->len) {
                std::lock_guard<std::mutex> lk(mu);
                drop(*c);
                continue;
            }
            FlateBuf out;
            out.n = c->len;
            uint16_t* raw = c->sym.release();
            out.p = std::shared_ptr<uint8_t>(reinterpret_cast<uint8_t*>(raw) + c->outAt(), [store, raw](uint8_t*) {
                std::lock_guard<std::mutex> sl(store->mu);
                store->spare.emplace_back(raw);
            });
            more = onBuffer(std::move(out));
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
            const bool r = onBuffer(FlateBuf::of(std::move(zbuf)));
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
        bool use = pos < stopBit && c->ok && (c->start == pos || (c->stored && storedSame(in, pos, c->start)));
        if (use && win.have < kWin) {  // near the start: markers may point before the data, which is an error
            const size_t gap = kWin - win.have;
            for (size_t k = 0; k < c->split && use; ++k)  // (bytes from split on hold none)
                if (c->sym[k] >= 256 && size_t(c->sym[k] - 256) < gap) use = false;
        }
        if (!use) {
            if (c) {
                std::lock_guard<std::mutex> lk(mu);
                drop(*c);
            }
            if (pos >= stopBit) continue;
            flush(true, 0);
            g_flateZlibRuns.fetch_add(1, std::memory_order_relaxed);
            if (more) more = viaZlib(stopBit);
            continue;
        }
        // The window after this chunk is all the next one needs: only its last 32 KB are resolved here.
        c->prev.assign(win.w, win.w + kWin);
        const size_t tail = std::min(c->len, kWin);
        uint8_t last[kWin];
        if (c->hasBytes) memcpy(last, c->byteAt(c->len - tail), tail);  // bytes: the 32 KB before split are too
        else resolve(c->sym.get() + (c->len - tail), tail, c->prev.data(), last);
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
