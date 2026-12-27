// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Text lines of images: lp_page_lines, lp_grey_lines.
#include <leyendapdf/leyendapdf.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "check.h"
#include "pdf_builder.h"

using namespace leyenda::test;

namespace {

std::string page(const std::string& content, const std::string& extra = "", const char* box = "0 0 400 300") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add(std::string("<< /Type /Page /Parent 2 0 R /MediaBox [") + box +
          "] /Contents 4 0 R /Resources << /Font << /F1 5 0 R >> >> " + extra + " >>");
    b.add(streamObj("", content));
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    return b.build();
}

// Three lines of 12 pt text, baselines at 250, 230 and 210, from x 40.
const char* kThree =
    "BT /F1 12 Tf 40 250 Td (The quick brown fox jumps) Tj ET "
    "BT /F1 12 Tf 40 230 Td (over the lazy dog again and) Tj ET "
    "BT /F1 12 Tf 40 210 Td (pack my box with five dozen) Tj ET";

struct Doc {
    lp_context* ctx = nullptr;
    lp_document* doc = nullptr;
    lp_page* pg = nullptr;
    std::string bytes;
    explicit Doc(std::string b) : bytes(std::move(b)) {
        lp_context_options co;
        lp_context_options_init(&co);
        co.font_dir = LEYENDA_TEST_FONT_DIR;
        lp_context_create(&co, &ctx);
        if (lp_document_open_memory(ctx, bytes.data(), bytes.size(), nullptr, nullptr, nullptr, &doc) == LP_OK)
            lp_page_load(doc, 0, nullptr, &pg);
    }
    ~Doc() {
        lp_page_close(pg);
        lp_document_close(doc);
        lp_context_destroy(ctx);
    }
};

std::vector<lp_line> linesOf(const lp_lines* l) {
    std::vector<lp_line> v(size_t(lp_lines_count(l)));
    for (size_t i = 0; i < v.size(); ++i) {
        lp_line_init(&v[i]);
        lp_lines_get(l, int(i), &v[i]);
    }
    return v;
}

std::vector<lp_line> pageLines(const std::string& pdf, double res = 3, const double* region = nullptr) {
    Doc d(pdf);
    CHECK(d.pg != nullptr);
    lp_lines_options o;
    lp_lines_options_init(&o);
    o.resolution = res;
    if (region) o.x0 = region[0], o.y0 = region[1], o.x1 = region[2], o.y1 = region[3];
    lp_lines* l = nullptr;
    CHECK_EQ(lp_page_lines(d.pg, &o, &l), LP_OK);
    std::vector<lp_line> v = linesOf(l);
    lp_lines_close(l);
    return v;
}

// The page drawn in grey, r pixels per unit, rows top to bottom.
std::vector<uint8_t> grey(const std::string& pdf, double r, int& w, int& h) {
    Doc d(pdf);
    lp_page_box b;
    lp_page_box_init(&b);
    lp_page_get_box(d.pg, &b);
    w = int(std::ceil((b.x1 - b.x0) * r)), h = int(std::ceil((b.y1 - b.y0) * r));
    std::vector<uint32_t> px(size_t(w) * size_t(h), 0xffffffffu);
    lp_bitmap bm = {px.data(), w, h, size_t(w) * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {r, 0, 0, -r, -b.x0 * r, b.y1 * r};
    std::memcpy(rp.matrix, m, sizeof m);
    lp_page_render(d.pg, &rp, &bm);
    std::vector<uint8_t> g(px.size());
    for (size_t i = 0; i < px.size(); ++i) g[i] = uint8_t(px[i] >> 8 & 0xff);
    return g;
}

}  // namespace

TEST_CASE("lines: text lines, baselines and x-heights") {
    const std::vector<lp_line> v = pageLines(page(kThree));
    CHECK_EQ(v.size(), size_t(3));
    if (v.size() != 3) return;
    const double base[3] = {250, 230, 210};
    for (int i = 0; i < 3; ++i) {
        CHECK_MSG(std::fabs(v[size_t(i)].by0 - base[i]) < 0.7 && std::fabs(v[size_t(i)].by1 - base[i]) < 0.7,
                  std::to_string(v[size_t(i)].by0) + " " + std::to_string(v[size_t(i)].by1));
        CHECK(std::fabs(v[size_t(i)].bx0 - 40) < 1.5);
        CHECK_MSG(v[size_t(i)].x_height > 5 && v[size_t(i)].x_height < 7.5, std::to_string(v[size_t(i)].x_height));
        // the quad: bottom below the baseline (descenders), top above the x-height, running left to right
        CHECK(v[size_t(i)].quad.y0 <= base[i] + 0.7 && v[size_t(i)].quad.y3 > base[i] + 7);
        CHECK(v[size_t(i)].quad.x1 > v[size_t(i)].quad.x0 + 100);
    }
    CHECK_EQ(v[0].words, 5);
    CHECK_EQ(v[1].words, 6);
    CHECK_EQ(v[2].words, 6);
    CHECK_EQ(v[1].first_word, 5);
}

