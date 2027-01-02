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
#include "scan/tinycnn.h"
#include "fixtures/handwriting_sample.inc"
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
        co.system_fonts = 0;  // the same output on every machine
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

TEST_CASE("lines: a paragraph slanted up to 12 degrees, in black or light grey ink") {
    const char* text[6] = {"Sphinx of black quartz judge my vow", "How vexingly quick daft zebras jump",
                           "The five boxing wizards jump quickly", "Pack my box with five dozen liquor jugs",
                           "Jackdaws love my big sphinx of quartz", "Waltz bad nymph for quick jigs vex"};
    for (const double deg : {-10.0, 0.0, 6.0, 12.0})
        for (const double ink : {0.0, 0.73}) {
            const double a = deg * 3.14159265358979 / 180, c = std::cos(a), s = std::sin(a);
            char cm[160];
            std::snprintf(cm, sizeof cm, "q %.3f g %.6f %.6f %.6f %.6f 150 150 cm ", ink, c, s, -s, c);
            std::string content = cm;
            for (int i = 0; i < 6; ++i)
                content += "BT /F1 11 Tf -110 " + std::to_string(40 - 16 * i) + " Td (" + text[i] + ") Tj ET ";
            content += "Q";
            const std::vector<lp_line> v = pageLines(page(content, "", "0 0 300 300"));
            const std::string at = std::to_string(deg) + " deg, grey " + std::to_string(ink);
            CHECK_MSG(v.size() == 6, at + ": " + std::to_string(v.size()) + " lines");
            for (size_t i = 0; i < v.size(); ++i) {
                const lp_line& l = v[i];
                const double slope = (l.by1 - l.by0) / (l.bx1 - l.bx0);
                CHECK_MSG(std::fabs(slope - std::tan(a)) < 0.01, at + ": slope " + std::to_string(slope));
                CHECK_MSG(std::hypot(l.bx1 - l.bx0, l.by1 - l.by0) > 150, at);
                // top to bottom, 16 units apart across the slant
                if (i) {
                    const double m0 = 0.5 * (v[i - 1].by0 + v[i - 1].by1), m1 = 0.5 * (l.by0 + l.by1);
                    const double x0 = 0.5 * (v[i - 1].bx0 + v[i - 1].bx1), x1 = 0.5 * (l.bx0 + l.bx1);
                    CHECK_MSG(std::fabs((m0 - m1) * c + (x1 - x0) * s - 16) < 1.5, at);
                }
            }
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

// ---- clean black and white for scans ------------------------------------------------------------------------

namespace {

// A page of one grey image, 400 x 300 units, from w x h samples.
std::string imagePage(const std::vector<uint8_t>& g, int w, int h, int bpc = 8) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 300] /Contents 4 0 R "
          "/Resources << /XObject << /Im0 5 0 R >> >> >>");
    b.add(streamObj("", "q 400 0 0 300 0 0 cm /Im0 Do Q"));
    b.add(streamObj("/Type /XObject /Subtype /Image /Width " + std::to_string(w) + " /Height " + std::to_string(h) +
                        " /ColorSpace /DeviceGray /BitsPerComponent " + std::to_string(bpc) + " /Filter /FlateDecode",
                    zlibCompress(std::string(g.begin(), g.end()))));
    return b.build();
}

// kThree turned 2 degrees anticlockwise about the page's centre, drawn at 2 px/unit on uneven paper with
// noise and specks, as a scan.
std::string skewedScan() {
    const double a = 2 * 3.14159265358979 / 180;
    char cm[160];
    std::snprintf(cm, sizeof cm, "q %.6f %.6f %.6f %.6f %.4f %.4f cm ", std::cos(a), std::sin(a), -std::sin(a),
                  std::cos(a), 200 - 200 * std::cos(a) + 150 * std::sin(a), 150 - 200 * std::sin(a) - 150 * std::cos(a));
    int w = 0, h = 0;
    std::vector<uint8_t> g = grey(page(std::string(cm) + kThree + " Q"), 2, w, h);
    uint32_t seed = 777;
    auto rnd = [&] { return (seed = seed * 1664525u + 1013904223u) >> 8; };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint8_t& p = g[size_t(y) * size_t(w) + size_t(x)];
            int v = p * (150 + 80 * x / w) / 255 + int(rnd() % 21) - 10;
            if (y > h / 2 && rnd() % 700 == 0) v = 20;  // specks below the text
            p = uint8_t(std::clamp(v, 0, 255));
        }
    return imagePage(g, w, h);
}

std::vector<uint32_t> renderLook(lp_page* pg, double r, uint32_t look, int& w, int& h, int tx = 0, int ty = 0,
                                 int tw = 0, int th = 0) {
    lp_page_box b;
    lp_page_box_init(&b);
    lp_page_get_box(pg, &b);
    w = int(std::ceil((b.x1 - b.x0) * r)), h = int(std::ceil((b.y1 - b.y0) * r));
    if (tw) w = tw, h = th;
    std::vector<uint32_t> px(size_t(w) * size_t(h));
    lp_bitmap bm = {px.data(), w, h, size_t(w) * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {r, 0, 0, -r, -b.x0 * r - tx, b.y1 * r - ty};
    std::memcpy(rp.matrix, m, sizeof m);
    rp.look = look;
    rp.dither_x = tx, rp.dither_y = ty;
    CHECK_EQ(lp_page_render(pg, &rp, &bm), LP_OK);
    return px;
}

}  // namespace

TEST_CASE("clean scan: black and white, straightened, paper evened, specks gone") {
    Doc d(skewedScan());
    double sk = 1;
    CHECK_EQ(lp_page_scan_skew(d.pg, &sk), LP_OK);
    CHECK_MSG(std::fabs(sk + 2 * 3.14159265358979 / 180) < 0.004, std::to_string(sk));
    int w = 0, h = 0;
    const std::vector<uint32_t> px = renderLook(d.pg, 2, LP_LOOK_CLEAN_SCAN, w, h);
    size_t black = 0;
    bool bw = true;
    for (uint32_t c : px) {
        bw = bw && (c == 0xff000000u || c == 0xffffffffu);
        black += c == 0xff000000u;
    }
    CHECK(bw);
    CHECK(black > 2000);
    // the lines run level now
    std::vector<uint8_t> g(px.size());
    for (size_t i = 0; i < px.size(); ++i) g[i] = uint8_t(px[i] & 0xff);
    lp_lines* l = nullptr;
    CHECK_EQ(lp_grey_lines(g.data(), w, h, size_t(w), &l), LP_OK);
    const std::vector<lp_line> v = linesOf(l);
    lp_lines_close(l);
    CHECK_EQ(v.size(), size_t(3));
    for (const lp_line& ln : v) CHECK_MSG(std::fabs((ln.by1 - ln.by0) / (ln.bx1 - ln.bx0)) < 0.004, std::to_string(ln.by1 - ln.by0));
    // below the text (page y < 150, rows > 300): paper and specks, all white now
    size_t below = 0;
    for (int y = 320; y < h - 20; ++y)
        for (int x = 20; x < w - 20; ++x) below += px[size_t(y) * size_t(w) + size_t(x)] != 0xffffffffu;
    CHECK_MSG(below == 0, std::to_string(below));
}

