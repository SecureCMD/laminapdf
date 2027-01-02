// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Page contents split into tokens on several threads give the same page as read on one.
#include <leyendapdf/leyendapdf.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "cpu/fork_join.h"
#include "fastpath/fast_numbers.h"
#include "pdf_builder.h"

namespace leyenda {
extern int g_parLexMode;
extern size_t g_parLexChunk;
extern int g_parInterpMode;
extern uint32_t g_parInterpOps;
}  // namespace leyenda

using namespace leyenda::test;

namespace {

// Contents with every kind of token, and constructs a split may fall inside.
std::string contents(int part) {
    std::string s;
    for (int i = 0; i < 120; ++i) {
        const int x = (i * 37 + part * 11) % 180, y = (i * 53) % 260;
        s += "q " + std::to_string(0.1 + (i % 9) / 10.0) + " 0.2 0.7 rg\n";
        s += std::to_string(x) + " " + std::to_string(y) + " 12 7 re f Q % a comment ) ] >> (\n";
        switch (i % 9) {
            case 0:
                s += "BT /F1 9 Tf " + std::to_string(x) + " " + std::to_string(y) +
                     " Td (paren \\( and \\) and (nested (twice)) \\\\) Tj ET\n";
                break;
            case 1:
                s += "BT /F1 8 Tf 10 " + std::to_string(y) + " Td [(A) -120 (rr % not a comment) 40 <4142> (y)] TJ ET\n";
                break;
            case 2:
                s += "/OC << /Type /OCMD /Nested << /A [1 2 (x)] >> >> BDC 1 0 0 RG 2 w 0 0 m " + std::to_string(x) +
                     " " + std::to_string(y) + " l S EMC\n";
                break;
            case 3:
                s += "q 20 0 0 10 " + std::to_string(x) + " " + std::to_string(y) +
                     " cm BI /W 4 /H 2 /CS /G /BPC 8 ID \x10\x80\xff\x40 EI \x20\xa0\x30\x60 EI Q\n";
                break;
            case 4:
                s += "[3 1 (x) <41> /N % in an array\n 2] 0 d 0 0 1 RG " + std::to_string(x) + " 0 m " +
                     std::to_string(x) + " 260 l S [] 0 d\n";
                break;
            case 5:
                s += "true false null pop 1.5e2 -.5 +3 --4 0.0 0 0 m 1 1 l 2 2.5.5 l 7 3l 4 l h\n";  // long tokens, odd numbers
                break;
            case 6:
                s += ") ] } { 0 g " + std::to_string(x) + " 5 3 3 re f\n";  // stray delimiters
                break;
            case 7:
                s += "BX /Unknown 1 2 3 XYZW EX 0.5 G 1 j\n";
                break;
            default:
                s += std::to_string(x) + " " + std::to_string(y) + " m " + std::to_string(x + 9) + " " +
                     std::to_string(y + 3) + " " + std::to_string(x + 2) + " " + std::to_string(y + 9) + " " +
                     std::to_string(x + 5) + " " + std::to_string(y + 1) + " c f*\n";
                break;
        }
    }
    return s;
}

// The page's text with each character's font, marked-content id and flags.
std::string textOf(lp_page* pg) {
    std::string out;
    lp_text* t = nullptr;
    if (lp_page_text(pg, &t) != LP_OK) return "(none)";
    for (int i = 0, n = lp_text_count(t); i < n; ++i) {
        lp_text_char ch;
        lp_text_char_init(&ch);
        if (lp_text_get_char(t, i, &ch) != LP_OK) continue;
        uint32_t style = 0;
        const char* fn = lp_text_font(t, ch.font, &style);
        out += std::to_string(ch.code_point) + "/" + (fn ? fn : "?") + "/" + std::to_string(style) + "/" +
               std::to_string(ch.mcid) + "/" + std::to_string(ch.flags) + "/" + std::to_string(ch.line) + " ";
    }
    lp_text_close(t);
    return out;
}

std::vector<uint8_t> render(lp_context* ctx, const std::string& path, uint32_t& problems, std::string* text = nullptr) {
    std::vector<uint8_t> px(size_t(200) * 280 * 4, 0);
    lp_document* d = nullptr;
    if (lp_document_open_file(ctx, path.c_str(), nullptr, &d) != LP_OK) return {};
    lp_page* pg = nullptr;
    if (lp_page_load(d, 0, nullptr, &pg) == LP_OK) {
        lp_bitmap b = {px.data(), 200, 280, 800, LP_RGBA8};
        lp_render_params rp;
        lp_render_params_init(&rp);
        const double m[6] = {1, 0, 0, -1, 0, 280};
        std::memcpy(rp.matrix, m, sizeof m);
        CHECK(lp_page_render(pg, &rp, &b) == LP_OK);
        problems = lp_page_problems(pg);
        if (text) *text = textOf(pg);
        lp_page_close(pg);
    }
    lp_document_close(d);
    return px;
}

}  // namespace

