// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Navigation through the C API: outline, links, named destinations, page labels and metadata.
#include <leyendapdf/leyendapdf.h>

#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>
#include <string>

#include "check.h"
#include "nav/nav.h"
#include "pdf_builder.h"
#include "syntax/crypto.h"
#include "syntax/object.h"
#include "syntax/security.h"

using namespace leyenda;
using namespace leyenda::test;

namespace {

std::string navPdf() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /Outlines 9 0 R /Dests 14 0 R /Names << /Dests 15 0 R >> "
          "/PageLabels 18 0 R /Metadata 19 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R 5 0 R 7 0 R] /Count 3 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R "
          "/Annots [20 0 R 21 0 R 22 0 R 23 0 R 24 0 R] >>");
    b.add(streamObj("", ""));
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 6 0 R >>");
    b.add(streamObj("", ""));
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 8 0 R >>");
    b.add(streamObj("", ""));
    b.add("<< /Type /Outlines /First 10 0 R /Last 12 0 R /Count 3 >>");                       // 9
    b.add("<< /Title (Chapter 1) /Parent 9 0 R /Dest [5 0 R /XYZ 10 700 0] /Next 12 0 R "     // 10
          "/First 11 0 R /Last 11 0 R /Count 1 /F 2 /C [1 0 0] >>");
    b.add("<< /Title <FEFF0043006100700020004100F1> /Parent 10 0 R /A << /S /GoTo /D (sec2) >> "  // 11
          "/Next 10 0 R >>");
    b.add("<< /Title (Appendix \\223) /Parent 9 0 R /A << /S /URI /URI (https://example.com/a) >> "  // 12
          "/Next 13 0 R /Count -2 >>");
    b.add("<< /Title (Named) /Parent 9 0 R /A << /S /Named /N /NextPage >> >>");               // 13
    b.add("<< /intro [7 0 R /Fit] >>");                                                         // 14
    b.add("<< /Kids [16 0 R 17 0 R] >>");                                                       // 15
    b.add("<< /Limits [(a) (m)] /Names [(alpha) [3 0 R /FitH 500] (beta) [5 0 R /FitR 1 2 3 4]] >>");  // 16
    b.add("<< /Limits [(n) (z)] /Names [(sec2) << /D [5 0 R /XYZ null 400 2] >>] >>");         // 17
    b.add("<< /Nums [0 << /S /r >> 2 << /S /D /P (A-) /St 3 >>] >>");                           // 18
    b.add(streamObj("/Type /Metadata /Subtype /XML", "<x:xmpmeta>hi</x:xmpmeta>"));             // 19
    b.add("<< /Type /Annot /Subtype /Link /Rect [100 100 50 50] /Dest /intro >>");              // 20
    b.add("<< /Type /Annot /Subtype /Link /Rect [0 0 10 10] "                                   // 21
          "/A << /S /GoToR /F (other.pdf) /D [4 /Fit] /NewWindow true >> >>");
    b.add("<< /Type /Annot /Subtype /Link /Rect [200 200 300 220] "                             // 22
          "/QuadPoints [200 220 300 220 200 200 300 200] /A << /S /URI /URI (http://x.y) >> >>");
    b.add("<< /Type /Annot /Subtype /Link /Rect [0 0 1 1] /Dest (beta) >>");                    // 23
    b.add("<< /Type /Annot /Subtype /Text /Rect [0 0 5 5] >>");                                 // 24
    b.add("<< /Title <FEFF004800E9006C006C006F> /Author (Ann \\222) >>");                       // 25
    b.trailerExtra = "/Info 25 0 R";
    return b.build();
}

struct Doc {
    lp_context* ctx = nullptr;
    lp_document* doc = nullptr;
    std::string bytes;
    explicit Doc(std::string pdf) : bytes(std::move(pdf)) {
        lp_context_create(nullptr, &ctx);
        if (ctx) lp_document_open_memory(ctx, bytes.data(), bytes.size(), nullptr, nullptr, nullptr, &doc);
    }
    ~Doc() {
        lp_document_close(doc);
        lp_context_destroy(ctx);
    }
};

std::string label(lp_document* d, int i) {
    char buf[64];
    lp_document_page_label(d, i, buf, sizeof buf);
    return buf;
}

}  // namespace

TEST_CASE("nav: text strings") {
    CHECK_EQ(textStringBytes("abc"), "abc");
    CHECK_EQ(textStringBytes("\x93\xA0\x18"), "\xEF\xAC\x81\xE2\x82\xAC\xCB\x98");  // fi ligature, euro, breve
    CHECK_EQ(textStringBytes(std::string("\xFE\xFF\x00\x41\xD8\x3D\xDE\x00", 8)), "A\xF0\x9F\x98\x80");
    CHECK_EQ(textStringBytes(std::string("\xFE\xFF\x00\x1B\x00\x65\x00\x73\x00\x1B\x00\x42", 12)), "B");
    CHECK_EQ(textStringBytes("\xEF\xBB\xBF\xC3\xB1"), "\xC3\xB1");
    CHECK_EQ(textStringBytes(std::string("\xFE\xFF\xDC\x00", 4)), "\xEF\xBF\xBD");
}

TEST_CASE("nav: outline") {
    Doc d(navPdf());
    CHECK(d.doc);
    lp_outline* o = nullptr;
    CHECK_EQ(lp_document_outline(d.doc, &o), LP_OK);
    CHECK_EQ(lp_outline_count(o), 4);
    lp_outline_item it;
    lp_outline_item_init(&it);
    lp_action a;
    lp_action_init(&a);

    CHECK_EQ(lp_outline_get(o, 0, &it), LP_OK);
    CHECK_EQ(std::string(it.title), "Chapter 1");
    CHECK(it.depth == 0 && it.parent == -1 && it.next == 2 && it.child_count == 1 && it.open && it.bold && !it.italic);
    CHECK(it.color[0] == 1 && it.color[1] == 0);
    lp_outline_action(o, 0, &a);
    CHECK(a.kind == LP_ACTION_GOTO && a.page == 1 && a.fit == LP_FIT_XYZ && a.left == 10 && a.top == 700);
    CHECK(std::isnan(a.zoom));

    lp_outline_get(o, 1, &it);
    CHECK_EQ(std::string(it.title), "Cap A\xC3\xB1");
    CHECK(it.depth == 1 && it.parent == 0 && it.next == -1);  // its /Next points back to its parent: cut
    lp_outline_action(o, 1, &a);
    CHECK(a.kind == LP_ACTION_GOTO && a.page == 1 && std::isnan(a.left) && a.top == 400 && a.zoom == 2);

    lp_outline_get(o, 2, &it);
    CHECK_EQ(std::string(it.title), "Appendix \xEF\xAC\x81");
    CHECK(it.next == 3 && !it.open);
    lp_outline_action(o, 2, &a);
    CHECK(a.kind == LP_ACTION_URI && std::string(a.uri) == "https://example.com/a" && a.page == -1);

    lp_outline_action(o, 3, &a);
    CHECK(a.kind == LP_ACTION_NAMED && std::string(a.name) == "NextPage");
    CHECK_EQ(lp_outline_get(o, 4, &it), LP_ERR_ARGUMENT);
    lp_outline_close(o);
}

