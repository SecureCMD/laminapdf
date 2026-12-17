// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CMaps, and page text through the C API: extraction, lines and blocks, hit testing, selection, search.
#include <laminapdf/laminapdf.h>

#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "font/cmap.h"
#include "pdf_builder.h"
#include "text/text.h"

using namespace lamina;
using namespace lamina::test;

namespace {

const std::string kHelv = "/F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>";

// Pages of 600 x 800 with the given contents; extra objects are numbered after the pages' content streams.
std::string pages(const std::vector<std::string>& contents, const std::string& resources,
                  const std::vector<std::string>& extra = {}) {
    PdfBuilder b;
    const int n = int(contents.size());
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    std::string kids;
    for (int i = 0; i < n; ++i) kids += std::to_string(3 + 2 * i) + " 0 R ";
    b.add("<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(n) + " >>");
    for (int i = 0; i < n; ++i) {
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents " + std::to_string(4 + 2 * i) +
              " 0 R /Resources << " + resources + " >> >>");
        b.add(streamObj("", contents[size_t(i)]));
    }
    for (const auto& o : extra) b.add(o);
    return b.build();
}

struct Doc {
    lp_context* ctx = nullptr;
    lp_document* doc = nullptr;
    std::string bytes;
    explicit Doc(std::string pdf) : bytes(std::move(pdf)) {
        lp_context_options co;
        lp_context_options_init(&co);
        co.font_dir = LAMINA_TEST_FONT_DIR;
        lp_context_create(&co, &ctx);
        if (ctx) lp_document_open_memory(ctx, bytes.data(), bytes.size(), nullptr, nullptr, nullptr, &doc);
    }
    ~Doc() {
        lp_document_close(doc);
        lp_context_destroy(ctx);
    }
    // The text of a page, or null.
    lp_text* text(int index) const {
        lp_page* pg = nullptr;
        if (!doc || lp_page_load(doc, index, nullptr, &pg) != LP_OK) return nullptr;
        lp_text* t = nullptr;
        lp_page_text(pg, &t);
        lp_page_close(pg);  // the text outlives the page
        return t;
    }
};

std::string all(const lp_text* t) {
    const int n = lp_text_count(t);
    std::string s(lp_text_utf8(t, 0, n, nullptr, 0), '\0');
    lp_text_utf8(t, 0, n, s.data(), s.size() + 1);
    return s;
}

int find(const lp_text* t, const char* q, int* count = nullptr, int start = 0, const lp_search_options* o = nullptr) {
    int i = -1, n = 0;
    if (!lp_text_find(t, q, o, start, &i, &n)) return -1;
    if (count) *count = n;
    return i;
}

}  // namespace

TEST_CASE("cmap: codespace, CIDs and Unicode") {
    const std::string src =
        "/CIDInit /ProcSet findresource begin 12 dict begin begincmap\n"
        "/CMapName /Test def /WMode 0 def\n"
        "2 begincodespacerange <00> <80> <8140> <9FFC> endcodespacerange\n"
        "1 begincidrange <8140> <817E> 633 endcidrange\n"
        "1 begincidchar <41> 34 endcidchar\n"
        "3 beginbfchar <41> <0041> <42> <D835DC00> <43> <00660069> endbfchar\n"
        "2 beginbfrange <61> <63> <0061> <8141> <8143> [<3042> <3044> <3046>] endbfrange\n"
        "endcmap CMapName currentdict /CMap defineresource pop end end\n";
    CMap m;
    CHECK(m.parse(reinterpret_cast<const uint8_t*>(src.data()), src.size()));
    const uint8_t s[] = {0x41, 0x81, 0x42, 0x62};
    uint32_t code = 0;
    CHECK_EQ(m.next(s, 4, code), size_t(1));
    CHECK_EQ(code, 0x41u);
    CHECK_EQ(m.next(s + 1, 3, code), size_t(2));
    CHECK_EQ(code, 0x8142u);
    CHECK_EQ(m.next(s + 1, 1, code), size_t(0));  // a truncated two-byte code
    CHECK_EQ(m.cid(0x8142), 635u);
    CHECK_EQ(m.cid(0x41), 34u);
    char32_t u[4];
    CHECK_EQ(m.unicode(0x42, u, 4), 1);
    CHECK_EQ(uint32_t(u[0]), 0x1D400u);  // surrogate pair
    CHECK_EQ(m.unicode(0x43, u, 4), 2);  // "fi" as two code points
    CHECK_EQ(m.unicode(0x62, u, 4), 1);
    CHECK_EQ(uint32_t(u[0]), uint32_t('b'));
    CHECK_EQ(m.unicode(0x8142, u, 4), 1);
    CHECK_EQ(uint32_t(u[0]), 0x3044u);
    CHECK_EQ(m.unicode(0x90, u, 4), 0);
}

TEST_CASE("text: folding") {
    CHECK_EQ(uint32_t(foldCase(U'Á')), uint32_t(U'á'));
    CHECK_EQ(uint32_t(foldDiacritic(U'á')), uint32_t('a'));
    CHECK_EQ(uint32_t(foldDiacritic(U'Ł')), uint32_t('L'));
    CHECK_EQ(uint32_t(foldCase(U'Ω')), uint32_t(U'ω'));
    CHECK_EQ(uint32_t(foldCase(U'Ж')), uint32_t(U'ж'));
    const std::u32string u = utf8ToUtf32("a\xC3\xA9\xE2\x82\xAC\xF0\x9D\x90\x80", 10);
    CHECK(u == std::u32string(U"aé€\U0001D400"));
}

