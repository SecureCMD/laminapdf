// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Ink annotation appearances, rendered as page content and as a form clipped to their bounding box.
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "check.h"
#include "color/color.h"
#include "content/interpreter.h"
#include "displaylist/display_list.h"
#include "font/font.h"
#include "image/image.h"
#include "nav/ink.h"
#include "pdf_builder.h"
#include "raster/raster.h"
#include "syntax/document.h"

#ifndef LEYENDA_TEST_FONT_DIR
#define LEYENDA_TEST_FONT_DIR "fonts"
#endif
#ifndef LEYENDA_TEST_TMP_DIR
#define LEYENDA_TEST_TMP_DIR "."
#endif

using namespace leyenda;
using leyenda::test::PdfBuilder;
using leyenda::test::streamObj;

namespace {

class InkBytes final : public ByteSource {
public:
    explicit InkBytes(std::string s) : s_(std::move(s)) {}
    const uint8_t* data() const override { return reinterpret_cast<const uint8_t*>(s_.data()); }
    size_t size() const override { return s_.size(); }

private:
    std::string s_;
};

constexpr int kScale = 2;  // pixels per unit on a page of 100 x 100 units

std::string num(double v) {
    std::string s = std::to_string(v);
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

// A page of 100 x 100 units drawing the appearance directly, or as a form whose /BBox is its bbox.
std::string inkPdf(const InkAppearance& a, bool asForm) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    const std::string res = asForm ? "/XObject << /Fm 5 0 R >>" : "";
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << " + res + " >> >>");
    b.add(streamObj("", asForm ? "/Fm Do" : a.content));
    if (asForm)
        b.add(streamObj("/Type /XObject /Subtype /Form /BBox [" + num(a.bbox[0]) + " " + num(a.bbox[1]) + " " +
                            num(a.bbox[2]) + " " + num(a.bbox[3]) + "]",
                        a.content));
    return b.build();
}

struct Image {
    int w = 0, h = 0;
    std::vector<uint32_t> px;
    uint32_t at(int x, int y) const {
        return x >= 0 && y >= 0 && x < w && y < h ? px[size_t(y) * size_t(w) + size_t(x)] : 0xffffffffu;
    }
    // Pixel containing the page point (x, y).
    uint32_t page(double x, double y) const {
        return at(int(std::floor(x * kScale)), int(std::floor((100 - y) * kScale)));
    }
    bool inked(double x, double y) const {
        const uint32_t p = page(x, y);
        return int(p & 255) + int((p >> 8) & 255) + int((p >> 16) & 255) < 3 * 255 - 120;
    }
    bool blank(double x, double y) const { return (page(x, y) & 0xffffffu) == 0xffffffu; }
};

Image renderPdf(const std::string& pdf, const char* saveAs = nullptr) {
    Image r;
    if (saveAs) std::ofstream(std::string(LEYENDA_TEST_TMP_DIR) + "/" + saveAs, std::ios::binary) << pdf;
    std::string err;
    auto doc = Document::open(std::make_unique<InkBytes>(pdf), err, "");
    if (!doc || doc->pageCount() == 0) return r;
    FontStore fonts(LEYENDA_TEST_FONT_DIR);
    ColorStore color(*doc, ColorOptions{});
    ImageStore images;
    images.color = &color;
    InterpOptions io;
    io.fonts = &fonts;
    io.images = &images;
    io.color = &color;
    const Page pg = doc->page(0);
    PageDL pd;
    interpretPage(*doc, pg, pd, io);
    compactDL(pd);
    const Viewport vp = fitViewport(pd, pg.rotate, 100 * kScale, 0);
    r.w = vp.w;
    r.h = vp.h;
    r.px.assign(size_t(vp.w) * size_t(vp.h), 0xffffffffu);
    RasterOptions ro;
    ro.threads = 1;
    rasterize(pd, vp, r.px.data(), ro, nullptr, nullptr);
    return r;
}

// The appearance drawn as page content and as a form clipped to its bbox: the two must agree.
struct Both {
    Image page, form;
    bool same = false;
};

Both renderBoth(const InkAppearance& a, const char* name = nullptr) {
    Both b;
    std::string n1, n2;
    if (name) {
        n1 = std::string("ink-") + name + "-page.pdf";
        n2 = std::string("ink-") + name + "-form.pdf";
    }
    b.page = renderPdf(inkPdf(a, false), name ? n1.c_str() : nullptr);
    b.form = renderPdf(inkPdf(a, true), name ? n2.c_str() : nullptr);
    b.same = b.page.w == 100 * kScale && b.page.w == b.form.w && b.page.h == b.form.h;
    for (size_t i = 0; b.same && i < b.page.px.size(); ++i) {
        const uint32_t p = b.page.px[i], q = b.form.px[i];
        for (int s = 0; s < 24; s += 8)
            if (std::abs(int((p >> s) & 255) - int((q >> s) & 255)) > 2) b.same = false;
    }
    return b;
}

int R(uint32_t p) { return int(p & 255); }
int G(uint32_t p) { return int((p >> 8) & 255); }
int B(uint32_t p) { return int((p >> 16) & 255); }
bool near(uint32_t p, int r, int g, int b, int tol = 6) {
    return std::abs(R(p) - r) <= tol && std::abs(G(p) - g) <= tol && std::abs(B(p) - b) <= tol;
}

int count(const std::string& s, const std::string& what) {
    int n = 0;
    for (size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + what.size())) ++n;
    return n;
}

