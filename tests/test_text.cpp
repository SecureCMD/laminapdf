// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CMaps, and page text through the C API: extraction, lines and blocks, hit testing, selection, search.
#include <leyendapdf/leyendapdf.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "font/cmap.h"
#include "pdf_builder.h"
#include "text/bidi.h"
#include "text/text.h"

using namespace leyenda;
using namespace leyenda::test;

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
    // fonts: with the substitutes for fonts that are not embedded.
    explicit Doc(std::string pdf, bool fonts = true) : bytes(std::move(pdf)) {
        lp_context_options co;
        lp_context_options_init(&co);
        co.font_dir = fonts ? LEYENDA_TEST_FONT_DIR : nullptr;
        co.system_fonts = 0;  // the same output on every machine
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

TEST_CASE("text: a CMap with a very long run of braces is read") {
    std::string src(2000000, '{');
    src += "\n1 begincodespacerange <00> <FF> endcodespacerange\n1 begincidchar <41> 34 endcidchar\n";
    src += std::string(2000000, '}');
    CMap m;
    CHECK(m.parse(reinterpret_cast<const uint8_t*>(src.data()), src.size()));
    CHECK_EQ(m.cid(0x41), 34u);
}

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

TEST_CASE("cmap: codes no CID mapping covers take the CID of their notdef mapping") {
    auto parse = [](const std::string& body) {
        auto m = std::make_shared<CMap>();
        const std::string src = "begincmap\n" + body + "endcmap\n";
        CHECK(m->parse(reinterpret_cast<const uint8_t*>(src.data()), src.size()));
        return m;
    };
    auto m = parse("1 begincodespacerange <0000> <FFFF> endcodespacerange\n"
                   "1 begincidrange <2121> <217E> 100 endcidrange\n"
                   "1 beginnotdefrange <8000> <8FFF> 7 endnotdefrange\n"
                   "1 beginnotdefchar <9000> 9 endnotdefchar\n");
    bool found = true;
    CHECK_EQ(m->cid(0x2122, &found), 101u);
    CHECK(found);
    CHECK_EQ(m->cid(0x8000, &found), 7u);  // every code of the range maps to its one CID
    CHECK(!found);
    CHECK_EQ(m->cid(0x8ABC), 7u);
    CHECK_EQ(m->cid(0x9000), 9u);
    CHECK_EQ(m->cid(0x9001, &found), 0u);  // no mapping at all: CID 0
    CHECK(!found);
    // A CID mapping of the CMap used comes before a notdef mapping of the one using it
    auto child = parse("1 begincodespacerange <0000> <FFFF> endcodespacerange\n"
                       "1 beginnotdefrange <2100> <21FF> 5 endnotdefrange\n");
    child->setParent(m);
    CHECK_EQ(child->cid(0x2121), 100u);
    CHECK_EQ(child->cid(0x2100), 5u);
    CHECK_EQ(child->cid(0x8001), 7u);  // the used CMap's notdef mapping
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

TEST_CASE("text: standard fonts advance by their standard widths with no substitute at hand") {
    // Without a font folder there is no program to draw with, but the glyphs still move by the standard metrics:
    // "Wi" at 100 pt puts the i at W's width (Helvetica 944, Times-Bold 1000, Courier 600, Helvetica-Narrow 774).
    const std::string font = "/Type /Font /Subtype /Type1 /Encoding /WinAnsiEncoding /BaseFont /";
    for (const auto& [name, w] : std::vector<std::pair<std::string, double>>{
             {"Helvetica", 94.4}, {"Times-Bold", 100}, {"Courier", 60}, {"Helvetica-Narrow", 77.4}, {"Arial,Italic", 94.4}}) {
        Doc d(pages({"BT /F1 100 Tf 10 300 Td (Wi) Tj ET"}, "/Font << /F1 << " + font + name + " >> >>"), false);
        lp_text* t = d.text(0);
        CHECK(t);
        if (!t) continue;
        CHECK_EQ(lp_text_count(t), 2);
        lp_text_char c;
        lp_text_char_init(&c);
        lp_text_get_char(t, 1, &c);
        CHECK(std::abs(c.quad.x0 - (10 + w)) < 0.05);
        lp_text_close(t);
    }
}

TEST_CASE("text: a drawn tab character reads as a space") {
    // The tab (mapped to U+0009 by the font's ToUnicode) has its advance taken back by the TJ adjustment, as
    // writers hide whitespace: still two words.
    const std::string cmap = "/CIDInit /ProcSet findresource begin 12 dict begin begincmap 1 begincodespacerange "
                             "<00> <FF> endcodespacerange 1 beginbfrange <09> <7E> <0009> endbfrange endcmap end end";
    std::string widths = "278";  // the tab, then 500 for codes 10-126
    for (int c = 10; c <= 126; ++c) widths += " 500";
    Doc d(pages({"BT /F1 24 Tf 40 700 Td [(Hello\t) 278 (World)] TJ ET"}, "/Font << /F1 5 0 R >>",
                {"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding /FirstChar 9 "
                 "/LastChar 126 /Widths [" + widths + "] /ToUnicode 6 0 R >>",
                 streamObj("", cmap)}));
    lp_text* t = d.text(0);
    CHECK(t);
    if (!t) return;
    CHECK(all(t).find("Hello World") != std::string::npos);
    lp_text_close(t);
}

TEST_CASE("text: narrow word gaps on tight lines") {
    // Words 0.16 em apart and letters set close: an OCR layer. Kerning, and one narrow gap alone, are no spaces.
    Doc d(pages({"BT /F1 12 Tf 72 700 Td [(bois) -160 (furent) -160 (etablis) -160 (sur) -160 (le) -160 (sol)] TJ ET "
                 "BT /F1 12 Tf 72 660 Td [(W) 80 (ave) -60 (s) 70 (T) 90 (o) -50 (wer) 60 (s)] TJ ET "
                 "BT /F1 12 Tf 72 620 Td [(Clos) -130 (eby and lonely)] TJ ET "
                 // Gaps always after one letter (a substitute font wider than its widths), and before a comma.
                 "BT /F1 12 Tf 72 580 Td [(M) -150 (ARKT) -150 (M) -150 (CNAM) -150 (ARA)] TJ ET "
                 "BT /F1 12 Tf 72 540 Td [(red) -150 (green) -150 (blue) -150 (black) -150 (,)] TJ ET"},
                "/Font << " + kHelv + " >>"));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    CHECK(all(t) == "bois furent etablis sur le sol\n\nWavesTowers\n\nCloseby and lonely\n\nMARKTMCNAMARA\n\n"
                  "red green blue black,");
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

TEST_CASE("text: letter-spaced words are found with or without their spaces") {
    Doc d(pages({"BT /F1 12 Tf 72 700 Td (A N E X O de la I y la O) Tj 0 -14 Td (a b anexo) Tj 0 -14 Td (E X P O N E:) Tj ET"},
                "/Font << " + kHelv + " >>"));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    int n = 0;
    CHECK_EQ(find(t, "anexo", &n), 0);
    CHECK_EQ(n, 9);  // the spaces inside are part of the match
    CHECK_EQ(find(t, "a n e x o", &n), 0);
    CHECK_EQ(n, 9);
    lp_search_options ww;
    lp_search_options_init(&ww);
    ww.whole_word = 1;
    CHECK_EQ(find(t, "anexo", nullptr, 0, &ww), 0);
    CHECK_EQ(find(t, "nex", nullptr, 0, &ww), -1);
    // later matches: the plain word on the next line; two one-letter words are not letter-spacing
    const int second = find(t, "anexo", nullptr, 1);
    CHECK(second > 20);
    CHECK_EQ(find(t, "ab"), -1);
    CHECK_EQ(find(t, "iy"), -1);
    CHECK(find(t, "expone:") > second);  // punctuation after the last letter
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

// ---------------------------------------------------------------- right-to-left text

namespace {

// A Type0 font whose two-byte codes are Unicode code points (its ToUnicode maps each code to itself): glyphs
// 500 units wide, Hebrew points and Arabic vowel signs without advance. Objects tu and tu + 1 are kUniObjs.
std::string uniFont(int tu) {
    return "/U << /Type /Font /Subtype /Type0 /BaseFont /Uni /Encoding " + std::to_string(tu + 1) + " 0 R /ToUnicode " +
           std::to_string(tu) + " 0 R /DescendantFonts [<< /Type /Font /Subtype /CIDFontType2 /BaseFont /Uni /DW 500 "
           "/W [1456 1479 0 1611 1618 0] /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> >>] >>";
}

const std::vector<std::string> kUniObjs = {
    streamObj("", "begincmap 1 begincodespacerange <0000> <FFFF> endcodespacerange 5 beginbfrange <0000> <00FF> <0000> "
                  "<0500> <05FF> <0500> <0600> <06FF> <0600> <FB00> <FBFF> <FB00> <FE00> <FEFF> <FE00> endbfrange endcmap"),
    streamObj("/Type /CMap", "begincmap 1 begincodespacerange <0000> <FFFF> endcodespacerange "
                             "1 begincidrange <0000> <FFFF> 0 endcidrange endcmap")};

std::string hex(const std::u32string& s) {
    std::string out = "<";
    char b[8];
    for (char32_t c : s) {
        std::snprintf(b, sizeof b, "%04X", unsigned(c));
        out += b;
    }
    return out + ">";
}

std::string utf8(const std::u32string& s) {
    std::string out;
    for (char32_t c : s) appendUtf8(out, c);
    return out;
}

// The visual order (left to right) of a right-to-left paragraph whose left-to-right runs are Latin letters,
// digits and full stops between them: pos[i] is where logical char i is shown.
std::u32string visualOf(const std::u32string& logical, std::vector<size_t>* pos = nullptr) {
    auto ltr = [](char32_t c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.'; };
    const size_t n = logical.size();
    std::vector<size_t> at(n);  // visual position -> logical index
    for (size_t i = 0; i < n; ++i) at[i] = n - 1 - i;
    for (size_t i = 0; i < n;) {
        if (!ltr(logical[at[i]]) || logical[at[i]] == '.') {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < n && ltr(logical[at[j]])) ++j;
        std::reverse(at.begin() + std::ptrdiff_t(i), at.begin() + std::ptrdiff_t(j));
        i = j;
    }
    std::u32string v(n, 0);
    if (pos) pos->assign(n, 0);
    for (size_t k = 0; k < n; ++k) {
        v[k] = logical[at[k]];
        if (pos) (*pos)[at[k]] = k;
    }
    return v;
}

// A line drawn in visual order at (x, y), 12 units high: one string, left to right.
std::string drawVisual(const std::u32string& logical, double x, double y) {
    return "BT /U 12 Tf " + std::to_string(x) + " " + std::to_string(y) + " Td " + hex(visualOf(logical)) + " Tj ET ";
}

// The same line drawn in logical order: each glyph placed where the visual order shows it.
std::string drawLogical(const std::u32string& logical, double x, double y) {
    std::vector<size_t> pos;
    visualOf(logical, &pos);
    std::string s = "BT /U 12 Tf ";
    for (size_t i = 0; i < logical.size(); ++i)
        s += "1 0 0 1 " + std::to_string(x + 6.0 * double(pos[i])) + " " + std::to_string(y) + " Tm " +
             hex(logical.substr(i, 1)) + " Tj ";
    return s + "ET ";
}

std::string md(const lp_text* t) {
    std::string s(lp_text_markdown(t, 0, nullptr, 0), '\0');
    lp_text_markdown(t, 0, s.data(), s.size() + 1);
    return s;
}

std::string json(const lp_text* t) {
    std::string s(lp_text_json(t, nullptr, 0), '\0');
    lp_text_json(t, s.data(), s.size() + 1);
    return s;
}

std::string range(const lp_text* t, int from, int count) {
    std::string s(lp_text_utf8(t, from, count, nullptr, 0), '\0');
    lp_text_utf8(t, from, count, s.data(), s.size() + 1);
    return s;
}

const std::u32string kMixed = U"שנת 2024 היא קובץ PDF חדש";

}  // namespace

TEST_CASE("rtl: bidi classes, levels and presentation forms") {
    CHECK(rtlChar(U'א') && rtlChar(U'ب') && rtlChar(0xFEFB) && !rtlChar(U'a') && !rtlChar(U'1') && !rtlChar(0x0661));
    CHECK(bidiClass(U'٣') == Bidi::AN && bidiClass(U'۳') == Bidi::EN && bidiClass(0x05B4) == Bidi::NSM);
    CHECK(bidiClass(U',') == Bidi::CS && bidiClass(U'$') == Bidi::ET && bidiClass(U' ') == Bidi::WS);
    // "abc 12 DEF" with abc, DEF right-to-left: 12 is a number inside right-to-left text.
    const Bidi in[] = {Bidi::R, Bidi::R, Bidi::WS, Bidi::EN, Bidi::EN, Bidi::WS, Bidi::L, Bidi::L};
    uint8_t lv[8];
    bidiLevels(in, 8, 1, lv);
    const uint8_t want[] = {1, 1, 1, 2, 2, 1, 2, 2};
    CHECK(std::equal(lv, lv + 8, want));
    uint32_t order[8];
    bidiReorder(lv, 8, order);
    const uint32_t shown[] = {6, 7, 5, 3, 4, 2, 1, 0};
    CHECK(std::equal(order, order + 8, shown));
    bidiLevels(in, 8, 0, lv);  // in a left-to-right paragraph
    const uint8_t want0[] = {1, 1, 1, 2, 2, 0, 0, 0};
    CHECK(std::equal(lv, lv + 8, want0));
    char32_t f[32];
    CHECK_EQ(presentationForm(0xFEFB, f, 32), 2);  // lam-alef
    CHECK(f[0] == 0x644 && f[1] == 0x627);
    CHECK_EQ(presentationForm(0xFEB3, f, 32), 1);  // seen, initial
    CHECK(f[0] == 0x633);
    CHECK_EQ(presentationForm(0xFB2A, f, 32), 2);  // shin with shin dot
    CHECK_EQ(presentationForm(U'a', f, 32), 0);
    CHECK_EQ(presentationForm(0xFDFA, f, 32), 18);
    CHECK_EQ(uint32_t(mirrored(U'(')), uint32_t(U')'));
    CHECK_EQ(uint32_t(foldDiacritic(0x64E)), 0u);  // fatha
    CHECK_EQ(uint32_t(foldDiacritic(0x5B8)), 0u);  // qamats
}

TEST_CASE("rtl: Hebrew in visual and in logical order") {
    for (int logical = 0; logical < 2; ++logical) {
        const std::u32string a = U"שלום עולם", b = kMixed;
        const std::string c = logical ? drawLogical(a, 300, 700) + drawLogical(b, 200, 600)
                                      : drawVisual(a, 300, 700) + drawVisual(b, 200, 600);
        Doc d(pages({c}, "/Font << " + uniFont(5) + " >>", kUniObjs));
        lp_text* t = d.text(0);
        CHECK(t != nullptr);
        if (!t) continue;
        CHECK_EQ(all(t), utf8(a) + "\n\n" + utf8(b));
        lp_text_char ch;
        lp_text_char_init(&ch);
        CHECK(lp_text_get_char(t, 0, &ch) == LP_OK);  // ש: the rightmost glyph
        CHECK(std::abs(ch.quad.x0 - (300 + 6 * 8)) < 0.01);
        CHECK_EQ(ch.line, 0);
        lp_text_get_char(t, int(a.size()) - 1, &ch);
        CHECK(std::abs(ch.quad.x0 - 300) < 0.01);
        // Search over a word next to a number, and plain text of a range.
        int n = 0;
        const int y = find(t, "שנת 2024 היא", &n);
        CHECK(y > 0);
        CHECK_EQ(n, 12);
        CHECK(find(t, "PDF חדש") > y);
        CHECK(find(t, "2024 היא קובץ") > y);
        CHECK_EQ(range(t, y + 4, 4), "2024");
        std::string plain(lp_text_plain(t, y, 12, nullptr, 0), '\0');
        lp_text_plain(t, y, 12, plain.data(), plain.size() + 1);
        CHECK_EQ(plain, "שנת 2024 היא");
        // "ת 2": the end of a word and the start of the number shown left of it, two pieces of the line.
        lp_quad q[4];
        CHECK_EQ(lp_text_selection(t, y + 2, 3, q, 4), 2);
        const double right = 200 + 6.0 * double(b.size());
        CHECK(std::abs(q[0].x0 - (right - 6 * 8)) < 0.01 && std::abs(q[0].x1 - (right - 6 * 7)) < 0.01);  // 2
        CHECK(std::abs(q[1].x0 - (right - 6 * 4)) < 0.01 && std::abs(q[1].x1 - (right - 6 * 2)) < 0.01);  // " ת"
        // "2024 ה": one piece.
        CHECK_EQ(lp_text_selection(t, y + 4, 6, q, 4), 1);
        CHECK(std::abs(q[0].x0 - (right - 6 * 10)) < 0.01 && std::abs(q[0].x1 - (right - 6 * 4)) < 0.01);
        // The word under a point, in logical order.
        int first = -1;
        lp_text_get_char(t, y + 13, &ch);  // ק
        CHECK_EQ(lp_text_hit(t, (ch.quad.x0 + ch.quad.x1) / 2, ch.quad.y0 + 3, 0), y + 13);
        CHECK_EQ(lp_text_word(t, y + 14, &first), 4);
        CHECK_EQ(first, y + 13);
        lp_text_block blk;
        lp_text_block_init(&blk);
        CHECK(lp_text_get_block(t, 0, &blk) == LP_OK);
        CHECK_EQ(blk.rtl, 1);
        CHECK(json(t).find("\"rtl\":true,\"text\":\"" + utf8(a) + "\"") != std::string::npos);
        lp_text_close(t);
    }
}

TEST_CASE("rtl: Arabic presentation forms, lam-alef and vowel signs") {
    // السلام as shaped glyphs, left to right: meem, lam-alef, seen, lam, alef.
    const std::u32string salam = {0xFEE1, 0xFEFC, 0xFEB4, 0xFEDF, 0xFE8D};
    // كَتَبَ in visual order with each fatha drawn before its letter at the same place.
    const std::string kataba = "BT /U 12 Tf 300 600 Td [<064E> <0628> <064E> <062A> <064E> <0643>] TJ ET ";
    Doc d(pages({"BT /U 12 Tf 300 700 Td " + hex(salam) + " Tj ET " + kataba},
                "/Font << " + uniFont(5) + " >>", kUniObjs));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    const std::string s = all(t);
    CHECK_EQ(s, utf8(U"\u0627\u0644\u0633\u0644\u0627\u0645\n\n\u0643\u064E\u062A\u064E\u0628\u064E"));
    CHECK_EQ(find(t, "السلام"), 0);
    CHECK_EQ(find(t, "سلام"), 2);
    CHECK_EQ(find(t, "\xEF\xBA\xB3\xEF\xBB\xBC\xD9\x85"), 2);  // a query in presentation forms
    CHECK_EQ(find(t, "كتب"), 8);                        // vowel signs ignored
    lp_search_options o;
    lp_search_options_init(&o);
    o.match_diacritics = 1;
    CHECK_EQ(find(t, "كتب", nullptr, 0, &o), -1);
    // Lam and alef come from one glyph: both have its quad.
    lp_text_char l, a;
    lp_text_char_init(&l);
    lp_text_char_init(&a);
    lp_text_get_char(t, 3, &l);
    lp_text_get_char(t, 4, &a);
    CHECK(l.code_point == 0x644 && a.code_point == 0x627);
    CHECK(std::abs(l.quad.x0 - 306) < 0.01 && std::abs(l.quad.x1 - 312) < 0.01);
    CHECK(std::abs(a.quad.x0 - 306) < 0.01 && std::abs(a.quad.x1 - 312) < 0.01);
    lp_quad q[2];
    CHECK_EQ(lp_text_selection(t, 4, 1, q, 2), 1);
    CHECK(std::abs(q[0].x0 - 306) < 0.01 && std::abs(q[0].x1 - 312) < 0.01);
    lp_text_close(t);
}

TEST_CASE("rtl: two columns read from the right, Markdown and JSON") {
    const std::u32string title = U"כותרת המסמך", r[3] = {U"עמודה ימנית שורה אחת", U"עמודה ימנית שורה שתיים", U"סוף הימנית"},
                         l[3] = {U"עמודה שמאלית שורה אחת", U"עמודה שמאלית שורה שתיים", U"סוף השמאלית"};
    std::string c;
    for (int i = 0; i < 3; ++i)  // the left column first
        c += drawVisual(l[i], 280 - 6.0 * double(l[i].size()), 700 - 14.0 * i);
    for (int i = 0; i < 3; ++i) c += drawVisual(r[i], 560 - 6.0 * double(r[i].size()), 700 - 14.0 * i);
    c += "BT /U 20 Tf " + std::to_string(560 - 10.0 * double(title.size())) + " 750 Td " + hex(visualOf(title)) + " Tj ET";
    Doc d(pages({c}, "/Font << " + uniFont(5) + " >>", kUniObjs));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    const std::string want = utf8(title) + "\n\n" + utf8(r[0]) + "\n" + utf8(r[1]) + "\n" + utf8(r[2]) + "\n\n" +
                             utf8(l[0]) + "\n" + utf8(l[1]) + "\n" + utf8(l[2]);
    CHECK_EQ(all(t), want);
    CHECK_EQ(md(t), "# " + utf8(title) + "\n\n" + utf8(r[0]) + " " + utf8(r[1]) + " " + utf8(r[2]) + "\n\n" + utf8(l[0]) +
                        " " + utf8(l[1]) + " " + utf8(l[2]) + "\n");
    const std::string js = json(t);
    CHECK(js.find("\"rtl\":true,\"text\":\"" + utf8(r[0])) != std::string::npos);
    CHECK(js.find(utf8(r[2])) < js.find(utf8(l[0])));
    CHECK_EQ(lp_text_block_count(t), 3);
    lp_text_close(t);
}

TEST_CASE("rtl: a table read from the right") {
    std::string c;
    const std::u32string cells[3][3] = {{U"שם", U"כמות", U"מחיר"}, {U"צפון", U"120", U"4.50"}, {U"דרום", U"80", U"4.75"}};
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 3; ++col) {
            const std::u32string& s = cells[row][col];
            c += drawVisual(s, 500 - 120.0 * col - 6.0 * double(s.size()), 700 - 14.0 * row);
        }
    Doc d(pages({c}, "/Font << " + uniFont(5) + " >>", kUniObjs));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    CHECK_EQ(md(t), "| שם | כמות | מחיר |\n| --- | --- | --- |\n| צפון | 120 | 4.50 |\n| דרום | 80 | 4.75 |\n");
    lp_text_close(t);
}

TEST_CASE("rtl: mirrored brackets, Latin text and points") {
    // Visual order: "(" drawn left is the closing bracket; the trailing full stop of "Inc." sits right of it.
    const std::u32string v = U"(םולש) Apple Inc. לש";
    // שָׁלוֹם with each point centred over its letter, in visual order.
    const std::string pointed = "BT /U 12 Tf 300 600 Td [<05DD> <05D5> 250 <05B9> -250 <05DC> <05E9> 250 <05B8> <05C1> -250] TJ ET";
    Doc d(pages({"BT /U 12 Tf 300 700 Td " + hex(v) + " Tj ET " + pointed}, "/Font << " + uniFont(5) + " >>", kUniObjs));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    CHECK_EQ(all(t), "של Apple Inc. (שלום)\n\n" + utf8(U"\u05E9\u05B8\u05C1\u05DC\u05D5\u05B9\u05DD"));
    CHECK_EQ(find(t, "שלום", nullptr, 21), 22);
    lp_text_close(t);
}

TEST_CASE("rtl: left-to-right pages keep their text") {
    // The block kinds page above, with a table, two columns and rotated text: its text, Markdown, JSON, quads
    // and words, hashed.
    std::string c =
        "BT /F1 8 Tf 40 780 Td (Annual report) Tj ET BT /F1 20 Tf 40 720 Td (Results) Tj ET "
        "BT /F1 10 Tf 40 690 Td [(Sales grew in) -300 (every region and the infor-)] TJ ET "
        "BT /F1 10 Tf 40 678 Td (mation is \\(final\\) for *all* of them.) Tj ET BT /F1 10 Tf 40 620 Td (\\225 North) Tj ET "
        "BT /F1 10 Tf 40 570 Td (1. First) Tj ET BT /F1 9 Tf 40 520 Td (Figure 2. Sales by region) Tj ET "
        "BT /F1 10 Tf 0 1 -1 0 560 100 Tm (Up the side) Tj ET BT /F1 8 Tf 290 20 Td (12) Tj ET ";
    const char* cells[3][3] = {{"Region", "Units", "Price"}, {"North", "120", "4.50"}, {"South", "80", "4.75"}};
    for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 3; ++k)
            c += "BT /F1 10 Tf " + std::to_string(40 + k * 120) + " " + std::to_string(470 - r * 14) + " Td (" +
                 cells[r][k] + ") Tj ET ";
    for (int r = 0; r < 4; ++r)
        for (int k = 0; k < 2; ++k)
            c += "BT /F1 10 Tf " + std::to_string(40 + k * 270) + " " + std::to_string(300 - r * 12) +
                 " Td (the quick brown fox jumps over the lazy dog) Tj ET ";
    Doc d(pages({c}, "/Font << " + kHelv + " >>"));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    std::string s = all(t) + md(t) + json(t);
    char b[160];
    for (int i = 0; i < lp_text_count(t); ++i) {
        lp_quad q[4];
        const int n = lp_text_selection(t, i, 5, q, 4);
        int first = 0;
        const int w = lp_text_word(t, i, &first);
        std::snprintf(b, sizeof b, "%d %.1f %.1f %.1f %.1f %d %d;", n, q[0].x0, q[0].y0, q[0].x2, q[0].y2, w, first);
        s += b;
    }
    uint64_t h = 1469598103934665603ull;
    for (unsigned char x : s) h = (h ^ x) * 1099511628211ull;
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(h));
    CHECK_EQ(std::string(b), "b35826883dfaf3c1");  // the output of this page, which must not change
    lp_text_close(t);
}

TEST_CASE("text: tokens divided between the streams of a page") {
    // Streams read as one, separated by white space: a token may go on from one into the next (here a dash
    // array, a TJ array, a string and a marked-content dictionary).
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents [4 0 R 5 0 R 6 0 R 7 0 R 8 0 R] "
          "/Resources << /Font << " + kHelv + " >> >> >>");
    b.add(streamObj("", "[3"));
    b.add(streamObj("", "2] 0 d 10 10 m 100 10 l S BT /F1 20 Tf 72 700 Td [(Hel)"));
    b.add(streamObj("", "-1000 (lo)] TJ 0 -30 Td (Wor"));
    b.add(streamObj("", "ld) Tj /Span << /MCID"));
    b.add(streamObj("", " 3 >> BDC (!) Tj EMC ET"));
    Doc d(b.build());
    lp_page* pg = nullptr;
    CHECK(d.doc && lp_page_load(d.doc, 0, nullptr, &pg) == LP_OK);
    if (!pg) return;
    CHECK_EQ(lp_page_problems(pg), 0u);
    lp_text* t = nullptr;
    CHECK(lp_page_text(pg, &t) == LP_OK);
    // the string divided keeps the separating new line: no glyph in this font
    if (t) CHECK((all(t).rfind("Hel lo\nWor", 0) == 0 && all(t).size() > 3 && all(t).substr(all(t).size() - 3) == "ld!"));
    lp_text_close(t);
    lp_page_close(pg);
}

TEST_CASE("text: predefined Japanese CMaps, and a CMap that uses one") {
    auto font = [](const char* tag, const std::string& enc, const std::string& extra) {
        return std::string("/") + tag + " << /Type /Font /Subtype /Type0 /BaseFont /HeiseiMin-W3 /Encoding " + enc +
               " /DescendantFonts [<< /Type /Font /Subtype /CIDFontType0 /BaseFont /HeiseiMin-W3 /DW 1000 " + extra +
               "/CIDSystemInfo << /Registry (Adobe) /Ordering (Japan1) /Supplement 2 >> >>] >>";
    };
    // CID 843 is あ in Adobe-Japan1: a width given to it shows the code reached the CID, not only the text.
    const std::string resources = "/Font << " + font("F1", "/90ms-RKSJ-H", "") + " " + font("F2", "/EUC-H", "") + " " +
                                  font("F3", "/UniJIS-UCS2-H", "/W [843 [600]] ") + " " + font("F4", "5 0 R", "") + " >>";
    const std::vector<std::string> extra = {
        streamObj("/Type /CMap /CMapName /Custom /UseCMap /90ms-RKSJ-H", "/90ms-RKSJ-H usecmap begincmap endcmap")};
    Doc d(pages({"BT /F1 20 Tf 72 700 Td <93FA967B8CEA41> Tj ET BT /F2 20 Tf 72 650 Td <A4A2A4A4> Tj ET "
                 "BT /F3 20 Tf 72 600 Td <30423044> Tj ET BT /F4 20 Tf 72 550 Td <82A082A2> Tj ET"},
                resources, extra));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    const std::string s = all(t);
    CHECK(s.find("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E" "A") != std::string::npos);  // 日本語A
    CHECK(s.find("\xE3\x81\x82\xE3\x81\x84") != std::string::npos);                  // あい
    const int u = find(t, "\xE3\x81\x82\xE3\x81\x84", nullptr, 0);
    int n = 0;
    for (int at = u; at >= 0; at = find(t, "\xE3\x81\x82\xE3\x81\x84", nullptr, at + 1)) ++n;
    CHECK_EQ(n, 3);  // EUC-H, UniJIS-UCS2-H and the CMap using 90ms-RKSJ-H
    // あ advances 20 at DW 1000 (EUC-H line), 12 on the UCS-2 line (W of CID 843 is 600).
    const int u2 = find(t, "\xE3\x81\x82\xE3\x81\x84", nullptr, u + 1);
    lp_text_char c0, c1;
    lp_text_char_init(&c0);
    lp_text_char_init(&c1);
    lp_text_get_char(t, u, &c0);
    lp_text_get_char(t, u + 1, &c1);
    CHECK(std::abs((c1.quad.x0 - c0.quad.x0) - 20) < 0.01);
    lp_text_get_char(t, u2, &c0);
    lp_text_get_char(t, u2 + 1, &c1);
    CHECK(std::abs((c1.quad.x0 - c0.quad.x0) - 12) < 0.01);
    lp_text_close(t);
}

TEST_CASE("text: the collection of a CID font written as hex digits, or known by the font's name") {
    // CID 843 is あ in Adobe-Japan1. F1 names it in CIDSystemInfo as hex digits; F2, a standard Japanese font
    // not embedded, names no collection it could use (Identity).
    const std::string resources =
        "/Font << /F1 << /Type /Font /Subtype /Type0 /BaseFont /X /Encoding /Identity-H /DescendantFonts [<< /Type "
        "/Font /Subtype /CIDFontType0 /BaseFont /X /DW 1000 /CIDSystemInfo << /Registry (41646f6265) /Ordering "
        "(4a6170616e31) /Supplement 2 >> >>] >> /F2 << /Type /Font /Subtype /Type0 /BaseFont /Ryumin-Light-Identity-H "
        "/Encoding /Identity-H /DescendantFonts [<< /Type /Font /Subtype /CIDFontType0 /BaseFont /Ryumin-Light /DW 1000 "
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> >>] >> >>";
    Doc d(pages({"BT /F1 20 Tf 72 700 Td <034B> Tj ET BT /F2 20 Tf 72 650 Td <034B> Tj ET"}, resources));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    int n = 0;
    for (int at = find(t, "\xE3\x81\x82", nullptr, 0); at >= 0; at = find(t, "\xE3\x81\x82", nullptr, at + 1)) ++n;
    CHECK_EQ(n, 2);
    lp_text_close(t);
}