TEST_CASE("text: lines, blocks, spaces and quads") {
    // Two lines of one paragraph, a gap made by TJ, and a second block lower down.
    Doc d(pages({"BT /F1 20 Tf 72 700 Td [(Hello) -400 (World)] TJ ( again) Tj 0 -24 Td (second line) Tj "
                 "0 -200 Td (Far \\351t\\351) Tj ET"},
                "/Font << " + kHelv + " >>"));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    CHECK(all(t) == "Hello World again\nsecond line\n\nFar \xC3\xA9t\xC3\xA9");
    lp_text_char c;
    lp_text_char_init(&c);
    CHECK(lp_text_get_char(t, 0, &c) == LP_OK);
    CHECK_EQ(c.code_point, uint32_t('H'));
    CHECK(std::abs(c.quad.x0 - 72) < 0.01 && std::abs(c.quad.y0 - (700 - 0.2 * 20)) < 1.5);
    CHECK(c.quad.y3 > 710 && c.quad.x1 > 80 && c.quad.x1 < 90);
    CHECK(std::abs(c.font_size - 20) < 0.01);
    CHECK_EQ(c.line, 0);
    CHECK(lp_text_get_char(t, 5, &c) == LP_OK);  // the space TJ made
    CHECK_EQ(c.code_point, uint32_t(' '));
    CHECK(c.flags & LP_CHAR_SYNTHETIC);
    lp_text_get_char(t, find(t, "second"), &c);
    CHECK_EQ(c.line, 1);
    CHECK_EQ(c.block, 0);
    lp_text_get_char(t, find(t, "far"), &c);
    CHECK_EQ(c.line, 2);
    CHECK_EQ(c.block, 1);

    // Hit testing: the middle of "W", and a point near but outside the text.
    const int w = find(t, "world");
    lp_text_get_char(t, w, &c);
    CHECK_EQ(lp_text_hit(t, (c.quad.x0 + c.quad.x2) / 2, (c.quad.y0 + c.quad.y2) / 2, 0), w);
    CHECK_EQ(lp_text_hit(t, 300, 400, 5), -1);
    CHECK(lp_text_hit(t, 71, 705, 5) == 0);
    int first = -1;
    CHECK_EQ(lp_text_word(t, w + 2, &first), 5);
    CHECK_EQ(first, w);

    // Selection across the line break: one quad per line.
    lp_quad q[4];
    const int from = find(t, "again");
    CHECK_EQ(lp_text_selection(t, from, find(t, "line") + 4 - from, q, 4), 2);
    CHECK(q[1].y0 < q[0].y0 - 20);
    lp_text_close(t);
}

TEST_CASE("text: search options") {
    Doc d(pages({"BT /F1 12 Tf 72 700 Td (Caf\\351 cafe CAFE) Tj 0 -14 Td (recon-) Tj 0 -14 Td (struction catalog) Tj ET"},
                "/Font << " + kHelv + " >>"));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    int n = 0;
    CHECK_EQ(find(t, "cafe", &n), 0);
    CHECK_EQ(n, 4);
    CHECK_EQ(find(t, "cafe", nullptr, 1), 5);
    lp_search_options o;
    lp_search_options_init(&o);
    o.match_diacritics = 1;
    CHECK_EQ(find(t, "cafe", nullptr, 0, &o), 5);
    o.match_case = 1;
    CHECK_EQ(find(t, "CAFE", nullptr, 0, &o), 10);
    CHECK_EQ(find(t, "Caf\xC3\xA9", nullptr, 0, &o), 0);
    // A hyphen at the end of a line joins the word; spaces match any white space.
    const int r = find(t, "reconstruction", &n);
    CHECK_EQ(r, find(t, "recon"));
    CHECK(n > 14);
    CHECK(find(t, "construction   catalog") >= 0);
    lp_search_options ww;
    lp_search_options_init(&ww);
    ww.whole_word = 1;
    CHECK_EQ(find(t, "catalog", nullptr, 0, &ww), find(t, "catalog"));
    CHECK_EQ(find(t, "cata", nullptr, 0, &ww), -1);
    CHECK_EQ(find(t, "   "), -1);
    lp_text_close(t);
}

TEST_CASE("text: forms drawn twice, invisible and rotated text") {
    const std::string form =
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 200 50] /Resources << /Font << " + kHelv + " >> >>",
                  "BT /F1 10 Tf 0 10 Td (Stamp) Tj ET");
    Doc d(pages({"q 1 0 0 1 100 600 cm /X0 Do Q q 1 0 0 1 100 300 cm /X0 Do Q "
                 "BT /F1 10 Tf 3 Tr 72 100 Td (Hidden) Tj ET "
                 "BT /F1 10 Tf 0 1 -1 0 500 100 Tm (Up) Tj ET"},
                "/Font << " + kHelv + " >> /XObject << /X0 5 0 R >>", {form}));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    const int a = find(t, "stamp"), b = find(t, "stamp", nullptr, a + 1);
    CHECK(a >= 0 && b > a);
    lp_text_char c1, c2;
    lp_text_char_init(&c1);
    lp_text_char_init(&c2);
    lp_text_get_char(t, a, &c1);
    lp_text_get_char(t, b, &c2);
    CHECK(std::abs(c1.quad.x0 - 100) < 0.01 && std::abs(c2.quad.x0 - 100) < 0.01);
    CHECK(std::abs((c1.quad.y0 - c2.quad.y0) - 300) < 0.01);
    lp_text_get_char(t, find(t, "hidden"), &c1);
    CHECK(c1.flags & LP_CHAR_INVISIBLE);
    lp_text_get_char(t, find(t, "up"), &c1);
    CHECK(c1.quad.y1 > c1.quad.y0 + 4 && std::abs(c1.quad.x1 - c1.quad.x0) < 0.01);  // the baseline runs up
    lp_text_close(t);
}

