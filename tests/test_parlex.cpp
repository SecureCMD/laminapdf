// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Page contents split into tokens on several threads give the same page as read on one.
#include <leyendapdf/leyendapdf.h>

#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "check.h"
#include "pdf_builder.h"

namespace leyenda {
extern int g_parLexMode;
extern size_t g_parLexChunk;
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
                s += "true false null pop 1.5e2 -.5 +3 --4 0.0 0 0 m 1 1 l h\n";  // long tokens, odd numbers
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

std::vector<uint8_t> render(lp_context* ctx, const std::string& path, uint32_t& problems) {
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
