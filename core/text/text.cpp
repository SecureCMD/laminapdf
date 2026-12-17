// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "text/text.h"

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace lamina {

// ---------------------------------------------------------------- sink

uint16_t TextSink::font(const void* key, const std::string& name, uint8_t style) {
    auto it = fontIndex_.find(key);
    if (it != fontIndex_.end()) return it->second;
    if (fonts_.size() >= 65535) return 0;
    const uint16_t i = uint16_t(fonts_.size());
    fonts_.push_back({name, style});
    fontIndex_.emplace(key, i);
    return i;
}

void TextSink::glyph(uint32_t dl, const Quad& q, float size, const char32_t* u, int nu, uint8_t flags, uint16_t ocg,
                     uint16_t font, int32_t mcid) {
    if (dl >= lists_.size()) lists_.resize(size_t(dl) + 1);
    auto& l = lists_[dl];
    const uint32_t gi = uint32_t(glyphs_.size());
    Glyph g{q, size, uint32_t(uni_.size()), uint8_t(std::clamp(nu, 0, 255)), flags, ocg, font, mcid};
    uni_.insert(uni_.end(), u, u + g.nu);
    glyphs_.push_back(g);
    if (!l.empty() && l.back().sub == kGlyphs && l.back().a + l.back().n == gi) l.back().n++;
    else l.push_back({kGlyphs, gi, 1, Mat{}});
}

void TextSink::instance(uint32_t dl, uint32_t sub, const Mat& m, uint16_t ocg, int32_t mcid) {
    if (sub >= lists_.size() || lists_[sub].empty()) return;  // a form without text
    if (dl >= lists_.size()) lists_.resize(size_t(dl) + 1);
    lists_[dl].push_back({sub, 0, 0, m, ocg, mcid});
}

void TextSink::flattenList(uint32_t dl, const Mat& m, int depth, int32_t mcid, std::vector<Glyph>& out,
                           std::vector<char32_t>& uni, const std::vector<uint8_t>* hidden) const {
    auto isHidden = [hidden](uint16_t ocg) { return hidden && ocg && ocg <= hidden->size() && (*hidden)[ocg - 1]; };
    if (dl >= lists_.size() || depth > 32) return;
    const bool ident = m.a == 1 && m.b == 0 && m.c == 0 && m.d == 1 && m.e == 0 && m.f == 0;
    const float sc = float(m.scale());
    for (const Entry& e : lists_[dl]) {
        if (e.sub != kGlyphs) {
            if (!isHidden(e.ocg)) flattenList(e.sub, e.m.mul(m), depth + 1, depth ? mcid : e.mcid, out, uni, hidden);
            continue;
        }
        for (uint32_t i = e.a; i < e.a + e.n; ++i) {
            if (isHidden(glyphs_[i].ocg)) continue;
            Glyph g = glyphs_[i];
            if (depth) g.mcid = mcid;
            g.u = uint32_t(uni.size());
            uni.insert(uni.end(), uni_.begin() + glyphs_[i].u, uni_.begin() + glyphs_[i].u + g.nu);
            if (!ident) {
                for (int k = 0; k < 4; ++k) {
                    double x = g.q.p[2 * k], y = g.q.p[2 * k + 1];
                    g.q.p[2 * k] = float(m.a * x + m.c * y + m.e);
                    g.q.p[2 * k + 1] = float(m.b * x + m.d * y + m.f);
                }
                g.size *= sc;
            }
            out.push_back(g);
        }
    }
}

void TextSink::flatten(std::vector<Glyph>& out, std::vector<char32_t>& uni, const std::vector<uint8_t>* hidden) const {
    out.clear();
    uni.clear();
    flattenList(0, Mat{}, 0, -1, out, uni, hidden);
}

size_t TextSink::bytes() const {
    size_t b = glyphs_.capacity() * sizeof(Glyph) + uni_.capacity() * sizeof(char32_t);
    for (auto& l : lists_) b += l.capacity() * sizeof(Entry);
    return b;
}

std::string TextPage::snippet(size_t from, size_t count, size_t context, size_t& matchAt, size_t& matchLen) const {
    const size_t n = chars_.size();
    from = std::min(from, n);
    count = std::min(count, n - from);
    auto sp = [&](size_t i) { return chars_[i].u == ' ' || chars_[i].u == '\n' || chars_[i].u == '\t' || chars_[i].u == 0xA0; };
    size_t a = from > context ? from - context : 0;
    size_t b = std::min(n, from + count + context);
    const bool cutA = a > 0, cutB = b < n;
    if (cutA && !sp(a - 1) && !sp(a)) {  // start at a word
        size_t k = a;
        while (k < from && !sp(k)) ++k;
        if (k < from) a = k + 1;
    }
    if (cutB && !sp(b - 1) && !sp(b)) {  // end at a word
        size_t k = b;
        while (k > from + count && !sp(k - 1)) --k;
        if (k > from + count) b = k - 1;
    }
    std::string out;
    if (cutA) out += "\xE2\x80\xA6";  // …
    bool lastSpace = true;
    for (size_t i = a; i < b; ++i) {
        if (i == from) matchAt = out.size();
        const Char& c = chars_[i];
        if (sp(i)) {
            if (!lastSpace || (i >= from && i < from + count)) out += ' ';
            lastSpace = true;
        } else if (c.u != 0xAD) {
            appendUtf8(out, c.u);
            lastSpace = false;
        }
        if (i + 1 == from + count) matchLen = out.size() - matchAt;
    }
    if (count == 0) matchLen = 0;
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (cutB) out += "\xE2\x80\xA6";
    return out;
}

// ---------------------------------------------------------------- folding

namespace {

const char* const kLatin1Base[4] = {"AAAAAA.CEEEEIIII", ".NOOOOO.OUUUUY..", "aaaaaa.ceeeeiiii", ".nooooo.ouuuuy.y"};
const char* const kLatinABase[8] = {"AaAaAaCcCcCcCcDd", "DdEeEeEeEeEeGgGg", "GgGgHhHhIiIiIiIi", "Ii..JjKk.LlLlLlL",
                                    "lLlNnNnNn...OoOo", "Oo..RrRrRrSsSsSs", "SsTtTtTtUuUuUuUu", "UuUuWwYyYZzZzZzs"};

bool isSpace(char32_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == 0xA0 || (c >= 0x2000 && c <= 0x200A) ||
           c == 0x202F || c == 0x205F || c == 0x3000;
}

bool isWordChar(char32_t c) {
    if (c < 0x80) return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    if (c >= 0xA0 && c <= 0xBF) return c == 0xAA || c == 0xB5 || c == 0xBA;
    if (c == 0xD7 || c == 0xF7) return false;
    if (c >= 0x2000 && c <= 0x206F) return false;
    if (c >= 0x3000 && c <= 0x303F) return false;
    if (c >= 0xFF00 && c <= 0xFF0F) return false;
    return !isSpace(c);
}

int ligature(char32_t c, char32_t* out) {
    static const char* const parts[] = {"ff", "fi", "fl", "ffi", "ffl", "st", "st"};
    if (c < 0xFB00 || c > 0xFB06) return 0;
    int n = 0;
    for (const char* p = parts[c - 0xFB00]; *p; ++p) out[n++] = char32_t(*p);
    return n;
}

}  // namespace

char32_t foldCase(char32_t c) {
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c < 0xC0) return c;
    if (c <= 0xDE) return c == 0xD7 ? c : c + 32;
    if (c >= 0x100 && c <= 0x17F) {
        if (c == 0x130) return 'i';
        if (c == 0x178) return 0xFF;
        if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return (c & 1) ? c + 1 : c;
        if (c == 0x131 || c == 0x138 || c == 0x149 || c == 0x17F) return c;
        return (c & 1) ? c : c + 1;
    }
    if (c >= 0x391 && c <= 0x3A9 && c != 0x3A2) return c + 32;
    if (c == 0x3C2) return 0x3C3;  // final sigma
    if (c >= 0x386 && c <= 0x38F) {
        static const char32_t t[] = {0x3AC, 0x387, 0x3AD, 0x3AE, 0x3AF, 0x38B, 0x3CC, 0x38D, 0x3CD, 0x3CE};
        return t[c - 0x386];
    }
    if (c >= 0x410 && c <= 0x42F) return c + 32;
    if (c >= 0x400 && c <= 0x40F) return c + 0x50;
    if (c >= 0xFF21 && c <= 0xFF3A) return c + 32;  // full-width Latin
    return c;
}