TEST_CASE("nav: links") {
    Doc d(navPdf());
    lp_page* pg = nullptr;
    CHECK_EQ(lp_page_load(d.doc, 0, nullptr, &pg), LP_OK);
    lp_links* l = nullptr;
    CHECK_EQ(lp_page_links(pg, &l), LP_OK);
    lp_page_close(pg);  // the links outlive the page
    CHECK_EQ(lp_links_count(l), 4);
    lp_link k;
    lp_link_init(&k);
    lp_action a;
    lp_action_init(&a);

    lp_links_get(l, 0, &k);
    CHECK(k.x0 == 50 && k.y0 == 50 && k.x1 == 100 && k.y1 == 100 && k.quad_count == 0);
    lp_links_action(l, 0, &a);
    CHECK(a.kind == LP_ACTION_GOTO && a.page == 2 && a.fit == LP_FIT_PAGE);

    lp_links_action(l, 1, &a);
    CHECK(a.kind == LP_ACTION_REMOTE && std::string(a.file) == "other.pdf" && a.page == 4 && a.fit == LP_FIT_PAGE);
    CHECK(a.new_window == 1);

    lp_links_get(l, 2, &k);
    CHECK_EQ(k.quad_count, 1);
    lp_quad q;
    CHECK_EQ(lp_links_quads(l, 2, &q, 1), 1);
    CHECK(q.x0 == 200 && q.y0 == 200 && q.x1 == 300 && q.y1 == 200 && q.x2 == 300 && q.y2 == 220 && q.x3 == 200);
    lp_links_action(l, 2, &a);
    CHECK(a.kind == LP_ACTION_URI && std::string(a.uri) == "http://x.y" && a.file == nullptr);

    lp_links_action(l, 3, &a);
    CHECK(a.kind == LP_ACTION_GOTO && a.page == 1 && a.fit == LP_FIT_RECT && a.left == 1 && a.bottom == 2 &&
          a.right == 3 && a.top == 4);

    CHECK_EQ(lp_links_hit(l, 250, 210), 2);
    CHECK_EQ(lp_links_hit(l, 75, 75), 0);
    CHECK_EQ(lp_links_hit(l, 0.5, 0.5), 3);  // the topmost of two
    CHECK_EQ(lp_links_hit(l, 500, 500), -1);
    lp_links_close(l);
}

TEST_CASE("nav: named destinations") {
    Doc d(navPdf());
    lp_action a;
    lp_action_init(&a);
    CHECK_EQ(lp_document_find_dest(d.doc, "alpha", &a), LP_OK);
    CHECK(a.kind == LP_ACTION_GOTO && a.page == 0 && a.fit == LP_FIT_H && a.top == 500);
    CHECK_EQ(lp_document_find_dest(d.doc, "intro", &a), LP_OK);
    CHECK(a.page == 2 && a.fit == LP_FIT_PAGE);
    CHECK_EQ(lp_document_find_dest(d.doc, "sec2", &a), LP_OK);
    CHECK_EQ(a.page, 1);
    CHECK_EQ(lp_document_find_dest(d.doc, "nope", &a), LP_ERR_ARGUMENT);
}

TEST_CASE("nav: page labels") {
    Doc d(navPdf());
    CHECK_EQ(label(d.doc, 0), "i");
    CHECK_EQ(label(d.doc, 1), "ii");
    CHECK_EQ(label(d.doc, 2), "A-3");
    char small[2];
    CHECK_EQ(lp_document_page_label(d.doc, 2, small, sizeof small), size_t(3));
    CHECK_EQ(std::string(small), "A");
    CHECK_EQ(lp_document_page_from_label(d.doc, "A-3"), 2);
    CHECK_EQ(lp_document_page_from_label(d.doc, "ii"), 1);
    CHECK_EQ(lp_document_page_from_label(d.doc, "x"), -1);
}

TEST_CASE("nav: metadata") {
    Doc d(navPdf());
    char buf[64];
    CHECK_EQ(lp_document_metadata(d.doc, "Title", buf, sizeof buf), size_t(6));
    CHECK_EQ(std::string(buf), "H\xC3\xA9llo");
    lp_document_metadata(d.doc, "Author", buf, sizeof buf);
    CHECK_EQ(std::string(buf), "Ann \xE2\x84\xA2");
    CHECK_EQ(lp_document_metadata(d.doc, "Subject", buf, sizeof buf), size_t(0));
    CHECK_EQ(std::string(buf), "");
    const size_t n = lp_document_xmp(d.doc, nullptr, 0);
    std::string x(n, '\0');
    lp_document_xmp(d.doc, x.data(), n + 1);
    CHECK_EQ(x, "<x:xmpmeta>hi</x:xmpmeta>");
}

TEST_CASE("nav: a document without navigation") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] >>");
    Doc d(b.build());
    lp_outline* o = nullptr;
    CHECK_EQ(lp_document_outline(d.doc, &o), LP_OK);
    CHECK_EQ(lp_outline_count(o), 0);
    lp_outline_close(o);
    lp_page* pg = nullptr;
    CHECK_EQ(lp_page_load(d.doc, 0, nullptr, &pg), LP_OK);
    lp_links* l = nullptr;
    CHECK_EQ(lp_page_links(pg, &l), LP_OK);
    CHECK_EQ(lp_links_count(l), 0);
    CHECK_EQ(lp_links_hit(l, 1, 1), -1);
    lp_links_close(l);
    lp_page_close(pg);
    CHECK_EQ(lp_document_page_label(d.doc, 0, nullptr, 0), size_t(0));
    CHECK_EQ(lp_document_page_from_label(d.doc, "1"), -1);
    CHECK_EQ(lp_document_xmp(d.doc, nullptr, 0), size_t(0));
}

