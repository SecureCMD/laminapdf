// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "font/cmap.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace leyenda {

namespace {

constexpr size_t kMaxEntries = size_t(1) << 20;  // per CMap, against hostile ranges

struct Tok {
    enum K { End, Hex, Num, Name, Word, Open, Close } k = End;
    std::string s;  // Hex: raw bytes; Name/Word: text
    long long n = 0;
};

class Lexer {
public:
    Lexer(const uint8_t* p, size_t n) : p_(p), e_(p + n) {}
    // The next token; braces and stray delimiters are skipped.
    Tok next() {
        for (;;) {
            Tok t;
            if (one(t)) return t;
        }
    }

private:
    // Reads one token into t; false when what was read is skipped.
    bool one(Tok& t) {
        for (;;) {
            while (p_ < e_ && isWs(*p_)) ++p_;
            if (p_ < e_ && *p_ == '%') {
                while (p_ < e_ && *p_ != '\n' && *p_ != '\r') ++p_;
                continue;
            }
            break;
        }
        if (p_ >= e_) return true;
        uint8_t c = *p_;
        if (c == '<' && p_ + 1 < e_ && p_[1] == '<') { p_ += 2; t.k = Tok::Word; t.s = "<<"; return true; }
        if (c == '>' && p_ + 1 < e_ && p_[1] == '>') { p_ += 2; t.k = Tok::Word; t.s = ">>"; return true; }
        if (c == '<') {
            ++p_;
            t.k = Tok::Hex;
            int hi = -1;
            while (p_ < e_ && *p_ != '>') {
                int v = hexv(*p_++);
                if (v < 0) continue;
                if (hi < 0) hi = v;
                else { t.s.push_back(char(hi << 4 | v)); hi = -1; }
            }
            if (hi >= 0) t.s.push_back(char(hi << 4));
            if (p_ < e_) ++p_;
            return true;
        }
        if (c == '(') {  // literal string: kept as bytes (escapes for the common cases)
            ++p_;
            t.k = Tok::Hex;
            int depth = 1;
            while (p_ < e_) {
                uint8_t d = *p_++;
                if (d == '\\' && p_ < e_) {
                    uint8_t x = *p_++;
                    if (x >= '0' && x <= '7') {
                        int v = x - '0';
                        for (int i = 0; i < 2 && p_ < e_ && *p_ >= '0' && *p_ <= '7'; ++i) v = v * 8 + (*p_++ - '0');
                        t.s.push_back(char(v));
                    } else {
                        t.s.push_back(char(x == 'n' ? '\n' : x == 'r' ? '\r' : x == 't' ? '\t' : x == 'b' ? '\b' : x == 'f' ? '\f' : x));
                    }
                    continue;
                }
                if (d == '(') ++depth;
                if (d == ')' && --depth == 0) break;
                t.s.push_back(char(d));
            }
            return true;
        }
        if (c == '[') { ++p_; t.k = Tok::Open; return true; }
        if (c == ']') { ++p_; t.k = Tok::Close; return true; }
        if (c == '{' || c == '}') { ++p_; return false; }
        const uint8_t* s = p_;
        if (c == '/') ++p_;
        while (p_ < e_ && !isWs(*p_) && !isDelim(*p_)) ++p_;
        if (p_ == s) { ++p_; return false; }  // stray delimiter
        t.s.assign(reinterpret_cast<const char*>(s), size_t(p_ - s));
        if (c == '/') { t.k = Tok::Name; t.s.erase(0, 1); return true; }
        char* endp = nullptr;
        long long v = strtoll(t.s.c_str(), &endp, 10);
        if (endp && *endp == 0 && !t.s.empty()) { t.k = Tok::Num; t.n = v; return true; }
        t.k = Tok::Word;
        return true;
    }