char32_t foldDiacritic(char32_t c) {
    if (c >= 0x300 && c <= 0x36F) return 0;  // combining marks: dropped
    if (c >= 0xC0 && c <= 0xFF) {
        char b = kLatin1Base[(c - 0xC0) >> 4][(c - 0xC0) & 15];
        return b == '.' ? c : char32_t(b);
    }
    if (c >= 0x100 && c <= 0x17F) {
        char b = kLatinABase[(c - 0x100) >> 4][(c - 0x100) & 15];
        return b == '.' ? c : char32_t(b);
    }
    switch (c) {  // Greek tonos and dialytika
        case 0x386: return 0x391; case 0x388: return 0x395; case 0x389: return 0x397; case 0x38A: return 0x399;
        case 0x38C: return 0x39F; case 0x38E: return 0x3A5; case 0x38F: return 0x3A9; case 0x3AC: return 0x3B1;
        case 0x3AD: return 0x3B5; case 0x3AE: return 0x3B7; case 0x3AF: return 0x3B9; case 0x3CC: return 0x3BF;
        case 0x3CD: return 0x3C5; case 0x3CE: return 0x3C9; case 0x3CA: return 0x3B9; case 0x3CB: return 0x3C5;
        case 0x390: return 0x3B9; case 0x3B0: return 0x3C5; case 0x3AA: return 0x399; case 0x3AB: return 0x3A5;
        case 0x419: return 0x418; case 0x439: return 0x438; case 0x401: return 0x415; case 0x451: return 0x435;
        default: return c;
    }
}