// Every token is an operator or a plain decimal number: no exponent, no "-0", no nan / inf.
bool tokensClean(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\n')) ++i;
        size_t j = i;
        while (j < s.size() && s[j] != ' ' && s[j] != '\n') ++j;
        const std::string t = s.substr(i, j - i);
        i = j;
        if (t.empty()) continue;
        const bool numeric = t[0] == '-' || t[0] == '.' || (t[0] >= '0' && t[0] <= '9');
        if (!numeric) {
            if (t != "m" && t != "l" && t != "c" && t != "h" && t != "S" && t != "f" && t != "w" && t != "J" &&
                t != "j" && t != "RG" && t != "rg" && t != "[]" && t != "d")
                return false;
            continue;
        }
        if (t == "-0" || t.find_first_not_of("-0123456789.") != std::string::npos) return false;
        if (t.find('.') != std::string::npos && (t.back() == '0' || t.back() == '.')) return false;
    }
    return true;
}

bool bboxContains(const InkAppearance& a, double x0, double y0, double x1, double y1) {
    return a.bbox[0] <= x0 && a.bbox[1] <= y0 && a.bbox[2] >= x1 && a.bbox[3] >= y1;
}

bool bboxWithin(const InkAppearance& a, double x0, double y0, double x1, double y1) {
    return a.bbox[0] >= x0 && a.bbox[1] >= y0 && a.bbox[2] <= x1 && a.bbox[3] <= y1;
}

const InkStyle kRed{{1, 0, 0}, 6};

}  // namespace

TEST_CASE("ink: horizontal pen stroke, width, colour and round caps") {
    const float two[] = {20, 50, 80, 50};
    const float three[] = {20, 50, 50, 50, 80, 50};
    for (int k = 0; k < 2; ++k) {
        const InkStroke s{k ? three : two, nullptr, k ? 3 : 2};
        const InkAppearance a = inkAppearance(&s, 1, kRed);
        CHECK(a.content.find("1 J 1 j [] 0 d 6 w 1 0 0 RG") != std::string::npos);
        CHECK_EQ(count(a.content, " S\n") + count(a.content, "\nS\n"), 1);
        CHECK(a.content.find("gs") == std::string::npos);
        CHECK_EQ(count(a.content, "c\n"), k ? 2 : 0);
        CHECK(tokensClean(a.content));
        CHECK(bboxContains(a, 17, 47, 83, 53));
        CHECK(bboxWithin(a, 14, 45, 86, 55));
        const Both b = renderBoth(a, k ? "line3" : "line2");
        CHECK(b.same);
        for (const Image* im : {&b.page, &b.form}) {
            CHECK(near(im->page(50, 50), 255, 0, 0));
            CHECK(near(im->page(50, 52.6), 255, 0, 0));
            CHECK(near(im->page(50, 47.4), 255, 0, 0));
            CHECK(im->blank(50, 54.5));
            CHECK(im->blank(50, 45.5));
            // Round caps: about half the width beyond the ends, rounded at the corners.
            CHECK(im->inked(17.6, 50));
            CHECK(im->inked(82.4, 50));
            CHECK(im->blank(16, 50));
            CHECK(im->blank(84, 50));
            CHECK(im->blank(17.6, 52.6));
            CHECK(im->blank(82.4, 47.4));
        }
    }
}