TEST_CASE("text: vertical writing") {
    // UniJIS-UTF16-V: あいう down a column from (300, 700); W2 gives い a vertical advance of 500 units.
    const std::string resources =
        "/Font << /F1 << /Type /Font /Subtype /Type0 /BaseFont /HeiseiMin-W3 /Encoding /UniJIS-UTF16-V "
        "/DescendantFonts [<< /Type /Font /Subtype /CIDFontType0 /BaseFont /HeiseiMin-W3 /DW 1000 "
        "/W2 [845 [-500 500 880]] /CIDSystemInfo << /Registry (Adobe) /Ordering (Japan1) /Supplement 2 >> >>] >> >>";
    Doc d(pages({"BT /F1 20 Tf 300 700 Td <304230443046> Tj ET"}, resources));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    CHECK(all(t).find("\xE3\x81\x82") != std::string::npos);
    lp_text_char c[3];
    for (int k = 0; k < 3; ++k) {
        lp_text_char_init(&c[k]);
        lp_text_get_char(t, find(t, k == 0 ? "\xE3\x81\x82" : k == 1 ? "\xE3\x81\x84" : "\xE3\x81\x86"), &c[k]);
    }
    // Each glyph is centred on the column: its box starts half its width (10) to the left of x = 300.
    CHECK(std::abs(c[0].quad.x0 - 290) < 0.01 && std::abs(c[1].quad.x0 - 290) < 0.01);
    // Down the page by the vertical advances: 20 after あ (default -1000), 10 after い (W2 -500).
    CHECK(std::abs((c[0].quad.y0 - c[1].quad.y0) - 20) < 0.01);
    CHECK(std::abs((c[1].quad.y0 - c[2].quad.y0) - 10) < 0.01);
    lp_text_close(t);
}