TEST_CASE("clean scan: tiles match the whole page") {
    Doc d(skewedScan());
    int w = 0, h = 0;
    const std::vector<uint32_t> whole = renderLook(d.pg, 2.5, LP_LOOK_CLEAN_SCAN, w, h);
    size_t diff = 0;
    for (int ty = 0; ty < h; ty += 300)
        for (int tx = 0; tx < w; tx += 300) {
            const int tw = std::min(300, w - tx), th = std::min(300, h - ty);
            int a = 0, b = 0;
            const std::vector<uint32_t> t = renderLook(d.pg, 2.5, LP_LOOK_CLEAN_SCAN, a, b, tx, ty, tw, th);
            for (int y = 0; y < th; ++y)
                for (int x = 0; x < tw; ++x)
                    diff += t[size_t(y) * size_t(tw) + size_t(x)] != whole[size_t(ty + y) * size_t(w) + size_t(tx + x)];
        }
    CHECK_EQ(diff, size_t(0));
}

TEST_CASE("clean scan: isolated specks up to two units go; full stops, i-dots and accents stay") {
    // 10 pt text, two paragraphs, drawn at 2.8 px/unit as a grey scan
    const std::string text =
        "BT /F1 10 Tf 40 260 Td (Fin. Ii ij. 3.5 i.e. ok; Jos\\351 \\301nimo.) Tj ET "
        "BT /F1 10 Tf 40 246 Td (mini. iii. j. Mi\\351rcoles: s\\355, d\\355a.) Tj ET "
        "BT /F1 10 Tf 40 200 Td (Otra frase. Fin.) Tj ET";
    const double r = 2.8;
    int w = 0, h = 0;
    const std::vector<uint8_t> clean0 = grey(page(text), r, w, h);
    std::vector<uint8_t> specked = clean0;
    // specks of 3 x 3 and 5 x 5 px (1.1 and 1.8 units) in the margins and between the paragraphs, at least
    // 6 units from any ink
    auto farFromInk = [&](int x0, int y0, int n) {
        const int d = int(6 * r);
        for (int y = std::max(0, y0 - d); y < std::min(h, y0 + n + d); ++y)
            for (int x = std::max(0, x0 - d); x < std::min(w, x0 + n + d); ++x)
                if (clean0[size_t(y) * size_t(w) + size_t(x)] < 200) return false;
        return true;
    };
    struct Speck { int x, y, n; };
    std::vector<Speck> specks;
    uint32_t seed = 4242;
    auto rnd = [&] { return (seed = seed * 1664525u + 1013904223u) >> 8; };
    for (int k = 0; k < 4000 && specks.size() < 120; ++k) {
        const int n = rnd() % 2 ? 3 : 5;
        const int x = 30 + int(rnd() % uint32_t(w - 60)), y = 30 + int(rnd() % uint32_t(h - 60));
        if (!farFromInk(x, y, n)) continue;
        bool apart = true;
        for (const Speck& o : specks) apart = apart && (std::abs(o.x - x) > 20 || std::abs(o.y - y) > 20);
        if (!apart) continue;
        specks.push_back({x, y, n});
        for (int yy = y; yy < y + n; ++yy)
            for (int xx = x; xx < x + n; ++xx) specked[size_t(yy) * size_t(w) + size_t(xx)] = 0;
    }
    CHECK(specks.size() >= 60);
    // the same pages as image pages (the image spans the page at r px/unit)
    Doc plain(imagePage(clean0, w, h)), noisy(imagePage(specked, w, h));
    int a = 0, b = 0;
    const std::vector<uint32_t> cp = renderLook(plain.pg, r, LP_LOOK_CLEAN_SCAN, a, b);
    const std::vector<uint32_t> cn = renderLook(noisy.pg, r, LP_LOOK_CLEAN_SCAN, a, b);
    CHECK(a == w && b == h);
    if (a != w || b != h) return;
    size_t left = 0;
    for (const Speck& s : specks)
        for (int y = s.y; y < s.y + s.n; ++y)
            for (int x = s.x; x < s.x + s.n; ++x) left += cn[size_t(y) * size_t(w) + size_t(x)] == 0xff000000u;
    CHECK_MSG(left == 0, std::to_string(left));
    size_t differ = 0;
    for (size_t i = 0; i < cp.size(); ++i) differ += cp[i] != cn[i];
    CHECK_MSG(differ == 0, std::to_string(differ));
    // every small mark of the text (full stops, i-dots, accents: components up to 2 units across) is kept
    std::vector<int> lab(clean0.size(), -1);
    std::vector<std::vector<size_t>> comps;
    for (size_t i = 0; i < clean0.size(); ++i) {
        if (clean0[i] >= 128 || lab[i] >= 0) continue;
        std::vector<size_t> c{i}, stack{i};
        lab[i] = int(comps.size());
        while (!stack.empty()) {
            const size_t j = stack.back();
            stack.pop_back();
            const int x = int(j % size_t(w)), y = int(j / size_t(w));
            const int nx[4] = {x - 1, x + 1, x, x}, ny[4] = {y, y, y - 1, y + 1};
            for (int k = 0; k < 4; ++k) {
                if (nx[k] < 0 || nx[k] >= w || ny[k] < 0 || ny[k] >= h) continue;
                const size_t q = size_t(ny[k]) * size_t(w) + size_t(nx[k]);
                if (clean0[q] < 128 && lab[q] < 0) lab[q] = lab[i], stack.push_back(q), c.push_back(q);
            }
        }
        comps.push_back(std::move(c));
    }
    int small = 0, kept = 0;
    for (const auto& c : comps) {
        if (c.size() > size_t(4 * r * r)) continue;
        ++small;
        bool any = false;
        for (size_t j : c) any = any || cn[j] == 0xff000000u;
        kept += any;
    }
    CHECK(small >= 20);
    CHECK_MSG(kept == small, std::to_string(kept) + " of " + std::to_string(small));
    // tiles give the same pixels as the whole page
    size_t diff = 0;
    for (int ty = 0; ty < h; ty += 256)
        for (int tx = 0; tx < w; tx += 256) {
            const int tw = std::min(256, w - tx), th = std::min(256, h - ty);
            int c = 0, e = 0;
            const std::vector<uint32_t> t = renderLook(noisy.pg, r, LP_LOOK_CLEAN_SCAN, c, e, tx, ty, tw, th);
            for (int y = 0; y < th; ++y)
                for (int x = 0; x < tw; ++x)
                    diff += t[size_t(y) * size_t(tw) + size_t(x)] != cn[size_t(ty + y) * size_t(w) + size_t(tx + x)];
        }
    CHECK_EQ(diff, size_t(0));
}

