// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "text/layout.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>

#include "font/font.h"

namespace lamina {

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

Layout::Layout(const TextPage& tp, const double box[4], int rotate) : tp_(tp), rotate_(((rotate % 360) + 360) % 360) {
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
            for (size_t k = li[i].text.size(); k-- > 0;)
                if (!spaceChar(li[i].text[k])) {
                    li[i].last = li[i].text[k];
                    break;
                }
        }
    }
    // The right edge of each TextPage block, to tell a paragraph's short last line.
    std::vector<double> blockEnd(tp.blockCount() + 1, -1e30);
    for (size_t i = 0; i < lines.size(); ++i)
        if (lines[i].block < blockEnd.size()) blockEnd[lines[i].block] = std::max(blockEnd[lines[i].block], li[i].end);

    // Units: a TextPage block split where a list item starts, the size changes, boldness changes, a list
    // item's text ends (a line not indented like its text), or a paragraph ends (a short line ending a sentence).
    size_t itemLine = SIZE_MAX;  // the first line of the list item being built
    for (size_t i = 0; i < lines.size(); ++i) {
        bool start = i == 0 || lines[i].block != lines[i - 1].block;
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
    for (LayoutBlock& b : blocks_)
        if (b.kind == LayoutBlock::Heading) {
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
    for (size_t i = 0; i < blocks_.size(); ++i) {
        const LayoutBlock& b = blocks_[i];
        if (!headersAndFooters && (b.kind == LayoutBlock::Header || b.kind == LayoutBlock::Footer)) continue;
        const std::string t = blockMarkdown(i);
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

std::string Layout::json(int pageIndex) const {
    static const char* const kKinds[] = {"paragraph", "heading", "list_item", "caption", "header", "footer"};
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
        out += ",\"first\":" + std::to_string(b.first) + ",\"count\":" + std::to_string(b.count);
        out += ",\"bbox\":[" + num(b.bbox[0]) + ',' + num(b.bbox[1]) + ',' + num(b.bbox[2]) + ',' + num(b.bbox[3]) + ']';
        out += ",\"font_size\":" + num(b.size);
        if (b.bold) out += ",\"bold\":true";
        if (b.italic) out += ",\"italic\":true";
        out += ",\"text\":";
        appendJson(out, text(b.first, b.count));
        out += '}';
    }
    out += "]}";
    return out;
}

}  // namespace lamina