TEST_CASE("text: Type0 font with ToUnicode and a one-byte codespace") {
    const std::string cmap =
        "begincmap 2 begincodespacerange <00> <7F> <8000> <FFFF> endcodespacerange "
        "1 begincidrange <00> <7F> 0 endcidrange 1 begincidrange <8000> <FFFF> 128 endcidrange endcmap";
    const std::string tu =
        "begincmap 1 begincodespacerange <00> <FFFF> endcodespacerange "
        "2 beginbfchar <41> <0041> <8001> <00DF> endbfchar 1 beginbfrange <61> <63> <0430> endbfrange endcmap";
    const std::string font =
        "/F2 << /Type /Font /Subtype /Type0 /BaseFont /Test /Encoding 5 0 R /ToUnicode 6 0 R "
        "/DescendantFonts [<< /Type /Font /Subtype /CIDFontType2 /BaseFont /Test /DW 500 "
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> >>] >>";
    Doc d(pages({"BT /F2 12 Tf 72 700 Td <4180016162> Tj ET"}, "/Font << " + font + " >>",
                {streamObj("/Type /CMap", cmap), streamObj("", tu)}));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    CHECK(all(t) == "A\xC3\x9F\xD0\xB0\xD0\xB1");  // A ß а б
    lp_text_char c;
    lp_text_char_init(&c);
    lp_text_get_char(t, 2, &c);
    CHECK(std::abs(c.quad.x0 - (72 + 2 * 6)) < 0.01);  // two 500-unit advances before it
    lp_text_close(t);
}

TEST_CASE("text: document search, without text, and cancellation") {
    Doc d(pages({"BT /F1 12 Tf 72 700 Td (alpha beta) Tj ET", "BT /F1 12 Tf 72 700 Td (gamma) Tj ET",
                 "BT /F1 12 Tf 72 700 Td (beta beta) Tj ET"},
                "/Font << " + kHelv + " >>"));
    CHECK(d.doc != nullptr);
    if (!d.doc) return;
    struct Hit {
        int page, index, count;
    };
    std::vector<Hit> hits;
    auto cb = [](void* u, int p, int i, int n) {
        static_cast<std::vector<Hit>*>(u)->push_back({p, i, n});
        return 0;
    };
    CHECK(lp_document_search(d.doc, "BETA", nullptr, 0, -1, cb, &hits, nullptr) == LP_OK);
    CHECK_EQ(hits.size(), size_t(3));
    if (hits.size() == 3) {
        CHECK(hits[0].page == 0 && hits[0].index == 6 && hits[0].count == 4);
        CHECK(hits[1].page == 2 && hits[1].index == 0);
        CHECK(hits[2].page == 2 && hits[2].index == 5);
    }
    // Stopping from the callback.
    hits.clear();
    auto stop = [](void* u, int p, int i, int n) {
        static_cast<std::vector<Hit>*>(u)->push_back({p, i, n});
        return 1;
    };
    CHECK(lp_document_search(d.doc, "beta", nullptr, 1, 2, stop, &hits, nullptr) == LP_OK);
    CHECK(hits.size() == 1 && hits[0].page == 2);
    lp_cancel* cancel = nullptr;
    CHECK(lp_cancel_create(&cancel) == LP_OK);
    lp_cancel_fire(cancel);
    CHECK(lp_document_search(d.doc, "beta", nullptr, 0, -1, cb, &hits, cancel) == LP_ERR_CANCELLED);
    lp_cancel_destroy(cancel);

    lp_load_options lo;
    lp_load_options_init(&lo);
    lo.text = 0;
    lp_page* pg = nullptr;
    CHECK(lp_page_load(d.doc, 0, &lo, &pg) == LP_OK);
    lp_text* t = nullptr;
    CHECK(lp_page_text(pg, &t) == LP_ERR_UNSUPPORTED);
    CHECK(t == nullptr);
    lp_page_close(pg);
}