TEST_CASE("clean scan: other pages and black and white scans") {
    {  // a page of text: unchanged
        Doc d(page(kThree));
        double sk = 1;
        CHECK_EQ(lp_page_scan_skew(d.pg, &sk), LP_OK);
        CHECK(sk == 0);
        int w = 0, h = 0;
        CHECK(renderLook(d.pg, 2, 0, w, h) == renderLook(d.pg, 2, LP_LOOK_CLEAN_SCAN, w, h));
    }
    {  // one bit per sample, level: drawn as it is
        int w = 0, h = 0;
        const std::vector<uint8_t> g = grey(page(kThree), 2, w, h);
        const size_t row = (size_t(w) + 7) / 8;
        std::vector<uint8_t> bits(row * size_t(h), 0);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                if (g[size_t(y) * size_t(w) + size_t(x)] >= 128) bits[size_t(y) * row + size_t(x / 8)] |= uint8_t(0x80 >> (x % 8));
        Doc d(imagePage(bits, w, h, 1));
        int a = 0, b = 0;
        CHECK(renderLook(d.pg, 1.5, 0, a, b) == renderLook(d.pg, 1.5, LP_LOOK_CLEAN_SCAN, a, b));
    }
    lp_render_params rp;
    lp_render_params_init(&rp);
    rp.look = 8;
    Doc d(page(kThree));
    uint32_t px[4];
    lp_bitmap bm = {px, 2, 2, 8, LP_RGBA8};
    CHECK_EQ(lp_page_render(d.pg, &rp, &bm), LP_ERR_ARGUMENT);
    CHECK_EQ(lp_page_scan_skew(nullptr, nullptr), LP_ERR_ARGUMENT);
}

TEST_CASE("clean scan: baked into a new file") {
    // a scan, then a page of text
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R 6 0 R] /Count 2 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 300] /Contents 4 0 R /Resources << /XObject << /Im0 5 0 R >> >> >>");
    b.add(streamObj("", "q 400 0 0 300 0 0 cm /Im0 Do Q"));
    {
        Doc s(skewedScan());
        // the scan's image object, copied: the fifth object of skewedScan()
        const std::string& bytes = s.bytes;
        const size_t at = bytes.find("5 0 obj\n") + 8, end = bytes.find("\nendobj", at);
        b.add(bytes.substr(at, end - at));
    }
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 300] /Contents 7 0 R /Resources << /Font << /F1 8 0 R >> >> >>");
    b.add(streamObj("", kThree));
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    Doc d(b.build());
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/clean-scans.pdf";
    lp_clean_scan_options o;
    lp_clean_scan_options_init(&o);
    o.resolution = 2;
    CHECK_EQ(lp_document_save_clean_scans(d.doc, path.c_str(), &o), LP_OK);
    lp_document* out = nullptr;
    CHECK_EQ(lp_document_open_file(d.ctx, path.c_str(), nullptr, &out), LP_OK);
    lp_document_info info;
    lp_document_info_init(&info);
    CHECK_EQ(lp_document_get_info(out, &info), LP_OK);
    CHECK_EQ(info.page_count, 2);
    lp_page* p0 = nullptr;
    CHECK_EQ(lp_page_load(out, 0, nullptr, &p0), LP_OK);
    lp_page_box bx;
    lp_page_box_init(&bx);
    lp_page_get_box(p0, &bx);
    CHECK(std::fabs(bx.x1 - bx.x0 - 400) < 0.01 && std::fabs(bx.y1 - bx.y0 - 300) < 0.01);
    // drawn as the look draws the original
    int w = 0, h = 0;
    const std::vector<uint32_t> baked = renderLook(p0, 2, 0, w, h), look = renderLook(d.pg, 2, LP_LOOK_CLEAN_SCAN, w, h);
    size_t diff = 0;
    for (size_t i = 0; i < baked.size(); ++i) diff += (baked[i] & 0xffffff) != (look[i] & 0xffffff);
    CHECK_MSG(diff < baked.size() / 200, std::to_string(diff));
    lp_page_close(p0);
    lp_page* p1 = nullptr;
    CHECK_EQ(lp_page_load(out, 1, nullptr, &p1), LP_OK);
    lp_text* t = nullptr;
    CHECK_EQ(lp_page_text(p1, &t), LP_OK);
    char buf[16];
    lp_text_utf8(t, 0, 9, buf, sizeof buf);
    CHECK_EQ(std::string(buf), std::string("The quick"));
    lp_text_close(t);
    lp_page_close(p1);
    lp_document_close(out);
    o.resolution = 100;
    CHECK_EQ(lp_document_save_clean_scans(d.doc, path.c_str(), &o), LP_ERR_ARGUMENT);
}

namespace {

// kThree moved by (dx, dy), drawn at 2 px/unit as a scan: a dark scanner border along the left and bottom
// edges, a punch hole near the left edge, uneven paper.
std::vector<uint8_t> borderedScan(int dx, int dy, int& w, int& h) {
    char cm[64];
    std::snprintf(cm, sizeof cm, "q 1 0 0 1 %d %d cm ", dx, dy);
    std::vector<uint8_t> g = grey(page(std::string(cm) + kThree + " Q"), 2, w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint8_t& p = g[size_t(y) * size_t(w) + size_t(x)];
            int v = p * (190 + 50 * y / h) / 255;
            if (x < 10 || y >= h - 14) v = 30 + (x + y) % 20;                         // the scanner's border
            if ((x - 44) * (x - 44) + (y - 300) * (y - 300) <= 19 * 19) v = 15;       // a hole, 19 units across
            p = uint8_t(std::clamp(v, 0, 255));
        }
    return g;
}

// A document of grey scans, 400 x 300 units each.
std::string scanDoc(const std::vector<std::vector<uint8_t>>& pages, int w, int h) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    std::string kids;
    for (size_t i = 0; i < pages.size(); ++i) kids += std::to_string(3 + 3 * i) + " 0 R ";
    b.add("<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(pages.size()) + " >>");
    for (size_t i = 0; i < pages.size(); ++i) {
        const size_t o = 3 + 3 * i;
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 300] /Contents " + std::to_string(o + 1) +
              " 0 R /Resources << /XObject << /Im0 " + std::to_string(o + 2) + " 0 R >> >> >>");
        b.add(streamObj("", "q 400 0 0 300 0 0 cm /Im0 Do Q"));
        b.add(streamObj("/Type /XObject /Subtype /Image /Width " + std::to_string(w) + " /Height " + std::to_string(h) +
                            " /ColorSpace /DeviceGray /BitsPerComponent 8 /Filter /FlateDecode",
                        zlibCompress(std::string(pages[i].begin(), pages[i].end()))));
    }
    return b.build();
}

}  // namespace