TEST_CASE("parallel lexing: the same page as read on one thread, wherever the contents are split") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 280] /Contents [4 0 R 5 0 R 6 0 R] "
          "/Resources << /Font << /F1 7 0 R >> >> >>");
    // Three streams; an operator's operands go on from one into the next.
    b.add(streamObj("/Filter /FlateDecode", zlibCompress(contents(0) + "10 10 m 50")));
    b.add(streamObj("", " 60 l S\n" + contents(1)));
    b.add(streamObj("/Filter /FlateDecode", zlibCompress(contents(2) + " 3 4 (unterminated")));
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/parlex-test.pdf";
    {
        const std::string bytes = b.build();
        std::ofstream(path, std::ios::binary).write(bytes.data(), std::streamsize(bytes.size()));
    }
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    co.system_fonts = 0;  // the same output on every machine
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    leyenda::g_parLexMode = 2;
    uint32_t p0 = 0;
    const std::vector<uint8_t> one = render(ctx, path, p0);
    CHECK(!one.empty());
    CHECK(p0 != 0);  // the stray delimiters and the unterminated string are reported
    for (size_t chunk : {size_t(3), size_t(64), size_t(333), size_t(4096), size_t(0)}) {
        leyenda::g_parLexMode = 1;
        leyenda::g_parLexChunk = chunk;
        uint32_t p1 = 0;
        const std::vector<uint8_t> par = render(ctx, path, p1);
        CHECK(par == one);
        CHECK_EQ(p1, p0);
    }
    leyenda::g_parLexMode = 0;
    leyenda::g_parLexChunk = 0;
    lp_context_destroy(ctx);
    std::remove(path.c_str());
}

namespace {

// Contents whose state goes on across wherever they are cut into segments: clips, saved states, text state,
// fonts, dashes, transparency, marked content; and operators only the page's interpreter runs.
std::string segmentContents() {
    std::string s;
    for (int i = 0; i < 60; ++i) {
        const int x = (i * 29) % 170, y = (i * 47) % 250;
        const std::string xs = std::to_string(x), ys = std::to_string(y);
        s += "q " + std::to_string(x / 2) + " 4 " + std::to_string(150 - x / 3) + " 270 re W n\n";
        s += "/P <</MCID " + std::to_string(i) + ">> BDC\n";
        s += "q 1 0 0 1 " + std::to_string(i % 5) + " 0 cm " + std::to_string(0.1 * (i % 7)) + " 0.3 0.6 rg\n";
        s += xs + " " + ys + " 20 9 re f\n";
        switch (i % 11) {
            case 0: s += "/GS1 gs 0 0 1 RG [4 2] 1 d 3 w " + xs + " 0 m " + xs + " 280 l S\n"; break;
            case 1: s += "/GS2 gs 1 0 0 rg 10 " + ys + " 80 30 re f\n"; break;  // a soft mask
            case 2: s += "/Pattern cs /P1 scn " + xs + " " + ys + " 30 30 re f\n"; break;
            case 3: s += "BT /F3 12 Tf " + xs + " " + ys + " Td (ab) Tj ET\n"; break;  // Type 3
            case 4: s += "/Fm1 Do\n"; break;
            case 5: s += "q 15 0 0 9 " + xs + " " + ys + " cm BI /W 2 /H 2 /CS /G /BPC 8 ID \x10\x80\xff\x40 EI Q\n"; break;
            case 6: s += "/CS1 cs 0.2 0.9 0.1 sc " + xs + " 3 40 6 re f\n"; break;  // ICC-less named space
            case 7: s += "0.4 0 0.7 0.1 k 0 1 0 0 K 2 J 1 j 4 M " + xs + " 9 m 90 " + ys + " l 30 60 l s\n"; break;
            case 8:  // paths cut anywhere: current points, closepaths, a matrix and a form inside them, a clip
                s += xs + " " + ys + " m 30 40 l 160 50 170 200 v 90 20 100 60 y h 120 30 l 50 70 l 1 0 0 1 3 2 cm "
                     "20 20 l 180 90 l 30 250 140 270 v h B " + xs + " 5 m 190 5 l 150 270 l h W n 0 0 1 RG " + xs +
                     " 10 m 30 200 l /Fm1 Do 150 " + ys + " l 70 70 80 20 v S 40 40 l 90 " + ys +
                     " l 60 10 l f 30 30 70 70 v 10 " + ys + " l f\n";
                break;
            case 9:  // points very far away, before and after others of the same path
                s += "3 w 0.8 0.4 0 RG " + xs + " 20 m 90 40 l 30000000001 " + ys + "00000000 l 170 " + ys + " l -7000000003 -7000000007 l " +
                     "7000000003 7000000107 l 60 77 l S " + xs + " 30 m 60 90 l 100 9000000000 80 9000000000 120 50 c f\n";
                break;
            default: s += xs + " " + ys + " m 40 50 90 10 " + ys + " 99 c h B*\n"; break;
        }
        s += "Q\n";
        s += "BT /F" + std::to_string(1 + i % 2) + " " + std::to_string(6 + i % 5) + " Tf 1.5 Tc 2 Tw 90 Tz 11 TL " +
             std::to_string(i % 4) + " Tr " + xs + " " + ys + " Td (Line) Tj T* [(A) -200 (B)] TJ (q) ' 1 0.5 (r) \" ET\n";
        s += "EMC Q\n";
    }
    return s;
}

}  // namespace