std::u32string utf8ToUtf32(const char* s, size_t n) {
    std::u32string out;
    const auto* p = reinterpret_cast<const uint8_t*>(s);
    for (size_t i = 0; i < n;) {
        uint8_t c = p[i];
        int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (!len || i + size_t(len) > n) {
            out.push_back(0xFFFD);
            ++i;
            continue;
        }
        uint32_t u = len == 1 ? c : c & (0x7F >> len);
        bool ok = true;
        for (int k = 1; k < len; ++k) {
            ok &= (p[i + size_t(k)] & 0xC0) == 0x80;
            u = u << 6 | (p[i + size_t(k)] & 0x3F);
        }
        out.push_back(ok && u <= 0x10FFFF ? char32_t(u) : char32_t(0xFFFD));
        i += ok ? size_t(len) : 1;
    }
    return out;
}

void appendUtf8(std::string& o, char32_t c) {
    uint32_t u = uint32_t(c);
    if (u > 0x10FFFF || (u >= 0xD800 && u < 0xE000)) u = 0xFFFD;
    if (u < 0x80) o.push_back(char(u));
    else if (u < 0x800) { o.push_back(char(0xC0 | u >> 6)); o.push_back(char(0x80 | (u & 0x3F))); }
    else if (u < 0x10000) {
        o.push_back(char(0xE0 | u >> 12)); o.push_back(char(0x80 | (u >> 6 & 0x3F))); o.push_back(char(0x80 | (u & 0x3F)));
    } else {
        o.push_back(char(0xF0 | u >> 18)); o.push_back(char(0x80 | (u >> 12 & 0x3F)));
        o.push_back(char(0x80 | (u >> 6 & 0x3F))); o.push_back(char(0x80 | (u & 0x3F)));
    }
}

// ---------------------------------------------------------------- page text

namespace {

struct V2 {
    double x, y;
};
inline V2 corner(const Quad& q, int k) { return {q.p[2 * k], q.p[2 * k + 1]}; }
inline double dot(V2 a, V2 b) { return a.x * b.x + a.y * b.y; }
inline double cross(V2 a, V2 b) { return a.x * b.y - a.y * b.x; }
inline V2 sub(V2 a, V2 b) { return {a.x - b.x, a.y - b.y}; }

// Unit baseline direction of a glyph quad.
V2 direction(const Quad& q) {
    V2 d = sub(corner(q, 1), corner(q, 0));
    double l = std::hypot(d.x, d.y);
    if (l > 1e-6) return {d.x / l, d.y / l};
    V2 up = sub(corner(q, 3), corner(q, 0));
    l = std::hypot(up.x, up.y);
    if (l > 1e-6) return {up.y / l, -up.x / l};
    return {1, 0};
}

Quad lerpQuad(const Quad& q, double t0, double t1) {
    Quad r;
    auto at = [&](int a, int b, double t, int k) {
        r.p[2 * k] = float(q.p[2 * a] + (q.p[2 * b] - q.p[2 * a]) * t);
        r.p[2 * k + 1] = float(q.p[2 * a + 1] + (q.p[2 * b + 1] - q.p[2 * a + 1]) * t);
    };
    at(0, 1, t0, 0);
    at(0, 1, t1, 1);
    at(3, 2, t1, 2);
    at(3, 2, t0, 3);
    return r;
}

Quad pointQuad(V2 p) {
    Quad q;
    for (int k = 0; k < 4; ++k) {
        q.p[2 * k] = float(p.x);
        q.p[2 * k + 1] = float(p.y);
    }
    return q;
}

}  // namespace

