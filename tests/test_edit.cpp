// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Editing through the C API: ink annotations added, restyled and removed, and incremental saves.
#include <leyendapdf/leyendapdf.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#include "check.h"
#include "fixtures/generated.inc"
#include "pdf_builder.h"
#include "open_options.h"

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

// A 100 x 100 page with one blank page after it.
std::string twoPages(bool compressed) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 /MediaBox [0 0 100 100] >>");
    b.add("<< /Type /Page /Parent 2 0 R >>");
    b.add("<< /Type /Page /Parent 2 0 R >>");
    return compressed ? b.buildCompressed() : b.build();
}

// Page 'index' at one pixel per unit; the pixel at page point (x, y) as RGBA (red in the low byte).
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

bool reddish(uint32_t p) { return (p & 0xff) > 200 && ((p >> 8) & 0xff) < 80 && ((p >> 16) & 0xff) < 80; }
bool bluish(uint32_t p) { return (p & 0xff) < 80 && ((p >> 16) & 0xff) > 200; }
bool white(uint32_t p) { return (p & 0xffffff) == 0xffffff; }

// The annotations of a page: type and /NM.
std::vector<std::pair<std::string, std::string>> annots(lp_document* doc, int index) {
    std::vector<std::pair<std::string, std::string>> out;
    lp_page* page = nullptr;
    if (lp_page_load(doc, index, nullptr, &page) != LP_OK) return out;
    lp_annots* a = nullptr;
    if (lp_page_annots(page, &a) == LP_OK) {
        for (int i = 0; i < lp_annots_count(a); ++i) {
            lp_annot an;
            lp_annot_init(&an);
            if (lp_annots_get(a, i, &an) == LP_OK)
                out.emplace_back(an.type ? an.type : "", an.name ? an.name : "");
        }
        lp_annots_close(a);
    }
    lp_page_close(page);
    return out;
}

const float kLine[] = {20, 50, 50, 50, 80, 50};

}  // namespace

TEST_CASE("edit: ink added, saved in place, restyled and removed") {
    for (bool compressed : {false, true}) {
        const std::string original = twoPages(compressed);
        const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-ink.pdf";
        writeFile(path, original);
        lp_context* ctx = nullptr;
        CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
        lp_document* doc = nullptr;
        CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
        if (!doc) return;
        CHECK(!lp_document_is_dirty(doc));
        CHECK(white(pixelAt(doc, 0, 50, 50)));
        char fp0[65];
        CHECK(lp_document_fingerprint(doc, fp0) == LP_OK);

        lp_ink_style st;
        lp_ink_style_init(&st);
        st.color[0] = 1;
        st.width = 6;
        lp_ink_stroke s{kLine, nullptr, 3};
        char id[LP_ANNOT_ID_MAX];
        const uint64_t g0 = lp_document_generation(doc), pg1 = lp_document_page_generation(doc, 1);
        CHECK(lp_document_add_ink(doc, 0, &s, 1, &st, id, sizeof id) == LP_OK);
        CHECK(std::strncmp(id, "lp-", 3) == 0 && std::strlen(id) == 19);
        CHECK(lp_document_is_dirty(doc));
        CHECK(lp_document_generation(doc) > g0);
        CHECK(lp_document_page_generation(doc, 0) > 0);
        CHECK_EQ(lp_document_page_generation(doc, 1), pg1);
        CHECK(reddish(pixelAt(doc, 0, 50, 50)));
        CHECK(white(pixelAt(doc, 0, 50, 60)));
        CHECK(white(pixelAt(doc, 1, 50, 50)));
        auto list = annots(doc, 0);
        CHECK(list.size() == 1 && list[0].first == "Ink" && list[0].second == id);

        // Saved in place: the old bytes stay, the update is appended.
        CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
        CHECK(!lp_document_is_dirty(doc));
        CHECK(lp_document_file_state(doc) == LP_FILE_UNCHANGED);
        const std::string after = readFile(path);
        CHECK(after.size() > original.size() && after.compare(0, original.size(), original) == 0);
        char fp1[65];
        CHECK(lp_document_fingerprint(doc, fp1) == LP_OK && std::strcmp(fp0, fp1) != 0);
        {
            lp_document* again = nullptr;
            CHECK(lp_document_open_memory(ctx, after.data(), after.size(), nullptr, nullptr, nullptr, &again) == LP_OK);
            char fp2[65];
            CHECK(lp_document_fingerprint(again, fp2) == LP_OK && std::strcmp(fp1, fp2) == 0);
            lp_document_info info;
            lp_document_info_init(&info);
            CHECK(lp_document_get_info(again, &info) == LP_OK && info.repaired == 0);
            CHECK(reddish(pixelAt(again, 0, 50, 50)));
            auto l2 = annots(again, 0);
            CHECK(l2.size() == 1 && l2[0].second == id);
            lp_document_close(again);
        }

        // Restyled: same id, blue now; a second update on top of the first.
        st.color[0] = 0;
        st.color[2] = 1;
        CHECK(lp_document_set_ink_style(doc, 0, id, &st) == LP_OK);
        CHECK(bluish(pixelAt(doc, 0, 50, 50)));
        CHECK(lp_document_set_ink_style(doc, 0, "lp-none", &st) == LP_ERR_ARGUMENT);
        CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
        const std::string after2 = readFile(path);
        CHECK(after2.compare(0, after.size(), after) == 0);

        // Removed, and saved to another file.
        CHECK(lp_document_delete_annot(doc, 0, id) == LP_OK);
        CHECK(white(pixelAt(doc, 0, 50, 50)));
        CHECK(annots(doc, 0).empty());
        const std::string other = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-ink-copy.pdf";
        std::remove(other.c_str());
        CHECK(lp_document_save(doc, other.c_str()) == LP_OK);
        CHECK(readFile(path) == after2);  // the first file is left as it was
        const std::string copy = readFile(other);
        CHECK(copy.compare(0, after2.size(), after2) == 0 && copy.size() > after2.size());
        {
            lp_document* again = nullptr;
            CHECK(lp_document_open_file(ctx, other.c_str(), nullptr, &again) == LP_OK);
            CHECK(white(pixelAt(again, 0, 50, 50)));
            CHECK(annots(again, 0).empty());
            lp_document_close(again);
        }
        // Nothing to save: no bytes written.
        CHECK(lp_document_save(doc, other.c_str()) == LP_OK);
        CHECK(readFile(other) == copy);
        lp_document_close(doc);
        std::remove(path.c_str());
        std::remove(other.c_str());
        lp_context_destroy(ctx);
    }
}

TEST_CASE("edit: pressure, highlighter and several strokes") {
    const std::string pdf = twoPages(false);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    // Black underneath, then a translucent yellow multiplied over it and over white.
    lp_ink_style st;
    lp_ink_style_init(&st);
    st.width = 10;
    const float a[] = {10, 30, 90, 30};
    const float w[] = {4, 16};
    const float b[] = {10, 70, 90, 70};
    lp_ink_stroke two[] = {{a, w, 2}, {b, nullptr, 2}};
    char id[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_ink(doc, 1, two, 2, &st, id, sizeof id) == LP_OK);
    CHECK(pixelAt(doc, 1, 85, 30) == 0xff000000u && pixelAt(doc, 1, 85, 70) == 0xff000000u);
    CHECK(white(pixelAt(doc, 1, 15, 37)));  // thin end of the pressure stroke
    CHECK(pixelAt(doc, 1, 85, 36) == 0xff000000u);  // thick end
    lp_ink_style hl;
    lp_ink_style_init(&hl);
    hl.color[0] = hl.color[1] = 1;
    hl.width = 30;
    hl.opacity = 0.5f;
    hl.blend = LP_INK_MULTIPLY;
    const float c[] = {50, 10, 50, 90};
    lp_ink_stroke v{c, nullptr, 2};
    char id2[8];  // too short: cut
    CHECK(lp_document_add_ink(doc, 1, &v, 1, &hl, id2, sizeof id2) == LP_OK);
    CHECK(std::strlen(id2) == 7);
    CHECK(pixelAt(doc, 1, 50, 30) == 0xff000000u);  // multiply over black stays black
    const uint32_t over = pixelAt(doc, 1, 50, 50);  // half yellow over white
    CHECK((over & 0xff) == 255 && ((over >> 8) & 0xff) == 255 && ((over >> 16) & 0xff) > 100 &&
          ((over >> 16) & 0xff) < 150);
    CHECK(annots(doc, 1).size() == 2);
    // Bad input.
    CHECK(lp_document_add_ink(doc, 2, &v, 1, &hl, nullptr, 0) == LP_ERR_ARGUMENT);
    CHECK(lp_document_add_ink(doc, 0, &v, 0, &hl, nullptr, 0) == LP_ERR_ARGUMENT);
    hl.width = 0;
    CHECK(lp_document_add_ink(doc, 0, &v, 1, &hl, nullptr, 0) == LP_ERR_ARGUMENT);
    const float nan[] = {0, std::numeric_limits<float>::quiet_NaN()};
    lp_ink_stroke bad{nan, nullptr, 1};
    CHECK(lp_document_add_ink(doc, 0, &bad, 1, &st, nullptr, 0) == LP_ERR_ARGUMENT);
    CHECK(lp_document_delete_annot(doc, 0, id) == LP_ERR_ARGUMENT);  // on another page
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("edit: permissions of encrypted documents, damaged files") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_ink_style st;
    lp_ink_style_init(&st);
    lp_ink_stroke s{kLine, nullptr, 3};
    lp_document* doc = nullptr;
    // Encrypted, opened with the user password, and permissions without "modify annotations" but with "fill
    // in forms" (/P -36 in place of -4: revision 6 keys do not depend on /P).
    std::string limited(reinterpret_cast<const char*>(kPdfAes256), sizeof kPdfAes256);
    const size_t at = limited.find("/P -4 ");
    CHECK(at != std::string::npos);
    limited.replace(at, 6, "/P -36");
    CHECK(lp_document_open_memory(ctx, limited.data(), limited.size(), Password("user"), nullptr, nullptr, &doc) == LP_OK);
    CHECK(lp_document_add_ink(doc, 0, &s, 1, &st, nullptr, 0) == LP_ERR_READ_ONLY);
    CHECK(lp_document_set_field(doc, "any", "x") == LP_ERR_ARGUMENT);  // allowed, but there is no form
    lp_document_close(doc);
    // The owner password lifts them.
    CHECK(lp_document_open_memory(ctx, limited.data(), limited.size(), Password("owner"), nullptr, nullptr, &doc) == LP_OK);
    CHECK(lp_document_add_ink(doc, 0, &s, 1, &st, nullptr, 0) == LP_OK);
    lp_document_close(doc);
    // Broken cross-reference data: repaired on open, so edited but not appended to (saved as a copy).
    std::string pdf = twoPages(false);
    pdf.replace(pdf.find("startxref") + 10, 1, "9");
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    CHECK(lp_document_add_ink(doc, 0, &s, 1, &st, nullptr, 0) == LP_OK);
    const std::string out = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-damaged.pdf";
    CHECK(lp_document_save(doc, out.c_str()) == LP_ERR_READ_ONLY);
    CHECK(lp_document_is_dirty(doc));
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

#ifndef _WIN32
TEST_CASE("edit: saved through a descriptor") {
    const std::string original = twoPages(true);
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-fd.pdf";
    writeFile(path, original);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const int fd = open(path.c_str(), O_RDWR);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_fd(ctx, fd, nullptr, &doc) == LP_OK);
    lp_ink_style st;
    lp_ink_style_init(&st);
    st.color[0] = 1;
    st.width = 6;
    lp_ink_stroke s{kLine, nullptr, 3};
    CHECK(lp_document_add_ink(doc, 0, &s, 1, &st, nullptr, 0) == LP_OK);
    CHECK(lp_document_save_fd(doc, fd, LP_SAVE_APPEND) == LP_OK);
    const std::string after = readFile(path);
    CHECK(after.compare(0, original.size(), original) == 0 && after.size() > original.size());
    // The file no longer ends where the document does: refused.
    CHECK(lp_document_add_ink(doc, 1, &s, 1, &st, nullptr, 0) == LP_OK);
    writeFile(path, original);
    CHECK(lp_document_save_fd(doc, fd, LP_SAVE_APPEND) == LP_ERR_IO);
    // Written whole instead.
    CHECK(lp_document_save_fd(doc, fd, 0) == LP_OK);
    const std::string whole = readFile(path);
    CHECK(whole.compare(0, after.size(), after) == 0);
    lp_document* again = nullptr;
    CHECK(lp_document_open_memory(ctx, whole.data(), whole.size(), nullptr, nullptr, nullptr, &again) == LP_OK);
    CHECK(reddish(pixelAt(again, 0, 50, 50)) && reddish(pixelAt(again, 1, 50, 50)));
    lp_document_close(again);
    lp_document_close(doc);
    close(fd);
    std::remove(path.c_str());
    lp_context_destroy(ctx);
}
#endif

namespace {

// A blank 200 x 200 page.
std::string squarePage() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 200 200] >>");
    b.add("<< /Type /Page /Parent 2 0 R >>");
    return b.build();
}

// Page 0 at one pixel per unit, 200 x 200, RGBA (red in the low byte); px(x, y) at page point (x, y).
struct Shot {
    std::vector<uint32_t> px = std::vector<uint32_t>(200 * 200, 0);
    explicit Shot(lp_document* doc) {
        lp_page* page = nullptr;
        if (lp_page_load(doc, 0, nullptr, &page) != LP_OK) return;
        lp_bitmap b{px.data(), 200, 200, 800, LP_RGBA8};
        lp_render_params rp;
        lp_render_params_init(&rp);
        const double m[6] = {1, 0, 0, -1, 0, 200};
        std::memcpy(rp.matrix, m, sizeof m);
        lp_page_render(page, &rp, &b);
        lp_page_close(page);
    }
    uint32_t at(int x, int y) const { return px[size_t(199 - y) * 200 + size_t(x)]; }
    int r(int x, int y) const { return int(at(x, y) & 0xff); }
    int g(int x, int y) const { return int((at(x, y) >> 8) & 0xff); }
    int b(int x, int y) const { return int((at(x, y) >> 16) & 0xff); }
    // Pixels in [x0, x1) x [y0, y1) darker than 100 in every channel.
    int dark(int x0, int y0, int x1, int y1) const {
        int n = 0;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) n += r(x, y) < 100 && g(x, y) < 100 && b(x, y) < 100;
        return n;
    }
    // Pixels in [x0, x1) x [y0, y1) that are not white.
    int marked(int x0, int y0, int x1, int y1) const {
        int n = 0;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) n += (at(x, y) & 0xffffff) != 0xffffff;
        return n;
    }
};

lp_quad box(double x0, double y0, double x1, double y1) { return {x0, y0, x1, y0, x1, y1, x0, y1}; }

struct AnnotInfo {
    std::string type, name, contents, author;
    std::vector<lp_quad> quads;
};

std::vector<AnnotInfo> annotInfos(lp_document* doc) {
    std::vector<AnnotInfo> out;
    lp_page* page = nullptr;
    if (lp_page_load(doc, 0, nullptr, &page) != LP_OK) return out;
    lp_annots* a = nullptr;
    if (lp_page_annots(page, &a) == LP_OK) {
        for (int i = 0; i < lp_annots_count(a); ++i) {
            lp_annot an;
            lp_annot_init(&an);
            if (lp_annots_get(a, i, &an) != LP_OK) continue;
            AnnotInfo x{an.type, an.name, an.contents, an.author, {}};
            x.quads.resize(size_t(std::max(0, an.quad_count)));
            if (!x.quads.empty()) lp_annots_quads(a, i, x.quads.data(), int(x.quads.size()));
            out.push_back(std::move(x));
        }
        lp_annots_close(a);
    }
    lp_page_close(page);
    return out;
}

void checkMarks(const Shot& s) {
    // Highlight: yellow over white.
    CHECK(s.r(50, 186) > 200 && s.g(50, 186) > 180 && s.b(50, 186) < 120);
    // Strike-out through the middle, nothing above it.
    bool struck = false;
    for (int y = 183; y <= 187; ++y) struck = struck || (s.r(150, y) > 200 && s.g(150, y) < 170);
    CHECK(struck);
    CHECK(s.marked(110, 189, 190, 192) == 0);
    // Underline near the bottom.
    CHECK(s.b(50, 161) > 150 && s.r(50, 161) < 100);
    CHECK(s.marked(10, 165, 90, 172) == 0);
    // Squiggly: marks in the bottom rows only.
    CHECK(s.marked(110, 160, 190, 164) > 40);
    CHECK(s.marked(110, 166, 190, 172) == 0);
    // Note: a yellow bubble.
    CHECK(s.r(28, 146) > 200 && s.g(28, 146) > 180 && s.b(28, 146) < 120);
    // Free text: light blue ground, dark letters at the top left.
    CHECK(s.b(180, 115) > 230 && s.r(180, 115) > 200 && s.r(180, 115) < 240);
    CHECK(s.dark(52, 134, 120, 149) > 30);
    CHECK(s.dark(52, 118, 180, 132) > 30);  // wrapped to a second line
    // Line with a closed arrow.
    CHECK(s.r(50, 100) > 150 && s.g(50, 100) < 100);
    CHECK(s.marked(80, 92, 92, 108) > 20);
    // Square filled green, bordered red.
    CHECK(s.g(150, 85) > 150 && s.r(150, 85) < 80);
    CHECK(s.r(111, 85) > 150 && s.g(111, 85) < 100);
    // Circle outline, empty inside.
    CHECK(s.r(35, 41) > 150 && s.g(35, 41) < 100);
    CHECK(s.marked(30, 60, 40, 70) == 0);
    // Polygon filled blue.
    CHECK(s.b(85, 48) > 150 && s.r(85, 48) < 80);
    // Polyline through (130, 50).
    CHECK(s.marked(128, 48, 133, 53) > 3);
    // Stamp: red letters inside its border.
    CHECK(s.marked(120, 12, 180, 28) > 40);
}

}  // namespace

