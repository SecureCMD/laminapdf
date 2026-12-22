// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Organising pages through the C API: pages deleted, moved, copied, rotated and extracted, with undo, saves,
// labels, links, the outline and the open action kept consistent.
#include <leyendapdf/leyendapdf.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "check.h"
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

}  // namespace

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