TEST_CASE("text: block kinds, Markdown and JSON") {
    const std::string res = "/Font << " + kHelv +
                            " /F2 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold /Encoding /WinAnsiEncoding >> >>";
    const std::string content =
        "BT /F1 8 Tf 40 780 Td (Annual report) Tj ET "                            // running header
        "BT /F2 20 Tf 40 720 Td (Results) Tj ET "                                 // heading 1
        "BT /F1 10 Tf 40 690 Td (Sales grew in every region and the infor-) Tj ET "
        "BT /F1 10 Tf 40 678 Td (mation is \\(final\\) for *all* of them.) Tj ET "
        "BT /F2 12 Tf 40 640 Td (Regions) Tj ET "                                 // heading 2
        "BT /F1 10 Tf 40 620 Td (\\225 North) Tj ET "                             // list items (WinAnsi bullet)
        "BT /F1 10 Tf 40 608 Td (\\225 South with ) Tj /F2 10 Tf (bold) Tj /F1 10 Tf ( words) Tj ET "
        "BT /F1 10 Tf 40 570 Td (1. First) Tj ET "
        "BT /F1 9 Tf 40 520 Td (Figure 2. Sales by region) Tj ET "                // caption
        "BT /F1 8 Tf 290 20 Td (12) Tj ET";                                       // footer
    Doc d(pages({content}, res));
    lp_text* t = d.text(0);
    CHECK(t);
    std::vector<lp_text_block> b;
    for (int i = 0; i < lp_text_block_count(t); ++i) {
        lp_text_block x;
        lp_text_block_init(&x);
        lp_text_get_block(t, i, &x);
        b.push_back(x);
    }
    CHECK_EQ(b.size(), size_t(9));
    if (b.size() == 9) {
        CHECK_EQ(b[0].kind, LP_BLOCK_HEADER);
        CHECK(b[1].kind == LP_BLOCK_HEADING && b[1].level == 1 && b[1].bold && b[1].font_size == 20);
        CHECK(b[2].kind == LP_BLOCK_PARAGRAPH && !b[2].bold);
        CHECK(b[3].kind == LP_BLOCK_HEADING && b[3].level == 2);
        CHECK(b[4].kind == LP_BLOCK_LIST_ITEM && b[5].kind == LP_BLOCK_LIST_ITEM && b[6].kind == LP_BLOCK_LIST_ITEM);
        CHECK_EQ(b[7].kind, LP_BLOCK_CAPTION);
        CHECK_EQ(b[8].kind, LP_BLOCK_FOOTER);
        char buf[256];
        lp_text_plain(t, b[2].first, b[2].count, buf, sizeof buf);
        CHECK_EQ(std::string(buf), "Sales grew in every region and the information is (final) for *all* of them.");
        lp_text_char c;
        lp_text_char_init(&c);
        lp_text_get_char(t, b[2].first, &c);
        CHECK_EQ(c.block, 2);
        uint32_t style = 99;
        CHECK_EQ(std::string(lp_text_font(t, c.font, &style)), "Helvetica");
        CHECK_EQ(style, 0u);
        lp_text_get_char(t, b[1].first, &c);
        CHECK_EQ(std::string(lp_text_font(t, c.font, &style)), "Helvetica-Bold");
        CHECK_EQ(style, uint32_t(LP_FONT_BOLD));
        CHECK(lp_text_font(t, 99, nullptr) == nullptr);
    }
    std::string md(lp_text_markdown(t, 0, nullptr, 0), '\0');
    lp_text_markdown(t, 0, md.data(), md.size() + 1);
    CHECK_EQ(md, "# Results\n\nSales grew in every region and the information is (final) for \\*all\\* of them.\n\n"
                 "## Regions\n\n- North\n\n- South with **bold** words\n\n- 1. First\n\nFigure 2. Sales by region\n");
    std::string all(lp_text_markdown(t, LP_MARKDOWN_HEADERS_FOOTERS, nullptr, 0), '\0');
    lp_text_markdown(t, LP_MARKDOWN_HEADERS_FOOTERS, all.data(), all.size() + 1);
    CHECK(all.find("Annual report") == 0 && all.find("12\n") != std::string::npos);
    std::string js(lp_text_json(t, nullptr, 0), '\0');
    lp_text_json(t, js.data(), js.size() + 1);
    CHECK(js.find("{\"page\":0,\"width\":600,\"height\":800,\"rotate\":0,\"body_font_size\":10,\"blocks\":[") == 0);
    CHECK(js.find("{\"kind\":\"heading\",\"level\":1,") != std::string::npos);
    CHECK(js.find("\"kind\":\"list_item\"") != std::string::npos);
    CHECK(js.find("\"text\":\"Sales grew in every region and the information is (final) for *all* of them.\"") !=
          std::string::npos);
    lp_text_close(t);
}

TEST_CASE("text: snippets") {
    Doc d(pages({"BT /F1 10 Tf 40 700 Td (The quick brown fox jumps over the lazy dog) Tj ET "
                 "BT /F1 10 Tf 40 688 Td (and runs away.) Tj ET"},
                "/Font << " + kHelv + " >>"));
    lp_text* t = d.text(0);
    int n = 0;
    const int at = find(t, "fox", &n);
    CHECK(at >= 0);
    char buf[128];
    int mo = -1, ml = -1;
    lp_text_snippet(t, at, n, 12, buf, sizeof buf, &mo, &ml);
    CHECK_EQ(std::string(buf), "\xE2\x80\xA6quick brown fox jumps over\xE2\x80\xA6");
    CHECK_EQ(std::string(buf + mo, size_t(ml)), "fox");
    lp_text_snippet(t, at, n, 1000, buf, sizeof buf, &mo, &ml);
    CHECK_EQ(std::string(buf), "The quick brown fox jumps over the lazy dog and runs away.");
    const int at2 = find(t, "dog and", &n);
    lp_text_snippet(t, at2, n, 0, buf, sizeof buf, &mo, &ml);
    CHECK_EQ(std::string(buf + mo, size_t(ml)), "dog and");
    lp_text_close(t);

    struct Hit {
        int page, index;
        std::string snippet, match;
    };
    std::vector<Hit> hits;
    auto cb = [](void* u, int page, int index, int, const char* s, int o, int l) {
        static_cast<std::vector<Hit>*>(u)->push_back({page, index, s, std::string(s + o, size_t(l))});
        return 0;
    };
    CHECK_EQ(lp_document_search_snippets(d.doc, "LAZY", nullptr, 0, -1, 8, cb, &hits, nullptr), LP_OK);
    CHECK_EQ(hits.size(), size_t(1));
    if (!hits.empty()) {
        CHECK(hits[0].page == 0 && hits[0].index == 35 && hits[0].match == "lazy");
        CHECK_EQ(hits[0].snippet, "\xE2\x80\xA6the lazy dog and\xE2\x80\xA6");
    }
}