TEST_CASE("text: a standard font without Widths advances by its own metrics") {
    Doc d(pages({"BT /F1 20 Tf 72 700 Td (HI) Tj ET"}, "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>"));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    lp_text_char h, i;
    lp_text_char_init(&h);
    lp_text_char_init(&i);
    lp_text_get_char(t, 0, &h);
    lp_text_get_char(t, 1, &i);
    CHECK(std::abs((i.quad.x0 - h.quad.x0) - 14.44) < 0.05);  // H is 722 units wide
    lp_text_close(t);
}

TEST_CASE("text: MacRoman encoding, alone and as the base of Differences") {
    const std::string resources =
        "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /MacRomanEncoding >> "
        "/F2 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding << /Type /Encoding "
        "/BaseEncoding /MacRomanEncoding /Differences [65 /Eacute] >> >> >>";
    const std::string mac = "\x87\x8E\x92\x97\x9C\x96 \xD2Le\x97n\xD3 Do\x96" "a \xDEn \xD0 \xD1";
    Doc d(pages({"BT /F1 20 Tf 72 700 Td (" + mac + ") Tj ET BT /F2 20 Tf 72 600 Td (A\x8E\xA5) Tj ET"}, resources));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    const std::string s = all(t);
    CHECK(s.find("\xC3\xA1\xC3\xA9\xC3\xAD\xC3\xB3\xC3\xBA\xC3\xB1") != std::string::npos);    // áéíóúñ
    CHECK(s.find("\xE2\x80\x9CLe\xC3\xB3n\xE2\x80\x9D Do\xC3\xB1" "a") != std::string::npos);  // “León” Doña
    CHECK((s.find("\xEF\xAC\x81n") != std::string::npos || s.find("fin") != std::string::npos));  // ﬁn
    CHECK(s.find("\xE2\x80\x93 \xE2\x80\x94") != std::string::npos);                             // – —
    CHECK(s.find("\xC3\x89\xC3\xA9\xE2\x80\xA2") != std::string::npos);                          // Éé•
    lp_text_close(t);
}