TEST_CASE("parallel interpretation: the same page as interpreted on one thread, wherever it is cut") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 280] /Contents 4 0 R /Resources << "
          "/Font << /F1 5 0 R /F2 6 0 R /F3 7 0 R >> /ExtGState << /GS1 << /CA 0.6 /ca 0.5 /LW 2 /D [[2 3] 0] >> "
          "/GS2 << /SMask << /S /Luminosity /G 9 0 R >> /ca 0.9 >> >> /Pattern << /P1 10 0 R >> "
          "/XObject << /Fm1 11 0 R >> /ColorSpace << /CS1 /DeviceRGB >> >> >>");
    b.add(streamObj("/Filter /FlateDecode", zlibCompress(segmentContents())));
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Times-Bold >>");
    b.add("<< /Type /Font /Subtype /Type3 /FontBBox [0 0 10 10] /FontMatrix [0.1 0 0 0.1 0 0] /FirstChar 97 "
          "/LastChar 98 /Widths [10 10] /Encoding << /Differences [97 /a /b] >> /CharProcs 8 0 R >>");
    b.add("<< /a 12 0 R /b 13 0 R >>");
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 200 280] /Group << /S /Transparency /CS /DeviceGray >>",
                    "0.8 g 0 0 120 280 re f"));
    b.add(streamObj("/PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 6 6] /XStep 6 /YStep 6 /Resources << >>",
                    "0 0.5 0 rg 0 0 3 3 re f"));
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 200 280] /Resources << >>",
                    "q 0.5 0 0.5 rg 5 5 m 60 140 l 120 20 l f Q"));
    b.add(streamObj("", "10 0 d0 0 0 8 8 re f"));
    b.add(streamObj("", "10 0 d0 4 4 m 8 0 l 0 0 l f"));
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/parinterp-test.pdf";
    {
        const std::string bytes = b.build();
        std::ofstream(path, std::ios::binary).write(bytes.data(), std::streamsize(bytes.size()));
    }
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    co.system_fonts = 0;  // the same output on every machine
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    leyenda::g_parLexMode = 1;
    leyenda::g_parLexChunk = 512;
    leyenda::g_parInterpMode = 2;
    uint32_t p0 = 0;
    std::string t0;
    const std::vector<uint8_t> one = render(ctx, path, p0, &t0);
    CHECK(!one.empty());
    CHECK(t0.size() > 2000);
    size_t inked = 0;
    for (size_t i = 3; i < one.size(); i += 4) inked += one[i] != 0;
    CHECK(inked > one.size() / 8);
    for (uint32_t ops : {1u, 3u, 17u, 200u, 0u}) {
        leyenda::g_parInterpMode = 1;
        leyenda::g_parInterpOps = ops;
        uint32_t p1 = 0;
        std::string t1;
        const std::vector<uint8_t> par = render(ctx, path, p1, &t1);
        CHECK(par == one);
        CHECK_EQ(p1, p0);
        CHECK(t1 == t0);
    }
    leyenda::g_parLexMode = 0;
    leyenda::g_parLexChunk = 0;
    leyenda::g_parInterpMode = 0;
    leyenda::g_parInterpOps = 0;
    lp_context_destroy(ctx);
    std::remove(path.c_str());
}