    const uint8_t* p_;
    const uint8_t* e_;
    static bool isWs(uint8_t c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == '\f' || c == 0; }
    static bool isDelim(uint8_t c) { return strchr("()<>[]{}/%", c) != nullptr; }
    static int hexv(uint8_t c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }
};

uint32_t codeOf(const std::string& b) {
    uint32_t v = 0;
    for (size_t i = 0; i < b.size() && i < 4; ++i) v = v << 8 | uint8_t(b[i]);
    return v;
}

}  // namespace

std::u32string utf16beToUtf32(const std::string& b) {
    std::u32string out;
    for (size_t i = 0; i + 1 < b.size(); i += 2) {
        uint32_t u = uint32_t(uint8_t(b[i])) << 8 | uint8_t(b[i + 1]);
        if (u >= 0xD800 && u < 0xDC00 && i + 3 < b.size()) {
            uint32_t l = uint32_t(uint8_t(b[i + 2])) << 8 | uint8_t(b[i + 3]);
            if (l >= 0xDC00 && l < 0xE000) {
                out.push_back(char32_t(0x10000 + ((u - 0xD800) << 10) + (l - 0xDC00)));
                i += 2;
                continue;
            }
        }
        out.push_back(char32_t(u));
    }
    if (b.size() == 1) out.push_back(char32_t(uint8_t(b[0])));  // malformed one-byte destination
    return out;
}

void CMap::addSpace(const std::string& lo, const std::string& hi) {
    if (lo.empty() || lo.size() != hi.size() || lo.size() > 4) return;
    Space s{uint8_t(lo.size()), {}, {}};
    memcpy(s.lo, lo.data(), lo.size());
    memcpy(s.hi, hi.data(), hi.size());
    spaces_.push_back(s);
    minLen_ = spaces_.size() == 1 ? s.n : std::min<size_t>(minLen_, s.n);
}

CMap CMap::identity(bool vertical) {
    CMap m;
    m.vertical_ = vertical;
    m.addSpace(std::string("\0\0", 2), std::string("\xff\xff", 2));
    m.cidRanges_.push_back({0, 0xffff, 0});
    return m;
}