TEST_CASE("edit: markup annotations of every kind, drawn, read, changed and saved") {
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-markup.pdf";
    writeFile(path, squarePage());
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    co.system_fonts = 0;  // the same output on every machine
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;
    CHECK(Shot(doc).marked(0, 0, 200, 200) == 0);

    std::vector<std::string> ids;
    auto add = [&](lp_markup& m) {
        char id[LP_ANNOT_ID_MAX] = {0};
        CHECK(lp_document_add_markup(doc, 0, &m, id, sizeof id) == LP_OK);
        ids.push_back(id);
    };
    lp_markup m;
    lp_quad q[1];

    lp_markup_init(&m, LP_MARKUP_HIGHLIGHT);
    q[0] = box(10, 180, 90, 192);
    m.quads = q, m.quad_count = 1;
    m.contents = "Nota: \xC3\xB1" "and\xC3\xBA \xE2\x9C\x93";
    m.author = "Ana";
    add(m);
    lp_markup_init(&m, LP_MARKUP_STRIKEOUT);
    q[0] = box(110, 180, 190, 192);
    m.quads = q, m.quad_count = 1;
    add(m);
    lp_markup_init(&m, LP_MARKUP_UNDERLINE);
    q[0] = box(10, 160, 90, 172);
    m.quads = q, m.quad_count = 1;
    add(m);
    lp_markup_init(&m, LP_MARKUP_SQUIGGLY);
    q[0] = box(110, 160, 190, 172);
    m.quads = q, m.quad_count = 1;
    add(m);
    lp_markup_init(&m, LP_MARKUP_NOTE);
    const float notePt[2] = {10, 150};
    m.points = notePt, m.point_count = 1;
    m.contents = "Revisar";
    add(m);
    lp_markup_init(&m, LP_MARKUP_FREE_TEXT);
    m.x0 = 50, m.y0 = 110, m.x1 = 190, m.y1 = 150;
    m.text = "Hola, mundo: texto libre que ocupa varias lineas";
    m.has_fill = 1;
    m.fill[0] = 0.85f, m.fill[1] = 0.9f, m.fill[2] = 1;
    add(m);
    lp_markup_init(&m, LP_MARKUP_LINE);
    const float line[4] = {10, 100, 90, 100};
    m.points = line, m.point_count = 2;
    m.width = 2;
    m.line_end = LP_LINE_END_CLOSED_ARROW;
    add(m);
    lp_markup_init(&m, LP_MARKUP_SQUARE);
    m.x0 = 110, m.y0 = 70, m.x1 = 190, m.y1 = 100;
    m.width = 2;
    m.has_fill = 1;
    m.fill[0] = 0, m.fill[1] = 0.8f, m.fill[2] = 0;
    add(m);
    lp_markup_init(&m, LP_MARKUP_CIRCLE);
    m.x0 = 10, m.y0 = 40, m.x1 = 60, m.y1 = 90;
    m.width = 2;
    add(m);
    lp_markup_init(&m, LP_MARKUP_POLYGON);
    const float tri[6] = {70, 40, 100, 40, 85, 65};
    m.points = tri, m.point_count = 3;
    m.has_fill = 1;
    m.fill[0] = 0, m.fill[1] = 0, m.fill[2] = 1;
    add(m);
    lp_markup_init(&m, LP_MARKUP_POLYLINE);
    const float zig[6] = {110, 40, 150, 60, 190, 40};
    m.points = zig, m.point_count = 3;
    m.width = 2;
    add(m);
    lp_markup_init(&m, LP_MARKUP_STAMP);
    m.x0 = 110, m.y0 = 5, m.x1 = 190, m.y1 = 35;
    add(m);
    checkMarks(Shot(doc));

    auto infos = annotInfos(doc);
    CHECK_EQ(infos.size(), size_t(12));
    static const char* const kTypes[] = {"Highlight", "StrikeOut", "Underline", "Squiggly", "Text",   "FreeText",
                                         "Line",      "Square",    "Circle",    "Polygon",  "PolyLine", "Stamp"};
    for (size_t i = 0; i < infos.size() && i < 12; ++i) {
        CHECK(infos[i].type == kTypes[i]);
        CHECK(infos[i].name == ids[i]);
    }
    if (infos.size() == 12) {
        CHECK(infos[0].contents == "Nota: \xC3\xB1" "and\xC3\xBA \xE2\x9C\x93");
        CHECK(infos[0].author == "Ana");
        CHECK(infos[0].quads.size() == 1 && std::abs(infos[0].quads[0].x0 - 10) < 0.01 &&
              std::abs(infos[0].quads[0].y0 - 180) < 0.01 && std::abs(infos[0].quads[0].x2 - 90) < 0.01 &&
              std::abs(infos[0].quads[0].y2 - 192) < 0.01);
        CHECK(infos[4].contents == "Revisar");
        CHECK(infos[5].contents == "Hola, mundo: texto libre que ocupa varias lineas");
    }

    // Wrong uses.
    lp_markup_init(&m, LP_MARKUP_HIGHLIGHT);
    char id[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_markup(doc, 0, &m, id, sizeof id) == LP_ERR_ARGUMENT);  // no quads
    lp_markup_init(&m, 99);
    CHECK(lp_document_add_markup(doc, 0, &m, id, sizeof id) == LP_ERR_ARGUMENT);
    lp_markup_init(&m, LP_MARKUP_CIRCLE);
    m.x0 = 10, m.y0 = 40, m.x1 = 60, m.y1 = 90;
    CHECK(lp_document_set_markup(doc, 0, ids[7].c_str(), &m) == LP_ERR_ARGUMENT);  // the square is no circle

    // Saved and opened again: the same marks and data.
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    {
        lp_document* again = nullptr;
        CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &again) == LP_OK);
        if (again) {
            checkMarks(Shot(again));
            auto l2 = annotInfos(again);
            CHECK(l2.size() == 12 && l2[0].contents == infos[0].contents && l2[0].quads.size() == 1);
            lp_document_close(again);
        }
    }

    // Changed: the square loses its fill; the free text and a comment get new text.
    lp_markup_init(&m, LP_MARKUP_SQUARE);
    m.x0 = 110, m.y0 = 70, m.x1 = 190, m.y1 = 100;
    m.width = 2;
    CHECK(lp_document_set_markup(doc, 0, ids[7].c_str(), &m) == LP_OK);
    CHECK(lp_document_set_annot_contents(doc, 0, ids[5].c_str(), "Adi\xC3\xB3s") == LP_OK);
    CHECK(lp_document_set_annot_contents(doc, 0, ids[0].c_str(), "") == LP_OK);
    CHECK(lp_document_set_annot_contents(doc, 0, "lp-none", "x") == LP_ERR_ARGUMENT);
    const Shot s2(doc);
    CHECK(s2.marked(140, 80, 160, 90) == 0);
    CHECK(s2.r(111, 85) > 150);
    CHECK(s2.dark(52, 134, 120, 149) > 10);  // "Adiós", on one line
    CHECK_EQ(s2.dark(52, 112, 188, 132), 0);
    infos = annotInfos(doc);
    CHECK(infos.size() == 12 && infos[7].name == ids[7] && infos[5].contents == "Adi\xC3\xB3s" &&
          infos[0].contents.empty());
    lp_document_close(doc);
    std::remove(path.c_str());
    lp_context_destroy(ctx);
}

namespace {

// A page with a text field, check boxes, a radio group, a combo box, a list, a signature, a short text field and
// two fields of one name.
std::string formPage() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R 6 0 R 7 0 R 10 0 R 11 0 R 12 0 R 13 0 R 14 0 R "
          "19 0 R 20 0 R] /DR << /Font << /Helv 4 0 R >> >> /DA (/Helv 0 Tf 0 g) >> >>");             // 1
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 200 200] >>");                                 // 2
    b.add("<< /Type /Page /Parent 2 0 R "
          "/Annots [5 0 R 6 0 R 8 0 R 9 0 R 10 0 R 11 0 R 12 0 R 13 0 R 14 0 R 19 0 R 20 0 R] >>");          // 3
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>");                 // 4
    b.add("<< /Type /Annot /Subtype /Widget /FT /Tx /T (name) /Rect [10 160 190 190] /P 3 0 R >>");             // 5
    b.add("<< /Type /Annot /Subtype /Widget /FT /Btn /T (agree) /Rect [10 120 30 140] /AS /Off "
          "/AP << /N << /Yes 15 0 R /Off 16 0 R >> >> >>");                                                      // 6
    b.add("<< /FT /Btn /Ff 49152 /T (color) /Kids [8 0 R 9 0 R] >>");                                           // 7
    b.add("<< /Type /Annot /Subtype /Widget /Parent 7 0 R /Rect [50 120 70 140] /AS /Off "
          "/AP << /N << /Red 17 0 R /Off 16 0 R >> >> >>");                                                      // 8
    b.add("<< /Type /Annot /Subtype /Widget /Parent 7 0 R /Rect [80 120 100 140] /AS /Off "
          "/AP << /N << /Blue 18 0 R /Off 16 0 R >> >> >>");                                                     // 9
    b.add("<< /Type /Annot /Subtype /Widget /FT /Ch /Ff 131072 /T (size) "
          "/Opt [[(s) (Small)] [(m) (Medium)] [(l) (Large)]] /Rect [10 80 100 100] >>");                         // 10
    b.add("<< /Type /Annot /Subtype /Widget /FT /Ch /Ff 2097152 /T (tags) /Opt [(a) (b) (c)] "
          "/Rect [110 40 190 100] /DA (/Helv 12 Tf 0 g) >>");                                                   // 11
    b.add("<< /Type /Annot /Subtype /Widget /FT /Sig /T (sig) /Rect [0 0 0 0] >>");                             // 12
    b.add("<< /Type /Annot /Subtype /Widget /FT /Btn /T (bare) /Rect [110 120 130 140] "
          "/MK << /BC [0 0 0] >> >>");                                                                         // 13
    b.add("<< /Type /Annot /Subtype /Widget /FT /Tx /T (code) /MaxLen 3 /Rect [10 40 100 70] >>");              // 14
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 20 20]", "0 1 0 rg 0 0 20 20 re f"));             // 15
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 20 20]", ""));                                     // 16
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 20 20]", "1 0 0 rg 0 0 20 20 re f"));             // 17
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 20 20]", "0 0 1 rg 0 0 20 20 re f"));             // 18
    b.add("<< /Type /Annot /Subtype /Widget /FT /Tx /T (dup) /Rect [110 5 150 30] >>");                         // 19
    b.add("<< /Type /Annot /Subtype /Widget /FT /Tx /T (dup) /Rect [150 5 190 30] >>");                         // 20
    return b.build();
}

// A field's values by name; empty when it has none or is not there.
std::vector<std::string> fieldValues(lp_document* doc, const char* name) {
    std::vector<std::string> out;
    lp_form* f = nullptr;
    if (lp_document_form(doc, &f) != LP_OK) return out;
    for (int i = 0; i < lp_form_count(f); ++i) {
        lp_field x;
        lp_field_init(&x);
        if (lp_form_get(f, i, &x) != LP_OK || std::string(x.name) != name) continue;
        for (int k = 0; k < x.value_count; ++k) out.emplace_back(lp_form_value(f, i, k));
    }
    lp_form_close(f);
    return out;
}

using Values = std::vector<std::string>;

// The form page before any value is set: blank, except the fields drawn without appearances of their own,
// the list (its options) and the bare check box (its border).
bool unfilledForm(lp_document* doc) {
    const Shot s(doc);
    const int list = s.marked(110, 40, 190, 100), bare = s.marked(110, 120, 130, 140);
    return list > 0 && bare > 0 && s.marked(0, 0, 200, 200) == list + bare;
}

}  // namespace

TEST_CASE("edit: form fields filled, drawn and saved") {
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-form.pdf";
    writeFile(path, formPage());
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    co.system_fonts = 0;  // the same output on every machine
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;
    CHECK(unfilledForm(doc));

    // Text: the value and its appearance.
    CHECK(lp_document_set_field(doc, "name", "Hola \xC3\x91u (1)") == LP_OK);
    CHECK(lp_document_is_dirty(doc));
    CHECK(fieldValues(doc, "name") == Values{"Hola \xC3\x91u (1)"});
    CHECK(Shot(doc).dark(10, 160, 190, 190) > 30);
    CHECK(lp_document_set_field(doc, "code", "ABCDE") == LP_OK);
    CHECK(fieldValues(doc, "code") == Values{"ABC"});

    // A check box with its own appearances; one without any, drawn for it.
    CHECK(lp_document_set_field(doc, "agree", "Yes") == LP_OK);
    CHECK(fieldValues(doc, "agree") == Values{"Yes"});
    {
        Shot s(doc);
        CHECK(s.g(20, 130) > 200);
        CHECK(s.r(20, 130) < 80);
    }
    CHECK(lp_document_set_field(doc, "agree", "Maybe") == LP_ERR_ARGUMENT);
    CHECK(lp_document_set_field(doc, "agree", "Off") == LP_OK);
    CHECK(fieldValues(doc, "agree") == Values{"Off"});
    CHECK(Shot(doc).marked(10, 120, 30, 140) == 0);
    CHECK(lp_document_set_field(doc, "bare", "Yes") == LP_OK);
    const int checked = Shot(doc).dark(110, 120, 130, 140);
    CHECK(lp_document_set_field(doc, "bare", nullptr) == LP_OK);
    const int unchecked = Shot(doc).dark(110, 120, 130, 140);
    CHECK(unchecked > 0);  // the border
    CHECK(checked > unchecked + 20);

    // A radio group: one button on.
    CHECK(lp_document_set_field(doc, "color", "Blue") == LP_OK);
    CHECK(fieldValues(doc, "color") == Values{"Blue"});
    {
        Shot s(doc);
        CHECK(s.b(90, 130) > 200);
        CHECK(s.r(90, 130) < 80);
        CHECK(s.marked(50, 120, 70, 140) == 0);
    }
    CHECK(lp_document_set_field(doc, "color", "Red") == LP_OK);
    {
        Shot s(doc);
        CHECK(s.r(60, 130) > 200);
        CHECK(s.marked(80, 120, 100, 140) == 0);
    }

    // Choices: by display text or export value; a list with several.
    CHECK(lp_document_set_field(doc, "size", "Medium") == LP_OK);
    CHECK(fieldValues(doc, "size") == Values{"m"});
    CHECK(Shot(doc).dark(10, 80, 100, 100) > 20);
    CHECK(lp_document_set_field(doc, "size", "XL") == LP_ERR_ARGUMENT);
    const char* two[] = {"a", "c"};
    CHECK(lp_document_set_field_values(doc, "tags", two, 2) == LP_OK);
    CHECK((fieldValues(doc, "tags") == Values{"a", "c"}));
    {
        Shot s(doc);
        CHECK(s.b(185, 92) > s.r(185, 92) + 30);  // the first and third rows selected
        CHECK(white(s.at(185, 78)));
        CHECK(s.b(185, 64) > s.r(185, 64) + 30);
    }
    CHECK(lp_document_set_field_values(doc, "size", two, 2) == LP_ERR_ARGUMENT);
    CHECK(lp_document_set_field_values(doc, "tags", nullptr, 0) == LP_OK);
    CHECK(fieldValues(doc, "tags").empty());
    CHECK(lp_document_set_field_values(doc, "tags", two, 2) == LP_OK);

    // Two fields of one name: both.
    CHECK(lp_document_set_field(doc, "dup", "Z") == LP_OK);
    CHECK((fieldValues(doc, "dup") == Values{"Z", "Z"}));
    {
        Shot s(doc);
        CHECK(s.dark(110, 5, 150, 30) > 10);
        CHECK(s.dark(150, 5, 190, 30) > 10);
    }

    // What cannot be set.
    CHECK(lp_document_set_field(doc, "sig", "x") == LP_ERR_UNSUPPORTED);
    CHECK(lp_document_set_field(doc, "nobody", "x") == LP_ERR_ARGUMENT);
    CHECK(lp_document_set_field(nullptr, "name", "x") == LP_ERR_ARGUMENT);
    CHECK(lp_document_set_field(doc, nullptr, "x") == LP_ERR_ARGUMENT);
    const char* withNull[] = {"a", nullptr};
    CHECK(lp_document_set_field_values(doc, "tags", withNull, 2) == LP_ERR_ARGUMENT);

    // Saved and opened again.
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    lp_document_close(doc);
    doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (doc) {
        CHECK(fieldValues(doc, "name") == Values{"Hola \xC3\x91u (1)"});
        CHECK(fieldValues(doc, "color") == Values{"Red"});
        CHECK(fieldValues(doc, "size") == Values{"m"});
        CHECK((fieldValues(doc, "tags") == Values{"a", "c"}));
        Shot s(doc);
        CHECK(s.dark(10, 160, 190, 190) > 30);
        CHECK(s.r(60, 130) > 200);
        lp_document_close(doc);
    }
    lp_context_destroy(ctx);
}