TEST_CASE("page images and region render") {
    std::string gray(16, '\0');
    for (int i = 0; i < 16; ++i) gray[size_t(i)] = char(i * 16);
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 4 /Height 4 /ColorSpace /DeviceGray "
                                      "/BitsPerComponent 8", gray);
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 1 1] /Matrix [50 0 0 25 0 0] "
                                       "/Resources << /XObject << /Im0 5 0 R >> >>",
                                       "/Im0 Do");
    Doc d(pages({"q 200 0 0 200 100 150 cm /Im0 Do Q q 1 0 0 1 400 600 cm /Fm0 Do Q"},
                "/XObject << /Im0 5 0 R /Fm0 6 0 R >>", {img, form}));
    lp_page* pg = nullptr;
    CHECK_EQ(lp_page_load(d.doc, 0, nullptr, &pg), LP_OK);
    if (!pg) return;
    CHECK_EQ(lp_page_image_count(pg), 2);
    lp_page_image im;
    lp_page_image_init(&im);
    CHECK_EQ(lp_page_get_image(pg, 0, &im), LP_OK);
    CHECK(im.x0 == 100 && im.y0 == 150 && im.x1 == 300 && im.y1 == 350 && im.width == 4 && im.height == 4 &&
          !im.stencil);
    CHECK_EQ(lp_page_get_image(pg, 1, &im), LP_OK);
    CHECK(im.x0 == 400 && im.y0 == 600 && im.x1 == 450 && im.y1 == 625);
    CHECK(im.matrix[0] == 50 && im.matrix[3] == 25 && im.matrix[4] == 400 && im.matrix[5] == 600);
    CHECK(lp_page_get_image(pg, 2, &im) != LP_OK);

    // A region drawn alone matches the same pixels of the whole page at the same scale.
    lp_page_box box;
    lp_page_box_init(&box);
    lp_document_page_box(d.doc, 0, &box);
    std::vector<uint32_t> full(600 * 800), part(200 * 100);
    lp_render_params rp;
    lp_render_params_init(&rp);
    lp_fit_matrix(&box, 600, 0, rp.matrix);
    lp_bitmap bm{full.data(), 600, 800, 600 * 4, LP_RGBA8};
    CHECK_EQ(lp_page_render(pg, &rp, &bm), LP_OK);
    CHECK_EQ(lp_region_matrix(&box, 120, 180, 320, 280, 200, rp.matrix), 100);
    lp_bitmap pb{part.data(), 200, 100, 200 * 4, LP_RGBA8};
    CHECK_EQ(lp_page_render(pg, &rp, &pb), LP_OK);
    int diff = 0;
    for (int y = 0; y < 100; ++y)
        for (int x = 0; x < 200; ++x) diff += part[size_t(y) * 200 + x] != full[size_t(800 - 280 + y) * 600 + 120 + x];
    CHECK_EQ(diff, 0);
    // Rotated: the region keeps its size, turned, and twice the width doubles the scale.
    box.rotate = 90;
    double m[6];
    CHECK_EQ(lp_region_matrix(&box, 120, 180, 320, 280, 200, m), 400);
    CHECK(std::abs(m[0] * 120 + m[2] * 180 + m[4]) < 1e-9);  // turned clockwise: its bottom-left at the origin
    CHECK(std::abs(m[1] * 120 + m[3] * 180 + m[5]) < 1e-9);
    CHECK_EQ(lp_region_matrix(&box, 0, 0, 0, 10, 100, m), 0);
    lp_page_close(pg);
}

