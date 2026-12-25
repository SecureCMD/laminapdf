// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CCITT T.4 / T.6 decoder (see ccitt.h). Lines are handled as lists of changing elements.
#include "codec/ccitt.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace leyenda {

namespace {

// ---- code tables (ITU-T T.4, tables 2 and 3) ---------------------------------------------------
struct Code { const char* bits; int run; };

const Code kWhite[] = {
    {"00110101", 0}, {"000111", 1}, {"0111", 2}, {"1000", 3}, {"1011", 4}, {"1100", 5}, {"1110", 6}, {"1111", 7},
    {"10011", 8}, {"10100", 9}, {"00111", 10}, {"01000", 11}, {"001000", 12}, {"000011", 13}, {"110100", 14},
    {"110101", 15}, {"101010", 16}, {"101011", 17}, {"0100111", 18}, {"0001100", 19}, {"0001000", 20},
    {"0010111", 21}, {"0000011", 22}, {"0000100", 23}, {"0101000", 24}, {"0101011", 25}, {"0010011", 26},
    {"0100100", 27}, {"0011000", 28}, {"00000010", 29}, {"00000011", 30}, {"00011010", 31}, {"00011011", 32},
    {"00010010", 33}, {"00010011", 34}, {"00010100", 35}, {"00010101", 36}, {"00010110", 37}, {"00010111", 38},
    {"00101000", 39}, {"00101001", 40}, {"00101010", 41}, {"00101011", 42}, {"00101100", 43}, {"00101101", 44},
    {"00000100", 45}, {"00000101", 46}, {"00001010", 47}, {"00001011", 48}, {"01010010", 49}, {"01010011", 50},
    {"01010100", 51}, {"01010101", 52}, {"00100100", 53}, {"00100101", 54}, {"01011000", 55}, {"01011001", 56},
    {"01011010", 57}, {"01011011", 58}, {"01001010", 59}, {"01001011", 60}, {"00110010", 61}, {"00110011", 62},
    {"00110100", 63},
    {"11011", 64}, {"10010", 128}, {"010111", 192}, {"0110111", 256}, {"00110110", 320}, {"00110111", 384},
    {"01100100", 448}, {"01100101", 512}, {"01101000", 576}, {"01100111", 640}, {"011001100", 704},
    {"011001101", 768}, {"011010010", 832}, {"011010011", 896}, {"011010100", 960}, {"011010101", 1024},
    {"011010110", 1088}, {"011010111", 1152}, {"011011000", 1216}, {"011011001", 1280}, {"011011010", 1344},
    {"011011011", 1408}, {"010011000", 1472}, {"010011001", 1536}, {"010011010", 1600}, {"011000", 1664},
    {"010011011", 1728},
};

const Code kBlack[] = {
    {"0000110111", 0}, {"010", 1}, {"11", 2}, {"10", 3}, {"011", 4}, {"0011", 5}, {"0010", 6}, {"00011", 7},
    {"000101", 8}, {"000100", 9}, {"0000100", 10}, {"0000101", 11}, {"0000111", 12}, {"00000100", 13},
    {"00000111", 14}, {"000011000", 15}, {"0000010111", 16}, {"0000011000", 17}, {"0000001000", 18},
    {"00001100111", 19}, {"00001101000", 20}, {"00001101100", 21}, {"00000110111", 22}, {"00000101000", 23},
    {"00000010111", 24}, {"00000011000", 25}, {"000011001010", 26}, {"000011001011", 27}, {"000011001100", 28},
    {"000011001101", 29}, {"000001101000", 30}, {"000001101001", 31}, {"000001101010", 32}, {"000001101011", 33},
    {"000011010010", 34}, {"000011010011", 35}, {"000011010100", 36}, {"000011010101", 37}, {"000011010110", 38},
    {"000011010111", 39}, {"000001101100", 40}, {"000001101101", 41}, {"000011011010", 42}, {"000011011011", 43},
    {"000001010100", 44}, {"000001010101", 45}, {"000001010110", 46}, {"000001010111", 47}, {"000001100100", 48},
    {"000001100101", 49}, {"000001010010", 50}, {"000001010011", 51}, {"000000100100", 52}, {"000000110111", 53},
    {"000000111000", 54}, {"000000100111", 55}, {"000000101000", 56}, {"000001011000", 57}, {"000001011001", 58},
    {"000000101011", 59}, {"000000101100", 60}, {"000001011010", 61}, {"000001100110", 62}, {"000001100111", 63},
    {"0000001111", 64}, {"000011001000", 128}, {"000011001001", 192}, {"000001011011", 256}, {"000000110011", 320},
    {"000000110100", 384}, {"000000110101", 448}, {"0000001101100", 512}, {"0000001101101", 576},
    {"0000001001010", 640}, {"0000001001011", 704}, {"0000001001100", 768}, {"0000001001101", 832},
    {"0000001110010", 896}, {"0000001110011", 960}, {"0000001110100", 1024}, {"0000001110101", 1088},
    {"0000001110110", 1152}, {"0000001110111", 1216}, {"0000001010010", 1280}, {"0000001010011", 1344},
    {"0000001010100", 1408}, {"0000001010101", 1472}, {"0000001011010", 1536}, {"0000001011011", 1600},
    {"0000001100100", 1664}, {"0000001100101", 1728},
};

const Code kExtMakeup[] = {  // shared by both colours
    {"00000001000", 1792}, {"00000001100", 1856}, {"00000001101", 1920}, {"000000010010", 1984},
    {"000000010011", 2048}, {"000000010100", 2112}, {"000000010101", 2176}, {"000000010110", 2240},
    {"000000010111", 2304}, {"000000011100", 2368}, {"000000011101", 2432}, {"000000011110", 2496},
    {"000000011111", 2560},
};

// 2D mode codes (T.4 table 4).
enum Mode : int16_t { kPass = -10, kHoriz = -11, kExt = -12, kEol = -13 };
const Code kModes[] = {
    {"0001", kPass}, {"001", kHoriz}, {"1", 0}, {"011", 1}, {"000011", 2}, {"0000011", 3},
    {"010", -1}, {"000010", -2}, {"0000010", -3}, {"0000001", kExt}, {"000000000001", kEol},
};

constexpr int kBits = 13;  // longest code
struct Entry { int16_t run; uint8_t len; };  // len 0 = invalid

struct Tables {
    Entry white[1 << kBits], black[1 << kBits], mode[1 << kBits];
    static void add(Entry* t, const Code& c) {
        int n = int(strlen(c.bits));
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) v = v << 1 | uint32_t(c.bits[i] - '0');
        uint32_t lo = v << (kBits - n), hi = lo + (1u << (kBits - n));
        for (uint32_t i = lo; i < hi; ++i) t[i] = Entry{int16_t(c.run), uint8_t(n)};
    }
    Tables() {
        memset(white, 0, sizeof white); memset(black, 0, sizeof black); memset(mode, 0, sizeof mode);
        for (auto& c : kWhite) add(white, c);
        for (auto& c : kBlack) add(black, c);
        for (auto& c : kExtMakeup) { add(white, c); add(black, c); }
        for (auto& c : kModes) add(mode, c);
    }
};
const Tables& tables() {
    static const Tables t;
    return t;
}