bool CMap::parse(const uint8_t* p, size_t n) {
    Lexer lx(p, n);
    std::vector<Tok> ops;  // operands since the last operator
    size_t entries = 0;
    enum Mode { None, MSpace, MCidRange, MCidChar, MBfRange, MBfChar, MNotdefRange, MNotdefChar } mode = None;
    for (;;) {
        Tok t = lx.next();
        if (t.k == Tok::End) break;
        if (t.k == Tok::Word) {
            const std::string& w = t.s;
            if (w == "begincodespacerange") mode = MSpace;
            else if (w == "begincidrange") mode = MCidRange;
            else if (w == "begincidchar") mode = MCidChar;
            else if (w == "beginbfrange") mode = MBfRange;
            else if (w == "beginbfchar") mode = MBfChar;
            else if (w == "beginnotdefrange") mode = MNotdefRange;
            else if (w == "beginnotdefchar") mode = MNotdefChar;
            else if (w.compare(0, 3, "end") == 0 && mode != None && w != "endcmap") mode = None;
            else if (w == "usecmap" && !ops.empty() && ops.back().k == Tok::Name) use_ = ops.back().s;
            else if (w == "def" && ops.size() >= 2 && ops[ops.size() - 2].k == Tok::Name &&
                     ops[ops.size() - 2].s == "WMode" && ops.back().k == Tok::Num)
                vertical_ = ops.back().n == 1;
            ops.clear();
            continue;
        }
        if (mode == None) {
            if (t.k == Tok::Open) {  // skip arrays outside mapping sections
                int d = 1;
                while (d > 0) {
                    Tok u = lx.next();
                    if (u.k == Tok::End) break;
                    d += u.k == Tok::Open ? 1 : u.k == Tok::Close ? -1 : 0;
                }
                continue;
            }
            ops.push_back(std::move(t));
            if (ops.size() > 8) ops.erase(ops.begin());
            continue;
        }
        if (entries > kMaxEntries) break;
        // Mapping sections: read one entry at a time.
        if (mode == MSpace) {
            Tok hi = lx.next();
            if (t.k == Tok::Hex && hi.k == Tok::Hex) addSpace(t.s, hi.s);
            else if (hi.k == Tok::Word) mode = None;
            continue;
        }
        if (mode == MCidChar || mode == MNotdefChar) {
            Tok v = lx.next();
            if (t.k == Tok::Hex && v.k == Tok::Num && v.n >= 0) {
                (mode == MCidChar ? cidSingle_ : notdefSingle_)[codeOf(t.s)] = uint32_t(v.n);
                ++entries;
            } else if (v.k == Tok::Word) {
                mode = None;
            }
            continue;
        }
        if (mode == MCidRange || mode == MNotdefRange) {
            Tok hi = lx.next(), v = lx.next();
            if (t.k == Tok::Hex && hi.k == Tok::Hex && v.k == Tok::Num && v.n >= 0) {
                uint32_t a = codeOf(t.s), b = codeOf(hi.s);
                if (a <= b) (mode == MCidRange ? cidRanges_ : notdefRanges_).push_back({a, b, uint32_t(v.n)});
                ++entries;
            } else if (hi.k == Tok::Word || v.k == Tok::Word) {
                mode = None;
            }
            continue;
        }
        if (mode == MBfChar) {
            Tok v = lx.next();
            if (t.k == Tok::Hex && v.k == Tok::Hex) {
                uniSingle_[codeOf(t.s)] = utf16beToUtf32(v.s);
                ++entries;
            } else if (v.k == Tok::Word) {
                mode = None;
            }
            continue;
        }
        if (mode == MBfRange) {
            Tok hi = lx.next(), v = lx.next();
            if (t.k != Tok::Hex || hi.k != Tok::Hex) {
                if (hi.k == Tok::Word || v.k == Tok::Word) mode = None;
                continue;
            }
            uint32_t a = codeOf(t.s), b = codeOf(hi.s);
            if (a > b) continue;
            if (v.k == Tok::Hex) {
                uniRanges_.push_back({a, b, utf16beToUtf32(v.s)});
                ++entries;
            } else if (v.k == Tok::Open) {
                uint32_t c = a;
                for (;;) {
                    Tok e = lx.next();
                    if (e.k == Tok::Close || e.k == Tok::End) break;
                    if (e.k == Tok::Hex && c <= b && entries <= kMaxEntries) {
                        uniSingle_[c] = utf16beToUtf32(e.s);
                        ++entries;
                    }
                    ++c;
                }
            }
            continue;
        }
    }
    std::sort(cidRanges_.begin(), cidRanges_.end(), [](const CidRange& x, const CidRange& y) { return x.lo < y.lo; });
    std::sort(notdefRanges_.begin(), notdefRanges_.end(),
              [](const CidRange& x, const CidRange& y) { return x.lo < y.lo; });
    std::sort(uniRanges_.begin(), uniRanges_.end(), [](const UniRange& x, const UniRange& y) { return x.lo < y.lo; });
    return hasCodespace() || hasCid() || hasUnicode() || !use_.empty();
}

CMap::~CMap() {
    // A parent no one else holds is released here, not by the destructor of the one before it.
    std::shared_ptr<const CMap> p = std::move(parent_);
    while (p && p.use_count() == 1) {
        std::shared_ptr<const CMap> up = std::move(p->parent_);
        p = std::move(up);
    }
}