TEST_CASE("logical structure: elements, roles, alt text and marked content") {
    std::string gray(4, '\x80');
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /MarkInfo << /Marked true >> /StructTreeRoot 5 0 R /Lang (en-US) >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R /StructParents 0 /Resources << "
          "/Font << " + kHelv + " >> /XObject << /Im0 10 0 R >> /Properties << /fig << /MCID 2 >> >> >> >>");
    b.add(streamObj("", "/H1 << /MCID 0 >> BDC BT /F1 20 Tf 40 700 Td (Title) Tj ET EMC "
                        "/P << /MCID 1 >> BDC BT /F1 10 Tf 40 680 Td (Body text) Tj ET EMC "
                        "/Figure /fig BDC q 100 0 0 50 40 500 cm /Im0 Do Q EMC "
                        "/Artifact BMC BT /F1 8 Tf 40 20 Td (Footer) Tj ET EMC"));
    b.add("<< /Type /StructTreeRoot /K 6 0 R /RoleMap << /Heading1 /H1 /MyPara /Para /Para /P >> >>");
    b.add("<< /Type /StructElem /S /Document /P 5 0 R /K [7 0 R 8 0 R 9 0 R] >>");
    b.add("<< /Type /StructElem /S /Heading1 /P 6 0 R /Pg 3 0 R /K 0 /T (Intro) >>");
    b.add("<< /Type /StructElem /S /MyPara /P 6 0 R /Pg 3 0 R /K [1 << /Type /OBJR /Obj 11 0 R >>] /Lang (es-ES) "
          "/ActualText (Body text!) >>");
    b.add("<< /Type /StructElem /S /Figure /P 6 0 R /Pg 3 0 R /K [<< /Type /MCR /MCID 2 >> 6 0 R] /Alt (A chart) "
          "/A << /O /Layout /BBox [140 550 40 500] >> >>");
    b.add(streamObj("/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceGray /BitsPerComponent 8",
                    gray));
    b.add("<< /Type /Annot /Subtype /Link /Rect [0 0 1 1] >>");
    Doc d(b.build());

    lp_structure* s = nullptr;
    CHECK_EQ(lp_document_structure(d.doc, &s), LP_OK);
    CHECK(lp_structure_marked(s));
    CHECK_EQ(lp_structure_count(s), 4);
    lp_struct_element e;
    lp_struct_element_init(&e);
    lp_structure_get(s, 0, &e);
    CHECK(std::string(e.type) == "Document" && std::string(e.role) == "Document" && e.parent == -1 &&
          e.item_count == 3 && std::string(e.lang) == "en-US");
    lp_structure_get(s, 1, &e);
    CHECK(std::string(e.type) == "Heading1" && std::string(e.role) == "H1" && std::string(e.title) == "Intro" &&
          e.parent == 0 && e.depth == 1 && e.page == 0 && std::string(e.lang) == "en-US");
    lp_structure_get(s, 2, &e);
    CHECK(std::string(e.type) == "MyPara" && std::string(e.role) == "P" && std::string(e.lang) == "es-ES" &&
          std::string(e.actual_text) == "Body text!" && e.item_count == 2);
    lp_struct_item it;
    lp_struct_item_init(&it);
    lp_structure_get_item(s, 2, 0, &it);
    CHECK(it.kind == LP_STRUCT_CONTENT && it.mcid == 1 && it.page == 0);
    lp_structure_get_item(s, 2, 1, &it);
    CHECK(it.kind == LP_STRUCT_OBJECT && it.object == 11);
    lp_structure_get(s, 3, &e);
    CHECK(std::string(e.role) == "Figure" && std::string(e.alt) == "A chart" && e.has_bbox && e.x0 == 40 &&
          e.y0 == 500 && e.x1 == 140 && e.y1 == 550);
    CHECK_EQ(e.item_count, 1);  // the cycle back to the document is cut
    lp_structure_get_item(s, 3, 0, &it);
    CHECK(it.kind == LP_STRUCT_CONTENT && it.mcid == 2 && !it.in_form);
    lp_structure_get_item(s, 0, 2, &it);
    CHECK(it.kind == LP_STRUCT_ELEMENT && it.element == 3);
    CHECK(lp_structure_get_item(s, 0, 3, &it) != LP_OK);
    lp_structure_close(s);

    lp_text* t = d.text(0);
    int first = -1, count = 0;
    CHECK(lp_text_find_mcid(t, 1, 0, &first, &count));
    char buf[64];
    lp_text_utf8(t, first, count, buf, sizeof buf);
    CHECK_EQ(std::string(buf), "Body text");
    CHECK(lp_text_find_mcid(t, 0, 0, &first, &count));
    lp_text_utf8(t, first, count, buf, sizeof buf);
    CHECK_EQ(std::string(buf), "Title");
    CHECK(!lp_text_find_mcid(t, 2, 0, &first, &count));
    const int f = find(t, "Footer");
    lp_text_char c;
    lp_text_char_init(&c);
    lp_text_get_char(t, f, &c);
    CHECK_EQ(c.mcid, -1);
    lp_text_close(t);

    lp_page* pg = nullptr;
    lp_page_load(d.doc, 0, nullptr, &pg);
    lp_page_image im;
    lp_page_image_init(&im);
    CHECK_EQ(lp_page_get_image(pg, 0, &im), LP_OK);
    CHECK_EQ(im.mcid, 2);
    lp_page_close(pg);
}

TEST_CASE("logical structure: untagged document") {
    Doc d(pages({"BT /F1 10 Tf 40 700 Td (Plain) Tj ET"}, "/Font << " + kHelv + " >>"));
    lp_structure* s = nullptr;
    CHECK_EQ(lp_document_structure(d.doc, &s), LP_OK);
    CHECK(!lp_structure_marked(s) && lp_structure_count(s) == 0);
    lp_structure_close(s);
}

TEST_CASE("chunks by block and by section") {
    const std::string res = "/Font << " + kHelv +
                            " /F2 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold /Encoding /WinAnsiEncoding >> >>";
    Doc d(pages({"BT /F2 20 Tf 40 720 Td (Guide) Tj ET "
                 "BT /F1 10 Tf 40 690 Td (Welcome to the guide.) Tj ET "
                 "BT /F2 14 Tf 40 650 Td (Install) Tj ET "
                 "BT /F1 10 Tf 40 620 Td (Run the installer and follow the steps.) Tj ET "
                 "BT /F1 8 Tf 290 20 Td (1) Tj ET",
                 "BT /F1 10 Tf 40 720 Td (Then restart the computer.) Tj ET "
                 "BT /F2 14 Tf 40 680 Td (Use) Tj ET "
                 "BT /F1 10 Tf 40 650 Td (Open the app.) Tj ET "
                 "BT /F1 8 Tf 290 20 Td (2) Tj ET"},
                res));
    struct C {
        std::string text, headings;
        int kind, level, fp, fc, lp, ec, cont;
    };
    auto run = [&](int mode, int maxChars, int stopAfter = 0) {
        std::vector<C> v;
        struct U {
            std::vector<C>* v;
            int stop;
        } u{&v, stopAfter};
        lp_chunk_options o;
        lp_chunk_options_init(&o);
        o.mode = mode;
        o.max_chars = maxChars;
        lp_document_chunks(d.doc, &o, 0, -1,
                           [](void* p, const lp_chunk* c) {
                               U* x = static_cast<U*>(p);
                               x->v->push_back({c->text, c->headings, c->kind, c->level, c->first_page, c->first_char,
                                                c->last_page, c->end_char, c->continued});
                               return x->stop && int(x->v->size()) >= x->stop ? 1 : 0;
                           },
                           &u, nullptr);
        return v;
    };
    std::vector<C> b = run(LP_CHUNK_BLOCKS, 0);
    CHECK_EQ(b.size(), size_t(7));  // footers left out
    if (b.size() == 7) {
        CHECK(b[0].text == "Guide" && b[0].kind == LP_BLOCK_HEADING && b[0].level == 1 && b[0].headings.empty());
        CHECK(b[1].text == "Welcome to the guide." && b[1].headings == "Guide" && b[1].kind == LP_BLOCK_PARAGRAPH);
        CHECK(b[2].text == "Install" && b[2].level == 2 && b[2].headings == "Guide");
        CHECK(b[3].headings == "Guide > Install");
        CHECK(b[4].text == "Then restart the computer." && b[4].fp == 1 && b[4].headings == "Guide > Install");
        CHECK(b[6].text == "Open the app." && b[6].headings == "Guide > Use");
        lp_text* t = d.text(1);
        char buf[64];
        lp_text_utf8(t, b[6].fc, b[6].ec - b[6].fc, buf, sizeof buf);
        CHECK_EQ(std::string(buf), "Open the app.");
        lp_text_close(t);
    }
    std::vector<C> s = run(LP_CHUNK_SECTIONS, 0);
    CHECK_EQ(s.size(), size_t(3));
    if (s.size() == 3) {
        CHECK(s[0].text == "Guide\nWelcome to the guide." && s[0].level == 1 && s[0].headings.empty() && s[0].kind == -1);
        CHECK(s[1].text == "Install\nRun the installer and follow the steps.\nThen restart the computer.");
        CHECK(s[1].headings == "Guide" && s[1].fp == 0 && s[1].lp == 1 && s[1].level == 2);
        CHECK(s[2].text == "Use\nOpen the app." && s[2].headings == "Guide");
    }
    // A limit cuts the section between blocks, and a long block between words.
    std::vector<C> m = run(LP_CHUNK_SECTIONS, 40);
    CHECK_EQ(m.size(), size_t(5));
    if (m.size() == 5) {
        CHECK(m[1].text == "Install" && !m[1].cont);
        CHECK(m[2].text == "Run the installer and follow the steps." && m[2].cont && m[2].headings == "Guide");
        CHECK(m[3].text == "Then restart the computer." && m[3].cont && m[3].fp == 1);
    }
    std::vector<C> w = run(LP_CHUNK_BLOCKS, 10);
    bool cut = false;
    for (const C& c : w) {
        CHECK(c.text.size() <= 10);
        cut |= c.text == "Run the" || c.text == "installer";
    }
    CHECK(cut);
    CHECK_EQ(run(LP_CHUNK_BLOCKS, 0, 2).size(), size_t(2));  // stopped
}

