// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "text/layout.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>

#include "font/font.h"

namespace leyenda {

namespace {

bool spaceChar(char32_t c) { return c == ' ' || c == '\t' || c == 0xA0 || (c >= 0x2000 && c <= 0x200A) || c == 0x3000; }

bool bullet(char32_t c) {
    switch (c) {
        case 0x2022: case 0x25E6: case 0x25AA: case 0x25AB: case 0x25A0: case 0x25A1: case 0x25CF: case 0x25CB:
        case 0x2023: case 0x2043: case 0x2013: case 0x2014: case '-': case '*': case 0x00B7: case 0x2713:
        case 0x27A2: case 0x25BA: case 0x25B8: case 0xF0B7: case 0xF0A7: case 0x2219: case 0x29BF:
            return true;
        default: return false;
    }
}

bool digit(char32_t c) { return c >= '0' && c <= '9'; }
bool letter(char32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool lower(char32_t c) { return (c >= 'a' && c <= 'z') || (c >= 0xDF && c <= 0xFF && c != 0xF7); }
bool roman(char32_t c) {
    return c == 'i' || c == 'v' || c == 'x' || c == 'l' || c == 'c' || c == 'I' || c == 'V' || c == 'X' || c == 'L' ||
           c == 'C';
}

// The length of a list marker at the start of s ("•", "1.", "a)", "(iv)", …) including the space after it;
// 0 when there is none.
size_t listMarker(const std::u32string& s) {
    size_t i = 0;
    while (i < s.size() && spaceChar(s[i])) ++i;
    if (i >= s.size()) return 0;
    auto spaceAfter = [&](size_t j) -> size_t {
        if (j < s.size() && spaceChar(s[j])) {
            while (j < s.size() && spaceChar(s[j])) ++j;
            return j < s.size() ? j : 0;
        }
        return 0;
    };
    if (bullet(s[i])) return spaceAfter(i + 1);
    size_t j = i;
    const bool paren = s[j] == '(';
    if (paren) ++j;
    const size_t start = j;
    if (j < s.size() && digit(s[j])) {
        while (j < s.size() && digit(s[j]) && j - start < 3) ++j;
    } else if (j < s.size() && roman(s[j])) {
        while (j < s.size() && roman(s[j]) && j - start < 5) ++j;
    } else if (j < s.size() && letter(s[j])) {
        ++j;
    }
    if (j == start || j >= s.size()) return 0;
    if (paren ? s[j] != ')' : (s[j] != '.' && s[j] != ')')) return 0;
    return spaceAfter(j + 1);
}

bool captionStart(const std::u32string& s) {
    static const char* const kWords[] = {"figure", "fig.", "table", "tabla", "figura", "tableau", "abbildung",
                                         "tabelle", "chart", "exhibit", "listing", "plate", "diagram"};
    for (const char* w : kWords) {
        size_t i = 0;
        for (; w[i] && i < s.size(); ++i) {
            char32_t c = s[i];
            if (c >= 'A' && c <= 'Z') c += 32;
            if (c != char32_t(w[i])) break;
        }
        if (w[i]) continue;
        while (i < s.size() && spaceChar(s[i])) ++i;
        if (i < s.size() && (digit(s[i]) || roman(s[i]) || (letter(s[i]) && i + 1 < s.size() && !letter(s[i + 1]))))
            return true;
    }
    return false;
}

float quantize(float size) { return std::round(size * 2) / 2; }

void appendJson(std::string& out, const std::string& s) {
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    std::snprintf(b, sizeof b, "\\u%04x", c);
                    out += b;
                } else {
                    out += char(c);
                }
        }
    }
    out += '"';
}

std::string num(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.2f", v);
    std::string s = b;
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    if (s == "-0") s = "0";
    return s;
}

}  // namespace

