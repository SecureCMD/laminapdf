// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Organising pages through the C API: pages deleted, moved, copied, rotated and extracted, with undo, saves,
// labels, links, the outline and the open action kept consistent.
#include <leyendapdf/leyendapdf.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "fixtures/generated.inc"
#include "open_options.h"
#include "pdf_builder.h"

using namespace leyenda::test;

namespace {

std::string readFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

void writeFile(const std::string& p, const std::string& bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string tmp(const char* name) { return std::string(LEYENDA_TEST_TMP_DIR) + "/" + name; }

// Four pages told apart by their width: a 100, b 110, c 120 (in node 5, which gives them /Rotate 90 and their
// resources), d 130 (at the root). Labels i, ii, A-1, A-2. Outline items to c and to b; on d, links to b and to
// a; the open action shows b. Page b holds a note with its popup and a form field's widget.
std::string fourPages() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /Outlines 9 0 R /OpenAction [4 0 R /Fit] /AcroForm << /Fields [15 0 R] >> "
          "/PageLabels << /Nums [0 << /S /r >> 2 << /S /D /P (A-) >>] >> >>");  // 1
    b.add("<< /Type /Pages /Kids [5 0 R 8 0 R] /Count 4 >>");                    // 2
    b.add("<< /Type /Page /Parent 5 0 R /MediaBox [0 0 100 100] >>");            // 3 a
    b.add("<< /Type /Page /Parent 5 0 R /MediaBox [0 0 110 100] /Annots [13 0 R 14 0 R 15 0 R] >>");  // 4 b
    b.add("<< /Type /Pages /Parent 2 0 R /Kids [3 0 R 4 0 R 6 0 R] /Count 3 /Rotate 90 /Resources << >> >>");  // 5
    b.add("<< /Type /Page /Parent 5 0 R /MediaBox [0 0 120 100] >>");            // 6 c
    b.add(streamObj("", "0 0 1 rg 0 0 10 10 re f"));                             // 7
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 130 100] /Contents 7 0 R /Annots [11 0 R 12 0 R] >>");  // 8 d
    b.add("<< /Type /Outlines /First 10 0 R /Last 16 0 R /Count 2 >>");           // 9
    b.add("<< /Title (To c) /Parent 9 0 R /Next 16 0 R /Dest [6 0 R /Fit] >>");  // 10
    b.add("<< /Type /Annot /Subtype /Link /Rect [0 0 10 10] /Dest [4 0 R /Fit] >>");                  // 11
    b.add("<< /Type /Annot /Subtype /Link /Rect [20 0 30 10] /A << /S /GoTo /D [3 0 R /Fit] >> >>");  // 12
    b.add("<< /Type /Annot /Subtype /Text /Rect [0 0 20 20] /NM (note) /Contents (Hi) /Popup 14 0 R /P 4 0 R >>");  // 13
    b.add("<< /Type /Annot /Subtype /Popup /Rect [20 20 60 60] /NM (pop) /Parent 13 0 R /P 4 0 R >>");  // 14
    b.add("<< /Type /Annot /Subtype /Widget /FT /Tx /T (f) /Rect [0 50 50 70] /P 4 0 R >>");          // 15
    b.add("<< /Title (To b) /Parent 9 0 R /Dest [4 0 R /Fit] >>");               // 16
    return b.build();
}

int width(lp_document* doc, int i) {
    lp_page_box box;
    lp_page_box_init(&box);
    if (lp_document_page_box(doc, i, &box) != LP_OK) return -1;
    return int(box.x1 - box.x0 + 0.5);
}

int rotation(lp_document* doc, int i) {
    lp_page_box box;
    lp_page_box_init(&box);
    lp_document_page_box(doc, i, &box);
    return box.rotate;
}

int pageCount(lp_document* doc) {
    lp_document_info info;
    lp_document_info_init(&info);
    lp_document_get_info(doc, &info);
    return info.page_count;
}

// The pages by width: "a b c d" for the original order.
std::string pages(lp_document* doc) {
    std::string s;
    for (int i = 0, n = pageCount(doc); i < n; ++i) {
        if (i) s += ' ';
        const int w = width(doc, i);
        s += w >= 100 && w <= 130 && w % 10 == 0 ? char('a' + (w - 100) / 10) : '?';
    }
    return s;
}

std::string labels(lp_document* doc) {
    std::string s;
    for (int i = 0, n = pageCount(doc); i < n; ++i) {
        char buf[32];
        lp_document_page_label(doc, i, buf, sizeof buf);
        if (i) s += ' ';
        s += buf;
    }
    return s;
}

// The page each outline item leads to (-1: none).
std::vector<int> outline(lp_document* doc) {
    std::vector<int> out;
    lp_outline* ol = nullptr;
    if (lp_document_outline(doc, &ol) != LP_OK) return out;
    for (int i = 0; i < lp_outline_count(ol); ++i) {
        lp_action a;
        lp_action_init(&a);
        lp_outline_action(ol, i, &a);
        out.push_back(a.kind == LP_ACTION_GOTO ? a.page : -1);
    }
    lp_outline_close(ol);
    return out;
}

// The pages the links of page i lead to.
std::vector<int> links(lp_document* doc, int i) {
    std::vector<int> out;
    lp_page* page = nullptr;
    if (lp_page_load(doc, i, nullptr, &page) != LP_OK) return out;
    lp_links* l = nullptr;
    if (lp_page_links(page, &l) == LP_OK) {
        for (int k = 0; k < lp_links_count(l); ++k) {
            lp_action a;
            lp_action_init(&a);
            lp_links_action(l, k, &a);
            out.push_back(a.page);
        }
        lp_links_close(l);
    }
    lp_page_close(page);
    return out;
}

