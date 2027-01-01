// Fidelity of the rasterizer against exact coverage: seeded random fills, curves, strokes and clips, each pixel's
// coverage compared with the exact area of the shape inside it. Exact coverage comes from a reference written here:
// the plane is cut into vertical strips at every vertex, crossing and pixel column, inside which no two edges
// cross; the winding of each fill is counted up each strip, and the trapezoids where the shape is inside are
// integrated row by row. Curves are cut into many short chords (far below the rasterizer's
// tolerance) and strokes become the union of their pieces (segments, joins, caps), as ISO 32000 8.5.3.2 draws them.
//
// LEYENDA_FIDELITY_SEEDS=N runs N seeds per kind instead of the few of the normal suite, and prints each kind's
// worst cases; the kinds held at today's level (see below) are then checked on their edge bias only.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "check.h"
#include "color/color.h"
#include "content/interpreter.h"
#include "displaylist/display_list.h"
#include "font/font.h"
#include "image/image.h"
#include "pdf_builder.h"
#include "raster/raster.h"
#include "syntax/document.h"

using namespace leyenda;
using leyenda::test::PdfBuilder;

namespace {

class OwnedBytes final : public ByteSource {
public:
    explicit OwnedBytes(std::string s) : s_(std::move(s)) {}
    const uint8_t* data() const override { return reinterpret_cast<const uint8_t*>(s_.data()); }
    size_t size() const override { return s_.size(); }

private:
    std::string s_;
};

constexpr double kPi = 3.14159265358979323846;
constexpr int kSide = 100;  // a 100 pt page drawn 100 px wide: device x = x, y = 100 - y

struct P {
    double x, y;
};
using Poly = std::vector<P>;  // closed

// A region: polygons with a fill rule, optionally intersected with a clip (polygons and its rule).
struct Region {
    std::vector<Poly> fill;
    bool evenOdd = false;
    std::vector<Poly> clip;
    bool clipEvenOdd = false;
};

// ---- exact coverage --------------------------------------------------------------------------

struct Seg {
    double x0, y0, x1, y1;  // x0 < x1 (vertical edges dropped: they bound strips, add no area)
    int dir;                // +1 if the polygon goes left to right along it, else -1
    int set;                // 0 fill, 1 clip
};

// The integral over x in [0, w] of clamp(y0 + (y1 - y0) x / w, lo, hi).
double clampIntegral(double y0, double y1, double w, double lo, double hi) {
    if (w <= 0) return 0;
    if (y0 > y1) std::swap(y0, y1);  // the integral of a clamped line does not depend on its direction
    if (y1 <= lo) return lo * w;
    if (y0 >= hi) return hi * w;
    const double d = y1 - y0;
    if (d < 1e-300) return std::clamp(y0, lo, hi) * w;
    const double ta = std::clamp((lo - y0) / d, 0.0, 1.0), tb = std::clamp((hi - y0) / d, 0.0, 1.0);
    // [0, ta]: lo; [ta, tb]: the line; [tb, 1]: hi
    const double ya = y0 + d * ta, yb = y0 + d * tb;
    return w * (lo * ta + 0.5 * (ya + yb) * (tb - ta) + hi * (1 - tb));
}

// Exact coverage of region r on a W x H pixel grid (device coordinates, y down).
std::vector<double> exactCoverage(const Region& r, int W, int H) {
    std::vector<Seg> segs;
    auto add = [&](const std::vector<Poly>& ps, int set) {
        for (const Poly& p : ps)
            for (size_t i = 0; i < p.size(); ++i) {
                P a = p[i], b = p[(i + 1) % p.size()];
                if (a.x == b.x) continue;
                const int dir = a.x < b.x ? 1 : -1;
                if (a.x > b.x) std::swap(a, b);
                segs.push_back({a.x, a.y, b.x, b.y, dir, set});
            }
    };
    add(r.fill, 0);
    const bool clipped = !r.clip.empty();
    if (clipped) add(r.clip, 1);
    std::vector<double> xs;
    for (int x = 0; x <= W; ++x) xs.push_back(x);
    for (const Seg& s : segs) xs.push_back(s.x0), xs.push_back(s.x1);
    // crossings
    for (size_t i = 0; i < segs.size(); ++i)
        for (size_t j = i + 1; j < segs.size(); ++j) {
            const Seg &a = segs[i], &b = segs[j];
            const double lo = std::max(a.x0, b.x0), hi = std::min(a.x1, b.x1);
            if (lo >= hi) continue;
            auto ya = [&](double x) { return a.y0 + (a.y1 - a.y0) * (x - a.x0) / (a.x1 - a.x0); };
            auto yb = [&](double x) { return b.y0 + (b.y1 - b.y0) * (x - b.x0) / (b.x1 - b.x0); };
            const double d0 = ya(lo) - yb(lo), d1 = ya(hi) - yb(hi);
            if ((d0 < 0 && d1 > 0) || (d0 > 0 && d1 < 0)) xs.push_back(lo + (hi - lo) * d0 / (d0 - d1));
        }
    std::sort(xs.begin(), xs.end());
    xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
    std::vector<double> cov(size_t(W) * H, 0.0);
    struct Cut {
        double ya, yb, ym;
        int dir, set;
    };
    std::vector<Cut> cuts;
    for (size_t k = 0; k + 1 < xs.size(); ++k) {
        const double xa = xs[k], xb = xs[k + 1], w = xb - xa;
        if (w < 1e-12 || xb <= 0 || xa >= W) continue;
        const int col = int(std::floor(0.5 * (xa + xb)));
        if (col < 0 || col >= W) continue;
        cuts.clear();
        for (const Seg& s : segs) {
            if (s.x0 > xa || s.x1 < xb) continue;
            auto y = [&](double x) { return s.y0 + (s.y1 - s.y0) * (x - s.x0) / (s.x1 - s.x0); };
            const double ya = y(xa), yb = y(xb);
            cuts.push_back({ya, yb, 0.5 * (ya + yb), s.dir, s.set});
        }
        std::sort(cuts.begin(), cuts.end(), [](const Cut& a, const Cut& b) { return a.ym < b.ym; });
        int wf = 0, wc = 0;
        auto inside = [&] {
            const bool f = r.evenOdd ? (wf & 1) : wf != 0;
            const bool c = !clipped || (r.clipEvenOdd ? (wc & 1) : wc != 0);
            return f && c;
        };
        for (size_t i = 0; i + 1 < cuts.size(); ++i) {
            (cuts[i].set ? wc : wf) += cuts[i].dir;
            if (!inside()) continue;
            const Cut &top = cuts[i], &bot = cuts[i + 1];
            const int r0 = std::max(0, int(std::floor(std::min(top.ya, top.yb))));
            const int r1 = std::min(H, int(std::ceil(std::max(bot.ya, bot.yb))));
            for (int row = r0; row < r1; ++row) {
                const double a = clampIntegral(bot.ya, bot.yb, w, row, row + 1) - clampIntegral(top.ya, top.yb, w, row, row + 1);
                if (a > 0) cov[size_t(row) * W + col] += a;
            }
        }
    }
    return cov;
}

// ---- shapes ---------------------------------------------------------------------------------

struct Shape {
    std::string content;  // PDF content, page coordinates
    Region exact;         // the same in device coordinates
    std::string what;
};

P dev(P p) { return {p.x, kSide - p.y}; }

double signedArea(const Poly& p) {
    double a = 0;
    for (size_t i = 0; i < p.size(); ++i) {
        const P &u = p[i], &v = p[(i + 1) % p.size()];
        a += u.x * v.y - v.x * u.y;
    }
    return 0.5 * a;
}

void ccw(Poly& p) {
    if (signedArea(p) < 0) std::reverse(p.begin(), p.end());
}

P bez(P a, P b, P c, P d, double t) {
    const double u = 1 - t;
    return {u * u * u * a.x + 3 * u * u * t * b.x + 3 * u * t * t * c.x + t * t * t * d.x,
            u * u * u * a.y + 3 * u * u * t * b.y + 3 * u * t * t * c.y + t * t * t * d.y};
}

std::string num(double v) {
    char b[32];
    snprintf(b, sizeof b, "%.4f", v);
    return b;
}

// Coordinates go into the content rounded to 4 decimals: the exact shape uses the same rounded values.
double r4(double v) { return std::round(v * 1e4) / 1e4; }
P r4(P p) { return {r4(p.x), r4(p.y)}; }

// mt19937_64's sequence is fixed by the standard, its distributions are not: the same seed gives the same shapes
// with every standard library only through these.
struct Rng {
    std::mt19937_64 g;
    explicit Rng(uint64_t s) : g(s) {}
    double u(double a, double b) { return a + (b - a) * double(g() >> 11) * 0x1p-53; }
    int i(int a, int b) { return a + int(g() % uint64_t(b - a + 1)); }
    template <class T>
    void shuffle(std::vector<T>& v) {
        for (size_t k = v.size(); k > 1; --k) std::swap(v[k - 1], v[size_t(g() % k)]);
    }
};

// A polygon of n vertices around (cx, cy), radii in [r0, r1]; 'tangle' shuffles the order (self-crossing).
Poly randomPolygon(Rng& R, double cx, double cy, double r0, double r1, int n, bool tangle) {
    Poly p;
    for (int k = 0; k < n; ++k) {
        const double a = 2 * kPi * (k + R.u(0, 0.8)) / n, rr = R.u(r0, r1);
        p.push_back(r4(P{cx + rr * std::cos(a), cy + rr * std::sin(a)}));
    }
    if (tangle) R.shuffle(p);
    return p;
}

std::string pathOf(const Poly& p) {
    std::string s = num(p[0].x) + " " + num(p[0].y) + " m ";
    for (size_t k = 1; k < p.size(); ++k) s += num(p[k].x) + " " + num(p[k].y) + " l ";
    return s + "h ";
}

Poly toDev(const Poly& p) {
    Poly q;
    for (P v : p) q.push_back(dev(v));
    return q;
}

// Fills: random polygons with either rule. 'simple': one polygon whose edges do not cross; otherwise up to three,
// which may overlap, each possibly self-crossing.
Shape fillPolygons(Rng& R, bool simple) {
    Shape s;
    const bool eo = R.i(0, 1);
    const int count = simple ? 1 : R.i(2, 3);
    for (int k = 0; k < count; ++k) {
        const Poly p = randomPolygon(R, R.u(25, 75), R.u(25, 75), R.u(3, 10), R.u(12, 30), R.i(3, 12), !simple && R.i(0, 1) == 0);
        s.content += pathOf(p);
        s.exact.fill.push_back(toDev(p));
    }
    s.content = "0 g " + s.content + (eo ? "f* " : "f ");
    s.exact.evenOdd = eo;
    s.what = std::string(simple ? "polygon " : "polygons ") + (eo ? "even-odd" : "non-zero");
    return s;
}
Shape simplePolygon(Rng& R) { return fillPolygons(R, true); }
Shape overlappingPolygons(Rng& R) { return fillPolygons(R, false); }

// Curves: one circle of random size made of 3 to 9 Bezier arcs ('circle'), or up to three closed outlines of cubic
// curves through random points around a centre, whose random control points can make loops (blobs).
Shape fillCurves(Rng& R, bool circle, double rmin = 2.5, double rmax = 25) {
    Shape s;
    const bool eo = R.i(0, 1);
    const int count = circle ? 1 : R.i(1, 3);
    for (int k = 0; k < count; ++k) {
        const double cx = R.u(20, 80), cy = R.u(20, 80);
        const int n = R.i(3, 9);
        const double rad = circle ? R.u(rmin, rmax) : 0;
        std::vector<P> on, c1, c2;
        for (int j = 0; j < n; ++j) {
            const double a = 2 * kPi * j / n, rr = circle ? rad : R.u(4, 25);
            on.push_back(r4(P{cx + rr * std::cos(a), cy + rr * std::sin(a)}));
        }
        for (int j = 0; j < n; ++j) {
            const P a = on[size_t(j)], b = on[size_t((j + 1) % n)];
            if (circle) {
                const double th = 2 * kPi / n, h = 4.0 / 3 * std::tan(th / 4) * rad, a0 = th * j, a1 = a0 + th;
                c1.push_back(r4(P{a.x - h * std::sin(a0), a.y + h * std::cos(a0)}));
                c2.push_back(r4(P{b.x + h * std::sin(a1), b.y - h * std::cos(a1)}));
            } else {
                c1.push_back(r4(P{a.x + R.u(-12, 12), a.y + R.u(-12, 12)}));
                c2.push_back(r4(P{b.x + R.u(-12, 12), b.y + R.u(-12, 12)}));
            }
        }
        std::string path = num(on[0].x) + " " + num(on[0].y) + " m ";
        Poly flat{on[0]};
        for (int j = 0; j < n; ++j) {
            const P b = on[size_t((j + 1) % n)];
            path += num(c1[size_t(j)].x) + " " + num(c1[size_t(j)].y) + " " + num(c2[size_t(j)].x) + " " + num(c2[size_t(j)].y) +
                    " " + num(b.x) + " " + num(b.y) + " c ";
            for (int t = 1; t <= 256; ++t) flat.push_back(bez(on[size_t(j)], c1[size_t(j)], c2[size_t(j)], b, t / 256.0));
        }
        flat.pop_back();  // back at the start
        s.content += path + "h ";
        s.exact.fill.push_back(toDev(flat));
    }
    s.content = "0 g " + s.content + (eo ? "f* " : "f ");
    s.exact.evenOdd = eo;
    s.what = std::string(circle ? "circle " : "blobs ") + (eo ? "even-odd" : "non-zero");
    return s;
}
Shape circle(Rng& R) { return fillCurves(R, true); }
Shape dot(Rng& R) { return fillCurves(R, true, 0.6, 2.5); }  // 0.4 to 4 px radius after the scale
Shape blobs(Rng& R) { return fillCurves(R, false); }

// The pieces of a stroke of polyline p (width w, caps 0 butt / 1 round / 2 square, joins 0 miter / 1 round /
// 2 bevel, miter limit ml), each counter-clockwise: their non-zero union is the stroke.
std::vector<Poly> strokePieces(const Poly& p, bool closed, double w, int cap, int join, double ml) {
    std::vector<Poly> out;
    const double h = 0.5 * w;
    auto disc = [&](P c) {
        Poly d;
        for (int k = 0; k < 512; ++k) d.push_back({c.x + h * std::cos(2 * kPi * k / 512), c.y + h * std::sin(2 * kPi * k / 512)});
        out.push_back(d);
    };
    const size_t n = p.size(), segsN = closed ? n : n - 1;
    auto dirOf = [&](size_t i) {
        const P a = p[i], b = p[(i + 1) % n];
        const double l = std::hypot(b.x - a.x, b.y - a.y);
        return P{(b.x - a.x) / l, (b.y - a.y) / l};
    };
    for (size_t i = 0; i < segsN; ++i) {
        const P a = p[i], b = p[(i + 1) % n], d = dirOf(i), nn{-d.y * h, d.x * h};
        Poly q{{a.x + nn.x, a.y + nn.y}, {a.x - nn.x, a.y - nn.y}, {b.x - nn.x, b.y - nn.y}, {b.x + nn.x, b.y + nn.y}};
        ccw(q);
        out.push_back(q);
    }
    // joins at inner vertices (every vertex of a closed path)
    for (size_t v = closed ? 0 : 1; v < (closed ? n : n - 1); ++v) {
        const P c = p[v], d0 = dirOf((v + n - 1) % n), d1 = dirOf(v);
        const double cross = d0.x * d1.y - d0.y * d1.x;
        if (std::fabs(cross) < 1e-12 && d0.x * d1.x + d0.y * d1.y > 0) continue;  // straight on
        if (join == 1) {
            disc(c);
            continue;
        }
        // the outer side: left normals if turning right (cross < 0), else right normals
        const double s = cross < 0 ? 1 : -1;
        const P n0{-d0.y * h * s, d0.x * h * s}, n1{-d1.y * h * s, d1.x * h * s};
        Poly tri{c, {c.x + n0.x, c.y + n0.y}, {c.x + n1.x, c.y + n1.y}};
        if (join == 0) {
            const double cosT = std::clamp(-(d0.x * d1.x + d0.y * d1.y), -1.0, 1.0);  // angle between the segments
            const double theta = std::acos(cosT);
            if (theta > 1e-9 && 1 / std::sin(theta / 2) <= ml) {
                // miter tip: along the bisector of the two outer normals, at h / cos(half the turn)
                const P m{n0.x + n1.x, n0.y + n1.y};
                const double ml2 = std::hypot(m.x, m.y), len = h / std::sin(theta / 2);
                tri = {c, {c.x + n0.x, c.y + n0.y}, {c.x + m.x / ml2 * len, c.y + m.y / ml2 * len}, {c.x + n1.x, c.y + n1.y}};
            }
        }
        ccw(tri);
        out.push_back(tri);
    }
    if (!closed) {
        for (int e = 0; e < 2; ++e) {
            const P c = e ? p[n - 1] : p[0];
            P d = e ? dirOf(n - 2) : dirOf(0);
            if (!e) d = {-d.x, -d.y};  // outward
            if (cap == 1) disc(c);
            if (cap == 2) {
                const P nn{-d.y * h, d.x * h};
                Poly q{{c.x + nn.x, c.y + nn.y}, {c.x - nn.x, c.y - nn.y}, {c.x - nn.x + d.x * h, c.y - nn.y + d.y * h},
                       {c.x + nn.x + d.x * h, c.y + nn.y + d.y * h}};
                ccw(q);
                out.push_back(q);
            }
        }
    }
    return out;
}

// Strokes: an open or closed polyline, random caps and joins, 2.2 px wide or more in device space: lines up to 2 px
// wide are drawn without caps and joins by design.
Shape strokePolyline(Rng& R) {
    Shape s;
    const bool closed = R.i(0, 3) == 0;
    const int n = R.i(2, 7);
    Poly p;
    for (int k = 0; k < n; ++k) {
        P q = r4(P{R.u(15, 85), R.u(15, 85)});
        if (!p.empty() && std::hypot(q.x - p.back().x, q.y - p.back().y) < 3) continue;
        p.push_back(q);
    }
    if (p.size() < 2) p.push_back(r4(P{p[0].x + 10, p[0].y + 7}));
    const double w = r4(R.u(3.7, 10)), ml = r4(R.u(1.5, 6));
    const int cap = R.i(0, 2), join = R.i(0, 2);
    std::string path = num(p[0].x) + " " + num(p[0].y) + " m ";
    for (size_t k = 1; k < p.size(); ++k) path += num(p[k].x) + " " + num(p[k].y) + " l ";
    if (closed && p.size() > 2) path += "h ";
    s.content = "0 G " + num(w) + " w " + std::to_string(cap) + " J " + std::to_string(join) + " j " + num(ml) + " M " + path + "S ";
    for (Poly& q : strokePieces(toDev(p), closed && p.size() > 2, w, cap, join, ml)) {
        ccw(q);
        s.exact.fill.push_back(q);
    }
    char b[96];
    snprintf(b, sizeof b, "stroke w %.2f cap %d join %d ml %.2f%s", w, cap, join, ml, closed && p.size() > 2 ? " closed" : "");
    s.what = b;
    return s;
}

// A simple polygon or a circle inside a clip of a random polygon, simple or self-crossing ('tangle'), either rule for each.
Shape clipped(Rng& R, bool tangle) {
    Shape s = R.i(0, 1) ? fillPolygons(R, true) : fillCurves(R, true);
    const bool eo = R.i(0, 1);
    const Poly c = randomPolygon(R, R.u(35, 65), R.u(35, 65), R.u(8, 20), R.u(20, 40), R.i(3, 8), tangle);
    s.content = pathOf(c) + (eo ? "W* n " : "W n ") + s.content;
    s.exact.clip.push_back(toDev(c));
    s.exact.clipEvenOdd = eo;
    s.what = (tangle ? "tangled clip, " : "clip, ") + s.what;
    return s;
}
Shape simpleClip(Rng& R) { return clipped(R, false); }
Shape tangledClip(Rng& R) { return clipped(R, true); }

// Each shape drawn under a random matrix (scale, turn, sub-pixel offset): the exact shape takes the same matrix.
void transform(Shape& s, Rng& R) {
    const double sc = R.u(0.6, 1.6), a = R.u(0, 2 * kPi);
    const double m[6] = {r4(sc * std::cos(a)), r4(sc * std::sin(a)), r4(-sc * std::sin(a)), r4(sc * std::cos(a)), 0, 0};
    // keep the page centre in place, then a sub-pixel offset
    const double e = r4(50 - (m[0] * 50 + m[2] * 50) + R.u(-0.5, 0.5)), f = r4(50 - (m[1] * 50 + m[3] * 50) + R.u(-0.5, 0.5));
    s.content = num(m[0]) + " " + num(m[1]) + " " + num(m[2]) + " " + num(m[3]) + " " + num(e) + " " + num(f) + " cm " + s.content;
    auto xf = [&](std::vector<Poly>& ps) {
        for (Poly& p : ps)
            for (P& v : p) {
                const P q{v.x, kSide - v.y};  // back to page space
                const P t{m[0] * q.x + m[2] * q.y + e, m[1] * q.x + m[3] * q.y + f};
                v = {t.x, kSide - t.y};
            }
    };
    xf(s.exact.fill);
    xf(s.exact.clip);
}

// ---- rendering --------------------------------------------------------------------------------

std::vector<double> renderCoverage(const std::string& content, bool thinFull) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R >>");
    b.add("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream");
    const std::string pdf = b.build();
    std::string err;
    std::unique_ptr<Document> doc = Document::open(std::make_unique<OwnedBytes>(pdf), err, "");
    if (!doc || doc->pageCount() == 0) return {};
    FontStore fonts(LEYENDA_TEST_FONT_DIR);
    ColorStore color(*doc, ColorOptions{});
    ImageStore images;
    images.color = &color;
    InterpOptions io;
    io.fonts = &fonts;
    io.images = &images;
    io.color = &color;
    PageDL pd;
    const Page pg = doc->page(0);
    interpretPage(*doc, pg, pd, io);
    compactDL(pd);
    const Viewport vp = fitViewport(pd, pg.rotate, kSide, 0);
    if (vp.w != kSide || vp.h != kSide) return {};
    std::vector<uint32_t> px(size_t(kSide) * kSide, 0xffffffffu);
    RasterOptions ro;
    ro.threads = 1;
    ro.thinFull = thinFull;
    PageIndex ix;
    buildIndex(pd, ix);
    rasterize(pd, vp, px.data(), ro, nullptr, &ix);
    std::vector<double> c(px.size());
    for (size_t k = 0; k < px.size(); ++k) c[k] = (255 - double(px[k] & 255)) / 255.0;
    return c;
}