TEST_CASE("scan crop: the content, without the scanner's border and punch holes") {
    int w = 0, h = 0;
    const std::vector<uint8_t> g = borderedScan(0, 0, w, h);
    Doc d(imagePage(g, w, h));
    lp_scan_crop_options o;
    lp_scan_crop_options_init(&o);
    CHECK(o.resolution == 1.5);
    CHECK(o.margin == 12);
    o.margin = 0;
    double c[4];
    CHECK_EQ(lp_page_scan_crop(d.pg, &o, c), LP_OK);
    // the text: x from 40, three lines from about 207 to 259
    CHECK_MSG(std::fabs(c[0] - 40) < 3, std::to_string(c[0]));
    CHECK_MSG(c[2] > 180 && c[2] < 215, std::to_string(c[2]));
    CHECK_MSG(std::fabs(c[1] - 207) < 4, std::to_string(c[1]));
    CHECK_MSG(std::fabs(c[3] - 259) < 4, std::to_string(c[3]));
    o.margin = 12;
    double m[4];
    CHECK_EQ(lp_page_scan_crop(d.pg, &o, m), LP_OK);
    CHECK(std::fabs(m[0] - (c[0] - 12)) < 0.01 && std::fabs(m[3] - (c[3] + 12)) < 0.01);
    // a page that is no scan: its content box; an empty page: the crop box
    Doc t(page(kThree));
    CHECK_EQ(lp_page_scan_crop(t.pg, nullptr, m), LP_OK);
    CHECK(m[0] > 20 && m[0] < 40 && m[2] < 230);
    Doc e(page(""));
    CHECK_EQ(lp_page_scan_crop(e.pg, nullptr, m), LP_OK);
    CHECK(m[0] == 0 && m[1] == 0 && m[2] == 400 && m[3] == 300);
    CHECK_EQ(lp_page_scan_crop(d.pg, &o, nullptr), LP_ERR_ARGUMENT);
    o.margin = -1;
    CHECK_EQ(lp_page_scan_crop(d.pg, &o, m), LP_ERR_ARGUMENT);
}

TEST_CASE("scan crop: the margin stops short of a punch hole level with the text") {
    for (int shade : {15, 60, 110}) {
        int w = 0, h = 0;
        std::vector<uint8_t> g = borderedScan(0, 0, w, h);
        // a second hole, 18 units across, its right edge 2 units left of the first line (x 40), level with it
        // (baseline 250, x-height about 5): centre at page (29, 254), so x 20 to 38
        const double cx = 29 * 2, cy = (300 - 254) * 2, rad = 9 * 2;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= rad * rad) g[size_t(y) * size_t(w) + size_t(x)] = uint8_t(shade);
        Doc d(imagePage(g, w, h));
        lp_scan_crop_options o;
        lp_scan_crop_options_init(&o);
        o.margin = 0;
        double c[4];
        CHECK_EQ(lp_page_scan_crop(d.pg, &o, c), LP_OK);
        const std::string at = std::to_string(shade) + ": ";
        CHECK_MSG(std::fabs(c[0] - 40) < 3, at + std::to_string(c[0]));
        CHECK_MSG(std::fabs(c[3] - 259) < 4, at + std::to_string(c[3]));
        // with the usual margin: on the left not into the hole (here, up to the text); elsewhere the whole margin
        lp_scan_crop_options_init(&o);
        double m[4];
        CHECK_EQ(lp_page_scan_crop(d.pg, &o, m), LP_OK);
        CHECK_MSG(m[0] >= 38 && m[0] <= c[0], at + std::to_string(m[0]));
        CHECK_MSG(std::fabs(m[3] - (c[3] + 12)) < 0.01 && std::fabs(m[2] - (c[2] + 12)) < 0.01, at + std::to_string(m[2]));
        // a book of such pages: the common box is moved off the hole when it fits beside it
        Doc b(scanDoc({g, g}, w, h));
        double k[8];
        CHECK_EQ(lp_document_scan_crops(b.doc, 0, 2, &o, k), LP_OK);
        CHECK_MSG(k[0] >= 38 && k[4] >= 38, at + std::to_string(k[0]));
    }
}

TEST_CASE("scan crop: uniform margins for a book") {
    int w = 0, h = 0;
    std::vector<std::vector<uint8_t>> pages;
    pages.push_back(borderedScan(0, 0, w, h));
    pages.push_back(borderedScan(60, -40, w, h));
    pages.push_back(std::vector<uint8_t>(size_t(w) * size_t(h), 235));  // blank paper
    Doc d(scanDoc(pages, w, h));
    lp_scan_crop_options o;
    lp_scan_crop_options_init(&o);
    double c[12];
    CHECK_EQ(lp_document_scan_crops(d.doc, 0, 3, &o, c), LP_OK);
    // the same size, each around its own text with the margins
    CHECK(std::fabs((c[2] - c[0]) - (c[6] - c[4])) < 0.01);
    CHECK(std::fabs((c[3] - c[1]) - (c[7] - c[5])) < 0.01);
    CHECK_MSG(c[0] < 40 - 10 && c[2] > 190, std::to_string(c[0]) + " " + std::to_string(c[2]));
    CHECK_MSG(c[4] < 100 - 10 && c[6] > 250, std::to_string(c[4]) + " " + std::to_string(c[6]));
    CHECK(std::fabs(c[3] - (c[7] + 40)) < 3);  // tops lined up on the text
    CHECK(c[8] == 0 && c[9] == 0 && c[10] == 400 && c[11] == 300);
    CHECK_EQ(lp_document_scan_crops(d.doc, 2, 2, &o, c), LP_ERR_ARGUMENT);
    CHECK_EQ(lp_document_scan_crops(d.doc, 0, 0, &o, c), LP_ERR_ARGUMENT);
}