Layout::Layout(const TextPage& tp, const double box[4], int rotate, const LayoutTags* tags)
    : tp_(tp), rotate_(((rotate % 360) + 360) % 360) {
    for (int i = 0; i < 4; ++i) box_[i] = box[i];
    const auto& chars = tp.chars();
    const auto& lines = tp.lines();
    const auto& fonts = tp.fonts();
    if (lines.empty()) return;
    auto styleOf = [&](const TextPage::Char& c) { return c.font < fonts.size() ? fonts[c.font].style : uint8_t(0); };
    auto real = [&](const TextPage::Char& c) { return !(c.flags & kTextSynthetic) && !spaceChar(c.u); };

    // The body size: the most common font size by character count.
    std::map<float, size_t> hist;
    for (const auto& c : chars)
        if (real(c) && c.size > 0) hist[quantize(c.size)]++;
    size_t best = 0;
    for (auto& [s, n] : hist)
        if (n > best) best = n, body_ = s;

    // Per line: dominant size, mostly bold, its text.
    struct LineInfo {
        float size = 0;
        bool bold = false;
        std::u32string text;
        double start = 0, end = 0;  // extent along the text direction
        double textStart = 0;       // where the text after a list marker starts
        char32_t last = 0;          // the last character that is not a space
        int32_t element = -1;       // tagged: the structure element of most of its characters
    };
    if (tags && tags->empty()) tags = nullptr;
    // The structure element of most of a range's characters (at least half), or -1.
    auto elementOf = [&](uint32_t first, uint32_t count, const LayoutTag** tag) -> int32_t {
        if (tag) *tag = nullptr;
        if (!tags) return -1;
        std::map<int32_t, std::pair<size_t, const LayoutTag*>> cnt;
        size_t n = 0;
        for (uint32_t k = first; k < first + count && k < chars.size(); ++k) {
            const auto& c = chars[k];
            if (!real(c)) continue;
            ++n;
            if (c.mcid < 0) continue;
            auto it = tags->find(c.mcid);
            if (it == tags->end() || it->second.element < 0) continue;
            auto& e = cnt[it->second.element];
            e.first++;
            e.second = &it->second;
        }
        int32_t top = -1;
        size_t m = 0;
        for (auto& [el, e] : cnt)
            if (e.first > m) m = e.first, top = el, tag ? (void)(*tag = e.second) : (void)0;
        if (m * 2 < n || top < 0) {
            if (tag) *tag = nullptr;
            return -1;
        }
        return top;
    };
    std::vector<LineInfo> li(lines.size());
    for (size_t i = 0; i < lines.size(); ++i) {
        std::map<float, size_t> h;
        size_t n = 0, nb = 0;
        for (uint32_t k = lines[i].first; k < lines[i].first + lines[i].count; ++k) {
            const auto& c = chars[k];
            li[i].text += c.u;
            if (!real(c)) continue;
            ++n;
            nb += (styleOf(c) & FontProgram::kBold) != 0;
            h[quantize(c.size)]++;
        }
        size_t m = 0;
        for (auto& [s, k] : h)
            if (k > m) m = k, li[i].size = s;
        li[i].bold = n > 0 && nb * 10 >= n * 9;
        if (lines[i].count) {
            const auto& c0 = chars[lines[i].first];
            const auto& c1 = chars[lines[i].first + lines[i].count - 1];
            double dx = c0.q.p[2] - c0.q.p[0], dy = c0.q.p[3] - c0.q.p[1];
            const double len = std::hypot(dx, dy);
            if (len > 0) dx /= len, dy /= len;
            else dx = 1, dy = 0;
            auto along = [&](float x, float y) { return x * dx + y * dy; };
            li[i].start = along(c0.q.p[0], c0.q.p[1]);
            li[i].end = along(c1.q.p[2], c1.q.p[3]);
            const size_t mk = listMarker(li[i].text);
            li[i].textStart = mk && mk < lines[i].count ? along(chars[lines[i].first + mk].q.p[0], chars[lines[i].first + mk].q.p[1])
                                                        : li[i].start;
            if ((lines[i].flags & TextPage::kLineBidi) || tp.blockRtl(lines[i].block)) {
                // Chars not in page order: the extremes, measured from the right in a right-to-left block.
                const double sg = tp.blockRtl(lines[i].block) ? -1 : 1;
                double a = 1e300, b = -1e300;
                for (uint32_t k = lines[i].first; k < lines[i].first + lines[i].count; ++k) {
                    const auto& q = chars[k].q;
                    a = std::min(a, sg * along(sg > 0 ? q.p[0] : q.p[2], sg > 0 ? q.p[1] : q.p[3]));
                    b = std::max(b, sg * along(sg > 0 ? q.p[2] : q.p[0], sg > 0 ? q.p[3] : q.p[1]));
                }
                li[i].start = a;
                li[i].end = b;
                const auto& mq = chars[lines[i].first + (mk && mk < lines[i].count ? mk : 0)].q;
                li[i].textStart = mk && mk < lines[i].count ? sg * along(sg > 0 ? mq.p[0] : mq.p[2], sg > 0 ? mq.p[1] : mq.p[3])
                                                            : li[i].start;
            }
            for (size_t k = li[i].text.size(); k-- > 0;)
                if (!spaceChar(li[i].text[k])) {
                    li[i].last = li[i].text[k];
                    break;
                }
        }
        li[i].element = elementOf(lines[i].first, lines[i].count, nullptr);
    }
    // The right edge of each TextPage block, to tell a paragraph's short last line.
    std::vector<double> blockEnd(tp.blockCount() + 1, -1e30);
    for (size_t i = 0; i < lines.size(); ++i)
        if (lines[i].block < blockEnd.size()) blockEnd[lines[i].block] = std::max(blockEnd[lines[i].block], li[i].end);

    // The displayed frame: u to the right, v down from the top, in page units.
    const double fx0 = std::min(box_[0], box_[2]), fy0 = std::min(box_[1], box_[3]);
    const double fx1 = std::max(box_[0], box_[2]), fy1 = std::max(box_[1], box_[3]);
    auto vis = [&](double x, double y, double& u, double& v) {
        switch (rotate_) {
            case 90: u = y - fy0, v = x - fx0; break;
            case 180: u = fx1 - x, v = y - fy0; break;
            case 270: u = fy1 - y, v = fx1 - x; break;
            default: u = x - fx0, v = fy1 - y; break;
        }
    };

    // Tables on untagged lines: lines cut into segments at wide gaps; segments at the same height make rows,
    // and consecutive rows whose segments line up make a table.
    struct Seg {
        uint32_t line, first, end;
        double u0, u1, v0, v1;
        int table = -1, row = -1, col = -1;
    };
    std::vector<Seg> segs;
    std::vector<std::pair<uint32_t, uint32_t>> lineSegs(lines.size(), {0, 0});
    for (size_t i = 0; i < lines.size(); ++i) {
        lineSegs[i] = {uint32_t(segs.size()), uint32_t(segs.size())};
        if (li[i].element >= 0 || !(li[i].size > 0) || li[i].size > body_ * 1.3f || !lines[i].count) continue;
        {   // only lines that run along the displayed horizontal
            const auto& c0 = chars[lines[i].first];
            double ua, va, ub, vb;
            vis(c0.q.p[0], c0.q.p[1], ua, va);
            vis(c0.q.p[2], c0.q.p[3], ub, vb);
            if (!(ub - ua > 0) || std::abs(vb - va) > 0.2 * (ub - ua)) continue;
        }
        const size_t s0 = segs.size();
        if (lines[i].flags & TextPage::kLineBidi) {
            // Chars in logical order: segments from their places on the page, each the span of chars it holds;
            // the line is one segment when those spans interleave.
            struct P {
                double u0, u1, v0, v1;
                uint32_t k;
            };
            std::vector<P> ps;
            for (uint32_t k = lines[i].first; k < lines[i].first + lines[i].count; ++k) {
                const auto& c = chars[k];
                if (!real(c)) continue;
                P p{1e300, -1e300, 1e300, -1e300, k};
                for (int q = 0; q < 4; ++q) {
                    double u, v;
                    vis(c.q.p[2 * q], c.q.p[2 * q + 1], u, v);
                    p.u0 = std::min(p.u0, u), p.u1 = std::max(p.u1, u), p.v0 = std::min(p.v0, v), p.v1 = std::max(p.v1, v);
                }
                ps.push_back(p);
            }
            std::stable_sort(ps.begin(), ps.end(), [](const P& a, const P& b) { return a.u0 < b.u0; });
            double prevU1 = 0;
            float prevSize = 0;
            for (const P& p : ps) {
                const float size = chars[p.k].size;
                const double em = std::max(1.0f, std::max(prevSize, size));
                if (segs.size() == s0 || p.u0 - prevU1 > 1.0 * em) {
                    if (segs.size() - s0 >= 64) break;
                    segs.push_back({uint32_t(i), p.k, p.k + 1, p.u0, p.u1, p.v0, p.v1});
                } else {
                    Seg& g = segs.back();
                    g.first = std::min(g.first, p.k), g.end = std::max(g.end, p.k + 1);
                    g.u0 = std::min(g.u0, p.u0), g.u1 = std::max(g.u1, p.u1);
                    g.v0 = std::min(g.v0, p.v0), g.v1 = std::max(g.v1, p.v1);
                }
                prevU1 = p.u1;
                prevSize = size;
            }
            std::sort(segs.begin() + std::ptrdiff_t(s0), segs.end(), [](const Seg& a, const Seg& b) { return a.first < b.first; });
            for (size_t k = s0 + 1; k < segs.size(); ++k)
                if (segs[k].first < segs[k - 1].end) {
                    Seg all = segs[s0];
                    for (size_t x = s0 + 1; x < segs.size(); ++x) {
                        all.first = std::min(all.first, segs[x].first), all.end = std::max(all.end, segs[x].end);
                        all.u0 = std::min(all.u0, segs[x].u0), all.u1 = std::max(all.u1, segs[x].u1);
                        all.v0 = std::min(all.v0, segs[x].v0), all.v1 = std::max(all.v1, segs[x].v1);
                    }
                    segs.resize(s0);
                    segs.push_back(all);
                    break;
                }
            lineSegs[i] = {uint32_t(s0), uint32_t(segs.size())};
            continue;
        }
        double prevU1 = 0;
        float prevSize = 0;
        for (uint32_t k = lines[i].first; k < lines[i].first + lines[i].count; ++k) {
            const auto& c = chars[k];
            if (!real(c)) continue;
            double u0 = 1e300, u1 = -1e300, v0 = 1e300, v1 = -1e300;
            for (int q = 0; q < 4; ++q) {
                double u, v;
                vis(c.q.p[2 * q], c.q.p[2 * q + 1], u, v);
                u0 = std::min(u0, u), u1 = std::max(u1, u), v0 = std::min(v0, v), v1 = std::max(v1, v);
            }
            const double em = std::max(1.0f, std::max(prevSize, c.size));
            if (segs.size() == s0 || u0 - prevU1 > 1.0 * em) {
                if (segs.size() - s0 >= 64) break;
                segs.push_back({uint32_t(i), k, k + 1, u0, u1, v0, v1});
            } else {
                Seg& g = segs.back();
                g.end = k + 1;
                g.u0 = std::min(g.u0, u0), g.u1 = std::max(g.u1, u1);
                g.v0 = std::min(g.v0, v0), g.v1 = std::max(g.v1, v1);
            }
            prevU1 = u1;
            prevSize = c.size;
        }
        lineSegs[i] = {uint32_t(s0), uint32_t(segs.size())};
    }
    std::vector<bool> lineInTable(lines.size(), false);
    if (segs.size() >= 4 && segs.size() < 200000) {
        std::vector<uint32_t> order(segs.size());
        for (uint32_t k = 0; k < order.size(); ++k) order[k] = k;
        std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            return segs[a].v0 + segs[a].v1 < segs[b].v0 + segs[b].v1;
        });
        struct Row {
            double v0, v1;
            std::vector<uint32_t> s;
        };
        std::vector<Row> rows;
        auto overlapsU = [&](const Seg& a, const Seg& b) { return a.u0 < b.u1 && b.u0 < a.u1; };
        for (uint32_t k : order) {
            const Seg& g = segs[k];
            const double vc = (g.v0 + g.v1) / 2, hh = g.v1 - g.v0;
            bool joined = false;
            if (!rows.empty()) {
                Row& r = rows.back();
                if (vc >= r.v0 - 0.1 * hh && vc <= r.v1 + 0.1 * hh && r.s.size() < 64) {
                    bool clash = false;
                    for (uint32_t o : r.s) clash = clash || overlapsU(segs[o], g);
                    if (!clash) {
                        r.s.push_back(k);
                        r.v0 = std::min(r.v0, g.v0), r.v1 = std::max(r.v1, g.v1);
                        joined = true;
                    }
                }
            }
            if (!joined) rows.push_back({g.v0, g.v1, {k}});
        }
        for (Row& r : rows) std::sort(r.s.begin(), r.s.end(), [&](uint32_t a, uint32_t b) { return segs[a].u0 < segs[b].u0; });
        size_t r = 0;
        while (r < rows.size()) {
            if (rows[r].s.size() < 2) {
                ++r;
                continue;
            }
            std::vector<std::pair<size_t, int>> chain{{r, 0}};  // row, table row
            int nrow = 1;
            size_t k = r + 1;
            auto boldRow = [&](const Row& x) {
                bool all = true;
                for (uint32_t a : x.s) all = all && li[segs[a].line].bold;
                return all;
            };
            for (; k < rows.size(); ++k) {
                const Row& prev = rows[chain.back().first];
                const Row& cur = rows[k];
                if (boldRow(cur) && !boldRow(prev)) break;  // a heading after the table, not a row
                {
                    const float a = li[segs[prev.s[0]].line].size, b = li[segs[cur.s[0]].line].size;
                    if (std::abs(a - b) > 0.15f * std::max(a, b)) break;  // nor text of another size
                }
                const double hgt = std::max(prev.v1 - prev.v0, cur.v1 - cur.v0);
                const double gap = cur.v0 - prev.v1;
                if (gap > 1.5 * hgt + 2) break;
                int aligned = 0;
                for (uint32_t a : cur.s) {
                    bool hit = false;
                    for (const auto& [ri, tr] : chain)
                        for (uint32_t b : rows[ri].s) hit = hit || overlapsU(segs[a], segs[b]);
                    aligned += hit;
                }
                if (cur.s.size() >= 2 && aligned >= 2) {
                    chain.push_back({k, nrow++});
                } else if (cur.s.size() == 1 && gap <= 0.5 * hgt + 1) {
                    // a cell's wrapped line: under exactly one segment of the row above
                    int under = 0;
                    for (uint32_t b : prev.s) under += overlapsU(segs[cur.s[0]], segs[b]);
                    if (under != 1) break;
                    chain.push_back({k, nrow - 1});
                } else {
                    break;
                }
            }
            size_t cells = 0;
            double tu0 = 1e300, tu1 = -1e300;
            for (const auto& [ri, tr] : chain)
                for (uint32_t a : rows[ri].s) ++cells, tu0 = std::min(tu0, segs[a].u0), tu1 = std::max(tu1, segs[a].u1);
            // Columns: the table's segments' horizontal extents, merged where they overlap.
            std::vector<std::pair<double, double>> iv;
            for (const auto& [ri, tr] : chain)
                for (uint32_t a : rows[ri].s) iv.push_back({segs[a].u0, segs[a].u1});
            std::sort(iv.begin(), iv.end());
            std::vector<std::pair<double, double>> cols;
            for (const auto& x : iv) {
                if (!cols.empty() && x.first < cols.back().second) cols.back().second = std::max(cols.back().second, x.second);
                else cols.push_back(x);
            }
            auto colOf = [&](const Seg& g) {
                int c = 0;
                for (size_t k2 = 0; k2 < cols.size(); ++k2)
                    if (g.u0 >= cols[k2].first) c = int(k2);
                return c;
            };
            bool ok = nrow >= 2 && cells >= 4 && cols.size() >= 2 && tables_ < 1024;
            if (ok) {  // not columns of running text: some column is narrow beside the table's width
                std::vector<std::vector<double>> w(cols.size());
                for (const auto& [ri, tr] : chain)
                    for (uint32_t a : rows[ri].s) w[size_t(colOf(segs[a]))].push_back(segs[a].u1 - segs[a].u0);
                bool narrow = false;
                for (auto& x : w) {
                    if (x.empty()) continue;
                    std::nth_element(x.begin(), x.begin() + x.size() / 2, x.end());
                    narrow = narrow || x[x.size() / 2] < 0.25 * (tu1 - tu0);
                }
                ok = narrow;
            }
            if (!ok) {
                ++r;
                continue;
            }
            const int t = tables_++;
            size_t rtl = 0;  // a right-to-left table numbers its columns from the right
            for (const auto& [ri, tr] : chain)
                for (uint32_t a : rows[ri].s) rtl += tp.blockRtl(lines[segs[a].line].block);
            for (const auto& [ri, tr] : chain)
                for (uint32_t a : rows[ri].s) {
                    Seg& g = segs[a];
                    g.table = t;
                    g.row = tr;
                    g.col = rtl * 2 > cells ? int(cols.size()) - 1 - colOf(g) : colOf(g);
                    lineInTable[g.line] = true;
                }
            r = k;
        }
    }

    // Units: a TextPage block split where a list item starts, the size changes, boldness changes, a list
    // item's text ends (a line not indented like its text), a paragraph ends (a short line ending a sentence),
    // or the structure element changes; a table line gives a unit per segment.
    size_t itemLine = SIZE_MAX;  // the first line of the list item being built
    bool afterTable = false;
    // Tagged lines holding several structure elements (cells side by side): a unit per element's run.
    auto elementRuns = [&](size_t i, std::vector<std::pair<uint32_t, uint32_t>>& runs) {
        runs.clear();
        if (!tags) return;
        int32_t cur = -2;
        for (uint32_t k = lines[i].first; k < lines[i].first + lines[i].count; ++k) {
            const auto& c = chars[k];
            if (!real(c)) continue;
            int32_t e = -1;
            if (c.mcid >= 0)
                if (auto it = tags->find(c.mcid); it != tags->end()) e = it->second.element;
            if (e != cur || runs.empty()) {
                if (runs.size() >= 64) return runs.clear();
                runs.push_back({k, k + 1});
                cur = e;
            } else {
                runs.back().second = k + 1;
            }
        }
        if (runs.size() < 2) runs.clear();
    };
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    for (size_t i = 0; i < lines.size(); ++i) {
        elementRuns(i, runs);
        if (!runs.empty()) {
            for (const auto& r : runs) {
                LayoutBlock b;
                b.firstLine = uint32_t(i);
                b.lines = 1;
                b.first = r.first;
                b.count = r.second - r.first;
                blocks_.push_back(b);
            }
            afterTable = true;
            itemLine = SIZE_MAX;
            continue;
        }
        if (lineInTable[i]) {
            for (uint32_t k = lineSegs[i].first; k < lineSegs[i].second; ++k) {
                const Seg& g = segs[k];
                LayoutBlock b;
                b.firstLine = uint32_t(i);
                b.lines = 1;
                b.first = g.first;
                b.count = g.end - g.first;
                if (g.table >= 0) {
                    b.kind = LayoutBlock::TableCell;
                    b.table = g.table, b.row = g.row, b.col = g.col;
                }
                blocks_.push_back(b);
            }
            afterTable = true;
            itemLine = SIZE_MAX;
            continue;
        }
        bool start = i == 0 || lines[i].block != lines[i - 1].block || afterTable;
        afterTable = false;
        if (!start && li[i].element != li[i - 1].element) start = true;
        if (!start) {
            const float a = li[i - 1].size, b = li[i].size;
            const double sz = std::max(1.0f, std::max(a, b));
            const double right = lines[i - 1].block < blockEnd.size() ? blockEnd[lines[i - 1].block] : li[i - 1].end;
            const char32_t e = li[i - 1].last;
            if (a > 0 && b > 0 && std::abs(a - b) > 0.15f * std::max(a, b)) start = true;
            else if (li[i].bold != li[i - 1].bold) start = true;
            else if (listMarker(li[i].text)) start = true;
            else if (itemLine != SIZE_MAX && li[i].start < li[itemLine].textStart - 0.5 * sz) start = true;
            else if ((e == '.' || e == '!' || e == '?' || e == ':') && li[i - 1].end < right - 2 * sz) start = true;
        }
        if (start) itemLine = listMarker(li[i].text) ? i : SIZE_MAX;
        if (start) {
            LayoutBlock b;
            b.firstLine = uint32_t(i);
            b.first = lines[i].first;
            blocks_.push_back(b);
        }
        LayoutBlock& b = blocks_.back();
        b.lines++;
        b.count = lines[i].first + lines[i].count - b.first;
    }

    // Properties and kinds.
    const double w = std::abs(box_[2] - box_[0]), h = std::abs(box_[3] - box_[1]);
    const double bx0 = std::min(box_[0], box_[2]), by0 = std::min(box_[1], box_[3]);
    auto fromTop = [&](double x, double y) {  // 0 at the displayed top edge, 1 at the bottom
        switch (rotate_) {
            case 90: return w > 0 ? (x - bx0) / w : 0.5;
            case 180: return h > 0 ? (y - by0) / h : 0.5;
            case 270: return w > 0 ? 1 - (x - bx0) / w : 0.5;
            default: return h > 0 ? 1 - (y - by0) / h : 0.5;
        }
    };
    std::vector<float> headingKeys;
    std::map<int32_t, int> tagTables;  // table element -> the page's table, after the detected ones
    for (LayoutBlock& b : blocks_) {
        std::map<float, size_t> hs;
        size_t n = 0, nb = 0, ni = 0;
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
        std::u32string text;
        for (uint32_t k = b.first; k < b.first + b.count; ++k) {
            const auto& c = chars[k];
            if (c.u == '\n' && (c.flags & kTextSynthetic)) continue;
            text += c.u;
            if (!real(c)) continue;
            ++n;
            nb += (styleOf(c) & FontProgram::kBold) != 0;
            ni += (styleOf(c) & FontProgram::kItalic) != 0;
            hs[quantize(c.size)]++;
            for (int q = 0; q < 4; ++q) {
                x0 = std::min(x0, c.q.p[2 * q]), x1 = std::max(x1, c.q.p[2 * q]);
                y0 = std::min(y0, c.q.p[2 * q + 1]), y1 = std::max(y1, c.q.p[2 * q + 1]);
            }
        }
        size_t m = 0;
        for (auto& [s, k] : hs)
            if (k > m) m = k, b.size = s;
        size_t rtlLines = 0;
        for (uint32_t k = b.firstLine; k < b.firstLine + b.lines && k < lines.size(); ++k)
            rtlLines += (lines[k].flags & TextPage::kLineRtl) != 0;
        b.rtl = rtlLines * 2 > b.lines;
        b.bold = n > 0 && nb * 10 >= n * 6;
        b.italic = n > 0 && ni * 10 >= n * 6;
        if (n) b.bbox[0] = x0, b.bbox[1] = y0, b.bbox[2] = x1, b.bbox[3] = y1;
        if (!n) continue;

        double t0 = 1, t1 = 0;
        for (int q = 0; q < 4; ++q) {
            const double t = fromTop(q & 1 ? x1 : x0, q & 2 ? y1 : y0);
            t0 = std::min(t0, t), t1 = std::max(t1, t);
        }
        const bool small = b.lines <= 2 && n <= 150 && b.size <= body_ * 1.3f;
        bool numeric = true;
        for (char32_t c : text) numeric = numeric && (digit(c) || spaceChar(c) || c == '-' || c == '/' || c == '.');
        const char32_t last = text.empty() ? 0 : text.back();
        const LayoutTag* tag = nullptr;
        b.element = elementOf(b.first, b.count, &tag);
        if (tag && tag->kind >= 0) {  // the structure says what it is
            b.kind = LayoutBlock::Kind(tag->kind);
            if (b.kind == LayoutBlock::Heading) {
                b.level = std::clamp(int(tag->level), 0, 6);
                if (!b.level) headingKeys.push_back(b.size + (b.bold ? 0.25f : 0));
            } else if (b.kind == LayoutBlock::TableCell) {
                auto it = tagTables.emplace(tag->table, int(tagTables.size())).first;
                b.table = tables_ + it->second;
                b.row = tag->row, b.col = tag->col;
            }
            continue;
        }
        if (b.kind == LayoutBlock::TableCell) continue;
        if (small && t1 <= 0.08) {
            b.kind = LayoutBlock::Header;
        } else if (small && t0 >= 0.92) {
            b.kind = LayoutBlock::Footer;
        } else if (b.lines <= 4 && captionStart(text)) {
            b.kind = LayoutBlock::Caption;
        } else if (!numeric && b.lines <= 3 && n <= 200 &&
                   (b.size >= body_ * 1.18f ||
                    (b.bold && b.size >= body_ * 0.95f && n <= 120 && last != '.' && last != ',' && last != ';'))) {
            b.kind = LayoutBlock::Heading;
            headingKeys.push_back(b.size + (b.bold ? 0.25f : 0));
        } else if (listMarker(text)) {
            b.kind = LayoutBlock::ListItem;
        }
    }
    // Heading levels: by size (bold ranking above regular at the same size).
    std::sort(headingKeys.begin(), headingKeys.end(), std::greater<float>());
    headingKeys.erase(std::unique(headingKeys.begin(), headingKeys.end()), headingKeys.end());
    tables_ += int(tagTables.size());
    for (LayoutBlock& b : blocks_)
        if (b.kind == LayoutBlock::Heading && b.level == 0) {
            const float key = b.size + (b.bold ? 0.25f : 0);
            const auto it = std::find(headingKeys.begin(), headingKeys.end(), key);
            b.level = std::min(6, int(it - headingKeys.begin()) + 1);
        }
}