TEST_CASE("text: Type0 font not embedded, with Identity-H and with a UCS-2 CMap") {
    auto font = [](const char* tag, const std::string& enc, const std::string& extra) {
        return std::string("/") + tag + " << /Type /Font /Subtype /Type0 /BaseFont /Arial /Encoding " + enc + extra +
               " /DescendantFonts [<< /Type /Font /Subtype /CIDFontType2 /BaseFont /Arial /DW 600 "
               "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> >>] >>";
    };
    const std::string resources =
        "/Font << " + font("F1", "/Identity-H", " /ToUnicode 5 0 R") + " " + font("F2", "/UniGB-UCS2-H", "") + " >>";
    const std::vector<std::string> extra = {streamObj(
        "", "begincmap 1 begincodespacerange <0000> <FFFF> endcodespacerange "
            "2 beginbfrange <0000> <00FF> <0000> <0300> <03FF> <0300> endbfrange endcmap")};
    Doc d(pages({"BT /F1 20 Tf 72 700 Td <03A903BC0041> Tj ET BT /F2 20 Tf 72 600 Td <03B103B2> Tj ET"}, resources,
                extra));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    const std::string s = all(t);
    CHECK(s.find("\xCE\xA9\xCE\xBC" "A") != std::string::npos);  // ΩμA
    CHECK(s.find("\xCE\xB1\xCE\xB2") != std::string::npos);      // αβ
    const int a = find(t, "A");
    lp_text_char c0, c2;
    lp_text_char_init(&c0);
    lp_text_char_init(&c2);
    CHECK(a == 2);
    lp_text_get_char(t, 0, &c0);
    lp_text_get_char(t, a, &c2);
    CHECK(std::abs((c2.quad.x0 - c0.quad.x0) - 24) < 0.01);  // two codes of 600 units at 20
    lp_text_close(t);
    lp_page* pg = nullptr;
    CHECK(lp_page_load(d.doc, 0, nullptr, &pg) == LP_OK);
    if (!pg) return;
    std::vector<uint32_t> px(600 * 800);
    lp_bitmap b{px.data(), 600, 800, 600 * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {1, 0, 0, -1, 0, 800};
    std::memcpy(rp.matrix, m, sizeof rp.matrix);
    CHECK(lp_page_render(pg, &rp, &b) == LP_OK);
    lp_page_close(pg);
    auto ink = [&](int y0, int y1) {  // dark pixels in the first 24 units of a line
        int n = 0;
        for (int y = y0; y < y1; ++y)
            for (int x = 72; x < 96; ++x) n += (px[size_t(y) * 600 + size_t(x)] & 0xff) < 128;
        return n;
    };
    CHECK(ink(80, 106) > 20);   // Ωμ
    CHECK(ink(180, 206) > 20);  // αβ
}

TEST_CASE("text: Identity CID fonts whose CIDToGIDMap is keyed by the characters") {
    // No ToUnicode, no font program, no substitute: F1's map sends the space, printable ASCII and r-caron to
    // glyphs, so its CIDs are the characters; F2's map leaves the space out, so its CIDs say nothing.
    auto map = [](bool space) {
        std::string m(2 * 0x160, '\0');
        for (int c = space ? 0x20 : 0x21; c < 0x7f; ++c) m[size_t(2 * c) + 1] = char(c + 100 - 0x20);
        m[2 * 0x159] = 1, m[2 * 0x159 + 1] = 44;
        return streamObj("", m);
    };
    auto font = [](const char* tag, int mapObj) {
        return std::string("/") + tag + " << /Type /Font /Subtype /Type0 /BaseFont /Nowhere /Encoding /Identity-H "
               "/DescendantFonts [<< /Type /Font /Subtype /CIDFontType2 /BaseFont /Nowhere /DW 600 /CIDToGIDMap " +
               std::to_string(mapObj) + " 0 R /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 "
               ">> >>] >>";
    };
    Doc d(pages({"BT /F1 20 Tf 72 700 Td <0070015900e1006e00ed> Tj ET BT /F2 20 Tf 72 600 Td <00410042> Tj ET"},
                "/Font << " + font("F1", 5) + " " + font("F2", 6) + " >>", {map(true), map(false)}),
          false);
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    const std::string s = all(t);
    CHECK(s.find("p\xC5\x99\xC3\xA1n\xC3\xAD") != std::string::npos);  // přání
    CHECK(s.find("AB") == std::string::npos);
    lp_text_close(t);
}

TEST_CASE("text: simple TrueType fonts by their encoding, their flags and their glyph names") {
    auto font = [](const char* tag, const char* name, int flags, const std::string& enc) {
        return std::string("/") + tag + " << /Type /Font /Subtype /TrueType /BaseFont /" + name + enc +
               " /FontDescriptor << /Type /FontDescriptor /FontName /" + name + " /Flags " + std::to_string(flags) +
               " /FontBBox [0 -200 1000 900] /ItalicAngle 0 /Ascent 900 /Descent -200 /CapHeight 700 /StemV 80 >> >>";
    };
    // F1: nonsymbolic, no encoding: StandardEncoding (0xF1 ae, 0xF9 oslash). F2: a name with "Symbol" in it,
    // flagged nonsymbolic, with WinAnsi: Latin text, not the Symbol font's Greek. F3: symbolic, with
    // Differences naming Latin Extended-A letters, and a ToUnicode that covers another code only.
    const std::string resources =
        "/Font << " + font("F1", "ArialMT", 32, "") + " " + font("F2", "SegoeUISymbol", 32, " /Encoding /WinAnsiEncoding") +
        " " +
        font("F3", "Subset", 4,
             " /Encoding << /BaseEncoding /WinAnsiEncoding /Differences [1 /ccaron /uring /Gcedilla] >> /ToUnicode 5 0 R") +
        " >>";
    const std::vector<std::string> extra = {streamObj(
        "", "begincmap 1 begincodespacerange <00> <FF> endcodespacerange 1 beginbfchar <04> <0058> endbfchar endcmap")};
    Doc d(pages({"BT /F1 20 Tf 72 700 Td (a\361 o\371) Tj ET BT /F2 20 Tf 72 650 Td (What Do) Tj ET "
                 "BT /F3 20 Tf 72 600 Td <01020304> Tj ET"},
                resources, extra));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    const std::string s = all(t);
    CHECK_MSG(s.find("a\xC3\xA6 o\xC3\xB8") != std::string::npos, s);  // aæ oø
    CHECK_MSG(s.find("What Do") != std::string::npos, s);
    CHECK_MSG(s.find("\xC4\x8D\xC5\xAF\xC4\xA2X") != std::string::npos, s);  // čůĢX
    lp_text_close(t);
}

TEST_CASE("text: a symbolic TrueType program with only a Macintosh cmap reads as Mac Roman") {
    std::ifstream in(std::string(LEYENDA_TEST_FONT_DIR) + "/LiberationSans-Regular.ttf", std::ios::binary);
    std::string ttf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(ttf.size() > 1000);
    if (ttf.size() <= 1000) return;
    auto u16 = [&](size_t o) { return size_t(uint8_t(ttf[o])) << 8 | uint8_t(ttf[o + 1]); };
    auto u32 = [&](size_t o) { return u16(o) << 16 | u16(o + 2); };
    // Every Unicode table moved to another platform and no glyph names: only (1,0) says what a code is.
    std::string mac = ttf;
    size_t kept = 0;
    for (size_t i = 0, n = u16(4); i < n; ++i) {
        const size_t rec = 12 + 16 * i, off = u32(rec + 8);
        if (ttf.compare(rec, 4, "cmap") == 0) {
            for (size_t k = 0, m = u16(off + 2); k < m; ++k) {
                const size_t e = off + 4 + 8 * k;
                if (u16(e) == 1 && u16(e + 2) == 0) ++kept;
                else mac[e] = 0, mac[e + 1] = 4, mac[e + 2] = 0, mac[e + 3] = 0;  // platform 4: custom
            }
        } else if (ttf.compare(rec, 4, "post") == 0) {
            mac[off] = 0, mac[off + 1] = 3, mac[off + 2] = 0, mac[off + 3] = 0;
        }
    }
    CHECK(kept == 1);
    const std::string resources =
        "/Font << /F1 << /Type /Font /Subtype /TrueType /BaseFont /ABCDEF+Sans /FontDescriptor 5 0 R >> >>";
    Doc d(pages({"BT /F1 20 Tf 72 700 Td <41888E> Tj ET"}, resources,
                {"<< /Type /FontDescriptor /FontName /ABCDEF+Sans /Flags 4 /FontBBox [0 -200 1000 900] /ItalicAngle 0 "
                 "/Ascent 900 /Descent -200 /CapHeight 700 /StemV 80 /FontFile2 6 0 R >>",
                 streamObj("/Length1 " + std::to_string(mac.size()), mac)}));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    const std::string s = all(t);
    CHECK_MSG(s.find("A\xC3\xA0\xC3\xA9") != std::string::npos, s);  // Aàé
    lp_text_close(t);
}

TEST_CASE("text: vertical writing reads down each column, columns from right to left") {
    // Two columns of an Identity-V font with a ToUnicode: the right one first.
    const std::string resources =
        "/Font << /F1 << /Type /Font /Subtype /Type0 /BaseFont /Mincho /Encoding /Identity-V /ToUnicode 5 0 R "
        "/DescendantFonts [<< /Type /Font /Subtype /CIDFontType2 /BaseFont /Mincho /DW 1000 "
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> >>] >> >>";
    const std::vector<std::string> extra = {streamObj(
        "", "begincmap 1 begincodespacerange <0000> <FFFF> endcodespacerange "
            "5 beginbfchar <0001> <3042> <0002> <3044> <0003> <3046> <0004> <65E5> <0005> <672C> endbfchar endcmap")};
    Doc d(pages({"BT /F1 20 Tf 300 700 Td <000100020003> Tj ET BT /F1 20 Tf 270 700 Td <00040005> Tj ET"}, resources,
                extra));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    if (!t) return;
    const std::string s = all(t);
    CHECK_MSG(s == "\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86\n\xE6\x97\xA5\xE6\x9C\xAC", s);  // あいう / 日本
    lp_text_char c0, c1;
    lp_text_char_init(&c0);
    lp_text_char_init(&c1);
    lp_text_get_char(t, 0, &c0);
    lp_text_get_char(t, 1, &c1);
    CHECK(c0.line == c1.line);
    CHECK(c1.quad.y0 < c0.quad.y0);  // down the column
    lp_text_close(t);
}

