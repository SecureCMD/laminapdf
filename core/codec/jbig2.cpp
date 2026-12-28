// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// JBIG2 decoder (see jbig2.h). Structure follows ITU-T T.88: section numbers in comments.
#include "codec/jbig2.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <type_traits>

#include "codec/ccitt.h"

namespace leyenda {

namespace {

constexpr int64_t kMaxPixels = int64_t(1) << 31;  // per bitmap (bits)

// Work budget per stream (pixels decoded or composed): damaged or hostile streams can declare huge
// intermediate regions or instance counts. Set by jbig2Decode from the page size.
thread_local int64_t tlBudget = 0;
bool spend(int64_t px) {
    px += 16;  // fixed cost per operation: empty symbols and regions are not free
    if (px < 16 || px > tlBudget) { tlBudget = 0; return false; }
    tlBudget -= px;
    return true;
}

// ---- bitmaps (1 = black), packed MSB first ----------------------------------------------------
struct Bitmap {
    int w = 0, h = 0;
    size_t stride = 0;
    std::vector<uint8_t> d;
    Bitmap() = default;
    Bitmap(int w_, int h_, int fill = 0) { reset(w_, h_, fill); }
    bool reset(int w_, int h_, int fill = 0) {
        if (w_ < 0 || h_ < 0 || int64_t(w_) * h_ > kMaxPixels) { w = h = 0; stride = 0; d.clear(); return false; }
        w = w_; h = h_; stride = size_t(w + 7) / 8;
        d.assign(stride * size_t(h), fill ? 0xff : 0x00);
        return true;
    }
    int get(int x, int y) const {
        if (x < 0 || y < 0 || x >= w || y >= h) return 0;
        return (d[size_t(y) * stride + size_t(x >> 3)] >> (7 - (x & 7))) & 1;
    }
    void set(int x, int y, int v) {
        uint8_t& b = d[size_t(y) * stride + size_t(x >> 3)];
        uint8_t m = uint8_t(0x80 >> (x & 7));
        b = v ? uint8_t(b | m) : uint8_t(b & ~m);
    }
    bool empty() const { return w == 0 || h == 0; }
};

// 6.4.? / 7.4.1.5 combination operators
void compose(Bitmap& dst, const Bitmap& src, int64_t x0l, int64_t y0l, int op) {
    if (x0l >= dst.w || y0l >= dst.h || x0l + src.w <= 0 || y0l + src.h <= 0) return;
    int x0 = int(x0l), y0 = int(y0l);
    int sx0 = std::max(0, -x0), sy0 = std::max(0, -y0);
    int sx1 = std::min(src.w, dst.w - x0), sy1 = std::min(src.h, dst.h - y0);
    if (sx0 >= sx1 || sy0 >= sy1) return;
    if (!spend(int64_t(sx1 - sx0) * (sy1 - sy0))) return;
    for (int y = sy0; y < sy1; ++y) {
        int dy = y0 + y;
        if (op == 0 && ((x0 + sx0) & 7) == 0 && (sx0 & 7) == 0) {  // aligned OR fast path
            const uint8_t* s = &src.d[size_t(y) * src.stride + size_t(sx0 >> 3)];
            uint8_t* t = &dst.d[size_t(dy) * dst.stride + size_t((x0 + sx0) >> 3)];
            int n = sx1 - sx0, full = n >> 3;
            for (int i = 0; i < full; ++i) t[i] |= s[i];
            for (int x = sx0 + full * 8; x < sx1; ++x)
                if (src.get(x, y)) dst.set(x0 + x, dy, 1);
            continue;
        }
        // Up to 8 bits at a time, each chunk within one destination byte.
        const uint8_t* srow = &src.d[size_t(y) * src.stride];
        uint8_t* drow = &dst.d[size_t(dy) * dst.stride];
        for (int sx = sx0, dx = x0 + sx0; sx < sx1;) {
            const int off = dx & 7, take = std::min(8 - off, sx1 - sx);
            const size_t i = size_t(sx >> 3);
            uint32_t v = uint32_t(srow[i]) << 8 | (i + 1 < src.stride ? srow[i + 1] : 0u);
            const uint8_t keep = uint8_t(0xff00u >> take);  // the first 'take' bits of a byte
            const uint8_t top = uint8_t((v << (sx & 7)) >> 8) & keep;
            const uint8_t m = uint8_t(keep >> off), sv = uint8_t(top >> off);
            uint8_t& t = drow[dx >> 3];
            uint8_t r;
            switch (op) {
                case 0: r = uint8_t(t | sv); break;
                case 1: r = uint8_t(t & sv); break;
                case 2: r = uint8_t(t ^ sv); break;
                case 3: r = uint8_t(~(t ^ sv)); break;
                default: r = sv; break;  // REPLACE
            }
            t = uint8_t((t & ~m) | (r & m));
            sx += take;
            dx += take;
        }
    }
}

// ---- MQ arithmetic decoder (Annex E) -----------------------------------------------------------
struct Qe { uint16_t qe; uint8_t nmps, nlps, sw; };
const Qe kQe[47] = {
    {0x5601, 1, 1, 1},  {0x3401, 2, 6, 0},   {0x1801, 3, 9, 0},   {0x0AC1, 4, 12, 0},  {0x0521, 5, 29, 0},
    {0x0221, 38, 33, 0}, {0x5601, 7, 6, 1},  {0x5401, 8, 14, 0},  {0x4801, 9, 14, 0},  {0x3801, 10, 14, 0},
    {0x3001, 11, 17, 0}, {0x2401, 12, 18, 0}, {0x1C01, 13, 20, 0}, {0x1601, 29, 21, 0}, {0x5601, 15, 14, 1},
    {0x5401, 16, 14, 0}, {0x5101, 17, 15, 0}, {0x4801, 18, 16, 0}, {0x3801, 19, 17, 0}, {0x3401, 20, 18, 0},
    {0x3001, 21, 19, 0}, {0x2801, 22, 19, 0}, {0x2401, 23, 20, 0}, {0x2201, 24, 21, 0}, {0x1C01, 25, 22, 0},
    {0x1801, 26, 23, 0}, {0x1601, 27, 24, 0}, {0x1401, 28, 25, 0}, {0x1201, 29, 26, 0}, {0x1101, 30, 27, 0},
    {0x0AC1, 31, 28, 0}, {0x09C1, 32, 29, 0}, {0x08A1, 33, 30, 0}, {0x0521, 34, 31, 0}, {0x0441, 35, 32, 0},
    {0x02A1, 36, 33, 0}, {0x0221, 37, 34, 0}, {0x0141, 38, 35, 0}, {0x0111, 39, 36, 0}, {0x0085, 40, 37, 0},
    {0x0049, 41, 38, 0}, {0x0025, 42, 39, 0}, {0x0015, 43, 40, 0}, {0x0009, 44, 41, 0}, {0x0005, 45, 42, 0},
    {0x0001, 45, 43, 0}, {0x5601, 46, 46, 0},
};

class MQ {
public:
    MQ(const uint8_t* p, size_t n) : p_(p), end_(p + n) {
        chigh_ = p_ < end_ ? *p_ : 0xff;
        clow_ = 0;
        byteIn();
        chigh_ = ((chigh_ << 7) & 0xffff) | ((clow_ >> 9) & 0x7f);
        clow_ = (clow_ << 7) & 0xffff;
        ct_ -= 7;
        a_ = 0x8000;
    }
    // cx: context state = index << 1 | mps
    int bit(uint8_t& cx) {
        int idx = cx >> 1, mps = cx & 1;
        uint32_t qe = kQe[idx].qe;
        a_ -= qe;
        int d;
        if (chigh_ < qe) {  // LPS exchange
            if (a_ < qe) { a_ = qe; d = mps; idx = kQe[idx].nmps; }
            else { a_ = qe; d = 1 ^ mps; if (kQe[idx].sw) mps = d; idx = kQe[idx].nlps; }
        } else {
            chigh_ -= qe;
            if (a_ & 0x8000) return mps;
            if (a_ < qe) { d = 1 ^ mps; if (kQe[idx].sw) mps = d; idx = kQe[idx].nlps; }
            else { d = mps; idx = kQe[idx].nmps; }
        }
        do {  // renormalize
            if (ct_ == 0) byteIn();
            a_ <<= 1;
            chigh_ = ((chigh_ << 1) & 0xffff) | ((clow_ >> 15) & 1);
            clow_ = (clow_ << 1) & 0xffff;
            --ct_;
        } while (!(a_ & 0x8000));
        cx = uint8_t(idx << 1 | mps);
        return d;
    }
    bool overrun() const { return over_ > 4; }  // read well past the data: damaged stream

private:
    void byteIn() {
        if (p_ + 1 < end_ && *p_ == 0xff) {
            uint8_t b1 = p_[1];
            if (b1 > 0x8f) { clow_ += 0xff00; ct_ = 8; }
            else { ++p_; clow_ += uint32_t(*p_) << 9; ct_ = 7; }
        } else if (p_ + 1 < end_) {
            ++p_;
            clow_ += uint32_t(*p_) << 8;
            ct_ = 8;
        } else {
            if (p_ < end_) ++p_;
            clow_ += 0xff00;
            ct_ = 8;
            ++over_;
        }
        if (clow_ > 0xffff) { chigh_ += clow_ >> 16; clow_ &= 0xffff; }
    }
    const uint8_t* p_;
    const uint8_t* end_;
    uint32_t chigh_ = 0, clow_ = 0, a_ = 0;
    int ct_ = 0, over_ = 0;
};

// A.2 integer decoding; returns false for OOB.
struct IACx {
    std::vector<uint8_t> cx = std::vector<uint8_t>(512, 0);
};
bool decodeInt(MQ& mq, IACx& c, int64_t& v) {
    uint32_t prev = 1;
    auto bits = [&](int n) {
        uint32_t r = 0;
        for (int i = 0; i < n; ++i) {
            int b = mq.bit(c.cx[prev]);
            prev = prev < 256 ? (prev << 1) | uint32_t(b) : ((((prev << 1) | uint32_t(b)) & 511) | 256);
            r = r << 1 | uint32_t(b);
        }
        return r;
    };
    int s = int(bits(1));
    int64_t val;
    if (!bits(1)) val = bits(2);
    else if (!bits(1)) val = int64_t(bits(4)) + 4;
    else if (!bits(1)) val = int64_t(bits(6)) + 20;
    else if (!bits(1)) val = int64_t(bits(8)) + 84;
    else if (!bits(1)) val = int64_t(bits(12)) + 340;
    else val = int64_t(bits(32)) + 4436;
    if (s == 0) { v = val; return true; }
    if (val > 0) { v = -val; return true; }
    return false;  // OOB
}
// A.3 IAID
struct IAIDCx {
    int len = 0;
    std::vector<uint8_t> cx;
    void init(int l) { len = std::clamp(l, 0, 30); cx.assign(size_t(1) << (len + 1), 0); }
};
uint32_t decodeId(MQ& mq, IAIDCx& c) {
    uint32_t prev = 1;
    for (int i = 0; i < c.len; ++i) prev = (prev << 1) | uint32_t(mq.bit(c.cx[prev]));
    return prev - (1u << c.len);
}

// ---- bit reader for Huffman / MMR data ----------------------------------------------------------
struct BitIn {
    const uint8_t* p;
    size_t n, pos = 0;  // bits
    int bit() { if ((pos >> 3) >= n) { pos++; return 0; } int b = (p[pos >> 3] >> (7 - (pos & 7))) & 1; pos++; return b; }
    uint32_t bits(int k) { uint32_t v = 0; for (int i = 0; i < k; ++i) v = v << 1 | uint32_t(bit()); return v; }
    void align() { pos = (pos + 7) & ~size_t(7); }
    size_t byte() const { return pos >> 3; }
    bool eof() const { return (pos >> 3) > n; }
};

// ---- Huffman tables (Annex B) --------------------------------------------------------------------
enum LineKind : uint8_t { kNormal, kLower, kUpper, kOob };
struct HLine { int64_t low; int preflen, rangelen; LineKind kind; };
struct HTable {
    std::vector<HLine> lines;
    std::vector<uint32_t> codes;
    // canonical decoding: lines sorted by (prefix length, line index); per length the first code,
    // the first position in 'order' and the count
    std::vector<uint32_t> order;
    uint32_t firstCode[33] = {}, firstPos[33] = {}, lenCount[33] = {};
    int maxLen = 0;
    bool hasOob = false;
    void build() {  // B.3 prefix code assignment
        codes.assign(lines.size(), 0);
        int maxlen = 0;
        for (auto& l : lines) maxlen = std::max(maxlen, l.preflen);
        std::vector<int> count(size_t(maxlen) + 2, 0);
        for (auto& l : lines) if (l.preflen > 0) count[size_t(l.preflen)]++;
        uint32_t first = 0;
        for (int len = 1; len <= maxlen; ++len) {
            first = (first + uint32_t(count[size_t(len - 1)])) << 1;
            if (len == 1) first = 0;
            uint32_t cur = first;
            for (size_t i = 0; i < lines.size(); ++i)
                if (lines[i].preflen == len) codes[i] = cur++;
        }
        for (auto& l : lines) hasOob |= l.kind == kOob;
        maxLen = std::min(maxlen, 32);
        order.clear();
        for (int len = 1; len <= maxLen; ++len) {
            firstPos[len] = uint32_t(order.size());
            lenCount[len] = 0;
            for (size_t i = 0; i < lines.size(); ++i)
                if (lines[i].preflen == len) {
                    if (lenCount[len] == 0) firstCode[len] = codes[i];
                    order.push_back(uint32_t(i));
                    ++lenCount[len];
                }
        }
    }
    // false: OOB (or error, flagged through 'err')
    bool decode(BitIn& b, int64_t& v, bool& err) const {
        uint32_t code = 0;
        for (int len = 1; len <= maxLen; ++len) {
            code = code << 1 | uint32_t(b.bit());
            if (lenCount[len] && code >= firstCode[len] && code - firstCode[len] < lenCount[len]) {
                const HLine& l = lines[order[firstPos[len] + (code - firstCode[len])]];
                if (l.kind == kOob) return false;
                int64_t r = l.rangelen ? int64_t(b.bits(l.rangelen)) : 0;
                v = l.kind == kLower ? l.low - r : l.low + r;
                return true;
            }
            if (b.eof()) break;
        }
        err = true;
        return false;
    }
};

HTable makeTable(std::initializer_list<HLine> l) { HTable t; t.lines = l; t.build(); return t; }

const HTable& stdTable(int n) {
    static const HTable t[16] = {
        HTable{},
        makeTable({{0, 1, 4, kNormal}, {16, 2, 8, kNormal}, {272, 3, 16, kNormal}, {65808, 3, 32, kUpper}}),
        makeTable({{0, 1, 0, kNormal}, {1, 2, 0, kNormal}, {2, 3, 0, kNormal}, {3, 4, 3, kNormal}, {11, 5, 6, kNormal},
                   {75, 6, 32, kUpper}, {0, 6, 0, kOob}}),
        makeTable({{-256, 8, 8, kNormal}, {0, 1, 0, kNormal}, {1, 2, 0, kNormal}, {2, 3, 0, kNormal}, {3, 4, 3, kNormal},
                   {11, 5, 6, kNormal}, {-257, 8, 32, kLower}, {75, 7, 32, kUpper}, {0, 6, 0, kOob}}),
        makeTable({{1, 1, 0, kNormal}, {2, 2, 0, kNormal}, {3, 3, 0, kNormal}, {4, 4, 3, kNormal}, {12, 5, 6, kNormal},
                   {76, 5, 32, kUpper}}),
        makeTable({{-255, 7, 8, kNormal}, {1, 1, 0, kNormal}, {2, 2, 0, kNormal}, {3, 3, 0, kNormal}, {4, 4, 3, kNormal},
                   {12, 5, 6, kNormal}, {-256, 7, 32, kLower}, {76, 6, 32, kUpper}}),
        makeTable({{-2048, 5, 10, kNormal}, {-1024, 4, 9, kNormal}, {-512, 4, 8, kNormal}, {-256, 4, 7, kNormal},
                   {-128, 5, 6, kNormal}, {-64, 5, 5, kNormal}, {-32, 4, 5, kNormal}, {0, 2, 7, kNormal},
                   {128, 3, 7, kNormal}, {256, 3, 8, kNormal}, {512, 4, 9, kNormal}, {1024, 4, 10, kNormal},
                   {-2049, 6, 32, kLower}, {2048, 6, 32, kUpper}}),
        makeTable({{-1024, 4, 9, kNormal}, {-512, 3, 8, kNormal}, {-256, 4, 7, kNormal}, {-128, 5, 6, kNormal},
                   {-64, 5, 5, kNormal}, {-32, 4, 5, kNormal}, {0, 4, 5, kNormal}, {32, 5, 5, kNormal},
                   {64, 5, 6, kNormal}, {128, 4, 7, kNormal}, {256, 3, 8, kNormal}, {512, 3, 9, kNormal},
                   {1024, 3, 10, kNormal}, {-1025, 5, 32, kLower}, {2048, 5, 32, kUpper}}),
        makeTable({{-15, 8, 3, kNormal}, {-7, 9, 1, kNormal}, {-5, 8, 1, kNormal}, {-3, 9, 0, kNormal}, {-2, 7, 0, kNormal},
                   {-1, 4, 0, kNormal}, {0, 2, 1, kNormal}, {2, 5, 0, kNormal}, {3, 6, 0, kNormal}, {4, 3, 4, kNormal},
                   {20, 6, 1, kNormal}, {22, 4, 4, kNormal}, {38, 4, 5, kNormal}, {70, 5, 6, kNormal}, {134, 5, 7, kNormal},
                   {262, 6, 7, kNormal}, {390, 7, 8, kNormal}, {646, 6, 10, kNormal}, {-16, 9, 32, kLower},
                   {1670, 9, 32, kUpper}, {0, 2, 0, kOob}}),
        makeTable({{-31, 8, 4, kNormal}, {-15, 9, 2, kNormal}, {-11, 8, 2, kNormal}, {-7, 9, 1, kNormal}, {-5, 7, 1, kNormal},
                   {-3, 4, 1, kNormal}, {-1, 3, 1, kNormal}, {1, 3, 1, kNormal}, {3, 5, 1, kNormal}, {5, 6, 1, kNormal},
                   {7, 3, 5, kNormal}, {39, 6, 2, kNormal}, {43, 4, 5, kNormal}, {75, 4, 6, kNormal}, {139, 5, 7, kNormal},
                   {267, 5, 8, kNormal}, {523, 6, 8, kNormal}, {779, 7, 9, kNormal}, {1291, 6, 11, kNormal},
                   {-32, 9, 32, kLower}, {3339, 9, 32, kUpper}, {0, 2, 0, kOob}}),
        makeTable({{-21, 7, 4, kNormal}, {-5, 8, 0, kNormal}, {-4, 7, 0, kNormal}, {-3, 5, 0, kNormal}, {-2, 2, 2, kNormal},
                   {2, 5, 0, kNormal}, {3, 6, 0, kNormal}, {4, 7, 0, kNormal}, {5, 8, 0, kNormal}, {6, 2, 6, kNormal},
                   {70, 5, 5, kNormal}, {102, 6, 5, kNormal}, {134, 6, 6, kNormal}, {198, 6, 7, kNormal},
                   {326, 6, 8, kNormal}, {582, 6, 9, kNormal}, {1094, 6, 10, kNormal}, {2118, 7, 11, kNormal},
                   {-22, 8, 32, kLower}, {4166, 8, 32, kUpper}, {0, 2, 0, kOob}}),
        makeTable({{1, 1, 0, kNormal}, {2, 2, 1, kNormal}, {4, 4, 0, kNormal}, {5, 4, 1, kNormal}, {7, 5, 1, kNormal},
                   {9, 5, 2, kNormal}, {13, 6, 2, kNormal}, {17, 7, 2, kNormal}, {21, 7, 3, kNormal}, {29, 7, 4, kNormal},
                   {45, 7, 5, kNormal}, {77, 7, 6, kNormal}, {141, 7, 32, kUpper}}),
        makeTable({{1, 1, 0, kNormal}, {2, 2, 0, kNormal}, {3, 3, 1, kNormal}, {5, 5, 0, kNormal}, {6, 5, 1, kNormal},
                   {8, 6, 1, kNormal}, {10, 7, 0, kNormal}, {11, 7, 1, kNormal}, {13, 7, 2, kNormal}, {17, 7, 3, kNormal},
                   {25, 7, 4, kNormal}, {41, 8, 5, kNormal}, {73, 8, 32, kUpper}}),
        makeTable({{1, 1, 0, kNormal}, {2, 3, 0, kNormal}, {3, 4, 0, kNormal}, {4, 5, 0, kNormal}, {5, 4, 1, kNormal},
                   {7, 3, 3, kNormal}, {15, 6, 1, kNormal}, {17, 6, 2, kNormal}, {21, 6, 3, kNormal}, {29, 6, 4, kNormal},
                   {45, 6, 5, kNormal}, {77, 7, 6, kNormal}, {141, 7, 32, kUpper}}),
        makeTable({{-2, 3, 0, kNormal}, {-1, 3, 0, kNormal}, {0, 1, 0, kNormal}, {1, 3, 0, kNormal}, {2, 3, 0, kNormal}}),
        makeTable({{-24, 7, 4, kNormal}, {-8, 6, 2, kNormal}, {-4, 5, 1, kNormal}, {-2, 4, 0, kNormal}, {-1, 3, 0, kNormal},
                   {0, 1, 0, kNormal}, {1, 3, 0, kNormal}, {2, 4, 0, kNormal}, {3, 5, 1, kNormal}, {5, 6, 2, kNormal},
                   {9, 7, 4, kNormal}, {-25, 7, 32, kLower}, {25, 7, 32, kUpper}}),
    };
    return t[std::clamp(n, 1, 15)];
}

// 7.4.13 table segment
bool parseTable(const uint8_t* d, size_t n, HTable& t) {
    if (n < 9) return false;
    uint8_t fl = d[0];
    bool oob = fl & 1;
    int ps = ((fl >> 1) & 7) + 1, rs = ((fl >> 4) & 7) + 1;
    auto i32 = [&](size_t o) { return int32_t(uint32_t(d[o]) << 24 | uint32_t(d[o + 1]) << 16 | uint32_t(d[o + 2]) << 8 | d[o + 3]); };
    int64_t low = i32(1), high = i32(5);
    BitIn b{d + 9, n - 9};
    int64_t cur = low;
    int guard = 0;
    while (cur < high && guard++ < 65536) {
        int pl = int(b.bits(ps)), rl = int(b.bits(rs));
        t.lines.push_back({cur, pl, rl, kNormal});
        cur += int64_t(1) << std::min(rl, 32);
        if (b.eof()) return false;
    }
    t.lines.push_back({low - 1, int(b.bits(ps)), 32, kLower});
    t.lines.push_back({high, int(b.bits(ps)), 32, kUpper});
    if (oob) t.lines.push_back({0, int(b.bits(ps)), 0, kOob});
    t.build();
    return true;
}

// ---- generic region decoding (6.2) -------------------------------------------------------------
struct AT { int8_t x, y; };

// Template pixel sets (excluding AT pixels), ordered as in the reference decoders; the full context
// is the template + AT pixels sorted by (y, x), first = most significant. TPGDON contexts below rely on it.
const std::vector<AT>& baseTemplate(int t) {
    static const std::vector<AT> k[4] = {
        {{-1, -2}, {0, -2}, {1, -2}, {-2, -1}, {-1, -1}, {0, -1}, {1, -1}, {2, -1}, {-4, 0}, {-3, 0}, {-2, 0}, {-1, 0}},
        {{-1, -2}, {0, -2}, {1, -2}, {2, -2}, {-2, -1}, {-1, -1}, {0, -1}, {1, -1}, {2, -1}, {-3, 0}, {-2, 0}, {-1, 0}},
        {{-1, -2}, {0, -2}, {1, -2}, {-2, -1}, {-1, -1}, {0, -1}, {1, -1}, {-2, 0}, {-1, 0}},
        {{-3, -1}, {-2, -1}, {-1, -1}, {0, -1}, {1, -1}, {-4, 0}, {-3, 0}, {-2, 0}, {-1, 0}},
    };
    return k[t & 3];
}
constexpr uint32_t kTpgdonCx[4] = {0x9B25, 0x0795, 0x00E5, 0x0195};

struct GenericParams {
    int w = 0, h = 0, tmpl = 0;
    bool mmr = false, tpgdon = false;
    AT at[4] = {{3, -1}, {-3, -1}, {2, -2}, {-2, -2}};
    const Bitmap* skip = nullptr;  // USESKIP (halftone gray planes)
};

bool decodeGenericMmr(const uint8_t* d, size_t n, int w, int h, Bitmap& out, size_t* used) {
    if (!spend(int64_t(w) * h) || !out.reset(w, h)) return false;
    if (w == 0 || h == 0) { if (used) *used = 0; return true; }
    CcittParams cp;
    cp.k = -1; cp.columns = w; cp.rows = h; cp.blackIs1 = true; cp.exactRows = true; cp.endOfBlock = true;
    cp.maxColumns = 1 << 24;  // a height class's collective bitmap holds all its symbols side by side
    std::vector<uint8_t> rows;
    int got = 0;
    ccittDecode(d, n, cp, rows, &got, used);
    size_t copy = std::min(rows.size(), out.d.size());
    if (copy) memcpy(out.d.data(), rows.data(), copy);
    return got > 0;
}

// Arithmetic generic region. 'cx' (GB contexts, 2^16) persists across calls where the spec says so.
bool decodeGenericArith(MQ& mq, std::vector<uint8_t>& cx, const GenericParams& g, Bitmap& out) {
    if (!spend(int64_t(g.w) * g.h) || !out.reset(g.w, g.h)) return false;
    if (g.w == 0 || g.h == 0) return true;
    if (cx.size() < 65536) cx.assign(65536, 0);
    std::vector<AT> px = baseTemplate(g.tmpl);
    int nat = g.tmpl == 0 ? 4 : 1;
    for (int i = 0; i < nat; ++i) {
        AT a = g.at[i];
        if (a.y > 0 || (a.y == 0 && a.x >= 0)) return false;  // 6.2.5.4: AT pixels must be already decoded
        px.push_back(a);
    }
    std::stable_sort(px.begin(), px.end(), [](AT a, AT b) { return a.y != b.y ? a.y < b.y : a.x < b.x; });
    const int np = int(px.size());
    int minY = 0, minX = 0, maxX = 0;
    for (auto& p : px) { minY = std::min<int>(minY, p.y); minX = std::min<int>(minX, p.x); maxX = std::max<int>(maxX, p.x); }
    // Rolling byte rows with padding: row r of the window holds bitmap row y + r - (rows - 1).
    const int pad = std::max(-minX, maxX) + 1, rw = g.w + 2 * pad, nrows = 1 - minY;
    std::vector<uint8_t> win(size_t(rw) * size_t(nrows), 0);
    std::vector<int> off(static_cast<size_t>(np));
    // When each template row is a run of consecutive x (the usual templates and AT positions), the context
    // slides along the row: one register per row takes one new pixel per step, in the same bit order.
    struct Run { int dy, x1, n, shift; uint32_t mask; };
    std::vector<Run> runs;
    bool sliding = true;
    for (int i = 0; i < np && sliding;) {
        int j = i;
        while (j + 1 < np && px[size_t(j + 1)].y == px[size_t(i)].y) {
            if (px[size_t(j + 1)].x != px[size_t(j)].x + 1) sliding = false;
            ++j;
        }
        const int n = j - i + 1;
        runs.push_back({px[size_t(i)].y, px[size_t(j)].x, n, 0, n >= 32 ? ~0u : (1u << n) - 1});
        i = j + 1;
    }
    sliding = sliding && !runs.empty() && runs.back().dy == 0 && runs.back().x1 == -1 && np <= 16;
    for (int k = int(runs.size()) - 1, sh = 0; k >= 0; --k) {
        runs[size_t(k)].shift = sh;
        sh += runs[size_t(k)].n;
    }
    int ltp = 0;
    for (int y = 0; y < g.h; ++y) {
        if (mq.overrun()) break;  // data exhausted: the rest would be decoded from padding
        // rotate window: drop the oldest row, the new current row (last) starts at zero
        if (nrows > 1) memmove(win.data(), win.data() + rw, size_t(rw) * size_t(nrows - 1));
        uint8_t* cur = win.data() + size_t(rw) * size_t(nrows - 1) + pad;
        memset(cur - pad, 0, size_t(rw));
        if (g.tpgdon) {
            ltp ^= mq.bit(cx[kTpgdonCx[g.tmpl & 3]]);
            if (ltp) {  // duplicate the previous row
                if (y > 0) {
                    memcpy(cur, cur - rw, size_t(g.w));
                    memcpy(&out.d[size_t(y) * out.stride], &out.d[size_t(y - 1) * out.stride], out.stride);
                }
                continue;
            }
        }
        uint8_t* orow = &out.d[size_t(y) * out.stride];
        if (sliding) {
            const int nr = int(runs.size()) - 1;  // the rows above; the current row's run is last
            uint32_t reg[8] = {}, cur0 = 0;
            const uint8_t* rowp[8];
            for (int k = 0; k < nr && k < 8; ++k) {
                const Run& r = runs[size_t(k)];
                rowp[k] = cur + r.dy * rw + r.x1;  // the run's newest pixel at x = 0
                for (int i = r.n - 1; i >= 0; --i) reg[k] = reg[k] << 1 | rowp[k][-i];
            }
            auto row = [&](auto rows) {  // rows: the number of rows above, fixed for the compiler
                constexpr int NR = decltype(rows)::value;
                const uint32_t m0 = runs.back().mask;
                uint32_t sh[8], mk[8];
                for (int k = 0; k < NR; ++k) { sh[k] = uint32_t(runs[size_t(k)].shift); mk[k] = runs[size_t(k)].mask; }
                for (int x = 0; x < g.w; ++x) {
                    uint32_t c = cur0;
                    for (int k = 0; k < NR; ++k) c |= reg[k] << sh[k];
                    int b = 0;
                    if (!(g.skip && g.skip->get(x, y))) {
                        b = mq.bit(cx[c & 0xffff]);
                        if (b) { cur[x] = 1; orow[x >> 3] |= uint8_t(0x80 >> (x & 7)); }
                    }
                    cur0 = (cur0 << 1 | uint32_t(b)) & m0;
                    for (int k = 0; k < NR; ++k) reg[k] = (reg[k] << 1 | rowp[k][x + 1]) & mk[k];
                }
            };
            bool done = true;
            if (nr == 1) row(std::integral_constant<int, 1>{});
            else if (nr == 2) row(std::integral_constant<int, 2>{});
            else if (nr == 3) row(std::integral_constant<int, 3>{});
            else done = false;
            if (done) {
                if (mq.overrun()) return y > 0;
                continue;
            }
        }
        for (int i = 0; i < np; ++i) off[size_t(i)] = px[size_t(i)].y * rw + px[size_t(i)].x;
        for (int x = 0; x < g.w; ++x) {
            if (g.skip && g.skip->get(x, y)) continue;
            uint32_t c = 0;
            const uint8_t* q = cur + x;
            for (int i = 0; i < np; ++i) c = (c << 1) | q[off[size_t(i)]];
            int b = mq.bit(cx[c & 0xffff]);
            if (b) { cur[x] = 1; orow[x >> 3] |= uint8_t(0x80 >> (x & 7)); }
        }
        if (mq.overrun()) return y > 0;
    }
    return true;
}

// ---- generic refinement (6.3) ------------------------------------------------------------------
struct RefineParams {
    int w = 0, h = 0, tmpl = 0, dx = 0, dy = 0;
    bool tpgron = false;
    AT at[2] = {{-1, -1}, {-1, -1}};
};
bool decodeRefine(MQ& mq, std::vector<uint8_t>& cx, const RefineParams& rIn, const Bitmap& ref, Bitmap& out) {
    if (!spend(int64_t(rIn.w) * rIn.h) || !out.reset(rIn.w, rIn.h)) return false;
    // Offsets come from decoded integers: beyond 2^24 the reference is out of reach anyway, and rx/ry stay
    // far from int overflow.
    RefineParams r = rIn;
    r.dx = std::clamp(r.dx, -(1 << 24), 1 << 24);
    r.dy = std::clamp(r.dy, -(1 << 24), 1 << 24);
    if (cx.size() < 8192) cx.assign(8192, 0);
    std::vector<AT> coding, refp;
    if (r.tmpl == 0) {
        coding = {{0, -1}, {1, -1}, {-1, 0}, r.at[0]};
        refp = {{0, -1}, {1, -1}, {-1, 0}, {0, 0}, {1, 0}, {-1, 1}, {0, 1}, {1, 1}, r.at[1]};
    } else {
        coding = {{-1, -1}, {0, -1}, {1, -1}, {-1, 0}};
        refp = {{0, -1}, {-1, 0}, {0, 0}, {1, 0}, {0, 1}, {1, 1}};
    }
    const uint32_t tpCx = r.tmpl == 0 ? 0x0020 : 0x0008;
    int ltp = 0;
    for (int y = 0; y < r.h; ++y) {
        if (r.tpgron) ltp ^= mq.bit(cx[tpCx]);
        for (int x = 0; x < r.w; ++x) {
            int rx = x - r.dx, ry = y - r.dy;
            if (ltp) {  // 6.3.5.6: typical prediction — copy when the 3x3 reference neighbourhood is uniform
                int v = ref.get(rx, ry), uniform = 1;
                for (int j = -1; j <= 1 && uniform; ++j)
                    for (int i = -1; i <= 1; ++i)
                        if (ref.get(rx + i, ry + j) != v) { uniform = 0; break; }
                if (uniform) { if (v) out.set(x, y, 1); continue; }
            }
            uint32_t c = 0;
            for (auto& p : coding) c = (c << 1) | uint32_t(out.get(x + p.x, y + p.y));
            for (auto& p : refp) c = (c << 1) | uint32_t(ref.get(rx + p.x, ry + p.y));
            if (mq.bit(cx[c & 8191])) out.set(x, y, 1);
        }
        if (mq.overrun()) return y > 0;
    }
    return true;
}

// ---- shared decoding state for text regions / symbol dictionaries -------------------------------
struct ArithCx {
    std::vector<uint8_t> gb, gr;
    IACx iadh, iadw, iaex, iaai, iadt, iafs, iads, iait, iari, iardw, iardh, iardx, iardy;
    IAIDCx iaid;
};

struct TextParams {
    bool huff = false, refine = false, transposed = false;
    int w = 0, h = 0, strips = 1, logStrips = 0, corner = 1 /*TOPLEFT*/, combop = 0, defpixel = 0, dsoffset = 0;
    int rtmpl = 0;
    AT rat[2] = {{-1, -1}, {-1, -1}};
    int64_t numInstances = 0;
    int symCodeLen = 0;
    const HTable *fs = nullptr, *ds = nullptr, *dt = nullptr, *rdw = nullptr, *rdh = nullptr, *rdx = nullptr,
                 *rdy = nullptr, *rsize = nullptr;
    const HTable* symIds = nullptr;  // Huffman symbol ID table
};

const Bitmap kEmpty;

// 6.4 text region decoding. mq: arithmetic decoder (null when huff); b: Huffman bit reader.
bool decodeText(const TextParams& t, const std::vector<const Bitmap*>& syms, MQ* mq, ArithCx& ac, BitIn* b,
                const uint8_t* segData, size_t segLen, Bitmap& out) {
    if (!spend(int64_t(t.w) * t.h) || !out.reset(t.w, t.h, t.defpixel)) return false;
    bool err = false;
    auto ival = [&](IACx& c, const HTable* h, int64_t& v) -> bool {  // false = OOB / error
        if (!t.huff) return decodeInt(*mq, c, v);
        if (!h) { err = true; return false; }
        return h->decode(*b, v, err);
    };
    int64_t v = 0;
    if (!ival(ac.iadt, t.dt, v)) return false;
    int64_t stript = -v * t.strips, firsts = 0;
    int64_t ninst = 0;
    int guard = 0;
    while (ninst < t.numInstances && !err && guard++ < (1 << 24)) {
        if (!spend(0) || (!t.huff && mq->overrun())) break;  // every strip costs: empty strips are not free
        if (!ival(ac.iadt, t.dt, v)) break;
        stript += v * t.strips;
        bool first = true;
        int64_t curs = 0;
        for (;;) {
            if (first) {
                if (!ival(ac.iafs, t.fs, v)) { err = true; break; }
                firsts += v;
                curs = firsts;
                first = false;
            } else {
                if (!ival(ac.iads, t.ds, v)) break;  // OOB: end of strip
                curs += v + t.dsoffset;
            }
            if (ninst >= t.numInstances) break;
            int64_t curt = 0;
            if (t.strips > 1) {
                if (t.huff) curt = b->bits(t.logStrips);
                else if (!decodeInt(*mq, ac.iait, curt)) { err = true; break; }
            }
            int64_t tt = stript + curt;
            uint32_t id;
            if (t.huff) {
                int64_t iv = 0;
                if (!t.symIds || !t.symIds->decode(*b, iv, err)) { err = true; break; }
                id = uint32_t(iv);
            } else {
                id = decodeId(*mq, ac.iaid);
            }
            int64_t ri = 0;
            if (t.refine) {
                if (t.huff) ri = b->bit();
                else if (!decodeInt(*mq, ac.iari, ri)) { err = true; break; }
            }
            const Bitmap* ib = id < syms.size() && syms[id] ? syms[id] : &kEmpty;
            Bitmap refined;
            if (ri) {
                int64_t rdw = 0, rdh = 0, rdx = 0, rdy = 0;
                if (!ival(ac.iardw, t.rdw, rdw) || !ival(ac.iardh, t.rdh, rdh) || !ival(ac.iardx, t.rdx, rdx) ||
                    !ival(ac.iardy, t.rdy, rdy)) { err = true; break; }
                RefineParams rp;
                rp.w = int(ib->w + rdw); rp.h = int(ib->h + rdh);
                rp.dx = int((rdw >> 1) + rdx); rp.dy = int((rdh >> 1) + rdy);
                rp.tmpl = t.rtmpl; rp.at[0] = t.rat[0]; rp.at[1] = t.rat[1];
                if (rp.w < 0 || rp.h < 0) { err = true; break; }
                if (t.huff) {
                    int64_t bmsize = 0;
                    if (!t.rsize || !t.rsize->decode(*b, bmsize, err)) { err = true; break; }
                    b->align();
                    size_t at = b->byte();
                    if (at > segLen || size_t(bmsize) > segLen - at) { err = true; break; }
                    MQ sub(segData + at, size_t(bmsize));
                    decodeRefine(sub, ac.gr, rp, *ib, refined);
                    b->pos = (at + size_t(bmsize)) * 8;
                } else {
                    decodeRefine(*mq, ac.gr, rp, *ib, refined);
                }
                ib = &refined;
            }
            int wi = ib->w, hi = ib->h;
            if (!t.transposed) { if (t.corner == 2 || t.corner == 3) curs += wi - 1; }  // right corners
            else if (t.corner == 0 || t.corner == 2) curs += hi - 1;                    // bottom corners
            int64_t s = curs;
            int64_t cx = t.transposed ? tt : s, cy = t.transposed ? s : tt;
            int64_t x0 = cx, y0 = cy;
            if (t.corner == 2 || t.corner == 3) x0 = cx - wi + 1;  // reference corner on the right
            if (t.corner == 0 || t.corner == 2) y0 = cy - hi + 1;  // reference corner at the bottom
            compose(out, *ib, x0, y0, t.combop);
            if (!t.transposed) { if (t.corner == 0 || t.corner == 1) curs += wi - 1; }  // left corners
            else if (t.corner == 1 || t.corner == 3) curs += hi - 1;                    // top corners
            ++ninst;
            if (!spend(0) || (!t.huff && mq->overrun())) { err = true; break; }
        }
    }
    return ninst > 0 || t.numInstances == 0;
}

// ---- segments ------------------------------------------------------------------------------------
struct Segment {
    uint32_t num = 0;
    int type = 0;
    std::vector<uint32_t> refs;
    const uint8_t* data = nullptr;
    size_t len = 0;
    // results
    std::vector<std::shared_ptr<Bitmap>> exported;  // symbol dictionary
    std::vector<std::shared_ptr<Bitmap>> patterns;  // pattern dictionary
    std::shared_ptr<HTable> table;                  // table segment
    std::shared_ptr<Bitmap> region;                 // intermediate region
    int rx = 0, ry = 0;
    int rowsOverride = -1;                          // unknown-length generic region: actual height
    std::shared_ptr<ArithCx> retained;              // symbol dictionary contexts (bitmap coding context retained)
};

struct RegionInfo { int w, h, x, y, op; };

uint32_t u32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint16_t u16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }

bool parseSegments(const uint8_t* d, size_t n, std::vector<Segment>& out) {
    size_t p = 0;
    while (p + 11 <= n) {
        Segment s;
        s.num = u32(d + p);
        uint8_t fl = d[p + 4];
        s.type = fl & 63;
        bool bigPage = fl & 64;
        p += 5;
        uint32_t cnt = d[p] >> 5;
        if (cnt == 7) {
            if (p + 4 > n) return false;
            cnt = u32(d + p) & 0x1fffffff;
            p += 4 + (cnt + 8) / 8;
        } else {
            p += 1;
        }
        if (cnt > 65536) return false;
        int rs = s.num <= 256 ? 1 : s.num <= 65536 ? 2 : 4;
        if (p + size_t(cnt) * size_t(rs) > n) return false;
        for (uint32_t i = 0; i < cnt; ++i) {
            uint32_t r = rs == 1 ? d[p] : rs == 2 ? u16(d + p) : u32(d + p);
            s.refs.push_back(r);
            p += size_t(rs);
        }
        p += bigPage ? 4 : 1;
        if (p + 4 > n) return false;
        uint32_t len = u32(d + p);
        p += 4;
        if (len == 0xffffffff) {  // 7.2.7: immediate generic region of unknown length, ends with marker + row count
            if ((s.type != 38 && s.type != 39) || p + 18 > n) return !out.empty();
            bool mmr = d[p + 17] & 1;
            size_t q = p + 18 + (mmr ? 0 : (((d[p + 17] >> 1) & 3) == 0 ? 8 : 2));
            size_t end = 0;
            for (; q + 6 <= n; ++q)
                if (mmr ? (d[q] == 0 && d[q + 1] == 0) : (d[q] == 0xff && d[q + 1] == 0xac)) { end = q; break; }
            if (!end) return !out.empty();
            s.rowsOverride = int(std::min<uint32_t>(u32(d + end + 2), 1u << 30));
            len = uint32_t(end + 6 - p);
        }
        if (len > n - p) len = uint32_t(n - p);       // truncated: decode what is there
        s.data = d + p;
        s.len = len;
        p += len;
        out.push_back(std::move(s));
        if (s.type == 51) break;  // end of file
    }
    return true;
}

class Decoder {
public:
    Bitmap page;
    bool havePage = false;
    int maxW = 0, maxH = 0;  // the PDF image: the page is cut to it (0: no limit)