TEST_CASE("ink: a single point or repeated points make a dot of the stroke width") {
    const float one[] = {50, 50};
    const float same[] = {50, 50, 50, 50, 50, 50};
    const InkStyle style{{0, 0, 1}, 10};
    for (int k = 0; k < 2; ++k) {
        const InkStroke s{k ? same : one, nullptr, k ? 3 : 1};
        const InkAppearance a = inkAppearance(&s, 1, style);
        CHECK(a.content.find("0 0 1 rg") != std::string::npos);
        CHECK_EQ(count(a.content, "f\n"), 1);
        CHECK(a.content.find("RG") == std::string::npos);
        CHECK(bboxContains(a, 45, 45, 55, 55));
        CHECK(bboxWithin(a, 43, 43, 57, 57));
        const Both b = renderBoth(a, k ? "dot-repeated" : "dot");
        CHECK(b.same);
        const Image& im = b.form;
        CHECK(near(im.page(50, 50), 0, 0, 255));
        CHECK(im.inked(50, 54.2));
        CHECK(im.inked(45.8, 50));
        CHECK(im.inked(53.2, 53.2));
        CHECK(im.blank(50, 56));
        CHECK(im.blank(56, 50));
        CHECK(im.blank(54.5, 54.5));
    }
}

TEST_CASE("ink: variable width is thicker where the widths are larger") {
    const float pts[] = {10, 50, 50, 50, 90, 50};
    const float widths[] = {2, 12, 2};
    const InkStroke s{pts, widths, 3};
    const InkAppearance a = inkAppearance(&s, 1, InkStyle{{0, 0.5f, 0}, 1});
    CHECK(a.content.find("0 0.5 0 rg") != std::string::npos);
    CHECK_EQ(count(a.content, "f\n"), 1);
    CHECK(a.content.find(" S") == std::string::npos);
    CHECK(tokensClean(a.content));
    CHECK(bboxContains(a, 9, 44, 91, 56));
    CHECK(bboxWithin(a, 7, 42, 93, 58));
    const Both b = renderBoth(a, "variable");
    CHECK(b.same);
    const Image& im = b.form;
    auto thickness = [&](double x) {
        int n = 0;
        for (int row = 0; row < im.h; ++row)
            if (im.inked(x, 100 - (row + 0.5) / kScale)) ++n;
        return double(n) / kScale;
    };
    CHECK(std::fabs(thickness(50) - 12) <= 1);
    CHECK(std::fabs(thickness(30) - 7) <= 1.5);
    CHECK(thickness(12) <= 3);
    CHECK(thickness(12) >= 1.5);
    CHECK(near(im.page(50, 50), 0, 128, 0));
    CHECK(im.inked(50, 55.5));
    CHECK(im.blank(50, 57));
    // Round ends of the width at the end points.
    CHECK(im.inked(9.3, 50));
    CHECK(im.blank(8.3, 50));
    // A smooth, filled outline: no gaps along the centre line.
    for (double x = 10; x <= 90; x += 0.5) CHECK(im.inked(x, 50));
}

TEST_CASE("ink: curved strokes pass through their points and are not clipped by the bbox") {
    const float pts[] = {10, 20, 30, 75, 50, 30, 70, 85, 90, 40};
    const float widths[] = {3, 5, 2, 6, 3};
    for (int k = 0; k < 2; ++k) {
        const InkStroke s{pts, k ? widths : nullptr, 5};
        const InkAppearance a = inkAppearance(&s, 1, InkStyle{{0, 0, 0}, 2});
        CHECK(tokensClean(a.content));
        if (!k) CHECK_EQ(count(a.content, "c\n"), 4);
        const Both b = renderBoth(a, k ? "curve-variable" : "curve");
        CHECK(b.same);  // nothing drawn falls outside the bbox
        for (int i = 0; i < 5; ++i) CHECK(near(b.form.page(pts[2 * i], pts[2 * i + 1]), 0, 0, 0, 40));
        // The curve overshoots its points between them: the bbox follows it.
        CHECK(a.bbox[3] >= 86);
        CHECK(a.bbox[1] <= 19);
        CHECK(bboxWithin(a, 4, 12, 96, 93));
        // Smooth: between two points the curve leaves the straight chord.
        int off = 0;
        for (double t = 0.5; t <= 0.9; t += 0.1) {
            const double x = 10 + 20 * t, y = 20 + 55 * t;
            if (b.form.blank(x, y)) ++off;
        }
        CHECK(off > 0);
    }
}

