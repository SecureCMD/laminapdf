// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Editing through the C API: ink annotations added, restyled and removed, and incremental saves.
#include <laminapdf/laminapdf.h>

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

using namespace lamina::test;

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
        const std::string path = std::string(LAMINA_TEST_TMP_DIR) + "/edit-ink.pdf";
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
        const std::string other = std::string(LAMINA_TEST_TMP_DIR) + "/edit-ink-copy.pdf";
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

TEST_CASE("edit: documents that take no edits") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_ink_style st;
    lp_ink_style_init(&st);
    lp_ink_stroke s{kLine, nullptr, 3};
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, kPdfAes256, sizeof kPdfAes256, "user", nullptr, nullptr, &doc) == LP_OK);
    CHECK(lp_document_add_ink(doc, 0, &s, 1, &st, nullptr, 0) == LP_ERR_READ_ONLY);
    lp_document_close(doc);
    // Broken cross-reference data: repaired on open, so not edited.
    std::string pdf = twoPages(false);
    pdf.replace(pdf.find("startxref") + 10, 1, "9");
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    CHECK(lp_document_add_ink(doc, 0, &s, 1, &st, nullptr, 0) == LP_ERR_READ_ONLY);
    CHECK(!lp_document_is_dirty(doc));
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

#ifndef _WIN32
TEST_CASE("edit: saved through a descriptor") {
    const std::string original = twoPages(true);
    const std::string path = std::string(LAMINA_TEST_TMP_DIR) + "/edit-fd.pdf";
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
