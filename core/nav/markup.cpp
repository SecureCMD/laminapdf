// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/markup.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace leyenda {

namespace {

constexpr double kMaxCoord = 1e7;
constexpr size_t kMaxItems = size_t(1) << 16;  // quads or vertices
constexpr double kCircleK = 0.5522847498;
constexpr double kNoteSize = 24;
constexpr double kFileSize = 20;

// Helvetica advance widths (1/1000 em) of WinAnsi codes 32..255.
const uint16_t kHelv[224] = {
    278, 278, 355, 556, 556, 889, 667, 191, 333, 333, 389, 584, 278, 333, 278, 278,   // 32
    556, 556, 556, 556, 556, 556, 556, 556, 556, 556, 278, 278, 584, 584, 584, 556,   // 48
    1015, 667, 667, 722, 722, 667, 611, 778, 722, 278, 500, 667, 556, 833, 722, 778,  // 64
    667, 778, 722, 667, 611, 722, 667, 944, 667, 667, 611, 278, 278, 278, 469, 556,   // 80
    333, 556, 556, 500, 556, 556, 278, 556, 556, 222, 222, 500, 222, 833, 556, 556,   // 96
    556, 556, 333, 500, 278, 556, 500, 722, 500, 500, 500, 334, 260, 334, 584, 350,   // 112
    556, 350, 222, 556, 333, 1000, 556, 556, 333, 1000, 667, 333, 1000, 350, 611, 350,  // 128
    350, 222, 222, 333, 333, 350, 556, 1000, 333, 1000, 500, 333, 944, 350, 500, 667,  // 144
    278, 333, 556, 556, 556, 556, 260, 556, 333, 737, 370, 556, 584, 333, 737, 333,   // 160
    400, 584, 333, 333, 333, 556, 537, 278, 333, 333, 365, 556, 834, 834, 834, 611,   // 176
    667, 667, 667, 667, 667, 667, 1000, 722, 667, 667, 667, 667, 278, 278, 278, 278,  // 192
    722, 722, 778, 778, 778, 778, 778, 584, 778, 722, 722, 722, 722, 667, 667, 611,   // 208
    556, 556, 556, 556, 556, 556, 889, 500, 556, 556, 556, 556, 278, 278, 278, 278,   // 224
    556, 556, 556, 556, 556, 556, 556, 584, 611, 556, 556, 556, 556, 500, 556, 500};  // 240

// Unicode of WinAnsi codes 0x80..0x9F (0: undefined).
const uint16_t kCp1252[32] = {0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
                              0x2039, 0x0152, 0, 0x017D, 0, 0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013,
                              0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178};

void putNum(std::string& o, double v) {
    const long long q = std::llround(v * 1000);
    if (q == 0) {
        o += '0';
        return;
    }
    unsigned long long a = q < 0 ? 0ull - static_cast<unsigned long long>(q) : static_cast<unsigned long long>(q);
    if (q < 0) o += '-';
    o += std::to_string(a / 1000);
    unsigned frac = unsigned(a % 1000);
    if (frac) {
        char d[4] = {char('0' + frac / 100), char('0' + frac / 10 % 10), char('0' + frac % 10), 0};
        int len = 3;
        while (d[len - 1] == '0') --len;
        o += '.';
        o.append(d, size_t(len));
    }
}

struct Out {
    std::string s;
    double x0 = HUGE_VAL, y0 = HUGE_VAL, x1 = -HUGE_VAL, y1 = -HUGE_VAL;
    void grow(double x, double y, double r = 0) {
        x0 = std::min(x0, x - r);
        y0 = std::min(y0, y - r);
        x1 = std::max(x1, x + r);
        y1 = std::max(y1, y + r);
    }
    void num(double v) {
        putNum(s, v);
        s += ' ';
    }
    void op(double x, double y, const char* o, double r = 0) {
        num(x);
        num(y);
        s += o;
        s += '\n';
        grow(x, y, r);
    }
    void curve(double ax, double ay, double bx, double by, double cx, double cy, double r = 0) {
        num(ax), num(ay), num(bx), num(by), num(cx), num(cy);
        s += "c\n";
        grow(ax, ay, r), grow(bx, by, r), grow(cx, cy, r);
    }
    void rgb(const float* c, bool stroke) {
        for (int k = 0; k < 3; ++k) num(std::isfinite(c[k]) ? std::clamp(double(c[k]), 0.0, 1.0) : 0.0);
        s += stroke ? "RG\n" : "rg\n";
    }
    void width(double w) {
        num(w);
        s += "w\n";
    }
};

bool finite(double v) { return std::isfinite(v) && std::fabs(v) <= kMaxCoord; }

// An ellipse inscribed in the box, as four curves.
void ellipse(Out& o, double x0, double y0, double x1, double y1, double r) {
    const double cx = (x0 + x1) / 2, cy = (y0 + y1) / 2, rx = (x1 - x0) / 2, ry = (y1 - y0) / 2;
    const double kx = rx * kCircleK, ky = ry * kCircleK;
    o.op(cx + rx, cy, "m", r);
    o.curve(cx + rx, cy + ky, cx + kx, cy + ry, cx, cy + ry, r);
    o.curve(cx - kx, cy + ry, cx - rx, cy + ky, cx - rx, cy, r);
    o.curve(cx - rx, cy - ky, cx - kx, cy - ry, cx, cy - ry, r);
    o.curve(cx + kx, cy - ry, cx + rx, cy - ky, cx + rx, cy, r);
}

// A line ending at (x, y), the line arriving along the unit direction (dx, dy).
void lineEnd(Out& o, LineEnd e, double x, double y, double dx, double dy, double w, bool fill) {
    const double s = std::max(3.0 * w, 4.0);  // half the ending's size
    const double nx = -dy, ny = dx;
    switch (e) {
        case LineEnd::None: return;
        case LineEnd::OpenArrow:
        case LineEnd::ClosedArrow: {
            const double bx = x - dx * 2 * s, by = y - dy * 2 * s;
            o.op(bx + nx * s, by + ny * s, "m", w);
            o.op(x, y, "l", w);
            o.op(bx - nx * s, by - ny * s, "l", w);
            if (e == LineEnd::ClosedArrow) o.s += fill ? "b\n" : "s\n";
            else o.s += "S\n";
            return;
        }
        case LineEnd::Circle:
            ellipse(o, x - s, y - s, x + s, y + s, w);
            o.s += fill ? "b\n" : "s\n";
            return;
        case LineEnd::Square:
            o.op(x - s, y - s, "m", w);
            o.op(x + s, y - s, "l", w);
            o.op(x + s, y + s, "l", w);
            o.op(x - s, y + s, "l", w);
            o.s += fill ? "b\n" : "s\n";
            return;
    }
}

// Where an ending sits, the line stops short of it (closed shapes would otherwise show the line through them).
double inset(LineEnd e, double w) {
    const double s = std::max(3.0 * w, 4.0);
    return e == LineEnd::ClosedArrow ? 2 * s : e == LineEnd::Circle || e == LineEnd::Square ? s : 0;
}

void text(Out& o, const std::vector<std::string>& lines, double x, double yTop, double size, double lead, double maxW,
          int align) {
    o.s += "BT\n/Helv ";
    o.num(size);
    o.s += "Tf\n";
    double y = yTop - size * 0.9;
    for (const std::string& l : lines) {
        const double w = helveticaWidth(l) * size;
        o.s += "1 0 0 1 ";
        o.num(align == 1 ? x + (maxW - w) / 2 : align == 2 ? x + maxW - w : x);
        o.num(y);
        o.s += "Tm\n(";
        for (char c : l) {
            if (c == '(' || c == ')' || c == '\\') o.s += '\\';
            o.s += c;
        }
        o.s += ") Tj\n";
        y -= lead;
    }
    o.s += "ET\n";
}

}  // namespace