namespace {

const char* const kThreeWords[] = {"The",  "quick", "brown", "fox",  "jumps", "over", "the",  "lazy",  "dog",
                                   "again", "and",  "pack",  "my",   "box",   "with", "five", "dozen"};

// A recogniser for tests: finds the words with lp_grey_lines and names them in order from kThreeWords.
struct FakeOcr {
    int calls = 0, words = 0;
    int width = 0;
    bool lineBoxes = false;  // every word given its whole line's box, as some recognisers do
    std::string languages;
    static lp_status recognise(void* user, const lp_bitmap* im, const char* lang, lp_ocr_sink* sink, lp_cancel*) {
        FakeOcr* f = static_cast<FakeOcr*>(user);
        ++f->calls;
        f->width = im->width;
        f->languages = lang ? lang : "";
        std::vector<uint8_t> g(size_t(im->width) * size_t(im->height));
        for (int y = 0; y < im->height; ++y)
            for (int x = 0; x < im->width; ++x)
                g[size_t(y) * size_t(im->width) + size_t(x)] =
                    uint8_t(static_cast<const uint32_t*>(im->pixels)[size_t(y) * im->stride / 4 + size_t(x)] & 0xff);
        lp_lines* l = nullptr;
        if (lp_grey_lines(g.data(), im->width, im->height, size_t(im->width), &l) != LP_OK) return LP_ERR_FORMAT;
        const int n = lp_lines_word_count(l);
        std::vector<lp_line_word> all(size_t(std::max(n, 0)));
        for (int i = 0; i < n; ++i) {
            lp_line_word_init(&all[size_t(i)]);
            lp_lines_get_word(l, i, &all[size_t(i)]);
        }
        for (int i = 0; i < n && i < 17; ++i) {
            lp_line_word lw = all[size_t(i)];
            if (f->lineBoxes) {  // the box of the first word to the last of its line
                const lp_line_word* a = &lw;
                const lp_line_word* b = &lw;
                for (const lp_line_word& o : all)
                    if (o.line == lw.line) {
                        if (o.quad.x0 < a->quad.x0) a = &o;
                        if (o.quad.x1 > b->quad.x1) b = &o;
                    }
                lp_quad q = lw.quad;
                q.x0 = a->quad.x0, q.y0 = a->quad.y0, q.x3 = a->quad.x3, q.y3 = a->quad.y3;
                q.x1 = b->quad.x1, q.y1 = b->quad.y1, q.x2 = b->quad.x2, q.y2 = b->quad.y2;
                lw.quad = q;
            }
            lp_ocr_word w;
            lp_ocr_word_init(&w);
            w.text = kThreeWords[i];
            // lp_quad: bottom left, bottom right, top right, top left; the sink: top left, top right, bottom right, bottom left
            const double q[8] = {lw.quad.x3, lw.quad.y3, lw.quad.x2, lw.quad.y2, lw.quad.x1, lw.quad.y1, lw.quad.x0, lw.quad.y0};
            std::memcpy(w.quad, q, sizeof q);
            w.confidence = 0.9f;
            if (lp_ocr_sink_add_word(sink, &w) != LP_OK) return LP_ERR_ARGUMENT;
            ++f->words;
        }
        lp_lines_close(l);
        return LP_OK;
    }
    lp_ocr_provider provider() {
        lp_ocr_provider p;
        lp_ocr_provider_init(&p);
        p.name = "Test recogniser";
        p.version = "1.2";
        p.deterministic = 1;
        p.recognise = recognise;
        p.user = this;
        return p;
    }
};

std::string pageTextOf(lp_document* doc, int index, lp_text_char* first = nullptr) {
    lp_page* pg = nullptr;
    if (lp_page_load(doc, index, nullptr, &pg) != LP_OK) return "?";
    lp_text* t = nullptr;
    lp_page_text(pg, &t);
    std::string s(size_t(lp_text_count(t)) * 4 + 1, '\0');
    s.resize(lp_text_utf8(t, 0, lp_text_count(t), s.data(), s.size()));
    if (first) {
        lp_text_char_init(first);
        lp_text_get_char(t, 0, first);
    }
    lp_text_close(t);
    lp_page_close(pg);
    return s;
}

}  // namespace

TEST_CASE("ocr: an invisible text layer from the recogniser, with its provenance") {
    int w = 0, h = 0;
    const std::vector<uint8_t> g = grey(page(kThree), 2, w, h);
    Doc d(imagePage(g, w, h));
    CHECK_EQ(pageTextOf(d.doc, 0), std::string(""));
    FakeOcr f;
    const lp_ocr_provider p = f.provider();
    lp_ocr_options o;
    lp_ocr_options_init(&o);
    CHECK(std::fabs(o.resolution - 300.0 / 72) < 1e-9);
    o.resolution = 2;
    o.languages = "en";
    int done = -1;
    CHECK_EQ(lp_document_ocr(d.doc, 0, 1, &p, &o, &done), LP_OK);
    CHECK_EQ(done, 1);
    CHECK_EQ(f.words, 17);
    CHECK_EQ(f.width, 800);
    CHECK_EQ(f.languages, std::string("en"));
    lp_text_char c0;
    const std::string text = pageTextOf(d.doc, 0, &c0);
    CHECK_EQ(text, std::string("The quick brown fox jumps\nover the lazy dog again and\npack my box with five dozen"));
    // where the words are: "The" from x 40, its line on y 250, invisible
    CHECK(c0.flags & LP_CHAR_INVISIBLE);
    CHECK_MSG(std::fabs(c0.quad.x0 - 40) < 3, std::to_string(c0.quad.x0));
    CHECK_MSG(c0.quad.y0 < 250 && c0.quad.y3 > 255, std::to_string(c0.quad.y0) + " " + std::to_string(c0.quad.y3));
    // the page looks the same
    {
        Doc again(d.bytes);
        int w1 = 0, h1 = 0, w2 = 0, h2 = 0;
        lp_page* pg = nullptr;
        CHECK_EQ(lp_page_load(d.doc, 0, nullptr, &pg), LP_OK);
        const std::vector<uint32_t> a = renderLook(pg, 1, 0, w1, h1), b = renderLook(again.pg, 1, 0, w2, h2);
        CHECK(a == b);
        lp_page_close(pg);
    }
    lp_ocr_info info;
    lp_ocr_info_init(&info);
    CHECK_EQ(lp_document_ocr_info(d.doc, 0, &info), LP_OK);
    CHECK_EQ(info.present, 1);
    CHECK_EQ(std::string(info.provider), std::string("Test recogniser"));
    CHECK_EQ(std::string(info.version), std::string("1.2"));
    CHECK_EQ(std::string(info.languages), std::string("en"));
    CHECK_EQ(info.deterministic, 1);
    CHECK_EQ(info.words, 17);
    CHECK(std::string(info.date).rfind("D:", 0) == 0);

    // again: replaced, not added
    CHECK_EQ(lp_document_ocr(d.doc, 0, 1, &p, &o, &done), LP_OK);
    CHECK_EQ(done, 1);
    CHECK_EQ(pageTextOf(d.doc, 0), text);
    // undo takes the second layer back, then the first
    CHECK_EQ(lp_document_undo(d.doc, nullptr), LP_OK);
    CHECK_EQ(pageTextOf(d.doc, 0), text);
    CHECK_EQ(lp_document_undo(d.doc, nullptr), LP_OK);
    CHECK_EQ(pageTextOf(d.doc, 0), std::string(""));
    CHECK_EQ(lp_document_redo(d.doc, nullptr), LP_OK);
    CHECK_EQ(pageTextOf(d.doc, 0), text);

    // saved and opened again
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/ocr-layer.pdf";
    CHECK_EQ(lp_document_save_copy(d.doc, path.c_str(), 0), LP_OK);
    lp_document* out = nullptr;
    CHECK_EQ(lp_document_open_file(d.ctx, path.c_str(), nullptr, &out), LP_OK);
    CHECK_EQ(pageTextOf(out, 0), text);
    lp_ocr_info_init(&info);
    CHECK_EQ(lp_document_ocr_info(out, 0, &info), LP_OK);
    CHECK_EQ(info.words, 17);
    // removed
    CHECK_EQ(lp_document_remove_ocr(out, 0), LP_OK);
    CHECK_EQ(pageTextOf(out, 0), std::string(""));
    lp_ocr_info_init(&info);
    CHECK_EQ(lp_document_ocr_info(out, 0, &info), LP_OK);
    CHECK_EQ(info.present, 0);
    const int undos = lp_document_undo_count(out);
    CHECK_EQ(lp_document_remove_ocr(out, 0), LP_OK);  // nothing to take away: no step
    CHECK_EQ(lp_document_undo_count(out), undos);
    lp_document_close(out);
}

