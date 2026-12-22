// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/synth.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "nav/ink.h"
#include "nav/markup.h"
#include "nav/nav.h"

namespace lamina {
namespace {

std::vector<double> numbers(Document& doc, const Obj* o, size_t cap) {
    std::vector<double> v;
    if (!o) return v;
    const Obj a = doc.resolve(*o);
    if (a.t != ObjType::Arr) return v;
    for (size_t i = 0; i < a.a->v.size() && i < cap; ++i) {
        const double x = doc.resolve(a.a->v[i]).num(NAN);
        if (!std::isfinite(x)) return {};
        v.push_back(x);
    }
    return v;
}

// A colour array (0, 1, 3 or 4 components) as RGB; false for an empty array (transparent) or a bad one.
bool colour(Document& doc, const Obj* o, float* rgb) {
    const std::vector<double> c = numbers(doc, o, 4);
    auto cl = [](double x) { return float(std::clamp(x, 0.0, 1.0)); };
    if (c.size() == 1) {
        rgb[0] = rgb[1] = rgb[2] = cl(c[0]);
    } else if (c.size() == 3) {
        for (int i = 0; i < 3; ++i) rgb[i] = cl(c[size_t(i)]);
    } else if (c.size() == 4) {
        for (int i = 0; i < 3; ++i) rgb[i] = cl((1 - c[size_t(i)]) * (1 - c[3]));
    } else {
        return false;
    }
    return true;
}

// Border width: /BS /W, else the third number of /Border, else 'def'.
double borderWidth(Document& doc, const Dict* ad, double def) {
    if (const Obj* bs = ad->get("BS")) {
        const Obj b = doc.resolve(*bs);
        if (b.t == ObjType::Dct)
            if (const Obj* w = b.d->get("W")) {
                const double x = doc.resolve(*w).num(NAN);
                if (std::isfinite(x) && x >= 0) return std::min(x, 100.0);
            }
    }
    const std::vector<double> b = numbers(doc, ad->get("Border"), 3);
    if (b.size() == 3 && b[2] >= 0) return std::min(b[2], 100.0);
    return def;
}

LineEnd lineEnd(const Obj& o) {
    if (o.isName("OpenArrow") || o.isName("ROpenArrow")) return LineEnd::OpenArrow;
    if (o.isName("ClosedArrow") || o.isName("RClosedArrow")) return LineEnd::ClosedArrow;
    if (o.isName("Circle")) return LineEnd::Circle;
    if (o.isName("Square") || o.isName("Diamond")) return LineEnd::Square;
    return LineEnd::None;
}

// /QuadPoints come in two orders: upper-left, upper-right, lower-left, lower-right (the common one), or
// counterclockwise from lower-left. The one whose diagonals bisect each other is taken; the result is
// lower-left, lower-right, upper-right, upper-left.
void quad(const double* p, double* out) {
    auto mid = [&](int a, int b, int k) { return (p[2 * a + k] + p[2 * b + k]) / 2; };
    const double z = std::abs(mid(0, 3, 0) - mid(1, 2, 0)) + std::abs(mid(0, 3, 1) - mid(1, 2, 1));
    const double c = std::abs(mid(0, 2, 0) - mid(1, 3, 0)) + std::abs(mid(0, 2, 1) - mid(1, 3, 1));
    static const int kZ[4] = {2, 3, 1, 0}, kC[4] = {0, 1, 2, 3};
    const int* m = c < z ? kC : kZ;
    for (int k = 0; k < 4; ++k) {
        out[2 * k] = p[2 * m[k]];
        out[2 * k + 1] = p[2 * m[k] + 1];
    }
}

// Font size and fill colour of a default appearance string ("/Helv 12 Tf 0 0 1 rg").
void defaultAppearance(const std::string& da, float& size, float* rgb) {
    std::vector<std::string> tok;
    for (size_t i = 0; i < da.size();) {
        while (i < da.size() && (da[i] == ' ' || da[i] == '\n' || da[i] == '\r' || da[i] == '\t')) ++i;
        size_t j = i;
        while (j < da.size() && !(da[j] == ' ' || da[j] == '\n' || da[j] == '\r' || da[j] == '\t')) ++j;
        if (j > i) tok.emplace_back(da, i, j - i);
        i = j;
    }
    auto num = [&](size_t k) { return k < tok.size() ? std::atof(tok[k].c_str()) : 0.0; };
    for (size_t k = 0; k < tok.size(); ++k) {
        if (tok[k] == "Tf" && k >= 1 && num(k - 1) > 0) size = float(std::min(num(k - 1), 1000.0));
        else if (tok[k] == "g" && k >= 1) rgb[0] = rgb[1] = rgb[2] = float(std::clamp(num(k - 1), 0.0, 1.0));
        else if (tok[k] == "rg" && k >= 3)
            for (int i = 0; i < 3; ++i) rgb[i] = float(std::clamp(num(k - 3 + size_t(i)), 0.0, 1.0));
        else if (tok[k] == "k" && k >= 4) {
            const double kk = num(k - 1);
            for (int i = 0; i < 3; ++i) rgb[i] = float(std::clamp((1 - num(k - 4 + size_t(i))) * (1 - kk), 0.0, 1.0));
        }
    }
}

}  // namespace

bool synthesizeAppearance(Document& doc, const Dict* ad, SynthAppearance& out) {
    const Obj* st = ad->get("Subtype");
    if (!st) return false;
    const Obj sub = doc.resolve(*st);
    if (sub.t != ObjType::Name) return false;
    const std::string_view k = sub.str();

    std::vector<double> rect = numbers(doc, ad->get("Rect"), 4);
    if (rect.size() == 4) {
        if (rect[0] > rect[2]) std::swap(rect[0], rect[2]);
        if (rect[1] > rect[3]) std::swap(rect[1], rect[3]);
    }
    float c[3] = {0, 0, 0};
    const bool hasColour = colour(doc, ad->get("C"), c);
    if (const Obj* ca = ad->get("CA")) {
        const double a = doc.resolve(*ca).num(1);
        out.opacity = std::isfinite(a) ? float(std::clamp(a, 0.0, 1.0)) : 1.f;
    }

    if (k == "Ink") {
        if (!hasColour) return false;
        const Obj* lo = ad->get("InkList");
        const Obj list = lo ? doc.resolve(*lo) : Obj();
        if (list.t != ObjType::Arr) return false;
        std::vector<std::vector<float>> pts;
        for (size_t i = 0; i < list.a->v.size() && i < 4096; ++i) {
            std::vector<double> v = numbers(doc, &list.a->v[i], 1 << 17);
            std::vector<float> f;
            for (size_t j = 0; j + 1 < v.size(); j += 2) {
                f.push_back(float(v[j]));
                f.push_back(float(v[j + 1]));
            }
            if (!f.empty()) pts.push_back(std::move(f));
        }
        if (pts.empty()) return false;
        std::vector<InkStroke> strokes;
        for (const auto& p : pts) strokes.push_back({p.data(), nullptr, int(p.size() / 2)});
        InkStyle style{{c[0], c[1], c[2]}, float(std::max(borderWidth(doc, ad, 1), 0.1))};
        InkAppearance ap = inkAppearance(strokes.data(), int(strokes.size()), style);
        out.content = std::move(ap.content);
        std::copy(ap.bbox, ap.bbox + 4, out.bbox);
        return true;
    }

    MarkupSpec s;
    if (hasColour) std::copy(c, c + 3, s.color);
    s.width = float(borderWidth(doc, ad, 1));
    if (float f[3]; colour(doc, ad->get("IC"), f)) {
        s.hasFill = true;
        std::copy(f, f + 3, s.fill);
    }
    if (rect.size() == 4) std::copy(rect.begin(), rect.end(), s.rect);

    const bool textMarkup = k == "Highlight" || k == "Underline" || k == "StrikeOut" || k == "Squiggly";
    if (textMarkup) {
        if (!hasColour) return false;
        s.kind = k == "Highlight" ? MarkupKind::Highlight
                 : k == "Underline" ? MarkupKind::Underline
                 : k == "StrikeOut" ? MarkupKind::StrikeOut
                                    : MarkupKind::Squiggly;
        const std::vector<double> q = numbers(doc, ad->get("QuadPoints"), 8 << 16);
        double o[8];
        for (size_t i = 0; i + 8 <= q.size(); i += 8) {
            quad(&q[i], o);
            s.quads.insert(s.quads.end(), o, o + 8);
        }
        if (s.quads.empty() && rect.size() == 4)
            s.quads = {rect[0], rect[1], rect[2], rect[1], rect[2], rect[3], rect[0], rect[3]};
        out.multiply = s.kind == MarkupKind::Highlight;
    } else if (k == "Text") {
        if (rect.size() != 4) return false;
        if (!hasColour) s.color[0] = 1, s.color[1] = 0.85f, s.color[2] = 0.25f;
        s.kind = MarkupKind::Note;
        s.points = {rect[0], rect[3]};
    } else if (k == "FreeText") {
        if (rect.size() != 4) return false;
        s.kind = MarkupKind::FreeText;
        float text[3] = {0, 0, 0};
        if (const Obj* da = ad->get("DA")) {
            const Obj d = doc.resolve(*da);
            if (d.t == ObjType::Str) defaultAppearance(std::string(d.str()), s.fontSize, text);
        }
        // Text in the default appearance's colour; a border only when one is asked for (/C with /BS or
        // /Border), drawn in the same colour.
        if (!hasColour || (!ad->get("BS") && !ad->get("Border"))) s.width = 0;
        std::copy(text, text + 3, s.color);
        // Text Helvetica (WinAnsi) cannot show (another script) is left out: question marks would be wrong.
        if (const Obj* t = ad->get("Contents")) {
            const std::string u = textString(doc.resolve(*t));
            const std::string w = toWinAnsi(u);
            if (std::count(w.begin(), w.end(), '?') == std::count(u.begin(), u.end(), '?')) s.text = w;
        }
    } else if (k == "Line") {
        if (!hasColour) return false;
        s.kind = MarkupKind::Line;
        s.points = numbers(doc, ad->get("L"), 4);
        if (s.points.size() != 4) return false;
        if (const Obj* le = ad->get("LE")) {
            const Obj a = doc.resolve(*le);
            if (a.t == ObjType::Arr && a.a->v.size() >= 2) {
                s.lineStart = lineEnd(doc.resolve(a.a->v[0]));
                s.lineEnd = lineEnd(doc.resolve(a.a->v[1]));
            }
        }
    } else if (k == "Square" || k == "Circle") {
        if (rect.size() != 4 || (!hasColour && !s.hasFill)) return false;
        if (!hasColour) s.width = 0;
        s.kind = k == "Square" ? MarkupKind::Square : MarkupKind::Circle;
        const std::vector<double> rd = numbers(doc, ad->get("RD"), 4);
        if (rd.size() == 4 && rd[0] >= 0 && rd[1] >= 0 && rd[2] >= 0 && rd[3] >= 0 && rd[0] + rd[2] < rect[2] - rect[0] &&
            rd[1] + rd[3] < rect[3] - rect[1]) {
            s.rect[0] += rd[0], s.rect[1] += rd[1], s.rect[2] -= rd[2], s.rect[3] -= rd[3];
        }
    } else if (k == "Polygon" || k == "PolyLine") {
        if (!hasColour && !s.hasFill) return false;
        if (!hasColour) s.width = 0;
        s.kind = k == "Polygon" ? MarkupKind::Polygon : MarkupKind::PolyLine;
        s.points = numbers(doc, ad->get("Vertices"), 2 << 16);
        if (s.points.size() & 1) s.points.pop_back();
    } else if (k == "Stamp") {
        if (rect.size() != 4) return false;
        if (!hasColour) s.color[0] = 0.75f, s.color[1] = 0.1f, s.color[2] = 0.1f;
        s.kind = MarkupKind::Stamp;
        s.width = float(borderWidth(doc, ad, 2));
        std::string name = "Draft";
        if (const Obj* n = ad->get("Name")) {
            const Obj o = doc.resolve(*n);
            if (o.t == ObjType::Name) name = nameString(o.str());
        }
        // Standard names are run together ("NotApproved"): spaced before each capital after the first.
        std::string shown;
        for (size_t i = 0; i < name.size(); ++i) {
            if (i > 0 && name[i] >= 'A' && name[i] <= 'Z' && name[i - 1] >= 'a' && name[i - 1] <= 'z') shown += ' ';
            shown += name[i];
        }
        s.text = toWinAnsi(shown);
    } else {
        return false;  // links, popups, widgets (their fields draw them), sounds, movies, ...
    }

    MarkupAppearance ap;
    if (!markupAppearance(s, ap)) return false;
    out.content = std::move(ap.content);
    std::copy(ap.bbox, ap.bbox + 4, out.bbox);
    out.usesFont = ap.usesFont;
    return true;
}

}  // namespace lamina