namespace {

// Four squares: A (red) in layer A, B (blue) in layer B, green in A nested in B, black when both are off.
// Layer B starts off; A and B form a radio-button group; "None" turns everything off.
std::string layersPdf() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [5 0 R 6 0 R] /D << /OFF [6 0 R] "
          "/Order [[(Group) 5 0 R] 6 0 R] /RBGroups [[5 0 R 6 0 R]] /Locked [6 0 R] >> "
          "/Configs [<< /Name (None) /BaseState /OFF >>] >> >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 60 80] /Contents 4 0 R /Resources << "
          "/Properties << /a 5 0 R /b 6 0 R /m 7 0 R >> "
          "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >> >> >> >>");
    b.add(streamObj("", "/OC /a BDC 1 0 0 rg 0 60 20 20 re f BT /F1 4 Tf 2 2 Td (Shown) Tj ET EMC "
                        "/OC /b BDC 0 0 1 rg 30 60 20 20 re f BT /F1 4 Tf 30 2 Td (Hidden) Tj ET "
                        "/OC /a BDC 0 1 0 rg 0 20 20 20 re f EMC EMC "
                        "/OC /m BDC 0 g 30 20 20 20 re f EMC"));
    b.add("<< /Type /OCG /Name (Layer A) >>");
    b.add("<< /Type /OCG /Name (Layer B) >>");
    b.add("<< /Type /OCMD /OCGs [5 0 R 6 0 R] /P /AllOff >>");
    return b.build();
}

struct Shot {
    std::vector<uint8_t> px = std::vector<uint8_t>(60 * 80 * 4);
    // The colour at page point (x, y) as 'r', 'g', 'b', 'k' or 'w'.
    char at(int x, int y) const {
        const uint8_t* p = &px[size_t((80 - y) * 60 + x) * 4];
        if (p[0] > 200 && p[1] > 200 && p[2] > 200) return 'w';
        if (p[0] > 200) return 'r';
        if (p[1] > 200) return 'g';
        if (p[2] > 200) return 'b';
        return 'k';
    }
    std::string squares() const { return {at(10, 70), at(40, 70), at(10, 30), at(40, 30)}; }
};

Shot render(lp_page* pg, const lp_layers* layers) {
    Shot s;
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {1, 0, 0, -1, 0, 80};
    std::memcpy(rp.matrix, m, sizeof m);
    rp.layers = layers;
    lp_bitmap bm = {s.px.data(), 60, 80, 60 * 4, LP_RGBA8};
    lp_page_render(pg, &rp, &bm);
    return s;
}

}  // namespace

TEST_CASE("nav: layers") {
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    co.system_fonts = 0;  // the same output on every machine
    lp_context* ctx = nullptr;
    lp_context_create(&co, &ctx);
    const std::string bytes = layersPdf();
    lp_document* doc = nullptr;
    CHECK_EQ(lp_document_open_memory(ctx, bytes.data(), bytes.size(), nullptr, nullptr, nullptr, &doc), LP_OK);
    lp_layers* L = nullptr;
    CHECK_EQ(lp_document_layers(doc, &L), LP_OK);
    CHECK_EQ(lp_layers_count(L), 2);
    lp_layer x;
    lp_layer_init(&x);
    lp_layers_get(L, 0, &x);
    CHECK(std::string(x.name) == "Layer A" && x.visible && !x.locked);
    lp_layers_get(L, 1, &x);
    CHECK(std::string(x.name) == "Layer B" && !x.visible && x.locked);

    CHECK_EQ(lp_layers_row_count(L), 3);
    lp_layer_row r;
    lp_layer_row_init(&r);
    lp_layers_get_row(L, 0, &r);
    CHECK(r.layer == -1 && std::string(r.label) == "Group" && r.depth == 0);
    lp_layers_get_row(L, 1, &r);
    CHECK(r.layer == 0 && r.label == nullptr && r.depth == 1);
    lp_layers_get_row(L, 2, &r);
    CHECK(r.layer == 1 && r.depth == 0);
    CHECK_EQ(lp_layers_config_count(L), 1);
    CHECK_EQ(std::string(lp_layers_config_name(L, 0)), "None");

    lp_page* pg = nullptr;
    CHECK_EQ(lp_page_load(doc, 0, nullptr, &pg), LP_OK);
    CHECK_EQ(render(pg, nullptr).squares(), "rwww");
    CHECK_EQ(render(pg, L).squares(), "rwww");
    CHECK_EQ(lp_layers_set_visible(L, 1, 1), LP_OK);  // B on turns A off
    CHECK_EQ(render(pg, L).squares(), "wbww");
    lp_layers_set_visible(L, 0, 1);  // A on turns B off
    lp_layers_get(L, 1, &x);
    CHECK(!x.visible);
    CHECK_EQ(lp_layers_apply_config(L, 0), LP_OK);
    CHECK_EQ(render(pg, L).squares(), "wwwk");
    lp_layers_set_visible(L, 0, 1);
    lp_layers_set_visible(L, 1, 1);  // the radio group turns A off again
    lp_layers_get(L, 0, &x);
    CHECK(!x.visible);
    CHECK_EQ(lp_layers_apply_config(L, -1), LP_OK);
    CHECK_EQ(render(pg, L).squares(), "rwww");
    CHECK_EQ(lp_layers_apply_config(L, 1), LP_ERR_ARGUMENT);
    CHECK_EQ(lp_layers_set_visible(L, 2, 1), LP_ERR_ARGUMENT);

    // Text in hidden content is not extracted.
    lp_text* t = nullptr;
    CHECK_EQ(lp_page_text(pg, &t), LP_OK);
    std::string s(lp_text_utf8(t, 0, lp_text_count(t), nullptr, 0), '\0');
    lp_text_utf8(t, 0, lp_text_count(t), s.data(), s.size() + 1);
    CHECK_EQ(s, "Shown");
    lp_text_close(t);

    lp_page_close(pg);
    lp_layers_close(L);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

namespace {

// Groups A (5, on), B (6, off), C (7, on); four squares, each under a membership dictionary with a visibility
// expression: red A and not B (its /OCGs and /P alone would hide it), blue B or (A and not C), green not (B or C)
// through referenced arrays, black 've4' with /OCGs [B] /P /AllOff to fall back on. Config "B only".
std::string vePdf(const std::string& ve4) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [5 0 R 6 0 R 7 0 R] /D << /OFF [6 0 R] >> "
          "/Configs [<< /Name (B only) /BaseState /OFF /ON [6 0 R] >>] >> >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 60 80] /Contents 4 0 R /Resources << "
          "/Properties << /r 8 0 R /b 9 0 R /g 10 0 R /k 11 0 R >> >> >>");
    b.add(streamObj("", "/OC /r BDC 1 0 0 rg 0 60 20 20 re f EMC /OC /b BDC 0 0 1 rg 30 60 20 20 re f EMC "
                        "/OC /g BDC 0 1 0 rg 0 20 20 20 re f EMC /OC /k BDC 0 g 30 20 20 20 re f EMC"));
    b.add("<< /Type /OCG /Name (A) >>");
    b.add("<< /Type /OCG /Name (B) >>");
    b.add("<< /Type /OCG /Name (C) >>");
    b.add("<< /Type /OCMD /VE [/And 5 0 R [/Not 6 0 R]] /OCGs [6 0 R] /P /AllOn >>");  // 8
    b.add("<< /Type /OCMD /VE [/Or 6 0 R [/And 5 0 R [/Not 7 0 R]]] >>");              // 9
    b.add("<< /Type /OCMD /VE 12 0 R >>");                                             // 10
    b.add("<< /Type /OCMD /VE " + ve4 + " /OCGs [6 0 R] /P /AllOff >>");               // 11
    b.add("[/Not 13 0 R]");                                                            // 12
    b.add("[/Or 6 0 R 7 0 R]");                                                        // 13
    return b.build();
}