TEST_CASE("lines: words in order with their lines") {
    Doc d(page(kThree));
    lp_lines* l = nullptr;
    CHECK_EQ(lp_page_lines(d.pg, nullptr, &l), LP_OK);
    CHECK_EQ(lp_lines_word_count(l), 17);
    lp_line_word w0, w1;
    lp_line_word_init(&w0);
    lp_line_word_init(&w1);
    CHECK_EQ(lp_lines_get_word(l, 0, &w0), LP_OK);
    CHECK_EQ(lp_lines_get_word(l, 1, &w1), LP_OK);
    CHECK_EQ(w0.line, 0);
    CHECK(w0.x1 < w1.x0);  // "The" before "quick"
    CHECK(w0.x0 > 39 && w0.x1 < 65);
    lp_line_word last;
    lp_line_word_init(&last);
    CHECK_EQ(lp_lines_get_word(l, 16, &last), LP_OK);
    CHECK_EQ(last.line, 2);
    CHECK_EQ(lp_lines_get_word(l, 17, &last), LP_ERR_ARGUMENT);
    lp_lines_close(l);
}

TEST_CASE("lines: slanted lines") {
    // turned 4 degrees anticlockwise about (60, 100)
    const double a = 4 * 3.14159265358979 / 180, c = std::cos(a), s = std::sin(a);
    char cm[128];
    std::snprintf(cm, sizeof cm, "q %.6f %.6f %.6f %.6f 60 100 cm ", c, s, -s, c);
    const std::string content = std::string(cm) +
                                "BT /F1 12 Tf 0 40 Td (Sphinx of black quartz judge my vow) Tj ET "
                                "BT /F1 12 Tf 0 20 Td (How vexingly quick daft zebras jump) Tj ET Q";
    const std::vector<lp_line> v = pageLines(page(content));
    CHECK_EQ(v.size(), size_t(2));
    for (const lp_line& l : v) {
        const double slope = (l.by1 - l.by0) / (l.bx1 - l.bx0);
        CHECK_MSG(std::fabs(slope - std::tan(a)) < 0.01, std::to_string(slope));
        // the quad's bottom edge runs along the baseline
        const double qs = (l.quad.y1 - l.quad.y0) / (l.quad.x1 - l.quad.x0);
        CHECK(std::fabs(qs - slope) < 1e-6);
    }
    if (v.size() == 2) {
        // the second line drawn 20 units lower, across the slant
        const double mid0 = v[0].by0 + (v[0].by1 - v[0].by0) * 0.5, mid1 = v[1].by0 + (v[1].by1 - v[1].by0) * 0.5;
        CHECK(std::fabs((mid0 - mid1) - 20 * c) < 1.5);
    }
}

TEST_CASE("lines: rotated page") {
    // shown turned 90 degrees clockwise: text running up the page reads left to right
    const std::string pdf = page("BT /F1 12 Tf 0 1 -1 0 50 40 Tm (The quick brown fox) Tj ET "
                                 "BT /F1 12 Tf 0 1 -1 0 70 40 Tm (jumps over the dog) Tj ET",
                                 "/Rotate 90", "0 0 300 400");
    const std::vector<lp_line> v = pageLines(pdf);
    CHECK_EQ(v.size(), size_t(2));
    if (v.size() != 2) return;
    // top to bottom as shown: page x grows downwards, so the line at x 50 first
    CHECK(std::fabs(v[0].bx0 - 50) < 0.7 && std::fabs(v[0].bx1 - 50) < 0.7);
    CHECK(std::fabs(v[1].bx0 - 70) < 0.7);
    CHECK(v[0].by0 < 45 && v[0].by1 > 140);  // the baseline runs up the page
}