std::string Layout::text(uint32_t first, uint32_t count) const {
    std::u32string out;
    const auto& chars = tp_.chars();
    const uint32_t end = std::min<uint32_t>(first + count, uint32_t(chars.size()));
    for (uint32_t k = first; k < end; ++k) {
        const auto& c = chars[k];
        if (c.u == '\n' && (c.flags & kTextSynthetic)) {
            // A word broken at the end of the line: "infor-" + "mation".
            const size_t n = out.size();
            if (n >= 2 && (out[n - 1] == '-' || out[n - 1] == 0xAD) && (letter(out[n - 2]) || lower(out[n - 2])) &&
                k + 1 < end && lower(chars[k + 1].u)) {
                out.pop_back();
            } else if (n && !spaceChar(out[n - 1])) {
                out += ' ';
            }
            continue;
        }
        if (c.u == 0xAD) continue;
        out += c.u;
    }
    while (!out.empty() && spaceChar(out.back())) out.pop_back();
    size_t lead = 0;
    while (lead < out.size() && spaceChar(out[lead])) ++lead;
    out.erase(0, lead);
    std::string s;
    for (char32_t c : out) appendUtf8(s, c);
    return s;
}

std::string Layout::styled(uint32_t first, uint32_t count, bool blockBold, bool blockItalic) const {
    // Bold and italic runs inside a block that is not all bold (or italic) are marked; Markdown's own
    // characters are escaped.
    const auto& chars = tp_.chars();
    const auto& fonts = tp_.fonts();
    std::string out, spaces;
    bool b = false, it = false;
    auto close = [&] {
        if (it) out += '*';
        if (b) out += "**";
        b = it = false;
    };
    const uint32_t end = std::min<uint32_t>(first + count, uint32_t(chars.size()));
    std::u32string joined;
    std::vector<uint8_t> style;
    for (uint32_t k = first; k < end; ++k) {
        const auto& c = chars[k];
        if (c.u == '\n' && (c.flags & kTextSynthetic)) {
            const size_t n = joined.size();
            if (n >= 2 && (joined[n - 1] == '-' || joined[n - 1] == 0xAD) && (letter(joined[n - 2]) || lower(joined[n - 2])) &&
                k + 1 < end && lower(chars[k + 1].u)) {
                joined.pop_back();
                style.pop_back();
            } else if (n && !spaceChar(joined[n - 1])) {
                joined += ' ';
                style.push_back(0);
            }
            continue;
        }
        if (c.u == 0xAD) continue;
        joined += c.u;
        style.push_back(c.font < fonts.size() ? fonts[c.font].style : 0);
    }
    for (size_t i = 0; i < joined.size(); ++i) {
        const char32_t c = joined[i];
        if (spaceChar(c)) {
            if (!out.empty()) spaces += ' ';  // leading spaces are dropped, trailing ones never written
            continue;
        }
        const bool wb = !blockBold && (style[i] & FontProgram::kBold);
        const bool wi = !blockItalic && (style[i] & FontProgram::kItalic);
        if (wb != b || wi != it) {
            close();
            out += spaces;
            spaces.clear();
            if (wb) out += "**";
            if (wi) out += '*';
            b = wb, it = wi;
        } else {
            out += spaces;
            spaces.clear();
        }
        if (c == '*' || c == '_' || c == '`' || c == '\\' || c == '[' || c == ']') out += '\\';
        appendUtf8(out, c);
    }
    close();
    return out;
}