std::string nots(int n, const std::string& inner) {
    std::string s = inner;
    for (int i = 0; i < n; ++i) s = "[/Not " + s + "]";
    return s;
}

}  // namespace

TEST_CASE("nav: visibility expressions decide membership, by default, per layer state and per configuration") {
    lp_context_options co;
    lp_context_options_init(&co);
    lp_context* ctx = nullptr;
    lp_context_create(&co, &ctx);
    auto open = [&](const std::string& ve4, lp_document** doc, lp_page** pg) {
        static std::string bytes;
        bytes = vePdf(ve4);
        CHECK_EQ(lp_document_open_memory(ctx, bytes.data(), bytes.size(), nullptr, nullptr, nullptr, doc), LP_OK);
        CHECK_EQ(lp_page_load(*doc, 0, nullptr, pg), LP_OK);
    };
    lp_document* doc = nullptr;
    lp_page* pg = nullptr;
    open("[/And 5 0 R 7 0 R]", &doc, &pg);
    CHECK_EQ(render(pg, nullptr).squares(), "rwwk");
    lp_layers* L = nullptr;
    CHECK_EQ(lp_document_layers(doc, &L), LP_OK);
    CHECK_EQ(render(pg, L).squares(), "rwwk");
    lp_layers_set_visible(L, 1, 1);  // B on
    CHECK_EQ(render(pg, L).squares(), "wbwk");
    lp_layers_set_visible(L, 1, 0);
    lp_layers_set_visible(L, 2, 0);  // C off
    CHECK_EQ(render(pg, L).squares(), "rbgw");
    CHECK_EQ(lp_layers_apply_config(L, 0), LP_OK);  // only B on
    CHECK_EQ(render(pg, L).squares(), "wbww");
    lp_layers_close(L);
    lp_page_close(pg);
    lp_document_close(doc);

    // The black square: valid expressions decide; invalid or too deep ones leave /OCGs and /P (shown).
    const std::pair<std::string, char> cases[] = {
        {"[/Not 5 0 R]", 'w'},           {nots(31, "5 0 R"), 'w'},  {nots(30, "5 0 R"), 'k'},
        {nots(40, "5 0 R"), 'k'},        {"[/Not 5 0 R 6 0 R]", 'k'}, {"[/And]", 'k'},
        {"[/Xor 5 0 R 6 0 R]", 'k'},     {"[/Or 6 0 R (x)]", 'k'},     {"[/Or 6 0 R 7 0 R]", 'k'},
        {"[/And 5 0 R [/Or 6 0 R [/Not 7 0 R]]]", 'w'},
    };
    for (const auto& [ve, want] : cases) {
        open(ve, &doc, &pg);
        CHECK_MSG(render(pg, nullptr).squares()[3] == want, ve);
        lp_page_close(pg);
        lp_document_close(doc);
    }
    lp_context_destroy(ctx);
}