std::vector<double> calloutLine(const MarkupSpec& m) {
    if (m.points.size() < 2) return {};
    std::vector<double> p(m.points.begin(), m.points.begin() + std::ptrdiff_t(std::min<size_t>(m.points.size(), 4)));
    const double x0 = m.rect[0], y0 = m.rect[1], x1 = m.rect[2], y1 = m.rect[3];
    const double cx = (x0 + x1) / 2, cy = (y0 + y1) / 2, hw = std::max((x1 - x0) / 2, 1e-9),
                 hh = std::max((y1 - y0) / 2, 1e-9);
    const double px = p[p.size() - 2], py = p[p.size() - 1];
    const double dx = (px - cx) / hw, dy = (py - cy) / hh;
    if (std::fabs(dx) >= std::fabs(dy)) p.push_back(dx < 0 ? x0 : x1), p.push_back(cy);
    else p.push_back(cx), p.push_back(dy < 0 ? y0 : y1);
    return p;
}

std::vector<double> caretAfter(const double* q) {
    // lower-left, lower-right, upper-right, upper-left
    double ux = q[2] - q[0], uy = q[3] - q[1];
    const double ul = std::hypot(ux, uy);
    if (ul > 0) ux /= ul, uy /= ul;
    else ux = 1, uy = 0;
    const double vx = q[4] - q[2], vy = q[5] - q[3];
    const double h = std::max(std::hypot(vx, vy), 1.0);
    const double nx = -uy, ny = ux;  // up in the quad's frame
    const double bx = q[2] - nx * 0.15 * h, by = q[3] - ny * 0.15 * h, half = 0.25 * h;
    return {bx - ux * half, by - uy * half, q[2] + nx * 0.55 * h, q[3] + ny * 0.55 * h, bx + ux * half, by + uy * half};
}