TEST_CASE("parallel lexing: a string of many MB, across many windows, reads as on one thread") {
    // 8 MB between the parentheses, shown on the page and past it: the interpreter's window over the workers'
    // chunks grows (doubling) until the whole string is in it.
    std::string s(size_t(8) << 20, 'A');
    for (size_t i = 0; i < s.size(); i += 997) s[i] = char('a' + i % 26);
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 280] /Contents 4 0 R /Resources << "
          "/Font << /F1 5 0 R >> >> >>");
    b.add(streamObj("/Filter /FlateDecode",
                    zlibCompress("0 0 1 rg 10 10 50 50 re f BT /F1 12 Tf 20 200 Td (" + s + ") Tj ET 1 0 0 rg 100 100 "
                                 "40 40 re f")));
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>");
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/parlex-long-string.pdf";
    {
        const std::string bytes = b.build();
        std::ofstream(path, std::ios::binary).write(bytes.data(), std::streamsize(bytes.size()));
    }
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    co.system_fonts = 0;  // the same output on every machine
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    leyenda::g_parLexMode = 2;
    uint32_t p0 = 0;
    std::string t0;
    const std::vector<uint8_t> one = render(ctx, path, p0, &t0);
    CHECK(!one.empty());
    CHECK(t0.rfind("97/Courier/", 0) == 0);  // the string's first glyph, "a"
    for (size_t chunk : {size_t(4096), size_t(0)}) {
        leyenda::g_parLexMode = 1;
        leyenda::g_parLexChunk = chunk;
        uint32_t p1 = 0;
        std::string t1;
        const std::vector<uint8_t> par = render(ctx, path, p1, &t1);
        CHECK(par == one);
        CHECK(t1 == t0);
        CHECK_EQ(p1, p0);
    }
    leyenda::g_parLexMode = 0;
    leyenda::g_parLexChunk = 0;
    lp_context_destroy(ctx);
    std::remove(path.c_str());
}

TEST_CASE("parlex: a form read in chunks and segments of any size gives its text and pixels") {
    // Of the size forms are split from, in a page too small to be: there the form would be read on one thread.
    std::string s;
    for (int part = 0; s.size() < (size_t(270) << 10); ++part) s += contents(part);
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 280] /Contents 4 0 R /Resources << /Font << /F1 5 0 R >> "
          "/XObject << /F 6 0 R >> >> >>");
    b.add(streamObj("", "BT /F1 9 Tf 20 20 Td (before) Tj ET /F Do q 0.5 0 0 0.5 50 50 cm /F Do Q BT /F1 9 Tf 20 200 Td (after) Tj ET"));
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 190 270] /Resources << /Font << /F1 5 0 R >> >>",
                    s));
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/parlex-form.pdf";
    {
        const std::string bytes = b.build();
        std::ofstream(path, std::ios::binary).write(bytes.data(), std::streamsize(bytes.size()));
    }
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    co.system_fonts = 0;  // the same output on every machine
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    leyenda::g_parLexMode = 2;
    uint32_t p0 = 0;
    std::string t0;
    const std::vector<uint8_t> one = render(ctx, path, p0, &t0);
    CHECK(!one.empty());
    CHECK(t0.size() > 2000);
    leyenda::g_parLexMode = 0;
    for (size_t chunk : {size_t(512), size_t(0)})
        for (uint32_t ops : {1u, 200u}) {
            leyenda::g_parLexChunk = chunk;
            leyenda::g_parInterpOps = ops;
            uint32_t p1 = 0;
            std::string t1;
            const std::vector<uint8_t> par = render(ctx, path, p1, &t1);
            CHECK(par == one);
            CHECK(t1 == t0);
            CHECK_EQ(p1, p0);
        }
    leyenda::g_parLexChunk = 0;
    leyenda::g_parInterpOps = 0;
    lp_context_destroy(ctx);
    std::remove(path.c_str());
}

TEST_CASE("fork-join: a piece's exception reaches the caller once every piece has run") {
    for (int thrower : {0, 3}) {  // the caller's own piece, then a thread's
        std::atomic<int> ran{0};
        bool caught = false;
        try {
            leyenda::forkJoin(6, [&](int i) {
                if (i == thrower) throw std::runtime_error("piece");
                std::this_thread::sleep_for(std::chrono::milliseconds(20));  // still running when the other throws
                ++ran;
            });
        } catch (const std::runtime_error&) {
            caught = true;
        }
        CHECK(caught);
        CHECK(ran.load() == 5);  // every other piece finished before the call returned
    }
    std::atomic<int> sum{0};
    leyenda::forkJoin(4, [&](int i) { sum += i + 1; });
    CHECK(sum.load() == 10);
    leyenda::forkJoin(0, [&](int) { sum = -1; });
    CHECK(sum.load() == 10);
}

