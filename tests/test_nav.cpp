// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Navigation through the C API: outline, links, named destinations, page labels and metadata.
#include <laminapdf/laminapdf.h>

#include <cmath>
#include <cstring>
#include <string>

#include "check.h"
#include "nav/nav.h"
#include "pdf_builder.h"
#include "syntax/object.h"

using namespace lamina;
using namespace lamina::test;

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