TEST_CASE("ocr: words keep their boundaries when the recogniser gives each the whole line's box") {
    int w = 0, h = 0;
    const std::vector<uint8_t> g = grey(page(kThree), 2, w, h);
    Doc d(imagePage(g, w, h));
    FakeOcr f;
    f.lineBoxes = true;
    const lp_ocr_provider p = f.provider();
    lp_ocr_options o;
    lp_ocr_options_init(&o);
    o.resolution = 2;
    CHECK_EQ(lp_document_ocr(d.doc, 0, 1, &p, &o, nullptr), LP_OK);
    CHECK_EQ(f.words, 17);
    const std::string text = pageTextOf(d.doc, 0);
    CHECK_MSG(text == "The quick brown fox jumps\nover the lazy dog again and\npack my box with five dozen", text);
    lp_page* pg = nullptr;
    CHECK_EQ(lp_page_load(d.doc, 0, nullptr, &pg), LP_OK);
    lp_text* t = nullptr;
    CHECK_EQ(lp_page_text(pg, &t), LP_OK);
    int hits = 0;
    for (const char* word : {"lazy", "dozen", "quick brown"}) {
        lp_search_options so;
        lp_search_options_init(&so);
        so.whole_word = 1;
        int at = 0, count = 0;
        hits += lp_text_find(t, word, &so, 0, &at, &count);
    }
    CHECK_EQ(hits, 3);
    lp_text_close(t);
    lp_page_close(pg);
}

TEST_CASE("ocr: which pages, straightened scans, failures and arguments") {
    FakeOcr f;
    lp_ocr_provider p = f.provider();
    lp_ocr_options o;
    lp_ocr_options_init(&o);
    o.resolution = 2;
    int done = -1;
    // a page with text of its own is left alone unless every page is asked for
    {
        Doc t(page(kThree));
        CHECK_EQ(lp_document_ocr(t.doc, 0, 1, &p, &o, &done), LP_OK);
        CHECK_EQ(done, 0);
        o.pages = LP_OCR_NO_TEXT;
        CHECK_EQ(lp_document_ocr(t.doc, 0, 1, &p, &o, &done), LP_OK);
        CHECK_EQ(done, 0);
        CHECK_EQ(f.calls, 0);
        o.pages = LP_OCR_ALL;
        CHECK_EQ(lp_document_ocr(t.doc, 0, 1, &p, &o, &done), LP_OK);
        CHECK_EQ(done, 1);
        o.pages = LP_OCR_SCANS;
    }
    // a skewed scan: recognised straightened, the words land on the page's slanted lines
    {
        Doc s(skewedScan());
        f.words = 0;
        CHECK_EQ(lp_document_ocr(s.doc, 0, 1, &p, &o, &done), LP_OK);
        CHECK_EQ(done, 1);
        CHECK_EQ(f.words, 17);
        lp_text_char c0;
        const std::string text = pageTextOf(s.doc, 0, &c0);
        CHECK(text.rfind("The quick brown fox jumps", 0) == 0);
        // kThree turned 2 degrees about (200, 150): "The" starts near (40, 250) turned
        const double a = 2 * 3.14159265358979 / 180;
        const double ex = 200 + (40 - 200) * std::cos(a) - (250 - 150) * std::sin(a);
        const double ey = 150 + (40 - 200) * std::sin(a) + (250 - 150) * std::cos(a);
        CHECK_MSG(std::hypot(c0.quad.x0 - ex, c0.quad.y0 - ey) < 5,
                  std::to_string(c0.quad.x0) + "," + std::to_string(c0.quad.y0) + " vs " + std::to_string(ex) + "," +
                      std::to_string(ey));
        // the baseline slopes up by about 2 degrees
        CHECK_MSG(std::fabs(std::atan2(c0.quad.y1 - c0.quad.y0, c0.quad.x1 - c0.quad.x0) - a) < 0.02,
                  std::to_string(c0.quad.y1 - c0.quad.y0));
    }
    // a recogniser that fails, or is cancelled: the error, nothing written
    {
        int w = 0, h = 0;
        Doc d(imagePage(grey(page(kThree), 2, w, h), w, h));
        lp_ocr_provider bad = p;
        bad.recognise = [](void*, const lp_bitmap*, const char*, lp_ocr_sink*, lp_cancel*) { return LP_ERR_IO; };
        CHECK_EQ(lp_document_ocr(d.doc, 0, 1, &bad, &o, &done), LP_ERR_IO);
        CHECK_EQ(done, 0);
        bad.recognise = [](void*, const lp_bitmap*, const char*, lp_ocr_sink*, lp_cancel*) { return LP_ERR_CANCELLED; };
        CHECK_EQ(lp_document_ocr(d.doc, 0, 1, &bad, &o, &done), LP_ERR_CANCELLED);
        CHECK_EQ(lp_document_undo_count(d.doc), 0);
        // arguments
        CHECK_EQ(lp_document_ocr(d.doc, 0, 2, &p, &o, &done), LP_ERR_ARGUMENT);
        lp_ocr_provider none = p;
        none.name = nullptr;
        CHECK_EQ(lp_document_ocr(d.doc, 0, 1, &none, &o, &done), LP_ERR_ARGUMENT);
        none = p;
        none.recognise = nullptr;
        CHECK_EQ(lp_document_ocr(d.doc, 0, 1, &none, &o, &done), LP_ERR_ARGUMENT);
        o.resolution = 9;
        CHECK_EQ(lp_document_ocr(d.doc, 0, 1, &p, &o, &done), LP_ERR_ARGUMENT);
        o.resolution = 2;
        o.pages = 3;
        CHECK_EQ(lp_document_ocr(d.doc, 0, 1, &p, &o, &done), LP_ERR_ARGUMENT);
        lp_ocr_word wd;
        lp_ocr_word_init(&wd);
        CHECK_EQ(lp_ocr_sink_add_word(nullptr, &wd), LP_ERR_ARGUMENT);
        // low confidence left out
        o.pages = LP_OCR_SCANS;
        o.min_confidence = 0.95f;
        CHECK_EQ(lp_document_ocr(d.doc, 0, 1, &p, &o, &done), LP_OK);
        CHECK_EQ(done, 1);
        CHECK_EQ(pageTextOf(d.doc, 0), std::string(""));
    }
}