TEST_CASE("numbers: the fast reading agrees with the general one, or leaves the token to it") {
    uint32_t seed = 99;
    const auto next = [&](uint32_t n) {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 9) % n;
    };
    const std::string chars = "00123456789.-+ex /";
    size_t plain = 0, left = 0;
    for (int i = 0; i < 300000; ++i) {
        std::string t;
        if (i % 3) {  // ordinary: a sign or none, digits, a point somewhere or none
            if (next(3) == 0) t += '-';
            const uint32_t digits = 1 + next(18), point = next(24);
            for (uint32_t k = 0; k < digits; ++k) {
                if (k == point) t += '.';
                t += char('0' + next(10));
            }
            if (point == digits) t += '.';
        } else {
            for (uint32_t k = 0, n = 1 + next(8); k < n; ++k) t += chars[next(uint32_t(chars.size()))];
        }
        t += " \n[(/%x"[next(7)];
        const size_t token = t.size();
        t += std::string(next(4) ? 24 : next(24), ' ');
        const uint8_t* const b = reinterpret_cast<const uint8_t*>(t.data());
        const uint8_t* const e = b + t.size();
        const uint8_t *p = b, *q = b;
        double v = 0;
        if (!leyenda::fastpath::plainNumber(p, e, v)) {
            CHECK(p == b);
            ++left;
            continue;
        }
        ++plain;
        bool isInt = false;
        int64_t iv = 0;
        const double w = leyenda::parseNumber(q, e, isInt, iv);
        CHECK_MSG(p == q && !leyenda::malformedNumber(b, q, e) && std::memcmp(&v, &w, sizeof v) == 0, t.substr(0, token));
    }
    CHECK(plain > 50000);
    CHECK(left > 50000);
}

TEST_CASE("numbers: tokens close to an ordinary number are left to the general reading") {
    double v = 0;
    const auto takes = [&](const std::string& t) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(t.data());
        const uint8_t* const b = p;
        const bool ok = leyenda::fastpath::plainNumber(p, b + t.size(), v);
        CHECK_MSG(ok ? p > b : p == b, t);
        return ok;
    };
    const std::string pad(24, ' ');
    for (const char* t : {"1e5", "1E-3", "2.5e2", "+7", "+.5", "-.", ".", "-", "--4", "+-4", "..", "1..2", "1.2.3", "-..5", "3l",
                          "3.l", "1-2", "1.-2", "1234567890123456", "0.1234567890123456", "123456789012345.6",
                          "00000000000000000001", "99999999999999999999999", "1e999", "0x10", "1_0"})
        CHECK_MSG(!takes(t + pad), t);
    // The contents end inside the number or right after it: more might follow.
    for (const char* t : {"1", "-", "12.", "12.5", "-0.25", "123456789012345"}) CHECK_MSG(!takes(t), t);
    // Ordinary ones, their zero's sign and their ends.
    const auto is = [&](const std::string& t, double want) {
        CHECK_MSG(takes(t + pad) && std::memcmp(&v, &want, sizeof v) == 0, t);
    };
    is("0", 0.0);
    is("-0", 0.0);
    is("-0.0", -0.0);
    is(".5", 0.5);
    is("-.5", -0.5);
    is("5.", 5.0);
    is("007", 7.0);
    is("123456789012345", 123456789012345.0);
    is("-99999.9999999999", -99999.9999999999);
    is("0.00000000000001", 0.00000000000001);
    for (const char* end : {"/N", "[", "(s)", "<41>", "%c", "]", ")", "\n", "\r"}) CHECK_MSG(takes("12.5" + std::string(end) + pad) && v == 12.5, end);
}