TEST_CASE("nav: annotations and attachments") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /Names << /EmbeddedFiles << /Names [(a.txt) 13 0 R] >> >> >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] "
          "/Annots [4 0 R 5 0 R 6 0 R 7 0 R 8 0 R 9 0 R 10 0 R 11 0 R] >>");
    b.add("<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /Contents (Please fix) /T (Ann) /NM (c1) "
          "/M (D:20240131120000Z) /Popup 7 0 R /C [1 0 0] >>");                                         // 4: 0
    b.add("<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /Contents (Done) /T (Bob) /IRT 4 0 R >>");  // 5: 1
    b.add("<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /T (Bob) /IRT 4 0 R /State (Accepted) "
          "/StateModel (Review) /F 32 >>");                                                            // 6: 2
    b.add("<< /Type /Annot /Subtype /Popup /Rect [40 40 200 120] /Parent 4 0 R >>");                  // 7: 3
    b.add("<< /Type /Annot /Subtype /Highlight /Rect [100 100 50 90] /QuadPoints [50 100 100 100 50 90 100 90] "
          "/C [1 1 0] /CA 0.5 /Contents (key) >>");                                                    // 8: 4
    b.add("<< /Type /Annot /Subtype /FileAttachment /Rect [0 0 10 10] /FS << /Type /Filespec /F (notes.txt) "
          "/EF << /F 12 0 R >> >> >>");                                                                // 9: 5
    b.add("<< /Type /Annot /Subtype /Text /Rect [0 0 1 1] /IRT 11 0 R >>");                            // 10: 6
    b.add("<< /Type /Annot /Subtype /Text /Rect [0 0 1 1] /IRT 10 0 R >>");                            // 11: 7
    b.add(streamObj("/Type /EmbeddedFile /Subtype /text#2Fplain /Params << /Size 5 >>", "hello"));     // 12
    b.add("<< /Type /Filespec /F (a.txt) /UF <FEFF0061002E007400780074> /Desc (An attachment) "
          "/EF << /F " + std::to_string(14) + " 0 R >> >>");                                          // 13
    b.add(streamObj("/Type /EmbeddedFile /Filter /FlateDecode", zlibCompress("abc")));                 // 14
    Doc d(b.build());
    lp_page* pg = nullptr;
    CHECK_EQ(lp_page_load(d.doc, 0, nullptr, &pg), LP_OK);
    lp_annots* a = nullptr;
    CHECK_EQ(lp_page_annots(pg, &a), LP_OK);
    lp_page_close(pg);
    CHECK_EQ(lp_annots_count(a), 8);
    lp_annot x;
    lp_annot_init(&x);
    lp_annots_get(a, 0, &x);
    CHECK(std::string(x.type) == "Text" && std::string(x.contents) == "Please fix" && std::string(x.author) == "Ann");
    CHECK(std::string(x.name) == "c1" && std::string(x.modified) == "D:20240131120000Z" && std::string(x.state).empty());
    CHECK(x.in_reply_to == -1 && x.popup == 3 && x.has_color && x.color[0] == 1 && x.color[1] == 0 && !x.has_file);
    lp_annots_get(a, 1, &x);
    CHECK(x.in_reply_to == 0 && std::string(x.contents) == "Done" && !x.reply_is_group);
    lp_annots_get(a, 2, &x);
    CHECK(x.in_reply_to == 0 && std::string(x.state) == "Accepted" && std::string(x.state_model) == "Review");
    CHECK(x.flags == LP_ANNOT_NO_VIEW);
    lp_annots_get(a, 3, &x);
    CHECK(std::string(x.type) == "Popup" && x.parent == 0 && x.x1 == 200);
    lp_annots_get(a, 4, &x);
    CHECK(std::string(x.type) == "Highlight" && x.quad_count == 1 && x.opacity == 0.5f && x.y0 == 90 && x.y1 == 100);
    lp_quad q;
    CHECK_EQ(lp_annots_quads(a, 4, &q, 1), 1);
    CHECK(q.x0 == 50 && q.y0 == 90 && q.x2 == 100 && q.y2 == 100);
    lp_annots_get(a, 5, &x);
    CHECK(x.has_file && std::string(x.file_name) == "notes.txt" && x.file_size == 5);
    CHECK_EQ(nameString("text#2Fplain"), "text/plain");
    CHECK_EQ(nameString("a#2"), "a#2");
    char buf[16] = {};
    CHECK_EQ(lp_annots_file(a, 5, buf, sizeof buf), 5);
    CHECK_EQ(std::string(buf), "hello");
    CHECK_EQ(lp_annots_file(a, 0, buf, sizeof buf), -1);
    int cut = 0;  // a reply cycle is cut
    for (int i = 6; i < 8; ++i) {
        lp_annots_get(a, i, &x);
        cut += x.in_reply_to == -1;
    }
    CHECK_EQ(cut, 1);

    lp_attachments* at = nullptr;
    CHECK_EQ(lp_document_attachments(d.doc, &at), LP_OK);
    CHECK_EQ(lp_attachments_count(at), 1);
    lp_attachment f;
    lp_attachment_init(&f);
    lp_attachments_get(at, 0, &f);
    CHECK(std::string(f.name) == "a.txt" && std::string(f.description) == "An attachment" && f.file_size == -1);
    CHECK_EQ(lp_attachments_data(at, 0, nullptr, 0), 3);
    char small[2] = {};
    CHECK_EQ(lp_attachments_data(at, 0, small, 2), 3);
    CHECK(small[0] == 'a' && small[1] == 'b');
    lp_document_close(d.doc);  // the annotations and attachments keep the document alive
    d.doc = nullptr;
    lp_attachments_get(at, 0, &f);
    CHECK_EQ(lp_attachments_data(at, 0, buf, sizeof buf), 3);
    lp_attachments_close(at);
    CHECK_EQ(lp_annots_file(a, 5, buf, sizeof buf), 5);
    lp_annots_close(a);
}