    void run(std::vector<Segment>& segs) {
        for (auto& s : segs) {
            byNum_[s.num] = &s;
            handle(s);
        }
    }

private:
    std::map<uint32_t, Segment*> byNum_;
    bool striped_ = false;
    int defPixel_ = 0, defOp_ = 0;
    int maxStripe_ = 0;

    bool regionInfo(const Segment& s, RegionInfo& r) {
        if (s.len < 17) return false;
        r.w = int(std::min<uint32_t>(u32(s.data), 1u << 30));
        r.h = int(std::min<uint32_t>(u32(s.data + 4), 1u << 30));
        r.x = int(u32(s.data + 8));
        r.y = int(u32(s.data + 12));
        r.op = s.data[16] & 7;
        bool immediate = s.type != 4 && s.type != 20 && s.type != 36 && s.type != 40;
        if (immediate && havePage && !striped_) {
            // rows below the page never show and no later segment depends on them
            if (r.x >= page.w || r.y >= page.h || int64_t(r.x) + r.w <= 0 || int64_t(r.y) + r.h <= 0) return false;
            if (s.type != 38 && s.type != 39 && s.type != 42 && s.type != 43) return true;  // text/halftone: keep
            r.h = int(std::min<int64_t>(r.h, int64_t(page.h) - r.y));
        }
        return true;
    }