namespace {

// The page drawn on one thread, then several times in segments of each size: every picture must be the same.
// With 'whole', the page on one thread is that of its contents read whole, not through a window.
void sameHoweverCut(const std::string& pdf, const char* name, bool whole = false) {
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/" + name + ".pdf";
    std::ofstream(path, std::ios::binary).write(pdf.data(), std::streamsize(pdf.size()));
    const auto draw = [&](int mode, uint32_t ops) {
        lp_context_options co;  // a context each time: its fonts start with no glyph loaded
        lp_context_options_init(&co);
        co.font_dir = LEYENDA_TEST_FONT_DIR;
        co.system_fonts = 0;  // the same output on every machine
        lp_context* ctx = nullptr;
        CHECK(lp_context_create(&co, &ctx) == LP_OK);
        leyenda::g_parLexMode = whole && mode == 2 ? 2 : 1;
        leyenda::g_parInterpMode = mode;
        leyenda::g_parInterpOps = ops;
        uint32_t problems = 0;
        std::vector<uint8_t> px = render(ctx, path, problems);
        lp_context_destroy(ctx);
        return px;
    };
    const std::vector<uint8_t> one = draw(2, 0);
    CHECK(!one.empty());
    for (const uint32_t ops : {3u, 17u, 60u, 200u})
        for (int run = 0; run < 4; ++run) CHECK_MSG(draw(1, ops) == one, std::string(name) + ", segments of " + std::to_string(ops));
    leyenda::g_parLexMode = leyenda::g_parInterpMode = 0;
    leyenda::g_parInterpOps = 0;
    std::remove(path.c_str());
}

std::string pageOf(const std::string& contents, const std::string& resources, const std::string& extra = "",
                   const std::string& more = "") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 280] /Contents 4 0 R /Resources << " + resources + " >> >>");
    b.add(streamObj("/Filter /FlateDecode", zlibCompress(contents)));
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Times-Bold >>");
    if (!extra.empty()) b.add(extra);  // object 7
    if (!more.empty()) b.add(more);    // object 8
    return b.build();
}

}  // namespace

TEST_CASE("parallel interpretation: once the page's thread draws the rest itself, it keeps the order") {
    // Translucent shapes filled and stroked at once need groups, which the segments' threads leave to the page's
    // thread; after a few in a row it stops giving segments out. Overlapping shapes show any change of order.
    const auto shapes = [](int n) {
        std::string s;
        for (int i = 0; i < n; ++i)
            s += std::to_string(0.1 * (i % 11)) + " " + std::to_string(0.1 * (i % 7)) + " 0.4 rg " +
                 std::to_string((i * 37) % 150) + " " + std::to_string((i * 53) % 220) + " 45 50 re B\n";
        return s;
    };
    std::string path = "0.9 0.1 0.2 rg 10 10 m\n";  // longer than a segment: the last cut falls inside it
    for (int i = 0; i < 900; ++i) path += std::to_string((i * 71) % 190) + " " + std::to_string((i * 43) % 270) + " l\n";
    path += "h f*\n";
    const std::string gs = "/ExtGState << /G << /ca 0.6 /CA 0.7 >> >>";
    sameHoweverCut(pageOf("/G gs 3 w " + shapes(1200), gs), "order-shapes");
    sameHoweverCut(pageOf("/G gs 3 w " + shapes(40) + path + shapes(40) + path + shapes(300), gs), "order-path");
    sameHoweverCut(pageOf("/G gs 3 w " + shapes(5) + path + shapes(400), gs), "order-early-path");
}

TEST_CASE("text without a font draws nothing, on one thread or several") {
    // Every code of the text shown with no font is, as a number, one of the glyphs the first font has loaded.
    std::string s = "BT /F1 14 Tf 10 250 Td";
    for (int i = 33; i < 126; ++i) s += std::string(" (") + (i == '(' || i == ')' || i == '\\' ? "\\" : "") + char(i) + ") Tj" + (i % 20 ? "" : " -100 -16 Td");
    s += " ET\n";
    const std::string lost = " 12 TL 20 60 Td ( !\"#$%&) Tj T* (012345) Tj ET\n";
    const std::string fonts = "/Font << /F1 5 0 R /F2 6 0 R >>";
    const std::string with = s + "BT /Missing 30 Tf" + lost + "BT /F2 10 Tf 5 5 Td (end) Tj ET";
    const std::string without = s + "BT /F2 10 Tf 5 5 Td (end) Tj ET";
    sameHoweverCut(pageOf(with, fonts), "no-font");
    const auto alone = [](const std::string& pdf) {
        const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/no-font-alone.pdf";
        std::ofstream(path, std::ios::binary).write(pdf.data(), std::streamsize(pdf.size()));
        lp_context_options co;
        lp_context_options_init(&co);
        co.font_dir = LEYENDA_TEST_FONT_DIR;
        co.system_fonts = 0;  // the same output on every machine
        lp_context* ctx = nullptr;
        CHECK(lp_context_create(&co, &ctx) == LP_OK);
        uint32_t problems = 0;
        std::vector<uint8_t> px = render(ctx, path, problems);
        lp_context_destroy(ctx);
        std::remove(path.c_str());
        return px;
    };
    CHECK(alone(pageOf(with, fonts)) == alone(pageOf(without, fonts)));
}