std::string Layout::markdown(bool headersAndFooters) const {
    std::string out;
    std::vector<bool> done(size_t(tables_), false);
    for (size_t i = 0; i < blocks_.size(); ++i) {
        const LayoutBlock& b = blocks_[i];
        if (!headersAndFooters && (b.kind == LayoutBlock::Header || b.kind == LayoutBlock::Footer)) continue;
        if (b.kind == LayoutBlock::TableCell && b.table >= 0 && b.table < tables_) {
            if (done[size_t(b.table)]) continue;
            done[size_t(b.table)] = true;
        }
        const std::string t = b.kind == LayoutBlock::TableCell && b.table >= 0 && b.table < tables_
                                  ? table(b.table, true)
                                  : blockMarkdown(i);
        if (t.empty()) continue;
        if (!out.empty()) out += "\n\n";
        out += t;
    }
    if (!out.empty()) out += '\n';
    return out;
}

std::string Layout::blockMarkdown(size_t i) const {
    if (i >= blocks_.size()) return {};
    const LayoutBlock& b = blocks_[i];
    {
        std::string t;
        switch (b.kind) {
            case LayoutBlock::Heading:
                t = std::string(size_t(std::clamp(b.level, 1, 6)), '#') + ' ' + styled(b.first, b.count, true, true);
                break;
            case LayoutBlock::ListItem: {
                std::u32string head;
                for (uint32_t k = b.first; k < b.first + b.count && head.size() < 16; ++k) head += tp_.chars()[k].u;
                const size_t m = listMarker(head);
                size_t lead = 0;
                while (lead < head.size() && spaceChar(head[lead])) ++lead;
                const bool isBullet = lead < head.size() && bullet(head[lead]);
                if (isBullet) t = "- " + styled(b.first + uint32_t(m), b.count - uint32_t(m), b.bold, b.italic);
                else t = "- " + styled(b.first, b.count, b.bold, b.italic);
                break;
            }
            default: {
                t = styled(b.first, b.count, b.bold, b.italic);
                if (b.bold && !t.empty()) t = "**" + t + "**";
                else if (b.italic && !t.empty()) t = "*" + t + "*";
                if (!t.empty() && (t[0] == '#' || t[0] == '>' || t[0] == '-' || t[0] == '+')) t = "\\" + t;
                break;
            }
        }
        return t;
    }
}