    void place(const Segment& s, const RegionInfo& ri, std::shared_ptr<Bitmap> bm, bool immediate) {
        if (!immediate) {
            Segment& m = *byNum_[s.num];
            m.region = std::move(bm);
            m.rx = ri.x; m.ry = ri.y;
            return;
        }
        if (!havePage) return;
        if (striped_ && ri.y + bm->h > page.h) growPage(ri.y + bm->h);
        compose(page, *bm, ri.x, ri.y, ri.op);
    }

    void growPage(int h) {
        if (maxH > 0) h = std::min(h, maxH);
        if (h <= page.h || int64_t(page.w) * h > kMaxPixels) return;
        page.d.resize(page.stride * size_t(h), defPixel_ ? 0xff : 0x00);
        page.h = h;
    }

    std::vector<Segment*> referred(const Segment& s, int type) {
        std::vector<Segment*> r;
        for (uint32_t n : s.refs) {
            auto it = byNum_.find(n);
            if (it != byNum_.end() && it->second->type == type) r.push_back(it->second);
        }
        return r;
    }

    void handle(Segment& s) {
        switch (s.type) {
            case 48: pageInfo(s); break;
            case 50:  // end of stripe
                if (striped_ && s.len >= 4) growPage(int(std::min<uint32_t>(u32(s.data) + 1, 1u << 30)));
                break;
            case 0: symbolDict(s); break;
            case 4: case 6: case 7: textRegion(s); break;
            case 16: patternDict(s); break;
            case 20: case 22: case 23: halftone(s); break;
            case 36: case 38: case 39: generic(s); break;
            case 40: case 42: case 43: refinement(s); break;
            case 53: {
                auto t = std::make_shared<HTable>();
                if (parseTable(s.data, s.len, *t)) s.table = t;
                break;
            }
            default: break;  // 49 end of page, 51 end of file, 52 profiles, 62 extension
        }
    }