std::vector<std::string> annotTypes(lp_document* doc, int i) {
    std::vector<std::string> out;
    lp_page* page = nullptr;
    if (lp_page_load(doc, i, nullptr, &page) != LP_OK) return out;
    lp_annots* a = nullptr;
    if (lp_page_annots(page, &a) == LP_OK) {
        for (int k = 0; k < lp_annots_count(a); ++k) {
            lp_annot an;
            lp_annot_init(&an);
            if (lp_annots_get(a, k, &an) == LP_OK) out.push_back(an.type ? an.type : "");
        }
        lp_annots_close(a);
    }
    lp_page_close(page);
    std::sort(out.begin(), out.end());
    return out;
}

bool arrange(lp_document* doc, std::vector<int> order) {
    return lp_document_arrange_pages(doc, order.data(), int(order.size())) == LP_OK;
}

lp_document* openFile(lp_context* ctx, const std::string& path) {
    lp_document* doc = nullptr;
    if (lp_document_open_file(ctx, path.c_str(), nullptr, &doc) != LP_OK) return nullptr;
    return doc;
}

// The widths of the pages, "300 310 ...".
std::string widths(lp_document* doc) {
    std::string s;
    for (int i = 0, n = pageCount(doc); i < n; ++i) s += (i ? " " : "") + std::to_string(width(doc, i));
    return s;
}

// Page 'index' rendered 'w' pixels wide, without its rotation; empty when it cannot be.
std::vector<uint32_t> render(lp_document* doc, int index, int w = 90) {
    lp_page* page = nullptr;
    if (lp_page_load(doc, index, nullptr, &page) != LP_OK) return {};
    lp_page_box box;
    lp_page_box_init(&box);
    lp_page_get_box(page, &box);
    const double bw = box.x1 - box.x0, bh = box.y1 - box.y0, sc = w / bw;
    const int h = std::max(1, int(bh * sc + 0.5));
    std::vector<uint32_t> px(size_t(w) * size_t(h));
    lp_bitmap b{px.data(), w, h, size_t(w) * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {sc, 0, 0, -sc, -box.x0 * sc, box.y1 * sc};
    std::memcpy(rp.matrix, m, sizeof m);
    const lp_status st = lp_page_render(page, &rp, &b);
    lp_page_close(page);
    return st == LP_OK ? px : std::vector<uint32_t>();
}

// The pixel at page point (x, y) of an unrotated page, at one pixel per unit (RGBA, red in the low byte).
uint32_t pixelAt(lp_document* doc, int index, int x, int y) {
    lp_page* page = nullptr;
    if (lp_page_load(doc, index, nullptr, &page) != LP_OK) return 0;
    std::vector<uint32_t> px(100 * 100);
    lp_bitmap b{px.data(), 100, 100, 400, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {1, 0, 0, -1, 0, 100};
    std::memcpy(rp.matrix, m, sizeof m);
    const lp_status st = lp_page_render(page, &rp, &b);
    lp_page_close(page);
    return st == LP_OK ? px[size_t(100 - 1 - y) * 100 + size_t(x)] : 0;
}

// The comment of the first annotation of page i.
std::string comment(lp_document* doc, int i) {
    std::string out;
    lp_page* page = nullptr;
    if (lp_page_load(doc, i, nullptr, &page) != LP_OK) return out;
    lp_annots* a = nullptr;
    if (lp_page_annots(page, &a) == LP_OK) {
        lp_annot an;
        lp_annot_init(&an);
        if (lp_annots_count(a) > 0 && lp_annots_get(a, 0, &an) == LP_OK && an.contents) out = an.contents;
        lp_annots_close(a);
    }
    lp_page_close(page);
    return out;
}

bool white(uint32_t p) { return (p & 0xffffff) == 0xffffff; }
bool bluish(uint32_t p) { return (p & 0xff) < 80 && ((p >> 16) & 0xff) > 200; }

std::string twoWide() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 100] >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 310 100] >>");
    return b.build();
}

// A one-page document whose signature field is signed by an update that ends the file (the byte range covers
// the file up to there).
std::string signedPdf() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /AcroForm 5 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 4 0 R /Annots [6 0 R] >>");
    b.add(streamObj("", "0 0 m 100 100 l S"));
    b.add("<< /Fields [6 0 R] >>");
    b.add("<< /FT /Sig /T (Author) /Subtype /Widget /Rect [0 0 0 0] /P 3 0 R >>");
    std::string pdf = b.build();
    const long prev = std::stol(pdf.substr(pdf.rfind("startxref") + 9));
    const size_t o6 = pdf.size();
    pdf += "6 0 obj\n<< /FT /Sig /T (Author) /Subtype /Widget /Rect [0 0 0 0] /P 3 0 R /V 7 0 R >>\nendobj\n";
    const size_t o7 = pdf.size();
    pdf += "7 0 obj\n<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached "
           "/ByteRange [0000000000 0000000000 0000000000 0000000000] /Contents <00000000> >>\nendobj\n";
    const size_t xref = pdf.size();
    char e[160];
    std::snprintf(e, sizeof e, "xref\n6 2\n%010zu 00000 n \n%010zu 00000 n \n", o6, o7);
    pdf += e;
    pdf += "trailer\n<< /Size 8 /Root 1 0 R /Prev " + std::to_string(prev) + " >>\nstartxref\n" +
           std::to_string(xref) + "\n%%EOF\n";
    const size_t br = pdf.find("/ByteRange [0000000000");
    const size_t c0 = pdf.find("/Contents <", br) + 10, c1 = pdf.find('>', c0) + 1;
    char r[64];
    std::snprintf(r, sizeof r, "[%010zu %010zu %010zu %010zu]", size_t(0), c0, c1, pdf.size() - c1);
    pdf.replace(br + 11, 45, r);
    return pdf;
}