TEST_CASE("edit: undo and redo of annotations and form fields, before and after saving") {
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-undo.pdf";
    const std::string original = twoPages(false);
    writeFile(path, original);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;
    int page = 7;
    CHECK(lp_document_undo(doc, &page) == LP_ERR_ARGUMENT);
    CHECK(page == -1);
    CHECK(lp_document_redo(doc, nullptr) == LP_ERR_ARGUMENT);
    CHECK(lp_document_undo(nullptr, nullptr) == LP_ERR_ARGUMENT);
    CHECK(lp_document_undo_count(nullptr) == 0);

    // Ink on page 1: taken back, made again.
    lp_ink_style st;
    lp_ink_style_init(&st);
    st.color[0] = 1;
    st.width = 6;
    lp_ink_stroke s{kLine, nullptr, 3};
    char id[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_ink(doc, 1, &s, 1, &st, id, sizeof id) == LP_OK);
    CHECK(reddish(pixelAt(doc, 1, 50, 50)));
    CHECK(lp_document_undo_count(doc) == 1);
    const uint64_t g = lp_document_page_generation(doc, 1);
    CHECK(lp_document_undo(doc, &page) == LP_OK);
    CHECK(page == 1);
    CHECK(lp_document_page_generation(doc, 1) > g);
    CHECK(white(pixelAt(doc, 1, 50, 50)));
    CHECK(annots(doc, 1).empty());
    CHECK(!lp_document_is_dirty(doc));  // back as opened
    CHECK(lp_document_undo_count(doc) == 0);
    CHECK(lp_document_redo_count(doc) == 1);
    CHECK(lp_document_redo(doc, &page) == LP_OK);
    CHECK(page == 1);
    CHECK(reddish(pixelAt(doc, 1, 50, 50)));
    CHECK(annots(doc, 1).size() == 1);
    CHECK(lp_document_is_dirty(doc));

    // Restyled, then restyle taken back: red again; a failed edit leaves no step.
    lp_ink_style blue;
    lp_ink_style_init(&blue);
    blue.color[2] = 1;
    blue.width = 6;
    CHECK(lp_document_set_ink_style(doc, 1, id, &blue) == LP_OK);
    CHECK(bluish(pixelAt(doc, 1, 50, 50)));
    CHECK(lp_document_set_ink_style(doc, 1, "lp-nobody", &blue) == LP_ERR_ARGUMENT);
    CHECK(lp_document_undo_count(doc) == 2);
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(reddish(pixelAt(doc, 1, 50, 50)));

    // Saved; then the ink taken back: gone from the next save.
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    CHECK(!lp_document_is_dirty(doc));
    CHECK(lp_document_undo_count(doc) == 1);
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(lp_document_is_dirty(doc));
    CHECK(white(pixelAt(doc, 1, 50, 50)));
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    lp_document_close(doc);
    doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;
    CHECK(annots(doc, 1).empty());
    CHECK(white(pixelAt(doc, 1, 50, 50)));
    // Made again (a step kept by this document only: none after reopening).
    CHECK(lp_document_redo_count(doc) == 0);
    lp_document_close(doc);

    // Again with the history in one session: ink saved, taken back, saved, made again, saved.
    writeFile(path, original);
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;
    CHECK(lp_document_add_ink(doc, 0, &s, 1, &st, id, sizeof id) == LP_OK);
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    CHECK(lp_document_redo(doc, nullptr) == LP_OK);
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    // A new edit drops what could be made again.
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(lp_document_redo_count(doc) == 1);
    CHECK(lp_document_add_ink(doc, 1, &s, 1, &st, id, sizeof id) == LP_OK);
    CHECK(lp_document_redo_count(doc) == 0);
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    lp_document_close(doc);
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;
    CHECK(annots(doc, 0).empty());
    CHECK(annots(doc, 1).size() == 1);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("edit: undo of markup and form values") {
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-undo-form.pdf";
    writeFile(path, formPage());
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    co.system_fonts = 0;  // the same output on every machine
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;
    CHECK(lp_document_set_field(doc, "name", "first") == LP_OK);
    CHECK(lp_document_set_field(doc, "name", "second") == LP_OK);
    CHECK(lp_document_set_field(doc, "color", "Blue") == LP_OK);
    CHECK(lp_document_set_field(doc, "size", "XL") == LP_ERR_ARGUMENT);
    CHECK(lp_document_undo_count(doc) == 3);
    int page = -1;
    CHECK(lp_document_undo(doc, &page) == LP_OK);
    CHECK(page == 0);
    CHECK(fieldValues(doc, "color").empty());
    CHECK(Shot(doc).marked(80, 120, 100, 140) == 0);
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(fieldValues(doc, "name") == Values{"first"});
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(fieldValues(doc, "name").empty());
    CHECK(unfilledForm(doc));
    CHECK(!lp_document_is_dirty(doc));
    CHECK(lp_document_redo(doc, nullptr) == LP_OK);
    CHECK(lp_document_redo(doc, nullptr) == LP_OK);
    CHECK(fieldValues(doc, "name") == Values{"second"});

    lp_markup m;
    lp_markup_init(&m, LP_MARKUP_SQUARE);
    m.x0 = 20, m.y0 = 20, m.x1 = 60, m.y1 = 60;
    char id[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_markup(doc, 0, &m, id, sizeof id) == LP_OK);
    m.color[0] = 0, m.color[2] = 1;
    CHECK(lp_document_set_markup(doc, 0, id, &m) == LP_OK);
    CHECK(lp_document_set_annot_contents(doc, 0, id, "note") == LP_OK);
    CHECK(Shot(doc).b(20, 40) > 200);
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);  // the comment
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);  // the colour
    CHECK(Shot(doc).r(20, 40) > 200);
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);  // the square
    CHECK(Shot(doc).marked(15, 15, 65, 65) == 0);
    CHECK(lp_document_delete_annot(doc, 0, id) == LP_ERR_ARGUMENT);
    CHECK(lp_document_redo_count(doc) == 3);
    for (int i = 0; i < 3; ++i) CHECK(lp_document_redo(doc, nullptr) == LP_OK);
    CHECK(Shot(doc).b(20, 40) > 200);
    CHECK(lp_document_delete_annot(doc, 0, id) == LP_OK);
    CHECK(Shot(doc).marked(15, 15, 65, 65) == 0);
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);  // the deletion
    CHECK(Shot(doc).b(20, 40) > 200);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("edit: encrypted documents edited and saved encrypted, every method") {
    struct F {
        const unsigned char* data;
        size_t size;
        const char* name;
    } files[] = {
        {kPdfRc4_40, sizeof kPdfRc4_40, "RC4 40"},
        {kPdfRc4_128, sizeof kPdfRc4_128, "RC4 128"},
        {kPdfAes128, sizeof kPdfAes128, "AES 128"},
        {kPdfAes256, sizeof kPdfAes256, "AES 256"},
    };
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    for (const F& f : files)
        for (const char* pw : {"user", "owner"}) {
            const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-encrypted.pdf";
            writeFile(path, std::string(reinterpret_cast<const char*>(f.data), f.size));
            lp_document* doc = nullptr;
            CHECK(lp_document_open_file(ctx, path.c_str(), Password(pw), &doc) == LP_OK);
            if (!doc) continue;
            lp_page_box box;
            lp_page_box_init(&box);
            CHECK(lp_document_page_box(doc, 0, &box) == LP_OK);
            // A filled square in the middle of the page, with a comment (an encrypted string and stream).
            lp_markup m;
            lp_markup_init(&m, LP_MARKUP_SQUARE);
            const double cx = (box.x0 + box.x1) / 2, cy = (box.y0 + box.y1) / 2;
            m.x0 = cx - 20, m.y0 = cy - 20, m.x1 = cx + 20, m.y1 = cy + 20;
            m.has_fill = 1;
            m.fill[0] = 1, m.fill[1] = 0, m.fill[2] = 0;
            m.contents = "Cifrado \xC3\xB1 (ok)";
            char id[LP_ANNOT_ID_MAX];
            CHECK(lp_document_add_markup(doc, 0, &m, id, sizeof id) == LP_OK);
            CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
            lp_document_close(doc);
            doc = nullptr;
            // Still encrypted: no password, no document.
            CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_ERR_PASSWORD);
            CHECK(lp_document_open_file(ctx, path.c_str(), Password("user"), &doc) == LP_OK);
            if (!doc) continue;
            lp_document_info info;
            lp_document_info_init(&info);
            CHECK(lp_document_get_info(doc, &info) == LP_OK);
            CHECK(info.encrypted);
            const std::vector<AnnotInfo> a = annotInfos(doc);
            CHECK(a.size() == 1);
            if (a.size() == 1) {
                CHECK(a[0].type == "Square");
                CHECK(a[0].contents == "Cifrado \xC3\xB1 (ok)");
            }
            // The appearance stream decrypts: the square is drawn red.
            lp_page* page = nullptr;
            CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
            if (page) {
                std::vector<uint32_t> px(1);
                lp_bitmap b{px.data(), 1, 1, 4, LP_RGBA8};
                lp_render_params rp;
                lp_render_params_init(&rp);
                const double mt[6] = {1, 0, 0, -1, -cx, cy + 1};
                std::memcpy(rp.matrix, mt, sizeof mt);
                CHECK(lp_page_render(page, &rp, &b) == LP_OK);
                CHECK(reddish(px[0]));
                lp_page_close(page);
            }
            // And edited again: a second save over the first.
            CHECK(lp_document_set_annot_contents(doc, 0, id, "again") == LP_OK);
            CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
            lp_document_close(doc);
            CHECK(lp_document_open_file(ctx, path.c_str(), Password("owner"), &doc) == LP_OK);
            if (doc) {
                const std::vector<AnnotInfo> b = annotInfos(doc);
                CHECK(b.size() == 1 && b[0].contents == "again");
                lp_document_close(doc);
            }
        }
    lp_context_destroy(ctx);
}

namespace {

std::string pageText(lp_document* doc, int index) {
    lp_page* page = nullptr;
    if (lp_page_load(doc, index, nullptr, &page) != LP_OK) return "<no page>";
    lp_text* t = nullptr;
    std::string s;
    if (lp_page_text(page, &t) == LP_OK) {
        const size_t n = lp_text_utf8(t, 0, lp_text_count(t), nullptr, 0);
        s.resize(n + 1);
        lp_text_utf8(t, 0, lp_text_count(t), s.data(), s.size());
        s.resize(n);
        lp_text_close(t);
    }
    lp_page_close(page);
    return s;
}

size_t count(const std::string& s, const std::string& what) {
    size_t n = 0;
    for (size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + 1)) ++n;
    return n;
}

}  // namespace

TEST_CASE("edit: a copy written anew, from damaged, updated and encrypted documents") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-copy-src.pdf";
    const std::string copy = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-copy.pdf";
    lp_ink_style st;
    lp_ink_style_init(&st);
    st.color[0] = 1;
    st.width = 6;
    lp_ink_stroke s{kLine, nullptr, 3};

    // Damaged: edited, not appended to, saved as a copy that opens without repairs.
    std::string pdf = twoPages(false);
    pdf.replace(pdf.find("startxref") + 10, 1, "9");
    writeFile(path, pdf);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;
    CHECK(lp_document_repairs(doc, nullptr, 0) > 0);
    CHECK(lp_document_add_ink(doc, 0, &s, 1, &st, nullptr, 0) == LP_OK);
    CHECK(lp_document_save(doc, path.c_str()) == LP_ERR_READ_ONLY);
    CHECK(lp_document_save_copy(doc, copy.c_str(), 0) == LP_OK);
    CHECK(lp_document_is_dirty(doc));  // the document still stands for the damaged file
    CHECK(readFile(path) == pdf);
    lp_document_close(doc);
    CHECK(lp_document_open_file(ctx, copy.c_str(), nullptr, &doc) == LP_OK);
    if (doc) {
        CHECK(lp_document_repairs(doc, nullptr, 0) == 0);
        CHECK(annots(doc, 0).size() == 1);
        CHECK(reddish(pixelAt(doc, 0, 50, 50)));
        lp_document_close(doc);
    }

    // A page tree with a page listed twice, a loop and a wrong count: the copy has a sound tree with the same pages.
    {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");
        b.add("<< /Type /Pages /Kids [3 0 R 3 0 R 2 0 R 4 0 R] /Count 7 /MediaBox [0 0 100 100] /Rotate 90 >>");
        b.add("<< /Type /Page /Parent 2 0 R >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 50 80] >>");
        writeFile(path, b.build());
    }
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;
    CHECK(lp_document_complete_pages(doc) == LP_OK);
    CHECK(lp_document_repairs(doc, nullptr, 0) > 0);
    lp_document_info before;
    lp_document_info_init(&before);
    lp_document_get_info(doc, &before);
    CHECK(lp_document_save_copy(doc, copy.c_str(), 0) == LP_OK);
    lp_document_close(doc);
    CHECK(lp_document_open_file(ctx, copy.c_str(), nullptr, &doc) == LP_OK);
    if (doc) {
        CHECK(lp_document_complete_pages(doc) == LP_OK);
        CHECK(lp_document_repairs(doc, nullptr, 0) == 0);
        lp_document_info after;
        lp_document_info_init(&after);
        lp_document_get_info(doc, &after);
        CHECK(after.page_count == before.page_count);
        lp_page_box box;
        lp_page_box_init(&box);
        CHECK(lp_document_page_box(doc, 0, &box) == LP_OK);
        CHECK(box.x1 == 100 && box.rotate == 90);  // inherited, now its own
        CHECK(lp_document_page_box(doc, after.page_count - 1, &box) == LP_OK);
        CHECK(box.x1 == 50 && box.y1 == 80);
        lp_document_close(doc);
    }

    // Updated twice: the copy has one revision and the same content.
    writeFile(path, twoPages(true));
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;
    CHECK(lp_document_add_ink(doc, 0, &s, 1, &st, nullptr, 0) == LP_OK);
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    CHECK(lp_document_add_ink(doc, 1, &s, 1, &st, nullptr, 0) == LP_OK);
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    CHECK(lp_document_save_copy(doc, copy.c_str(), 0) == LP_OK);
    lp_document_close(doc);
    const std::string written = readFile(copy);
    CHECK(count(written, "%%EOF") == 1);
    CHECK(count(written, "startxref") == 1);
    CHECK(lp_document_open_file(ctx, copy.c_str(), nullptr, &doc) == LP_OK);
    if (doc) {
        CHECK(lp_document_repairs(doc, nullptr, 0) == 0);
        CHECK(annots(doc, 0).size() == 1 && annots(doc, 1).size() == 1);
        CHECK(reddish(pixelAt(doc, 1, 50, 50)));
        lp_document_close(doc);
    }

    // Encrypted: kept encrypted, or written plain on request; the page text reads the same.
    struct F {
        const unsigned char* data;
        size_t size;
    } files[] = {{kPdfRc4_40, sizeof kPdfRc4_40},
                 {kPdfRc4_128, sizeof kPdfRc4_128},
                 {kPdfAes128, sizeof kPdfAes128},
                 {kPdfAes256, sizeof kPdfAes256}};
    for (const F& f : files) {
        writeFile(path, std::string(reinterpret_cast<const char*>(f.data), f.size));
        CHECK(lp_document_open_file(ctx, path.c_str(), Password("user"), &doc) == LP_OK);
        if (!doc) continue;
        const std::string text = pageText(doc, 0);
        CHECK(!text.empty());
        lp_markup m;
        lp_markup_init(&m, LP_MARKUP_NOTE);
        const float pt[2] = {10, 10};
        m.points = pt, m.point_count = 1;
        m.contents = "secreto";
        CHECK(lp_document_add_markup(doc, 0, &m, nullptr, 0) == LP_OK);
        CHECK(lp_document_save_copy(doc, copy.c_str(), 0) == LP_OK);
        lp_document* again = nullptr;
        CHECK(lp_document_open_file(ctx, copy.c_str(), nullptr, &again) == LP_ERR_PASSWORD);
        CHECK(lp_document_open_file(ctx, copy.c_str(), Password("owner"), &again) == LP_OK);
        if (again) {
            CHECK(pageText(again, 0) == text);
            const std::vector<AnnotInfo> a = annotInfos(again);
            CHECK(a.size() == 1 && a[0].contents == "secreto");
            lp_document_close(again);
        }
        CHECK(lp_document_save_copy(doc, copy.c_str(), LP_SAVE_DECRYPT) == LP_OK);
        CHECK(readFile(copy).find("secreto") != std::string::npos);  // in the clear
        CHECK(lp_document_open_file(ctx, copy.c_str(), nullptr, &again) == LP_OK);
        if (again) {
            lp_document_info info;
            lp_document_info_init(&info);
            CHECK(lp_document_get_info(again, &info) == LP_OK);
            CHECK(!info.encrypted);
            CHECK(pageText(again, 0) == text);
            CHECK(annotInfos(again).size() == 1);
            lp_document_close(again);
        }
        lp_document_close(doc);
    }
    CHECK(lp_document_save_copy(nullptr, copy.c_str(), 0) == LP_ERR_ARGUMENT);
    lp_context_destroy(ctx);
}

namespace {

// A 16 x 16 JPEG, all blue.
const unsigned char kBlueJpeg[] = {
    0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01,
    0x00, 0x01, 0x00, 0x00, 0xff, 0xdb, 0x00, 0x43, 0x00, 0x03, 0x02, 0x02, 0x03, 0x02, 0x02, 0x03,
    0x03, 0x03, 0x03, 0x04, 0x03, 0x03, 0x04, 0x05, 0x08, 0x05, 0x05, 0x04, 0x04, 0x05, 0x0a, 0x07,
    0x07, 0x06, 0x08, 0x0c, 0x0a, 0x0c, 0x0c, 0x0b, 0x0a, 0x0b, 0x0b, 0x0d, 0x0e, 0x12, 0x10, 0x0d,
    0x0e, 0x11, 0x0e, 0x0b, 0x0b, 0x10, 0x16, 0x10, 0x11, 0x13, 0x14, 0x15, 0x15, 0x15, 0x0c, 0x0f,
    0x17, 0x18, 0x16, 0x14, 0x18, 0x12, 0x14, 0x15, 0x14, 0xff, 0xdb, 0x00, 0x43, 0x01, 0x03, 0x04,
    0x04, 0x05, 0x04, 0x05, 0x09, 0x05, 0x05, 0x09, 0x14, 0x0d, 0x0b, 0x0d, 0x14, 0x14, 0x14, 0x14,
    0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14,
    0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14,
    0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0xff, 0xc0,
    0x00, 0x11, 0x08, 0x00, 0x10, 0x00, 0x10, 0x03, 0x01, 0x11, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11,
    0x01, 0xff, 0xc4, 0x00, 0x1f, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
    0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x10, 0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05,
    0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7d, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21,
    0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23,
    0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17,
    0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a,
    0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a,
    0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
    0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
    0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
    0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5,
    0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1,
    0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xff, 0xc4, 0x00, 0x1f, 0x01, 0x00, 0x03,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x11, 0x00,
    0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77, 0x00,
    0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13,
    0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15,
    0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27,
    0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88,
    0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6,
    0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4,
    0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9,
    0xfa, 0xff, 0xda, 0x00, 0x0c, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3f, 0x00, 0xfc,
    0xf7, 0xaf, 0xf5, 0x4c, 0xf8, 0x70, 0xa0, 0x02, 0x80, 0x0a, 0x00, 0xff, 0xd9,
};

}  // namespace