TEST_CASE("lines: a region") {
    const double r[4] = {0, 220, 400, 300};
    const std::vector<lp_line> v = pageLines(page(kThree), 3, r);
    CHECK_EQ(v.size(), size_t(2));
    if (v.size() == 2) CHECK(std::fabs(v[1].by0 - 230) < 0.7);
    const double none[4] = {300, 0, 400, 100};
    CHECK(pageLines(page(kThree), 3, none).empty());
}

TEST_CASE("lines: scan-like grey with noise, uneven light and specks") {
    int w = 0, h = 0;
    std::vector<uint8_t> g = grey(page(kThree), 3, w, h);
    uint32_t seed = 12345;
    auto rnd = [&] { return (seed = seed * 1664525u + 1013904223u) >> 8; };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint8_t& p = g[size_t(y) * size_t(w) + size_t(x)];
            const int light = 170 + 60 * x / w;  // paper from 170 to 230 across
            int v = p * light / 255 + int(rnd() % 31) - 15;
            if (rnd() % 400 == 0) v = 30;  // specks
            p = uint8_t(std::clamp(v, 0, 255));
        }
    lp_lines* l = nullptr;
    CHECK_EQ(lp_grey_lines(g.data(), w, h, size_t(w), &l), LP_OK);
    const std::vector<lp_line> v = linesOf(l);
    lp_lines_close(l);
    CHECK_EQ(v.size(), size_t(3));
    if (v.size() != 3) return;
    // pixels, y down: page y 250 is row (300 - 250) * 3
    CHECK_MSG(std::fabs(v[0].by0 - 150) < 2.5, std::to_string(v[0].by0));
    CHECK(std::fabs(v[2].by1 - 270) < 2.5);
    CHECK(v[0].quad.y0 > v[0].quad.y3);  // bottom edge the larger y
}

TEST_CASE("lines: pictures, rules and dot screens are not text") {
    std::string content = "0.3 g 20 20 150 120 re f 0.6 g 200 40 160 200 re f 0 G 2 w 20 270 m 380 270 l S ";
    for (int y = 0; y < 20; ++y)  // a screen of dots
        for (int x = 0; x < 30; ++x) content += std::to_string(30 + 4 * x) + " " + std::to_string(160 + 4 * y) + " 2 2 re ";
    content += "0 g f";
    CHECK(pageLines(page(content)).empty());
}

TEST_CASE("lines: same result every time") {
    int w = 0, h = 0;
    const std::vector<uint8_t> g = grey(page(kThree), 2.5, w, h);
    lp_lines *a = nullptr, *b = nullptr;
    CHECK_EQ(lp_grey_lines(g.data(), w, h, size_t(w), &a), LP_OK);
    CHECK_EQ(lp_grey_lines(g.data(), w, h, size_t(w), &b), LP_OK);
    const std::vector<lp_line> va = linesOf(a), vb = linesOf(b);
    CHECK_EQ(va.size(), vb.size());
    CHECK(va.size() == vb.size() && std::memcmp(va.data(), vb.data(), va.size() * sizeof(lp_line)) == 0);
    lp_lines_close(a);
    lp_lines_close(b);
}

TEST_CASE("lines: arguments") {
    lp_lines* l = reinterpret_cast<lp_lines*>(1);
    CHECK_EQ(lp_grey_lines(nullptr, 10, 10, 10, &l), LP_ERR_ARGUMENT);
    CHECK(l == nullptr);
    const uint8_t white[100] = {};
    CHECK_EQ(lp_grey_lines(white, 10, 10, 5, &l), LP_ERR_ARGUMENT);
    CHECK_EQ(lp_page_lines(nullptr, nullptr, &l), LP_ERR_ARGUMENT);
    Doc d(page(kThree));
    lp_lines_options o;
    lp_lines_options_init(&o);
    o.resolution = 0;
    CHECK_EQ(lp_page_lines(d.pg, &o, &l), LP_ERR_ARGUMENT);
    o.resolution = 2;
    o.size = 4;
    CHECK_EQ(lp_page_lines(d.pg, &o, &l), LP_ERR_ARGUMENT);
    CHECK_EQ(lp_lines_count(nullptr), 0);
    lp_lines_close(nullptr);
    // a blank image: no lines
    std::vector<uint8_t> blank(64 * 64, 255);
    CHECK_EQ(lp_grey_lines(blank.data(), 64, 64, 64, &l), LP_OK);
    CHECK_EQ(lp_lines_count(l), 0);
    lp_line line;
    lp_line_init(&line);
    CHECK_EQ(lp_lines_get(l, 0, &line), LP_ERR_ARGUMENT);
    lp_lines_close(l);
}