std::string toWinAnsi(std::string_view u) {
    std::string out;
    for (size_t i = 0; i < u.size();) {
        const unsigned char c = static_cast<unsigned char>(u[i]);
        uint32_t cp = 0;
        int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (!len || i + size_t(len) > u.size()) {
            out += '?';
            ++i;
            continue;
        }
        cp = len == 1 ? c : len == 2 ? c & 0x1F : len == 3 ? c & 0x0F : c & 0x07;
        for (int k = 1; k < len; ++k) cp = cp << 6 | (static_cast<unsigned char>(u[i + size_t(k)]) & 0x3F);
        i += size_t(len);
        if (cp == '\r') continue;
        if (cp == '\n' || (cp >= 0x20 && cp < 0x7F) || (cp >= 0xA0 && cp <= 0xFF)) {
            out += char(cp);
            continue;
        }
        if (cp == '\t') {
            out += ' ';
            continue;
        }
        char b = '?';
        for (int k = 0; k < 32; ++k)
            if (kCp1252[k] && kCp1252[k] == cp) b = char(0x80 + k);
        out += b;
    }
    return out;
}

double helveticaWidth(std::string_view s) {
    double w = 0;
    for (char ch : s) {
        const unsigned c = static_cast<unsigned char>(ch);
        w += c >= 32 ? kHelv[c - 32] : 0;
    }
    return w / 1000;
}

std::vector<std::string> wrapHelvetica(std::string_view s, double size, double width) {
    std::vector<std::string> lines;
    const double room = std::max(width, size) / std::max(size, 1e-3);  // in ems
    size_t p = 0;
    for (;;) {
        const size_t nl = std::min(s.find('\n', p), s.size());
        const std::string_view para = s.substr(p, nl - p);
        std::string line;
        size_t q = 0;
        while (q <= para.size() && lines.size() < 10000) {
            size_t e = para.find(' ', q);
            if (e == std::string_view::npos) e = para.size();
            const std::string word(para.substr(q, e - q));
            q = e + 1;
            const std::string joined = line.empty() ? word : line + " " + word;
            if (helveticaWidth(joined) <= room) {
                line = joined;
                continue;
            }
            if (!line.empty()) lines.push_back(line);
            line = word;
            // A word wider than a line: cut where it fits.
            while (line.size() > 1 && helveticaWidth(line) > room) {
                size_t k = 1;
                while (k + 1 < line.size() && helveticaWidth(std::string_view(line).substr(0, k + 1)) <= room) ++k;
                lines.push_back(line.substr(0, k));
                line.erase(0, k);
            }
        }
        lines.push_back(line);
        if (nl >= s.size() || lines.size() >= 10000) break;
        p = nl + 1;
    }
    return lines;
}