namespace {

// Joined-up writing drawn as pen strokes: words of loops (a prolate cycloid) whose heights and baseline wander.
std::string cursive(double x, double base, int words, unsigned seed) {
    std::string s = "0.1 0.2 0.7 RG 1 w 1 J 1 j ";
    auto rnd = [&seed]() { seed = seed * 1103515245u + 12345u; return double((seed >> 16) & 0x7fff) / 32767.0; };
    char buf[64];
    for (int w = 0; w < words; ++w) {
        const int loops = 3 + int(rnd() * 4);
        const double drift = (rnd() - 0.5) * 3;
        for (int i = 0; i <= loops * 16; ++i) {
            const double t = i * 2 * 3.14159265 / 16;
            const double hgt = 5 + 3 * std::sin(t * 0.37 + w) + 2 * rnd();
            const double px = x + 1.1 * t - 2.2 * std::sin(t), py = base + drift * t / (loops * 6.28) + hgt * 0.5 * (1 - std::cos(t));
            std::snprintf(buf, sizeof buf, i ? "%.2f %.2f l " : "%.2f %.2f m ", px, py);
            s += buf;
        }
        s += "S ";
        x += 1.1 * loops * 6.28 + 9;
    }
    return s;
}

// A signature: a loose scrawl of big loops.
std::string signature(double x, double y) {
    std::string s = "0.1 0.2 0.7 RG 1.2 w ";
    char buf[64];
    for (int i = 0; i <= 140; ++i) {
        const double t = i * 0.09;
        const double px = x + 7 * t + 9 * std::cos(2.3 * t), py = y + 14 * std::sin(1.7 * t) * std::exp(-0.05 * t);
        std::snprintf(buf, sizeof buf, i ? "%.2f %.2f l " : "%.2f %.2f m ", px, py);
        s += buf;
    }
    return s + "S ";
}

}  // namespace

// A scanned form showing printed labels and handwriting beside them: 430 x 70 pixels at 150 dpi.
std::string handwritingSamplePage() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 206.4 33.6] /Contents 4 0 R "
          "/Resources << /XObject << /Im0 5 0 R >> >> >>");
    b.add(streamObj("", "q 206.4 0 0 33.6 0 0 cm /Im0 Do Q"));
    b.add(streamObj("/Type /XObject /Subtype /Image /Width 430 /Height 70 /ColorSpace /DeviceGray /BitsPerComponent 8 "
                    "/Filter /DCTDecode",
                    std::string(reinterpret_cast<const char*>(kHandwritingSample), sizeof kHandwritingSample)));
    return b.build();
}

TEST_CASE("handwriting: told apart from print") {
    // real handwriting: the dates written on the form, the labels printed
    {
        Doc d(handwritingSamplePage());
        if (!d.pg) { CHECK(false); return; }
        lp_handwriting_options o;
        lp_handwriting_options_init(&o);
        o.resolution = 150.0 / 72;  // the image's own pixels
        lp_handwriting* hw = nullptr;
        CHECK(lp_page_handwriting(d.pg, &o, &hw) == LP_OK);
        if (!hw) return;
        // points of the image (pixels, y up): inside each date, inside each label
        const double dates[2][2] = {{280, 50}, {280, 18}}, labels[2][2] = {{80, 40}, {80, 15}};
        bool dateHw[2] = {}, dateP = false, labelHw = false, labelP = false;
        std::string all;
        for (int i = 0; i < lp_handwriting_count(hw); ++i) {
            lp_writing_region r;
            lp_writing_region_init(&r);
            CHECK(lp_handwriting_get(hw, i, &r) == LP_OK);
            all += std::to_string(r.x0) + "," + std::to_string(r.y0) + "," + std::to_string(r.x1) + "," + std::to_string(r.y1) +
                   (r.handwritten ? " H " : " P ") + std::to_string(r.confidence) + "\n";
            CHECK(r.confidence >= 0.5f && r.confidence <= 1.0f);
            CHECK(r.x0 <= r.x1 && r.y0 <= r.y1);
            auto holds = [&](const double* pt) {
                const double x = pt[0] * 72 / 150, y = pt[1] * 72 / 150;
                return x >= r.x0 && x <= r.x1 && y >= r.y0 && y <= r.y1;
            };
            for (int k = 0; k < 2; ++k) {
                if (holds(dates[k])) (r.handwritten ? dateHw[k] : dateP) = true;
                if (holds(labels[k])) (r.handwritten ? labelHw : labelP) = true;
            }
        }
        CHECK_MSG(dateHw[0] && dateHw[1] && !dateP, all);
        CHECK_MSG(labelP && !labelHw, all);
        lp_writing_region r;
        lp_writing_region_init(&r);
        CHECK(lp_handwriting_get(hw, -1, &r) == LP_ERR_ARGUMENT);
        lp_handwriting_close(hw);
    }
    // drawn print, scanned in grey at 3 px/unit: printed, with pen strokes on the page not taken for print
    const std::string drawn = page(std::string(kThree) + " " + cursive(40, 150, 5, 7) + cursive(40, 120, 4, 11) + signature(250, 50));
    int gw = 0, gh = 0;
    const std::vector<uint8_t> g = grey(drawn, 3, gw, gh);
    Doc d(imagePage(g, gw, gh));
    if (!d.pg) { CHECK(false); return; }
    lp_handwriting* hw = nullptr;
    lp_handwriting_options o;
    lp_handwriting_options_init(&o);
    o.resolution = 3;
    CHECK(lp_page_handwriting(d.pg, &o, &hw) == LP_OK);
    if (!hw) return;
    bool printed[3] = {}, wrong = false;
    std::string all;
    lp_writing_region r;
    for (int i = 0; i < lp_handwriting_count(hw); ++i) {
        lp_writing_region_init(&r);
        CHECK(lp_handwriting_get(hw, i, &r) == LP_OK);
        all += std::to_string(r.x0) + "," + std::to_string(r.y0) + "," + std::to_string(r.x1) + "," + std::to_string(r.y1) +
               (r.handwritten ? " H " : " P ") + std::to_string(r.confidence) + "\n";
        CHECK(r.confidence >= 0.5f && r.confidence <= 1.0f);
        const double my = 0.5 * (r.y0 + r.y1);
        for (int k = 0; k < 3; ++k)
            if (std::fabs(my - (253 - 20 * k)) < 6) {
                if (r.handwritten) wrong = true;
                else printed[k] = true;
            }
    }
    CHECK_MSG(printed[0] && printed[1] && printed[2], all);
    CHECK_MSG(!wrong, all);
    lp_handwriting_close(hw);
    // a page that is not a scan has none unless asked
    {
        Doc v(drawn);
        CHECK(lp_page_handwriting(v.pg, nullptr, &hw) == LP_OK);
        CHECK(lp_handwriting_count(hw) == 0);
        lp_handwriting_close(hw);
    }
    // print alone: nothing handwritten
    const std::vector<uint8_t> g2 = grey(page(kThree), 3, gw, gh);
    Doc p(imagePage(g2, gw, gh));
    CHECK(lp_page_handwriting(p.pg, nullptr, &hw) == LP_OK);
    for (int i = 0; i < lp_handwriting_count(hw); ++i) {
        lp_handwriting_get(hw, i, &r);
        CHECK(!r.handwritten);
    }
    CHECK(lp_handwriting_count(hw) == 3);
    lp_handwriting_close(hw);
    CHECK(lp_page_handwriting(nullptr, nullptr, &hw) == LP_ERR_ARGUMENT);
}