TEST_CASE("nav: form fields") {
    const std::string ap = "/AP << /N << /Yes 20 0 R /Off 20 0 R >> >>";
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R 6 0 R 8 0 R 9 0 R 12 0 R 13 0 R] >> >>");
    b.add("<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Annots [5 0 R 7 0 R] >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Annots [8 0 R 10 0 R 11 0 R 12 0 R 13 0 R] >>");
    b.add("<< /FT /Tx /T (name) /TU (Your name) /V (Ann) /MaxLen 20 /Subtype /Widget /Rect [10 10 110 30] "  // 5
          "/P 3 0 R /Ff 2 >>");
    b.add("<< /FT /Tx /T (addr) /Kids [7 0 R] >>");                                                     // 6
    b.add("<< /T (city) /V <FEFF004D0061006400720069006400F1> /Parent 6 0 R /Subtype /Widget "            // 7
          "/Rect [10 40 110 60] >>");
    b.add("<< /FT /Btn /T (agree) /V /Yes /AS /Yes /Subtype /Widget /Rect [0 0 10 10] " + ap + " >>");  // 8
    b.add("<< /FT /Btn /T (color) /Ff 49152 /V /blue /Kids [10 0 R 11 0 R] >>");                        // 9
    b.add("<< /Parent 9 0 R /Subtype /Widget /Rect [0 20 10 30] /AS /Off "                              // 10
          "/AP << /N << /red 20 0 R /Off 20 0 R >> >> >>");
    b.add("<< /Parent 9 0 R /Subtype /Widget /Rect [20 20 30 30] /AS /blue "                            // 11
          "/AP << /N << /Off 20 0 R /blue 20 0 R >> >> >>");
    b.add("<< /FT /Ch /T (list) /Ff 2097152 /Opt [[(r) (Red)] (Green)] /V [(r) (Green)] /DV (r) "        // 12
          "/Subtype /Widget /Rect [0 40 50 80] >>");
    b.add("<< /FT /Sig /T (sig) /Subtype /Widget /Rect [0 0 0 0] >>");                                  // 13
    for (int i = 14; i < 20; ++i) b.add("null");
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 10 10]", ""));                            // 20
    Doc d(b.build());
    lp_form* f = nullptr;
    CHECK_EQ(lp_document_form(d.doc, &f), LP_OK);
    CHECK_EQ(lp_form_count(f), 6);
    lp_field x;
    lp_field_init(&x);
    lp_field_widget w;
    lp_field_widget_init(&w);

    lp_form_get(f, 0, &x);
    CHECK(std::string(x.name) == "name" && std::string(x.label) == "Your name" && x.type == LP_FIELD_TEXT);
    CHECK(std::string(x.value) == "Ann" && x.max_length == 20 && (x.flags & LP_FIELD_REQUIRED) && x.widget_count == 1);
    lp_form_widget(f, 0, 0, &w);
    CHECK(w.page == 0 && w.x0 == 10 && w.y1 == 30);

    lp_form_get(f, 1, &x);
    CHECK(std::string(x.name) == "addr.city" && x.type == LP_FIELD_TEXT && std::string(x.value) == "Madrid\xC3\xB1");
    lp_form_widget(f, 1, 0, &w);
    CHECK_EQ(w.page, 0);  // found through the page's /Annots

    lp_form_get(f, 2, &x);
    CHECK(x.type == LP_FIELD_CHECKBOX && std::string(x.value) == "Yes");
    lp_form_widget(f, 2, 0, &w);
    CHECK(w.page == 1 && std::string(w.on_state) == "Yes" && w.on);

    lp_form_get(f, 3, &x);
    CHECK(x.type == LP_FIELD_RADIO && std::string(x.value) == "blue" && x.widget_count == 2);
    lp_form_widget(f, 3, 0, &w);
    CHECK(std::string(w.on_state) == "red" && !w.on && w.page == 1);
    lp_form_widget(f, 3, 1, &w);
    CHECK(std::string(w.on_state) == "blue" && w.on);

    lp_form_get(f, 4, &x);
    CHECK(x.type == LP_FIELD_LIST && (x.flags & LP_FIELD_MULTISELECT) && x.value_count == 2 && x.option_count == 2);
    CHECK(std::string(lp_form_value(f, 4, 1)) == "Green" && lp_form_value(f, 4, 2) == nullptr);
    CHECK_EQ(std::string(x.default_value), "r");
    const char *ev = nullptr, *disp = nullptr;
    CHECK_EQ(lp_form_option(f, 4, 0, &ev, &disp), LP_OK);
    CHECK(std::string(ev) == "r" && std::string(disp) == "Red");
    lp_form_option(f, 4, 1, &ev, &disp);
    CHECK(std::string(ev) == "Green" && std::string(disp) == "Green");

    lp_form_get(f, 5, &x);
    CHECK(x.type == LP_FIELD_SIGNATURE && !x.is_signed && std::string(x.value).empty());
    CHECK_EQ(lp_form_get(f, 6, &x), LP_ERR_ARGUMENT);
    lp_form_close(f);
}

TEST_CASE("nav: a file encrypting only its attachments opens, its attachments stay closed") {
    // Standard security, revision 6, strings and streams Identity, attached files through /EFF; the password
    // is not the empty one, so the attachment's key is unknown.
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /Names << /EmbeddedFiles << /Names [(a.txt) 5 0 R] >> >> >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R >>");
    b.add(streamObj("", "0 0 1 rg 0 0 100 100 re f"));
    b.add("<< /Type /Filespec /F (a.txt) /EF << /F 6 0 R >> >>");
    b.add(streamObj("/Type /EmbeddedFile", std::string(32, '\x5a')));
    const std::string h48(96, '7'), h32(64, '3');
    b.add("<< /Filter /Standard /V 5 /R 6 /Length 256 /P -4 /O <" + h48 + "> /U <" + h48 + "> /OE <" + h32 +
          "> /UE <" + h32 + "> /Perms <" + std::string(32, '1') + "> /CF << /StdCF << /AuthEvent /EFOpen /CFM /AESV3 "
          "/Length 32 >> >> /StmF /Identity /StrF /Identity /EFF /StdCF >>");
    b.trailerExtra = "/Encrypt 7 0 R";
    Doc d(b.build());
    CHECK(d.doc != nullptr);
    if (!d.doc) return;
    lp_page* pg = nullptr;
    CHECK_EQ(lp_page_load(d.doc, 0, nullptr, &pg), LP_OK);
    lp_page_close(pg);
    lp_attachments* at = nullptr;
    CHECK_EQ(lp_document_attachments(d.doc, &at), LP_OK);
    CHECK_EQ(lp_attachments_count(at), 1);
    char buf[64];
    CHECK_EQ(lp_attachments_data(at, 0, buf, sizeof buf), -1);  // never the ciphertext
    lp_attachments_close(at);
}

