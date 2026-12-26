// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/fieldap.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "nav/markup.h"
#include "nav/nav.h"
#include "syntax/document.h"

namespace leyenda {

namespace {

constexpr double kAscent = 0.72, kDescent = 0.21;  // of the em, for placing baselines
constexpr size_t kMaxLines = 2000;

void num(std::string& o, double v) {
    const long long q = std::llround(v * 1000);
    if (q == 0) {
        o += "0 ";
        return;
    }
    unsigned long long a = q < 0 ? 0ull - static_cast<unsigned long long>(q) : static_cast<unsigned long long>(q);
    if (q < 0) o += '-';
    o += std::to_string(a / 1000);
    if (const unsigned f = unsigned(a % 1000)) {
        char d[4] = {char('0' + f / 100), char('0' + f / 10 % 10), char('0' + f % 10), 0};
        int len = 3;
        while (d[len - 1] == '0') --len;
        o += '.';
        o.append(d, size_t(len));
    }
    o += ' ';
}

void rgb(std::string& o, const float* c, const char* op) {
    for (int k = 0; k < 3; ++k) num(o, std::isfinite(c[k]) ? std::clamp(double(c[k]), 0.0, 1.0) : 0.0);
    o += op;
    o += '\n';
}

void rect(std::string& o, double x, double y, double w, double h, const char* op) {
    num(o, x), num(o, y), num(o, w), num(o, h);
    o += "re ";
    o += op;
    o += '\n';
}

double widthOf(const FieldLook& l, std::string_view s) {
    double w = 0;
    for (char c : s) w += l.widths[static_cast<unsigned char>(c)];
    return w;
}

// Background and border; returns the inset of the area inside the border.
double frame(std::string& o, const FieldLook& l) {
    if (l.hasBackground) {
        rgb(o, l.background, "rg");
        rect(o, 0, 0, l.width, l.height, "f");
    }
    const double bw = l.hasBorder ? std::max(0.0, l.borderWidth) : 0;
    if (bw > 0) {
        rgb(o, l.border, "RG");
        num(o, bw);
        o += "w\n";
        rect(o, bw / 2, bw / 2, std::max(0.0, l.width - bw), std::max(0.0, l.height - bw), "S");
    }
    return bw;
}

void show(std::string& o, double x, double y, std::string_view s) {
    o += "1 0 0 1 ";
    num(o, x), num(o, y);
    o += "Tm\n(";
    for (char c : s) {
        if (c == '(' || c == ')' || c == '\\') o += '\\';
        if (c == '\r' || c == '\n') {
            o += "\\n";
            continue;
        }
        o += c;
    }
    o += ") Tj\n";
}

void beginText(std::string& o, const FieldLook& l, double size) {
    o += "BT\n/";
    o += l.font;
    o += ' ';
    num(o, size);
    o += "Tf\n";
    o += l.colour;
    o += '\n';
}

// Lines no wider than 'room' (ems at size 1 scaled by size): breaks at spaces and line breaks, long words cut.
std::vector<std::string> wrap(const FieldLook& l, std::string_view s, double size, double room) {
    std::vector<std::string> lines;
    const double limit = room / std::max(size, 1e-3);
    size_t p = 0;
    for (;;) {
        size_t nl = s.find_first_of("\r\n", p);
        if (nl == std::string_view::npos) nl = s.size();
        const std::string_view para = s.substr(p, nl - p);
        std::string line;
        size_t q = 0;
        while (q <= para.size() && lines.size() < kMaxLines) {
            size_t e = para.find(' ', q);
            if (e == std::string_view::npos) e = para.size();
            const std::string word(para.substr(q, e - q));
            q = e + 1;
            const std::string joined = line.empty() ? word : line + " " + word;
            if (widthOf(l, joined) <= limit) {
                line = joined;
                continue;
            }
            if (!line.empty()) lines.push_back(line);
            line = word;
            while (line.size() > 1 && widthOf(l, line) > limit) {
                size_t k = 1;
                while (k + 1 < line.size() && widthOf(l, std::string_view(line).substr(0, k + 1)) <= limit) ++k;
                lines.push_back(line.substr(0, k));
                line.erase(0, k);
            }
        }
        lines.push_back(line);
        if (nl >= s.size() || lines.size() >= kMaxLines) break;
        p = nl + 1;
        if (s[nl] == '\r' && p < s.size() && s[p] == '\n') ++p;
    }
    return lines;
}

}  // namespace

void parseDefaultAppearance(std::string_view da, std::string& font, double& size, std::string& colour) {
    // Tokens; the last Tf gives font and size, the last colour operator its operands.
    std::vector<std::string_view> t;
    for (size_t i = 0; i < da.size();) {
        while (i < da.size() && (da[i] == ' ' || da[i] == '\t' || da[i] == '\r' || da[i] == '\n')) ++i;
        size_t j = i;
        while (j < da.size() && da[j] != ' ' && da[j] != '\t' && da[j] != '\r' && da[j] != '\n') ++j;
        if (j > i) t.push_back(da.substr(i, j - i));
        i = j;
    }
    for (size_t i = 0; i < t.size(); ++i) {
        if (t[i] == "Tf" && i >= 2 && t[i - 2].size() > 1 && t[i - 2][0] == '/') {
            font.assign(t[i - 2].substr(1));
            size = std::atof(std::string(t[i - 1]).c_str());
            if (!std::isfinite(size) || size < 0 || size > 1000) size = 0;
        }
        const int operands = t[i] == "g" ? 1 : t[i] == "rg" ? 3 : t[i] == "k" ? 4 : -1;
        if (operands > 0 && i >= size_t(operands)) {
            bool ok = true;
            std::string c;
            for (size_t k = i - size_t(operands); k < i; ++k) {
                char* end = nullptr;
                const std::string v(t[k]);
                const double d = std::strtod(v.c_str(), &end);
                ok = ok && end && *end == 0 && std::isfinite(d);
                c += v + " ";
            }
            if (ok) colour = c + std::string(t[i]);
        }
    }
    for (char& ch : font)
        if (ch == '(' || ch == ')' || ch == '/' || ch == '[' || ch == ']' || ch == '<' || ch == '>') ch = '_';
}

std::array<double, 256> helveticaWidths() {
    std::array<double, 256> w{};
    for (int c = 32; c < 256; ++c) {
        const char ch = char(c);
        w[size_t(c)] = helveticaWidth(std::string_view(&ch, 1));
    }
    return w;
}

std::string textFieldAppearance(const FieldLook& l, std::string_view text) {
    std::string o = "/Tx BMC\nq\n";
    const double bw = frame(o, l);
    const double pad = bw + 2;
    const double innerW = std::max(0.0, l.width - 2 * pad), innerH = std::max(0.0, l.height - 2 * bw);
    rect(o, bw, bw, std::max(0.0, l.width - 2 * bw), std::max(0.0, l.height - 2 * bw), "W n");
    std::string shown(text);
    if (l.password) shown.assign(text.size(), '*');
    if (l.maxLen >= 0 && shown.size() > size_t(l.maxLen)) shown.resize(size_t(l.maxLen));
    if (!shown.empty()) {
        double size = l.fontSize;
        if (l.multiline && !l.comb) {
            if (!(size > 0)) {
                size = 12;
                while (size > 4 && double(wrap(l, shown, size, innerW).size()) * size * 1.15 > innerH - 2) size -= 0.5;
            }
            const auto lines = wrap(l, shown, size, innerW);
            beginText(o, l, size);
            double y = l.height - pad - size * kAscent;
            for (const std::string& line : lines) {
                const double w = widthOf(l, line) * size;
                const double x = l.quadding == 1 ? pad + (innerW - w) / 2 : l.quadding == 2 ? pad + innerW - w : pad;
                show(o, x, y, line);
                y -= size * 1.15;
                if (y < -size) break;
            }
            o += "ET\n";
        } else {
            const double w1 = widthOf(l, shown);
            if (!(size > 0)) {
                size = std::max(1.0, std::min(12.0, (innerH - 2) / (kAscent + kDescent)));
                if (!l.comb && w1 > 0) size = std::max(1.0, std::min(size, innerW / w1));
            }
            const double y = (l.height - size * (kAscent + kDescent)) / 2 + size * kDescent;
            beginText(o, l, size);
            if (l.comb && l.maxLen > 0) {
                const double cell = l.width / l.maxLen;
                for (size_t i = 0; i < shown.size(); ++i) {
                    const std::string_view c(&shown[i], 1);
                    show(o, cell * double(i) + (cell - widthOf(l, c) * size) / 2, y, c);
                }
            } else {
                const double w = w1 * size;
                const double x = l.quadding == 1 ? pad + (innerW - w) / 2 : l.quadding == 2 ? pad + innerW - w : pad;
                show(o, x, y, shown);
            }
            o += "ET\n";
        }
    }
    o += "Q\nEMC\n";
    return o;
}

std::string listAppearance(const FieldLook& l, const std::vector<std::string>& options,
                           const std::vector<bool>& selected, int top) {
    std::string o = "/Tx BMC\nq\n";
    const double bw = frame(o, l);
    const double pad = bw + 2;
    rect(o, bw, bw, std::max(0.0, l.width - 2 * bw), std::max(0.0, l.height - 2 * bw), "W n");
    const double size = l.fontSize > 0 ? l.fontSize : 12;
    const double lead = size * 1.15;
    double y = l.height - bw;
    const size_t first = size_t(std::clamp(top, 0, int(options.size())));
    for (size_t i = first; i < options.size() && y > bw; ++i, y -= lead)
        if (i < selected.size() && selected[i]) {
            static const float kSel[3] = {0.6f, 0.75f, 0.85f};
            rgb(o, kSel, "rg");
            rect(o, bw, y - lead, std::max(0.0, l.width - 2 * bw), lead, "f");
        }
    beginText(o, l, size);
    y = l.height - bw;
    for (size_t i = first; i < options.size() && y > bw; ++i, y -= lead)
        show(o, pad, y - lead + size * kDescent + (lead - size) / 2, options[i]);
    o += "ET\nQ\nEMC\n";
    return o;
}

std::string buttonAppearance(const FieldLook& l, bool radio, bool on) {
    std::string o = "q\n";
    const double w = l.width, h = l.height;
    if (radio) {
        // A circle and, when on, a dot.
        const double r = std::max(0.0, std::min(w, h) / 2 - std::max(l.borderWidth, 0.5) / 2), cx = w / 2, cy = h / 2;
        constexpr double k = 0.5522847498;
        auto circle = [&](double rr, const char* op) {
            num(o, cx + rr), num(o, cy);
            o += "m\n";
            const double kr = rr * k;
            auto c = [&](double a, double b, double c2, double d, double e, double f) {
                num(o, a), num(o, b), num(o, c2), num(o, d), num(o, e), num(o, f);
                o += "c\n";
            };
            c(cx + rr, cy + kr, cx + kr, cy + rr, cx, cy + rr);
            c(cx - kr, cy + rr, cx - rr, cy + kr, cx - rr, cy);
            c(cx - rr, cy - kr, cx - kr, cy - rr, cx, cy - rr);
            c(cx + kr, cy - rr, cx + rr, cy - kr, cx + rr, cy);
            o += op;
            o += '\n';
        };
        if (l.hasBackground) {
            rgb(o, l.background, "rg");
            circle(r, "f");
        }
        if (l.hasBorder && l.borderWidth > 0) {
            rgb(o, l.border, "RG");
            num(o, l.borderWidth);
            o += "w\n";
            circle(r, "S");
        }
        if (on) {
            o += l.colour;
            o += '\n';
            circle(r * 0.45, "f");
        }
    } else {
        frame(o, l);
        if (on) {
            // A check mark scaled to the box.
            const double s = std::min(w, h);
            const double x0 = (w - s) / 2, y0 = (h - s) / 2;
            o += l.colour;
            o += '\n';
            num(o, x0 + s * 0.22), num(o, y0 + s * 0.52);
            o += "m\n";
            num(o, x0 + s * 0.42), num(o, y0 + s * 0.28);
            o += "l\n";
            num(o, x0 + s * 0.80), num(o, y0 + s * 0.76);
            o += "l\n";
            num(o, x0 + s * 0.72), num(o, y0 + s * 0.82);
            o += "l\n";
            num(o, x0 + s * 0.42), num(o, y0 + s * 0.42);
            o += "l\n";
            num(o, x0 + s * 0.30), num(o, y0 + s * 0.60);
            o += "l\nf\n";
        }
    }
    o += "Q\n";
    return o;
}

FieldLook widgetLook(Document& doc, const Dict* w, const FormField& f, int& rotation) {
    FieldLook l;
    double r[4] = {0, 0, 0, 0};
    if (const Obj* ro = w->get("Rect")) {
        const Obj a = doc.resolve(*ro);
        if (a.t == ObjType::Arr && a.a->v.size() >= 4)
            for (size_t i = 0; i < 4; ++i) {
                const double v = doc.resolve(a.a->v[i]).num();
                r[i] = std::isfinite(v) ? v : 0;
            }
    }
    double w0 = std::fabs(r[2] - r[0]), h0 = std::fabs(r[3] - r[1]);
    rotation = 0;
    auto colour = [&](const Obj& o, float* out) {
        const Obj a = doc.resolve(o);
        if (a.t != ObjType::Arr) return false;
        std::vector<double> c;
        for (const Obj& e : a.a->v) c.push_back(std::clamp(doc.resolve(e).num(), 0.0, 1.0));
        if (c.size() == 1) out[0] = out[1] = out[2] = float(c[0]);
        else if (c.size() == 3) for (int k = 0; k < 3; ++k) out[k] = float(c[size_t(k)]);
        else if (c.size() == 4) for (int k = 0; k < 3; ++k) out[k] = float((1 - c[size_t(k)]) * (1 - c[3]));
        else return false;
        return true;
    };
    if (const Dict* mk = doc.dictOf(w->get("MK") ? *w->get("MK") : Obj())) {
        if (const Obj* bg = mk->get("BG")) l.hasBackground = colour(*bg, l.background);
        if (const Obj* bc = mk->get("BC")) l.hasBorder = colour(*bc, l.border);
        if (const Obj* ro = mk->get("R")) rotation = ((toInt(doc.resolve(*ro).num()) / 90 % 4) + 4) % 4 * 90;
    }
    l.borderWidth = 1;
    if (const Dict* bs = doc.dictOf(w->get("BS") ? *w->get("BS") : Obj())) {
        if (const Obj* bw = bs->get("W")) l.borderWidth = std::clamp(doc.resolve(*bw).num(1), 0.0, 100.0);
    } else if (const Obj* b = w->get("Border")) {
        const Obj a = doc.resolve(*b);
        if (a.t == ObjType::Arr && a.a->v.size() >= 3)
            l.borderWidth = std::clamp(doc.resolve(a.a->v[2]).num(1), 0.0, 100.0);
    }
    if (rotation == 90 || rotation == 270) std::swap(w0, h0);
    l.width = w0, l.height = h0;
    std::string da = f.da;
    if (const Obj* wda = w->get("DA")) da = textString(doc.resolve(*wda));
    parseDefaultAppearance(da, l.font, l.fontSize, l.colour);
    l.quadding = f.quadding;
    if (const Obj* q = w->get("Q")) l.quadding = int(std::clamp(doc.resolve(*q).num(), 0.0, 2.0));
    l.multiline = f.flags & (1u << 12);
    l.password = f.flags & (1u << 13);
    l.comb = (f.flags & (1u << 24)) && f.maxLen > 0;
    l.maxLen = f.maxLen;
    return l;
}

}  // namespace leyenda