TEST_CASE("tables: detected on untagged pages, not in running text") {
    std::string grid = "BT /F1 10 Tf 40 700 Td (Prices by region) Tj ET ";
    const char* cells[4][3] = {{"Region", "Units", "Price"}, {"North", "120", "4.50"}, {"South", "80", "4.75"},
                               {"East", "95", "5.10"}};
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 3; ++c)
            grid += "BT /F1 10 Tf " + std::to_string(40 + c * 120) + " " + std::to_string(670 - r * 14) + " Td (" +
                    cells[r][c] + ") Tj ET ";
    grid += "BT /F1 10 Tf 40 580 Td (The table ends here.) Tj ET";
    // Two columns of running text side by side.
    std::string cols;
    const char* words = "the quick brown fox jumps over the lazy dog and keeps running far away";
    for (int r = 0; r < 8; ++r)
        for (int c = 0; c < 2; ++c)
            cols += "BT /F1 10 Tf " + std::to_string(40 + c * 270) + " " + std::to_string(700 - r * 12) + " Td (" +
                    words + ") Tj ET ";
    Doc d(pages({grid, cols}, "/Font << " + kHelv + " >>"));
    lp_text* t = d.text(0);
    int cellsFound = 0, maxRow = -1, maxCol = -1;
    for (int i = 0; i < lp_text_block_count(t); ++i) {
        lp_text_block b;
        lp_text_block_init(&b);
        lp_text_get_block(t, i, &b);
        if (b.kind != LP_BLOCK_TABLE_CELL) continue;
        ++cellsFound;
        CHECK_EQ(b.table, 0);
        maxRow = std::max(maxRow, b.row), maxCol = std::max(maxCol, b.col);
        char buf[32];
        lp_text_plain(t, b.first, b.count, buf, sizeof buf);
        CHECK_EQ(std::string(buf), cells[b.row][b.col]);
    }
    CHECK(cellsFound == 12 && maxRow == 3 && maxCol == 2);
    std::string md(lp_text_markdown(t, 0, nullptr, 0), '\0');
    lp_text_markdown(t, 0, md.data(), md.size() + 1);
    CHECK_EQ(md, "Prices by region\n\n| Region | Units | Price |\n| --- | --- | --- |\n| North | 120 | 4.50 |\n"
                 "| South | 80 | 4.75 |\n| East | 95 | 5.10 |\n\nThe table ends here.\n");
    std::string js(lp_text_json(t, nullptr, 0), '\0');
    lp_text_json(t, js.data(), js.size() + 1);
    CHECK(js.find("\"kind\":\"table_cell\",\"table\":0,\"row\":1,\"col\":2,") != std::string::npos);
    lp_text_close(t);

    t = d.text(1);
    for (int i = 0; i < lp_text_block_count(t); ++i) {
        lp_text_block b;
        lp_text_block_init(&b);
        lp_text_get_block(t, i, &b);
        CHECK(b.kind != LP_BLOCK_TABLE_CELL);
    }
    lp_text_close(t);

    // A table is one chunk.
    std::vector<std::string> chunks;
    lp_chunk_options o;
    lp_chunk_options_init(&o);
    lp_document_chunks(d.doc, &o, 0, 0,
                       [](void* u, const lp_chunk* c) {
                           static_cast<std::vector<std::string>*>(u)->push_back(c->text);
                           return 0;
                       },
                       &chunks, nullptr);
    CHECK_EQ(chunks.size(), size_t(3));
    if (chunks.size() == 3) CHECK_EQ(chunks[1], "Region | Units | Price\nNorth | 120 | 4.50\nSouth | 80 | 4.75\nEast | 95 | 5.10");
}

