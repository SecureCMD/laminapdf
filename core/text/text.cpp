// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "text/text.h"

#include <algorithm>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <array>
#include <cfloat>
#include <cmath>

#include "text/bidi.h"

namespace leyenda {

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

void TextSink::appendPiece(uint32_t dl, std::unique_ptr<TextSink> o, std::vector<uint16_t> fontMap) {
    if (!o || o->lists_.empty() || o->lists_[0].empty()) return;
    if (dl >= lists_.size()) lists_.resize(size_t(dl) + 1);
    lists_[dl].push_back({kPart, uint32_t(parts_.size()), 0, Mat{}});
    parts_.push_back({std::move(o), std::move(fontMap)});
}

void TextSink::instance(uint32_t dl, uint32_t sub, const Mat& m, uint16_t ocg, int32_t mcid, uint8_t flags) {
    if (sub >= lists_.size() || lists_[sub].empty()) return;  // a form without text
    if (dl >= lists_.size()) lists_.resize(size_t(dl) + 1);
    lists_[dl].push_back({sub, 0, 0, m, ocg, mcid, flags});
}

void TextSink::flattenList(uint32_t dl, const Mat& m, int depth, int32_t mcid, uint8_t flags, std::vector<Glyph>& out,
                           std::vector<char32_t>& uni, const std::vector<uint8_t>* hidden,
                           const std::vector<uint16_t>* fontMap) const {
    auto isHidden = [hidden](uint16_t ocg) { return hidden && ocg && ocg <= hidden->size() && (*hidden)[ocg - 1]; };
    if (dl >= lists_.size() || depth > 64) return;  // as deep as forms nest
    const bool ident = m.a == 1 && m.b == 0 && m.c == 0 && m.d == 1 && m.e == 0 && m.f == 0;
    const float sc = float(m.scale());
    for (const Entry& e : lists_[dl]) {
        if (e.sub == kPart) {
            const Part& pt = parts_[e.a];
            pt.sink->flattenList(0, m, depth, mcid, flags, out, uni, hidden, &pt.fontMap);
            continue;
        }
        if (e.sub != kGlyphs) {
            if (!isHidden(e.ocg))
                flattenList(e.sub, e.m.mul(m), depth + 1, depth ? mcid : e.mcid, uint8_t(flags | e.flags), out, uni, hidden);
            continue;
        }
        for (uint32_t i = e.a; i < e.a + e.n; ++i) {
            if (isHidden(glyphs_[i].ocg)) continue;
            Glyph g = glyphs_[i];
            if (depth) g.mcid = mcid;
            g.flags |= flags;
            if (fontMap) g.font = g.font < fontMap->size() ? (*fontMap)[g.font] : 0;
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
    flattenList(0, Mat{}, 0, -1, 0, out, uni, hidden);
}

size_t TextSink::bytes() const {
    size_t b = glyphs_.capacity() * sizeof(Glyph) + uni_.capacity() * sizeof(char32_t);
    for (auto& l : lists_) b += l.capacity() * sizeof(Entry);
    for (const Part& p : parts_) b += p.sink->bytes() + p.fontMap.capacity() * sizeof(uint16_t);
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

// A space may stand between these two characters: none before a comma or a closing mark, none after an opening
// one, none inside a run of the same mark (leaders).
bool spaceMayFall(char32_t a, char32_t b) {
    auto in = [](char32_t c, std::u32string_view set) { return set.find(c) != std::u32string_view::npos; };
    if (in(b, U",.;:!?)]}\u201D\u2019\u00BB%")) return false;
    if (in(a, U"([{\u201C\u2018\u00AB")) return false;
    return !(a == b && !(a >= '0' && a <= '9') && !(a >= 'A' && a <= 'Z') && !(a >= 'a' && a <= 'z') && a < 0x80);
}

bool isSpace(char32_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == 0xA0 || (c >= 0x2000 && c <= 0x200A) ||
           c == 0x202F || c == 0x205F || c == 0x3000;
}

bool isWordChar(char32_t c) {
    if (c < 0x80) return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    if (c >= 0xA0 && c <= 0xBF) return c == 0xAA || c == 0xB5 || c == 0xBA;
    if (c == 0xD7 || c == 0xF7) return false;
    if (c >= 0x5BE && c <= 0x6D4)  // Hebrew and Arabic punctuation
        return !(c == 0x5BE || c == 0x5C0 || c == 0x5C3 || c == 0x5C6 || c == 0x60C ||
                 c == 0x60D || c == 0x61B || c == 0x61F || (c >= 0x66A && c <= 0x66D) || c == 0x6D4);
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
    if (c >= 0x591 && c <= 0x6ED) {  // Hebrew points and cantillation, Arabic vowel signs: dropped
        if ((c <= 0x5BD) || c == 0x5BF || c == 0x5C1 || c == 0x5C2 || c == 0x5C4 || c == 0x5C5 || c == 0x5C7 ||
            (c >= 0x610 && c <= 0x61A) || (c >= 0x64B && c <= 0x65F) || c == 0x670 || (c >= 0x6D6 && c <= 0x6DC) ||
            (c >= 0x6DF && c <= 0x6E4) || c == 0x6E7 || c == 0x6E8 || (c >= 0x6EA && c <= 0x6ED))
            return 0;
        switch (c) {  // alef with hamza or madda, alef maksura, and the Persian forms of yeh, heh and kaf
            case 0x622: case 0x623: case 0x625: case 0x671: return 0x627;
            case 0x649: case 0x6CC: return 0x64A;
            case 0x6BE: case 0x6C1: return 0x647;
            case 0x6A9: return 0x643;
            default: return c;
        }
    }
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

// Extent of a quad along dir from o.
void extent(const Quad& q, V2 o, V2 dir, double& lo, double& hi) {
    lo = DBL_MAX, hi = -DBL_MAX;
    for (int k = 0; k < 4; ++k) {
        const double t = dot(dir, sub(corner(q, k), o));
        lo = std::min(lo, t), hi = std::max(hi, t);
    }
}

double charHeight(const TextPage::Char& c) {
    const double h = std::max<double>(c.size, std::hypot(c.q.p[6] - c.q.p[0], c.q.p[7] - c.q.p[1]));
    return h > 0 ? h : 1;
}

// The chars of a line holding right-to-left text, in logical order, appended to out. ch: the line's chars in
// drawing order (synthetic spaces are dropped and made again); gid: the glyph each came from. Units (the chars
// of a glyph, with the marks drawn on it) are put in visual order by position, spaces are added at the gaps
// between them, and the bidirectional algorithm gives the logical order. A line drawn in logical order
// (right-to-left letters moving leftwards) takes its direction from its first strong character; one drawn
// in visual order from the strong characters at both ends, else from 'hint' (the block's direction), and its
// mirrored brackets are swapped back. Returns the paragraph level.
int bidiLine(const TextPage::Char* ch, const uint32_t* gid, size_t n, V2 o, V2 dir, int hint,
             std::vector<TextPage::Char>& out) {
    struct Group {
        uint32_t a, b;  // [a, b) in real
        uint32_t unit;
        bool mark;
        double lo, hi;
    };
    std::vector<uint32_t> real;
    real.reserve(n);
    for (uint32_t k = 0; k < n; ++k)
        if (!(ch[k].flags & kTextSynthetic)) real.push_back(k);
    std::vector<Group> gs;
    for (uint32_t i = 0; i < real.size();) {
        uint32_t j = i + 1;
        while (j < real.size() && gid[real[j]] == gid[real[i]]) ++j;
        Group g{i, j, UINT32_MAX, true, DBL_MAX, -DBL_MAX};
        for (uint32_t k = i; k < j; ++k) {
            g.mark = g.mark && bidiClass(ch[real[k]].u) == Bidi::NSM;
            double lo, hi;
            extent(ch[real[k]].q, o, dir, lo, hi);
            g.lo = std::min(g.lo, lo), g.hi = std::max(g.hi, hi);
        }
        gs.push_back(g);
        i = j;
    }
    struct Unit {
        uint32_t group;  // the base glyph
        double lo, hi, mid;
        Bidi cls;
    };
    std::vector<Unit> us;
    for (uint32_t i = 0; i < gs.size(); ++i)
        if (!gs[i].mark) {
            gs[i].unit = uint32_t(us.size());
            us.push_back({i, gs[i].lo, gs[i].hi, (gs[i].lo + gs[i].hi) / 2, bidiClass(ch[real[gs[i].a]].u)});
        }
    if (us.empty()) {  // marks only
        for (auto& g : gs) {
            g.unit = uint32_t(us.size());
            us.push_back({uint32_t(&g - gs.data()), g.lo, g.hi, (g.lo + g.hi) / 2, Bidi::ON});
        }
    }
    auto strongRtl = [](Bidi b) { return b == Bidi::R || b == Bidi::AL; };
    // Drawing order: logical when right-to-left letters mostly follow each other leftwards.
    int left = 0, right = 0;
    for (size_t i = 1; i < us.size(); ++i)
        if (strongRtl(us[i - 1].cls) && strongRtl(us[i].cls)) (us[i].mid < us[i - 1].mid ? left : right)++;
    const bool logical = left > right;
    // Marks join the glyph they sit on: of the glyphs drawn before and after, the one that covers the mark's
    // origin (marks usually have no advance), else the nearest.
    for (uint32_t i = 0; i < gs.size(); ++i) {
        if (gs[i].unit != UINT32_MAX) continue;
        uint32_t p = i, q = i;
        while (p > 0 && gs[p].mark) --p;
        while (q + 1 < gs.size() && gs[q].mark) ++q;
        const bool hasP = !gs[p].mark, hasQ = !gs[q].mark;
        const double m = gs[i].lo, tol = 0.05 * charHeight(ch[real[gs[i].a]]);
        auto covers = [&](uint32_t k) { return m >= gs[k].lo - tol && m <= gs[k].hi + tol; };
        auto dist = [&](uint32_t k) { return std::abs(m - (gs[k].lo + gs[k].hi) / 2); };
        uint32_t to;
        if (hasP && hasQ) {
            const bool cp = covers(p), cq = covers(q);
            if (cp != cq) to = cp ? p : q;
            else if (cp) to = logical ? p : q;
            else to = dist(p) <= dist(q) ? p : q;
        } else {
            to = hasP ? p : q;
        }
        gs[i].unit = gs[to].unit;
    }
    // Each unit's chars: the base glyph's, then its marks in drawing order.
    std::vector<uint32_t> start(us.size() + 1, 0), list(real.size());
    for (const auto& g : gs) start[g.unit + 1] += g.b - g.a;
    for (size_t u = 0; u < us.size(); ++u) start[u + 1] += start[u];
    {
        std::vector<uint32_t> fill(start.begin(), start.end() - 1);
        for (size_t u = 0; u < us.size(); ++u) {
            const Group& g = gs[us[u].group];
            for (uint32_t k = g.a; k < g.b; ++k) list[fill[u]++] = real[k];
        }
        for (uint32_t i = 0; i < gs.size(); ++i)
            if (i != us[gs[i].unit].group)
                for (uint32_t k = gs[i].a; k < gs[i].b; ++k) list[fill[gs[i].unit]++] = real[k];
    }
    // Visual order, with the spaces between units.
    std::vector<uint32_t> vis(us.size());
    for (uint32_t u = 0; u < vis.size(); ++u) vis[u] = u;
    std::stable_sort(vis.begin(), vis.end(), [&](uint32_t a, uint32_t b) { return us[a].mid < us[b].mid; });
    struct Item {
        uint32_t unit;           // UINT32_MAX: a space
        uint32_t before, after;  // spaces: the units on its left and right
        Bidi cls;
    };
    std::vector<Item> items;
    items.reserve(vis.size() * 2);
    for (size_t i = 0; i < vis.size(); ++i) {
        if (i) {
            const Unit &a = us[vis[i - 1]], &b = us[vis[i]];
            const TextPage::Char &ca = ch[list[start[vis[i - 1]]]], &cb = ch[list[start[vis[i]]]];
            const double sz = std::min(ca.size > 0 ? double(ca.size) : charHeight(ca), cb.size > 0 ? double(cb.size) : charHeight(cb));
            if (b.lo - a.hi > 0.18 * sz && !isSpace(ca.u) && !isSpace(cb.u))
                items.push_back({UINT32_MAX, vis[i - 1], vis[i], Bidi::WS});
        }
        items.push_back({vis[i], 0, 0, us[vis[i]].cls});
    }
    // The paragraph direction.
    int para = -1;
    if (logical) {
        for (const Unit& u : us)
            if (u.cls == Bidi::L || strongRtl(u.cls)) {
                para = u.cls == Bidi::L ? 0 : 1;
                break;
            }
    } else {
        int first = -1, last = -1;
        for (const Item& it : items)
            if (it.cls == Bidi::L || strongRtl(it.cls)) {
                last = it.cls == Bidi::L ? 0 : 1;
                if (first < 0) first = last;
            }
        if (first == last) para = first;
    }
    if (para < 0) para = hint >= 0 ? hint : 1;
    if (para) {
        // A full stop, comma, colon or slash just right of left-to-right text and before a space or the line
        // end closes that text (an abbreviation, an address).
        for (size_t i = 1; i < items.size(); ++i)
            if (items[i].cls == Bidi::CS && items[i - 1].unit != UINT32_MAX && items[i - 1].cls == Bidi::L &&
                (i + 1 == items.size() || items[i + 1].unit == UINT32_MAX || items[i + 1].cls == Bidi::WS))
                items[i].cls = Bidi::L;
    }
    // Levels, resolved over the items in their approximate logical order (reversed for a right-to-left
    // paragraph), then rule L2 over the visual order.
    const size_t m = items.size();
    std::vector<Bidi> types(m);
    std::vector<uint8_t> lv(m), vlv(m);
    for (size_t i = 0; i < m; ++i) types[i] = items[para ? m - 1 - i : i].cls;
    bidiLevels(types.data(), m, para, lv.data());
    for (size_t i = 0; i < m; ++i) vlv[para ? m - 1 - i : i] = lv[i];
    std::vector<uint32_t> order(m);
    bidiReorder(vlv.data(), m, order.data());
    for (size_t i = 0; i < m; ++i) {
        const Item& it = items[order[i]];
        if (it.unit == UINT32_MAX) {
            const Group& lg = gs[us[it.before].group];
            const TextPage::Char& a = ch[list[start[it.before] + (lg.b - lg.a) - 1]];
            const TextPage::Char& b = ch[list[start[it.after]]];
            const V2 l = corner(a.q, 1), r = corner(b.q, 0);
            const float ux = b.q.p[6] - b.q.p[0], uy = b.q.p[7] - b.q.p[1];
            Quad sq{{float(l.x), float(l.y), float(r.x), float(r.y), float(r.x) + ux, float(r.y) + uy, float(l.x) + ux,
                     float(l.y) + uy}};
            out.push_back({U' ', sq, b.size, 0, kTextSynthetic, b.font, b.mcid});
            continue;
        }
        for (uint32_t k = start[it.unit]; k < start[it.unit + 1]; ++k) {
            out.push_back(ch[list[k]]);
            if (!logical && (vlv[order[i]] & 1)) out.back().u = mirrored(out.back().u);
        }
    }
    return para;
}

// Reading order of blocks on a right-to-left page: cut into bands from top to bottom and columns from right
// to left, recursively; blocks that cannot be cut apart keep their order. box: per block, u0, u1 along the
// text and v0, v1 downwards.
void cutBlocks(std::vector<uint32_t> ids, const std::vector<std::array<double, 4>>& box, int depth,
               std::vector<uint32_t>& out) {
    auto split = [&](std::vector<uint32_t> s, int axis, std::vector<std::vector<uint32_t>>& parts) {
        parts.clear();
        std::stable_sort(s.begin(), s.end(), [&](uint32_t a, uint32_t b) { return box[a][2 * axis] < box[b][2 * axis]; });
        const double tol = axis ? 0.5 : 0;  // lines of blocks above each other may touch
        double end = -DBL_MAX;
        for (uint32_t b : s) {
            if (parts.empty() || box[b][2 * axis] > end - tol) parts.emplace_back();
            parts.back().push_back(b);
            end = std::max(end, box[b][2 * axis + 1]);
        }
    };
    if (ids.size() > 1 && depth < 64) {
        std::vector<std::vector<uint32_t>> parts, sub;
        split(ids, 0, parts);
        if (parts.size() > 1) {
            for (size_t k = parts.size(); k-- > 0;) cutBlocks(std::move(parts[k]), box, depth + 1, out);
            return;
        }
        split(ids, 1, parts);
        if (parts.size() > 1) {
            // Bands that together make columns (paragraphs side by side that happen to line up) stay together.
            std::vector<uint32_t> cur = parts[0];
            for (size_t k = 1; k <= parts.size(); ++k) {
                if (k < parts.size()) {
                    std::vector<uint32_t> both = cur;
                    both.insert(both.end(), parts[k].begin(), parts[k].end());
                    split(both, 0, sub);
                    if (sub.size() > 1) {
                        cur = std::move(both);
                        continue;
                    }
                }
                cutBlocks(std::move(cur), box, depth + 1, out);
                if (k < parts.size()) cur = parts[k];
            }
            return;
        }
    }
    std::sort(ids.begin(), ids.end());
    out.insert(out.end(), ids.begin(), ids.end());
}

// Whether the glyphs just after a span without glyphs (up to the next span), or just before it, read as its text
// does in any order, punctuation and spaces aside: a span written beside the glyphs it was meant to hold, as right-to-left
// typesetting may leave it.
bool misplaced(const std::vector<TextSink::Glyph>& gl, const std::vector<TextSink::Glyph>& before,
               const std::vector<char32_t>& uni, size_t k, const std::u32string& text) {
    std::u32string a, b;
    auto add = [](std::u32string& to, char32_t c) {  // as read: ligatures and presentation forms unfolded
        char32_t buf[48];
        int l = ligature(c, buf);
        if (!l) l = presentationForm(c, buf, 32);
        if (!l) buf[l++] = c;
        for (int i = 0; i < l; ++i) {
            const char32_t u = buf[i];  // letters, marks and digits only: punctuation may be drawn apart
            const bool punct = (u < 0x80 && !((u >= '0' && u <= '9') || ((u | 0x20) >= 'a' && (u | 0x20) <= 'z'))) ||
                               (u >= 0x2000 && u <= 0x206F) || u == 0x060C || u == 0x061B || u == 0x061F ||
                               u == 0x06D4 || u == 0x05BE || u == 0x05C3 || u == 0xFFFD;
            if (!punct) to += u;
        }
    };
    for (char32_t c : text) add(a, c);
    if (a.empty()) return false;
    std::sort(a.begin(), a.end());
    auto take = [&](const TextSink::Glyph& g) {
        for (uint8_t m = 0; m < g.nu; ++m) add(b, uni[g.u + m]);
    };
    for (; k < gl.size() && !(gl[k].flags & kTextActual) && b.size() < a.size(); ++k) take(gl[k]);
    std::sort(b.begin(), b.end());
    if (a == b) return true;
    b.clear();
    for (size_t i = before.size(); i-- > 0 && b.size() < a.size();) take(before[i]);
    std::sort(b.begin(), b.end());
    return a == b;
}

// ActualText: each span's text takes the place of the glyphs drawn in it (the covered glyphs that follow its
// entry), spread along their extent in the direction of the first one's baseline: in reading order, so right to
// left for text that starts right to left. A span without glyphs sits at the end of the glyph before it (else at
// the start of the one after); an empty span only hides its glyphs. Pieces of at most 12 code points, as glyphs
// map to.
void actualText(std::vector<TextSink::Glyph>& gl, std::vector<char32_t>& uni) {
    constexpr uint8_t kBoth = kTextActual | kTextCovered;
    std::vector<TextSink::Glyph> out;
    out.reserve(gl.size());
    std::u32string text;
    for (size_t i = 0; i < gl.size();) {
        if ((gl[i].flags & kBoth) != kTextActual) {
            if (!(gl[i].flags & kBoth)) out.push_back(gl[i]);  // covered or loose continuation: not read
            ++i;
            continue;
        }
        text.assign(uni.begin() + gl[i].u, uni.begin() + gl[i].u + gl[i].nu);
        size_t j = i + 1;
        for (; j < gl.size() && (gl[j].flags & kBoth) == kBoth; ++j)
            text.append(uni.begin() + gl[j].u, uni.begin() + gl[j].u + gl[j].nu);
        size_t k = j;
        while (k < gl.size() && (gl[k].flags & kBoth) == kTextCovered) ++k;
        TextSink::Glyph f;
        if (k > j) {
            f = gl[j];
            const float* p = f.q.p;
            double ux = p[2] - p[0], uy = p[3] - p[1];
            const double len = std::hypot(ux, uy);
            if (len > 1e-9) ux /= len, uy /= len;
            else ux = 1, uy = 0;
            double lo = 0, hi = len;
            for (size_t m = j; m < k; ++m)
                for (int c = 0; c < 4; ++c) {
                    const double s = (gl[m].q.p[2 * c] - p[0]) * ux + (gl[m].q.p[2 * c + 1] - p[1]) * uy;
                    lo = std::min(lo, s);
                    hi = std::max(hi, s);
                }
            const double upx = p[6] - p[0], upy = p[7] - p[1], x0 = p[0], y0 = p[1];
            f.q.p[0] = float(x0 + ux * lo), f.q.p[1] = float(y0 + uy * lo);
            f.q.p[2] = float(x0 + ux * hi), f.q.p[3] = float(y0 + uy * hi);
            f.q.p[4] = float(f.q.p[2] + upx), f.q.p[5] = float(f.q.p[3] + upy);
            f.q.p[6] = float(f.q.p[0] + upx), f.q.p[7] = float(f.q.p[1] + upy);
        } else if (misplaced(gl, out, uni, k, text)) {  // the span's own glyphs follow it, outside it
            i = k;
            continue;
        } else if (!out.empty() || k < gl.size()) {
            const bool after = !out.empty();
            f = after ? out.back() : gl[k];
            const float* p = f.q.p;
            const int a = after ? 1 : 0, b = after ? 2 : 3;  // the edge it sits on: end, else start
            const float e[4] = {p[2 * a], p[2 * a + 1], p[2 * b], p[2 * b + 1]};
            f.q = Quad{{e[0], e[1], e[0], e[1], e[2], e[3], e[2], e[3]}};
        } else {
            i = k;
            continue;
        }
        f.flags &= uint8_t(~kBoth);
        f.mcid = gl[i].mcid;
        const size_t n = text.size();
        bool rtl = false;
        for (char32_t c : text) {  // the first letter: ASCII digits, spaces and punctuation are neutral
            if (c < 0xC0 && !((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) continue;
            rtl = rtlChar(c);
            break;
        }
        for (size_t at = 0; at < n; at += 12) {
            const size_t len = std::min<size_t>(12, n - at);
            TextSink::Glyph g = f;
            double t0 = double(at) / double(n), t1 = double(at + len) / double(n);
            if (rtl) std::swap(t0, t1), t0 = 1 - t0, t1 = 1 - t1;
            g.q = lerpQuad(f.q, t0, t1);
            g.u = uint32_t(uni.size());
            g.nu = uint8_t(len);
            uni.insert(uni.end(), text.begin() + long(at), text.begin() + long(at + len));
            out.push_back(g);
        }
        i = k;
    }
    gl.swap(out);
}

}  // namespace

TextPage::TextPage(const TextSink& sink, const std::vector<uint8_t>* hidden) {
    std::vector<TextSink::Glyph> gl;
    std::vector<char32_t> uni;
    sink.flatten(gl, uni, hidden);
    fonts_ = sink.fonts();
    for (const auto& x : gl)
        if (x.flags & (kTextActual | kTextCovered)) {
            actualText(gl, uni);
            break;
        }

    // Expand glyphs to characters: multi-code-point mappings and ligatures share the glyph's quad (split along
    // it left to right; a right-to-left glyph's characters each take the whole quad). Presentation forms
    // become the letters they show.
    struct G {
        char32_t u;
        Quad q;
        float size;
        uint8_t flags;
        uint16_t font;
        int32_t mcid;
        uint32_t glyph;
    };
    std::vector<G> g;
    g.reserve(gl.size());
    bool anyRtl = false;
    for (size_t gi = 0; gi < gl.size(); ++gi) {
        const auto& x = gl[gi];
        char32_t buf[48];
        int n = 0;
        for (int k = 0; k < x.nu && n < 12; ++k) {
            char32_t c = uni[x.u + size_t(k)];
            int l = ligature(c, buf + n);
            if (!l) l = presentationForm(c, buf + n, 32);
            n += l ? l : (buf[n] = c, 1);
        }
        if (!n) buf[n++] = 0xFFFD;
        for (int k = 0; k < n; ++k)
            if (buf[k] == '\t') buf[k] = ' ';  // a drawn tab is a space; the other control characters are dropped
        int kept = 0;
        bool rtl = false;
        for (int k = 0; k < n; ++k) {
            if (buf[k] < 0x20 || buf[k] == 0x7F) continue;
            if (!kept) rtl = rtlChar(buf[k]);
            ++kept;
        }
        if (!kept) continue;  // control characters only
        anyRtl = anyRtl || rtl;
        int i = 0;
        for (int k = 0; k < n; ++k) {
            if (buf[k] < 0x20 || buf[k] == 0x7F) continue;
            g.push_back({buf[k], kept > 1 && !rtl ? lerpQuad(x.q, double(i) / kept, double(i + 1) / kept) : x.q, x.size,
                         x.flags, x.font, x.mcid, uint32_t(gi)});
            anyRtl = anyRtl || rtlChar(buf[k]);
            ++i;
        }
    }

    // Lines: glyphs in content order continue a line while they stay on its baseline and move forward; in a
    // line with right-to-left text they may also move backwards.
    struct L {
        size_t a, b;  // [a, b) in chars_
        V2 dir;
        double h;
        double lo, hi;  // extent along dir from the first glyph's origin
        V2 o;
        bool rtl;       // holds right-to-left characters
    };
    std::vector<L> ls;
    std::vector<uint32_t> gid;  // per char of chars_, on pages with right-to-left text: its glyph
    chars_.reserve(g.size() + g.size() / 4);
    size_t lastReal = SIZE_MAX;
    // Word spaces: a gap wider than kSpace of the letter size; narrower ones down to kMaybe are spaces only on a
    // line whose gaps fall in two clear groups (tight text, as some OCR layers set it).
    constexpr double kSpace = 0.18, kMaybe = 0.08;
    struct Gap {
        uint32_t line;
        float ratio;
        size_t space;  // the provisional space inserted for it, else SIZE_MAX
        char32_t before;
    };
    std::vector<Gap> gaps;
    for (const G& c : g) {
        V2 dir = direction(c.q);
        V2 bl = corner(c.q, 0);
        double h = std::max<double>(c.size, std::hypot(c.q.p[6] - c.q.p[0], c.q.p[7] - c.q.p[1]));
        if (h <= 0) h = 1;
        const bool rtl = anyRtl && rtlChar(c.u);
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
                    if (!isSpace(c.u) && !isSpace(p.u)) {
                        space = along > (spaceMayFall(p.u, c.u) ? kMaybe : kSpace) * sz;
                        gaps.push_back({uint32_t(ls.size() - 1), float(along / sz),
                                        space && along <= kSpace * sz ? chars_.size() : SIZE_MAX, p.u});
                    }
                } else if (perp < 0.5 * H && (l.rtl || rtl)) {
                    double lo, hi;
                    extent(c.q, l.o, l.dir, lo, hi);
                    cont = hi > l.lo - 30 * H && lo < l.hi + 30 * H;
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
                if (anyRtl) gid.push_back(UINT32_MAX);
            }
        } else {
            if (!ls.empty()) ls.back().b = chars_.size();
            ls.push_back({chars_.size(), chars_.size(), dir, h, 0, 0, bl, false});
        }
        L& l = ls.back();
        l.h = std::max(l.h, h);
        l.rtl = l.rtl || rtl;
        for (int k = 0; k < 4; ++k) {
            double t = dot(l.dir, sub(corner(c.q, k), l.o));
            l.lo = std::min(l.lo, t);
            l.hi = std::max(l.hi, t);
        }
        lastReal = chars_.size();
        chars_.push_back({c.u, c.q, c.size, uint32_t(ls.size() - 1), c.flags, c.font, c.mcid});
        if (anyRtl) gid.push_back(c.glyph);
    }
    if (!ls.empty()) ls.back().b = chars_.size();
    // Per line: keep the narrow spaces only where the gaps split into letters and words.
    if (std::any_of(gaps.begin(), gaps.end(), [](const Gap& x) { return x.space != SIZE_MAX; })) {
        std::vector<double> limit(ls.size(), kSpace);
        std::vector<float> r;
        for (size_t i = 0; i < gaps.size();) {
            size_t j = i;
            r.clear();
            while (j < gaps.size() && gaps[j].line == gaps[i].line) r.push_back(gaps[j++].ratio);
            std::sort(r.begin(), r.end());
            // The widest step between two gaps, from tight letters to a word space no narrower than kWord; the
            // spaces this gives are no narrower than most of the line's wide ones.
            constexpr float kWord = 0.12f;
            const size_t wide = size_t(std::upper_bound(r.begin(), r.end(), float(kSpace)) - r.begin());
            size_t best = 0;
            float step = 0;
            for (size_t k = 1; k < wide; ++k)
                if (r[k] >= kWord && r[k] - r[k - 1] > step) step = r[k] - r[k - 1], best = k;
            const size_t narrow = wide - best, words = r.size() - best;
            if (best >= 3 && r.size() >= 8 && narrow >= 2 && words <= r.size() / 2 && step >= 0.08f &&
                r[best - 1] <= 0.35f * r[best] && (wide == r.size() || r[best] >= 0.6f * r[wide + (r.size() - wide) / 2])) {
                // Not always after the same letter: a font drawn wider than its widths say (a substitute).
                std::map<char32_t, size_t> after;
                size_t most = 0;
                for (size_t k = i; k < j; ++k)
                    if (gaps[k].ratio >= r[best] && gaps[k].ratio <= kSpace) most = std::max(most, ++after[gaps[k].before]);
                if (2 * most <= narrow) limit[gaps[i].line] = 0.5 * (r[best - 1] + r[best]);
            }
            i = j;
        }
        std::vector<char> drop(chars_.size(), 0);
        bool any = false;
        for (const Gap& x : gaps)
            if (x.space != SIZE_MAX && x.ratio <= limit[x.line]) drop[x.space] = 1, any = true;
        if (any) {
            std::vector<size_t> to(chars_.size() + 1);
            size_t n = 0;
            for (size_t i = 0; i < chars_.size(); ++i) {
                to[i] = n;
                if (!drop[i]) {
                    if (n != i) {
                        chars_[n] = chars_[i];
                        if (anyRtl) gid[n] = gid[i];
                    }
                    ++n;
                }
            }
            to[chars_.size()] = n;
            chars_.resize(n);
            if (anyRtl) gid.resize(n);
            for (L& l : ls) l.a = to[l.a], l.b = to[l.b];
        }
    }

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

    // Lines in order: as drawn, but on a page that is mostly right-to-left, blocks in reading order (bands from
    // the top, columns from the right).
    std::vector<uint32_t> lineOrder(ls.size());
    for (uint32_t i = 0; i < lineOrder.size(); ++i) lineOrder[i] = i;
    if (anyRtl) {
        std::vector<int64_t> strong(blocks_, 0);  // right-to-left minus left-to-right strong characters
        int64_t page = 0;
        size_t longest = 0;
        for (size_t i = 0; i < ls.size(); ++i) {
            for (size_t k = ls[i].a; k < ls[i].b; ++k) {
                const Bidi b = bidiClass(chars_[k].u);
                const int d = b == Bidi::L ? -1 : b == Bidi::R || b == Bidi::AL ? 1 : 0;
                strong[block[i]] += d;
                page += d;
            }
            if (ls[i].b - ls[i].a > ls[longest].b - ls[longest].a) longest = i;
        }
        blockRtl_.assign(blocks_, 0);
        for (uint32_t b = 0; b < blocks_; ++b) blockRtl_[b] = strong[b] > 0;
        if (page > 0 && blocks_ > 1 && blocks_ <= 1024) {
            const V2 d = ls[longest].dir;
            std::vector<std::array<double, 4>> box(blocks_, {DBL_MAX, -DBL_MAX, DBL_MAX, -DBL_MAX});
            for (size_t i = 0; i < ls.size(); ++i)
                for (size_t k = ls[i].a; k < ls[i].b; ++k)
                    for (int q = 0; q < 4; ++q) {
                        const V2 p = corner(chars_[k].q, q);
                        const double u = dot(d, p), v = -cross(d, p);
                        auto& x = box[block[i]];
                        x[0] = std::min(x[0], u), x[1] = std::max(x[1], u), x[2] = std::min(x[2], v), x[3] = std::max(x[3], v);
                    }
            std::vector<uint32_t> ids(blocks_), order;
            for (uint32_t b = 0; b < blocks_; ++b) ids[b] = b;
            cutBlocks(std::move(ids), box, 0, order);
            std::vector<uint32_t> rank(blocks_);
            for (uint32_t k = 0; k < order.size(); ++k) rank[order[k]] = k;
            std::stable_sort(lineOrder.begin(), lineOrder.end(), [&](uint32_t a, uint32_t b) { return rank[block[a]] < rank[block[b]]; });
            std::vector<uint8_t> dirs(blocks_);
            for (uint32_t b = 0; b < blocks_; ++b) dirs[rank[b]] = blockRtl_[b];
            blockRtl_ = std::move(dirs);
            for (auto& b : block) b = rank[b];
        }
    }

    // Final order: chars per line, with synthetic breaks between lines (two between blocks). Lines with
    // right-to-left text are put in logical order.
    std::vector<Char> out;
    out.reserve(chars_.size() + 2 * ls.size());
    lines_.reserve(ls.size());
    for (size_t oi = 0; oi < ls.size(); ++oi) {
        const size_t i = lineOrder[oi];
        uint32_t li = uint32_t(lines_.size());
        lines_.push_back({uint32_t(out.size()), uint32_t(ls[i].b - ls[i].a), block[i]});
        bool rtlPara = false;
        if (ls[i].rtl) {
            const size_t at = out.size();
            const int para = bidiLine(chars_.data() + ls[i].a, gid.data() + ls[i].a, ls[i].b - ls[i].a, ls[i].o, ls[i].dir,
                                      blockRtl(block[i]) ? 1 : 0, out);
            for (size_t k = at; k < out.size(); ++k) out[k].line = li;
            rtlPara = para != 0;
            lines_.back().count = uint32_t(out.size() - at);
            lines_.back().flags = uint8_t(kLineBidi | (rtlPara ? kLineRtl : 0));
        } else {
            for (size_t k = ls[i].a; k < ls[i].b; ++k) {
                out.push_back(chars_[k]);
                out.back().line = li;
            }
            if (blockRtl(block[i])) lines_.back().flags = kLineRtl;
        }
        if (oi + 1 < ls.size()) {
            V2 end = corner(out.back().q, rtlPara ? 0 : 1);
            out.push_back({U'\n', pointQuad(end), 0, li, kTextSynthetic, 0, -1});
            if (block[lineOrder[oi + 1]] != block[i]) out.push_back({U'\n', pointQuad(end), 0, li, kTextSynthetic, 0, -1});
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
        if (line < lines_.size() && (lines_[line].flags & kLineBidi)) {
            // Chars in logical order: the range may cover several pieces of the line, each given a quad.
            size_t j = i;
            while (j < end && chars_[j].line == line && !(chars_[j].u == U'\n' && (chars_[j].flags & kTextSynthetic))) ++j;
            const Line& ln = lines_[line];
            const V2 o = corner(chars_[ln.first].q, 0), dir = direction(chars_[ln.first].q), nrm{-dir.y, dir.x};
            std::vector<std::pair<double, uint32_t>> vis;
            vis.reserve(ln.count);
            for (uint32_t k = ln.first; k < ln.first + ln.count; ++k) {
                double lo, hi;
                extent(chars_[k].q, o, dir, lo, hi);
                vis.push_back({(lo + hi) / 2, k});
            }
            std::stable_sort(vis.begin(), vis.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (size_t v = 0; v < vis.size();) {
                if (vis[v].second < i || vis[v].second >= j) {
                    ++v;
                    continue;
                }
                double a0 = DBL_MAX, a1 = -DBL_MAX, n0 = DBL_MAX, n1 = -DBL_MAX;
                for (; v < vis.size() && vis[v].second >= i && vis[v].second < j; ++v)
                    for (int k = 0; k < 4; ++k) {
                        V2 d = sub(corner(chars_[vis[v].second].q, k), o);
                        a0 = std::min(a0, dot(d, dir)), a1 = std::max(a1, dot(d, dir));
                        n0 = std::min(n0, dot(d, nrm)), n1 = std::max(n1, dot(d, nrm));
                    }
                Quad q;
                const double ax[4] = {a0, a1, a1, a0}, nx[4] = {n0, n0, n1, n1};
                for (int k = 0; k < 4; ++k) {
                    q.p[2 * k] = float(o.x + dir.x * ax[k] + nrm.x * nx[k]);
                    q.p[2 * k + 1] = float(o.y + dir.y * ax[k] + nrm.y * nx[k]);
                }
                out.push_back(q);
            }
            i = j;
            continue;
        }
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
        if (c == 0xAD || c == 0x640) continue;
        if (isSpace(c)) {
            if (!q.empty() && q.back() != ' ') q.push_back(' ');
            continue;
        }
        char32_t l[32];
        int n = ligature(c, l);
        if (!n) n = presentationForm(c, l, 32);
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
        if (c == 0xAD || c == 0x640) continue;  // soft hyphen, Arabic tatweel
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
    // The first match in a normalised text at or after 'start': its first and last characters' indices.
    auto first = [&](const std::u32string& text, const std::vector<uint32_t>& at, size_t& a, size_t& b) {
        size_t k = size_t(std::lower_bound(at.begin(), at.end(), uint32_t(std::min<size_t>(start, UINT32_MAX))) - at.begin());
        while (k < text.size()) {
            const size_t f = text.find(q, k);
            if (f == std::u32string::npos) return false;
            const size_t e = f + q.size();
            if (!o.wholeWord || ((f == 0 || !isWordChar(text[f - 1])) && (e >= text.size() || !isWordChar(text[e])))) {
                a = at[f];
                b = at[e - 1];
                return true;
            }
            k = f + 1;
        }
        return false;
    };
    size_t a = 0, b = 0;
    bool found = first(t, map, a, b);
    // Letter-spaced words ("A N E X O": three or more one-letter words in a row on a line) also match without
    // their spaces.
    auto single = [&](size_t i) {
        return i < t.size() && isWordChar(t[i]) && (i == 0 || !isWordChar(t[i - 1])) &&
               (i + 1 == t.size() || !isWordChar(t[i + 1]));
    };
    std::u32string joined;
    std::vector<uint32_t> joinedMap;
    bool any = false;
    for (size_t i = 0; i < t.size();) {
        size_t letters = 0, j = i;
        while (single(j)) {
            ++letters;
            if (j + 2 < t.size() && t[j + 1] == ' ' && single(j + 2) && chars_[map[j]].line == chars_[map[j + 2]].line) j += 2;
            else break;
        }
        if (letters >= 3) {
            if (!any) {
                joined.assign(t.begin(), t.begin() + ptrdiff_t(i));
                joinedMap.assign(map.begin(), map.begin() + ptrdiff_t(i));
                any = true;
            }
            for (size_t m = i; m <= j; m += 2) {
                joined.push_back(t[m]);
                joinedMap.push_back(map[m]);
            }
            i = j + 1;
            continue;
        }
        if (any) {
            joined.push_back(t[i]);
            joinedMap.push_back(map[i]);
        }
        ++i;
    }
    size_t ja = 0, jb = 0;
    if (any && first(joined, joinedMap, ja, jb) && (!found || ja < a || (ja == a && jb < b))) {
        a = ja;
        b = jb;
        found = true;
    }
    if (!found) return false;
    matchFrom = a;
    matchCount = b - a + 1;
    return true;
}

}  // namespace leyenda