TEST_CASE("text: a non-embedded ZapfDingbats reads as its Unicode dingbats") {
    // Codes by the font's own encoding (4 is the heavy check mark, l the black circle), and a glyph name of
    // its own through Differences.
    const std::string zd = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /ZapfDingbats >> /F2 << /Type /Font "
                           "/Subtype /Type1 /BaseFont /ZapfDingbats /Encoding << /Differences [65 /a71] >> >> >>";
    Doc d(pages({"BT /F1 20 Tf 50 700 Td (4l) Tj /F2 20 Tf (A) Tj ET"}, zd));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    CHECK_EQ(all(t), std::string("\xE2\x9C\x94\xE2\x97\x8F\xE2\x97\x8F"));
    lp_text_close(t);
}

TEST_CASE("text: a non-embedded Symbol font reads as its Greek and mathematical characters") {
    const std::string sym = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Symbol >> >>";
    Doc d(pages({"BT /F1 20 Tf 50 700 Td (abW\\042\\245\\341) Tj ET"}, sym));
    lp_text* t = d.text(0);
    CHECK(t != nullptr);
    // alpha beta Omega, for all, infinity, left angle bracket
    CHECK_EQ(all(t), std::string("\xCE\xB1\xCE\xB2\xCE\xA9\xE2\x88\x80\xE2\x88\x9E\xE2\x9F\xA8"));
    lp_text_close(t);
}

