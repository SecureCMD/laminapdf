// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "sign/appearance.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <vector>

#include "nav/markup.h"
#include "sign/der.h"

namespace leyenda::sign {
namespace {

std::u32string fromUtf8(std::string_view s) {
    std::u32string out;
    for (size_t i = 0; i < s.size();) {
        const uint8_t c = uint8_t(s[i]);
        int n = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
        if (n < 0 || i + size_t(n) >= s.size() + (n ? 0 : 1)) {
            out += U'�';
            ++i;
            continue;
        }
        char32_t v = n ? char32_t(c & (0x3f >> n)) : c;
        bool ok = true;
        for (int k = 1; k <= n; ++k) {
            const uint8_t d = uint8_t(s[i + size_t(k)]);
            if ((d & 0xc0) != 0x80) ok = false;
            v = v << 6 | (d & 0x3f);
        }
        out += ok ? v : U'�';
        i += ok ? size_t(n) + 1 : 1;
    }
    return out;
}

std::string num(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.3f", std::fabs(v) < 5e-4 ? 0.0 : v);
    std::string s = b;
    while (s.back() == '0') s.pop_back();
    if (s.back() == '.') s.pop_back();
    return s;
}

std::string two(int v) {
    char b[8];
    std::snprintf(b, sizeof b, "%02d", v);
    return b;
}

}  // namespace

std::string formatDate(std::string_view pat, int64_t time, int offset) {
    int y, mo, d, h, mi, se;
    der::civilFromSeconds(time + int64_t(offset) * 60, y, mo, d, h, mi, se);
    std::string out;
    for (size_t i = 0; i < pat.size();) {
        const char c = pat[i];
        if (c == '\'') {  // quoted text; '' is a quote
            size_t j = i + 1;
            if (j < pat.size() && pat[j] == '\'') {
                out += '\'';
                i += 2;
                continue;
            }
            for (; j < pat.size(); ++j) {
                if (pat[j] != '\'') {
                    out += pat[j];
                } else if (j + 1 < pat.size() && pat[j + 1] == '\'') {
                    out += '\'';
                    ++j;
                } else {
                    break;
                }
            }
            i = j + 1;
            continue;
        }
        size_t n = 1;
        while (i + n < pat.size() && pat[i + n] == c) ++n;
        switch (c) {
            case 'y': out += n == 2 ? two(y % 100) : std::to_string(y); break;
            case 'M': out += two(mo); break;
            case 'd': out += two(d); break;
            case 'H': out += two(h); break;
            case 'h': out += two(h % 12 ? h % 12 : 12); break;
            case 'm': out += two(mi); break;
            case 's': out += two(se); break;
            case 'a': out += h < 12 ? "AM" : "PM"; break;
            case 'X':
            case 'Z': {
                if (c == 'X' && !offset) {
                    out += 'Z';
                    break;
                }
                const int a = std::abs(offset);
                out += offset < 0 ? '-' : '+';
                out += two(a / 60);
                if (c == 'X' && n >= 3) out += ':';
                out += two(a % 60);
                break;
            }
            default: out.append(n, c);
        }
        i += n;
    }
    return out;
}

std::string maskSpanishId(std::string_view id) {
    std::string out(id);
    int digit = 0;
    for (char& ch : out) {
        if (std::isdigit(static_cast<unsigned char>(ch)) && ++digit >= 4 && digit <= 7) continue;
        ch = '*';
    }
    return out;
}

std::string maskTaxIds(std::string_view text, std::string_view taxId) {
    std::string out;
    for (size_t i = 0; i < text.size();) {
        const bool edge = i == 0 || !std::isalnum(static_cast<unsigned char>(text[i - 1]));
        if (edge && i + 9 <= text.size() && x509::spanishIdAt(text, i) &&
            (i + 9 == text.size() || !std::isalnum(static_cast<unsigned char>(text[i + 9])))) {
            out += maskSpanishId(text.substr(i, 9));
            i += 9;
        } else if (!taxId.empty() && text.compare(i, taxId.size(), taxId) == 0) {
            out += maskSpanishId(taxId);
            i += taxId.size();
        } else {
            out += text[i++];
        }
    }
    return out;
}

std::string expandTemplate(std::string_view tpl, const TemplateValues& v) {
    const x509::Summary& c = v.cert;
    std::string out;
    for (size_t i = 0; i < tpl.size();) {
        const size_t open = tpl.find("$$", i);
        const size_t close = open == std::string_view::npos ? open : tpl.find("$$", open + 2);
        if (close == std::string_view::npos) {
            out.append(tpl.substr(i));
            break;
        }
        out.append(tpl.substr(i, open - i));
        const std::string_view key = tpl.substr(open + 2, close - open - 2);
        if (key == "SUBJECTCN") out += c.commonName;
        else if (key == "ISSUERCN") out += c.issuerCommonName;
        else if (key == "CERTSERIAL") out += c.serial;
        else if (key == "GIVENNAME") out += c.givenName;
        else if (key == "SURNAME") out += c.surnames;
        else if (key == "ORGANIZATION") out += c.organization;
        else if (key == "TAXID") out += c.taxId;
        else if (key == "REASON") out += v.reason;
        else if (key == "LOCATION") out += v.location;
        else if (key == "CONTACT") out += v.contact;
        else if (key.substr(0, 9) == "SIGNDATE=") out += formatDate(key.substr(9), v.time, v.utcOffsetMinutes);
        else if (key == "SIGNDATE") out += formatDate("yyyy-MM-dd HH:mm:ss XXX", v.time, v.utcOffsetMinutes);
        else {
            out.append(tpl.substr(open, 2));
            i = open + 2;
            continue;
        }
        i = close + 2;
    }
    return v.maskTaxIds ? maskTaxIds(out, c.taxId) : out;
}

BoxText boxText(std::string_view utf8, double w, double h, double size, const ttf::Face* face, const float rgb[3],
                bool image, int imageW, int imageH, int rotation) {
    BoxText out;
    const bool turned = rotation == 90 || rotation == 270;
    const double lw = turned ? h : w, lh = turned ? w : h;
    const double pad = std::min({2.0, lw / 10, lh / 10});
    std::string& c = out.content;
    c = "q\n";
    if (rotation == 90) c += "0 -1 1 0 0 " + num(h) + " cm\n";
    else if (rotation == 180) c += "-1 0 0 -1 " + num(w) + " " + num(h) + " cm\n";
    else if (rotation == 270) c += "0 1 -1 0 " + num(w) + " 0 cm\n";
    if (image && imageW > 0 && imageH > 0) {
        const double s = std::min(lw / imageW, lh / imageH);
        const double dw = imageW * s, dh = imageH * s;
        c += "q " + num(dw) + " 0 0 " + num(dh) + " " + num((lw - dw) / 2) + " " + num((lh - dh) / 2) + " cm /Im Do Q\n";
    }
    const double tw = lw - 2 * pad, th = lh - 2 * pad;
    if (utf8.empty() || tw <= 0 || th <= 0) {
        c += "Q\n";
        return out;
    }
    // lines of text, each as the glyphs (with a face) or WinAnsi bytes (without), wrapped at a size
    const std::u32string text = fromUtf8(utf8);
    auto glyphOf = [&](char32_t ch) {
        uint16_t g = face->glyph(ch);
        return g ? g : face->glyph(U'?');
    };
    auto width = [&](const std::u32string& s, double sz) {
        double units = 0;
        for (char32_t ch : s) units += face->advance(glyphOf(ch));
        return units * sz / face->unitsPerEm;
    };
    auto wrap = [&](double sz) {
        std::vector<std::u32string> lines;
        size_t start = 0;
        while (start <= text.size()) {
            size_t end = text.find(U'\n', start);
            if (end == std::u32string::npos) end = text.size();
            const std::u32string para = text.substr(start, end - start);
            if (!face) {
                std::string ansi;
                for (char32_t ch : para) {
                    std::string u;
                    if (ch < 0x80) u += char(ch);
                    else if (ch < 0x800) u += char(0xc0 | (ch >> 6)), u += char(0x80 | (ch & 0x3f));
                    else if (ch < 0x10000) u += char(0xe0 | (ch >> 12)), u += char(0x80 | ((ch >> 6) & 0x3f)), u += char(0x80 | (ch & 0x3f));
                    ansi += u;
                }
                for (const std::string& l : wrapHelvetica(toWinAnsi(ansi), sz, tw)) {
                    std::u32string l32;
                    for (char ch : l) l32 += char32_t(uint8_t(ch));
                    lines.push_back(l32);
                }
                if (para.empty()) lines.emplace_back();
            } else {
                std::u32string line;
                size_t i = 0;
                while (i < para.size()) {
                    size_t j = i;
                    while (j < para.size() && para[j] != U' ') ++j;
                    std::u32string word = para.substr(i, j - i);
                    std::u32string trial = line.empty() ? word : line + U' ' + word;
                    if (width(trial, sz) <= tw) {
                        line = trial;
                    } else {
                        if (!line.empty()) lines.push_back(line);
                        line.clear();
                        // a word wider than the box is broken between characters
                        while (width(word, sz) > tw && word.size() > 1) {
                            size_t k = 1;
                            while (k < word.size() && width(word.substr(0, k + 1), sz) <= tw) ++k;
                            lines.push_back(word.substr(0, k));
                            word.erase(0, k);
                        }
                        line = word;
                    }
                    i = j + 1;
                }
                lines.push_back(line);
            }
            start = end + 1;
        }
        return lines;
    };
    const double leading = 1.15;
    double sz = size > 0 ? size : 12;
    std::vector<std::u32string> lines = wrap(sz);
    if (size <= 0)
        while (sz > 4 && lines.size() * leading * sz > th) lines = wrap(sz -= 0.5);
    out.fontSize = sz;
    const double ascent = face ? double(face->ascent) / face->unitsPerEm : 0.718;
    c += "BT\n/F1 " + num(sz) + " Tf\n" + num(rgb[0]) + " " + num(rgb[1]) + " " + num(rgb[2]) + " rg\n";
    double y = lh - pad - ascent * sz;
    for (const std::u32string& l : lines) {
        if (y < pad - 0.25 * sz) break;  // what does not fit is left out
        c += "1 0 0 1 " + num(pad) + " " + num(y) + " Tm ";
        if (face) {
            c += '<';
            for (char32_t ch : l) {
                const uint16_t g = glyphOf(ch);
                out.used.emplace(g, face->glyph(ch) ? ch : U'?');
                char b[8];
                std::snprintf(b, sizeof b, "%04X", g);
                c += b;
            }
            c += "> Tj\n";
        } else {
            c += '(';
            for (char32_t ch : l) {
                if (ch == '(' || ch == ')' || ch == '\\') c += '\\';
                c += char(ch);
            }
            c += ") Tj\n";
        }
        y -= leading * sz;
    }
    c += "ET\nQ\n";
    return out;
}

}  // namespace leyenda::sign
