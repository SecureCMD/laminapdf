// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Serial inflate of a raw deflate stream into bytes, delivered in pieces, for streams read as they decode.
//
// It decodes well-formed data only: at the first error, or where the data ends before the final block does, it
// stops having delivered nothing it was not sure of, and the caller hands the rest to zlib, which gives damaged
// data exactly the output of a plain inflate.
#include <algorithm>
#include <cstring>

#include "syntax/filters.h"
#include "syntax/inflate_huff.h"

namespace leyenda {
namespace {

using namespace infl;

constexpr size_t kSlack = 258 + 32;  // past the last byte a symbol may write: a whole match, copied 16 at a time

// Copies len bytes from d back to q (overlapping forward: each byte may be one written by this copy). Writes up
// to 15 bytes past q + len.
inline void copyMatch(uint8_t* q, size_t d, size_t len) {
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

struct Serial {
    Table lit, dist, codes;
    std::vector<uint8_t> buf;
    size_t cap = 0;     // symbols may start writing below this
    size_t at = 0;      // next byte to write
    size_t start = 0;   // first byte not delivered
    size_t total = 0;   // bytes delivered
    size_t piece = 0;
    const std::function<bool(const uint8_t*, size_t)>* onPiece = nullptr;
    const std::function<void(size_t)>* consumed = nullptr;
    size_t inBase = 0, inLen = 0;  // bytes before the deflate data (the zlib header) and its length
    bool stopped = false;          // onPiece asked to stop

    // Delivers whole pieces (and with 'all' the rest), then keeps the last 32 KB at the front of the buffer.
    bool flush(const Bits& b, bool all) {
        while (at - start >= piece || (all && at > start)) {
            const size_t k = std::min(piece, at - start);
            if (*consumed) (*consumed)(inBase + std::min<size_t>(inLen, size_t((b.pos() + 7) / 8)));
            total += k;
            const bool more = (*onPiece)(buf.data() + start, k);
            start += k;
            if (!more) {
                stopped = true;
                return false;
            }
        }
        if (at > cap - piece) {  // room for at least a piece more
            const size_t keep = std::min(start, std::min(at, kWin));
            const size_t from = start - keep;
            memmove(buf.data(), buf.data() + from, at - from);
            at -= from;
            start -= from;
        }
        return true;
    }

    // One Huffman block, up to its end-of-block code. False on bad data, on data that ends inside it, or when
    // onPiece stopped the decoding (then 'stopped').
    bool huffBlock(Bits& bits, const Table& L, const Table& D) {
        Bits b = bits;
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
        size_t o = at;
        uint8_t* w = buf.data();
        // Fast loop: with 16 input bytes left a refill reads 8 at once and cannot pass the end, so neither needs a
        // test; the output has room for a whole match. The next symbol's entry is read before a match is copied
        // (the copy's stores could otherwise alias the table), and up to three literals share a refill.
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
            while (b.p + 16 <= b.n) {
                if (o + 258 > cap) {
                    at = o;
                    if (!flush(b, false)) return false;
                    o = at;
                    w = buf.data();
                }
                refill();
                if (eKind(e) == kLit) {
                    b.drop(int(eLen(e)));
                    w[o++] = uint8_t(eVal(e));
                    e = lt[b.peek(lb)];
                    if (eKind(e) != kLit) continue;
                    b.drop(int(eLen(e)));
                    w[o++] = uint8_t(eVal(e));
                    e = lt[b.peek(lb)];
                    if (eKind(e) != kLit) continue;
                    b.drop(int(eLen(e)));
                    w[o++] = uint8_t(eVal(e));
                    e = lt[b.peek(lb)];
                    continue;
                }
                if (eKind(e) == kSub) {
                    b.drop(lb);
                    e = lt[eVal(e) + b.peek(int(eExtra(e)))];
                }
                const Kind k = eKind(e);
                if (k == kLen) {
                    // code and extra bits in one shift; the value from the bits before it
                    uint64_t saved = b.buf;
                    int cl = int(eLen(e)), x = int(eExtra(e));
                    b.drop(cl + x);
                    const size_t len = eVal(e) + size_t((saved >> cl) & ((uint64_t(1) << x) - 1));
                    uint32_t de = dt[b.peek(db)];
                    if (eKind(de) == kSub) {
                        b.drop(db);
                        de = dt[eVal(de) + b.peek(int(eExtra(de)))];
                    }
                    if (eKind(de) != kDist) return false;
                    refill();  // the distance code's rest and extra bits (15 + 13), then the next entry's 11
                    saved = b.buf;
                    cl = int(eLen(de)), x = int(eExtra(de));
                    b.drop(cl + x);
                    const size_t d = eVal(de) + size_t((saved >> cl) & ((uint64_t(1) << x) - 1));
                    if (d > o || d > total + o - start) return false;  // before the stream's start: too far back
                    e = lt[b.peek(lb)];
                    copyMatch(w + o, d, len);
                    o += len;
                } else if (k == kLit) {
                    b.drop(int(eLen(e)));
                    w[o++] = uint8_t(eVal(e));
                    e = lt[b.peek(lb)];
                } else if (k == kEob) {
                    b.drop(int(eLen(e)));
                    bits = b;
                    at = o;
                    return true;
                } else {
                    return false;
                }
            }
        }
        for (;;) {
            if (o + 258 > cap) {
                at = o;
                if (!flush(b, false)) return false;
                o = at;
                w = buf.data();
            }
            b.refill();  // 56+ bits: a length (15 + 5) and a distance code (15) need 35; its extra bits refill again
            uint32_t e = look(lt, lb);
            const Kind k = eKind(e);
            if (k == kLit) {
                w[o++] = uint8_t(eVal(e));
                if (eLen(e) <= 9) {  // short codes: a second literal while the buffer still has enough bits
                    e = lt[b.peek(lb)];
                    if (eKind(e) == kLit) {
                        b.drop(int(eLen(e)));
                        w[o++] = uint8_t(eVal(e));
                    }
                }
            } else if (k == kLen) {
                const size_t len = eVal(e) + b.take(int(eExtra(e)));
                const uint32_t de = look(dt, db);
                if (eKind(de) != kDist) return false;
                b.refill();
                const size_t d = eVal(de) + b.take(int(eExtra(de)));
                if (d > o || d > total + o - start) return false;  // before the stream's start: too far back
                copyMatch(w + o, d, len);
                o += len;
            } else if (k == kEob) {
                if (b.over()) return false;
                bits = b;
                at = o;
                return true;
            } else {
                return false;
            }
            if (b.over()) return false;
        }
    }

    // A stored block, when all of it is there (a cut one is left to zlib before any of it is delivered).
    bool storedBlock(Bits& b) {
        b.align();
        b.refill();
        const uint32_t len = b.take(16), nlen = b.take(16);
        if (len != (~nlen & 0xffff)) return false;
        if (b.over() || b.pos() / 8 + len > b.n) return false;
        uint32_t k = 0;
        while (b.cnt >= 8 && k < len) {  // bytes already in the bit buffer
            if (at + 1 > cap && !flush(b, false)) return false;
            buf[at++] = uint8_t(b.take(8));
            ++k;
        }
        size_t p = size_t(b.pos() / 8);
        while (k < len) {
            if (at + 1 > cap && !flush(b, false)) return false;
            const size_t m = std::min<size_t>(len - k, cap - at);
            memcpy(buf.data() + at, b.base + p, m);
            at += m;
            p += m;
            k += uint32_t(m);
        }
        b = Bits(b.base, b.n, uint64_t(p) * 8);
        return true;
    }
};

}  // namespace

size_t inflateSerial(const uint8_t* in, size_t n, size_t skip, size_t piece,
                     const std::function<bool(const uint8_t*, size_t)>& onPiece,
                     const std::function<void(size_t)>& consumed, bool& finished) {
    finished = false;
    if (piece == 0 || n <= skip) return 0;
    Serial s;
    s.piece = piece;
    s.cap = kWin + 2 * piece;
    s.buf.assign(s.cap + kSlack, 0);
    s.onPiece = &onPiece;
    s.consumed = &consumed;
    s.inBase = skip;
    s.inLen = n - skip;
    Bits b(in + skip, n - skip, 0);
    for (;;) {
        b.refill();
        const bool last = b.take(1);
        const uint32_t type = b.take(2);
        bool ok;
        if (type == 0) ok = s.storedBlock(b);
        else if (type == 1) ok = s.huffBlock(b, fixedLens(), fixedDists());
        else if (type == 2) ok = dynamicHeader(b, s.codes, s.lit, s.dist) && s.huffBlock(b, s.lit, s.dist);
        else ok = false;
        if (s.stopped) {
            finished = true;
            return s.total;
        }
        if (!ok) return s.total;  // only whole pieces of sure data were delivered
        if (last) break;
    }
    s.flush(b, true);
    finished = true;
    return s.total;
}

}  // namespace leyenda