TEST_CASE("text: a non-embedded TrueType font drawn by glyph id reads through the font's glyph order") {
    // Arial's glyph ids (36 A, 37 B, 207 O acute) and Arial Black's (208 O acute in the Macintosh order), with
    // no ToUnicode: drawn by a substitute, and the text extracts.
    auto font = [](const char* name) {
        return std::vector<std::string>{
            std::string("<< /Type /Font /Subtype /Type0 /BaseFont /") + name +
                " /Encoding /Identity-H /DescendantFonts [6 0 R] >>",
            std::string("<< /Type /Font /Subtype /CIDFontType2 /BaseFont /") + name +
                " /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> /FontDescriptor 7 0 R "
                "/DW 700 >>",
            std::string("<< /Type /FontDescriptor /FontName /") + name +
                " /Flags 32 /FontBBox [0 -200 1000 900] /ItalicAngle 0 /Ascent 900 /Descent -200 /CapHeight 700 "
                "/StemV 80 >>"};
    };
    Doc arial(pages({"BT /F1 30 Tf 50 700 Td <0024002500CF> Tj ET"}, "/Font << /F1 5 0 R >>", font("Arial")));
    lp_text* t = arial.text(0);
    CHECK(t);
    if (!t) return;
    CHECK_EQ(all(t), std::string("AB\xc3\x93"));
    lp_text_close(t);
    Doc black(pages({"BT /F1 30 Tf 50 700 Td <002400D0> Tj ET"}, "/Font << /F1 5 0 R >>", font("Arial-Black")));
    t = black.text(0);
    CHECK(t);
    if (!t) return;
    CHECK_EQ(all(t), std::string("A\xc3\x93"));
    lp_text_close(t);
}