std::vector<double> margins(lp_document* doc, int i) {
    double m[4] = {-1, -1, -1, -1};
    lp_document_page_margins(doc, i, m);
    return {m[0], m[1], m[2], m[3]};
}

lp_status setMargins(lp_document* doc, int i, double l, double t, double r, double b) {
    const double m[4] = {l, t, r, b};
    return lp_document_set_page_margins(doc, i, m);
}

}  // namespace

TEST_CASE("pages: margins beyond the page") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string pdf = fourPages(), path = tmp("pages-margins.pdf");
    writeFile(path, pdf);
    lp_document* doc = openFile(ctx, path);
    CHECK(doc != nullptr);
    if (!doc) return;
    lp_page_box box;
    lp_page_box_init(&box);
    CHECK(margins(doc, 3) == std::vector<double>({0, 0, 0, 0}));

    // Page d (130 x 100, not turned): 10 left, 20 top, 30 right, 40 bottom; its content stays where it was.
    CHECK(setMargins(doc, 3, 10, 20, 30, 40) == LP_OK);
    CHECK(lp_document_page_box(doc, 3, &box) == LP_OK);
    CHECK(box.x0 == -10 && box.y0 == -40 && box.x1 == 160 && box.y1 == 120);
    CHECK(margins(doc, 3) == std::vector<double>({10, 20, 30, 40}));
    CHECK(bluish(pixelAt(doc, 3, 5, 5)) && white(pixelAt(doc, 3, 15, 5)));
    // Set again: from the original page, not added up.
    CHECK(setMargins(doc, 3, 5, 0, 0, 0) == LP_OK);
    CHECK(lp_document_page_box(doc, 3, &box) == LP_OK);
    CHECK(box.x0 == -5 && box.y0 == 0 && box.x1 == 130 && box.y1 == 100);
    CHECK(margins(doc, 3) == std::vector<double>({5, 0, 0, 0}));

    // Page c is turned 90 degrees (by its node): the margin on top as shown widens its box on the left.
    CHECK(setMargins(doc, 2, 0, 15, 0, 0) == LP_OK);
    CHECK(lp_document_page_box(doc, 2, &box) == LP_OK);
    CHECK(box.x0 == -15 && box.y0 == 0 && box.x1 == 120 && box.y1 == 100 && box.rotate == 90);
    CHECK(margins(doc, 2) == std::vector<double>({0, 15, 0, 0}));
    CHECK(setMargins(doc, 2, 7, 0, 0, 0) == LP_OK);  // left as shown: the box's bottom
    CHECK(lp_document_page_box(doc, 2, &box) == LP_OK && box.x0 == 0 && box.y0 == -7);
    CHECK(margins(doc, 2) == std::vector<double>({7, 0, 0, 0}));

    // Arguments.
    CHECK(setMargins(doc, 9, 1, 1, 1, 1) == LP_ERR_ARGUMENT);
    CHECK(setMargins(doc, 0, -1, 0, 0, 0) == LP_ERR_ARGUMENT);
    CHECK(setMargins(doc, 0, 14400, 0, 0, 0) == LP_ERR_ARGUMENT);  // wider than 14400
    CHECK(lp_document_undo_count(doc) == 4);

    // Saved and opened again: the margins and the trim box (the original page) are in the file.
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    lp_document_close(doc);
    doc = openFile(ctx, path);
    CHECK(doc != nullptr);
    if (!doc) return;
    CHECK(lp_document_repairs(doc, nullptr, 0) == 0);
    CHECK(margins(doc, 3) == std::vector<double>({5, 0, 0, 0}));
    CHECK(margins(doc, 2) == std::vector<double>({7, 0, 0, 0}));
    const std::string bytes = readFile(path);
    CHECK(bytes.find("/TrimBox[0 0 130 100]") != std::string::npos);
    CHECK(bytes.find("/PieceInfo") != std::string::npos);

    // Back to the original page: the boxes as they were, the private data gone.
    CHECK(setMargins(doc, 3, 0, 0, 0, 0) == LP_OK);
    CHECK(lp_document_page_box(doc, 3, &box) == LP_OK);
    CHECK(box.x0 == 0 && box.y0 == 0 && box.x1 == 130 && box.y1 == 100);
    CHECK(margins(doc, 3) == std::vector<double>({0, 0, 0, 0}));
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(margins(doc, 3) == std::vector<double>({5, 0, 0, 0}));
    lp_document_close(doc);

    // A signed document takes no margins; a copy of it does.
    const std::string sig = signedPdf();
    CHECK(lp_document_open_memory(ctx, sig.data(), sig.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    CHECK(setMargins(doc, 0, 10, 0, 0, 0) == LP_ERR_READ_ONLY);
    CHECK(std::string(lp_error_message()).find("signed") != std::string::npos);
    const std::string copy = tmp("pages-margins-copy.pdf");
    CHECK(lp_document_save_copy(doc, copy.c_str(), 0) == LP_OK);
    lp_document_close(doc);
    doc = openFile(ctx, copy);
    CHECK(doc != nullptr);
    if (doc) {
        CHECK(setMargins(doc, 0, 10, 0, 0, 0) == LP_OK);
        lp_document_close(doc);
    }
    lp_context_destroy(ctx);
}

TEST_CASE("pages: blank and ruled pages inserted") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    const std::string pdf = fourPages();
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    CHECK(lp_document_insert_blank_pages(doc, 1, 2, nullptr) == LP_OK);
    CHECK(widths(doc) == "100 595 595 110 120 130");
    CHECK(labels(doc) == "i ii iii ii A-1 A-2");  // new pages go on with the numbering before them
    CHECK(lp_document_undo_count(doc) == 1);
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(pages(doc) == "a b c d");
    CHECK(lp_document_redo(doc, nullptr) == LP_OK);
    CHECK(widths(doc) == "100 595 595 110 120 130");
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);

    // Between b and c, in the node that gives its pages /Rotate 90: a new page is not turned.
    lp_new_page np;
    lp_new_page_init(&np);
    np.width = 100, np.height = 100, np.template_kind = LP_PAGE_LINED, np.spacing = 20;
    CHECK(lp_document_insert_blank_pages(doc, 2, 1, &np) == LP_OK);
    CHECK(widths(doc) == "100 110 100 120 130");
    CHECK(rotation(doc, 2) == 0 && rotation(doc, 1) == 90 && rotation(doc, 3) == 90);
    // Rules at 60, 40 and 20 (two below the top, none in the bottom margin).
    CHECK(!white(pixelAt(doc, 2, 50, 60)) && !white(pixelAt(doc, 2, 50, 20)));
    CHECK(white(pixelAt(doc, 2, 50, 50)) && white(pixelAt(doc, 2, 50, 80)) && white(pixelAt(doc, 2, 50, 0)));
    np.template_kind = LP_PAGE_GRID, np.spacing = 10;
    CHECK(lp_document_insert_blank_pages(doc, 5, 1, &np) == LP_OK);  // after the last
    CHECK(!white(pixelAt(doc, 5, 10, 55)) && !white(pixelAt(doc, 5, 55, 30)) && white(pixelAt(doc, 5, 15, 55)));
    np.template_kind = LP_PAGE_DOTTED;
    CHECK(lp_document_insert_blank_pages(doc, 0, 3, &np) == LP_OK);  // before the first
    CHECK(widths(doc) == "100 100 100 100 110 100 120 130 100");
    CHECK(labels(doc) == "1 2 3 i ii iii A-1 A-2 A-3");
    CHECK(!white(pixelAt(doc, 1, 50, 50)) && white(pixelAt(doc, 1, 55, 55)) && white(pixelAt(doc, 1, 50, 55)));
    CHECK(white(pixelAt(doc, 1, 0, 0)));  // no dots on the edge
    CHECK(render(doc, 0) == render(doc, 2));
    CHECK(outline(doc) == std::vector<int>({6, 4}));
    CHECK(links(doc, 7) == std::vector<int>({4, 3}));

    // Arguments.
    CHECK(lp_document_insert_blank_pages(doc, -1, 1, nullptr) == LP_ERR_ARGUMENT);
    CHECK(lp_document_insert_blank_pages(doc, 10, 1, nullptr) == LP_ERR_ARGUMENT);
    CHECK(lp_document_insert_blank_pages(doc, 0, 0, nullptr) == LP_ERR_ARGUMENT);
    lp_new_page bad = np;
    bad.width = 1;
    CHECK(lp_document_insert_blank_pages(doc, 0, 1, &bad) == LP_ERR_ARGUMENT);
    bad = np, bad.template_kind = 7;
    CHECK(lp_document_insert_blank_pages(doc, 0, 1, &bad) == LP_ERR_ARGUMENT);
    bad = np, bad.spacing = 1;
    CHECK(lp_document_insert_blank_pages(doc, 0, 1, &bad) == LP_ERR_ARGUMENT);
    bad = np, bad.size = 4;
    CHECK(lp_document_insert_blank_pages(doc, 0, 1, &bad) == LP_ERR_ARGUMENT);
    CHECK(lp_document_undo_count(doc) == 3);

    // Saved and opened again: one content stream for the three dotted pages.
    const std::string path = tmp("pages-blank.pdf");
    writeFile(path, pdf);
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    const std::vector<uint32_t> dotted = render(doc, 0);
    lp_document_close(doc);
    doc = openFile(ctx, path);
    CHECK(doc != nullptr);
    if (doc) {
        CHECK(lp_document_complete_pages(doc) == LP_OK);
        CHECK(lp_document_repairs(doc, nullptr, 0) == 0);
        CHECK(widths(doc) == "100 100 100 100 110 100 120 130 100");
        CHECK(labels(doc) == "1 2 3 i ii iii A-1 A-2 A-3");
        CHECK(rotation(doc, 5) == 0);
        CHECK(!dotted.empty() && render(doc, 0) == dotted && render(doc, 1) == dotted);
        lp_document_close(doc);
    }
    const std::string bytes = readFile(path);
    size_t flate = 0;
    for (size_t at = bytes.find("/FlateDecode"); at != std::string::npos; at = bytes.find("/FlateDecode", at + 1)) ++flate;
    CHECK(flate == 3);  // lined, grid, dotted
    lp_context_destroy(ctx);
}