TEST_CASE("lines: ink that fits the lines of an image of text") {
    Doc d(page(kThree));
    lp_lines_options lo;
    lp_lines_options_init(&lo);
    lo.resolution = 3;
    lp_lines* l = nullptr;
    CHECK_EQ(lp_page_lines(d.pg, &lo, &l), LP_OK);
    if (!l) return;
    const std::vector<lp_line> v = linesOf(l);
    CHECK_EQ(v.size(), size_t(3));
    if (v.size() != 3) return;
    lp_line_word quick, lazy;
    lp_line_word_init(&quick);
    lp_line_word_init(&lazy);
    lp_lines_get_word(l, 1, &quick);
    lp_lines_get_word(l, 7, &lazy);
    auto stroke = [](double x0, double x1, double y) {
        std::vector<float> p;
        for (int i = 0; i < 30; ++i) {
            const double t = i / 29.0;
            p.push_back(float(x0 + t * (x1 - x0)));
            p.push_back(float(y + 0.3 * std::sin(i * 2.1)));
        }
        return p;
    };
    // Under "quick" (just below the baseline): that word, its quad over its letters.
    std::vector<float> p = stroke(quick.x0 + 1, quick.x1 - 1, v[0].by0 - 1.5);
    lp_ink_snap s;
    lp_ink_snap_init(&s);
    CHECK_EQ(lp_snap_ink_lines(l, p.data(), int(p.size() / 2), nullptr, &s), LP_OK);
    CHECK(s.kind == LP_MARKUP_UNDERLINE && s.first == 1 && s.count == 1 && s.quad_count == 1);
    CHECK(std::fabs(s.quads[0].x0 - quick.x0) < 1 && std::fabs(s.quads[0].x1 - quick.x1) < 1);
    CHECK(s.quads[0].y0 < v[0].by0 && s.quads[0].y3 > v[0].by0 + v[0].x_height);
    // Through the middle of "lazy": struck out.
    p = stroke(lazy.x0, lazy.x1, v[1].by0 + 0.5 * v[1].x_height);
    lp_ink_snap_init(&s);
    CHECK_EQ(lp_snap_ink_lines(l, p.data(), int(p.size() / 2), nullptr, &s), LP_OK);
    CHECK(s.kind == LP_MARKUP_STRIKEOUT && s.first == 7 && s.count == 1);
    // Between two lines, nothing.
    p = stroke(40, 160, 0.5 * (v[0].by0 + v[1].by0) + 1);
    lp_ink_snap_init(&s);
    CHECK_EQ(lp_snap_ink_lines(l, p.data(), int(p.size() / 2), nullptr, &s), LP_OK);
    CHECK_EQ(s.kind, 0);
    CHECK_EQ(lp_snap_ink_lines(nullptr, p.data(), int(p.size() / 2), nullptr, &s), LP_ERR_ARGUMENT);
    lp_lines_close(l);

    // Pixels, y down: under a word is a larger y.
    int w = 0, h = 0;
    const std::vector<uint8_t> g = grey(page(kThree), 3, w, h);
    lp_lines* gl = nullptr;
    CHECK_EQ(lp_grey_lines(g.data(), w, h, size_t(w), &gl), LP_OK);
    if (!gl) return;
    lp_line first;
    lp_line_init(&first);
    lp_line_word wd;
    lp_line_word_init(&wd);
    lp_lines_get(gl, 0, &first);
    lp_lines_get_word(gl, 1, &wd);
    p = stroke(wd.x0 + 2, wd.x1 - 2, first.by0 + 4);
    lp_ink_snap_init(&s);
    CHECK_EQ(lp_snap_ink_lines(gl, p.data(), int(p.size() / 2), nullptr, &s), LP_OK);
    CHECK(s.kind == LP_MARKUP_UNDERLINE && s.first == 1 && s.count == 1);
    lp_lines_close(gl);
}

TEST_CASE("scan: the small network's gradients match finite differences") {
    using leyenda::scan::TinyCnn;
    // weights and an input from a fixed sequence; every weight compared at a few hundred spots
    uint32_t seed = 12345;
    auto rnd = [&] {
        seed = seed * 1664525u + 1013904223u;
        return float(seed >> 8) / float(1u << 24) - 0.5f;
    };
    std::vector<float> w(TinyCnn::kParams), in(TinyCnn::kIn * TinyCnn::kIn);
    for (float& v : w) v = 0.4f * rnd();
    for (float& v : in) v = rnd() + 0.5f;
    TinyCnn::Trace t;
    const float out = TinyCnn::forward(w.data(), in.data(), &t);
    CHECK(std::isfinite(out));
    CHECK(std::fabs(out - TinyCnn::forward(w.data(), in.data())) < 1e-6f);
    std::vector<float> g(w.size(), 0.f);
    TinyCnn::backward(w.data(), t, 1.f, g.data());
    int bad = 0, tried = 0;
    for (size_t i = 0; i < w.size(); i += 1 + w.size() / 400) {
        const float keep = w[i], e = 1e-2f;
        w[i] = keep + e;
        const double up = TinyCnn::forward(w.data(), in.data());
        w[i] = keep - e;
        const double dn = TinyCnn::forward(w.data(), in.data());
        w[i] = keep;
        const double num = (up - dn) / (2 * e);
        ++tried;
        if (std::fabs(num - g[i]) > 2e-3 + 0.05 * std::fabs(num)) ++bad;  // ReLU and pooling kinks may land in between
    }
    CHECK(tried > 300);
    CHECK(bad <= tried / 50);
}