namespace {

// A file with standard security revision 4 (128-bit key) that encrypts only its attached file, with the given
// method ("V2": RC4, "AESV2"); user password "secret", owner "owner". /O and /U by ISO 32000-2 algorithms 3, 5.
// topLength: the dictionary's own /Length 128 (else only the crypt filter's /Length 16, in bytes).
std::string attachmentsOnly(const std::string& cfm, const std::string& plain, bool topLength = true) {
    using namespace leyenda;
    static const uint8_t kPad[32] = {0x28, 0xBF, 0x4E, 0x5E, 0x4E, 0x75, 0x8A, 0x41, 0x64, 0x00, 0x4E,
                                     0x56, 0xFF, 0xFA, 0x01, 0x08, 0x2E, 0x2E, 0x00, 0xB6, 0xD0, 0x68,
                                     0x3E, 0x80, 0x2F, 0x0C, 0xA9, 0xFE, 0x64, 0x53, 0x69, 0x7A};
    auto padded = [&](const std::string& pw) {
        std::vector<uint8_t> v(pw.begin(), pw.end());
        v.resize(std::min<size_t>(v.size(), 32));
        for (size_t i = v.size(), k = 0; i < 32; ++i, ++k) v.push_back(kPad[k]);
        return v;
    };
    const std::vector<uint8_t> id(16, 0x42);
    const int32_t perms = -4;
    // O: RC4 of the padded user password with a key from the owner password, then 19 more passes
    uint8_t h[16];
    std::vector<uint8_t> op = padded("owner");
    crypto::md5(op.data(), op.size(), h);
    for (int i = 0; i < 50; ++i) crypto::md5(h, 16, h);
    std::vector<uint8_t> o = padded("secret");
    for (int i = 0; i < 20; ++i) {
        uint8_t k[16];
        for (int j = 0; j < 16; ++j) k[j] = uint8_t(h[j] ^ i);
        crypto::rc4(k, 16, o.data(), o.size());
    }
    // file key: padded user password, O, P, ID; 50 more MD5 passes
    std::vector<uint8_t> in = padded("secret");
    in.insert(in.end(), o.begin(), o.end());
    for (int i = 0; i < 4; ++i) in.push_back(uint8_t(uint32_t(perms) >> (8 * i)));
    in.insert(in.end(), id.begin(), id.end());
    uint8_t key[16];
    crypto::md5(in.data(), in.size(), key);
    for (int i = 0; i < 50; ++i) crypto::md5(key, 16, key);
    // U: MD5 of the padding and ID, RC4 with the key and 19 more passes, then 16 arbitrary bytes
    std::vector<uint8_t> ui(kPad, kPad + 32);
    ui.insert(ui.end(), id.begin(), id.end());
    std::vector<uint8_t> u(16);
    crypto::md5(ui.data(), ui.size(), u.data());
    for (int i = 0; i < 20; ++i) {
        uint8_t k[16];
        for (int j = 0; j < 16; ++j) k[j] = uint8_t(key[j] ^ i);
        crypto::rc4(k, 16, u.data(), u.size());
    }
    u.resize(32, 0);
    // the attached file encrypted as object 6, by the handler those values open
    StandardSecurity::Params prm;
    prm.v = 4, prm.r = 4, prm.lengthBits = 128, prm.p = perms, prm.o = o, prm.u = u, prm.id0 = id;
    const auto m = cfm == "V2" ? StandardSecurity::RC4 : StandardSecurity::AESV2;
    prm.stm = prm.str = StandardSecurity::None;
    prm.eff = m;
    auto sec = StandardSecurity::open(prm, "secret");
    std::vector<uint8_t> enc;
    if (sec) sec->encrypt(m, 6, 0, reinterpret_cast<const uint8_t*>(plain.data()), plain.size(), enc);
    auto hex = [](const std::vector<uint8_t>& v) {
        std::string t;
        char b2[3];
        for (uint8_t c : v) std::snprintf(b2, sizeof b2, "%02x", c), t += b2;
        return t;
    };
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /Names << /EmbeddedFiles << /Names [(a.txt) 5 0 R] >> >> >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R >>");
    b.add(streamObj("", "0 0 1 rg 0 0 100 100 re f"));
    b.add("<< /Type /Filespec /F (a.txt) /EF << /F 6 0 R >> >>");
    b.add(streamObj("", std::string(enc.begin(), enc.end())));  // no /Type: it is optional
    b.add(std::string("<< /Filter /Standard /V 4 /R 4") + (topLength ? " /Length 128" : "") + " /P -4 /O <" + hex(o) + "> /U <" + hex(u) +
          "> /CF << /StdCF << /AuthEvent /EFOpen /CFM /" + cfm +
          " /Length 16 >> >> /StmF /Identity /StrF /Identity /EFF /StdCF >>");
    b.trailerExtra = "/Encrypt 7 0 R /ID [<" + hex(id) + "> <" + hex(id) + ">]";
    return b.build();
}

std::string attachmentText(lp_document* d, int* locked = nullptr) {
    lp_attachments* at = nullptr;
    if (lp_document_attachments(d, &at) != LP_OK) return "(none)";
    char buf[64] = {0};
    const int64_t n = lp_attachments_data(at, 0, buf, sizeof buf - 1);
    lp_attachment a;
    lp_attachment_init(&a);
    if (locked && lp_attachments_get(at, 0, &a) == LP_OK) *locked = a.locked;
    lp_attachments_close(at);
    return n < 0 ? "(locked)" : std::string(buf, size_t(n));
}

}  // namespace

TEST_CASE("nav: a crypt filter's /Length in bytes gives the key length") {
    const std::string text = "the attached text";
    for (const char* cfm : {"V2", "AESV2"}) {
        Doc d(attachmentsOnly(cfm, text, false));
        CHECK(d.doc != nullptr);
        if (!d.doc) continue;
        CHECK_EQ(lp_document_unlock_attachments(d.doc, "secret"), LP_OK);
        CHECK(attachmentText(d.doc) == text);
    }
}