TEST_CASE("edit: stamps, images and stickers") {
    // Standard stamps.
    int n = 0;
    while (lp_standard_stamp(n)) ++n;
    CHECK(n == 14);
    CHECK(std::string(lp_standard_stamp(0)) == "Approved" && std::string(lp_standard_stamp(13)) == "ForPublicRelease");
    lp_markup m;
    CHECK(lp_markup_init_stamp(&m, "NotApproved") == 1);
    CHECK(std::string(m.text) == "Not Approved" && m.color[0] > 0.5f && m.color[1] < 0.2f);
    CHECK(lp_markup_init_stamp(&m, "Not Approved") == 1);
    CHECK(lp_markup_init_stamp(&m, "Revisado") == 0 && std::string(m.text) == "Revisado");

    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string pdf = twoPages(false), path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-stamps.pdf";
    writeFile(path, pdf);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;

    // A standard stamp with a second line: green, its name standard.
    CHECK(lp_markup_init_stamp(&m, "Approved") == 1);
    m.text = "Approved\nJ. Doe, 22 Dec 2026";
    m.x0 = 5, m.y0 = 30, m.x1 = 95, m.y1 = 70;
    char sid[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_markup(doc, 0, &m, sid, sizeof sid) == LP_OK);
    int green = 0;
    for (int y = 30; y < 70; ++y)
        for (int x = 5; x < 95; ++x) {
            const uint32_t p = pixelAt(doc, 0, x, y);
            green += ((p >> 8) & 0xff) > 100 && (p & 0xff) < 80 && ((p >> 16) & 0xff) < 80;
            if (green > 20) break;
        }
    CHECK(green > 20);

    // A sticker: the left half of its pixels opaque red, the right half transparent.
    std::vector<uint8_t> px(8 * 8 * 4, 0);
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 4; ++x) px[size_t(y * 8 + x) * 4] = 255, px[size_t(y * 8 + x) * 4 + 3] = 255;
    lp_image_stamp st;
    lp_image_stamp_init(&st);
    CHECK(st.size == sizeof st && st.opacity == 1);
    st.rgba = px.data(), st.width = 8, st.height = 8, st.stride = 32;
    st.x0 = 0, st.y0 = 0, st.x1 = 100, st.y1 = 100;
    st.contents = "Sticker";
    char kid[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_image_stamp(doc, 1, &st, kid, sizeof kid) == LP_OK);
    CHECK(reddish(pixelAt(doc, 1, 25, 50)) && white(pixelAt(doc, 1, 75, 50)));
    // Moved and shrunk to the bottom-left quarter: its red covers the first eighth across.
    CHECK(lp_document_set_annot_rect(doc, 1, kid, 0, 0, 50, 50) == LP_OK);
    CHECK(reddish(pixelAt(doc, 1, 10, 25)) && white(pixelAt(doc, 1, 40, 25)) && white(pixelAt(doc, 1, 10, 75)));

    // A JPEG, kept as it is, half opaque.
    lp_image_stamp_init(&st);
    st.jpeg = kBlueJpeg, st.jpeg_size = sizeof kBlueJpeg;
    st.x0 = 60, st.y0 = 60, st.x1 = 100, st.y1 = 100;
    st.opacity = 0.5f;
    st.name = "Photo";
    char jid[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_image_stamp(doc, 1, &st, jid, sizeof jid) == LP_OK);
    const uint32_t half = pixelAt(doc, 1, 80, 80);
    CHECK(((half >> 16) & 0xff) > 240 && (half & 0xff) > 100 && (half & 0xff) < 160);  // blue over white, half

    // Arguments.
    lp_image_stamp bad = st;
    bad.jpeg_size = 10;
    CHECK(lp_document_add_image_stamp(doc, 1, &bad, nullptr, 0) == LP_ERR_ARGUMENT);
    bad = st, bad.jpeg = nullptr, bad.rgba = nullptr;
    CHECK(lp_document_add_image_stamp(doc, 1, &bad, nullptr, 0) == LP_ERR_ARGUMENT);
    bad = st, bad.x1 = bad.x0;
    CHECK(lp_document_add_image_stamp(doc, 1, &bad, nullptr, 0) == LP_ERR_ARGUMENT);
    bad = st, bad.size = 8;
    CHECK(lp_document_add_image_stamp(doc, 1, &bad, nullptr, 0) == LP_ERR_ARGUMENT);
    CHECK(lp_document_set_annot_rect(doc, 1, "nope", 0, 0, 1, 1) == LP_ERR_ARGUMENT);
    CHECK(lp_document_set_annot_rect(doc, 1, kid, 10, 0, 0, 1) == LP_ERR_ARGUMENT);
    lp_markup sq;
    lp_markup_init(&sq, LP_MARKUP_SQUARE);
    sq.x0 = 1, sq.y0 = 1, sq.x1 = 9, sq.y1 = 9;
    char qid[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_markup(doc, 1, &sq, qid, sizeof qid) == LP_OK);
    CHECK(lp_document_set_annot_rect(doc, 1, qid, 0, 0, 5, 5) == LP_ERR_UNSUPPORTED);
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(lp_document_undo_count(doc) == 4);

    // Saved and opened again: as drawn; the JPEG's bytes are in the file.
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    lp_document_close(doc);
    const std::string bytes = readFile(path);
    CHECK(bytes.find(std::string(reinterpret_cast<const char*>(kBlueJpeg), sizeof kBlueJpeg)) != std::string::npos);
    CHECK(bytes.find("/Name/Approved") != std::string::npos && bytes.find("/Name/Photo") != std::string::npos);
    doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (doc) {
        CHECK(lp_document_repairs(doc, nullptr, 0) == 0);
        CHECK(reddish(pixelAt(doc, 1, 10, 25)) && white(pixelAt(doc, 1, 40, 25)));
        CHECK(pixelAt(doc, 1, 80, 80) == half);
        const auto a = annots(doc, 1);
        CHECK(a.size() == 2 && a[0].first == "Stamp" && a[1].first == "Stamp");
        lp_document_close(doc);
    }
    lp_context_destroy(ctx);
}

namespace {

// The annotation of the page with that id: its type and comment; "" when none.
std::pair<std::string, std::string> annotById(lp_document* doc, int index, const char* id) {
    std::pair<std::string, std::string> out;
    lp_page* page = nullptr;
    if (lp_page_load(doc, index, nullptr, &page) != LP_OK) return out;
    lp_annots* a = nullptr;
    if (lp_page_annots(page, &a) == LP_OK) {
        for (int i = 0; i < lp_annots_count(a); ++i) {
            lp_annot an;
            lp_annot_init(&an);
            if (lp_annots_get(a, i, &an) == LP_OK && an.name && std::strcmp(an.name, id) == 0)
                out = {an.type ? an.type : "", an.contents ? an.contents : ""};
        }
        lp_annots_close(a);
    }
    lp_page_close(page);
    return out;
}

// Pixels of page 'index' that are not white in columns x0..x1 of row band y0..y1.
int darkIn(lp_document* doc, int index, int x0, int x1, int y0, int y1) {
    int n = 0;
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) n += !white(pixelAt(doc, index, x, y));
    return n;
}

}  // namespace

TEST_CASE("edit: text boxes, typewriter, callouts, replace text") {
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;  // Helvetica, which the text is drawn in
    co.system_fonts = 0;  // the same output on every machine
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-freetext.pdf";
    writeFile(path, twoPages(false));
    lp_document* doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;

    // A callout: a box, and a line with an arrow from the box to a point, through a knee.
    lp_markup m;
    lp_markup_init(&m, LP_MARKUP_FREE_TEXT);
    CHECK(m.intent == LP_FREE_TEXT_BOX && m.align == LP_ALIGN_LEFT);
    m.intent = LP_FREE_TEXT_CALLOUT;
    m.x0 = 50, m.y0 = 60, m.x1 = 95, m.y1 = 90;
    m.color[0] = 1, m.color[1] = 0, m.color[2] = 0;
    m.width = 3;
    m.text = "Look";
    m.line_start = LP_LINE_END_OPEN_ARROW;
    const float tip[] = {10, 10, 30, 40};
    m.points = tip;
    m.point_count = 2;
    char cid[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_markup(doc, 0, &m, cid, sizeof cid) == LP_OK);
    CHECK(reddish(pixelAt(doc, 0, 20, 25)));         // tip to knee
    CHECK(reddish(pixelAt(doc, 0, 51, 50)));         // knee to the box's bottom side
    CHECK(white(pixelAt(doc, 0, 40, 80)));
    // Its text changed: the line stays.
    CHECK(lp_document_set_annot_contents(doc, 0, cid, "Look here") == LP_OK);
    CHECK(reddish(pixelAt(doc, 0, 20, 25)) && annotById(doc, 0, cid).second == "Look here");
    // A callout needs its tip.
    m.point_count = 0;
    CHECK(lp_document_add_markup(doc, 0, &m, nullptr, 0) == LP_ERR_ARGUMENT);
    m.point_count = 2, m.intent = 7;
    CHECK(lp_document_add_markup(doc, 0, &m, nullptr, 0) == LP_ERR_ARGUMENT);

    // Alignment: right, then left.
    lp_markup_init(&m, LP_MARKUP_FREE_TEXT);
    m.x0 = 5, m.y0 = 5, m.x1 = 95, m.y1 = 25;
    m.text = "abc";
    m.align = LP_ALIGN_RIGHT;
    char aid[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_markup(doc, 1, &m, aid, sizeof aid) == LP_OK);
    CHECK(darkIn(doc, 1, 70, 94, 6, 24) > 5 && darkIn(doc, 1, 6, 40, 6, 24) == 0);
    m.align = LP_ALIGN_LEFT;
    CHECK(lp_document_set_markup(doc, 1, aid, &m) == LP_OK);
    CHECK(darkIn(doc, 1, 70, 94, 6, 24) == 0 && darkIn(doc, 1, 6, 40, 6, 24) > 5);
    // Typewriter text; and a markup from an older caller (no intent, no alignment) is a box.
    m.intent = LP_FREE_TEXT_TYPEWRITER;
    m.y0 = 30, m.y1 = 45;
    CHECK(lp_document_add_markup(doc, 1, &m, nullptr, 0) == LP_OK);
    lp_markup old = m;
    old.size = uint32_t(offsetof(lp_markup, intent));
    old.intent = 99;
    old.y0 = 80, old.y1 = 95;
    CHECK(lp_document_add_markup(doc, 1, &old, nullptr, 0) == LP_OK);

    // Replace text: struck out, a caret after it, the replacement as its text; one annotation to delete.
    lp_markup_init(&m, LP_MARKUP_REPLACE);
    const lp_quad q = {10, 50, 60, 50, 60, 62, 10, 62};
    m.quads = &q;
    m.quad_count = 1;
    m.text = "new words";
    char rid[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_markup(doc, 1, &m, rid, sizeof rid) == LP_OK);
    CHECK(annotById(doc, 1, rid) == std::make_pair(std::string("Caret"), std::string("new words")));
    CHECK(annots(doc, 1).size() == 5);
    CHECK(darkIn(doc, 1, 35, 35, 51, 61) > 0 && bluish(pixelAt(doc, 1, 60, 50)) && darkIn(doc, 1, 35, 35, 63, 80) == 0);
    // Moved: both follow.
    const lp_quad q2 = {10, 64, 40, 64, 40, 76, 10, 76};
    m.quads = &q2;
    CHECK(lp_document_set_markup(doc, 1, rid, &m) == LP_OK);
    CHECK(darkIn(doc, 1, 35, 35, 51, 61) == 0 && darkIn(doc, 1, 25, 25, 65, 75) > 0 && bluish(pixelAt(doc, 1, 40, 64)));
    CHECK(annots(doc, 1).size() == 5);
    CHECK(lp_document_delete_annot(doc, 1, rid) == LP_OK);
    CHECK(annots(doc, 1).size() == 3 && darkIn(doc, 1, 25, 25, 65, 75) == 0);
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(annots(doc, 1).size() == 5 && darkIn(doc, 1, 25, 25, 65, 75) > 0);
    // Text inserted.
    lp_markup_init(&m, LP_MARKUP_CARET);
    m.quads = &q;
    m.quad_count = 1;
    m.text = "inserted";
    char kid[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_markup(doc, 0, &m, kid, sizeof kid) == LP_OK);
    CHECK(annotById(doc, 0, kid) == std::make_pair(std::string("Caret"), std::string("inserted")));
    CHECK(bluish(pixelAt(doc, 0, 60, 50)));
    m.quad_count = 0;
    CHECK(lp_document_add_markup(doc, 0, &m, nullptr, 0) == LP_ERR_ARGUMENT);

    // Saved and opened again: drawn the same, in the file as other readers expect.
    const uint32_t before0 = pixelAt(doc, 0, 20, 25), before1 = pixelAt(doc, 1, 40, 64);
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    lp_document_close(doc);
    const std::string bytes = readFile(path);
    for (const char* key : {"/IT/FreeTextCallout", "/IT/FreeTextTypeWriter", "/LE/OpenArrow", "/RT/Group"})
        CHECK(bytes.find(key) != std::string::npos);
    CHECK(bytes.find("/CL[") != std::string::npos && bytes.find("/Subtype/Caret") != std::string::npos);
    doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (doc) {
        CHECK(lp_document_repairs(doc, nullptr, 0) == 0);
        CHECK(pixelAt(doc, 0, 20, 25) == before0 && pixelAt(doc, 1, 40, 64) == before1);
        lp_document_close(doc);
    }
    lp_context_destroy(ctx);
}

TEST_CASE("edit: callouts and carets without appearances are drawn") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 100 100] >>");
    b.add("<< /Type /Page /Parent 2 0 R /Annots [4 0 R 5 0 R] >>");
    b.add("<< /Type /Annot /Subtype /FreeText /IT /FreeTextCallout /Rect [5 5 95 90] /RD [45 55 0 0]"
          " /CL [10 10 30 40 72.5 60] /LE /OpenArrow /C [1 0 0] /BS << /W 3 >> /DA (/Helv 12 Tf 1 0 0 rg)"
          " /Contents (x) >>");
    b.add("<< /Type /Annot /Subtype /Caret /Rect [55 45 65 60] /C [0 0 1] /Contents (y) >>");
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-callout-noap.pdf";
    writeFile(path, b.build());
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (doc) {
        CHECK(reddish(pixelAt(doc, 0, 20, 25)));   // the callout's line
        CHECK(reddish(pixelAt(doc, 0, 51, 50)));
        CHECK(white(pixelAt(doc, 0, 20, 80)));     // not the whole rectangle as the box
        CHECK(bluish(pixelAt(doc, 0, 60, 47)));    // the caret
        CHECK(white(pixelAt(doc, 0, 56, 58)));
        lp_document_close(doc);
    }
    lp_context_destroy(ctx);
}

namespace {

// A query on the annotation with that id: f(annots, index).
template <class F>
auto withAnnot(lp_document* doc, int index, const char* id, F&& f) -> decltype(f(nullptr, 0)) {
    lp_page* page = nullptr;
    decltype(f(nullptr, 0)) r{};
    if (lp_page_load(doc, index, nullptr, &page) != LP_OK) return r;
    lp_annots* a = nullptr;
    if (lp_page_annots(page, &a) == LP_OK) {
        for (int i = 0; i < lp_annots_count(a); ++i) {
            lp_annot x;
            lp_annot_init(&x);
            if (lp_annots_get(a, i, &x) == LP_OK && std::string(x.name) == id) r = f(a, i);
        }
        lp_annots_close(a);
    }
    lp_page_close(page);
    return r;
}

// Like pixelAt, with the layers as 'layers' has them.
uint32_t pixelWith(lp_document* doc, const lp_layers* layers, int x, int y) {
    lp_page* page = nullptr;
    if (lp_page_load(doc, 0, nullptr, &page) != LP_OK) return 0;
    std::vector<uint32_t> px(100 * 100);
    lp_bitmap b{px.data(), 100, 100, 400, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {1, 0, 0, -1, 0, 100};
    std::memcpy(rp.matrix, m, sizeof m);
    rp.layers = layers;
    const lp_status st = lp_page_render(page, &rp, &b);
    lp_page_close(page);
    return st == LP_OK ? px[size_t(100 - 1 - y) * 100 + size_t(x)] : 0;
}

std::vector<std::string> layerNames(lp_document* doc) {
    std::vector<std::string> out;
    lp_layers* l = nullptr;
    if (lp_document_layers(doc, &l) != LP_OK) return out;
    for (int i = 0; i < lp_layers_count(l); ++i) {
        lp_layer x;
        lp_layer_init(&x);
        if (lp_layers_get(l, i, &x) == LP_OK) out.push_back(x.name);
    }
    lp_layers_close(l);
    return out;
}

}  // namespace

TEST_CASE("edit: tape, file attachments and notes in layers") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-tape.pdf";
    writeFile(path, twoPages(false));
    lp_document* doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;

    // Something to hide: a red square; tape over it, half transparent as asked but laid opaque.
    lp_markup m;
    lp_markup_init(&m, LP_MARKUP_SQUARE);
    m.x0 = 10, m.y0 = 10, m.x1 = 40, m.y1 = 40;
    m.has_fill = 1, m.fill[0] = 1, m.fill[1] = 0, m.fill[2] = 0;
    char sid[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_markup(doc, 0, &m, sid, sizeof sid) == LP_OK);
    lp_markup_init(&m, LP_MARKUP_TAPE);
    m.x0 = 5, m.y0 = 20, m.x1 = 60, m.y1 = 30;
    m.color[0] = 0, m.color[1] = 0.2f, m.color[2] = 1;
    m.opacity = 0.5f;
    char tid[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_markup(doc, 0, &m, tid, sizeof tid) == LP_OK);
    CHECK(bluish(pixelAt(doc, 0, 25, 25)) && (pixelAt(doc, 0, 25, 25) & 0xff) == 0);  // nothing of the red shows
    CHECK(bluish(pixelAt(doc, 0, 55, 25)));
    CHECK(reddish(pixelAt(doc, 0, 25, 35)));
    auto kind = [](lp_annots* a, int i) { return lp_annots_markup_kind(a, i); };
    CHECK(withAnnot(doc, 0, tid, kind) == LP_MARKUP_TAPE);
    CHECK(withAnnot(doc, 0, sid, kind) == LP_MARKUP_SQUARE);
    // Lifted, laid again; each an undo step.
    CHECK(lp_document_set_annot_hidden(doc, 0, tid, 1) == LP_OK);
    CHECK(reddish(pixelAt(doc, 0, 25, 25)) && white(pixelAt(doc, 0, 55, 25)));
    auto flags = [](lp_annots* a, int i) {
        lp_annot x;
        lp_annot_init(&x);
        lp_annots_get(a, i, &x);
        return x.flags;
    };
    CHECK((withAnnot(doc, 0, tid, flags) & LP_ANNOT_HIDDEN) != 0);  // still listed
    CHECK(lp_document_set_annot_hidden(doc, 0, tid, 0) == LP_OK);
    CHECK(bluish(pixelAt(doc, 0, 25, 25)));
    CHECK((withAnnot(doc, 0, tid, flags) & LP_ANNOT_HIDDEN) == 0 && (withAnnot(doc, 0, tid, flags) & LP_ANNOT_PRINT));
    int page = -1;
    CHECK(lp_document_undo(doc, &page) == LP_OK && page == 0);
    CHECK(reddish(pixelAt(doc, 0, 25, 25)));
    CHECK(lp_document_redo(doc, &page) == LP_OK);
    CHECK(bluish(pixelAt(doc, 0, 25, 25)));
    CHECK(lp_document_set_annot_hidden(doc, 0, "nope", 1) == LP_ERR_ARGUMENT);
    // Restyled as tape it stays tape.
    m.color[0] = 0, m.color[1] = 0.6f, m.color[2] = 0.1f;
    CHECK(lp_document_set_markup(doc, 0, tid, &m) == LP_OK);
    CHECK(withAnnot(doc, 0, tid, kind) == LP_MARKUP_TAPE);