TEST_CASE("ink: variable width through sharp turns and tight scribbles has no holes") {
    const float vee[] = {20, 80, 50, 20, 80, 80};
    const float vw[] = {8, 8, 8};
    const float scribble[] = {40, 50, 42, 53, 44, 50, 46, 53, 48, 50, 46, 47, 44, 50};
    const float sw[] = {10, 9, 10, 9, 10, 9, 10};
    const InkStroke s[] = {{vee, vw, 3}, {scribble, sw, 7}};
    for (int k = 0; k < 2; ++k) {
        const InkAppearance a = inkAppearance(&s[k], 1, InkStyle{{0, 0, 0}, 1});
        CHECK(tokensClean(a.content));
        const Both b = renderBoth(a, k ? "scribble" : "vee");
        CHECK(b.same);
        const Image& im = b.form;
        // Every pixel within 3 units of a point or of the segment between two points is inked.
        const float* pts = s[k].points;
        const int n = s[k].count;
        int holes = 0;
        for (int i = 0; i + 1 < n; ++i)
            for (double t = 0; t <= 1; t += 0.05) {
                const double x = pts[2 * i] + (pts[2 * i + 2] - pts[2 * i]) * t;
                const double y = pts[2 * i + 1] + (pts[2 * i + 3] - pts[2 * i + 1]) * t;
                if (!k) {
                    if (!im.inked(x, y)) ++holes;
                    continue;
                }
                for (double dy = -3; dy <= 3; dy += 0.5)
                    for (double dx = -3; dx <= 3; dx += 0.5)
                        if (dx * dx + dy * dy <= 9 && !im.inked(x + dx, y + dy)) ++holes;
            }
        CHECK_EQ(holes, 0);
        if (!k) {
            CHECK(im.inked(50, 17));
            CHECK(im.blank(50, 14.5));
            CHECK(im.inked(50, 23));
            CHECK(im.blank(50, 26));
        }
    }
}

TEST_CASE("ink: strokes drawn at the edge of the bbox keep their far edges") {
    const float pts[] = {5, 5, 95, 95};
    const InkStroke s{pts, nullptr, 2};
    const InkAppearance a = inkAppearance(&s, 1, InkStyle{{0, 0, 0}, 4});
    const Both b = renderBoth(a, "diagonal");
    CHECK(b.same);
    // Corners of the round caps, perpendicular and along the stroke.
    const double d = 1.8 / std::sqrt(2.0);
    CHECK(b.form.inked(5 - d, 5 - d));
    CHECK(b.form.inked(95 + d, 95 + d));
    CHECK(b.form.inked(5 - d, 5 + d));
    CHECK(b.form.inked(95 + d, 95 - d));
}

TEST_CASE("ink: several strokes, pen and pressure, in one stroke and one fill") {
    const float a1[] = {10, 80, 90, 80};
    const float a2[] = {10, 20, 50, 30, 90, 20};
    const float a3[] = {50, 50};
    const float a4[] = {20, 60, 80, 60};
    const float w4[] = {4, 8};
    const InkStroke s[] = {{a1, nullptr, 2}, {a2, nullptr, 3}, {a3, nullptr, 1}, {a4, w4, 2}};
    const InkAppearance a = inkAppearance(s, 4, InkStyle{{0.2f, 0.4f, 0.6f}, 3});
    CHECK_EQ(count(a.content, "S\n"), 1);
    CHECK_EQ(count(a.content, "f\n"), 1);
    CHECK_EQ(count(a.content, " m"), 2 + 1 + 3);  // 2 paths, a dot, 2 circles and a hull
    CHECK(a.content.find("0.2 0.4 0.6 RG") != std::string::npos);
    CHECK(a.content.find("0.2 0.4 0.6 rg") != std::string::npos);
    CHECK(bboxContains(a, 8.5, 18.5, 91.5, 81.5));
    const Both b = renderBoth(a, "several");
    CHECK(b.same);
    const Image& im = b.form;
    CHECK(near(im.page(50, 80), 51, 102, 153));
    CHECK(near(im.page(50, 30), 51, 102, 153));
    CHECK(near(im.page(50, 50), 51, 102, 153));
    CHECK(near(im.page(50, 60), 51, 102, 153));
    CHECK(im.inked(78, 63.5));
    CHECK(im.blank(22, 63.5));
    CHECK(im.blank(50, 40));
    CHECK(im.blank(50, 70));
}