bool markupAppearance(const MarkupSpec& m, MarkupAppearance& ap) {
    Out o;
    const double w = std::isfinite(m.width) ? std::clamp(double(m.width), 0.0, 1e3) : 1.0;
    auto okRect = [&] {
        return finite(m.rect[0]) && finite(m.rect[1]) && finite(m.rect[2]) && finite(m.rect[3]) &&
               m.rect[2] > m.rect[0] && m.rect[3] > m.rect[1];
    };
    switch (m.kind) {
        case MarkupKind::Highlight:
        case MarkupKind::Underline:
        case MarkupKind::StrikeOut:
        case MarkupKind::Squiggly: {
            const size_t n = m.quads.size() / 8;
            if (n == 0 || n > kMaxItems) return false;
            for (double v : m.quads)
                if (!finite(v)) return false;
            o.rgb(m.color, m.kind != MarkupKind::Highlight);
            for (size_t i = 0; i < n; ++i) {
                const double* q = &m.quads[i * 8];
                // p(s, t): s along the text from its start, t up from its bottom, both 0..1.
                const double ux = q[2] - q[0], uy = q[3] - q[1], vx = q[6] - q[0], vy = q[7] - q[1];
                auto at = [&](double s, double t, double& x, double& y) {
                    x = q[0] + s * ux + t * vx;
                    y = q[1] + s * uy + t * vy;
                };
                const double h = std::hypot(vx, vy), len = std::hypot(ux, uy);
                if (!(h > 0) || !(len > 0)) continue;
                double x, y;
                if (m.kind == MarkupKind::Highlight) {
                    for (int k = 0; k < 4; ++k) o.op(q[2 * k], q[2 * k + 1], k ? "l" : "m");
                    o.s += "f\n";
                    continue;
                }
                const double lw = std::max(0.5, h / 14);
                o.width(lw);
                if (m.kind == MarkupKind::Squiggly) {
                    const double amp = h / 16, period = std::max(h / 4, 1.0);
                    const int steps = int(std::clamp(std::ceil(len / (period / 2)), 1.0, 4096.0));
                    for (int k = 0; k <= steps; ++k) {
                        const double t = 0.1 + (k % 2 ? amp / h : 0);
                        at(double(k) / steps, t, x, y);
                        o.op(x, y, k ? "l" : "m", lw);
                    }
                } else {
                    const double t = m.kind == MarkupKind::Underline ? 0.12 : 0.42;
                    at(0, t, x, y);
                    o.op(x, y, "m", lw);
                    at(1, t, x, y);
                    o.op(x, y, "l", lw);
                }
                o.s += "S\n";
            }
            break;
        }
        case MarkupKind::File: {
            if (m.points.size() < 2 || !finite(m.points[0]) || !finite(m.points[1])) return false;
            const double x = m.points[0], y = m.points[1] - kFileSize;
            const float dark[3] = {0.2f, 0.2f, 0.2f};
            o.rgb(m.color, false);
            o.rgb(dark, true);
            o.width(1);
            switch (m.icon) {
                case FileIcon::PushPin:
                    // A round head and its needle, leaning left.
                    o.op(x + 9.5, y + 10.5, "m"), o.op(x + 2, y + 2, "l");
                    o.s += "S\n";
                    ellipse(o, x + 7, y + 8, x + 19, y + 20, 0);
                    o.s += "b\n";
                    ellipse(o, x + 11, y + 13, x + 14, y + 16, 0);
                    o.s += "S\n";
                    break;
                case FileIcon::Paperclip:
                    // A wire bent in three loops.
                    o.width(1.6);
                    o.rgb(m.color, true);
                    o.op(x + 13, y + 6, "m");
                    o.op(x + 13, y + 15, "l");
                    o.curve(x + 13, y + 18, x + 8, y + 18, x + 8, y + 15);
                    o.op(x + 8, y + 4, "l");
                    o.curve(x + 8, y, x + 16, y, x + 16, y + 4);
                    o.op(x + 16, y + 16, "l");
                    o.curve(x + 16, y + 21, x + 5, y + 21, x + 5, y + 16);
                    o.op(x + 5, y + 7, "l");
                    o.s += "S\n";
                    break;
                case FileIcon::Graph:
                    // Three bars on an axis.
                    o.op(x + 3, y + 2, "m"), o.op(x + 7, y + 2, "l"), o.op(x + 7, y + 9, "l"), o.op(x + 3, y + 9, "l");
                    o.s += "h b\n";
                    o.op(x + 8.5, y + 2, "m"), o.op(x + 12.5, y + 2, "l"), o.op(x + 12.5, y + 17, "l"),
                        o.op(x + 8.5, y + 17, "l");
                    o.s += "h b\n";
                    o.op(x + 14, y + 2, "m"), o.op(x + 18, y + 2, "l"), o.op(x + 18, y + 12, "l"), o.op(x + 14, y + 12, "l");
                    o.s += "h b\n";
                    o.op(x + 1, y + 19, "m"), o.op(x + 1, y + 1, "l"), o.op(x + 19, y + 1, "l");
                    o.s += "S\n";
                    break;
                case FileIcon::Tag:
                    // A label with a pointed end and a hole.
                    o.op(x + 1, y + 10, "m"), o.op(x + 7, y + 16, "l"), o.op(x + 19, y + 16, "l"), o.op(x + 19, y + 4, "l"),
                        o.op(x + 7, y + 4, "l");
                    o.s += "h b\n";
                    ellipse(o, x + 6, y + 8.5, x + 9, y + 11.5, 0);
                    o.s += "S\n";
                    break;
            }
            o.grow(x, y);
            o.grow(x + kFileSize, y + kFileSize);
            break;
        }
        case MarkupKind::Note: {
            if (m.points.size() < 2 || !finite(m.points[0]) || !finite(m.points[1])) return false;
            const double x = m.points[0], y = m.points[1] - kNoteSize, s = kNoteSize;
            // A speech bubble with three lines of text.
            o.rgb(m.color, false);
            const float dark[3] = {0.25f, 0.25f, 0.25f};
            o.rgb(dark, true);
            o.width(1);
            const double r = 3;
            o.op(x + 1 + r, y + s - 1, "m");
            o.op(x + s - 1 - r, y + s - 1, "l");
            o.curve(x + s - 1, y + s - 1, x + s - 1, y + s - 1, x + s - 1, y + s - 1 - r);
            o.op(x + s - 1, y + 8 + r, "l");
            o.curve(x + s - 1, y + 8, x + s - 1, y + 8, x + s - 1 - r, y + 8);
            o.op(x + 10, y + 8, "l");
            o.op(x + 5, y + 1, "l");
            o.op(x + 6, y + 8, "l");
            o.op(x + 1 + r, y + 8, "l");
            o.curve(x + 1, y + 8, x + 1, y + 8, x + 1, y + 8 + r);
            o.op(x + 1, y + s - 1 - r, "l");
            o.curve(x + 1, y + s - 1, x + 1, y + s - 1, x + 1 + r, y + s - 1);
            o.s += "b\n";
            for (int k = 0; k < 3; ++k) {
                o.op(x + 5, y + 18 - 3.5 * k, "m");
                o.op(x + s - 5, y + 18 - 3.5 * k, "l");
            }
            o.s += "S\n";
            o.grow(x, y);
            o.grow(x + s, y + s);
            break;
        }
        case MarkupKind::FreeText:
        case MarkupKind::Stamp: {
            if (!okRect()) return false;
            const double x0 = m.rect[0], y0 = m.rect[1], x1 = m.rect[2], y1 = m.rect[3];
            const bool stamp = m.kind == MarkupKind::Stamp;
            if (!stamp && m.intent == FreeTextIntent::Callout) {
                const std::vector<double> p = calloutLine(m);
                if (p.size() < 4) return false;
                for (double v : p)
                    if (!finite(v)) return false;
                const double lw = w > 0 ? w : 1, h = lw / 2;
                o.rgb(m.color, true);
                o.width(lw);
                o.s += "1 j 1 J\n";
                double dx = p[0] - p[2], dy = p[1] - p[3];
                const double l = std::hypot(dx, dy);
                if (l > 0) dx /= l, dy /= l;
                const double in = std::min(inset(m.lineStart, lw), l / 2);
                o.op(p[0] - dx * in, p[1] - dy * in, "m", h);
                for (size_t i = 2; i < p.size(); i += 2) o.op(p[i], p[i + 1], "l", h);
                o.s += "S\n";
                o.grow(p[0], p[1], h);
                if (m.hasFill) o.rgb(m.fill, false);
                lineEnd(o, m.lineStart, p[0], p[1], dx, dy, lw, m.hasFill);
            }
            if (m.hasFill) {
                o.rgb(m.fill, false);
                o.op(x0, y0, "m"), o.op(x1, y0, "l"), o.op(x1, y1, "l"), o.op(x0, y1, "l");
                o.s += "f\n";
            }
            if (w > 0) {
                o.rgb(m.color, true);
                o.width(w);
                const double h = w / 2, r = stamp ? std::min({(x1 - x0) / 4, (y1 - y0) / 4, 6.0}) : 0;
                const double a = x0 + h, b = y0 + h, c = x1 - h, d = y1 - h;
                if (r > 0) {
                    const double k = r * (1 - kCircleK);
                    o.op(a + r, b, "m"), o.op(c - r, b, "l");
                    o.curve(c - k, b, c, b + k, c, b + r);
                    o.op(c, d - r, "l");
                    o.curve(c, d - k, c - k, d, c - r, d);
                    o.op(a + r, d, "l");
                    o.curve(a + k, d, a, d - k, a, d - r);
                    o.op(a, b + r, "l");
                    o.curve(a, b + k, a + k, b, a + r, b);
                    o.s += "s\n";
                } else {
                    o.op(a, b, "m"), o.op(c, b, "l"), o.op(c, d, "l"), o.op(a, d, "l");
                    o.s += "s\n";
                }
            }
            o.grow(x0, y0);
            o.grow(x1, y1);
            const double pad = w + 2;
            const double room = x1 - x0 - 2 * pad;
            if (!m.text.empty() && room > 0) {
                double size = std::clamp(double(std::isfinite(m.fontSize) ? m.fontSize : 12), 1.0, 1000.0);
                std::vector<std::string> lines;
                std::string second;  // a stamp's second line (who, when): smaller, under the first
                if (stamp) {
                    // One line, as large as the box allows.
                    const size_t nl = m.text.find('\n');
                    lines.push_back(m.text.substr(0, nl));
                    if (nl != std::string::npos) second = m.text.substr(nl + 1, m.text.find('\n', nl + 1) - nl - 1);
                    const double tw = std::max(helveticaWidth(lines[0]), 0.1);
                    size = std::min(0.85 * room / tw, 0.75 * (y1 - y0 - 2 * pad) * (second.empty() ? 1 : 0.62));
                } else {
                    lines = wrapHelvetica(m.text, size, room);
                }
                if (size > 0) {
                    o.s += "q\n";
                    o.num(x0), o.num(y0), o.num(x1 - x0), o.num(y1 - y0);
                    o.s += "re W n\n";
                    o.rgb(m.color, false);
                    if (stamp && !second.empty()) {
                        const double size2 =
                            std::min(0.85 * room / std::max(helveticaWidth(second), 0.1), 0.42 * size);
                        // Capitals 0.72 of the size high, 0.35 of the first size between the lines.
                        const double block = 0.72 * size + 0.35 * size + 0.72 * size2;
                        const double base1 = (y0 + y1) / 2 + block / 2 - 0.72 * size;
                        const double base2 = base1 - 0.35 * size - 0.72 * size2;
                        text(o, lines, x0 + pad, base1 + 0.9 * size, size, size, room, 1);
                        text(o, {second}, x0 + pad, base2 + 0.9 * size2, size2, size2, room, 1);
                    } else {
                        const double top = stamp ? (y0 + y1) / 2 + size * 0.45 + size * 0.1 : y1 - pad;
                        text(o, lines, x0 + pad, top, size, size * 1.17, room, stamp ? 1 : std::clamp(m.align, 0, 2));
                    }
                    o.s += "Q\n";
                    ap.usesFont = true;
                }
            }
            break;
        }
        case MarkupKind::Caret: {
            double p[6];
            if (m.points.size() == 6) {
                std::copy(m.points.begin(), m.points.end(), p);
            } else {
                if (!okRect()) return false;
                const double x0 = m.rect[0], y0 = m.rect[1], x1 = m.rect[2], y1 = m.rect[3];
                const double q[6] = {x0, y0, (x0 + x1) / 2, y1, x1, y0};
                std::copy(q, q + 6, p);
            }
            for (double v : p)
                if (!finite(v)) return false;
            // Sides bowed in towards the middle of the base.
            const double mx = (p[0] + p[4]) / 2, my = (p[1] + p[5]) / 2;
            auto bow = [&](double ax, double ay, double bx, double by, double& cx, double& cy) {
                cx = (ax + bx) / 2 + ((mx - (ax + bx) / 2)) * 0.35;
                cy = (ay + by) / 2 + ((my - (ay + by) / 2)) * 0.35;
            };
            double c1x, c1y, c2x, c2y;
            bow(p[0], p[1], p[2], p[3], c1x, c1y);
            bow(p[2], p[3], p[4], p[5], c2x, c2y);
            o.rgb(m.color, false);
            o.op(p[0], p[1], "m");
            o.curve(c1x, c1y, c1x, c1y, p[2], p[3]);
            o.curve(c2x, c2y, c2x, c2y, p[4], p[5]);
            o.s += "h f\n";
            o.grow(p[0], p[1]), o.grow(p[4], p[5]);
            break;
        }
        case MarkupKind::Square:
        case MarkupKind::Circle: {
            if (!okRect()) return false;
            const double h = w / 2;
            const double a = m.rect[0] + h, b = m.rect[1] + h, c = std::max(a, m.rect[2] - h), d = std::max(b, m.rect[3] - h);
            if (m.hasFill) o.rgb(m.fill, false);
            o.rgb(m.color, true);
            o.width(w);
            if (m.kind == MarkupKind::Square) {
                o.op(a, b, "m", h), o.op(c, b, "l", h), o.op(c, d, "l", h), o.op(a, d, "l", h);
            } else {
                ellipse(o, a, b, c, d, h);
            }
            o.s += m.hasFill ? (w > 0 ? "b\n" : "f\n") : (w > 0 ? "s\n" : "n\n");
            o.grow(m.rect[0], m.rect[1]);
            o.grow(m.rect[2], m.rect[3]);
            break;
        }
        case MarkupKind::Line:
        case MarkupKind::Polygon:
        case MarkupKind::PolyLine: {
            const size_t n = m.points.size() / 2;
            const bool line = m.kind == MarkupKind::Line;
            if (n < 2 || n > kMaxItems || (m.kind == MarkupKind::Polygon && n < 3)) return false;
            for (double v : m.points)
                if (!finite(v)) return false;
            const size_t count = line ? 2 : n;
            if (m.hasFill) o.rgb(m.fill, false);
            o.rgb(m.color, true);
            o.width(std::max(w, 0.0));
            o.s += "1 j 1 J\n";
            const double h = std::max(w, 0.0) / 2;
            std::vector<double> p(m.points.begin(), m.points.begin() + std::ptrdiff_t(2 * count));
            const bool ends = m.kind != MarkupKind::Polygon;
            auto unit = [&](size_t from, size_t to, double& dx, double& dy) {
                dx = p[2 * to] - p[2 * from];
                dy = p[2 * to + 1] - p[2 * from + 1];
                const double l = std::hypot(dx, dy);
                if (l > 0) dx /= l, dy /= l;
                return l;
            };
            double sx = 0, sy = 0, ex = 0, ey = 0;
            if (ends) {
                // Shorten the ends under closed endings.
                const double ls = unit(1, 0, sx, sy), le = unit(count - 2, count - 1, ex, ey);
                const double is = std::min(inset(m.lineStart, w), ls / 2), ie = std::min(inset(m.lineEnd, w), le / 2);
                std::vector<double> q = p;
                q[0] -= sx * is, q[1] -= sy * is;
                q[2 * count - 2] -= ex * ie, q[2 * count - 1] -= ey * ie;
                for (size_t i = 0; i < count; ++i) o.op(q[2 * i], q[2 * i + 1], i ? "l" : "m", h);
                o.s += "S\n";
                for (size_t i = 0; i < count; ++i) o.grow(p[2 * i], p[2 * i + 1], h);
                lineEnd(o, m.lineStart, p[0], p[1], sx, sy, w, m.hasFill);
                lineEnd(o, m.lineEnd, p[2 * count - 2], p[2 * count - 1], ex, ey, w, m.hasFill);
            } else {
                for (size_t i = 0; i < count; ++i) o.op(p[2 * i], p[2 * i + 1], i ? "l" : "m", h);
                o.s += m.hasFill ? (w > 0 ? "b\n" : "f\n") : "s\n";
            }
            break;
        }
    }
    if (!(o.x0 <= o.x1 && o.y0 <= o.y1)) return false;
    const double margin = 1;
    ap.content = std::move(o.s);
    ap.bbox[0] = o.x0 - margin;
    ap.bbox[1] = o.y0 - margin;
    ap.bbox[2] = o.x1 + margin;
    ap.bbox[3] = o.y1 + margin;
    return true;
}

}  // namespace leyenda