size_t CMap::next(const uint8_t* p, size_t n, uint32_t& code) const {
    if (!n) return 0;
    const CMap* m = this;
    while (m->spaces_.empty() && m->parent_) m = m->parent_.get();
    if (m != this) return m->next(p, n, code);
    if (spaces_.empty()) {  // two bytes, as Identity
        if (n < 2) return 0;
        code = uint32_t(p[0]) << 8 | p[1];
        return 2;
    }
    for (size_t len = 1; len <= 4 && len <= n; ++len)
        for (const Space& s : spaces_) {
            if (s.n != len) continue;
            bool ok = true;
            for (size_t i = 0; i < len && ok; ++i) ok = p[i] >= s.lo[i] && p[i] <= s.hi[i];
            if (!ok) continue;
            code = 0;
            for (size_t i = 0; i < len; ++i) code = code << 8 | p[i];
            return len;
        }
    // A longer code cut short by the end of the string ends it.
    for (const Space& s : spaces_) {
        if (s.n <= n) continue;
        bool prefix = true;
        for (size_t i = 0; i < n && prefix; ++i) prefix = p[i] >= s.lo[i] && p[i] <= s.hi[i];
        if (prefix) return 0;
    }
    // No codespace matched (9.7.6.3): consume the shortest code length.
    if (n < minLen_) return 0;
    size_t k = minLen_;
    code = 0;
    for (size_t i = 0; i < k; ++i) code = code << 8 | p[i];
    return k;
}

bool CMap::ownCid(uint32_t code, uint32_t& cid) const {
    auto it = cidSingle_.find(code);
    if (it != cidSingle_.end()) return cid = it->second, true;
    auto r = std::upper_bound(cidRanges_.begin(), cidRanges_.end(), code,
                              [](uint32_t c, const CidRange& x) { return c < x.lo; });
    for (int k = 0; k < 16 && r != cidRanges_.begin(); ++k) {  // overlapping ranges: the nearest few
        --r;
        if (code <= r->hi) return cid = r->cid + (code - r->lo), true;
    }
    return false;
}

// The CID mappings of this CMap and the ones it uses come first, then their notdef mappings.
uint32_t CMap::cid(uint32_t code, bool* found) const {
    if (found) *found = true;
    uint32_t c = 0;
    for (const CMap* m = this; m; m = m->parent_.get())
        if (m->ownCid(code, c)) return c;
    if (found) *found = false;
    return notdefCid(code, c) ? c : 0;
}

// A code that no CID mapping covers takes the CID of its notdef mapping: a notdefchar, or the first CID of its
// notdefrange (every code of the range maps to it). Searched here, then in the CMaps this one uses.
bool CMap::notdefCid(uint32_t code, uint32_t& cid) const {
    for (const CMap* m = this; m; m = m->parent_.get())
        if (m->ownNotdefCid(code, cid)) return true;
    return false;
}

bool CMap::ownNotdefCid(uint32_t code, uint32_t& cid) const {
    auto it = notdefSingle_.find(code);
    if (it != notdefSingle_.end()) return cid = it->second, true;
    auto r = std::upper_bound(notdefRanges_.begin(), notdefRanges_.end(), code,
                              [](uint32_t c, const CidRange& x) { return c < x.lo; });
    for (int k = 0; k < 16 && r != notdefRanges_.begin(); ++k) {  // overlapping ranges: the nearest few
        --r;
        if (code <= r->hi) return cid = r->cid, true;
    }
    return false;
}

int CMap::unicode(uint32_t code, char32_t* out, int cap) const {
    for (const CMap* m = this; m; m = m->parent_.get())
        if (const int k = m->ownUnicode(code, out, cap); k >= 0) return k;
    return 0;
}

int CMap::ownUnicode(uint32_t code, char32_t* out, int cap) const {
    auto put = [&](const std::u32string& s) {
        int k = 0;
        for (char32_t c : s)
            if (k < cap) out[k++] = c;
        return k;
    };
    auto it = uniSingle_.find(code);
    if (it != uniSingle_.end()) return put(it->second);
    auto r = std::upper_bound(uniRanges_.begin(), uniRanges_.end(), code,
                              [](uint32_t c, const UniRange& x) { return c < x.lo; });
    for (int k = 0; k < 16 && r != uniRanges_.begin(); ++k) {
        --r;
        if (code <= r->hi && !r->base.empty()) {
            std::u32string s = r->base;
            s.back() = char32_t(uint32_t(s.back()) + (code - r->lo));
            return put(s);
        }
    }
    return -1;  // not mapped here
}

}  // namespace leyenda