TEST_CASE("ink: degenerate input") {
    const float fnan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    // No strokes.
    for (const InkAppearance& a : {inkAppearance(nullptr, 3, kRed), inkAppearance(nullptr, 0, kRed)}) {
        CHECK(a.content.empty());
        CHECK(a.bbox[0] < a.bbox[2] && a.bbox[1] < a.bbox[3]);
    }
    // Empty, negative, null and entirely non-finite strokes.
    const float bad[] = {fnan, 1, 2, inf, -inf, 5};
    const InkStroke empty[] = {{bad, nullptr, 0}, {bad, nullptr, -5}, {nullptr, nullptr, 4}, {bad, nullptr, 3}};
    InkAppearance a = inkAppearance(empty, 4, kRed);
    CHECK(a.content.empty());
    CHECK(a.bbox[0] < a.bbox[2] && a.bbox[1] < a.bbox[3]);
    CHECK(std::isfinite(a.bbox[0]) && std::isfinite(a.bbox[3]));
    // Non-finite points are skipped.
    const float mixed[] = {fnan, 1, 20, 50, inf, 3, 80, 50, 50, fnan};
    InkStroke s{mixed, nullptr, 5};
    a = inkAppearance(&s, 1, kRed);
    CHECK(tokensClean(a.content));
    CHECK(a.content.find("20 50 m") != std::string::npos);
    CHECK(a.content.find("80 50 l") != std::string::npos);
    CHECK(bboxContains(a, 17, 47, 83, 53));
    CHECK(bboxWithin(a, 14, 45, 86, 55));
    // Bad widths fall back to the style width; a bad style width to 1.
    const float line[] = {20, 50, 80, 50};
    const float zeros[] = {0, fnan};
    const float negative[] = {-3, inf};
    for (const float* w : {zeros, negative}) {
        s = {line, w, 2};
        a = inkAppearance(&s, 1, kRed);
        CHECK(tokensClean(a.content));
        CHECK(bboxContains(a, 17, 47, 83, 53));
        CHECK(bboxWithin(a, 14, 45, 86, 55));
        const Image im = renderPdf(inkPdf(a, true));
        CHECK(im.inked(50, 52.6));
        CHECK(im.blank(50, 54.5));
    }
    for (float sw : {0.0f, -2.0f, fnan}) {
        s = {line, nullptr, 2};
        a = inkAppearance(&s, 1, InkStyle{{fnan, 2, -1}, sw});
        CHECK(a.content.find("1 w 0 1 0 RG") != std::string::npos);
        CHECK(bboxWithin(a, 18, 48, 82, 52));
    }
    // Tiny coordinates do not print as "-0"; huge ones are dropped.
    const float tiny[] = {-0.0001f, -0.0002f, 10, 10, 1e30f, 4, 20, -1e-7f};
    s = {tiny, nullptr, 4};
    a = inkAppearance(&s, 1, kRed);
    CHECK(tokensClean(a.content));
    CHECK(a.content.find("0 0 m") != std::string::npos);
    CHECK(a.bbox[2] < 100);
}

TEST_CASE("ink: output grows linearly with the points") {
    std::vector<float> pts, widths;
    for (int i = 0; i < 20000; ++i) {
        pts.push_back(float(50 + 40 * std::cos(i * 0.01)));
        pts.push_back(float(50 + 40 * std::sin(i * 0.013)));
        widths.push_back(float(1 + (i % 7)));
    }
    const InkStroke pen{pts.data(), nullptr, 20000};
    const InkStroke pressure{pts.data(), widths.data(), 20000};
    const InkAppearance a = inkAppearance(&pen, 1, kRed);
    const InkAppearance b = inkAppearance(&pressure, 1, kRed);
    CHECK(a.content.size() < 20000 * 60);
    CHECK(b.content.size() < 20000 * 400);
    CHECK(bboxContains(a, 10, 10, 90, 90));
    CHECK(bboxWithin(a, 5, 5, 95, 95));
    CHECK(bboxWithin(b, 5, 5, 95, 95));
}