struct Score {
    double inkRatio = 1, maxErr = 0, edgeBias = 0, edgeAbs = 0, wOurs = 0, wExact = 0;
    int edges = 0, worst = -1;
};

Score compare(const std::vector<double>& ours, const std::vector<double>& exact) {
    Score s;
    double si = 0, se = 0, bias = 0, absE = 0;
    for (size_t k = 0; k < exact.size(); ++k) {
        const double e = std::min(exact[k], 1.0), d = ours[k] - e;
        si += ours[k], se += e;
        if (std::fabs(d) > s.maxErr) s.worst = int(k), s.wOurs = ours[k], s.wExact = e;
        s.maxErr = std::max(s.maxErr, std::fabs(d));
        if (e > 1e-6 && e < 1 - 1e-6) bias += d, absE += std::fabs(d), ++s.edges;
    }
    s.inkRatio = 1 + (si - se) / std::max(se, 100.0);  // relative error, against at least 100 px^2
    s.edgeBias = s.edges ? bias / s.edges * 255 : 0;
    s.edgeAbs = s.edges ? absE / s.edges * 255 : 0;
    s.maxErr *= 255;
    return s;
}

const char* seedsVariable() {
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)  // getenv: read in the test's own thread
#endif
    return std::getenv("LEYENDA_FIDELITY_SEEDS");
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
}