    void pageInfo(const Segment& s) {
        if (s.len < 19) return;
        uint32_t w = u32(s.data), h = u32(s.data + 4);
        uint8_t fl = s.data[16];
        defPixel_ = (fl >> 2) & 1;
        defOp_ = (fl >> 3) & 3;
        uint16_t st = u16(s.data + 17);
        striped_ = (st & 0x8000) != 0;
        maxStripe_ = st & 0x7fff;
        int ph = h == 0xffffffff ? 0 : int(std::min<uint32_t>(h, 1u << 30));
        if (h == 0xffffffff) striped_ = true;
        int pw = int(std::min<uint32_t>(w, 1u << 30));
        if (maxW > 0) pw = std::min(pw, maxW);
        if (maxH > 0) ph = std::min(ph, maxH);
        havePage = page.reset(pw, ph, defPixel_);
    }

    // 7.4.6 generic region segment
    void generic(Segment& s) {
        RegionInfo ri;
        if (!regionInfo(s, ri) || s.len < 18) return;
        uint8_t fl = s.data[17];
        if (s.rowsOverride >= 0) ri.h = std::min(ri.h, s.rowsOverride);
        GenericParams g;
        g.w = ri.w; g.h = ri.h;
        g.mmr = fl & 1; g.tmpl = (fl >> 1) & 3; g.tpgdon = (fl >> 3) & 1;
        size_t p = 18;
        if (!g.mmr) {
            int nat = g.tmpl == 0 ? 4 : 1;
            if (s.len < p + size_t(nat) * 2) return;
            for (int i = 0; i < nat; ++i) g.at[i] = {int8_t(s.data[p + 2 * i]), int8_t(s.data[p + 2 * i + 1])};
            p += size_t(nat) * 2;
        }
        auto bm = std::make_shared<Bitmap>();
        if (g.mmr) {
            decodeGenericMmr(s.data + p, s.len - p, g.w, g.h, *bm, nullptr);
        } else {
            MQ mq(s.data + p, s.len - p);
            std::vector<uint8_t> cx;
            decodeGenericArith(mq, cx, g, *bm);
        }
        if (bm->empty()) return;
        place(s, ri, bm, s.type != 36);
    }