TextPage::TextPage(const TextSink& sink, const std::vector<uint8_t>* hidden) {
    std::vector<TextSink::Glyph> gl;
    std::vector<char32_t> uni;
    sink.flatten(gl, uni, hidden);
    fonts_ = sink.fonts();

    // Expand glyphs to characters: multi-code-point mappings and ligatures share the glyph's quad.
    struct G {
        char32_t u;
        Quad q;
        float size;
        uint8_t flags;
        uint16_t font;
        int32_t mcid;
    };
    std::vector<G> g;
    g.reserve(gl.size());
    for (const auto& x : gl) {
        char32_t buf[16];
        int n = 0;
        for (int k = 0; k < x.nu && n < 12; ++k) {
            char32_t c = uni[x.u + size_t(k)];
            int l = ligature(c, buf + n);
            n += l ? l : (buf[n] = c, 1);
        }
        if (!n) buf[n++] = 0xFFFD;
        int kept = 0;
        for (int k = 0; k < n; ++k) kept += buf[k] >= 0x20 && buf[k] != 0x7F;
        if (!kept) continue;  // control characters only
        int i = 0;
        for (int k = 0; k < n; ++k) {
            if (buf[k] < 0x20 || buf[k] == 0x7F) continue;
            g.push_back({buf[k], kept > 1 ? lerpQuad(x.q, double(i) / kept, double(i + 1) / kept) : x.q, x.size, x.flags,
                         x.font, x.mcid});
            ++i;
        }
    }

    // Lines: glyphs in content order continue a line while they stay on its baseline and move forward.
    struct L {
        size_t a, b;  // [a, b) in chars_
        V2 dir;
        double h;
        double lo, hi;  // extent along dir from the first glyph's origin
        V2 o;
    };
    std::vector<L> ls;
    chars_.reserve(g.size() + g.size() / 4);
    size_t lastReal = SIZE_MAX;
    for (const G& c : g) {
        V2 dir = direction(c.q);
        V2 bl = corner(c.q, 0);
        double h = std::max<double>(c.size, std::hypot(c.q.p[6] - c.q.p[0], c.q.p[7] - c.q.p[1]));
        if (h <= 0) h = 1;
        bool cont = false, space = false;
        if (!ls.empty() && lastReal != SIZE_MAX) {
            const L& l = ls.back();
            const Char& p = chars_[lastReal];
            V2 pbl = corner(p.q, 0), pbr = corner(p.q, 1);
            double H = std::max(h, l.h);
            if (dot(dir, l.dir) > 0.95) {
                double perp = std::abs(cross(l.dir, sub(bl, pbl)));
                double along = dot(l.dir, sub(bl, pbr));
                if (perp < 0.5 * H && along > -0.7 * H && along < 30 * H) {
                    if (std::abs(along + dot(l.dir, sub(pbr, pbl))) < 0.05 * H && perp < 0.05 * H && p.u == c.u)
                        continue;  // the same glyph drawn again (fake bold, shadows)
                    cont = true;
                    double sz = std::min<double>(c.size > 0 ? c.size : h, p.size > 0 ? p.size : h);
                    space = along > 0.18 * sz && !isSpace(c.u) && !isSpace(p.u);
                }
            }
        }
        if (cont) {
            if (space) {
                V2 pbr = corner(chars_[lastReal].q, 1);
                const float ux = c.q.p[6] - c.q.p[0], uy = c.q.p[7] - c.q.p[1];  // the glyph's up side
                Quad sq{{float(pbr.x), float(pbr.y), float(bl.x), float(bl.y), float(bl.x) + ux, float(bl.y) + uy,
                         float(pbr.x) + ux, float(pbr.y) + uy}};
                chars_.push_back({U' ', sq, c.size, uint32_t(ls.size() - 1), kTextSynthetic, c.font, c.mcid});
            }
        } else {
            if (!ls.empty()) ls.back().b = chars_.size();
            ls.push_back({chars_.size(), chars_.size(), dir, h, 0, 0, bl});
        }
        L& l = ls.back();
        l.h = std::max(l.h, h);
        for (int k = 0; k < 4; ++k) {
            double t = dot(l.dir, sub(corner(c.q, k), l.o));
            l.lo = std::min(l.lo, t);
            l.hi = std::max(l.hi, t);
        }
        lastReal = chars_.size();
        chars_.push_back({c.u, c.q, c.size, uint32_t(ls.size() - 1), c.flags, c.font, c.mcid});
    }
    if (!ls.empty()) ls.back().b = chars_.size();

    // Blocks: a line joins the previous one's block when it sits just below it and overlaps it horizontally.
    std::vector<uint32_t> block(ls.size(), 0);
    for (size_t i = 1; i < ls.size(); ++i) {
        const L& p = ls[i - 1];
        const L& l = ls[i];
        bool same = false;
        if (dot(p.dir, l.dir) > 0.95) {
            double down = -cross(p.dir, sub(l.o, p.o));  // > 0: below in the text's frame
            double s = dot(p.dir, sub(l.o, p.o));
            double lo = l.lo + s, hi = l.hi + s;
            same = down > 0.2 * p.h && down < 2.0 * std::max(p.h, l.h) && lo < p.hi && hi > p.lo;
        }
        block[i] = block[i - 1] + (same ? 0 : 1);
    }
    blocks_ = ls.empty() ? 0 : block.back() + 1;

    // Final order: chars per line, with synthetic breaks between lines (two between blocks).
    std::vector<Char> out;
    out.reserve(chars_.size() + 2 * ls.size());
    lines_.reserve(ls.size());
    for (size_t i = 0; i < ls.size(); ++i) {
        uint32_t li = uint32_t(lines_.size());
        lines_.push_back({uint32_t(out.size()), uint32_t(ls[i].b - ls[i].a), block[i]});
        for (size_t k = ls[i].a; k < ls[i].b; ++k) {
            out.push_back(chars_[k]);
            out.back().line = li;
        }
        if (i + 1 < ls.size()) {
            V2 end = corner(out.back().q, 1);
            out.push_back({U'\n', pointQuad(end), 0, li, kTextSynthetic, 0, -1});
            if (block[i + 1] != block[i]) out.push_back({U'\n', pointQuad(end), 0, li, kTextSynthetic, 0, -1});
        }
    }
    chars_ = std::move(out);
}