// ---- bit reader (MSB first); reads past the end yield zeros ------------------------------------
struct Bits {
    const uint8_t* p;
    size_t n, pos = 0;  // pos in bits
    uint32_t peek(int k) const {  // k <= 24
        uint32_t v = 0;
        size_t byte = pos >> 3;
        for (int i = 0; i < 4; ++i) v = v << 8 | (byte + i < n ? p[byte + i] : 0);
        return (v << (pos & 7)) >> (32 - k);
    }
    void skip(int k) { pos += size_t(k); }
    bool atEnd() const { return pos >= n * 8; }
    void align() { pos = (pos + 7) & ~size_t(7); }
};

// Run length of one colour: makeup codes then a terminating code. -1 on error.
int readRun(Bits& b, bool black) {
    const Entry* t = black ? tables().black : tables().white;
    // Each makeup code consumes input; the run is bounded by the widest line a caller may allow.
    int total = 0;
    for (;;) {
        Entry e = t[b.peek(kBits)];
        if (e.len == 0 || b.atEnd()) return -1;
        b.skip(e.len);
        total += e.run;
        if (e.run < 64) return total;
        if (total > (1 << 25)) return -1;
    }
}

// At a line start: consumes fill bits and an EOL if present. Returns true if an EOL was consumed.
bool skipEol(Bits& b) {
    if (b.peek(12) != 1) {
        // fill zeros before an EOL (up to 7 for byte alignment, but be lenient)
        size_t save = b.pos;
        int zeros = 0;
        while (zeros < 64 && !b.atEnd() && b.peek(1) == 0) { b.skip(1); ++zeros; }
        if (zeros >= 11 && b.peek(1) == 1) { b.skip(1); return true; }
        b.pos = save;
        return false;
    }
    b.skip(12);
    return true;
}

bool eolAhead(const Bits& b) {
    Bits t = b;
    int zeros = 0;
    while (zeros < 64 && !t.atEnd() && t.peek(1) == 0) { t.skip(1); ++zeros; }
    return zeros >= 11 && t.peek(1) == 1;
}

void putRow(const std::vector<int>& ch, int cols, bool blackIs1, uint8_t* row) {
    size_t bytes = size_t(cols + 7) / 8;
    memset(row, blackIs1 ? 0x00 : 0xff, bytes);  // white
    // changes alternate white->black (even index) and black->white (odd)
    for (size_t i = 0; i + 1 <= ch.size(); i += 2) {
        int x0 = std::min(ch[i], cols), x1 = i + 1 < ch.size() ? std::min(ch[i + 1], cols) : cols;
        for (int x = x0; x < x1; ++x) {
            uint8_t m = uint8_t(0x80 >> (x & 7));
            if (blackIs1) row[x >> 3] |= m;
            else row[x >> 3] &= uint8_t(~m);
        }
    }
}

}  // namespace