int seedsPerKind() {
    const char* e = seedsVariable();
    return e && std::atoi(e) > 0 ? std::atoi(e) : 8;
}

struct Kind {
    const char* name;
    Shape (*make)(Rng&);
    // bounds: |ink ratio - 1| per shape, max pixel error (levels), |edge bias| over all seeds of the kind (levels)
    double ink, maxErr, bias;
    bool held = false;  // held at today's level: in a long run only its edge bias is checked, its worst cases reported
};

}  // namespace

TEST_CASE("fidelity: the reference coverage is exact on shapes of known area") {
    // A unit square at a sub-pixel offset, a triangle, a self-crossing bow-tie (non-zero and even-odd), and a
    // clip: their pixel sums are their areas.
    Region sq;
    sq.fill.push_back({{10.3, 20.6}, {30.3, 20.6}, {30.3, 45.6}, {10.3, 45.6}});
    auto sum = [](const std::vector<double>& c) {
        double s = 0;
        for (double v : c) s += v;
        return s;
    };
    std::vector<double> c = exactCoverage(sq, kSide, kSide);
    CHECK(std::fabs(sum(c) - 500) < 1e-9);
    CHECK(std::fabs(c[size_t(20) * kSide + 10] - 0.7 * 0.4) < 1e-9);
    Region tri;
    tri.fill.push_back({{5, 5}, {65.5, 12.25}, {20.75, 70}});
    CHECK(std::fabs(sum(exactCoverage(tri, kSide, kSide)) - std::fabs(signedArea(tri.fill[0]))) < 1e-9);
    Region bow;
    bow.fill.push_back({{10, 10}, {50, 50}, {50, 10}, {10, 50}});  // two triangles of 400 each
    CHECK(std::fabs(sum(exactCoverage(bow, kSide, kSide)) - 800) < 1e-9);
    Region twice;  // the same square twice: non-zero covers it once, even-odd not at all
    twice.fill = {sq.fill[0], sq.fill[0]};
    CHECK(std::fabs(sum(exactCoverage(twice, kSide, kSide)) - 500) < 1e-9);
    twice.evenOdd = true;
    CHECK(sum(exactCoverage(twice, kSide, kSide)) < 1e-9);
    Region cl = sq;
    cl.clip.push_back({{0, 0}, {20.3, 0}, {20.3, 100}, {0, 100}});
    CHECK(std::fabs(sum(exactCoverage(cl, kSide, kSide)) - 250) < 1e-9);
}