std::string TextPage::utf8(size_t from, size_t count) const {
    std::string s;
    if (from >= chars_.size()) return s;
    count = std::min(count, chars_.size() - from);
    s.reserve(count);
    for (size_t i = from; i < from + count; ++i) appendUtf8(s, chars_[i].u);
    return s;
}

long TextPage::hit(double x, double y, double tol) const {
    V2 pt{x, y};
    long best = -1;
    double bestD = tol;
    for (size_t i = 0; i < chars_.size(); ++i) {
        const Char& c = chars_[i];
        if (c.flags & kTextSynthetic && c.u == U'\n') continue;
        int pos = 0, neg = 0;
        double d = DBL_MAX;
        for (int k = 0; k < 4; ++k) {
            V2 a = corner(c.q, k), b = corner(c.q, (k + 1) & 3);
            V2 e = sub(b, a), v = sub(pt, a);
            double cr = cross(e, v);
            pos += cr > 0;
            neg += cr < 0;
            double l2 = dot(e, e);
            double t = l2 > 0 ? std::clamp(dot(v, e) / l2, 0.0, 1.0) : 0;
            d = std::min(d, std::hypot(v.x - e.x * t, v.y - e.y * t));
        }
        if (pos == 0 || neg == 0) return long(i);
        if (d <= bestD) {
            bestD = d;
            best = long(i);
        }
    }
    return best;
}

void TextPage::word(size_t i, size_t& from, size_t& count) const {
    from = i;
    count = 0;
    if (i >= chars_.size() || !isWordChar(chars_[i].u)) return;
    size_t a = i, b = i + 1;
    while (a > 0 && isWordChar(chars_[a - 1].u)) --a;
    while (b < chars_.size() && isWordChar(chars_[b].u)) ++b;
    from = a;
    count = b - a;
}