TEST_CASE("pages: inserted from another document, and documents merged") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* src = nullptr;
    lp_document* doc = nullptr;
    const std::string four = fourPages(), two = twoWide();
    CHECK(lp_document_open_memory(ctx, four.data(), four.size(), nullptr, nullptr, nullptr, &src) == LP_OK);
    CHECK(lp_document_open_memory(ctx, two.data(), two.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!src || !doc) return;
    const std::vector<uint32_t> dPixels = render(src, 3);

    // d (links to b and to a) and b (a note with its popup, a widget), between the two pages.
    const int pick[] = {3, 1};
    CHECK(lp_document_insert_pages(doc, 1, src, pick, 2) == LP_OK);
    CHECK(widths(doc) == "300 130 110 310");
    CHECK(links(doc, 1) == std::vector<int>({2}));  // to b's copy; a is not copied
    CHECK(annotTypes(doc, 2) == std::vector<std::string>({"Popup", "Text"}));
    CHECK(rotation(doc, 2) == 90);  // inherited in the other document
    CHECK(render(doc, 1) == dPixels);
    CHECK(bluish(pixelAt(doc, 1, 5, 5)) && white(pixelAt(doc, 1, 15, 5)));  // d's content came along
    CHECK(pages(src) == "a b c d" && !lp_document_is_dirty(src));
    lp_document_close(src);  // the copies do not need it
    src = nullptr;
    CHECK(render(doc, 1) == dPixels);

    const std::string path = tmp("pages-insert.pdf");
    writeFile(path, two);
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    lp_document_close(doc);
    doc = openFile(ctx, path);
    CHECK(doc != nullptr);
    if (!doc) return;
    CHECK(lp_document_complete_pages(doc) == LP_OK);
    CHECK(lp_document_repairs(doc, nullptr, 0) == 0);
    CHECK(widths(doc) == "300 130 110 310");
    CHECK(links(doc, 1) == std::vector<int>({2}));
    CHECK(annotTypes(doc, 2) == std::vector<std::string>({"Popup", "Text"}));
    CHECK(render(doc, 1) == dPixels);
    // Nothing else of the other document came along: not page a or c, not its outline or form.
    const std::string bytes = readFile(path);
    CHECK(bytes.find("0 0 100 100") == std::string::npos && bytes.find("0 0 120 100") == std::string::npos);
    CHECK(bytes.find("To c") == std::string::npos && bytes.find("/Widget") == std::string::npos);

    // Merged: every page of the other document after the last; a page listed twice is copied twice.
    CHECK(lp_document_open_memory(ctx, four.data(), four.size(), nullptr, nullptr, nullptr, &src) == LP_OK);
    if (!src) return;
    CHECK(lp_document_insert_pages(doc, 4, src, nullptr, 0) == LP_OK);
    CHECK(widths(doc) == "300 130 110 310 100 110 120 130");
    CHECK(links(doc, 7) == std::vector<int>({5, 4}));
    CHECK(outline(doc).empty());
    const int twice[] = {0, 0};
    CHECK(lp_document_insert_pages(doc, 0, src, twice, 2) == LP_OK);
    CHECK(widths(doc) == "100 100 300 130 110 310 100 110 120 130");
    CHECK(lp_document_undo_count(doc) == 2);
    CHECK(lp_document_undo(doc, nullptr) == LP_OK && lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(widths(doc) == "300 130 110 310");
    CHECK(!lp_document_is_dirty(doc));

    // Arguments.
    CHECK(lp_document_insert_pages(doc, 0, doc, pick, 2) == LP_ERR_ARGUMENT);
    CHECK(lp_document_insert_pages(doc, 5, src, pick, 2) == LP_ERR_ARGUMENT);
    const int out[] = {4};
    CHECK(lp_document_insert_pages(doc, 0, src, out, 1) == LP_ERR_ARGUMENT);
    CHECK(lp_document_insert_pages(doc, 0, nullptr, pick, 2) == LP_ERR_ARGUMENT);
    CHECK(lp_document_insert_pages(doc, 0, src, pick, 0) == LP_ERR_ARGUMENT);
    CHECK(widths(doc) == "300 130 110 310");
    lp_document_close(src);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("pages: layers come with inserted pages") {
    // Two layers, "Shown" (a red square) and "Hidden" (a blue one), off by default; a third on another page.
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [5 0 R 6 0 R 9 0 R] "
          "/D << /Order [(Map) [5 0 R 6 0 R] 9 0 R] /OFF [6 0 R] >> >> >>");  // 1
    b.add("<< /Type /Pages /Kids [3 0 R 8 0 R] /Count 2 >>");               // 2
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R "
          "/Resources << /Properties << /S 5 0 R /H 6 0 R >> >> >>");          // 3
    b.add(streamObj("", "/OC /S BDC 1 0 0 rg 0 0 40 40 re f EMC /OC /H BDC 0 0 1 rg 50 50 40 40 re f EMC"));  // 4
    b.add("<< /Type /OCG /Name (Shown) >>");                                 // 5
    b.add("<< /Type /OCG /Name (Hidden) >>");                                // 6
    b.add(streamObj("", "/OC /O BDC 0 1 0 rg 0 0 100 100 re f EMC"));         // 7
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 7 0 R "
          "/Resources << /Properties << /O 9 0 R >> >> >>");                   // 8
    b.add("<< /Type /OCG /Name (Other) >>");                                 // 9
    const std::string layered = b.build(), two = twoWide();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* src = nullptr;
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, layered.data(), layered.size(), nullptr, nullptr, nullptr, &src) == LP_OK);
    CHECK(lp_document_open_memory(ctx, two.data(), two.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!src || !doc) return;
    auto layerList = [](lp_document* d) {
        std::string s;
        lp_layers* l = nullptr;
        if (lp_document_layers(d, &l) != LP_OK) return s;
        for (int i = 0; i < lp_layers_count(l); ++i) {
            lp_layer x;
            lp_layer_init(&x);
            if (lp_layers_get(l, i, &x) != LP_OK) continue;
            s += std::string(s.empty() ? "" : " ") + (x.name ? x.name : "?") + (x.visible ? "" : "-off");
        }
        lp_layers_close(l);
        return s;
    };
    const std::vector<uint32_t> want = render(src, 0);
    const int first[] = {0};
    CHECK(lp_document_insert_pages(doc, 0, src, first, 1) == LP_OK);
    CHECK(layerList(doc) == "Shown Hidden-off");  // not "Other": its page was not copied
    CHECK(render(doc, 0) == want);
    CHECK(!white(pixelAt(doc, 0, 20, 20)) && white(pixelAt(doc, 0, 70, 70)));
    // Into a document with layers of its own: they are kept, the new ones follow.
    CHECK(lp_document_insert_pages(src, 2, doc, first, 1) == LP_OK);
    CHECK(layerList(src) == "Shown Hidden-off Other Shown Hidden-off");
    CHECK(render(src, 2) == want);
    CHECK(lp_document_undo(src, nullptr) == LP_OK);
    CHECK(layerList(src) == "Shown Hidden-off Other");
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(layerList(doc).empty());
    lp_document_close(src);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("pages: two documents inserted into each other at once, one rendered meanwhile") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* a = nullptr;
    lp_document* b = nullptr;
    const std::string four = fourPages(), two = twoWide();
    CHECK(lp_document_open_memory(ctx, four.data(), four.size(), nullptr, nullptr, nullptr, &a) == LP_OK);
    CHECK(lp_document_open_memory(ctx, two.data(), two.size(), nullptr, nullptr, nullptr, &b) == LP_OK);
    if (!a || !b) return;
    const int first[] = {0};
    std::atomic<int> failures{0};
    std::thread t1([&] {
        for (int i = 0; i < 20; ++i)
            if (lp_document_insert_pages(a, 0, b, first, 1) != LP_OK) ++failures;
    });
    std::thread t2([&] {
        for (int i = 0; i < 20; ++i)
            if (lp_document_insert_pages(b, 0, a, first, 1) != LP_OK) ++failures;
    });
    std::thread t3([&] {
        for (int i = 0; i < 20; ++i) render(a, 1, 30);
    });
    t1.join();
    t2.join();
    t3.join();
    CHECK(failures == 0);
    CHECK(pageCount(a) == 24 && pageCount(b) == 22);
    lp_document_close(a);
    lp_document_close(b);
    lp_context_destroy(ctx);
}