std::string Layout::table(int index, bool markdown) const {
    int rows = 0, cols = 0;
    for (const LayoutBlock& b : blocks_)
        if (b.kind == LayoutBlock::TableCell && b.table == index && b.row >= 0 && b.col >= 0 && b.row < 4096 && b.col < 64)
            rows = std::max(rows, b.row + 1), cols = std::max(cols, b.col + 1);
    if (!rows) return {};
    std::vector<std::string> grid(size_t(rows) * size_t(cols));
    for (const LayoutBlock& b : blocks_) {
        if (b.kind != LayoutBlock::TableCell || b.table != index || b.row < 0 || b.col < 0 || b.row >= rows || b.col >= cols)
            continue;
        std::string t = markdown ? styled(b.first, b.count, b.bold, b.italic) : text(b.first, b.count);
        if (markdown) {
            if (b.bold && !t.empty()) t = "**" + t + "**";
            std::string e;
            for (char c : t) {
                if (c == '|') e += '\\';
                e += c;
            }
            t = std::move(e);
        }
        std::string& cell = grid[size_t(b.row) * size_t(cols) + size_t(b.col)];
        if (!cell.empty() && !t.empty()) cell += ' ';
        cell += t;
    }
    std::string out;
    for (int r = 0; r < rows; ++r) {
        if (r) out += '\n';
        if (markdown) out += "| ";
        for (int c = 0; c < cols; ++c) {
            if (c) out += " | ";
            out += grid[size_t(r) * size_t(cols) + size_t(c)];
        }
        if (markdown) {
            out += " |";
            if (r == 0) {
                out += "\n|";
                for (int c = 0; c < cols; ++c) out += " --- |";
            }
        }
    }
    return out;
}