    // A file attached at a point, shown as a paperclip.
    const char hello[] = "hello, attached";
    lp_file_annot f;
    lp_file_annot_init(&f);
    f.x = 70, f.y = 95;
    f.data = hello;
    f.data_size = sizeof hello - 1;
    f.file_name = "notes \xc3\xa1.txt";
    f.mime_type = "text/plain";
    f.description = "Notes";
    f.icon = LP_FILE_ICON_PAPERCLIP;
    f.contents = "see the file";
    char fid[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_file_annot(doc, 0, &f, fid, sizeof fid) == LP_OK);
    CHECK(darkIn(doc, 0, 70, 90, 75, 95) > 5);
    auto file = [](lp_annots* a, int i) {
        lp_annot x;
        lp_annot_init(&x);
        lp_annots_get(a, i, &x);
        std::string data(size_t(std::max<int64_t>(lp_annots_file(a, i, nullptr, 0), 0)), '\0');
        lp_annots_file(a, i, data.data(), data.size());
        return std::string(x.type) + "|" + x.file_name + "|" + std::to_string(x.file_size) + "|" + data + "|" +
               x.contents + "|" + std::to_string(lp_annots_markup_kind(a, i));
    };
    CHECK_EQ(withAnnot(doc, 0, fid, file),
             std::string("FileAttachment|notes \xc3\xa1.txt|15|hello, attached|see the file|0"));
    lp_file_annot bad = f;
    bad.file_name = nullptr;
    CHECK(lp_document_add_file_annot(doc, 0, &bad, nullptr, 0) == LP_ERR_ARGUMENT);
    bad = f, bad.icon = 9;
    CHECK(lp_document_add_file_annot(doc, 0, &bad, nullptr, 0) == LP_ERR_ARGUMENT);
    bad = f, bad.size = 8;
    CHECK(lp_document_add_file_annot(doc, 0, &bad, nullptr, 0) == LP_ERR_ARGUMENT);
    for (int icon : {LP_FILE_ICON_PUSH_PIN, LP_FILE_ICON_GRAPH, LP_FILE_ICON_TAG}) {
        bad = f, bad.icon = icon, bad.x = 5 + 22 * icon, bad.y = 70, bad.data_size = 0, bad.data = nullptr;
        CHECK(lp_document_add_file_annot(doc, 1, &bad, nullptr, 0) == LP_OK);
        CHECK(darkIn(doc, 1, 5 + 22 * icon, 25 + 22 * icon, 50, 70) > 5);
    }

    // Notes in a layer, made on first use; hiding the layer hides them.
    CHECK(layerNames(doc).empty());
    CHECK(lp_document_set_annot_layer(doc, 0, tid, "Study notes") == LP_OK);
    CHECK(lp_document_set_annot_layer(doc, 0, fid, "Study notes") == LP_OK);
    CHECK(layerNames(doc) == std::vector<std::string>{"Study notes"});
    auto layer = [](lp_annots* a, int i) { return std::string(lp_annots_layer(a, i)); };
    CHECK(withAnnot(doc, 0, tid, layer) == "Study notes" && withAnnot(doc, 0, sid, layer).empty());
    CHECK(bluish(pixelAt(doc, 0, 25, 25)) == false && (pixelAt(doc, 0, 25, 25) & 0xff) == 0);  // green tape
    lp_layers* ls = nullptr;
    CHECK(lp_document_layers(doc, &ls) == LP_OK);
    CHECK(lp_layers_set_visible(ls, 0, 0) == LP_OK);
    CHECK(reddish(pixelWith(doc, ls, 25, 25)) && darkIn(doc, 0, 70, 90, 75, 95) > 5);
    CHECK(white(pixelWith(doc, ls, 80, 85)));
    lp_layers_close(ls);
    CHECK(lp_document_set_annot_layer(doc, 0, sid, "Other") == LP_OK);
    CHECK(layerNames(doc) == (std::vector<std::string>{"Study notes", "Other"}));
    CHECK(lp_document_undo(doc, &page) == LP_OK);
    CHECK(layerNames(doc) == std::vector<std::string>{"Study notes"});
    CHECK(lp_document_set_annot_layer(doc, 0, fid, nullptr) == LP_OK);
    CHECK(withAnnot(doc, 0, fid, layer).empty());

    // Saved and opened again: all of it kept.
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    lp_document_close(doc);
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (doc) {
        CHECK(withAnnot(doc, 0, tid, kind) == LP_MARKUP_TAPE && withAnnot(doc, 0, tid, layer) == "Study notes");
        CHECK(withAnnot(doc, 0, fid, file).rfind("FileAttachment|notes", 0) == 0);
        CHECK(layerNames(doc) == std::vector<std::string>{"Study notes"});
        lp_document_close(doc);
    }
    const std::string bytes = readFile(path);
    CHECK(bytes.find("/LeyendaTape true") != std::string::npos);
    CHECK(bytes.find("/Paperclip") != std::string::npos && bytes.find("/EmbeddedFile") != std::string::npos);
    lp_context_destroy(ctx);
}

namespace {

// The outline in one line: each item as depth dots, title, '*' when open, "@page" where it goes.
std::string outlineText(lp_document* doc) {
    lp_outline* o = nullptr;
    if (lp_document_outline(doc, &o) != LP_OK) return "?";
    std::string s;
    for (int i = 0; i < lp_outline_count(o); ++i) {
        lp_outline_item it;
        lp_outline_item_init(&it);
        lp_outline_get(o, i, &it);
        lp_action a;
        lp_action_init(&a);
        lp_outline_action(o, i, &a);
        if (i) s += " ";
        s += std::string(size_t(it.depth), '.') + it.title + (it.open ? "*" : "");
        if (a.page >= 0) s += "@" + std::to_string(a.page);
    }
    lp_outline_close(o);
    return s;
}

}  // namespace

TEST_CASE("edit: outline items added, changed, moved and deleted") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-outline.pdf";
    writeFile(path, twoPages(false));
    lp_document* doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;

    // Made from nothing.
    CHECK(outlineText(doc).empty());
    lp_outline_edit e;
    lp_outline_edit_init(&e);
    CHECK(e.page == -1 && e.has_top == 0);
    e.title = "Chapter \xc3\xa1";
    e.page = 0, e.top = 80, e.has_top = 1;
    int idx = -2;
    CHECK(lp_document_add_outline_item(doc, -1, -1, &e, &idx) == LP_OK && idx == 0);
    e.title = "Appendix", e.page = 1, e.has_top = 0;
    CHECK(lp_document_add_outline_item(doc, -1, -1, &e, &idx) == LP_OK && idx == 1);
    e.title = "Section", e.page = 0;
    CHECK(lp_document_add_outline_item(doc, 0, -1, &e, &idx) == LP_OK && idx == 1);
    e.title = "Intro", e.page = -1;
    CHECK(lp_document_add_outline_item(doc, -1, 0, &e, &idx) == LP_OK && idx == 0);
    CHECK_EQ(outlineText(doc), std::string("Intro Chapter \xc3\xa1@0 .Section@0 Appendix@1"));
    {
        lp_outline* o = nullptr;
        CHECK(lp_document_outline(doc, &o) == LP_OK);
        lp_action a;
        lp_action_init(&a);
        CHECK(lp_outline_action(o, 1, &a) == LP_OK && a.top == 80);
        lp_outline_close(o);
    }

    // Changed: opened, renamed, styled, sent elsewhere; a NULL title keeps it.
    lp_outline_edit_init(&e);
    e.open = 1, e.page = 1;
    CHECK(lp_document_set_outline_item(doc, 1, &e) == LP_OK);
    e.title = "Appendix A", e.bold = 1, e.color[0] = 1, e.open = 0, e.page = -1;
    CHECK(lp_document_set_outline_item(doc, 3, &e) == LP_OK);
    CHECK_EQ(outlineText(doc), std::string("Intro Chapter \xc3\xa1*@1 .Section@0 Appendix A@1"));
    {
        lp_outline* o = nullptr;
        CHECK(lp_document_outline(doc, &o) == LP_OK);
        lp_outline_item it;
        lp_outline_item_init(&it);
        CHECK(lp_outline_get(o, 3, &it) == LP_OK && it.bold && !it.italic && it.color[0] == 1 && it.color[1] == 0);
        lp_outline_close(o);
    }

    // Moved: the appendix under the chapter, before its section; then the section to the top level, last.
    CHECK(lp_document_move_outline_item(doc, 3, 1, 2) == LP_OK);
    CHECK_EQ(outlineText(doc), std::string("Intro Chapter \xc3\xa1*@1 .Appendix A@1 .Section@0"));
    CHECK(lp_document_move_outline_item(doc, 3, -1, -1) == LP_OK);
    CHECK_EQ(outlineText(doc), std::string("Intro Chapter \xc3\xa1*@1 .Appendix A@1 Section@0"));
    // Not under itself or its own children; 'before' must be a child of 'parent'.
    CHECK(lp_document_move_outline_item(doc, 1, 2, -1) == LP_ERR_ARGUMENT);
    CHECK(lp_document_move_outline_item(doc, 1, 1, -1) == LP_ERR_ARGUMENT);
    CHECK(lp_document_move_outline_item(doc, 0, 1, 3) == LP_ERR_ARGUMENT);
    CHECK(lp_document_move_outline_item(doc, 9, -1, -1) == LP_ERR_ARGUMENT);
    e.title = "x";
    CHECK(lp_document_add_outline_item(doc, 7, -1, &e, nullptr) == LP_ERR_ARGUMENT);
    e.page = 5;
    CHECK(lp_document_add_outline_item(doc, -1, -1, &e, nullptr) == LP_ERR_ARGUMENT);
    e.page = -1, e.title = nullptr;
    CHECK(lp_document_add_outline_item(doc, -1, -1, &e, nullptr) == LP_ERR_ARGUMENT);
    CHECK(lp_document_delete_outline_item(doc, 4) == LP_ERR_ARGUMENT);

    // Deleted with its children; undone and done again.
    CHECK(lp_document_delete_outline_item(doc, 1) == LP_OK);
    CHECK_EQ(outlineText(doc), std::string("Intro Section@0"));
    int page = 0;
    CHECK(lp_document_undo(doc, &page) == LP_OK);
    CHECK_EQ(outlineText(doc), std::string("Intro Chapter \xc3\xa1*@1 .Appendix A@1 Section@0"));
    CHECK(lp_document_redo(doc, &page) == LP_OK);
    CHECK_EQ(outlineText(doc), std::string("Intro Section@0"));
    CHECK(lp_document_undo(doc, &page) == LP_OK);

    // Saved and opened again; the counts are those of the tree (the chapter open with one child).
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    lp_document_close(doc);
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (doc) {
        CHECK_EQ(outlineText(doc), std::string("Intro Chapter \xc3\xa1*@1 .Appendix A@1 Section@0"));
        lp_document_close(doc);
    }
    const std::string bytes = readFile(path);
    CHECK(bytes.find("/Type /Outlines") != std::string::npos || bytes.find("/Type/Outlines") != std::string::npos);
    CHECK(bytes.find("/Count 4") != std::string::npos);
    lp_context_destroy(ctx);
}

TEST_CASE("edit: an outline the document has keeps what it does not change") {
    // Two items, the second going to a web page; the outline dictionary written in the catalog itself.
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /Outlines << /Type /Outlines /First 4 0 R /Last 5 0 R /Count 2 >> >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 100 100] >>");
    b.add("<< /Type /Page /Parent 2 0 R >>");
    b.add("<< /Title (One) /Next 5 0 R /Dest [3 0 R /Fit] >>");
    b.add("<< /Title (Two) /Prev 4 0 R /A << /S /URI /URI (https://example.com/) >> /F 1 >>");
    const std::string pdf = b.build();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    CHECK_EQ(outlineText(doc), std::string("One@0 Two"));
    CHECK(lp_document_move_outline_item(doc, 1, -1, 0) == LP_OK);
    lp_outline_edit e;
    lp_outline_edit_init(&e);
    e.title = "Inside";
    CHECK(lp_document_add_outline_item(doc, 0, -1, &e, nullptr) == LP_OK);
    CHECK_EQ(outlineText(doc), std::string("Two .Inside One@0"));
    lp_outline* o = nullptr;
    CHECK(lp_document_outline(doc, &o) == LP_OK);
    lp_action a;
    lp_action_init(&a);
    CHECK(lp_outline_action(o, 0, &a) == LP_OK && a.uri && std::string(a.uri) == "https://example.com/");
    lp_outline_item it;
    lp_outline_item_init(&it);
    CHECK(lp_outline_get(o, 0, &it) == LP_OK && it.italic && it.child_count == 1 && it.next == 2);
    lp_outline_close(o);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("edit: outline items of a later generation keep it") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /Outlines 6 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 100 100] >>");
    b.add("<< /Type /Page /Parent 2 0 R >>");
    b.add("<< /Title (One) /Parent 6 0 R /Next 5 0 R >>");
    b.add("<< /Title (Two) /Parent 6 0 R /Prev 4 0 R >>");
    b.add("<< /Type /Outlines /First 4 0 R /Last 5 0 R /Count 2 >>");
    std::string pdf = b.build();
    // Items 4 and 5 made generation 1: the objects, the references to them and their cross-reference entries.
    auto swap = [&](const std::string& from, const std::string& to) {
        for (size_t at = pdf.find(from); at != std::string::npos; at = pdf.find(from, at + to.size()))
            pdf.replace(at, from.size(), to);
    };
    for (const char* n : {"4", "5"}) {
        swap(std::string("\n") + n + " 0 obj", std::string("\n") + n + " 1 obj");
        swap(std::string(" ") + n + " 0 R", std::string(" ") + n + " 1 R");
    }
    const size_t xref = pdf.find("xref\n");
    CHECK(xref != std::string::npos);
    if (xref == std::string::npos) return;
    for (int entry : {4, 5}) {
        const size_t line = pdf.find('\n', xref + 5) + 1 + size_t(entry) * 20;
        pdf.replace(line + 11, 5, "00001");
    }
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-outline-gen.pdf";
    writeFile(path, pdf);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (!doc) return;
    CHECK_EQ(outlineText(doc), std::string("One Two"));
    CHECK(lp_document_move_outline_item(doc, 1, -1, 0) == LP_OK);
    CHECK(lp_document_save(doc, path.c_str()) == LP_OK);
    lp_document_close(doc);
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    if (doc) {
        CHECK_EQ(outlineText(doc), std::string("Two One"));
        lp_document_close(doc);
    }
    const std::string bytes = readFile(path);
    CHECK(bytes.find(" 4 0 R") == std::string::npos);
    CHECK(bytes.find(" 5 0 R") == std::string::npos);
    CHECK(bytes.find("\n5 1 obj", pdf.size()) != std::string::npos);
    lp_context_destroy(ctx);
}

// The colours of a page's annotations, three channels each.
std::vector<float> annotColours(lp_document* doc, int index) {
    std::vector<float> out;
    lp_page* page = nullptr;
    if (lp_page_load(doc, index, nullptr, &page) != LP_OK) return out;
    lp_annots* a = nullptr;
    if (lp_page_annots(page, &a) == LP_OK) {
        for (int i = 0; i < lp_annots_count(a); ++i) {
            lp_annot x;
            lp_annot_init(&x);
            lp_annots_get(a, i, &x);
            out.insert(out.end(), x.color, x.color + 3);
        }
        lp_annots_close(a);
    }
    lp_page_close(page);
    return out;
}