TEST_CASE("nav: attachments encrypted on their own unlock with their password") {
    const std::string text = "the attached text";
    for (const char* cfm : {"V2", "AESV2"}) {
        const std::string pdf = attachmentsOnly(cfm, text);
        {
            Doc d(pdf);  // no password: the page opens, the attachment does not
            CHECK(d.doc != nullptr);
            if (!d.doc) continue;
            int locked = -1;
            CHECK(attachmentText(d.doc, &locked) == "(locked)");
            CHECK(locked == 1 && lp_document_attachments_locked(d.doc) == 1);
            CHECK_EQ(lp_document_unlock_attachments(d.doc, "wrong"), LP_ERR_PASSWORD);
            CHECK(lp_document_attachments_locked(d.doc) == 1);
            CHECK_EQ(lp_document_unlock_attachments(d.doc, "secret"), LP_OK);
            CHECK(attachmentText(d.doc, &locked) == text);
            CHECK(locked == 0 && lp_document_attachments_locked(d.doc) == 0);
            CHECK_EQ(lp_document_unlock_attachments(d.doc, "anything"), LP_OK);  // nothing left locked
        }
        {   // saved: locked, no rewrite (the data is keyed to object numbers); unlocked, kept encrypted or not
            Doc d(pdf);
            if (!d.doc) continue;
            const std::string dir = LEYENDA_TEST_TMP_DIR, enc = dir + "/attach-enc.pdf", dec = dir + "/attach-dec.pdf";
            CHECK_EQ(lp_document_save_copy(d.doc, enc.c_str(), 0), LP_ERR_FORMAT);
            CHECK_EQ(lp_document_unlock_attachments(d.doc, "secret"), LP_OK);
            CHECK_EQ(lp_document_save_copy(d.doc, enc.c_str(), 0), LP_OK);
            CHECK_EQ(lp_document_save_copy(d.doc, dec.c_str(), LP_SAVE_DECRYPT), LP_OK);
            auto bytes = [](const std::string& path) {
                std::ifstream f(path, std::ios::binary);
                return std::string(std::istreambuf_iterator<char>(f), {});
            };
            Doc e(bytes(enc));
            CHECK(e.doc != nullptr);
            if (e.doc) {
                CHECK(attachmentText(e.doc) == "(locked)");
                CHECK_EQ(lp_document_unlock_attachments(e.doc, "secret"), LP_OK);
                CHECK(attachmentText(e.doc) == text);
            }
            const std::string plain = bytes(dec);
            CHECK(plain.find("/Encrypt") == std::string::npos);
            Doc p(plain);
            CHECK(p.doc != nullptr);
            if (p.doc) CHECK(lp_document_attachments_locked(p.doc) == 0);
            if (p.doc) CHECK(attachmentText(p.doc) == text);
        }
        {
            Doc d(pdf);
            if (d.doc) CHECK_EQ(lp_document_unlock_attachments(d.doc, "owner"), LP_OK);
            if (d.doc) CHECK(attachmentText(d.doc) == text);
        }
        {   // opened with the password: decrypted with the attachments' own method, not the streams' (none)
            lp_context* ctx = nullptr;
            lp_context_create(nullptr, &ctx);
            lp_open_options oo;
            lp_open_options_init(&oo);
            oo.password = "secret";
            lp_document* doc = nullptr;
            CHECK_EQ(lp_document_open_memory(ctx, pdf.data(), pdf.size(), &oo, nullptr, nullptr, &doc), LP_OK);
            if (doc) CHECK(attachmentText(doc) == text);
            if (doc) CHECK(lp_document_attachments_locked(doc) == 0);
            lp_document_close(doc);
            lp_context_destroy(ctx);
        }
    }
}

TEST_CASE("nav: CropBox is inherited through the page tree") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 3 /MediaBox [0 0 612 792] /CropBox [72 54 540 738] >>");
    b.add("<< /Type /Pages /Parent 2 0 R /Kids [4 0 R 5 0 R 6 0 R] /Count 3 >>");
    b.add("<< /Type /Page /Parent 3 0 R >>");                                // the root's crop
    b.add("<< /Type /Page /Parent 3 0 R /CropBox [100 100 200 200] >>");     // its own
    b.add("<< /Type /Page /Parent 3 0 R /CropBox [0 0 0 0] >>");             // unusable: the inherited one
    for (bool all : {false, true}) {
        Doc d(b.build());
        CHECK(d.doc != nullptr);
        if (!d.doc) return;
        if (all) lp_document_complete_pages(d.doc);
        const double want[3][4] = {{72, 54, 540, 738}, {100, 100, 200, 200}, {72, 54, 540, 738}};
        for (int i = 0; i < 3; ++i) {
            lp_page_box box;
            lp_page_box_init(&box);
            CHECK_EQ(lp_document_page_box(d.doc, i, &box), LP_OK);
            CHECK_MSG(box.x0 == want[i][0] && box.y0 == want[i][1] && box.x1 == want[i][2] && box.y1 == want[i][3],
                      std::to_string(i) + ": " + std::to_string(box.x0) + " " + std::to_string(box.y0) + " " +
                          std::to_string(box.x1) + " " + std::to_string(box.y1));
        }
    }
}

TEST_CASE("nav: unusable page boxes fall back and are reported") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R 6 0 R 7 0 R 8 0 R 9 0 R 10 0 R 11 0 R 12 0 R] /Count 10 "
          "/MediaBox [0 0 300 400] >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 0 0] >>");                                 // no area
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 /x 500] >>");                              // a name
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200] >>");                                 // three numbers
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [200 300 0 0] >>");                             // any corners: fine
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /CropBox [500 500 600 600] >>");  // crop outside
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /CropBox [50 50 150 150] >>");    // crop clipped
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [(a) 0 100 100] >>");                           // a string
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 500 18446744073709551615] >>");            // absurdly tall
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [1e30 0 1e30 100] >>");                         // corners afar
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 12608 16806] >>");  // past Annex C, yet real: kept
    Doc d(b.build());
    CHECK(d.doc != nullptr);
    if (!d.doc) return;
    const double want[10][4] = {{0, 0, 300, 400},  {0, 0, 300, 400},   {0, 0, 300, 400}, {0, 0, 200, 300},
                                {0, 0, 100, 100},  {50, 50, 100, 100}, {0, 0, 300, 400}, {0, 0, 300, 400},
                                {0, 0, 300, 400}, {0, 0, 12608, 16806}};
    for (int i = 0; i < 10; ++i) {
        lp_page_box box;
        lp_page_box_init(&box);
        CHECK_EQ(lp_document_page_box(d.doc, i, &box), LP_OK);
        CHECK_MSG(box.x0 == want[i][0] && box.y0 == want[i][1] && box.x1 == want[i][2] && box.y1 == want[i][3],
                  std::to_string(i) + ": " + std::to_string(box.x0) + " " + std::to_string(box.y0) + " " +
                      std::to_string(box.x1) + " " + std::to_string(box.y1));
    }
    lp_repair rep[16];
    const int n = lp_document_repairs(d.doc, rep, 16);
    int boxes = 0;
    for (int i = 0; i < n && i < 16; ++i)
        if (rep[i].code == LP_REPAIR_PAGE_BOX) boxes = int(rep[i].count);
    CHECK_EQ(boxes, 7);
    lp_page_box tall;  // a bitmap sized from the box stays the page's size
    lp_page_box_init(&tall);
    CHECK_EQ(lp_document_page_box(d.doc, 7, &tall), LP_OK);
    CHECK_EQ(lp_fit_height(&tall, 300), 400);
    // The last page renders at its fallback size.
    lp_page* pg = nullptr;
    CHECK_EQ(lp_page_load(d.doc, 6, nullptr, &pg), LP_OK);
    lp_page_close(pg);
}