std::string Layout::json(int pageIndex) const {
    static const char* const kKinds[] = {"paragraph", "heading", "list_item", "caption", "header", "footer", "table_cell"};
    const bool swap = rotate_ == 90 || rotate_ == 270;
    const double w = std::abs(box_[2] - box_[0]), h = std::abs(box_[3] - box_[1]);
    std::string out = "{\"page\":" + std::to_string(pageIndex) + ",\"width\":" + num(swap ? h : w) +
                      ",\"height\":" + num(swap ? w : h) + ",\"rotate\":" + std::to_string(rotate_) +
                      ",\"body_font_size\":" + num(body_) + ",\"blocks\":[";
    for (size_t i = 0; i < blocks_.size(); ++i) {
        const LayoutBlock& b = blocks_[i];
        if (i) out += ',';
        out += "{\"kind\":\"";
        out += kKinds[b.kind];
        out += '"';
        if (b.kind == LayoutBlock::Heading) out += ",\"level\":" + std::to_string(b.level);
        if (b.kind == LayoutBlock::TableCell)
            out += ",\"table\":" + std::to_string(b.table) + ",\"row\":" + std::to_string(b.row) + ",\"col\":" +
                   std::to_string(b.col);
        out += ",\"first\":" + std::to_string(b.first) + ",\"count\":" + std::to_string(b.count);
        out += ",\"bbox\":[" + num(b.bbox[0]) + ',' + num(b.bbox[1]) + ',' + num(b.bbox[2]) + ',' + num(b.bbox[3]) + ']';
        out += ",\"font_size\":" + num(b.size);
        if (b.bold) out += ",\"bold\":true";
        if (b.italic) out += ",\"italic\":true";
        if (b.rtl) out += ",\"rtl\":true";
        out += ",\"text\":";
        appendJson(out, text(b.first, b.count));
        out += '}';
    }
    out += "]}";
    return out;
}

}  // namespace leyenda