void TextPage::selection(size_t from, size_t count, std::vector<Quad>& out) const {
    out.clear();
    if (from >= chars_.size()) return;
    size_t end = std::min(chars_.size(), from + count);
    size_t i = from;
    while (i < end) {
        while (i < end && chars_[i].u == U'\n' && (chars_[i].flags & kTextSynthetic)) ++i;
        if (i >= end) break;
        uint32_t line = chars_[i].line;
        V2 o = corner(chars_[i].q, 0), dir = direction(chars_[i].q), nrm{-dir.y, dir.x};
        double a0 = DBL_MAX, a1 = -DBL_MAX, n0 = DBL_MAX, n1 = -DBL_MAX;
        for (; i < end && chars_[i].line == line && !(chars_[i].u == U'\n' && (chars_[i].flags & kTextSynthetic)); ++i)
            for (int k = 0; k < 4; ++k) {
                V2 v = sub(corner(chars_[i].q, k), o);
                a0 = std::min(a0, dot(v, dir)), a1 = std::max(a1, dot(v, dir));
                n0 = std::min(n0, dot(v, nrm)), n1 = std::max(n1, dot(v, nrm));
            }
        auto P = [&](double a, double n, Quad& q, int k) {
            q.p[2 * k] = float(o.x + dir.x * a + nrm.x * n);
            q.p[2 * k + 1] = float(o.y + dir.y * a + nrm.y * n);
        };
        Quad q;
        P(a0, n0, q, 0);
        P(a1, n0, q, 1);
        P(a1, n1, q, 2);
        P(a0, n1, q, 3);
        out.push_back(q);
    }
}

bool TextPage::search(const std::u32string& query, const SearchOptions& o, size_t start, size_t& matchFrom,
                      size_t& matchCount) const {
    auto fold = [&](char32_t c) -> char32_t {
        if (!o.diacritics) c = foldDiacritic(c);
        if (c && !o.matchCase) c = foldCase(c);
        if (c && !o.diacritics) c = foldDiacritic(c);  // after case folding, for the lower-case forms
        return c;
    };
    std::u32string q;
    for (char32_t c : query) {
        if (c == 0xAD) continue;
        if (isSpace(c)) {
            if (!q.empty() && q.back() != ' ') q.push_back(' ');
            continue;
        }
        char32_t l[4];
        int n = ligature(c, l);
        if (!n) l[n++] = c;
        for (int k = 0; k < n; ++k)
            if (char32_t f = fold(l[k])) q.push_back(f);
    }
    while (!q.empty() && q.back() == ' ') q.pop_back();
    if (q.empty()) return false;

    std::u32string t;
    std::vector<uint32_t> map;
    t.reserve(chars_.size());
    map.reserve(chars_.size());
    for (size_t i = 0; i < chars_.size(); ++i) {
        char32_t c = chars_[i].u;
        if (c == 0xAD) continue;
        // A hyphen that ends a line inside a block joins the word across the break.
        if ((c == '-' || c == 0x2010) && i + 2 < chars_.size() && chars_[i + 1].u == U'\n' &&
            (chars_[i + 1].flags & kTextSynthetic) && chars_[i + 2].u != U'\n') {
            ++i;
            continue;
        }
        if (isSpace(c)) {
            if (!t.empty() && t.back() != ' ') {
                t.push_back(' ');
                map.push_back(uint32_t(i));
            }
            continue;
        }
        if (char32_t f = fold(c)) {
            t.push_back(f);
            map.push_back(uint32_t(i));
        }
    }
    size_t k = size_t(std::lower_bound(map.begin(), map.end(), uint32_t(std::min<size_t>(start, UINT32_MAX))) - map.begin());
    while (k < t.size()) {
        size_t f = t.find(q, k);
        if (f == std::u32string::npos) return false;
        size_t e = f + q.size();
        bool ok = !o.wholeWord || ((f == 0 || !isWordChar(t[f - 1])) && (e >= t.size() || !isWordChar(t[e])));
        if (ok) {
            matchFrom = map[f];
            matchCount = map[e - 1] - map[f] + 1;
            return true;
        }
        k = f + 1;
    }
    return false;
}

}  // namespace lamina