    // 7.4.7 generic refinement region segment
    void refinement(Segment& s) {
        RegionInfo ri;
        if (!regionInfo(s, ri) || s.len < 18) return;
        uint8_t fl = s.data[17];
        RefineParams r;
        r.w = ri.w; r.h = ri.h; r.tmpl = fl & 1; r.tpgron = (fl >> 1) & 1;
        size_t p = 18;
        if (r.tmpl == 0) {
            if (s.len < 22) return;
            r.at[0] = {int8_t(s.data[18]), int8_t(s.data[19])};
            r.at[1] = {int8_t(s.data[20]), int8_t(s.data[21])};
            p = 22;
        }
        // reference: a referred intermediate region, else the page area under this region
        Bitmap ref;
        const Bitmap* refp = nullptr;
        for (uint32_t n : s.refs) {
            auto it = byNum_.find(n);
            if (it != byNum_.end() && it->second->region) {
                refp = it->second->region.get();
                r.dx = it->second->rx - ri.x;
                r.dy = it->second->ry - ri.y;
                break;
            }
        }
        if (!refp) {
            if (!havePage) return;
            if (!spend(int64_t(ri.w) * ri.h) || !ref.reset(ri.w, ri.h)) return;
            for (int y = 0; y < ri.h; ++y)
                for (int x = 0; x < ri.w; ++x)
                    if (page.get(ri.x + x, ri.y + y)) ref.set(x, y, 1);
            refp = &ref;
        }
        MQ mq(s.data + p, s.len - p);
        std::vector<uint8_t> cx;
        auto bm = std::make_shared<Bitmap>();
        decodeRefine(mq, cx, r, *refp, *bm);
        if (bm->empty()) return;
        if (s.type == 40) { place(s, ri, bm, false); return; }
        if (!havePage) return;
        if (!refp || refp == &ref) {  // refining the page itself: REPLACE semantics over the region
            compose(page, *bm, ri.x, ri.y, 4);
        } else {
            place(s, ri, bm, true);
        }
    }