TEST_CASE("tagged pages: block kinds from the structure") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /MarkInfo << /Marked true >> /StructTreeRoot 5 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R /Resources << /Font << " + kHelv +
          " >> >> >>");
    // The heading is set like body text, and the table cells are close together: only the tags tell.
    b.add(streamObj("", "/H2 << /MCID 0 >> BDC BT /F1 10 Tf 40 700 Td (Overview) Tj ET EMC "
                        "/P << /MCID 1 >> BDC BT /F1 10 Tf 40 680 Td (Some words here.) Tj ET EMC "
                        "/TD << /MCID 2 >> BDC BT /F1 10 Tf 40 650 Td (A1) Tj ET EMC "
                        "/TD << /MCID 3 >> BDC BT /F1 10 Tf 60 650 Td (B1) Tj ET EMC "
                        "/TD << /MCID 4 >> BDC BT /F1 10 Tf 40 638 Td (A2) Tj ET EMC "
                        "/TD << /MCID 5 >> BDC BT /F1 10 Tf 60 638 Td (B2) Tj ET EMC"));
    b.add("<< /Type /StructTreeRoot /K 6 0 R >>");
    b.add("<< /S /Document /K [7 0 R 8 0 R 9 0 R] >>");                     // 6
    b.add("<< /S /H2 /Pg 3 0 R /K 0 >>");                                  // 7
    b.add("<< /S /P /Pg 3 0 R /K << /S /Span /Pg 3 0 R /K 1 >> >>");       // 8: text in a span
    b.add("<< /S /Table /Pg 3 0 R /K [10 0 R 11 0 R] >>");                 // 9
    b.add("<< /S /TR /Pg 3 0 R /K [<< /S /TD /Pg 3 0 R /K 2 >> << /S /TD /Pg 3 0 R /K 3 >>] >>");
    b.add("<< /S /TR /Pg 3 0 R /K [<< /S /TD /Pg 3 0 R /K 4 >> << /S /TD /Pg 3 0 R /K 5 >>] >>");
    Doc d(b.build());
    lp_text* t = d.text(0);
    std::vector<lp_text_block> v;
    for (int i = 0; i < lp_text_block_count(t); ++i) {
        lp_text_block x;
        lp_text_block_init(&x);
        lp_text_get_block(t, i, &x);
        v.push_back(x);
    }
    CHECK_EQ(v.size(), size_t(6));
    if (v.size() == 6) {
        CHECK(v[0].kind == LP_BLOCK_HEADING && v[0].level == 2 && v[0].element == 1);
        CHECK(v[1].kind == LP_BLOCK_PARAGRAPH && v[1].element == 2);  // the span's paragraph
        CHECK(v[2].kind == LP_BLOCK_TABLE_CELL && v[2].table == 0 && v[2].row == 0 && v[2].col == 0);
        CHECK(v[3].kind == LP_BLOCK_TABLE_CELL && v[3].row == 0 && v[3].col == 1);
        CHECK(v[5].kind == LP_BLOCK_TABLE_CELL && v[5].row == 1 && v[5].col == 1);
    }
    std::string md(lp_text_markdown(t, 0, nullptr, 0), '\0');
    lp_text_markdown(t, 0, md.data(), md.size() + 1);
    CHECK_EQ(md, "## Overview\n\nSome words here.\n\n| A1 | B1 |\n| --- | --- |\n| A2 | B2 |\n");
    lp_text_close(t);
}

TEST_CASE("page structure from several threads") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /StructTreeRoot 5 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R /Resources << /Font << " + kHelv +
          " >> >> >>");
    b.add(streamObj("", "/H1 << /MCID 0 >> BDC BT /F1 20 Tf 40 700 Td (Title) Tj ET EMC "
                        "/P << /MCID 1 >> BDC BT /F1 10 Tf 40 680 Td (Body) Tj ET EMC"));
    b.add("<< /Type /StructTreeRoot /K [6 0 R 7 0 R] >>");
    b.add("<< /S /H1 /Pg 3 0 R /K 0 >>");
    b.add("<< /S /P /Pg 3 0 R /K 1 >>");
    Doc d(b.build());
    lp_page* pg = nullptr;
    CHECK_EQ(lp_page_load(d.doc, 0, nullptr, &pg), LP_OK);
    if (!pg) return;
    lp_text* shared = nullptr;
    lp_page_text(pg, &shared);
    std::vector<std::thread> th;
    std::vector<int> counts(8, -1);
    for (int i = 0; i < 8; ++i)
        th.emplace_back([&, i] {
            lp_text* own = nullptr;
            lp_page_text(pg, &own);  // each its own layout, all the document's tags
            const lp_text* t = i & 1 ? own : shared;
            counts[size_t(i)] = lp_text_block_count(t);
            std::string md(lp_text_markdown(t, 0, nullptr, 0), '\0');
            lp_text_markdown(t, 0, md.data(), md.size() + 1);
            lp_text_char c;
            lp_text_char_init(&c);
            lp_text_get_char(t, 0, &c);
            (void)lp_page_image_count(pg);
            lp_text_close(own);
        });
    for (auto& x : th) x.join();
    for (int c : counts) CHECK_EQ(c, 2);
    lp_text_block blk;
    lp_text_block_init(&blk);
    lp_text_get_block(shared, 0, &blk);
    CHECK(blk.kind == LP_BLOCK_HEADING && blk.level == 1);
    lp_text_close(shared);
    lp_page_close(pg);
}