TEST_CASE("parallel interpretation: clips above a soft mask come back when the mask is replaced") {
    // Each block sets a mask, clips above it, then ends the mask under the clip, which is pushed again: the one of
    // this block, not of one before. Plain shapes between blocks let segments start and end anywhere.
    std::string s;
    for (int i = 0; i < 120; ++i) {
        const std::string x = std::to_string((i * 37) % 150), y = std::to_string((i * 53) % 230);
        s += "q /M gs " + x + " " + y + " m " + x + " " + std::to_string((i * 53) % 230 + 40) + " l 190 " + y + " l h W n\n";
        for (int k = 0; k < i % 9; ++k) s += "0.2 0.6 0." + std::to_string(k) + " rg " + x + " " + y + " 9 9 re f\n";
        s += "q " + x + " " + y + " 30 25 re W* n /N gs 0." + std::to_string(i % 10) + " 0.3 0.5 rg 0 0 200 280 re f Q\n";
        s += "0.8 0." + std::to_string(i % 7) + " 0.1 rg 0 0 200 280 re f Q\n";
        for (int k = 0; k < i % 13; ++k) s += std::to_string((i + k * 31) % 190) + " " + y + " 5 5 re f\n";
    }
    sameHoweverCut(pageOf(s, "/ExtGState << /M << /SMask << /S /Luminosity /G 7 0 R >> >> /N << /SMask /None >> >>",
                          streamObj("/Type /XObject /Subtype /Form /BBox [0 0 200 280] /Group << /S /Transparency /CS "
                                    "/DeviceGray >>", "0.6 g 0 0 200 280 re f")),
                   "mask-clips");
}

TEST_CASE("parallel interpretation: text that clips, in a mode set long before it, clips the same") {
    // The mode is set once per block, before other shapes, so segments may start between it and the text.
    std::string s;
    for (int i = 0; i < 60; ++i) {
        const std::string x = std::to_string((i * 37) % 120), y = std::to_string((i * 53) % 240);
        const std::string mode = std::to_string(4 + i % 4);
        s += "q " + mode + " Tr 0.4 0.1 0.7 rg\n";
        for (int k = 0; k < i % 11; ++k) s += std::to_string((i + k * 31) % 190) + " " + y + " 5 5 re f\n";
        s += "BT /F2 40 Tf " + x + " " + y + " Td (Clip) Tj ET\n";
        if (i % 3 == 0) s += "BT /F1 30 Tf 9 TL " + x + " " + y + " Td 1 0 (ab) \" (cd) ' ET\n";
        for (int k = 0; k < 1 + i % 6; ++k) s += "0.9 0." + std::to_string(k) + " 0.2 rg 0 " + std::to_string(k * 9 + i) + " 200 90 re f\n";
        s += "Q 0.1 0.8 0.3 rg " + y + " " + x + " 7 7 re f\n";
    }
    sameHoweverCut(pageOf(s, "/Font << /F1 5 0 R /F2 6 0 R >>"), "text-clips");
}

TEST_CASE("parallel interpretation: translucent text knocks out its own glyphs the same on any thread") {
    // Each text object overlaps its own glyphs (negative character spacing) at half opacity, some under TK false,
    // between opaque shapes, so segments start and end on both sides of them.
    std::string s;
    for (int i = 0; i < 80; ++i) {
        const std::string x = std::to_string((i * 37) % 120), y = std::to_string((i * 53) % 240);
        s += std::string(i % 4 == 3 ? "/Off" : "/Half") + " gs 0." + std::to_string(i % 10) + " 0.2 0.6 rg\n";
        for (int k = 0; k < i % 7; ++k) s += std::to_string((i + k * 31) % 190) + " " + y + " 5 5 re f\n";
        s += "BT /F2 36 Tf -12 Tc " + x + " " + y + " Td (WWMM) Tj ET\n";
        s += "/Opaque gs 0.9 0." + std::to_string(i % 7) + " 0.1 rg " + y + " " + x + " 7 7 re f\n";
    }
    sameHoweverCut(pageOf(s, "/Font << /F1 5 0 R /F2 6 0 R >> /ExtGState << /Half << /ca 0.5 >> "
                             "/Off << /ca 0.5 /TK false >> /Opaque << /ca 1 >> >>"),
                   "text-knockout");
}