    // user tables referred to by a segment, in order
    std::vector<const HTable*> userTables(const Segment& s) {
        std::vector<const HTable*> r;
        for (Segment* t : referred(s, 53))
            if (t->table) r.push_back(t->table.get());
        return r;
    }

    // 7.4.2 symbol dictionary segment
    void symbolDict(Segment& s) {
        if (s.len < 2) return;
        const uint8_t* d = s.data;
        uint16_t fl = u16(d);
        bool huff = fl & 1, refagg = (fl >> 1) & 1;
        int selDH = (fl >> 2) & 3, selDW = (fl >> 4) & 3, selBM = (fl >> 6) & 1, selAI = (fl >> 7) & 1;
        bool ctxUsed = (fl >> 8) & 1, ctxRetained = (fl >> 9) & 1;
        int tmpl = (fl >> 10) & 3, rtmpl = (fl >> 12) & 1;
        size_t p = 2;
        GenericParams gp;
        gp.tmpl = tmpl;
        if (!huff) {
            int nat = tmpl == 0 ? 4 : 1;
            if (s.len < p + size_t(nat) * 2) return;
            for (int i = 0; i < nat; ++i) gp.at[i] = {int8_t(d[p + 2 * i]), int8_t(d[p + 2 * i + 1])};
            p += size_t(nat) * 2;
        }
        AT rat[2] = {{-1, -1}, {-1, -1}};
        if (refagg && rtmpl == 0) {
            if (s.len < p + 4) return;
            rat[0] = {int8_t(d[p]), int8_t(d[p + 1])};
            rat[1] = {int8_t(d[p + 2]), int8_t(d[p + 3])};
            p += 4;
        }
        if (s.len < p + 8) return;
        uint32_t numEx = u32(d + p), numNew = u32(d + p + 4);
        p += 8;
        if (numNew > (1u << 20) || numEx > (1u << 21)) return;

        // input symbols: exported symbols of referred symbol dictionaries
        std::vector<std::shared_ptr<Bitmap>> in;
        Segment* lastDict = nullptr;
        for (Segment* r : referred(s, 0)) { in.insert(in.end(), r->exported.begin(), r->exported.end()); lastDict = r; }
        // tables
        std::vector<const HTable*> ut = userTables(s);
        size_t uti = 0;
        auto pick = [&](int sel, std::initializer_list<int> std) -> const HTable* {
            int i = 0;
            for (int t : std) { if (sel == i++) return &stdTable(t); }
            return uti < ut.size() ? ut[uti++] : nullptr;
        };
        const HTable *tDH = nullptr, *tDW = nullptr, *tBM = nullptr, *tAI = nullptr;
        if (huff) {
            tDH = pick(selDH, {4, 5});
            tDW = pick(selDW, {2, 3});
            tBM = selBM ? (uti < ut.size() ? ut[uti++] : nullptr) : &stdTable(1);
            tAI = selAI ? (uti < ut.size() ? ut[uti++] : nullptr) : &stdTable(1);
        }
        auto ac = std::make_shared<ArithCx>();
        if (ctxUsed && lastDict && lastDict->retained) { ac->gb = lastDict->retained->gb; ac->gr = lastDict->retained->gr; }
        std::unique_ptr<MQ> mq;
        if (!huff) mq = std::make_unique<MQ>(d + p, s.len - p);
        BitIn b{d + p, s.len - p};
        bool err = false;
        auto ival = [&](IACx& c, const HTable* t, int64_t& v) -> bool {
            if (!huff) return decodeInt(*mq, c, v);
            if (!t) { err = true; return false; }
            return t->decode(b, v, err);
        };
        const uint32_t totalSyms = uint32_t(in.size()) + numNew;
        int symCodeLen = 0;
        while ((1u << symCodeLen) < totalSyms && symCodeLen < 31) ++symCodeLen;
        if (!huff) ac->iaid.init(symCodeLen);

        std::vector<std::shared_ptr<Bitmap>> news;
        news.reserve(std::min<uint32_t>(numNew, 1u << 16));
        int64_t hcheight = 0;
        int guard = 0;
        while (news.size() < numNew && !err && guard++ < (1 << 20)) {
            int64_t hcdh = 0;
            if (!ival(ac->iadh, tDH, hcdh)) break;
            hcheight += hcdh;
            if (hcheight < 0 || hcheight > (1 << 24)) break;
            int64_t symw = 0, totw = 0;
            size_t hcfirst = news.size();
            std::vector<int> widths;
            for (;;) {
                int64_t dw = 0;
                if (tlBudget <= 0 || (mq && mq->overrun())) { err = true; break; }
                if (!ival(ac->iadw, tDW, dw)) break;  // OOB: end of height class
                if (news.size() >= numNew) { err = true; break; }
                symw += dw;
                totw += symw;
                if (symw < 0 || symw > (1 << 24)) { err = true; break; }
                auto bm = std::make_shared<Bitmap>();
                if (!huff || refagg) {
                    if (!refagg) {
                        GenericParams g = gp;
                        g.w = int(symw); g.h = int(hcheight);
                        decodeGenericArith(*mq, ac->gb, g, *bm);
                    } else {
                        int64_t ninst = 0;
                        if (!ival(ac->iaai, tAI, ninst)) { err = true; break; }
                        std::vector<const Bitmap*> syms;
                        for (auto& x : in) syms.push_back(x.get());
                        for (auto& x : news) syms.push_back(x.get());
                        if (ninst > 1) {
                            TextParams tp;
                            tp.huff = huff; tp.refine = true; tp.w = int(symw); tp.h = int(hcheight);
                            tp.strips = 1; tp.logStrips = 0; tp.corner = 1; tp.combop = 0; tp.defpixel = 0; tp.dsoffset = 0;
                            tp.rtmpl = rtmpl; tp.rat[0] = rat[0]; tp.rat[1] = rat[1]; tp.numInstances = ninst;
                            tp.symCodeLen = symCodeLen;
                            HTable symIdTable;
                            if (huff) {
                                tp.fs = &stdTable(6); tp.ds = &stdTable(8); tp.dt = &stdTable(11);
                                tp.rdw = tp.rdh = tp.rdx = tp.rdy = &stdTable(15); tp.rsize = &stdTable(1);
                                for (uint32_t i = 0; i < totalSyms; ++i) symIdTable.lines.push_back({int64_t(i), symCodeLen, 0, kNormal});
                                symIdTable.build();
                                tp.symIds = &symIdTable;
                            }
                            decodeText(tp, syms, mq.get(), *ac, &b, d + p, s.len - p, *bm);
                        } else {
                            uint32_t id;
                            int64_t rdx = 0, rdy = 0;
                            RefineParams rp;
                            rp.w = int(symw); rp.h = int(hcheight); rp.tmpl = rtmpl; rp.at[0] = rat[0]; rp.at[1] = rat[1];
                            if (!huff) {
                                id = decodeId(*mq, ac->iaid);
                                if (!decodeInt(*mq, ac->iardx, rdx) || !decodeInt(*mq, ac->iardy, rdy)) { err = true; break; }
                                rp.dx = int(rdx); rp.dy = int(rdy);
                                decodeRefine(*mq, ac->gr, rp, id < syms.size() ? *syms[id] : kEmpty, *bm);
                            } else {
                                id = b.bits(symCodeLen);
                                int64_t bmsize = 0;
                                if (!stdTable(15).decode(b, rdx, err) || !stdTable(15).decode(b, rdy, err) ||
                                    !stdTable(1).decode(b, bmsize, err)) { err = true; break; }
                                b.align();
                                size_t at = b.byte();
                                if (at > s.len - p || size_t(bmsize) > s.len - p - at) { err = true; break; }
                                rp.dx = int(rdx); rp.dy = int(rdy);
                                MQ sub(d + p + at, size_t(bmsize));
                                decodeRefine(sub, ac->gr, rp, id < syms.size() ? *syms[id] : kEmpty, *bm);
                                b.pos = (at + size_t(bmsize)) * 8;
                            }
                        }
                    }
                } else {
                    widths.push_back(int(symw));
                }
                news.push_back(bm);
                if (mq && mq->overrun()) { err = true; break; }
            }
            if (err) break;
            if (huff && !refagg) {  // 6.5.9 collective bitmap of the height class
                int64_t bmsize = 0;
                if (!tBM || !tBM->decode(b, bmsize, err)) break;
                b.align();
                size_t at = b.byte();
                Bitmap coll;
                // Charged twice: once decoded, once split into the symbols.
                if (totw > (1 << 24) || !spend(2 * int64_t(totw) * int64_t(hcheight)) ||
                    !coll.reset(int(totw), int(hcheight)))
                    break;
                if (bmsize == 0) {  // uncompressed, rows byte aligned
                    size_t need = coll.stride * size_t(coll.h);
                    if (at + need > s.len - p) break;
                    memcpy(coll.d.data(), d + p + at, need);
                    b.pos = (at + need) * 8;
                } else {
                    if (at > s.len - p || size_t(bmsize) > s.len - p - at) break;
                    decodeGenericMmr(d + p + at, size_t(bmsize), int(totw), int(hcheight), coll, nullptr);
                    b.pos = (at + size_t(bmsize)) * 8;
                }
                int x = 0;
                for (size_t i = 0; i < widths.size(); ++i) {
                    Bitmap& sb = *news[hcfirst + i];
                    sb.reset(widths[i], int(hcheight));
                    for (int yy = 0; yy < sb.h; ++yy)
                        for (int xx = 0; xx < sb.w; ++xx)
                            if (coll.get(x + xx, yy)) sb.set(xx, yy, 1);
                    x += widths[i];
                }
            }
        }
        // 6.5.10 export flags
        std::vector<std::shared_ptr<Bitmap>> all = in;
        all.insert(all.end(), news.begin(), news.end());
        while (all.size() < totalSyms) all.push_back(std::make_shared<Bitmap>());
        size_t exi = 0;
        int flag = 0;
        int g2 = 0;
        while (exi < all.size() && g2++ < (1 << 22)) {
            int64_t run = 0;
            if (huff) { if (!stdTable(1).decode(b, run, err)) break; }
            else if (!decodeInt(*mq, ac->iaex, run)) break;
            if (run < 0 || size_t(run) > all.size() - exi) run = int64_t(all.size() - exi);
            for (int64_t i = 0; i < run; ++i, ++exi)
                if (flag) s.exported.push_back(all[exi]);
            flag ^= 1;
            if (run == 0 && flag == 0) break;
        }
        if (s.exported.size() > numEx) s.exported.resize(numEx);
        if (ctxRetained) s.retained = ac;
    }