namespace {

// Page 'index' at four pixels per unit, RGBA.
std::vector<uint32_t> render4(lp_document* doc, int index) {
    std::vector<uint32_t> px(400 * 400);
    lp_page* page = nullptr;
    if (lp_page_load(doc, index, nullptr, &page) != LP_OK) return {};
    lp_bitmap b{px.data(), 400, 400, 1600, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {4, 0, 0, -4, 0, 400};
    std::memcpy(rp.matrix, m, sizeof m);
    const lp_status st = lp_page_render(page, &rp, &b);
    lp_page_close(page);
    return st == LP_OK ? px : std::vector<uint32_t>();
}

// The annotations of a page as text: type, name, author, contents, rectangle, reply and popup, file.
std::string annotsText(lp_document* doc, int index, bool coarseColour = false) {
    std::string s;
    lp_page* page = nullptr;
    if (lp_page_load(doc, index, nullptr, &page) != LP_OK) return "?";
    lp_annots* a = nullptr;
    if (lp_page_annots(page, &a) == LP_OK) {
        for (int i = 0; i < lp_annots_count(a); ++i) {
            lp_annot x;
            lp_annot_init(&x);
            lp_annots_get(a, i, &x);
            char r[96];
            std::snprintf(r, sizeof r, " [%.1f %.1f %.1f %.1f]", x.x0, x.y0, x.x1, x.y1);
            // A channel in 1/255; left out when coarse (compared on their own).
            auto colour = [&](float v) { return coarseColour ? std::string("*") : std::to_string(int(v * 255)); };
            s += std::string(x.type) + " " + x.name + " " + x.author + " '" + x.contents + "'" + r + " f" +
                 std::to_string(x.flags) + " c" + colour(x.color[0]) + "," + colour(x.color[1]) + "," + colour(x.color[2]) + " o" +
                 std::to_string(int(x.opacity * 100)) + " q" + std::to_string(x.quad_count) + " k" +
                 std::to_string(lp_annots_markup_kind(a, i));
            if (x.in_reply_to >= 0) s += " re" + std::to_string(x.in_reply_to) + (x.reply_is_group ? "g" : "");
            if (x.popup >= 0) s += " pop" + std::to_string(x.popup);
            if (x.state && *x.state) s += std::string(" ") + x.state_model + ":" + x.state;
            if (x.has_file) s += std::string(" file:") + x.file_name + ":" + std::to_string(lp_annots_file(a, i, nullptr, 0));
            s += "\n";
        }
        lp_annots_close(a);
    }
    lp_page_close(page);
    return s;
}

std::string exported(lp_document* doc, uint32_t what, const char* name = nullptr) {
    lp_xfdf* x = nullptr;
    if (lp_document_export_xfdf(doc, what, name, &x) != LP_OK) return "";
    size_t n = 0;
    const char* p = lp_xfdf_data(x, &n);
    std::string s(p, n);
    lp_xfdf_close(x);
    return s;
}

}  // namespace

TEST_CASE("edit: annotations through XFDF and back") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string pdf = twoPages(false);
    lp_document* a = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &a) == LP_OK);
    if (!a) return;

    // One of each kind, on both pages.
    auto add = [&](int page, lp_markup& m) {
        char id[LP_ANNOT_ID_MAX] = "";
        CHECK(lp_document_add_markup(a, page, &m, id, sizeof id) == LP_OK);
        return std::string(id);
    };
    lp_markup m;
    lp_markup_init(&m, LP_MARKUP_HIGHLIGHT);
    const lp_quad q[2] = {{10, 80, 60, 80, 60, 90, 10, 90}, {10, 65, 40, 65, 40, 75, 10, 75}};
    m.quads = q, m.quad_count = 2;
    m.contents = "Look \xc3\xa9 <here> & \"there\"";
    m.author = "Ana";
    add(0, m);
    lp_markup_init(&m, LP_MARKUP_NOTE);
    const float notePt[2] = {70, 95};
    m.points = notePt, m.point_count = 1;
    m.contents = "Line one\nline two";
    add(0, m);
    lp_markup_init(&m, LP_MARKUP_FREE_TEXT);
    m.x0 = 40, m.y0 = 20, m.x1 = 90, m.y1 = 40, m.text = "Callout", m.intent = LP_FREE_TEXT_CALLOUT;
    m.align = LP_ALIGN_CENTER, m.line_start = LP_LINE_END_OPEN_ARROW;
    m.color[0] = 0.2f, m.color[1] = 0.4f, m.color[2] = 0.6f;
    const float tip[4] = {10, 10, 25, 30};
    m.points = tip, m.point_count = 2;
    add(0, m);
    lp_markup_init(&m, LP_MARKUP_LINE);
    const float line[4] = {5, 50, 95, 55};
    m.points = line, m.point_count = 2, m.line_end = LP_LINE_END_CLOSED_ARROW, m.width = 2, m.opacity = 0.5f;
    add(1, m);
    lp_markup_init(&m, LP_MARKUP_SQUARE);
    m.x0 = 10, m.y0 = 10, m.x1 = 40, m.y1 = 30, m.has_fill = 1, m.fill[0] = 0, m.fill[1] = 1, m.fill[2] = 0;
    add(1, m);
    lp_markup_init(&m, LP_MARKUP_POLYGON);
    const float poly[6] = {50, 10, 90, 10, 70, 40};
    m.points = poly, m.point_count = 3;
    add(1, m);
    lp_markup_init_stamp(&m, "Approved");
    m.x0 = 50, m.y0 = 60, m.x1 = 95, m.y1 = 80;
    add(1, m);
    lp_markup_init(&m, LP_MARKUP_CARET);
    m.quads = q, m.quad_count = 1, m.text = "inserted";
    add(1, m);
    lp_ink_stroke st[2];
    const float s0[6] = {10, 40, 20, 45, 30, 40}, s1[4] = {60, 90, 80, 95};
    st[0] = {s0, nullptr, 3}, st[1] = {s1, nullptr, 2};
    lp_ink_style is;
    lp_ink_style_init(&is);
    is.color[0] = 0, is.color[1] = 0, is.color[2] = 1, is.width = 3;
    CHECK(lp_document_add_ink(a, 0, st, 2, &is, nullptr, 0) == LP_OK);
    lp_file_annot fa;
    lp_file_annot_init(&fa);
    fa.x = 2, fa.y = 98, fa.data = "hello\x00world", fa.data_size = 11, fa.file_name = "h\xc3\xa9.bin";
    fa.mime_type = "application/octet-stream", fa.icon = LP_FILE_ICON_GRAPH, fa.description = "a file";
    CHECK(lp_document_add_file_annot(a, 0, &fa, nullptr, 0) == LP_OK);

    const std::string xfdf = exported(a, LP_XFDF_ANNOTS, "two.pdf");
    CHECK(xfdf.rfind("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<xfdf xmlns=\"http://ns.adobe.com/xfdf/\"", 0) == 0);
    for (const char* el : {"<highlight ", "<text ", "<freetext ", "<line ", "<square ", "<polygon ", "<stamp ",
                           "<caret ", "<ink ", "<fileattachment ", "<f href=\"two.pdf\"/>", "<gesture>",
                           "<vertices>", "<defaultappearance>", "encoding=\"hex\" length=\"11\">68656C6C6F00776F726C64<",
                           "Look \xc3\xa9 &lt;here&gt; &amp; \"there\""})
        CHECK_MSG(xfdf.find(el) != std::string::npos, el);
    CHECK(xfdf.find("<fields>") == std::string::npos);

    // Into a document without them: the same annotations, drawn the same.
    lp_document* b = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &b) == LP_OK);
    if (b) {
        lp_xfdf_report r;
        lp_xfdf_report_init(&r);
        CHECK(r.same_document == -1);
        CHECK(lp_document_import_xfdf(b, xfdf.data(), xfdf.size(), LP_XFDF_ANNOTS, &r) == LP_OK);
        CHECK(r.annots_added == 10);
        CHECK(r.annots_replaced == 0);
        CHECK(r.annots_skipped == 0);
        for (int p = 0; p < 2; ++p) {
            CHECK_MSG(annotsText(b, p, true) == annotsText(a, p, true), "imported:\n" + annotsText(b, p, true) + "original:\n" + annotsText(a, p, true));
            // Colours go through XFDF as 8 bits a channel: they, and the pages, differ by at most that.
            const std::vector<float> ca = annotColours(a, p), cb = annotColours(b, p);
            CHECK(ca.size() == cb.size());
            for (size_t i = 0; i < std::min(ca.size(), cb.size()); ++i) CHECK(std::fabs(ca[i] - cb[i]) <= 1.f / 255);
            const std::vector<uint32_t> ra = render4(a, p), rb = render4(b, p);
            CHECK(ra.size() == rb.size());
            int worst = 0;
            for (size_t i = 0; i < std::min(ra.size(), rb.size()); ++i)
                for (int c = 0; c < 32; c += 8)
                    worst = std::max(worst, std::abs(int((ra[i] >> c) & 0xff) - int((rb[i] >> c) & 0xff)));
            CHECK_MSG(worst <= 2, "page " + std::to_string(p) + ": a channel differs by " + std::to_string(worst));
        }
        // Exported again: the same XFDF.
        CHECK_EQ(exported(b, LP_XFDF_ANNOTS, "two.pdf"), xfdf);
        // Imported again: replaced by name, none added, one undo step.
        const std::string before = annotsText(b, 0) + annotsText(b, 1);
        lp_xfdf_report_init(&r);
        CHECK(lp_document_import_xfdf(b, xfdf.data(), xfdf.size(), LP_XFDF_ANNOTS, &r) == LP_OK);
        CHECK(r.annots_added == 0);
        CHECK(r.annots_replaced == 10);
        CHECK_EQ(annotsText(b, 0) + annotsText(b, 1), before);
        int page = -1;
        CHECK(lp_document_undo(b, &page) == LP_OK);
        CHECK_EQ(annotsText(b, 0) + annotsText(b, 1), before);
        CHECK(lp_document_undo(b, &page) == LP_OK);
        CHECK_EQ(annotsText(b, 0) + annotsText(b, 1), std::string());
        CHECK(lp_document_undo(b, &page) == LP_ERR_ARGUMENT);
        lp_document_close(b);
    }
    lp_document_close(a);
    lp_context_destroy(ctx);
}

TEST_CASE("edit: XFDF from elsewhere: replies, popups, rich text, unknown kinds, bad input") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string pdf = twoPages(false);
    lp_document* d = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &d) == LP_OK);
    if (!d) return;
    const std::string xfdf =
        "<?xml version='1.0' encoding='UTF-8'?>\n"
        "<!-- written by another reader -->\n"
        "<xfdf xmlns='http://ns.adobe.com/xfdf/' xml:space='preserve'>\n"
        " <annots>\n"
        "  <reply page='0' rect='0,0,0,0' name='r1' inreplyto='h1' title='Bo' flags='hidden,print' "
        "state='Accepted' statemodel='Review'/>\n"
        "  <text page='0' rect='0,80,20,100' name='t2' inreplyto='h1' title='Bo' flags='hidden,print' "
        "state='Accepted' statemodel='Review' icon='Comment'><contents>OK &#x263A;</contents></text>\n"
        "  <highlight page='0' rect='10,10,60,20' name='h1' color='#FF0000' coords='10,20,60,20,10,10,60,10' "
        "title='Ana' date='D:20260101120000Z' creationdate='D:20251231120000Z' subject='Highlight'>\n"
        "   <contents-richtext><body xmlns='http://www.w3.org/1999/xhtml'><p>Look <b>here</b></p></body></contents-richtext>\n"
        "   <contents>Look here</contents>\n"
        "   <popup rect='60,60,100,100' open='yes' flags='print'/>\n"
        "  </highlight>\n"
        "  <strikeout page='0' rect='10,30,60,40' coords='10,40,60,40,10,30,60,30' inreplyto='h1' replyType='group'/>\n"
        "  <sound page='0' rect='0,0,10,10' name='s'/>\n"
        "  <square page='7' rect='0,0,10,10' name='far'/>\n"
        "  <stamp page='1' rect='10,10,90,40' icon='SBNotApproved' name='st'/>\n"
        " </annots>\n"
        " <ids original='00FF' modified='00FF'/>\n"
        "</xfdf>\n";
    lp_xfdf_report r;
    lp_xfdf_report_init(&r);
    CHECK(lp_document_import_xfdf(d, xfdf.data(), xfdf.size(), LP_XFDF_ANNOTS | LP_XFDF_FIELDS, &r) == LP_OK);
    CHECK(r.annots_added == 4);  // text, highlight, strikeout, stamp (and the highlight's popup)
    CHECK(r.annots_skipped == 3);  // reply (not an XFDF annotation), sound, a page that is not there
    CHECK(r.same_document == -1);
    lp_page* page = nullptr;
    CHECK(lp_page_load(d, 0, nullptr, &page) == LP_OK);
    lp_annots* an = nullptr;
    CHECK(lp_page_annots(page, &an) == LP_OK);
    int text = -1, high = -1, strike = -1, popup = -1;
    for (int i = 0; i < lp_annots_count(an); ++i) {
        lp_annot x;
        lp_annot_init(&x);
        lp_annots_get(an, i, &x);
        const std::string t = x.type;
        if (t == "Text") text = i;
        if (t == "Highlight") high = i;
        if (t == "StrikeOut") strike = i;
        if (t == "Popup") popup = i;
    }
    CHECK(text >= 0);
    CHECK(high >= 0);
    CHECK(strike >= 0);
    CHECK(popup >= 0);
    if (text >= 0 && high >= 0 && strike >= 0 && popup >= 0) {
        lp_annot x;
        lp_annot_init(&x);
        lp_annots_get(an, text, &x);
        CHECK(x.in_reply_to == high);
        CHECK(std::string(x.state) == "Accepted");
        CHECK(std::string(x.contents) == "OK \xe2\x98\xba");
        CHECK((x.flags & LP_ANNOT_HIDDEN) != 0);
        lp_annots_get(an, strike, &x);
        CHECK(x.in_reply_to == high);
        CHECK(x.reply_is_group == 1);
        lp_annots_get(an, high, &x);
        CHECK(x.popup == popup);
        CHECK(std::string(x.author) == "Ana");
        CHECK(std::string(x.modified) == "D:20260101120000Z");
        CHECK(std::string(x.created) == "D:20251231120000Z");
        CHECK(std::string(x.subject) == "Highlight");
        CHECK(x.color[0] == 1.f);
        CHECK(x.quad_count == 1);
        CHECK(std::string(x.name) == "h1");
    }
    lp_annots_close(an);
    lp_page_close(page);
    // The rich text goes out as it came in.
    const std::string out = exported(d, LP_XFDF_ANNOTS);
    CHECK(out.find("<contents-richtext><body xmlns='http://www.w3.org/1999/xhtml'><p>Look <b>here</b></p></body></contents-richtext>") !=
          std::string::npos);
    CHECK(out.find("inreplyto=\"h1\" replyType=\"group\"") != std::string::npos);
    CHECK(out.find("<popup rect=\"60,60,100,100\" open=\"yes\" flags=\"print\"/>") != std::string::npos);
    CHECK(out.find("icon=\"SBNotApproved\"") != std::string::npos);
    CHECK(annotsText(d, 1).find("Stamp st ") == 0);

    // Not imported: not XML, not XFDF, a document type, entities, too deep, nothing asked for.
    const char* bad[] = {"", "<xfdf", "<other/>", "<!DOCTYPE xfdf [<!ENTITY a 'x'>]><xfdf/>",
                         "<xfdf>&a;</xfdf>", "<xfdf><annots></xfdf>", "<xfdf a='1' a='2'/>", "<xfdf/><x/>"};
    for (const char* s : bad) CHECK_MSG(lp_document_import_xfdf(d, s, std::strlen(s), LP_XFDF_ANNOTS, nullptr) == LP_ERR_FORMAT, s);
    std::string deep = "<xfdf>";
    for (int i = 0; i < 300; ++i) deep += "<a>";
    CHECK(lp_document_import_xfdf(d, deep.data(), deep.size(), LP_XFDF_ANNOTS, nullptr) == LP_ERR_FORMAT);
    CHECK(lp_document_import_xfdf(d, "<xfdf/>", 7, 0, nullptr) == LP_ERR_ARGUMENT);
    CHECK(lp_document_import_xfdf(d, "<xfdf/>", 7, LP_XFDF_ANNOTS, nullptr) == LP_OK);
    lp_document_close(d);
    lp_context_destroy(ctx);
}

TEST_CASE("edit: form values through XFDF") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string pdf = formPage();
    lp_document* a = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &a) == LP_OK);
    if (!a) return;
    CHECK(lp_document_set_field(a, "name", "Ana & <Bo>") == LP_OK);
    CHECK(lp_document_set_field(a, "agree", "Yes") == LP_OK);
    CHECK(lp_document_set_field(a, "color", "Blue") == LP_OK);
    CHECK(lp_document_set_field(a, "size", "m") == LP_OK);
    const char* tags[] = {"a", "c"};
    CHECK(lp_document_set_field_values(a, "tags", tags, 2) == LP_OK);
    const std::string xfdf = exported(a, LP_XFDF_FIELDS);
    CHECK(xfdf.find("<field name=\"name\">\n<value>Ana &amp; &lt;Bo&gt;</value>") != std::string::npos);
    CHECK(xfdf.find("<field name=\"tags\">\n<value>a</value>\n<value>c</value>") != std::string::npos);
    CHECK(xfdf.find("<field name=\"color\">\n<value>Blue</value>") != std::string::npos);
    CHECK(xfdf.find("\"sig\"") == std::string::npos);
    CHECK(xfdf.find("<annots>") == std::string::npos);

    lp_document* b = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &b) == LP_OK);
    if (b) {
        lp_xfdf_report r;
        lp_xfdf_report_init(&r);
        CHECK(lp_document_import_xfdf(b, xfdf.data(), xfdf.size(), LP_XFDF_FIELDS, &r) == LP_OK);
        CHECK(r.fields_skipped == 0);
        CHECK(r.fields_set == 8);  // the two named "dup" are one field of the XFDF
        for (const char* f : {"name", "agree", "color", "size", "tags", "bare", "code", "dup"})
            CHECK_MSG(fieldValues(b, f) == fieldValues(a, f), f);
        CHECK(render4(a, 0) == render4(b, 0));
        // Unknown fields and values a field does not take are left out; nested names are joined.
        const std::string other =
            "<xfdf xmlns='http://ns.adobe.com/xfdf/'><fields>"
            "<field name='size'><value>xl</value></field>"
            "<field name='nothere'><value>1</value></field>"
            "<field name='outer'><field name='inner'><value>2</value></field></field>"
            "<field name='code'><value>98765</value></field>"
            "</fields></xfdf>";
        lp_xfdf_report_init(&r);
        CHECK(lp_document_import_xfdf(b, other.data(), other.size(), LP_XFDF_FIELDS, &r) == LP_OK);
        CHECK(r.fields_set == 1);
        CHECK(r.fields_skipped == 3);
        CHECK(fieldValues(b, "code") == Values{"987"});
        CHECK(fieldValues(b, "size") == Values{"m"});
        // Only what was asked: fields left alone when only annotations are imported.
        lp_xfdf_report_init(&r);
        CHECK(lp_document_import_xfdf(b, xfdf.data(), xfdf.size(), LP_XFDF_ANNOTS, &r) == LP_OK);
        CHECK(r.fields_set == 0);
        CHECK(fieldValues(b, "code") == Values{"987"});
        lp_document_close(b);
    }
    lp_document_close(a);
    lp_context_destroy(ctx);
}

TEST_CASE("edit: XFDF replacing an annotation of a later generation") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 100 100] >>");
    b.add("<< /Type /Page /Parent 2 0 R /Annots [4 0 R] >>");
    b.add("<< /Type /Annot /Subtype /Highlight /NM (h) /Rect [10 10 60 20] /QuadPoints [10 20 60 20 10 10 60 10] >>");
    std::string pdf = b.build();
    // Object 4 made generation 1.
    auto swap = [&](const std::string& from, const std::string& to) {
        for (size_t at = pdf.find(from); at != std::string::npos; at = pdf.find(from, at + to.size())) pdf.replace(at, from.size(), to);
    };
    swap("\n4 0 obj", "\n4 1 obj");
    swap(" 4 0 R", " 4 1 R");
    const size_t xref = pdf.find("xref\n");
    CHECK(xref != std::string::npos);
    if (xref == std::string::npos) return;
    pdf.replace(pdf.find('\n', xref + 5) + 1 + 4 * 20 + 11, 5, "00001");
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/xfdf-gen.pdf";
    writeFile(path, pdf);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* d = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &d) == LP_OK);
    if (!d) return;
    const std::string xfdf = "<xfdf xmlns='http://ns.adobe.com/xfdf/'><annots>"
                             "<text page='0' rect='0,80,20,100' name='t' inreplyto='h'><contents>re</contents></text>"
                             "<highlight page='0' rect='10,10,60,20' name='h' coords='10,20,60,20,10,10,60,10'>"
                             "<popup rect='60,60,100,100'/></highlight></annots></xfdf>";
    lp_xfdf_report r;
    lp_xfdf_report_init(&r);
    CHECK(lp_document_import_xfdf(d, xfdf.data(), xfdf.size(), LP_XFDF_ANNOTS, &r) == LP_OK);
    CHECK(r.annots_added == 1);
    CHECK(r.annots_replaced == 1);
    CHECK(lp_document_save(d, path.c_str()) == LP_OK);
    lp_document_close(d);
    const std::string bytes = readFile(path);
    const std::string update = bytes.substr(pdf.size());
    CHECK(update.find("\n4 1 obj") != std::string::npos);
    CHECK(update.find(" 4 0 R") == std::string::npos);  // the reply and the popup point at generation 1
    CHECK(update.find("/IRT 4 1 R") != std::string::npos);
    CHECK(update.find("/Parent 4 1 R") != std::string::npos);
    lp_context_destroy(ctx);
}