TEST_CASE("inline images longer than the window contents are read through end where they do read whole") {
    // Samples full of " EI Q q ": only the size, /L or the zlib stream's end tell where the data ends. The last
    // image is small, and lies across a window's end or not depending on the filler before it.
    const auto samples = [](size_t n) {
        std::string d;
        while (d.size() < n) d += " EI Q q 1 0 0 rg 0 0 200 280 re f ";
        d.resize(n);
        return d;
    };
    const auto stored = [](const std::string& data) {  // a zlib stream of stored blocks
        std::string z = "\x78\x01";
        for (size_t k = 0; k < data.size();) {
            const size_t n = std::min<size_t>(65535, data.size() - k);
            z += char(k + n == data.size() ? 1 : 0);
            for (const size_t v : {n, ~n}) z += char(v & 0xff), z += char((v >> 8) & 0xff);
            z.append(data, k, n);
            k += n;
        }
        uint32_t a = 1, b = 0;
        for (const unsigned char ch : data) a = (a + ch) % 65521, b = (b + a) % 65521;
        for (int sh = 24; sh >= 0; sh -= 8) z += char(((b << 16 | a) >> sh) & 0xff);
        return z;
    };
    const std::string big = samples(2100 * 2000), packed = stored(big);
    const std::string dims = "BI /W 2100 /H 2000 /BPC 8 /CS /G ";
    const std::string end = "\nEI Q 0 0.5 0 rg 150 10 40 40 re f ";
    const std::pair<const char*, std::string> cases[] = {
        {"raw", dims + "ID " + big + end},
        {"flate", dims + "/F /Fl ID " + packed + end},
        {"length", dims + "/F [/Fl] /L " + std::to_string(packed.size()) + " ID " + packed + end},
    };
    for (const auto& [name, image] : cases)
        sameHoweverCut(pageOf("q 100 0 0 100 10 100 cm " + image, ""), (std::string("inline-") + name).c_str(), true);
    for (const size_t before : {0u, 40u, 90u, 130u}) {
        const size_t window = size_t(1) << 20;
        const std::string head = "0 0 1 rg 5 5 20 20 re f %";
        sameHoweverCut(pageOf(head + std::string(window - before - head.size(), 'x') + "\nq 50 0 0 50 10 100 cm BI /W 8 /H 8 "
                              "/BPC 8 /CS /G ID " + samples(64) + end, ""), "inline-edge", true);
    }
}

TEST_CASE("parallel interpretation: a state whose soft mask was replaced comes back the same") {
    // A mask with two clips above it (one deeper than the mask's own place takes the other's); inside q ... Q, another mask with another clip in its place. The Q brings the
    // first ones back, a q ... Q pair follows, and then the first mask is ended under its clips.
    std::string s;
    for (int i = 0; i < 100; ++i) {
        const std::string x = std::to_string((i * 37) % 120), y = std::to_string((i * 53) % 200);
        const auto fills = [&](int n, const char* rgb) {
            std::string f = std::string(rgb) + " rg\n";
            for (int k = 0; k < n; ++k) f += std::to_string((i * 7 + k * 31) % 190) + " " + std::to_string((i * 11 + k * 17) % 270) + " 9 9 re f\n";
            return f;
        };
        s += "q /M gs " + x + " " + y + " 90 60 re W n\n" + std::to_string((i * 37) % 120 + 30) + " " + y +
             " 90 40 re W n\n" + fills(i % 5, "0.2 0.6 0.1");
        s += "q /L gs " + y + " " + x + " 40 90 re W n\n" + fills(1 + i % 7, "0.7 0.1 0.5");
        s += "0 0 200 280 re f\n" + fills(i % 11, "0.1 0.2 0.9") + "Q\n" + fills(i % 6, "0.9 0.6 0.1");
        s += "q 1 0 0 1 3 3 cm " + fills(1 + i % 3, "0.3 0.3 0.3") + "Q\n";
        s += "/N gs 0.5 0.8 0.9 rg 0 0 200 280 re f Q\n" + fills(i % 13, "0.4 0.9 0.4");
    }
    std::string mask2 = "0.3 g 0 0 200 280 re f";
    mask2 = "<< /Type /XObject /Subtype /Form /BBox [0 0 200 280] /Group << /S /Transparency /CS /DeviceGray >> /Length " +
            std::to_string(mask2.size()) + " >>\nstream\n" + mask2 + "\nendstream";
    sameHoweverCut(pageOf(s, "/ExtGState << /M << /SMask << /S /Luminosity /G 7 0 R >> >> /L << /SMask << /S /Luminosity /G 8 0 R "
                             ">> >> /N << /SMask /None >> >>",
                          streamObj("/Type /XObject /Subtype /Form /BBox [0 0 200 280] /Group << /S /Transparency /CS "
                                    "/DeviceGray >>", "0.6 g 0 0 200 280 re f"), mask2),
                   "mask-back");
}