bool ccittDecode(const uint8_t* data, size_t len, const CcittParams& p, std::vector<uint8_t>& out, int* rowsOut,
                 size_t* bytesUsed) {
    out.clear();
    if (p.columns > p.maxColumns) return false;
    const int cols = std::max(1, p.columns);
    const size_t rowBytes = size_t(cols + 7) / 8;
    Bits b{data, len};
    std::vector<int> ref{cols, cols}, cur;  // changing elements (+ two sentinels on the reference line)
    cur.reserve(size_t(cols) + 4);
    int rows = 0, eolRun = 0;
    // /Rows is only a hint: real files state it wrongly (e.g. Rows = Columns) in both directions, and the
    // reference decoders read until EOFB or the end of the data. Hard cap against runaway input.
    int maxRows = p.exactRows && p.rows > 0 ? p.rows : 1 << 20;
    if (p.maxRows > 0) maxRows = std::min(maxRows, p.maxRows);
    maxRows = int(std::min<size_t>(size_t(maxRows), (size_t(1) << 30) / rowBytes));  // output cap 1 GiB
    while (rows < maxRows && !b.atEnd()) {
        if (p.encodedByteAlign && p.k < 0) b.align();
        bool twoD = p.k < 0;
        if (p.k >= 0) {
            if (skipEol(b)) {
                if (++eolRun >= 2 && p.endOfBlock) {  // RTC (EOL x6) / EOFB: end of data
                    // a second consecutive EOL with no line in between ends the block
                    break;
                }
                if (p.k > 0) { twoD = b.peek(1) == 0; b.skip(1); }
                // EOL directly followed by another EOL is checked on the next iteration
                if (b.peek(12) == 1) continue;
            } else if (p.k > 0) {
                twoD = b.peek(1) == 0;
                b.skip(1);
            }
        } else if (p.endOfBlock && b.peek(24) == 0x001001) {  // EOFB
            break;
        }
        eolRun = 0;
        cur.clear();
        bool ok = true;
        if (!twoD) {
            int a0 = 0;
            bool black = false;
            while (a0 < cols) {
                int r = readRun(b, black);
                if (r < 0) { ok = false; break; }
                a0 = std::min(cols, a0 + r);
                cur.push_back(a0);
                black = !black;
            }
            if (!cur.empty() && cur.back() >= cols) cur.pop_back();  // trailing change at the right edge
        } else {
            int a0 = -1;
            bool black = false;  // colour of a0
            size_t bi = 0;       // search start in ref
            while (a0 < cols) {
                // b1: first changing element on ref > a0 whose new colour is the opposite of a0's colour
                while (bi > 0 && ref[bi - 1] > a0) --bi;
                while (ref[bi] <= a0 && ref[bi] < cols) ++bi;
                if ((bi & 1) != (black ? 1u : 0u)) { if (ref[bi] < cols) ++bi; }
                int b1 = ref[bi];
                int b2 = bi + 1 < ref.size() ? ref[bi + 1] : cols;
                Entry e = tables().mode[b.peek(kBits)];
                if (e.len == 0 || b.atEnd()) { ok = false; break; }
                b.skip(e.len);
                if (e.run == kPass) {
                    a0 = b2;
                } else if (e.run == kHoriz) {
                    int r1 = readRun(b, black), r2 = r1 < 0 ? -1 : readRun(b, !black);
                    if (r2 < 0) { ok = false; break; }
                    int s = std::max(a0, 0);
                    int a1 = std::min(cols, s + r1), a2 = std::min(cols, a1 + r2);
                    cur.push_back(a1);
                    cur.push_back(a2);
                    a0 = a2;
                } else if (e.run >= -3 && e.run <= 3) {
                    int a1 = std::clamp(b1 + e.run, 0, cols);
                    if (a1 < a0) { ok = false; break; }
                    cur.push_back(a1);
                    a0 = a1;
                    black = !black;
                } else {  // extension / EOL inside a line: unsupported (uncompressed mode)
                    ok = false;
                    break;
                }
            }
            while (!cur.empty() && cur.back() >= cols) cur.pop_back();
        }
        if (!ok) break;
        out.resize(out.size() + rowBytes);
        putRow(cur, cols, p.blackIs1, out.data() + out.size() - rowBytes);
        ++rows;
        ref.assign(cur.begin(), cur.end());
        ref.push_back(cols);
        ref.push_back(cols);
        if (p.encodedByteAlign && p.k >= 0 && !eolAhead(b)) {
            // aligned 1D/G3 data without EOLs: next line starts at a byte boundary. With EOLs the fill
            // zeros precede the EOL and skipEol() consumes them (aligning here would eat into the EOL).
            if ((b.pos & 7) && b.peek(int(8 - (b.pos & 7))) == 0) b.align();
        }
    }
    if (p.exactRows && p.k < 0 && b.peek(24) == 0x001001) b.skip(24);  // EOFB after the last row
    if (rowsOut) *rowsOut = rows;
    if (bytesUsed) *bytesUsed = std::min(len, (b.pos + 7) / 8);
    return rows > 0;
}

}  // namespace leyenda
