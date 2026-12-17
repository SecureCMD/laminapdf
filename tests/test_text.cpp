// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CMaps, and page text through the C API: extraction, lines and blocks, hit testing, selection, search.
#include <laminapdf/laminapdf.h>

#include <cmath>
#include <cstring>
#include <string>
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