    // 7.4.3 text region segment
    void textRegion(Segment& s) {
        RegionInfo ri;
        if (!regionInfo(s, ri) || s.len < 19) return;
        const uint8_t* d = s.data;
        uint16_t fl = u16(d + 17);
        TextParams t;
        t.w = ri.w; t.h = ri.h;
        t.huff = fl & 1; t.refine = (fl >> 1) & 1;
        t.logStrips = (fl >> 2) & 3; t.strips = 1 << t.logStrips;
        t.corner = (fl >> 4) & 3; t.transposed = (fl >> 6) & 1;
        t.combop = (fl >> 7) & 3; t.defpixel = (fl >> 9) & 1;
        int dso = (fl >> 10) & 31;
        t.dsoffset = dso >= 16 ? dso - 32 : dso;
        t.rtmpl = (fl >> 15) & 1;
        size_t p = 19;
        uint16_t hfl = 0;
        if (t.huff) {
            if (s.len < p + 2) return;
            hfl = u16(d + p);
            p += 2;
        }
        if (t.refine && t.rtmpl == 0) {
            if (s.len < p + 4) return;
            t.rat[0] = {int8_t(d[p]), int8_t(d[p + 1])};
            t.rat[1] = {int8_t(d[p + 2]), int8_t(d[p + 3])};
            p += 4;
        }
        if (s.len < p + 4) return;
        t.numInstances = u32(d + p);
        p += 4;
        std::vector<const Bitmap*> syms;
        std::vector<std::shared_ptr<Bitmap>> keep;
        for (Segment* r : referred(s, 0))
            for (auto& x : r->exported) { syms.push_back(x.get()); keep.push_back(x); }
        int codeLen = 0;
        while ((size_t(1) << codeLen) < syms.size() && codeLen < 31) ++codeLen;
        t.symCodeLen = codeLen;
        ArithCx ac;
        BitIn b{d + p, s.len - p};
        HTable symIds;
        if (t.huff) {
            std::vector<const HTable*> ut = userTables(s);
            size_t uti = 0;
            auto pick = [&](int sel, std::initializer_list<int> std) -> const HTable* {
                int i = 0;
                for (int x : std) { if (sel == i++) return &stdTable(x); }
                return uti < ut.size() ? ut[uti++] : nullptr;
            };
            t.fs = pick(hfl & 3, {6, 7});
            t.ds = pick((hfl >> 2) & 3, {8, 9, 10});
            t.dt = pick((hfl >> 4) & 3, {11, 12, 13});
            t.rdw = pick((hfl >> 6) & 3, {14, 15});
            t.rdh = pick((hfl >> 8) & 3, {14, 15});
            t.rdx = pick((hfl >> 10) & 3, {14, 15});
            t.rdy = pick((hfl >> 12) & 3, {14, 15});
            t.rsize = ((hfl >> 14) & 1) ? (uti < ut.size() ? ut[uti++] : nullptr) : &stdTable(1);
            // 7.4.3.1.7 symbol ID Huffman table
            HTable runs;
            for (int i = 0; i < 35; ++i) runs.lines.push_back({i, int(b.bits(4)), 0, kNormal});
            runs.build();
            std::vector<int> lens;
            bool err = false;
            while (lens.size() < syms.size() && !err) {
                int64_t c = 0;
                if (!runs.decode(b, c, err)) break;
                if (c < 32) lens.push_back(int(c));
                else if (c == 32) {
                    int rep = 3 + int(b.bits(2));
                    int prev = lens.empty() ? 0 : lens.back();
                    for (int i = 0; i < rep; ++i) lens.push_back(prev);
                } else if (c == 33) { int rep = 3 + int(b.bits(3)); lens.insert(lens.end(), size_t(rep), 0); }
                else { int rep = 11 + int(b.bits(7)); lens.insert(lens.end(), size_t(rep), 0); }
            }
            lens.resize(syms.size(), 0);
            for (size_t i = 0; i < lens.size(); ++i) symIds.lines.push_back({int64_t(i), lens[i], 0, kNormal});
            symIds.build();
            t.symIds = &symIds;
            b.align();
            auto bm = std::make_shared<Bitmap>();
            decodeText(t, syms, nullptr, ac, &b, d + p, s.len - p, *bm);
            if (!bm->empty()) place(s, ri, bm, s.type != 4);
            return;
        }
        ac.iaid.init(codeLen);
        MQ mq(d + p, s.len - p);
        auto bm = std::make_shared<Bitmap>();
        decodeText(t, syms, &mq, ac, &b, d + p, s.len - p, *bm);
        if (!bm->empty()) place(s, ri, bm, s.type != 4);
    }