TEST_CASE("edit: lasso selection, transforms and restyling") {
    const std::string pdf = twoPages(false);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    // a black stroke along y 20, a red line from (60, 60) to (90, 60)
    lp_ink_style st;
    lp_ink_style_init(&st);
    st.width = 4;
    const float pts[] = {10, 20, 25, 20, 40, 20};
    lp_ink_stroke s{pts, nullptr, 3};
    char ink[LP_ANNOT_ID_MAX], line[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_ink(doc, 0, &s, 1, &st, ink, sizeof ink) == LP_OK);
    lp_markup m;
    lp_markup_init(&m, LP_MARKUP_LINE);
    const float ends[] = {60, 60, 90, 60};
    m.points = ends;
    m.point_count = 2;
    m.width = 2;
    CHECK(lp_document_add_markup(doc, 0, &m, line, sizeof line) == LP_OK);
    CHECK(pixelAt(doc, 0, 25, 20) == 0xff000000u);
    CHECK(reddish(pixelAt(doc, 0, 62, 60)));

    // the lasso: around the stroke only, then around both
    lp_page* pg = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &pg) == LP_OK);
    lp_annots* an = nullptr;
    CHECK(lp_page_annots(pg, &an) == LP_OK);
    const double around[] = {5, 10, 45, 10, 45, 30, 5, 30};
    int sel[4] = {-1, -1, -1, -1};
    CHECK(lp_annots_lasso(an, around, 4, 0, sel, 4) == 1);
    lp_annot a0;
    lp_annot_init(&a0);
    CHECK(lp_annots_get(an, sel[0], &a0) == LP_OK);
    CHECK(std::string(a0.name) == ink);
    const double half[] = {5, 10, 30, 10, 30, 30, 5, 30};  // a third of the stroke's points... two of three
    CHECK(lp_annots_lasso(an, half, 4, 0.9, sel, 4) == 0);
    CHECK(lp_annots_lasso(an, half, 4, 0.5, sel, 4) == 1);
    const double all[] = {0, 0, 100, 0, 100, 100, 0, 100};
    CHECK(lp_annots_lasso(an, all, 4, 1, sel, 4) == 2);
    CHECK(lp_annots_lasso(an, all, 4, 1, sel, 1) == 2);  // counts beyond cap
    CHECK(lp_annots_lasso(an, all, 2, 1, sel, 4) == 0);  // not a polygon
    lp_annots_close(an);
    lp_page_close(pg);

    // moved up by 30, one step for both
    const char* both[] = {ink, line};
    const double up[6] = {1, 0, 0, 1, 0, 30};
    CHECK(lp_document_transform_annots(doc, 0, both, 2, up) == LP_OK);
    CHECK(white(pixelAt(doc, 0, 25, 20)));
    CHECK(pixelAt(doc, 0, 25, 50) == 0xff000000u);
    CHECK(reddish(pixelAt(doc, 0, 62, 90)));
    CHECK(white(pixelAt(doc, 0, 62, 60)));
    const int undos = lp_document_undo_count(doc);
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(pixelAt(doc, 0, 25, 20) == 0xff000000u);
    CHECK(reddish(pixelAt(doc, 0, 62, 60)));
    CHECK(lp_document_undo_count(doc) == undos - 1);

    // the line turned a quarter about its middle: upright through (75, 60)
    const double c = 0, sn = 1, cx = 75, cy = 60;
    const double turn[6] = {c, sn, -sn, c, cx - c * cx + sn * cy, cy - sn * cx - c * cy};
    CHECK(lp_document_transform_annots(doc, 0, &both[1], 1, turn) == LP_OK);
    CHECK(reddish(pixelAt(doc, 0, 75, 50)));
    CHECK(reddish(pixelAt(doc, 0, 75, 70)));
    CHECK(white(pixelAt(doc, 0, 62, 60)));
    CHECK(lp_page_load(doc, 0, nullptr, &pg) == LP_OK);
    CHECK(lp_page_annots(pg, &an) == LP_OK);
    for (int i = 0; i < lp_annots_count(an); ++i) {
        lp_annot x;
        lp_annot_init(&x);
        lp_annots_get(an, i, &x);
        if (std::string(x.name) == line) CHECK_MSG(x.x1 - x.x0 < 12 && x.y1 - x.y0 > 29, std::to_string(x.x1 - x.x0));
    }
    // the moved line is selected where it is now
    const double upright[] = {70, 40, 80, 40, 80, 80, 70, 80};
    CHECK(lp_annots_lasso(an, upright, 4, 1, sel, 4) == 1);
    lp_annots_close(an);
    lp_page_close(pg);
    // ink scaled by 2 about the origin: wider and twice as far
    const double twice[6] = {2, 0, 0, 2, 0, 0};
    CHECK(lp_document_transform_annots(doc, 0, &both[0], 1, twice) == LP_OK);
    CHECK(pixelAt(doc, 0, 50, 40) == 0xff000000u);
    CHECK(pixelAt(doc, 0, 50, 43) == 0xff000000u);  // width 8 now
    CHECK(white(pixelAt(doc, 0, 25, 20)));

    // restyled: red and thinner; anything but ink refused, nothing changed
    lp_restyle r;
    lp_restyle_init(&r);
    r.what = LP_RESTYLE_COLOR | LP_RESTYLE_WIDTH;
    r.color[0] = 1, r.color[1] = 0, r.color[2] = 0;
    r.width = 2;
    CHECK(lp_document_restyle_annots(doc, 0, both, 2, &r) == LP_ERR_UNSUPPORTED);
    CHECK(pixelAt(doc, 0, 50, 40) == 0xff000000u);
    CHECK(lp_document_restyle_annots(doc, 0, both, 1, &r) == LP_OK);
    CHECK(reddish(pixelAt(doc, 0, 50, 40)));
    CHECK(white(pixelAt(doc, 0, 50, 43)));
    // bad input
    const double flat[6] = {1, 0, 0, 0, 0, 0};
    CHECK(lp_document_transform_annots(doc, 0, both, 2, flat) == LP_ERR_ARGUMENT);
    const char* nobody[] = {"nope"};
    CHECK(lp_document_transform_annots(doc, 0, nobody, 1, up) == LP_ERR_ARGUMENT);
    r.width = 0;
    CHECK(lp_document_restyle_annots(doc, 0, both, 1, &r) == LP_ERR_ARGUMENT);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("edit: text in a lasso") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 100] /Contents 4 0 R /Resources << /Font << /F 5 0 R >> >> >>");
    b.add(streamObj("", "BT /F 20 Tf 10 50 Td (Hello world) Tj ET BT /F 20 Tf 10 20 Td (second line) Tj ET"));
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    const std::string pdf = b.build();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    lp_page* pg = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &pg) == LP_OK);
    lp_text* t = nullptr;
    CHECK(lp_page_text(pg, &t) == LP_OK);
    // "world" and "second": a run on each line
    const double poly[] = {68, 10, 200, 10, 200, 75, 68, 75};
    int runs[8];
    const int n = lp_text_lasso(t, poly, 4, runs, 4);
    CHECK(n == 2);
    char buf[64];
    lp_text_utf8(t, runs[0], runs[1], buf, sizeof buf);
    CHECK_MSG(std::string(buf) == "world", buf);
    lp_text_utf8(t, runs[2], runs[3], buf, sizeof buf);
    CHECK_MSG(std::string(buf).find("line") != std::string::npos, buf);
    CHECK(lp_text_lasso(t, poly, 2, runs, 4) == 0);
    lp_text_close(t);
    lp_page_close(pg);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("edit: erasers by stroke, by area, highlighters only, scribbles") {
    const std::string pdf = twoPages(false);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    // two black strokes in one annotation (y 20 and y 40), a yellow highlighter across y 70
    lp_ink_style st;
    lp_ink_style_init(&st);
    st.width = 3;
    const float a[] = {10, 20, 50, 20, 90, 20}, b[] = {10, 40, 90, 40};
    lp_ink_stroke two[] = {{a, nullptr, 3}, {b, nullptr, 2}};
    char ink[LP_ANNOT_ID_MAX], hl[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_ink(doc, 0, two, 2, &st, ink, sizeof ink) == LP_OK);
    lp_ink_style hs;
    lp_ink_style_init(&hs);
    hs.color[0] = hs.color[1] = 1, hs.color[2] = 0;
    hs.width = 10, hs.opacity = 0.5f, hs.blend = LP_INK_MULTIPLY;
    const float c[] = {10, 70, 90, 70};
    lp_ink_stroke h{c, nullptr, 2};
    CHECK(lp_document_add_ink(doc, 0, &h, 1, &hs, hl, sizeof hl) == LP_OK);
    CHECK(annots(doc, 0).size() == 2);

    lp_eraser e;
    lp_eraser_init(&e);
    CHECK(e.mode == LP_ERASE_STROKE && e.radius == 4);
    int changed = -1;
    // a tap far from everything: nothing, no step
    const int undos = lp_document_undo_count(doc);
    const float far[] = {50, 95};
    CHECK(lp_document_erase(doc, 0, far, 1, &e, &changed) == LP_OK);
    CHECK(changed == 0);
    CHECK(lp_document_undo_count(doc) == undos);
    // highlighters only: a track down x 30 through everything takes only the highlighter
    const float down[] = {30, 90, 30, 10};
    e.flags = LP_ERASE_HIGHLIGHTERS;
    CHECK(lp_document_erase(doc, 0, down, 2, &e, &changed) == LP_OK);
    CHECK(changed == 1);
    CHECK(annots(doc, 0).size() == 1);
    CHECK(white(pixelAt(doc, 0, 50, 70)));
    CHECK(pixelAt(doc, 0, 50, 20) == 0xff000000u);
    // by area along x 50: both strokes split, the ink either side kept
    e.flags = 0;
    e.mode = LP_ERASE_AREA;
    const float mid[] = {50, 90, 50, 10};
    CHECK(lp_document_erase(doc, 0, mid, 2, &e, &changed) == LP_OK);
    CHECK(changed == 1);
    CHECK(white(pixelAt(doc, 0, 50, 20)));
    CHECK(white(pixelAt(doc, 0, 50, 40)));
    CHECK(pixelAt(doc, 0, 30, 20) == 0xff000000u);
    CHECK(pixelAt(doc, 0, 70, 40) == 0xff000000u);
    CHECK(pixelAt(doc, 0, 42, 40) == 0xff000000u);  // cut close to the radius (4 + half the width)
    // by stroke: a tap on the right half of the lower stroke takes that piece only
    e.mode = LP_ERASE_STROKE;
    const float tap[] = {80, 41};
    CHECK(lp_document_erase(doc, 0, tap, 1, &e, &changed) == LP_OK);
    CHECK(changed == 1);
    CHECK(white(pixelAt(doc, 0, 70, 40)));
    CHECK(pixelAt(doc, 0, 30, 40) == 0xff000000u);
    CHECK(pixelAt(doc, 0, 70, 20) == 0xff000000u);
    // everything left: the annotation goes
    const float sweep[] = {5, 20, 95, 20, 95, 40, 5, 40};
    CHECK(lp_document_erase(doc, 0, sweep, 4, &e, &changed) == LP_OK);
    CHECK(changed == 1);
    CHECK(annots(doc, 0).empty());
    // undo brings it back, one step per track
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(annots(doc, 0).size() == 1);
    CHECK(pixelAt(doc, 0, 30, 40) == 0xff000000u);

    // other annotations go only when asked
    lp_markup m;
    lp_markup_init(&m, LP_MARKUP_SQUARE);
    m.x0 = 60, m.y0 = 60, m.x1 = 90, m.y1 = 90;
    char sq[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_markup(doc, 1, &m, sq, sizeof sq) == LP_OK);
    const float across[] = {50, 75, 100, 75};
    CHECK(lp_document_erase(doc, 1, across, 2, &e, &changed) == LP_OK);
    CHECK(changed == 0);
    e.flags = LP_ERASE_ANNOTS;
    CHECK(lp_document_erase(doc, 1, across, 2, &e, &changed) == LP_OK);
    CHECK(changed == 1);
    CHECK(annots(doc, 1).empty());

    // scribbles
    std::vector<float> zig;
    for (int i = 0; i <= 12; ++i) zig.insert(zig.end(), {float(i % 2 ? 60 : 20), float(30 + i * 1.5)});
    CHECK(lp_stroke_is_scribble(zig.data(), int(zig.size() / 2)) == 1);
    std::vector<float> line;
    for (int i = 0; i <= 12; ++i) line.insert(line.end(), {float(20 + i * 3), float(30 + (i % 2))});
    CHECK(lp_stroke_is_scribble(line.data(), int(line.size() / 2)) == 0);
    std::vector<float> circle;
    for (int i = 0; i <= 40; ++i) circle.insert(circle.end(), {float(50 + 20 * std::cos(i * 0.157)), float(50 + 20 * std::sin(i * 0.157))});
    CHECK(lp_stroke_is_scribble(circle.data(), int(circle.size() / 2)) == 0);
    CHECK(lp_stroke_is_scribble(nullptr, 10) == 0);
    // bad input
    e.radius = 0;
    CHECK(lp_document_erase(doc, 0, tap, 1, &e, &changed) == LP_ERR_ARGUMENT);
    e.radius = 4;
    e.mode = 7;
    CHECK(lp_document_erase(doc, 0, tap, 1, &e, &changed) == LP_ERR_ARGUMENT);
    CHECK(lp_document_erase(doc, 0, tap, 0, nullptr, &changed) == LP_ERR_ARGUMENT);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

namespace {

// A hand-drawn stroke: the points of a path, with a small wobble.
std::vector<float> wobbly(const std::vector<std::pair<double, double>>& corners, bool closed, int perSide, double wobble,
                          uint32_t seed) {
    std::vector<float> out;
    auto rnd = [&] { return ((seed = seed * 1664525u + 1013904223u) >> 8) / double(1u << 24) - 0.5; };
    const size_t n = corners.size(), sides = closed ? n : n - 1;
    for (size_t s = 0; s < sides; ++s) {
        const auto [x0, y0] = corners[s];
        const auto [x1, y1] = corners[(s + 1) % n];
        for (int i = 0; i < perSide; ++i) {
            const double t = double(i) / perSide;
            out.push_back(float(x0 + t * (x1 - x0) + wobble * rnd()));
            out.push_back(float(y0 + t * (y1 - y0) + wobble * rnd()));
        }
    }
    const auto [ex, ey] = closed ? corners[0] : corners[n - 1];
    out.push_back(float(ex + wobble * rnd()));
    out.push_back(float(ey + wobble * rnd()));
    return out;
}

lp_shape fit(const std::vector<float>& a, const std::vector<float>* b = nullptr) {
    lp_ink_stroke s[2] = {{a.data(), nullptr, int(a.size() / 2)}, {b ? b->data() : nullptr, nullptr, b ? int(b->size() / 2) : 0}};
    lp_shape sh;
    lp_shape_init(&sh);
    CHECK(lp_fit_shape(s, b ? 2 : 1, 0, &sh) == LP_OK);
    return sh;
}

}  // namespace

TEST_CASE("edit: shapes from ink") {
    // a line, slightly wobbly
    lp_shape s = fit(wobbly({{10, 10}, {90, 40}}, false, 30, 1.5, 1));
    CHECK(s.kind == LP_SHAPE_LINE);
    CHECK(s.point_count == 2);
    CHECK(std::fabs(s.points[0] - 10) < 2 && std::fabs(s.points[3] - 40) < 2);
    // an arrow: a line and a head drawn on in the same stroke
    s = fit(wobbly({{10, 50}, {90, 50}, {80, 58}, {90, 50}, {80, 42}}, false, 12, 0.8, 2));
    CHECK(s.kind == LP_SHAPE_ARROW);
    CHECK(s.arrow_end == 1);
    CHECK(s.arrow_start == 0);
    // an arrow whose head is a second stroke, at the start
    {
        const std::vector<float> shaft = wobbly({{20, 20}, {80, 80}}, false, 20, 0.8, 3);
        const std::vector<float> head = wobbly({{30, 20}, {20, 20}, {20, 30}}, false, 6, 0.4, 4);
        s = fit(shaft, &head);
        CHECK(s.kind == LP_SHAPE_ARROW);
        CHECK(s.arrow_start == 1);
    }
    // a rectangle drawn level: its box
    s = fit(wobbly({{20, 20}, {80, 20}, {80, 60}, {20, 60}}, true, 20, 1.5, 5));
    CHECK(s.kind == LP_SHAPE_RECTANGLE);
    CHECK(s.level == 1);
    CHECK_MSG(std::fabs(s.x0 - 20) < 3 && std::fabs(s.x1 - 80) < 3 && std::fabs(s.y0 - 20) < 3 && std::fabs(s.y1 - 60) < 3,
              std::to_string(s.x0) + " " + std::to_string(s.y0) + " " + std::to_string(s.x1) + " " + std::to_string(s.y1));
    // a rectangle turned 30 degrees: four corners, not level
    {
        std::vector<std::pair<double, double>> c;
        const double a = 30 * 3.14159265358979 / 180;
        for (auto [u, v] : std::vector<std::pair<double, double>>{{-30, -15}, {30, -15}, {30, 15}, {-30, 15}})
            c.push_back({50 + u * std::cos(a) - v * std::sin(a), 50 + u * std::sin(a) + v * std::cos(a)});
        s = fit(wobbly(c, true, 20, 1, 6));
        CHECK(s.kind == LP_SHAPE_RECTANGLE);
        CHECK(s.level == 0);
        CHECK(s.point_count == 4);
    }
    // an ellipse
    {
        std::vector<std::pair<double, double>> c;
        for (int i = 0; i < 48; ++i) c.push_back({50 + 35 * std::cos(i * 6.2831853 / 48), 50 + 20 * std::sin(i * 6.2831853 / 48)});
        s = fit(wobbly(c, true, 2, 1.2, 7));
        CHECK(s.kind == LP_SHAPE_ELLIPSE);
        CHECK(s.level == 1);
        CHECK_MSG(std::fabs(s.x0 - 15) < 3 && std::fabs(s.x1 - 85) < 3 && std::fabs(s.y0 - 30) < 3 && std::fabs(s.y1 - 70) < 3,
                  std::to_string(s.x0) + " " + std::to_string(s.y0) + " " + std::to_string(s.x1) + " " + std::to_string(s.y1));
    }
    // a triangle and an open zigzag
    s = fit(wobbly({{50, 90}, {15, 20}, {85, 20}}, true, 20, 1, 8));
    CHECK(s.kind == LP_SHAPE_POLYGON);
    CHECK(s.point_count == 3);
    s = fit(wobbly({{10, 20}, {40, 70}, {70, 20}, {95, 70}}, false, 15, 0.8, 9));
    CHECK(s.kind == LP_SHAPE_POLYLINE);
    CHECK(s.point_count == 4);
    // a scrawl: nothing
    {
        std::vector<float> w;
        uint32_t seed = 10;
        auto rnd = [&] { return ((seed = seed * 1664525u + 1013904223u) >> 8) % 100; };
        for (int i = 0; i < 40; ++i) w.insert(w.end(), {float(rnd()), float(rnd())});
        CHECK(fit(w).kind == LP_SHAPE_NONE);
    }

    // stored: a level rectangle as a Square, a line with its arrow, a turned rectangle as a polygon
    const std::string pdf = twoPages(false);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    lp_markup m;
    std::memset(&m, 0, sizeof m);
    m.size = sizeof m;
    s = fit(wobbly({{20, 20}, {80, 20}, {80, 60}, {20, 60}}, true, 20, 1.5, 5));
    CHECK(lp_shape_markup(&s, &m) == LP_OK);
    CHECK(m.kind == LP_MARKUP_SQUARE);
    char id[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_markup(doc, 0, &m, id, sizeof id) == LP_OK);
    {
        bool red = false;  // the top side, somewhere about y 20
        for (int y = 16; y <= 24 && !red; ++y) red = reddish(pixelAt(doc, 0, 50, y));
        CHECK(red);
    }
    s = fit(wobbly({{10, 80}, {90, 80}, {80, 88}, {90, 80}, {80, 72}}, false, 12, 0.8, 2));
    lp_markup_init(&m, LP_MARKUP_LINE);
    m.color[0] = 0, m.color[2] = 1;  // the caller's colour is kept
    CHECK(lp_shape_markup(&s, &m) == LP_OK);
    CHECK(m.kind == LP_MARKUP_LINE && m.line_end == LP_LINE_END_OPEN_ARROW && m.color[2] == 1);
    CHECK(lp_document_add_markup(doc, 0, &m, id, sizeof id) == LP_OK);
    {
        bool blue = false;
        for (int y = 76; y <= 84 && !blue; ++y) blue = bluish(pixelAt(doc, 0, 50, y));
        CHECK(blue);
    }
    lp_shape none;
    lp_shape_init(&none);
    CHECK(lp_shape_markup(&none, &m) == LP_ERR_ARGUMENT);
    CHECK(lp_fit_shape(nullptr, 1, 0, &none) == LP_ERR_ARGUMENT);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("edit: handwritten notes made searchable") {
    const std::string pdf = twoPages(false);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    lp_ink_style st;
    lp_ink_style_init(&st);
    char ink[LP_ANNOT_ID_MAX], other[LP_ANNOT_ID_MAX];
    const float a[] = {10, 60, 30, 62, 50, 58, 70, 61};
    lp_ink_stroke s{a, nullptr, 4};
    CHECK(lp_document_add_ink(doc, 0, &s, 1, &st, ink, sizeof ink) == LP_OK);
    const float b[] = {10, 20, 60, 22};
    lp_ink_stroke s2{b, nullptr, 2};
    CHECK(lp_document_add_ink(doc, 0, &s2, 1, &st, other, sizeof other) == LP_OK);
    CHECK(lp_document_set_annot_contents(doc, 0, other, "my own comment") == LP_OK);
    // "Café con leche" over the first, "milk" over the second
    lp_ink_word w[3];
    const char* texts[3] = {"Café", "con", "leche"};
    for (int i = 0; i < 3; ++i) {
        lp_ink_word_init(&w[i]);
        w[i].text = texts[i];
        const double x0 = 10 + 22 * i, x1 = x0 + 18;
        w[i].quad = lp_quad{x0, 55, x1, 55, x1, 66, x0, 66};
    }
    CHECK(lp_document_set_ink_text(doc, 0, ink, w, 3) == LP_OK);
    lp_ink_word m1;
    lp_ink_word_init(&m1);
    m1.text = "milk";
    m1.quad = lp_quad{10, 15, 60, 15, 60, 27, 10, 27};
    CHECK(lp_document_set_ink_text(doc, 0, other, &m1, 1) == LP_OK);

    lp_page* pg = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &pg) == LP_OK);
    lp_annots* an = nullptr;
    CHECK(lp_page_annots(pg, &an) == LP_OK);
    // the comment: the words for the first; the second keeps its own
    int inkAt = -1, otherAt = -1;
    for (int i = 0; i < lp_annots_count(an); ++i) {
        lp_annot x;
        lp_annot_init(&x);
        lp_annots_get(an, i, &x);
        if (std::string(x.name) == ink) {
            inkAt = i;
            CHECK(std::string(x.contents) == "Café con leche");
        }
        if (std::string(x.name) == other) {
            otherAt = i;
            CHECK(std::string(x.contents) == "my own comment");
        }
    }
    lp_ink_word back[4];
    for (auto& x : back) lp_ink_word_init(&x);
    CHECK(lp_annots_ink_words(an, inkAt, back, 4) == 3);
    CHECK(std::string(back[2].text) == "leche");
    CHECK(std::fabs(back[2].quad.x0 - 54) < 1e-6);
    // found as lp_text_find finds: case and accents folded, spaces across words
    lp_ink_match mt[4];
    for (auto& x : mt) lp_ink_match_init(&x);
    CHECK(lp_annots_find(an, "cafe CON", nullptr, mt, 4) == 1);
    CHECK(mt[0].annot == inkAt && mt[0].first_word == 0 && mt[0].word_count == 2);
    CHECK(std::fabs(mt[0].quad.x0 - 10) < 1e-6 && std::fabs(mt[0].quad.x2 - 50) < 1e-6);
    CHECK(lp_annots_find(an, "milk", nullptr, mt, 4) == 1);
    CHECK(mt[0].annot == otherAt);
    lp_search_options so;
    lp_search_options_init(&so);
    so.match_diacritics = 1;
    CHECK(lp_annots_find(an, "cafe", &so, mt, 4) == 0);
    so.match_diacritics = 0;
    so.whole_word = 1;
    CHECK(lp_annots_find(an, "lech", &so, mt, 4) == 0);
    CHECK(lp_annots_find(an, "e", nullptr, mt, 0) == 3);  // Café, and leche twice: counted beyond cap
    lp_annots_close(an);
    lp_page_close(pg);

    // cleared: words and the comment they made go; the other's comment stays
    CHECK(lp_document_set_ink_text(doc, 0, ink, nullptr, 0) == LP_OK);
    CHECK(lp_document_set_ink_text(doc, 0, other, nullptr, 0) == LP_OK);
    CHECK(lp_page_load(doc, 0, nullptr, &pg) == LP_OK);
    CHECK(lp_page_annots(pg, &an) == LP_OK);
    CHECK(lp_annots_find(an, "milk", nullptr, mt, 4) == 0);
    for (int i = 0; i < lp_annots_count(an); ++i) {
        lp_annot x;
        lp_annot_init(&x);
        lp_annots_get(an, i, &x);
        if (std::string(x.name) == ink) CHECK((!x.contents || !*x.contents));
        if (std::string(x.name) == other) CHECK(std::string(x.contents) == "my own comment");
    }
    lp_annots_close(an);
    lp_page_close(pg);
    // undo brings the words back
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(lp_document_undo(doc, nullptr) == LP_OK);
    CHECK(lp_page_load(doc, 0, nullptr, &pg) == LP_OK);
    CHECK(lp_page_annots(pg, &an) == LP_OK);
    CHECK(lp_annots_find(an, "leche", nullptr, mt, 4) == 1);
    lp_annots_close(an);
    lp_page_close(pg);
    // only ink
    lp_markup sq;
    lp_markup_init(&sq, LP_MARKUP_SQUARE);
    sq.x0 = 10, sq.y0 = 10, sq.x1 = 20, sq.y1 = 20;
    char sid[LP_ANNOT_ID_MAX];
    CHECK(lp_document_add_markup(doc, 1, &sq, sid, sizeof sid) == LP_OK);
    CHECK(lp_document_set_ink_text(doc, 1, sid, &m1, 1) == LP_ERR_ARGUMENT);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

namespace {

// A page with two lines of 20-unit text (baselines at 80 and 50; every character 10 wide) and a line turned upright
// at x = 250.
std::string snapPage() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 4 0 R /Resources << /Font << /F 5 0 R >> >> >>");
    b.add(streamObj("", "BT /F 20 Tf 10 80 Td (Hello brave world) Tj ET BT /F 20 Tf 10 50 Td (second line here) Tj ET "
                        "BT /F 20 Tf 0 1 -1 0 250 20 Tm (upright) Tj ET"));
    std::string w = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /FirstChar 32 /LastChar 126 /Widths [";
    for (int c = 32; c <= 126; ++c) w += " 500";
    b.add(w + " ] >>");
    return b.build();
}

// A shaky stroke from (x0, y0) to (x1, y1): 'n' points with a deterministic wobble across it.
std::vector<float> shaky(double x0, double y0, double x1, double y1, double wobble, int n = 40, double waves = 0) {
    std::vector<float> p;
    const double len = std::hypot(x1 - x0, y1 - y0), nx = -(y1 - y0) / len, ny = (x1 - x0) / len;
    for (int i = 0; i < n; ++i) {
        const double t = double(i) / (n - 1);
        const double off = waves > 0 ? wobble * std::sin(t * waves * 2 * 3.14159265358979) : wobble * std::sin(i * 2.3) * 0.5;
        p.push_back(float(x0 + t * (x1 - x0) + off * nx));
        p.push_back(float(y0 + t * (y1 - y0) + off * ny));
    }
    return p;
}

std::string snapped(lp_text* t, const std::vector<float>& p, const lp_ink_snap_options* o, int* kind) {
    lp_ink_snap s;
    lp_ink_snap_init(&s);
    *kind = -1;
    if (lp_snap_ink_text(t, p.data(), int(p.size() / 2), o, &s) != LP_OK) return "(error)";
    *kind = s.kind;
    if (!s.kind) return "";
    char buf[64];
    lp_text_utf8(t, s.first, s.count, buf, sizeof buf);
    return buf;
}

}  // namespace

TEST_CASE("edit: ink that fits the text") {
    const std::string pdf = snapPage();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    lp_page* pg = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &pg) == LP_OK);
    lp_text* t = nullptr;
    CHECK(lp_page_text(pg, &t) == LP_OK);
    if (!t) return;
    int kind = 0;
    // A shaky underline under "brave", running a little into "world": the whole of brave, none of world.
    std::string got = snapped(t, shaky(72, 77.5, 135, 78.5, 1.2), nullptr, &kind);
    CHECK_MSG(kind == LP_MARKUP_UNDERLINE && got == "brave", got);
    // Drawn the other way round, slightly crooked: the same.
    got = snapped(t, shaky(135, 79, 72, 76.5, 1.2), nullptr, &kind);
    CHECK_MSG(kind == LP_MARKUP_UNDERLINE && got == "brave", got);
    // Through the middle of "world": struck out.
    got = snapped(t, shaky(132, 86, 178, 86.5, 1), nullptr, &kind);
    CHECK_MSG(kind == LP_MARKUP_STRIKEOUT && got == "world", got);
    // A wavy line under "Hello": squiggly.
    got = snapped(t, shaky(12, 77, 58, 77, 1.5, 80, 7), nullptr, &kind);
    CHECK_MSG(kind == LP_MARKUP_SQUIGGLY && got == "Hello", got);
    // A highlighter across "second", a pen as wide as the letters too.
    lp_ink_snap_options o;
    lp_ink_snap_options_init(&o);
    o.tool = LP_INK_SNAP_HIGHLIGHTER;
    got = snapped(t, shaky(12, 57, 68, 58, 1), &o, &kind);
    CHECK_MSG(kind == LP_MARKUP_HIGHLIGHT && got == "second", got);
    lp_ink_snap_options_init(&o);
    o.width = 14;
    got = snapped(t, shaky(12, 57, 68, 58, 1), &o, &kind);
    CHECK_MSG(kind == LP_MARKUP_HIGHLIGHT && got == "second", got);
    // Clipped to characters instead of words.
    lp_ink_snap_options_init(&o);
    o.by_char = 1;
    got = snapped(t, shaky(70, 78, 92, 78, 0.6), &o, &kind);
    CHECK_MSG(kind == LP_MARKUP_UNDERLINE && got == "bra", got);
    got = snapped(t, shaky(70, 78, 92, 78, 0.6), nullptr, &kind);
    CHECK_MSG(kind == LP_MARKUP_UNDERLINE && got == "brave", got);
    // Upright text: a stroke along it, just right of its baseline (the text's "below").
    got = snapped(t, shaky(252, 22, 252.5, 80, 0.8), nullptr, &kind);
    CHECK_MSG(kind == LP_MARKUP_UNDERLINE && got == "upright", got);
    // Kept as ink: between the lines, across them, too steep, a scribble, away from any text.
    CHECK(snapped(t, shaky(12, 66, 160, 66, 0.5), nullptr, &kind).empty() && kind == 0);
    CHECK(snapped(t, shaky(40, 40, 40, 95, 0.5), nullptr, &kind).empty() && kind == 0);
    CHECK(snapped(t, shaky(72, 70, 135, 90, 0.5), nullptr, &kind).empty() && kind == 0);
    const std::vector<float> scribble = {70, 78, 130, 79, 72, 78, 131, 80, 71, 79, 129, 78};
    CHECK(snapped(t, scribble, nullptr, &kind).empty() && kind == 0);
    CHECK(snapped(t, shaky(20, 150, 200, 150, 0.5), nullptr, &kind).empty() && kind == 0);
    // Bad arguments.
    lp_ink_snap s;
    lp_ink_snap_init(&s);
    const float one[] = {1, 2};
    CHECK(lp_snap_ink_text(t, one, 1, nullptr, &s) == LP_ERR_ARGUMENT);
    CHECK(lp_snap_ink_text(nullptr, one, 1, nullptr, &s) == LP_ERR_ARGUMENT);
    lp_ink_snap_options_init(&o);
    o.max_angle = 95;
    const std::vector<float> line = shaky(72, 78, 118, 78, 0.5);
    CHECK(lp_snap_ink_text(t, line.data(), int(line.size() / 2), &o, &s) == LP_ERR_ARGUMENT);

    // Into the document: the ink becomes an underline in its colour, in its place; undone back to the same ink.
    lp_ink_style st;
    lp_ink_style_init(&st);
    st.color[0] = 0, st.color[1] = 0, st.color[2] = 1;
    char before[LP_ANNOT_ID_MAX], ink[LP_ANNOT_ID_MAX], after[LP_ANNOT_ID_MAX], mk[LP_ANNOT_ID_MAX], back[LP_ANNOT_ID_MAX];
    const float dot[] = {5, 5, 8, 8};
    lp_ink_stroke sd{dot, nullptr, 2};
    CHECK(lp_document_add_ink(doc, 0, &sd, 1, &st, before, sizeof before) == LP_OK);
    lp_ink_stroke sk{line.data(), nullptr, int(line.size() / 2)};
    CHECK(lp_document_add_ink(doc, 0, &sk, 1, &st, ink, sizeof ink) == LP_OK);
    CHECK(lp_document_add_ink(doc, 0, &sd, 1, &st, after, sizeof after) == LP_OK);
    lp_ink_snap_init(&s);
    CHECK(lp_snap_ink_text(t, line.data(), int(line.size() / 2), nullptr, &s) == LP_OK);
    CHECK(s.kind == LP_MARKUP_UNDERLINE && s.quad_count == 1 && s.margin > 0.15);
    CHECK(lp_document_snap_ink(doc, 0, ink, &s, mk, sizeof mk) == LP_OK);
    auto list = annots(doc, 0);
    CHECK(list.size() == 3 && list[1].first == "Underline" && list[1].second == mk && list[2].second == after);
    {
        lp_page* p2 = nullptr;
        CHECK(lp_page_load(doc, 0, nullptr, &p2) == LP_OK);
        lp_annots* an = nullptr;
        CHECK(lp_page_annots(p2, &an) == LP_OK);
        lp_annot x;
        lp_annot_init(&x);
        CHECK(lp_annots_get(an, 1, &x) == LP_OK);
        CHECK(x.quad_count == 1 && x.has_color && x.color[2] > 0.99f && x.color[0] < 0.01f);
        CHECK(lp_annots_snapped(an, 1) == 1 && lp_annots_snapped(an, 0) == 0 && lp_annots_snapped(an, 9) == 0);
        lp_annots_close(an);
        lp_page_close(p2);
    }
    // Only a markup from ink unsnaps; kind 0 does not snap.
    CHECK(lp_document_unsnap_ink(doc, 0, before, back, sizeof back) == LP_ERR_ARGUMENT);
    lp_ink_snap none;
    lp_ink_snap_init(&none);
    CHECK(lp_document_snap_ink(doc, 0, before, &none, back, sizeof back) == LP_ERR_ARGUMENT);
    // Saved and opened again, the ink still inside.
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/edit-snap.pdf";
    CHECK(lp_document_save_copy(doc, path.c_str(), 0) == LP_OK);
    lp_document* again = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &again) == LP_OK);
    if (again) {
        CHECK(lp_document_unsnap_ink(again, 0, mk, back, sizeof back) == LP_OK);
        CHECK(std::string(back) == ink);
        list = annots(again, 0);
        CHECK(list.size() == 3 && list[1].first == "Ink" && list[1].second == ink);
        lp_document_close(again);
    }
    // Undo takes the snap back; redo makes it again.
    int up = -1;
    CHECK(lp_document_undo(doc, &up) == LP_OK && up == 0);
    list = annots(doc, 0);
    CHECK(list.size() == 3 && list[1].first == "Ink" && list[1].second == ink);
    CHECK(lp_document_redo(doc, &up) == LP_OK);
    CHECK(annots(doc, 0)[1].first == "Underline");
    CHECK(lp_document_unsnap_ink(doc, 0, mk, back, sizeof back) == LP_OK && std::string(back) == ink);
    CHECK(annots(doc, 0)[1].first == "Ink");
    lp_text_close(t);
    lp_page_close(pg);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("edit: a region renders the same whatever the page box around it") {
    // Hatching of thin lines, packed more and more tightly, on a landscape page; the same page with its media box
    // 20 units taller. The region of the first page renders bit for bit alike on both.
    std::string content = "0 0 0 RG 0.3 w ";
    char buf[96];
    for (int g = 0; g < 60; ++g) {
        const double x0 = 40 + (g % 10) * 230, y0 = 60 + (g / 10) * 260, gap = 0.6 + 0.37 * g;
        for (double y = y0; y < y0 + 200; y += gap) {
            std::snprintf(buf, sizeof buf, "%.3f %.3f m %.3f %.3f l ", x0, y, x0 + 180 + g, y + 7.3);
            content += buf;
        }
        content += "S ";
    }
    auto pageWith = [&](const char* media) {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add(std::string("<< /Type /Page /Parent 2 0 R /MediaBox [") + media + "] /Contents 4 0 R >>");
        b.add(streamObj("", content));
        return b.build();
    };
    auto renderTop = [](const std::string& pdf, std::vector<uint32_t>& px) {
        lp_context* ctx = nullptr;
        lp_context_create(nullptr, &ctx);
        lp_document* doc = nullptr;
        lp_page* pg = nullptr;
        bool ok = lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK &&
                  lp_page_load(doc, 0, nullptr, &pg) == LP_OK;
        const int w = 1200, h = 848;
        px.assign(size_t(w) * h, 0xffffffffu);
        if (ok) {
            lp_bitmap bm{px.data(), w, h, size_t(w) * 4, LP_RGBA8};
            lp_render_params rp;
            lp_render_params_init(&rp);
            const double s = 1200.0 / 2384, m[6] = {s, 0, 0, -s, 0, 1684 * s};
            std::memcpy(rp.matrix, m, sizeof m);
            ok = lp_page_render(pg, &rp, &bm) == LP_OK;
        }
        lp_page_close(pg);
        lp_document_close(doc);
        lp_context_destroy(ctx);
        return ok;
    };
    std::vector<uint32_t> a, b;
    CHECK(renderTop(pageWith("0 0 2384 1684"), a));
    CHECK(renderTop(pageWith("0 0 2384 1704"), b));
    size_t differ = 0;
    for (size_t i = 0; i < a.size() && i < b.size(); ++i) differ += a[i] != b[i];
    CHECK_MSG(differ == 0, std::to_string(differ) + " pixels differ");
}