TEST_CASE("fidelity: seeded random shapes match their exact coverage") {
    // Bounds from what the rasterizer achieves today (chords that keep a curve's area, curves at 0.1 px), with
    // margin over 3000 seeds of each kind in both thin modes: each shape's ink against its exact area (relative,
    // against at least 100 px^2), the worst pixel, and over all seeds of a kind the mean signed error of the edge
    // pixels (exact coverage strictly between 0 and 1), which must stay near 0 (looser where the few seeds of the
    // normal suite leave it noisy).
    //
    // The first three kinds have no self-overlap and are held tight. The last four have edges of one path that
    // overlap or cross inside a pixel (overlapping subpaths, loops, self-crossing clips, the joins and round caps
    // of strokes), where the rasterizer sums the edges' areas instead of resolving the winding per point: single
    // pixels are off by up to the full range there. Those kinds are held at today's level, on ink and edge bias
    // only, as a guard against regressions, not as a statement that they are right; tighten them when the winding
    // is resolved per sample. 'dot' (circles of 0.4 to 4 px radius) is held at today's level too: a curve
    // flattened to a single chord keeps the chord's loss, so dots of a few pixels lose up to a tenth of their ink.
    const Kind kinds[] = {
        {"polygon", simplePolygon, 0.001, 3, 0.1},
        {"circle", circle, 0.003, 28, 0.4},
        {"clip", simpleClip, 0.005, 28, 0.3},
        {"dot", dot, 0.012, 34, 4, true},
        {"polygons", overlappingPolygons, 0.04, 255, 0.5, true},
        {"blobs", blobs, 0.03, 255, 0.3, true},
        {"tangled", tangledClip, 0.025, 255, 1.0, true},
        {"strokes", strokePolyline, 0.1, 255, 2.5, true},
    };
    const int seeds = seedsPerKind();
    const bool verbose = seedsVariable() != nullptr;
    for (const Kind& k : kinds) {
        double biasSum = 0, absSum = 0, worstInk = 0, worstPx = 0;
        int edges = 0;
        for (int i = 0; i < seeds; ++i) {
            const uint64_t seed = 0x5eed0000ull + uint64_t(i) * 7919 + uint64_t(k.name[0]) * 131 + uint64_t(k.name[1]);
            Rng R(seed);
            Shape s = k.make(R);
            transform(s, R);
            // A clip is a coverage mask that multiplies the fill's coverage, in this rasterizer as in the mature
            // readers: where a clip edge and a fill edge cross inside a pixel the product is not the area of the
            // intersection (a fill and a clip covering opposite halves of a pixel give a quarter, not nothing). The
            // reference follows that definition: exact fill coverage times exact clip coverage.
            std::vector<double> exact = exactCoverage(Region{s.exact.fill, s.exact.evenOdd, {}, false}, kSide, kSide);
            if (!s.exact.clip.empty()) {
                const std::vector<double> mask = exactCoverage(Region{s.exact.clip, s.exact.clipEvenOdd, {}, false}, kSide, kSide);
                for (size_t q = 0; q < exact.size(); ++q) exact[q] = std::min(exact[q], 1.0) * std::min(mask[q], 1.0);
            }
            for (bool thin : {true, false}) {
                const std::vector<double> ours = renderCoverage(s.content, thin);
                CHECK(ours.size() == exact.size());
                if (ours.size() != exact.size()) continue;
                const Score sc = compare(ours, exact);
                const std::string tag = std::string(k.name) + " seed " + std::to_string(i) + (thin ? "" : " (thin off)") + " (" + s.what + ")";
                const bool loose = verbose && k.held;
                const bool inkOk = loose || std::fabs(sc.inkRatio - 1) <= k.ink, pxOk = loose || sc.maxErr <= k.maxErr;
                CHECK_MSG(inkOk, tag + ": ink " + std::to_string(sc.inkRatio));
                CHECK_MSG(pxOk, tag + ": max " + std::to_string(sc.maxErr) + " at " + std::to_string(sc.worst % kSide) + "," +
                                    std::to_string(sc.worst / kSide) + " ours " + std::to_string(sc.wOurs) + " exact " + std::to_string(sc.wExact));
                if (!inkOk || !pxOk) fprintf(stderr, "  content: %s\n", s.content.c_str());
                biasSum += sc.edgeBias * sc.edges, absSum += sc.edgeAbs * sc.edges, edges += sc.edges;
                worstInk = std::max(worstInk, std::fabs(sc.inkRatio - 1)), worstPx = std::max(worstPx, sc.maxErr);
            }
        }
        const double bias = edges ? biasSum / edges : 0;
        if (verbose)
            fprintf(stderr, "fidelity %-9s seeds %d: worst |ink-1| %.5f, worst pixel %.1f, edge bias %+.3f, edge abs %.3f levels\n",
                    k.name, seeds, worstInk, worstPx, bias, edges ? absSum / edges : 0);
        CHECK_MSG(std::fabs(bias) <= k.bias, std::string(k.name) + ": edge bias " + std::to_string(bias));
    }
}