    // 7.4.4 pattern dictionary
    void patternDict(Segment& s) {
        if (s.len < 7) return;
        const uint8_t* d = s.data;
        bool mmr = d[0] & 1;
        int tmpl = (d[0] >> 1) & 3;
        int pw = d[1], ph = d[2];
        uint32_t grayMax = u32(d + 3);
        if (pw == 0 || ph == 0 || grayMax > (1u << 16)) return;
        GenericParams g;
        g.w = int((grayMax + 1) * uint32_t(pw)); g.h = ph; g.tmpl = tmpl; g.mmr = mmr;
        g.at[0] = {int8_t(-pw), 0};
        g.at[1] = {-3, -1}; g.at[2] = {2, -2}; g.at[3] = {-2, -2};
        Bitmap coll;
        if (mmr) decodeGenericMmr(d + 7, s.len - 7, g.w, g.h, coll, nullptr);
        else { MQ mq(d + 7, s.len - 7); std::vector<uint8_t> cx; decodeGenericArith(mq, cx, g, coll); }
        if (coll.empty()) return;
        for (uint32_t i = 0; i <= grayMax; ++i) {
            auto pb = std::make_shared<Bitmap>(pw, ph);
            for (int y = 0; y < ph; ++y)
                for (int x = 0; x < pw; ++x)
                    if (coll.get(int(i) * pw + x, y)) pb->set(x, y, 1);
            s.patterns.push_back(pb);
        }
    }

    // 7.4.5 halftone region
    void halftone(Segment& s) {
        RegionInfo ri;
        if (!regionInfo(s, ri) || s.len < 17 + 1 + 16 + 4) return;
        const uint8_t* d = s.data;
        uint8_t fl = d[17];
        bool mmr = fl & 1, enableSkip = (fl >> 3) & 1;
        int tmpl = (fl >> 1) & 3, combop = (fl >> 4) & 7, defpix = (fl >> 7) & 1;
        uint32_t gw = u32(d + 18), gh = u32(d + 22);
        int32_t gx = int32_t(u32(d + 26)), gy = int32_t(u32(d + 30));
        int rx = u16(d + 34), ry = u16(d + 36);
        size_t p = 38;
        std::vector<std::shared_ptr<Bitmap>> pats;
        for (Segment* r : referred(s, 16)) pats.insert(pats.end(), r->patterns.begin(), r->patterns.end());
        if (pats.empty() || double(gw) * gh > double(int64_t(1) << 28)) return;
        if (!spend(int64_t(gw) * gh)) return;  // every grid cell is visited, whether or not it shows
        int pw = pats[0]->w, ph = pats[0]->h;
        int bpp = 0;
        while ((size_t(1) << bpp) < pats.size()) ++bpp;
        auto bm = std::make_shared<Bitmap>(ri.w, ri.h, defpix);
        Bitmap skip;
        if (enableSkip) {
            skip.reset(int(gw), int(gh));
            for (uint32_t mg = 0; mg < gh; ++mg)
                for (uint32_t ng = 0; ng < gw; ++ng) {
                    int64_t x = (int64_t(gx) + int64_t(mg) * ry + int64_t(ng) * rx) >> 8;
                    int64_t y = (int64_t(gy) + int64_t(mg) * rx - int64_t(ng) * ry) >> 8;
                    if (x + pw <= 0 || x >= ri.w || y + ph <= 0 || y >= ri.h) skip.set(int(ng), int(mg), 1);
                }
        }
        // C.5 gray-scale image decoding: bit planes, most significant first, then Gray-code decode
        std::vector<Bitmap> planes(size_t(std::max(bpp, 1)));
        GenericParams g;
        g.w = int(gw); g.h = int(gh); g.tmpl = tmpl; g.mmr = mmr;
        g.skip = enableSkip ? &skip : nullptr;
        g.at[0] = {int8_t(tmpl <= 1 ? 3 : 2), -1};
        g.at[1] = {-3, -1}; g.at[2] = {2, -2}; g.at[3] = {-2, -2};
        std::unique_ptr<MQ> mq;
        std::vector<uint8_t> cx;
        if (!mmr) mq = std::make_unique<MQ>(d + p, s.len - p);
        size_t off = p;
        for (int j = bpp - 1; j >= 0; --j) {
            if (mmr) {
                size_t used = 0;
                decodeGenericMmr(d + off, s.len - off, g.w, g.h, planes[size_t(j)], &used);
                off += used;
            } else {
                decodeGenericArith(*mq, cx, g, planes[size_t(j)]);
            }
            if (planes[size_t(j)].empty()) planes[size_t(j)].reset(g.w, g.h);
            if (j + 1 < bpp)
                for (size_t k = 0; k < planes[size_t(j)].d.size(); ++k) planes[size_t(j)].d[k] ^= planes[size_t(j + 1)].d[k];
        }
        for (uint32_t mg = 0; mg < gh; ++mg)
            for (uint32_t ng = 0; ng < gw; ++ng) {
                uint32_t gi = 0;
                for (int j = bpp - 1; j >= 0; --j) gi = gi << 1 | uint32_t(planes[size_t(j)].get(int(ng), int(mg)));
                if (gi >= pats.size()) gi = uint32_t(pats.size() - 1);
                int64_t x = (int64_t(gx) + int64_t(mg) * ry + int64_t(ng) * rx) >> 8;
                int64_t y = (int64_t(gy) + int64_t(mg) * rx - int64_t(ng) * ry) >> 8;
                if (x + pw <= 0 || x >= ri.w || y + ph <= 0 || y >= ri.h) continue;
                compose(*bm, *pats[gi], int(x), int(y), combop);
            }
        place(s, ri, bm, s.type != 20);
    }
};

}  // namespace

bool jbig2Decode(const uint8_t* data, size_t len, const uint8_t* globals, size_t globalsLen, int width, int height,
                 std::vector<uint8_t>& out) {
    out.clear();
    std::vector<Segment> segs;
    if (globals && globalsLen) parseSegments(globals, globalsLen, segs);
    parseSegments(data, len, segs);
    // Budget: 8 page areas beyond the base. The page is the smaller of the declared JBIG2 page and the
    // PDF image (anything outside the image is clipped anyway); with no image size (a stream outside an image
    // dictionary) there is nothing to draw into, and the base is all.
    tlBudget = int64_t(1) << 24;  // shared symbol dictionaries and small images
    double area = width > 0 && height > 0 ? double(width) * double(height) : 0;
    for (auto& sg : segs)
        if (area > 0 && sg.type == 48 && sg.len >= 8) {
            double pw = u32(sg.data), ph = u32(sg.data + 4);
            if (ph == 0xffffffff) ph = height;
            area = std::min(area, pw * ph);
            break;
        }
    tlBudget += 8 * int64_t(std::min(area, double(int64_t(1) << 33)));
    Decoder dec;
    if (width > 0 && height > 0) dec.maxW = width, dec.maxH = height;
    dec.run(segs);
    Bitmap& pg = dec.page;
    if (!dec.havePage) {  // no page information segment: use the PDF dimensions
        return false;
    }
    if (pg.h == 0 && height > 0) dec.page.reset(pg.w, height);
    (void)width;
    out.resize(pg.d.size());
    for (size_t i = 0; i < pg.d.size(); ++i) out[i] = uint8_t(~pg.d[i]);  // PDF: 0 = black
    return !out.empty();
}

}  // namespace leyenda