TEST_CASE("pages: inserted between encrypted and plain documents") {
    struct F {
        const unsigned char* data;
        size_t size;
    } files[] = {{kPdfRc4_40, sizeof kPdfRc4_40}, {kPdfRc4_128, sizeof kPdfRc4_128}, {kPdfAes128, sizeof kPdfAes128},
                 {kPdfAes256, sizeof kPdfAes256}};
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string two = twoWide();
    for (const F& f : files) {
        // A filled square with a comment saved in the encrypted file: an encrypted stream and string.
        const std::string path = tmp("pages-encrypted.pdf");
        writeFile(path, std::string(reinterpret_cast<const char*>(f.data), f.size));
        lp_document* e = nullptr;
        lp_document* doc = nullptr;
        CHECK(lp_document_open_file(ctx, path.c_str(), Password("owner"), &e) == LP_OK);
        if (!e) return;
        lp_page_box box;
        lp_page_box_init(&box);
        CHECK(lp_document_page_box(e, 0, &box) == LP_OK);
        lp_markup m;
        lp_markup_init(&m, LP_MARKUP_SQUARE);
        m.x0 = box.x0 + 10, m.y0 = box.y0 + 10, m.x1 = box.x0 + 60, m.y1 = box.y0 + 60;
        m.has_fill = 1;
        m.fill[0] = 1, m.fill[1] = 0, m.fill[2] = 0;
        m.contents = "Cifrado \xC3\xB1";
        char id[LP_ANNOT_ID_MAX];
        CHECK(lp_document_add_markup(e, 0, &m, id, sizeof id) == LP_OK);
        CHECK(lp_document_save(e, path.c_str()) == LP_OK);
        lp_document_close(e);
        e = nullptr;
        const std::string enc = readFile(path);
        // Encrypted pages into a plain document: they show the same, saved and opened again.
        CHECK(lp_document_open_memory(ctx, enc.data(), enc.size(), Password("owner"), nullptr, nullptr, &e) == LP_OK);
        CHECK(lp_document_open_memory(ctx, two.data(), two.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
        if (!e || !doc) return;
        const std::vector<uint32_t> want = render(e, 0);
        CHECK(std::any_of(want.begin(), want.end(), [](uint32_t p) { return !white(p); }));  // something shows
        CHECK(lp_document_insert_pages(doc, 2, e, nullptr, 0) == LP_OK);
        CHECK(render(doc, 2) == want);
        const std::string plain = tmp("pages-from-encrypted.pdf");
        writeFile(plain, two);
        CHECK(lp_document_save(doc, plain.c_str()) == LP_OK);
        CHECK(comment(doc, 2) == "Cifrado \xC3\xB1");  // the comment, decrypted
        lp_document_close(doc);
        doc = openFile(ctx, plain);
        CHECK(doc != nullptr);
        if (doc) {
            CHECK(lp_document_repairs(doc, nullptr, 0) == 0);
            CHECK(render(doc, 2) == want);
            CHECK(comment(doc, 2) == "Cifrado \xC3\xB1");
            lp_document_info info;
            lp_document_info_init(&info);
            lp_document_get_info(doc, &info);
            CHECK(!info.encrypted);
        }

        // Plain pages into the encrypted document: encrypted as it is when saved.
        const std::vector<uint32_t> wide = render(doc, 0);
        CHECK(lp_document_insert_pages(e, 0, doc, nullptr, 0) == LP_OK);
        CHECK(render(e, 0) == wide);
        const std::string into = tmp("pages-into-encrypted.pdf");
        writeFile(into, enc);
        CHECK(lp_document_save(e, into.c_str()) == LP_OK);
        lp_document_close(e);
        lp_document_close(doc);
        e = nullptr;
        CHECK(lp_document_open_file(ctx, into.c_str(), nullptr, &e) == LP_ERR_PASSWORD);
        CHECK(lp_document_open_file(ctx, into.c_str(), Password("user"), &e) == LP_OK);
        if (e) {
            CHECK(lp_document_repairs(e, nullptr, 0) == 0);
            CHECK(render(e, 0) == wide);
            CHECK(render(e, 3) == want);
            CHECK(comment(e, 3) == "Cifrado \xC3\xB1");
            lp_document_close(e);
        }
    }
    lp_context_destroy(ctx);
}

TEST_CASE("pages: moved, deleted and copied, with labels, links, outline and undo") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string path = tmp("pages-src.pdf");
    const std::string pdf = fourPages();
    writeFile(path, pdf);
    lp_document* doc = openFile(ctx, path);
    CHECK(doc != nullptr);
    if (!doc) return;
    CHECK(pages(doc) == "a b c d");
    CHECK(labels(doc) == "i ii A-1 A-2");
    CHECK(outline(doc) == std::vector<int>({2, 1}));
    CHECK(links(doc, 3) == std::vector<int>({1, 0}));

    // d moved to the front: into the node of the others, keeping its own rotation.
    const uint64_t gen = lp_document_generation(doc);
    const uint64_t g2 = lp_document_page_generation(doc, 2);
    CHECK(arrange(doc, {3, 0, 1, 2}));
    CHECK(lp_document_generation(doc) > gen);
    CHECK(pages(doc) == "d a b c");
    CHECK(rotation(doc, 0) == 0 && rotation(doc, 1) == 90);
    CHECK(labels(doc) == "A-2 i ii A-1");
    CHECK(outline(doc) == std::vector<int>({3, 2}));
    CHECK(links(doc, 0) == std::vector<int>({2, 1}));
    CHECK(lp_document_page_generation(doc, 2) != g2);
    CHECK(lp_document_undo_count(doc) == 1);

    // Undone and made again.
    int page = -2;
    CHECK(lp_document_undo(doc, &page) == LP_OK);
    CHECK(page == 0);
    CHECK(pages(doc) == "a b c d");
    CHECK(labels(doc) == "i ii A-1 A-2");
    CHECK(rotation(doc, 3) == 0);
    CHECK(lp_document_redo(doc, &page) == LP_OK);
    CHECK(pages(doc) == "d a b c");
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);

    // b deleted: the link and the outline item that led to it lose their target, and so does the open action.
    CHECK(arrange(doc, {0, 2, 3}));
    CHECK(pages(doc) == "a c d");
    CHECK(labels(doc) == "i A-1 A-2");
    CHECK(outline(doc) == std::vector<int>({1, -1}));
    CHECK(links(doc, 2) == std::vector<int>({0}));
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(links(doc, 3) == std::vector<int>({1, 0}));
    CHECK(outline(doc) == std::vector<int>({2, 1}));

    // b copied: the copy has the note and its popup, not the form field.
    CHECK(arrange(doc, {0, 1, 1, 2, 3}));
    CHECK(pages(doc) == "a b b c d");
    CHECK(labels(doc) == "i ii ii A-1 A-2");
    CHECK(annotTypes(doc, 1) == std::vector<std::string>({"Popup", "Text", "Widget"}));
    CHECK(annotTypes(doc, 2) == std::vector<std::string>({"Popup", "Text"}));
    CHECK(rotation(doc, 2) == 90);

    // Saved in place, then opened again: a sound tree that reads the same.
    const size_t before = readFile(path).size();
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    CHECK(readFile(path).compare(0, before, pdf) == 0);
    lp_document_close(doc);
    doc = openFile(ctx, path);
    CHECK(doc != nullptr);
    if (!doc) return;
    CHECK(lp_document_complete_pages(doc) == LP_OK);
    CHECK(lp_document_repairs(doc, nullptr, 0) == 0);
    CHECK(pages(doc) == "a b b c d");
    CHECK(labels(doc) == "i ii ii A-1 A-2");
    CHECK(annotTypes(doc, 2) == std::vector<std::string>({"Popup", "Text"}));
    CHECK(outline(doc) == std::vector<int>({3, 1}));

    // Rotated: by -90 from the inherited 90, and +450 from 0.
    const int both[] = {0, 4};
    CHECK(lp_document_rotate_pages(doc, both, 1, -90) == LP_OK);
    CHECK(lp_document_rotate_pages(doc, both + 1, 1, 450) == LP_OK);
    CHECK(rotation(doc, 0) == 0 && rotation(doc, 4) == 90 && rotation(doc, 1) == 90);
    CHECK(lp_document_rotate_pages(doc, both, 1, 45) == LP_ERR_ARGUMENT);
    CHECK(lp_document_undo(doc, &page) == LP_OK);
    CHECK(page == 4 && rotation(doc, 4) == 0);

    // Errors: nothing changes.
    const int bad[] = {0, 5};
    CHECK(lp_document_arrange_pages(doc, bad, 2) == LP_ERR_ARGUMENT);
    CHECK(lp_document_arrange_pages(doc, bad, 0) == LP_ERR_ARGUMENT);
    CHECK(lp_document_rotate_pages(doc, bad, 2, 90) == LP_ERR_ARGUMENT);
    CHECK(pages(doc) == "a b b c d");
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("pages: extracted to a new file") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    const std::string pdf = fourPages();
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    const std::string out = tmp("pages-extract.pdf");
    const int order[] = {2, 0, 0};
    CHECK(lp_document_extract_pages(doc, order, 3, out.c_str(), 0) == LP_OK);
    CHECK(pages(doc) == "a b c d");  // the document itself stays as it was
    CHECK(!lp_document_is_dirty(doc) && lp_document_undo_count(doc) == 0);
    CHECK(outline(doc) == std::vector<int>({2, 1}));
    lp_document_close(doc);
    const std::string bytes = readFile(out);
    doc = openFile(ctx, out);
    CHECK(doc != nullptr);
    if (!doc) return;
    CHECK(lp_document_complete_pages(doc) == LP_OK);
    CHECK(lp_document_repairs(doc, nullptr, 0) == 0);
    CHECK(pages(doc) == "c a a");
    CHECK(labels(doc) == "A-1 i i");
    CHECK(rotation(doc, 0) == 90);
    CHECK(outline(doc) == std::vector<int>({0, -1}));
    // Pages b and d are not in the file: not their boxes, not d's content.
    CHECK(bytes.find("110 100") == std::string::npos && bytes.find("130 100") == std::string::npos);
    CHECK(bytes.find("0 0 10 10 re f") == std::string::npos);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("pages: a large tree changes in few objects, in any order") {
    // 300 pages, widths 100.. 399, in 3 levels of nodes.
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    std::string kids;
    for (int i = 0; i < 10; ++i) kids += std::to_string(3 + i * 31) + " 0 R ";
    b.add("<< /Type /Pages /Kids [" + kids + "] /Count 300 >>");
    for (int i = 0; i < 10; ++i) {
        const int node = 3 + i * 31;
        std::string k;
        for (int j = 0; j < 30; ++j) k += std::to_string(node + 1 + j) + " 0 R ";
        b.add("<< /Type /Pages /Parent 2 0 R /Kids [" + k + "] /Count 30 >>");
        for (int j = 0; j < 30; ++j)
            b.add("<< /Type /Page /Parent " + std::to_string(node) + " 0 R /MediaBox [0 0 " +
                  std::to_string(100 + i * 30 + j) + " 100] >>");
    }
    const std::string pdf = b.build();
    const std::string path = tmp("pages-large.pdf");
    writeFile(path, pdf);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = openFile(ctx, path);
    CHECK(doc != nullptr);
    if (!doc) return;
    auto widths = [&] {
        std::vector<int> w;
        for (int i = 0, n = pageCount(doc); i < n; ++i) w.push_back(width(doc, i) - 100);
        return w;
    };

    // The first page to the end: its node, the last node, the root and the page itself.
    std::vector<int> order(300);
    std::iota(order.begin(), order.end(), 1);
    order.back() = 0;
    CHECK(arrange(doc, order));
    CHECK(widths() == order);
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    const size_t grown = readFile(path).size() - pdf.size();
    CHECK(grown < 1500);

    // Random arrangements, each checked, undone and made again.
    std::mt19937 rng(7);
    std::vector<int> now = widths();
    for (int round = 0; round < 40; ++round) {
        const int n = int(now.size());
        std::vector<int> next;
        for (int i = 0; i < n; ++i)
            if (rng() % 8) next.push_back(i);              // some deleted
        std::shuffle(next.begin() + int(next.size() / 2), next.end(), rng);  // half the rest moved
        for (int k = 0; k < 3; ++k) next.insert(next.begin() + int(rng() % (next.size() + 1)), int(rng() % n));  // copies
        if (next.empty()) next.push_back(0);
        std::vector<int> expect;
        for (int i : next) expect.push_back(now[size_t(i)]);
        CHECK(arrange(doc, next));
        CHECK(widths() == expect);
        if (round % 5 == 0) {
            CHECK(lp_document_undo(doc, nullptr) == LP_OK);
            CHECK(widths() == now);
            CHECK(lp_document_redo(doc, nullptr) == LP_OK);
            CHECK(widths() == expect);
        }
        now = expect;
        if (now.size() < 50) break;
    }
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    lp_document_close(doc);
    doc = openFile(ctx, path);
    CHECK(doc != nullptr);
    if (doc) {
        CHECK(lp_document_complete_pages(doc) == LP_OK);
        CHECK(lp_document_repairs(doc, nullptr, 0) == 0);
        CHECK(widths() == now);
        lp_document_close(doc);
    }
    lp_context_destroy(ctx);
}

TEST_CASE("pages: trees that cannot be edited, permissions, views") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    // A page listed twice: the tree is not edited.
    {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");
        b.add("<< /Type /Pages /Kids [3 0 R 3 0 R 4 0 R] /Count 3 /MediaBox [0 0 100 100] >>");
        b.add("<< /Type /Page /Parent 2 0 R >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 50 50] >>");
        const std::string pdf = b.build();
        lp_document* doc = nullptr;
        CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
        if (doc) {
            const int order[] = {2, 0};
            CHECK(lp_document_arrange_pages(doc, order, 2) == LP_ERR_UNSUPPORTED);
            CHECK(pageCount(doc) == 3 && width(doc, 2) == 50);
            CHECK(lp_document_undo_count(doc) == 0);
            lp_document_close(doc);
        }
    }
    // A view follows the page count.
    {
        const std::string pdf = fourPages();
        lp_document* doc = nullptr;
        CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
        if (doc) {
            lp_view_options vo;
            lp_view_options_init(&vo);
            vo.threads = 2;
            vo.disk_cache = 0;
            lp_view* view = nullptr;
            CHECK(lp_view_create(doc, &vo, &view) == LP_OK);
            const double rects[] = {0, 0, 100, 100, 0, 110, 100, 100, 0, 220, 100, 100, 0, 330, 100, 100};
            CHECK(lp_view_set_layout(view, rects, 4) == LP_OK);
            lp_viewport vp;
            lp_viewport_init(&vp);
            vp.width = 100;
            vp.height = 440;
            vp.scale = 1;
            CHECK(lp_view_update(view, &vp) == LP_OK);
            CHECK(arrange(doc, {3, 1}));
            CHECK(lp_view_update(view, &vp) == LP_OK);  // the view drops the pages that went
            CHECK(lp_view_set_layout(view, rects, 2) == LP_OK);
            CHECK(lp_view_update(view, &vp) == LP_OK);
            CHECK(arrange(doc, {0, 0, 0, 1, 1, 1}));
            CHECK(lp_view_update(view, &vp) == LP_OK);
            const double six[] = {0, 0, 100, 100, 0, 110, 100, 100, 0, 220, 100, 100,
                                  0, 330, 100, 100, 0, 440, 100, 100, 0, 550, 100, 100};
            CHECK(lp_view_set_layout(view, six, 6) == LP_OK);
            CHECK(lp_view_update(view, &vp) == LP_OK);
            lp_view_destroy(view);
            lp_document_close(doc);
        }
    }
    lp_context_destroy(ctx);
}