TEST_CASE("text: ActualText replaces the glyphs of its span") {
    auto text = [](const std::string& content, const std::string& res = "", const std::vector<std::string>& extra = {},
                   const std::string& fonts = kHelv) {
        Doc d(pages({content}, "/Font << " + fonts + " >> " + res, extra));
        lp_text* t = d.text(0);
        std::string s = t ? all(t) : std::string("(no text)");
        if (t) lp_text_close(t);
        return s;
    };
    // Inline, as UTF-16BE with a byte order mark, and in PDFDocEncoding (0xA0 is the euro sign).
    CHECK(text("BT /F1 20 Tf 72 700 Td (A) Tj /Span << /ActualText (xyz) >> BDC (QQ) Tj EMC (B) Tj ET") == "AxyzB");
    CHECK(text("BT /F1 20 Tf 72 700 Td /Span << /ActualText <FEFF0915094D0937> >> BDC (QQ) Tj EMC ET") ==
          "\xE0\xA4\x95\xE0\xA5\x8D\xE0\xA4\xB7");
    CHECK(text("BT /F1 20 Tf 72 700 Td /Span << /ActualText (\\240) >> BDC (E) Tj EMC ET") == "\xE2\x82\xAC");
    // Named in /Properties, with an MCID.
    CHECK(text("BT /F1 20 Tf 72 700 Td /Span /P1 BDC (QQ) Tj EMC ET",
               "/Properties << /P1 << /MCID 0 /ActualText (named) >> >>") == "named");
    // Nested: the outermost span's text wins; spans of other kinds inside it change nothing.
    CHECK(text("BT /F1 20 Tf 72 700 Td /Span << /ActualText (out) >> BDC (Q) Tj /Span << /ActualText (in) >> BDC (R) Tj "
               "EMC /P << /MCID 3 >> BDC (S) Tj EMC EMC (B) Tj ET") == "outB");
    // A byte order mark written twice is not text.
    CHECK(text("BT /F1 20 Tf 72 700 Td /Span << /ActualText <FEFFFEFF0041> >> BDC (Q) Tj EMC ET") == "A");
    // A span without glyphs adds its text, unless the glyphs after it read as its text (right-to-left typesetting
    // may leave a span beside the glyphs it was meant to hold); an empty one hides its glyphs.
    CHECK(text("BT /F1 20 Tf 72 700 Td /Span << /ActualText (ab) >> BDC EMC (ba) Tj /Span << /ActualText (cd) >> BDC EMC "
               "(dc) Tj ET") == "badc");
    CHECK(text("BT /F1 20 Tf 72 700 Td (ba) Tj /Span << /ActualText (ab) >> BDC EMC (x) Tj ET") == "bax");
    CHECK(text("BT /F1 20 Tf 72 700 Td (A) Tj /Span << /ActualText (-) >> BDC EMC (B) Tj ET") == "A-B");
    CHECK(text("BT /F1 20 Tf 72 700 Td (A) Tj /Span << /ActualText () >> BDC (zz) Tj EMC (B) Tj ET") == "A B");
    // Spanning text objects and TJ adjustments: no space is made inside it.
    CHECK(text("BT /F1 20 Tf 72 700 Td /Span << /ActualText (word) >> BDC [(Q) -900 (R)] TJ ET BT /F1 20 Tf 140 700 Td "
               "(S) Tj EMC ET") == "word");
    // Longer than a glyph holds.
    std::string many;
    for (int i = 0; i < 30; ++i) many += "abcdefghij";
    CHECK(text("BT /F1 20 Tf 72 700 Td /Span << /ActualText (" + many + ") >> BDC (QQQQQQQQ) Tj EMC ET") == many);
    // Right to left: kept in logical order.
    CHECK(text("BT /F1 20 Tf 72 700 Td /Span << /ActualText <FEFF05D005D105D2> >> BDC (QRS) Tj EMC ET") ==
          "\xD7\x90\xD7\x91\xD7\x92");

    // In a form: a span inside the form, and a form drawn inside a span (twice, so it may be drawn as an instance).
    const std::string fdict = "/Type /XObject /Subtype /Form /BBox [0 0 600 800] /Resources << /Font << " + kHelv + " >> >>";
    const std::string form = streamObj(fdict, "BT /F1 20 Tf 72 600 Td /Span << /ActualText (fx) >> BDC (QQ) Tj EMC ET");
    CHECK(text("/Fm1 Do", "/XObject << /Fm1 5 0 R >>", {form}) == "fx");
    const std::string plain = streamObj(fdict, "BT /F1 20 Tf 72 600 Td (QQ) Tj ET");
    CHECK(text("/Span << /ActualText (one) >> BDC /Fm1 Do EMC 1 0 0 1 0 -100 cm /Span << /ActualText (two) >> BDC /Fm1 Do EMC",
               "/XObject << /Fm1 5 0 R >>", {plain}) == "one\n\ntwo");
    CHECK(text("/Fm1 Do", "/XObject << /Fm1 5 0 R >>", {plain}) == "QQ");

    // Type 3 glyphs.
    const std::string t3 = "<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] /FontMatrix [0.001 0 0 0.001 0 0] "
                           "/CharProcs << /a 6 0 R >> /Encoding << /Type /Encoding /Differences [65 /a] >> /FirstChar 65 "
                           "/LastChar 65 /Widths [1000] >>";
    CHECK(text("BT /T3 20 Tf 72 700 Td /Span << /ActualText (t3) >> BDC (AA) Tj EMC ET", "",
               {t3, streamObj("", "1000 0 0 0 1000 1000 d1 0 0 1000 1000 re f")}, "/T3 5 0 R") == "t3");
}
