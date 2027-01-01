// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The C API: passwords, and one page rendered from many threads at once.
#include <deque>
#include <leyendapdf/leyendapdf.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <fstream>
#include <string>
#include <chrono>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#include "check.h"
#include "fixtures/asic_container.inc"
#include "fixtures/generated.inc"
#include "fixtures/sign_pki.inc"
#include "pdf_builder.h"
#include "open_options.h"
#include "cpu/big_stack.h"
#include "io/zip.h"
#include "sign/cms.h"

using namespace leyenda::test;

#define REQUIRE(cond)                       \
    do {                                    \
        const bool required_ = bool(cond);  \
        CHECK(required_);                   \
        if (!required_) return;             \
    } while (0)

namespace {

std::vector<uint32_t> render(const lp_page* page, int w, int h, const double m[6], int threads) {
    std::vector<uint32_t> px(size_t(w) * h);
    lp_bitmap b{px.data(), w, h, size_t(w) * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    std::memcpy(rp.matrix, m, sizeof rp.matrix);
    rp.threads = threads;
    if (lp_page_render(page, &rp, &b) != LP_OK) px.clear();
    return px;
}

}  // namespace

TEST_CASE("c api: a page fills a bitmap of a given size exactly") {
    // 150 x 14400 units: 992 px tall makes 10.33 px wide, rounded to 10; the height must stay 992.
    for (const int rot : {0, 90, 180, 270}) {
        PdfBuilder pb;
        pb.add("<< /Type /Catalog /Pages 2 0 R >>");
        pb.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        pb.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 150 14400] /Rotate " + std::to_string(rot) +
               " /Contents 4 0 R >>");
        pb.add(streamObj("", "0 0 1 rg 0 0 150 14400 re f 1 0 0 rg 0 0 150 300 re f"));
        const std::string pdf = pb.build();
        lp_context* ctx = nullptr;
        CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
        lp_document* doc = nullptr;
        CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
        lp_page* page = nullptr;
        CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
        if (!page) return;
        lp_page_box box;
        lp_page_box_init(&box);
        lp_page_get_box(page, &box);
        const bool side = rot == 90 || rot == 270;
        const int w = side ? 992 : 10, h = side ? 10 : 992;
        double m[6];
        lp_fit_matrix_size(&box, w, h, m);
        // the box's corners land on the bitmap's
        double lo[2] = {1e9, 1e9}, hi[2] = {-1e9, -1e9};
        for (double x : {0.0, 150.0})
            for (double y : {0.0, 14400.0}) {
                const double u = m[0] * x + m[2] * y + m[4], v = m[1] * x + m[3] * y + m[5];
                lo[0] = std::min(lo[0], u), hi[0] = std::max(hi[0], u), lo[1] = std::min(lo[1], v), hi[1] = std::max(hi[1], v);
            }
        CHECK_MSG(std::fabs(lo[0]) < 1e-6 && std::fabs(lo[1]) < 1e-6, std::to_string(rot));
        CHECK_MSG(std::fabs(hi[0] - w) < 1e-6 && std::fabs(hi[1] - h) < 1e-6, std::to_string(rot));
        // every pixel is the page's; the red strip at its foot is where the page's rotation puts it
        const std::vector<uint32_t> px = render(page, w, h, m, 1);
        CHECK(px.size() == size_t(w) * size_t(h));
        if (px.size() != size_t(w) * size_t(h)) return;
        size_t white = 0;
        for (uint32_t c : px) white += (c & 0xffffff) == 0xffffff;
        CHECK_MSG(white == 0, std::to_string(rot));
        const int fx = rot == 90 ? 0 : rot == 270 ? w - 1 : w / 2, fy = rot == 0 ? h - 1 : rot == 180 ? 0 : h / 2;
        CHECK_MSG((px[size_t(fy) * size_t(w) + size_t(fx)] & 0xffffff) == 0x0000ff, std::to_string(rot));  // RGBA8: red first
        lp_page_close(page);
        lp_document_close(doc);
        lp_context_destroy(ctx);
    }
    double m[6] = {1, 2, 3, 4, 5, 6};
    lp_fit_matrix_size(nullptr, 10, 10, m);
    CHECK(m[0] == 1);  // untouched on bad arguments
}

TEST_CASE("c api: tiles drawn with a shifted matrix match the whole page") {
    // Slanted bars, edges drawn either way round, stroked slanted lines of several widths and hairlines, all
    // crossing many tiles. Each tile is drawn as a view draws it: the page's matrix moved by the tile's corner.
    // Scale 1 and whole-pixel moves keep every point exact, so any difference comes from the tile's edges.
    std::string content = "0 0 0 rg ";
    char buf[160];
    for (int i = 0; i < 6; ++i) {  // apart from each other: no two shapes meet
        const double y = 190 - 24 * i, rise = 1.0 + 1.5 * i, h = 1.0 + 0.5 * i;
        std::snprintf(buf, sizeof buf, "10 %.2f m 190 %.2f l 190 %.2f l 10 %.2f l h f ", y, y + rise, y + rise + h,
                      y + h);
        content += buf;
        std::snprintf(buf, sizeof buf, "190 %.2f m 10 %.2f l 10 %.2f l 190 %.2f l h f ", y - 8, y - 8 + rise / 3,
                      y - 6 + rise / 3, y - 6);
        content += buf;
    }
    content += "0.2 0.3 0.8 RG ";
    const double widths[] = {0, 0.25, 0.75, 1.5, 3, 6};
    for (int i = 0; i < 6; ++i) {
        std::snprintf(buf, sizeof buf, "%.2f w 2 %.2f m 198 %.2f l S ", widths[i], 50.0 - 8 * i, 56 - 7.5 * i);
        content += buf;
    }
    PdfBuilder pb;
    pb.add("<< /Type /Catalog /Pages 2 0 R >>");
    pb.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    pb.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 4 0 R >>");
    pb.add(streamObj("", content));
    const std::string pdf = pb.build();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    lp_page* page = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
    if (!page) return;
    const int W = 200, H = 200;
    const double m[6] = {1, 0, 0, -1, 0, 200};
    const std::vector<uint32_t> whole = render(page, W, H, m, 1);
    CHECK(whole.size() == size_t(W) * H);
    for (const int t : {13, 37, 64}) {
        const int th = t * 2 / 3 + 1;
        size_t differ = 0;
        for (int ty = 0; ty < H; ty += th)
            for (int tx = 0; tx < W; tx += t) {
                const int w = std::min(t, W - tx), h = std::min(th, H - ty);
                const double tm[6] = {m[0], m[1], m[2], m[3], m[4] - tx, m[5] - ty};
                const std::vector<uint32_t> tile = render(page, w, h, tm, 1);
                CHECK(tile.size() == size_t(w) * h);
                if (tile.size() != size_t(w) * h || whole.size() != size_t(W) * H) continue;
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x)
                        differ += tile[size_t(y) * w + x] != whole[size_t(ty + y) * W + tx + x];
            }
        CHECK_MSG(differ == 0, std::to_string(t) + " px tiles: " + std::to_string(differ) + " pixels differ");
    }
    lp_page_close(page);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: passwords") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    if (!ctx) return;
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, kPdfAes256, sizeof kPdfAes256, nullptr, nullptr, nullptr, &doc) ==
          LP_ERR_PASSWORD);
    CHECK(doc == nullptr);
    CHECK(lp_document_open_memory(ctx, kPdfAes256, sizeof kPdfAes256, Password("wrong"), nullptr, nullptr, &doc) ==
          LP_ERR_PASSWORD);
    for (const char* pw : {"user", "owner"}) {
        CHECK(lp_document_open_memory(ctx, kPdfAes256, sizeof kPdfAes256, Password(pw), nullptr, nullptr, &doc) == LP_OK);
        lp_document_info info;
        lp_document_info_init(&info);
        CHECK(lp_document_get_info(doc, &info) == LP_OK);
        CHECK(info.encrypted == 1);
        CHECK(info.permissions != -1);
        lp_document_close(doc);
        doc = nullptr;
    }
    lp_context_destroy(ctx);
}

TEST_CASE("c api: one page rendered from many threads gives the single-threaded image") {
    // Many small shapes spread over the page, so that tiles query the spatial index.
    std::string content;
    for (int i = 0; i < 400; ++i) {
        const int x = (i * 37) % 580, y = (i * 53) % 780;
        content += std::to_string(i % 3 == 0) + " " + std::to_string(i % 3 == 1) + " " + std::to_string(i % 3 == 2) +
                   " rg " + std::to_string(x) + " " + std::to_string(y) + " 9 7 re f\n";
    }
    PdfBuilder pb;
    pb.add("<< /Type /Catalog /Pages 2 0 R >>");
    pb.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    pb.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R >>");
    pb.add(streamObj("", content));
    const std::string pdf = pb.build();

    lp_context* ctx = nullptr;
    lp_context_options co;
    lp_context_options_init(&co);
    co.cache_budget = 1;  // trim after every render, while other threads render
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    lp_page* page = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
    if (!page) return;
    lp_document_close(doc);

    lp_page_box box;
    lp_page_box_init(&box);
    lp_page_get_box(page, &box);
    // A zoomed view, cut into 4 x 4 tiles of 150 x 200 pixels.
    double m[6];
    lp_fit_matrix(&box, 600, 2.0, m);
    std::vector<std::vector<uint32_t>> ref(16), got(16);
    auto tileMatrix = [&](int t, double out[6]) {
        std::memcpy(out, m, sizeof m);
        out[4] -= 150.0 * (t % 4);
        out[5] -= 200.0 * (t / 4);
    };
    for (int t = 0; t < 16; ++t) {
        double tm[6];
        tileMatrix(t, tm);
        ref[size_t(t)] = render(page, 150, 200, tm, 1);
    }
    for (int round = 0; round < 3; ++round) {
        std::vector<std::thread> th;
        for (int t = 0; t < 16; ++t)
            th.emplace_back([&, t] {
                double tm[6];
                tileMatrix(t, tm);
                got[size_t(t)] = render(page, 150, 200, tm, 2);
            });
        for (auto& x : th) x.join();
        int same = 0;
        for (int t = 0; t < 16; ++t) same += !ref[size_t(t)].empty() && got[size_t(t)] == ref[size_t(t)];
        CHECK_EQ(same, 16);
    }
    lp_page_close(page);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: document fingerprint") {
    auto make = [](size_t pad, char fill) {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>");
        b.add(streamObj("", std::string(pad, fill)));
        return b.build();
    };
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    auto print = [&](const std::string& bytes) {
        lp_document* doc = nullptr;
        std::string out;
        if (lp_document_open_memory(ctx, bytes.data(), bytes.size(), nullptr, nullptr, nullptr, &doc) == LP_OK) {
            char fp[65];
            std::memset(fp, 'x', sizeof fp);
            if (lp_document_fingerprint(doc, fp) == LP_OK) out = fp;
            char again[65];
            CHECK(lp_document_fingerprint(doc, again) == LP_OK && out == again);
            lp_document_close(doc);
        }
        return out;
    };
    for (size_t pad : {size_t(10), size_t(3) << 20}) {
        const std::string a = make(pad, 'a');
        const std::string fa = print(a);
        CHECK(fa.size() == 64);
        CHECK(fa.find_first_not_of("0123456789abcdef") == std::string::npos);
        CHECK(print(a) == fa);                 // the same bytes in another document
        CHECK(print(make(pad, 'b')) != fa);    // other content of the same size
        CHECK(print(make(pad + 1, 'a')) != fa);  // another size
        std::string head = a, tail = a;
        head[20] ^= 1;
        tail[tail.size() - 30] ^= 1;
        CHECK(print(head) != fa);
        CHECK(print(tail) != fa);
        // an incremental update appended to the file
        CHECK(print(a + "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n") != fa);
    }
    // a file and the same bytes in memory
    const std::string a = make(1000, 'z');
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/fingerprint.pdf";
    {
        std::ofstream f(path, std::ios::binary);
        f.write(a.data(), static_cast<std::streamsize>(a.size()));
    }
    lp_document* doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    char fp[65] = "";
    CHECK(lp_document_fingerprint(doc, fp) == LP_OK && print(a) == fp);
    CHECK(lp_document_fingerprint(doc, nullptr) == LP_ERR_ARGUMENT);
    lp_document_close(doc);
    std::remove(path.c_str());
    lp_context_destroy(ctx);
}

TEST_CASE("c api: whether the file changed since it was opened") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] >>");
    const std::string pdf = b.build();
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/file-state.pdf";
    auto save = [&](const std::string& p, const std::string& bytes) {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    };
    save(path, pdf);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    CHECK(lp_document_file_state(doc) == LP_FILE_UNCHANGED);
    CHECK(lp_document_file_state(nullptr) == LP_FILE_UNKNOWN);
    lp_document* mem = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &mem) == LP_OK);
    CHECK(lp_document_file_state(mem) == LP_FILE_UNKNOWN);
    lp_document_close(mem);
#ifndef _WIN32
    {
        std::ofstream f(path, std::ios::binary | std::ios::app);
        f << "% more\n";
    }
    CHECK(lp_document_file_state(doc) == LP_FILE_CHANGED);
    lp_document_close(doc);
    // Another file of the same size put in its place.
    save(path, pdf);
    CHECK(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    save(path + ".new", pdf);
    CHECK(std::rename((path + ".new").c_str(), path.c_str()) == 0);
    CHECK(lp_document_file_state(doc) == LP_FILE_CHANGED);
    std::remove(path.c_str());
    CHECK(lp_document_file_state(doc) == LP_FILE_MISSING);
    lp_document_close(doc);
    // By descriptor, closed after opening.
    save(path, pdf);
    const int fd = open(path.c_str(), O_RDONLY);
    CHECK(fd >= 0);
    CHECK(lp_document_open_fd(ctx, fd, nullptr, &doc) == LP_OK);
    close(fd);
    CHECK(lp_document_file_state(doc) == LP_FILE_UNCHANGED);
    {
        std::ofstream f(path, std::ios::binary | std::ios::app);
        f << "% more\n";
    }
    CHECK(lp_document_file_state(doc) == LP_FILE_CHANGED);
    std::remove(path.c_str());
    CHECK(lp_document_file_state(doc) == LP_FILE_MISSING);
#endif
    lp_document_close(doc);
    std::remove(path.c_str());
    lp_context_destroy(ctx);
}

namespace {

// A row of 10 x 10 slots across a page 'slots' wide: 'k' where slot i is drawn (black), 'w' where it is blank.
std::string slotRow(const lp_page* page, int slots, const lp_layers* layers = nullptr) {
    const int w = slots * 10;
    std::vector<uint8_t> px(size_t(w) * 10 * 4);
    lp_bitmap b{px.data(), w, 10, size_t(w) * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {1, 0, 0, -1, 0, 10};
    std::memcpy(rp.matrix, m, sizeof m);
    rp.layers = layers;
    if (lp_page_render(page, &rp, &b) != LP_OK) return "";
    std::string s;
    for (int i = 0; i < slots; ++i) s += px[size_t(5 * w + i * 10 + 5) * 4] < 128 ? 'k' : 'w';
    return s;
}

struct AnnotCase {
    const char* subtype;
    int flags;
};

// Annotation flags: Hidden 2, Print 4, NoView 32.
const AnnotCase kAnnotCases[] = {
    {"Square", 0},  {"Square", 2},  {"Square", 4},  {"Square", 6},  {"Square", 32}, {"Square", 34},
    {"Square", 36}, {"Square", 38}, {"Widget", 0},  {"Widget", 4},  {"Widget", 36}, {"Widget", 6},
    {"Popup", 4},   {"Popup", 0},
};
constexpr int kAnnotSlots = int(sizeof kAnnotCases / sizeof kAnnotCases[0]);

// One annotation per slot, each drawing a black square through its appearance.
std::string annotsPdf() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    std::string annots;
    for (int i = 0; i < kAnnotSlots; ++i) annots += std::to_string(5 + i) + " 0 R ";
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 " + std::to_string(kAnnotSlots * 10) +
          " 10] /Annots [" + annots + "] >>");
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 10 10]", "0 g 0 0 10 10 re f"));
    for (int i = 0; i < kAnnotSlots; ++i) {
        const int x = i * 10;
        b.add(std::string("<< /Type /Annot /Subtype /") + kAnnotCases[i].subtype + " /Rect [" + std::to_string(x) +
              " 0 " + std::to_string(x + 10) + " 10] /F " + std::to_string(kAnnotCases[i].flags) +
              " /AP << /N 4 0 R >> >>");
    }
    return b.build();
}

std::string expectedAnnots(int intent, int filter) {
    std::string s;
    for (const AnnotCase& c : kAnnotCases) {
        const int f = c.flags;
        bool drawn = intent == LP_INTENT_VIEW ? (f & (2 | 32)) == 0 : (f & (2 | 4)) == 4;
        if (std::string(c.subtype) == "Popup" || filter == LP_ANNOTS_NONE) drawn = false;
        if (filter == LP_ANNOTS_FORMS && std::string(c.subtype) != "Widget") drawn = false;
        s += drawn ? 'k' : 'w';
    }
    return s;
}

}  // namespace

TEST_CASE("c api: annotations drawn by intent and filter") {
    const std::string pdf = annotsPdf();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;

    // The defaults: the view intent with every annotation, as without options.
    lp_page* page = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
    const std::string byDefault = slotRow(page, kAnnotSlots);
    CHECK_EQ(byDefault, expectedAnnots(LP_INTENT_VIEW, LP_ANNOTS_ALL));
    CHECK_EQ(byDefault, "kwkwwwwwkkww" "ww");
    lp_page_close(page);

    for (int intent : {LP_INTENT_VIEW, LP_INTENT_PRINT, LP_INTENT_EXPORT})
        for (int filter : {LP_ANNOTS_NONE, LP_ANNOTS_ALL, LP_ANNOTS_FORMS}) {
            lp_load_options lo;
            lp_load_options_init(&lo);
            lo.intent = intent;
            lo.annotations = filter;
            page = nullptr;
            CHECK(lp_page_load(doc, 0, &lo, &page) == LP_OK);
            if (!page) continue;
            CHECK_EQ(slotRow(page, kAnnotSlots), expectedAnnots(intent, filter));
            lp_page_close(page);
        }
    CHECK_EQ(expectedAnnots(LP_INTENT_PRINT, LP_ANNOTS_ALL), "wwkwwwkwwkkw" "ww");

    // The annotation list is not filtered: it reports the Print flag.
    page = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
    lp_annots* list = nullptr;
    CHECK(lp_page_annots(page, &list) == LP_OK);
    CHECK_EQ(lp_annots_count(list), kAnnotSlots);
    lp_annot a;
    lp_annot_init(&a);
    CHECK(lp_annots_get(list, 2, &a) == LP_OK);
    CHECK_EQ(a.flags, uint32_t(LP_ANNOT_PRINT));
    lp_annots_close(list);
    lp_page_close(page);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

namespace {

// Five layers, one black square each: A (View OFF, Print ON), B (Print OFF), C (off by default, Export ON),
// D (no usage), L (locked, Print OFF). The default configuration's /AS applies each event's category to all
// of them; configuration "Alt" turns everything on and B off for printing.
std::string usagePdf(bool autoState) {
    const std::string all = "[5 0 R 6 0 R 7 0 R 8 0 R 9 0 R]";
    std::string as;
    if (autoState)
        as = "/AS [<< /Event /View /OCGs " + all + " /Category [/View] >> << /Event /Print /OCGs " + all +
             " /Category [/Print] >> << /Event /Export /OCGs " + all + " /Category [/Export] >>]";
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs " + all + " /D << /OFF [7 0 R] /Locked [9 0 R] " +
          as +
          " >> /Configs [<< /Name (Alt) /BaseState /ON "
          "/AS [<< /Event /Print /OCGs [6 0 R] /Category [/Print] >>] >>] >> >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 50 10] /Contents 4 0 R /Resources << "
          "/Properties << /A 5 0 R /B 6 0 R /C 7 0 R /D 8 0 R /L 9 0 R >> >> >>");
    std::string content;
    const char* names[] = {"A", "B", "C", "D", "L"};
    for (int i = 0; i < 5; ++i)
        content += std::string("/OC /") + names[i] + " BDC 0 g " + std::to_string(i * 10) + " 0 10 10 re f EMC\n";
    b.add(streamObj("", content));
    b.add("<< /Type /OCG /Name (A) /Usage << /View << /ViewState /OFF >> /Print << /PrintState /ON >> >> >>");
    b.add("<< /Type /OCG /Name (B) /Usage << /Print << /PrintState /OFF >> >> >>");
    b.add("<< /Type /OCG /Name (C) /Usage << /Export << /ExportState /ON >> >> >>");
    b.add("<< /Type /OCG /Name (D) >>");
    b.add("<< /Type /OCG /Name (L) /Usage << /Print << /PrintState /OFF >> >> >>");
    return b.build();
}

std::string loadAndShow(lp_document* doc, int intent, const lp_layers* layers = nullptr) {
    lp_load_options lo;
    lp_load_options_init(&lo);
    lo.intent = intent;
    lp_page* page = nullptr;
    if (lp_page_load(doc, 0, &lo, &page) != LP_OK) return "";
    std::string s = slotRow(page, 5, layers);
    lp_page_close(page);
    return s;
}

}  // namespace

TEST_CASE("c api: layer visibility by intent") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);

    // Without /AS every intent shows the default configuration.
    const std::string plain = usagePdf(false);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, plain.data(), plain.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    for (int intent : {LP_INTENT_VIEW, LP_INTENT_PRINT, LP_INTENT_EXPORT})
        CHECK_EQ(loadAndShow(doc, intent), "kkwkk");
    lp_layers* L = nullptr;
    CHECK(lp_document_layers(doc, &L) == LP_OK);
    CHECK(lp_layers_apply_intent(L, LP_INTENT_PRINT) == LP_OK);
    CHECK_EQ(loadAndShow(doc, LP_INTENT_VIEW, L), "kkwkk");
    lp_layers_close(L);
    lp_document_close(doc);

    const std::string pdf = usagePdf(true);
    doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    // Renders without layers follow the page's intent.
    CHECK_EQ(loadAndShow(doc, LP_INTENT_VIEW), "wkwkk");
    CHECK_EQ(loadAndShow(doc, LP_INTENT_PRINT), "kwwkw");
    CHECK_EQ(loadAndShow(doc, LP_INTENT_EXPORT), "kkkkk");

    L = nullptr;
    CHECK(lp_document_layers(doc, &L) == LP_OK);
    if (!L) return;
    CHECK_EQ(lp_layers_count(L), 5);
    lp_layer x;
    lp_layer_init(&x);
    auto visible = [&] {
        std::string s;
        for (int i = 0; i < lp_layers_count(L); ++i) {
            lp_layers_get(L, i, &x);
            s += x.visible ? '1' : '0';
        }
        return s;
    };
    CHECK_EQ(visible(), "01011");  // initially the view intent
    lp_page* page = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
    if (!page) return;
    CHECK_EQ(slotRow(page, 5, L), "wkwkk");

    // A page loaded for viewing, drawn with the layer states of other intents.
    CHECK(lp_layers_apply_intent(L, LP_INTENT_PRINT) == LP_OK);
    CHECK_EQ(visible(), "10010");
    CHECK_EQ(slotRow(page, 5, L), "kwwkw");
    lp_layers_get(L, 4, &x);
    CHECK(x.locked == 1 && x.visible == 0);  // the automatic state applies to a locked layer
    CHECK(lp_layers_apply_intent(L, LP_INTENT_EXPORT) == LP_OK);
    CHECK_EQ(slotRow(page, 5, L), "kkkkk");

    // User choices after an intent, and back to the intent's defaults.
    CHECK(lp_layers_apply_intent(L, LP_INTENT_PRINT) == LP_OK);
    CHECK(lp_layers_set_visible(L, 1, 1) == LP_OK);
    CHECK(lp_layers_set_visible(L, 3, 0) == LP_OK);
    CHECK_EQ(slotRow(page, 5, L), "kkwww");
    CHECK(lp_layers_apply_config(L, -1) == LP_OK);
    CHECK_EQ(slotRow(page, 5, L), "kwwkw");

    // An alternate configuration with its automatic states for the object's intent.
    CHECK(lp_layers_apply_config(L, 0) == LP_OK);
    CHECK_EQ(slotRow(page, 5, L), "kwkkk");
    CHECK(lp_layers_apply_intent(L, LP_INTENT_VIEW) == LP_OK);
    CHECK(lp_layers_apply_config(L, 0) == LP_OK);
    CHECK_EQ(slotRow(page, 5, L), "kkkkk");
    CHECK(lp_layers_apply_config(L, -1) == LP_OK);
    CHECK_EQ(slotRow(page, 5, L), "wkwkk");

    // Out-of-range intents change nothing.
    CHECK(lp_layers_apply_intent(L, 3) == LP_ERR_ARGUMENT);
    CHECK(lp_layers_apply_intent(L, -1) == LP_ERR_ARGUMENT);
    CHECK_EQ(visible(), "01011");
    lp_load_options lo;
    lp_load_options_init(&lo);
    lo.intent = 7;
    lp_page* bad = nullptr;
    CHECK(lp_page_load(doc, 0, &lo, &bad) == LP_ERR_ARGUMENT);
    CHECK(bad == nullptr);

    lp_page_close(page);
    lp_layers_close(L);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

namespace {

// Four 10 x 10 slots: black, red, a blue image, and the page's white; under it a mid grey band for the dither.
std::string looksPdf() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Contents 4 0 R "
          "/Resources << /XObject << /Im0 5 0 R >> >> >>");
    b.add(streamObj("", "0 g 0 10 10 10 re f 1 0 0 rg 10 10 10 10 re f q 10 0 0 10 20 10 cm /Im0 Do Q "
                        "0.5 g 0 0 40 10 re f"));
    b.add(streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceRGB /BitsPerComponent 8",
                    std::string("\x00\x00\xff", 3)));
    return b.build();
}

struct LookRender {
    std::vector<uint8_t> px;
    lp_status status = LP_OK;
    uint32_t at(int x, int y) const {  // 0xRRGGBB at a pixel of the 40 x 20 page
        const uint8_t* p = &px[(size_t(y) * 40 + x) * 4];
        return uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2];
    }
};

LookRender renderLook(const lp_page* page, const std::function<void(lp_render_params&)>& set, int x0 = 0, int w = 40,
                      LookRender* into = nullptr) {
    LookRender r;
    LookRender& out = into ? *into : r;
    out.px.resize(size_t(40) * 20 * 4);
    lp_bitmap b{out.px.data() + size_t(x0) * 4, w, 20, size_t(40) * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {1, 0, 0, -1, double(-x0), 20};
    std::memcpy(rp.matrix, m, sizeof m);
    set(rp);
    out.status = lp_page_render(page, &rp, &b);
    return r;
}

}  // namespace

namespace {

// Renders page 0 of 'pdf' at one pixel per unit, w x h, columns x0 .. x0 + cols - 1 only (the rest stays 0).
std::vector<uint32_t> renderPart(lp_document* doc, int w, int h, int x0, int cols,
                                 const std::function<void(lp_render_params&)>& set, lp_status* st = nullptr) {
    std::vector<uint32_t> px(size_t(w) * h);
    lp_page* page = nullptr;
    if (lp_page_load(doc, 0, nullptr, &page) != LP_OK) return px;
    lp_bitmap b{px.data() + x0, cols, h, size_t(w) * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {1, 0, 0, -1, double(-x0), double(h)};
    std::memcpy(rp.matrix, m, sizeof m);
    set(rp);
    const lp_status s = lp_page_render(page, &rp, &b);
    if (st) *st = s;
    lp_page_close(page);
    return px;
}

uint32_t rgb(uint32_t abgr) { return (abgr & 0xff) << 16 | (abgr & 0xff00) | (abgr >> 16 & 0xff); }

}  // namespace

TEST_CASE("c api: night mode and images, scans with their strokes widened") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    // A black square drawn and a pale yellow image beside it.
    PdfBuilder a;
    a.add("<< /Type /Catalog /Pages 2 0 R >>");
    a.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    a.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Contents 4 0 R "
          "/Resources << /XObject << /Im0 5 0 R >> >> >>");
    a.add(streamObj("", "0 g 0 0 10 20 re f q 10 0 0 10 20 5 cm /Im0 Do Q"));
    a.add(streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceRGB /BitsPerComponent 8",
                    std::string("\xff\xff\xcc", 3)));
    const std::string pdf = a.build();
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    auto at = [](const std::vector<uint32_t>& px, int x, int y) { return rgb(px[size_t(y) * 40 + x]); };
    for (int mode : {LP_NIGHT_IMAGES_AUTO, LP_NIGHT_IMAGES_KEEP, LP_NIGHT_IMAGES_INVERT}) {
        const auto px = renderPart(doc, 40, 20, 0, 40, [mode](lp_render_params& p) {
            p.look = LP_LOOK_NIGHT;
            p.night_images = mode;
        });
        CHECK(at(px, 5, 10) == 0xffffff);   // the drawn square
        CHECK(at(px, 35, 10) == 0x000000);  // the page
        if (mode == LP_NIGHT_IMAGES_INVERT) CHECK(at(px, 25, 10) == 0x333300);  // the image too
        else CHECK(at(px, 25, 10) == 0xffffcc);
    }
    lp_status st = LP_OK;
    renderPart(doc, 40, 20, 0, 40, [](lp_render_params& p) { p.night_images = 3; }, &st);
    CHECK(st == LP_ERR_ARGUMENT);
    renderPart(doc, 40, 20, 0, 40, [](lp_render_params& p) { p.scan_bold = 101; }, &st);
    CHECK(st == LP_ERR_ARGUMENT);
    lp_document_close(doc);

    // A scan: one grey image over the whole 60 x 60 page, white with dark lines one sample wide.
    std::string img(60 * 60, '\xff');
    for (int i = 0; i < 60; ++i) {
        img[size_t(30) * 60 + size_t(i)] = '\x20';   // a row
        img[size_t(i) * 60 + 17] = '\x20';           // a column
    }
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 60 60] /Contents 4 0 R "
          "/Resources << /XObject << /Im0 5 0 R >> >> >>");
    b.add(streamObj("", "q 60 0 0 60 0 0 cm /Im0 Do Q"));
    b.add(streamObj("/Type /XObject /Subtype /Image /Width 60 /Height 60 /ColorSpace /DeviceGray /BitsPerComponent 8",
                    img));
    const std::string scan = b.build();
    CHECK(lp_document_open_memory(ctx, scan.data(), scan.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    auto light = [](const std::vector<uint32_t>& px) {
        int n = 0;
        for (uint32_t c : px) n += (c & 0xff) > 128;
        return n;
    };
    auto night = [](int bold) {
        return [bold](lp_render_params& p) {
            p.look = LP_LOOK_NIGHT;
            p.scan_bold = bold;
        };
    };
    const auto thin = renderPart(doc, 60, 60, 0, 60, night(0));
    CHECK(rgb(thin[size_t(5) * 60 + 5]) == 0x000000);  // the paper goes dark
    CHECK(light(thin) == 119);                          // the lines light, one pixel wide
    const auto half = renderPart(doc, 60, 60, 0, 60, night(50));
    const auto full = renderPart(doc, 60, 60, 0, 60, night(100));
    CHECK(light(full) > 5 * light(thin) / 2);  // a pixel more on each side
    CHECK(light(half) >= light(thin));
    CHECK((full[size_t(29) * 60 + 5] & 0xff) > (half[size_t(29) * 60 + 5] & 0xff));
    CHECK((half[size_t(29) * 60 + 5] & 0xff) > (thin[size_t(29) * 60 + 5] & 0xff));
    // The same in two tiles.
    std::vector<uint32_t> tiled = renderPart(doc, 60, 60, 0, 23, night(100));
    const auto right = renderPart(doc, 60, 60, 23, 37, night(100));
    for (int y = 0; y < 60; ++y)
        for (int x = 23; x < 60; ++x) tiled[size_t(y) * 60 + x] = right[size_t(y) * 60 + x];
    CHECK(tiled == full);
    // Kept: the scan as it is.
    const auto kept = renderPart(doc, 60, 60, 0, 60, [](lp_render_params& p) {
        p.look = LP_LOOK_NIGHT;
        p.night_images = LP_NIGHT_IMAGES_KEEP;
    });
    CHECK(rgb(kept[size_t(5) * 60 + 5]) == 0xffffff);
    // Without night (paper only) nothing is widened.
    const auto paper = renderPart(doc, 60, 60, 0, 60, [](lp_render_params& p) { p.paper = 0xf0e0c0; });
    CHECK(rgb(paper[size_t(29) * 60 + 5]) == 0xf0e0c0);
    lp_document_close(doc);

    // A photograph over the whole page, white margins and all, is not a scan: it keeps its colours at night.
    std::string photo;
    for (int y = 0; y < 60; ++y)
        for (int x = 0; x < 60; ++x) {
            const bool margin = x < 5 || x >= 55 || y < 5 || y >= 55;
            photo += margin ? std::string("\xff\xff\xff", 3) : x < 30 ? std::string("\x30\x40\xc0", 3)
                                                                       : std::string("\xe0\x60\x90", 3);
        }
    PdfBuilder c;
    c.add("<< /Type /Catalog /Pages 2 0 R >>");
    c.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    c.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 60 60] /Contents 4 0 R "
          "/Resources << /XObject << /Im0 5 0 R >> >> >>");
    c.add(streamObj("", "q 60 0 0 60 0 0 cm /Im0 Do Q"));
    c.add(streamObj("/Type /XObject /Subtype /Image /Width 60 /Height 60 /ColorSpace /DeviceRGB /BitsPerComponent 8",
                    photo));
    const std::string pic = c.build();
    CHECK(lp_document_open_memory(ctx, pic.data(), pic.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    const auto dark = renderPart(doc, 60, 60, 0, 60, night(0));
    CHECK(rgb(dark[size_t(30) * 60 + 15]) == 0x3040c0);
    CHECK(rgb(dark[size_t(30) * 60 + 45]) == 0xe06090);
    CHECK(rgb(dark[size_t(2) * 60 + 2]) == 0xffffff);
    const auto inverted = renderPart(doc, 60, 60, 0, 60, [](lp_render_params& p) {
        p.look = LP_LOOK_NIGHT;
        p.night_images = LP_NIGHT_IMAGES_INVERT;
    });
    CHECK(rgb(inverted[size_t(2) * 60 + 2]) == 0x000000);  // asked for, it is inverted all the same
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: text drawn exactly or fast, the same each time") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 60] /Contents 4 0 R "
          "/Resources << /Font << /F1 5 0 R >> >> >>");
    b.add(streamObj("", "0 g BT /F1 9.7 Tf 3.3 40.2 Td (Quarter pixels, glyphs met again) Tj 0 -12.1 Td "
                        "(and again, quarter pixels) Tj ET"));
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    const std::string pdf = b.build();
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    lp_page* page = nullptr;
    if (doc) CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
    if (!page) {
        lp_document_close(doc);
        lp_context_destroy(ctx);
        return;
    }
    lp_page_box box;
    lp_page_box_init(&box);
    CHECK(lp_page_get_box(page, &box) == LP_OK);
    auto draw = [&](int glyphs) {
        std::vector<uint8_t> px(size_t(610) * 183 * 4);
        lp_bitmap bm{px.data(), 610, 183, size_t(610) * 4, LP_RGBA8};
        lp_render_params rp;
        lp_render_params_init(&rp);
        rp.glyphs = glyphs;
        lp_fit_matrix(&box, 610, 1.0, rp.matrix);
        CHECK(lp_fit_height(&box, 610) == 183);
        CHECK(lp_page_render(page, &rp, &bm) == LP_OK);
        return px;
    };
    const auto exact = draw(LP_GLYPHS_EXACT), fast = draw(LP_GLYPHS_FAST);
    CHECK(draw(LP_GLYPHS_EXACT) == exact);
    CHECK(draw(LP_GLYPHS_FAST) == fast);  // glyphs from the context's cache now
    CHECK(exact != fast);
    size_t dark = 0, far = 0;
    for (size_t i = 0; i < exact.size(); i += 4) {
        dark += exact[i] < 128;
        far += std::abs(int(exact[i]) - int(fast[i])) > 160;
    }
    CHECK(dark > 1000);
    CHECK(far == 0);  // glyphs at most 1/8 px from where they belong
    lp_context_trim(ctx, 0);  // forgets the drawn glyphs
    CHECK(draw(LP_GLYPHS_FAST) == fast);
    lp_page_close(page);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: night mode, paper tint, levels and dither") {
    const std::string pdf = looksPdf();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    lp_page* page = nullptr;
    if (doc) CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
    if (!page) {
        lp_document_close(doc);
        lp_context_destroy(ctx);
        return;
    }

    const LookRender plain = renderLook(page, [](lp_render_params&) {});
    CHECK(plain.at(5, 5) == 0x000000);
    CHECK(plain.at(15, 5) == 0xff0000);
    CHECK(plain.at(25, 5) == 0x0000ff);
    CHECK(plain.at(35, 5) == 0xffffff);

    const LookRender night = renderLook(page, [](lp_render_params& p) { p.look = LP_LOOK_NIGHT; });
    CHECK(night.at(5, 5) == 0xffffff);   // black becomes white
    CHECK(night.at(15, 5) == 0xff0000);  // a full colour keeps its lightness
    CHECK(night.at(25, 5) == 0x0000ff);  // images keep their colours
    CHECK(night.at(35, 5) == 0x000000);  // the page goes dark

    const LookRender sepia = renderLook(page, [](lp_render_params& p) { p.paper = 0xf0e0c0; });
    CHECK(sepia.at(5, 5) == 0x000000);
    CHECK(sepia.at(25, 5) == 0x0000ff);
    CHECK(sepia.at(35, 5) == 0xf0e0c0);

    const LookRender dusk = renderLook(page, [](lp_render_params& p) {
        p.look = LP_LOOK_NIGHT;
        p.paper = 0xf0e0c0;
    });
    CHECK(dusk.at(5, 5) == 0xf0e0c0);
    CHECK(dusk.at(35, 5) == 0x000000);

    // Two levels of grey: only black and white, mid grey as a pattern of both.
    const LookRender two = renderLook(page, [](lp_render_params& p) { p.levels = 2; });
    int black = 0, white = 0;
    for (int y = 0; y < 20; ++y)
        for (int x = 0; x < 40; ++x) {
            const uint32_t c = two.at(x, y);
            CHECK((c == 0 || c == 0xffffff));
            if (y >= 10) (c ? white : black)++;
        }
    CHECK(black > 100);
    CHECK(white > 100);

    // The colour panel: four levels per channel.
    const LookRender panel = renderLook(page, [](lp_render_params& p) {
        p.look = LP_LOOK_COLOR_PANEL;
        p.levels = 4;
    });
    for (int y = 0; y < 20; ++y)
        for (int x = 0; x < 40; ++x)
            for (int k = 0; k < 3; ++k) {
                const uint8_t v = panel.px[(size_t(y) * 40 + x) * 4 + size_t(k)];
                CHECK((v == 0 || v == 85 || v == 170 || v == 255));
            }

    // Ordered dither and the colour layer line up when the page is drawn in two tiles.
    for (uint32_t look : {0u, uint32_t(LP_LOOK_COLOR_PANEL)}) {
        auto set = [look](int x0) {
            return [look, x0](lp_render_params& p) {
                p.look = look;
                p.levels = look ? 4 : 2;
                p.dither_x = x0;
            };
        };
        const LookRender whole = renderLook(page, set(0));
        LookRender tiled;
        renderLook(page, set(0), 0, 13, &tiled);
        renderLook(page, set(13), 13, 27, &tiled);
        CHECK(whole.status == LP_OK);
        CHECK(tiled.status == LP_OK);
        CHECK(whole.px == tiled.px);
    }

    // Diffusion keeps black and white exact.
    const LookRender diff = renderLook(page, [](lp_render_params& p) {
        p.levels = 2;
        p.dither = LP_DITHER_DIFFUSION;
    });
    CHECK(diff.at(5, 5) == 0x000000);
    CHECK(diff.at(35, 5) == 0xffffff);

    CHECK(renderLook(page, [](lp_render_params& p) { p.levels = 1; }).status == LP_ERR_ARGUMENT);
    CHECK(renderLook(page, [](lp_render_params& p) { p.levels = 257; }).status == LP_ERR_ARGUMENT);
    CHECK(renderLook(page, [](lp_render_params& p) { p.look = 8; }).status == LP_ERR_ARGUMENT);
    CHECK(renderLook(page, [](lp_render_params& p) { p.contrast = 101; }).status == LP_ERR_ARGUMENT);
    CHECK(renderLook(page, [](lp_render_params& p) { p.text_darken = -1; }).status == LP_ERR_ARGUMENT);
    CHECK(renderLook(page, [](lp_render_params& p) { p.dither = 2; }).status == LP_ERR_ARGUMENT);

    lp_page_close(page);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: stored thumbnails") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R 6 0 R] /Count 4 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Thumb 7 0 R >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Thumb 8 0 R >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Thumb 9 0 R >>");
    b.add(streamObj("/Width 2 /Height 1 /ColorSpace /DeviceRGB /BitsPerComponent 8",
                    std::string("\xff\x00\x00\x00\x00\xff", 6)));
    b.add(streamObj("/Width 2 /Height 1 /ColorSpace [/Indexed /DeviceRGB 1 <00ff00ffffff>] /BitsPerComponent 8",
                    std::string("\x00\x01", 2)));
    b.add(streamObj("/Width 2 /Height 1 /ColorSpace /DeviceRGB /BitsPerComponent 8", ""));
    const std::string pdf = b.build();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) {
        lp_context_destroy(ctx);
        return;
    }
    int w = -1, h = -1;
    CHECK(lp_document_thumbnail_size(doc, 0, &w, &h) == LP_OK && w == 2 && h == 1);
    CHECK(lp_document_thumbnail_size(doc, 1, &w, &h) == LP_OK && w == 0 && h == 0);
    CHECK(lp_document_thumbnail_size(doc, 4, &w, &h) == LP_ERR_ARGUMENT);
    auto draw = [&](int page, int bw, int bh, lp_pixel_format f, std::vector<uint8_t>& px) {
        px.assign(size_t(bw) * bh * 4, 0);
        lp_bitmap bm{px.data(), bw, bh, size_t(bw) * 4, f};
        return lp_document_thumbnail(doc, page, &bm);
    };
    std::vector<uint8_t> px;
    CHECK(draw(0, 2, 1, LP_RGBA8, px) == LP_OK);
    CHECK(px == std::vector<uint8_t>({255, 0, 0, 255, 0, 0, 255, 255}));
    CHECK(draw(0, 4, 2, LP_BGRA8, px) == LP_OK);  // enlarged: the ends keep their colours
    CHECK(px[0] == 0 && px[1] == 0 && px[2] == 255 && px[3] == 255);
    CHECK(px[12] == 255 && px[13] == 0 && px[14] == 0);
    CHECK(px[4] != px[8]);  // between them, blended
    CHECK(draw(0, 1, 1, LP_RGBA8, px) == LP_OK);  // reduced: the average
    CHECK(px == std::vector<uint8_t>({128, 0, 128, 255}));
    CHECK(draw(2, 2, 1, LP_RGBA8, px) == LP_OK);
    CHECK(px == std::vector<uint8_t>({0, 255, 0, 255, 255, 255, 255, 255}));
    CHECK(draw(1, 2, 1, LP_RGBA8, px) == LP_ERR_FORMAT);  // none
    CHECK(draw(3, 2, 1, LP_RGBA8, px) == LP_ERR_FORMAT);  // no data
    lp_bitmap bad{px.data(), 2, 1, 4, LP_RGBA8};
    CHECK(lp_document_thumbnail(doc, 0, &bad) == LP_ERR_ARGUMENT);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: viewer preferences") {
    auto prefsOf = [](const std::string& catalogExtra, lp_viewer_prefs* out) {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R " + catalogExtra + " >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] >>");
        b.add("<< /Direction /R2L /DisplayDocTitle true /HideToolbar false /FitWindow true >>");
        const std::string pdf = b.build();
        lp_context* ctx = nullptr;
        lp_context_create(nullptr, &ctx);
        lp_document* doc = nullptr;
        lp_status st = lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc);
        if (st == LP_OK) st = lp_document_viewer_prefs(doc, out);
        lp_document_close(doc);
        lp_context_destroy(ctx);
        return st;
    };
    lp_viewer_prefs p;
    lp_viewer_prefs_init(&p);
    CHECK(prefsOf("/PageLayout /TwoPageRight /PageMode /UseOutlines /ViewerPreferences 4 0 R", &p) == LP_OK);
    CHECK_EQ(p.right_to_left, 1);
    CHECK_EQ(p.page_layout, int(LP_PAGE_LAYOUT_TWO_PAGE_RIGHT));
    CHECK_EQ(p.page_mode, int(LP_PAGE_MODE_OUTLINES));
    CHECK(p.display_title == 1 && p.fit_window == 1 && p.hide_toolbar == 0 && p.hide_menubar == 0);
    lp_viewer_prefs_init(&p);
    CHECK(prefsOf("/PageLayout /Unknown /PageMode (UseThumbs)", &p) == LP_OK);  // not a name: ignored
    CHECK(p.right_to_left == 0 && p.page_layout == 0 && p.page_mode == 0 && p.display_title == 0);
    lp_viewer_prefs_init(&p);
    CHECK(prefsOf("/PageMode /UseThumbs /ViewerPreferences << /Direction /L2R >>", &p) == LP_OK);
    CHECK(p.right_to_left == 0 && p.page_mode == int(LP_PAGE_MODE_THUMBNAILS));
    p.size = 4;
    CHECK(prefsOf("", &p) == LP_ERR_ARGUMENT);
}

TEST_CASE("c api: a font's glyphs added on one thread while another draws with it") {
    // 40 pages sharing one font, each with characters the others do not use.
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    std::string kids;
    const int n = 40;
    for (int i = 0; i < n; ++i) kids += std::to_string(4 + 2 * i) + " 0 R ";
    b.add("<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(n) + " >>");
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>");
    for (int i = 0; i < n; ++i) {
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 50] /Contents " + std::to_string(5 + 2 * i) +
              " 0 R /Resources << /Font << /F1 3 0 R >> >> >>");
        std::string text;
        for (int k = 0; k < 5; ++k) {
            char hex[8];
            std::snprintf(hex, sizeof hex, "%02X", 0x21 + (i * 5 + k) % 222);
            text += hex;
        }
        b.add(streamObj("", "BT /F1 12 Tf 10 20 Td <" + text + "> Tj ET"));
    }
    const std::string pdf = b.build();
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    lp_page* first = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &first) == LP_OK);
    std::atomic<bool> done{false};
    std::thread drawer([&] {
        std::vector<uint32_t> px(200 * 50);
        lp_bitmap bm{px.data(), 200, 50, 800, LP_RGBA8};
        lp_render_params rp;
        lp_render_params_init(&rp);
        rp.threads = 1;
        while (!done.load()) lp_page_render(first, &rp, &bm);
    });
    for (int i = 1; i < n; ++i) {
        lp_page* p = nullptr;
        CHECK(lp_page_load(doc, i, nullptr, &p) == LP_OK);
        lp_page_close(p);
    }
    done = true;
    drawer.join();
    lp_page_close(first);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: an image keeps the detail of a mask finer than itself") {
    // A scan in layers: 4 x 4 dark blue colour, a 64 x 64 soft mask of stripes 4 samples wide.
    std::string mask(64 * 64, '\0');
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) mask[size_t(y) * 64 + size_t(x)] = (x / 4) % 2 ? '\xff' : '\0';
    std::string colour;
    for (int i = 0; i < 16; ++i) colour += std::string("\x00\x00\x80", 3);
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 64] /Contents 4 0 R "
          "/Resources << /XObject << /Im0 5 0 R >> >> >>");
    b.add(streamObj("", "q 64 0 0 64 0 0 cm /Im0 Do Q"));
    b.add(streamObj("/Type /XObject /Subtype /Image /Width 4 /Height 4 /ColorSpace /DeviceRGB /BitsPerComponent 8 "
                    "/SMask 6 0 R",
                    colour));
    b.add(streamObj("/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceGray /BitsPerComponent 8",
                    mask));
    const std::string pdf = b.build();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    for (int scale : {1, 3}) {
        const int n = 64 * scale;
        const auto px = renderPart(doc, n, n, 0, n, [scale](lp_render_params& p) {
            p.matrix[0] = scale;
            p.matrix[3] = -scale;
            p.matrix[5] = 64.0 * scale;
        });
        // Every stripe is sharp: inside one, the colour; inside the next, the white page.
        for (int s = 0; s < 16; ++s) {
            const uint32_t c = rgb(px[size_t(n / 2) * n + size_t((s * 4 + 2) * scale)]);
            CHECK(c == (s % 2 ? 0x000080u : 0xffffffu));
        }
    }
    // The image is still reported at its own size.
    lp_page* page = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
    lp_page_image im;
    lp_page_image_init(&im);
    CHECK(lp_page_image_count(page) == 1);
    CHECK(lp_page_get_image(page, 0, &im) == LP_OK);
    CHECK(im.width == 4 && im.height == 4);
    lp_page_close(page);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: content box: margins, white fills, tinted paper, specks") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    std::vector<std::string> files;  // the bytes stay with their documents
    files.reserve(8);
    auto open = [&](const std::string& content, const char* extra) {
        PdfBuilder a;
        a.add("<< /Type /Catalog /Pages 2 0 R >>");
        a.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        a.add(std::string("<< /Type /Page /Parent 2 0 R /MediaBox [10 20 210 320] /Contents 4 0 R ") + extra + ">>");
        a.add(streamObj("", content));
        files.push_back(a.build());
        lp_document* doc = nullptr;
        CHECK(lp_document_open_memory(ctx, files.back().data(), files.back().size(), nullptr, nullptr, nullptr,
                                      &doc) == LP_OK);
        return doc;
    };
    auto box = [&](lp_document* doc, const lp_content_box_options* o, double out[4]) {
        lp_page* page = nullptr;
        CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
        const lp_status st = lp_page_content_box(page, o, out);
        lp_page_close(page);
        return st;
    };
    auto near = [](const double b[4], double x0, double y0, double x1, double y1, double tol) {
        return std::fabs(b[0] - x0) <= tol && std::fabs(b[1] - y0) <= tol && std::fabs(b[2] - x1) <= tol &&
               std::fabs(b[3] - y1) <= tol;
    };
    const std::string ink = "0 g 50 100 70 80 re f ";
    const std::string speck = "0 g 200 310 0.6 0.6 re f ";  // smaller than a pixel at 72 dpi
    double b[4];
    // Plain page, a page filled white first, a page on tinted paper; the speck in the margin is ignored.
    for (const std::string& paper : {std::string(), std::string("1 g 10 20 200 300 re f "),
                                     std::string("0.93 0.88 0.72 rg 10 20 200 300 re f ")}) {
        lp_document* doc = open(paper + ink + speck, "");
        CHECK(box(doc, nullptr, b) == LP_OK);
        CHECK(near(b, 50, 100, 120, 180, 1));
        lp_content_box_options o;
        lp_content_box_options_init(&o);
        o.resolution = 4;
        CHECK(box(doc, &o, b) == LP_OK);
        CHECK(near(b, 50, 100, 120, 180, 0.25));
        o.min_size = 0.25;  // now the speck counts
        CHECK(box(doc, &o, b) == LP_OK);
        CHECK(near(b, 50, 100, 200.6, 310.6, 0.5));
        lp_document_close(doc);
    }
    // A rotated page: the box is in the page's own units, as lp_page_box.
    lp_document* rot = open(ink, "/Rotate 90 ");
    CHECK(box(rot, nullptr, b) == LP_OK);
    CHECK(near(b, 50, 100, 120, 180, 1));
    lp_document_close(rot);
    // Nothing but paper: all 0.
    lp_document* empty = open("0.9 g 10 20 200 300 re f", "");
    CHECK(box(empty, nullptr, b) == LP_OK);
    CHECK(b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 0);
    lp_content_box_options bad;
    lp_content_box_options_init(&bad);
    bad.threshold = 0;
    CHECK(box(empty, &bad, b) == LP_ERR_ARGUMENT);
    lp_content_box_options_init(&bad);
    bad.resolution = 0;
    CHECK(box(empty, &bad, b) == LP_ERR_ARGUMENT);
    lp_content_box_options_init(&bad);
    bad.min_size = -1;
    CHECK(box(empty, &bad, b) == LP_ERR_ARGUMENT);
    lp_document_close(empty);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: object at a point: paths, text, images, forms, clips, layers") {
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    PdfBuilder a;
    a.add("<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [7 0 R 8 0 R 11 0 R] /D << /OFF [8 0 R] >> >> >>");
    a.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    a.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 400] /Contents 4 0 R /Resources << /Font << /F1 5 0 R >> "
          "/XObject << /Im0 6 0 R /Fm0 9 0 R >> /Properties << /Roads 7 0 R /Hidden 8 0 R /Both 10 0 R >> >> >>");
    a.add(streamObj("",
                    // a red square; over it, in layer Roads, a blue line 4 units wide
                    "1 0 0 rg 10 10 100 100 re f "
                    "/OC /Roads BDC 0 0 1 RG 4 w 0 60 m 120 60 l S EMC "
                    // a hidden layer's black square over everything at 200,200
                    "/OC /Hidden BDC 0 g 190 190 30 30 re f EMC "
                    // text, an image, invisible text over the image
                    "BT /F1 20 Tf 200 300 Td (Label) Tj ET "
                    "q 50 0 0 50 300 100 cm /Im0 Do Q "
                    "BT 3 Tr /F1 10 Tf 305 120 Td (ocr) Tj ET "
                    // a green square clipped to its left half
                    "q 200 200 10 30 re W n 0 1 0 rg 200 200 20 30 re f Q "
                    // a form drawing a stroked circle-ish path, scaled 2x
                    "q 2 0 0 2 0 200 cm /Fm0 Do Q "
                    // in a membership dictionary of two layers
                    "/OC /Both BDC 0 0 1 rg 350 350 10 10 re f EMC"));
    a.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    a.add(streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceGray /BitsPerComponent 8",
                    std::string("\x80", 1)));
    a.add("<< /Type /OCG /Name (Roads) >>");
    a.add("<< /Type /OCG /Name (Hidden) >>");
    a.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 50 50]", "0.5 G 1 w 10 10 m 40 10 l 40 40 l S"));
    a.add("<< /Type /OCMD /OCGs [7 0 R 11 0 R] >>");
    a.add("<< /Type /OCG /Name (Rivers) >>");
    const std::string pdf = a.build();
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    lp_page* page = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
    lp_object_info o;
    lp_object_info_init(&o);
    auto at = [&](double x, double y, double tol = 0) {
        CHECK(lp_page_object_at(page, x, y, tol, &o) == LP_OK);
        return o.kind;
    };
    // the red square
    CHECK(at(30, 30) == LP_OBJECT_PATH);
    CHECK(o.filled && !o.stroked && o.fill_color == 0xffff0000u && o.layer == nullptr);
    CHECK(o.x0 <= 10 && o.x0 > 9 && o.x1 >= 110 && o.x1 < 111);
    // the blue line on top of it, in its layer; its width; within its half width but not beyond
    CHECK(at(50, 61.5) == LP_OBJECT_PATH);
    CHECK(o.stroked && !o.filled && o.stroke_color == 0xff0000ffu && std::fabs(o.line_width - 4) < 1e-6);
    CHECK(o.layer && std::string(o.layer) == "Roads");
    CHECK(at(50, 63) == LP_OBJECT_PATH && o.fill_color == 0xffff0000u);  // past the line: the square
    CHECK(at(115, 60) == LP_OBJECT_PATH && o.stroked);                    // only the line reaches there
    CHECK(at(125, 60) == LP_OBJECT_NONE);
    CHECK(at(125, 60, 6) == LP_OBJECT_PATH && o.stroked);                 // within the tolerance
    // the hidden layer is left out: the green square, clipped to its left half
    CHECK(at(205, 210) == LP_OBJECT_PATH && o.fill_color == 0xff00ff00u);
    CHECK(at(215, 210) == LP_OBJECT_NONE);
    // text with its font; the image under invisible text
    CHECK(at(210, 305) == LP_OBJECT_TEXT && o.filled && o.font && std::string(o.font).find("Helvetica") != std::string::npos);
    CHECK(at(310, 122) == LP_OBJECT_IMAGE && o.font == nullptr);
    CHECK(o.x0 <= 300 && o.x1 >= 350 && o.y0 <= 100 && o.y1 >= 150);
    // inside a form scaled 2x: its stroke is 2 units wide on the page
    CHECK(at(50, 220) == LP_OBJECT_PATH && o.stroked && std::fabs(o.line_width - 2) < 1e-6);
    CHECK(o.stroke_color == 0xff808080u || o.stroke_color == 0xff7f7f7fu);
    CHECK(at(355, 355) == LP_OBJECT_PATH && o.layer && std::string(o.layer) == "Roads, Rivers");
    CHECK(at(390, 390) == LP_OBJECT_NONE && o.layer == nullptr && o.mcid == -1);
    CHECK(lp_page_object_at(page, 0, 0, -1, &o) == LP_ERR_ARGUMENT);
    lp_page_close(page);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: snapping to endpoints, intersections, midpoints and paths") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    PdfBuilder a;
    a.add("<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [6 0 R] /D << /OFF [6 0 R] >> >> >>");
    a.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    a.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 400] /Contents 4 0 R "
          "/Resources << /XObject << /Fm0 5 0 R >> /Properties << /Off 6 0 R >> >> >>");
    a.add(streamObj("",
                    // two lines crossing at 100,100
                    "1 w 50 50 m 150 150 l S 50 150 m 150 50 l S "
                    // a filled square 200..240 (an open subpath: the fill closes it)
                    "200 200 m 240 200 l 240 240 l 200 240 l f "
                    // a curve from 300,50 to 380,50 bulging up
                    "300 50 m 300 90 380 90 380 50 c S "
                    // a line in a hidden layer
                    "/OC /Off BDC 20 300 m 120 300 l S EMC "
                    // a line clipped to x < 300: its right end is cut away
                    "q 0 0 300 400 re W n 250 350 m 350 350 l S Q "
                    // a form scaled 2x drawing a line from 10,10 to 30,10 (page: 20,220 to 60,220)
                    "q 2 0 0 2 0 200 cm /Fm0 Do Q"));
    a.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 50 50]", "10 10 m 30 10 l S"));
    a.add("<< /Type /OCG /Name (Off) >>");
    const std::string pdf = a.build();
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    lp_page* page = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
    lp_snap s;
    lp_snap_init(&s);
    auto snap = [&](double x, double y, double r, unsigned kinds = 0) {
        CHECK(lp_page_snap(page, x, y, r, kinds, &s) == LP_OK);
        return s.kind;
    };
    auto at = [&](double x, double y) { return std::fabs(s.x - x) < 1e-6 && std::fabs(s.y - y) < 1e-6; };
    CHECK(snap(103, 98, 6) == LP_SNAP_INTERSECTION);
    CHECK(at(100, 100));
    CHECK(std::fabs(s.distance - std::hypot(3, 2)) < 1e-9);
    CHECK(snap(53, 52, 6) == LP_SNAP_ENDPOINT);
    CHECK(at(50, 50));
    CHECK(snap(75, 72, 6) == LP_SNAP_ON_PATH);  // no endpoint or midpoint near: onto the line
    CHECK(at(73.5, 73.5));
    CHECK(snap(103, 98, 6, LP_SNAP_ENDPOINT) == LP_SNAP_NONE);  // only endpoints asked for
    // the fill's closing edge has a midpoint; corners are endpoints
    CHECK(snap(201, 222, 5) == LP_SNAP_MIDPOINT);
    CHECK(at(200, 220));
    CHECK(snap(238, 238, 5) == LP_SNAP_ENDPOINT);
    CHECK(at(240, 240));
    // the curve's ends and middle (t = 0.5: 340,80)
    CHECK(snap(341, 79, 4) == LP_SNAP_MIDPOINT);
    CHECK(at(340, 80));
    CHECK(snap(381, 51, 4) == LP_SNAP_ENDPOINT && at(380, 50));
    // a curve's own pieces do not make intersections
    CHECK(snap(320, 72, 3, LP_SNAP_INTERSECTION) == LP_SNAP_NONE);
    // the hidden layer is left out; the clipped line ends at the clip
    CHECK(snap(21, 301, 5) == LP_SNAP_NONE);
    CHECK(snap(249, 351, 5) == LP_SNAP_ENDPOINT);
    CHECK(snap(349, 351, 5) == LP_SNAP_NONE);
    CHECK(snap(301, 351, 5) == LP_SNAP_MIDPOINT && at(300, 350));  // the line's middle, on the clip's edge
    CHECK(snap(290, 352, 5, LP_SNAP_ON_PATH) == LP_SNAP_ON_PATH && at(290, 350));
    CHECK(snap(320, 352, 5, LP_SNAP_ON_PATH) == LP_SNAP_NONE);  // cut away
    // inside the form, in page units
    CHECK(snap(61, 221, 3) == LP_SNAP_ENDPOINT && at(60, 220));
    CHECK(snap(41, 219, 3) == LP_SNAP_MIDPOINT && at(40, 220));
    CHECK(snap(390, 390, 5) == LP_SNAP_NONE);
    CHECK(lp_page_snap(page, 0, 0, -1, 0, &s) == LP_ERR_ARGUMENT);
    lp_page_close(page);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: measurement: scales, maps, viewports") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    PdfBuilder a;
    a.add("<< /Type /Catalog /Pages 2 0 R >>");
    a.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    a.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 800 800] /Contents 4 0 R /VP ["
          // a plan at 1 pt = 0.5 ft (1 in = 36 ft), origin at 100,100; areas in square feet
          "<< /Type /Viewport /BBox [0 0 400 400] /Name (Plan) /Measure << /Type /Measure /Subtype /RL /R (1 in = 36 ft) "
          "/X [<< /U (ft) /C 0.5 >>] /D [<< /U (ft) /C 0.5 >>] /A [<< /U (sq ft) /C 0.25 >>] /O [100 100] >> >>"
          // a detail inside it with y at twice x's scale
          "<< /Type /Viewport /BBox [300 300 400 400] /Name (Detail) /Measure << /Type /Measure /Subtype /RL /R (1:2) "
          "/X [<< /U (m) /C 1 >>] /Y [<< /U (m) /C 2 >>] /CYX 1 /D [<< /U (m) /C 1 >>] /A [<< /U (m2) /C 1 >>] >> >>"
          // a map: 1 degree square, north up, valid in its left half; lengths in km
          "<< /Type /Viewport /BBox [400 400 800 800] /Name (Map) /Measure << /Type /Measure /Subtype /GEO "
          "/LPTS [0 1 0 0 1 0 1 1] /GPTS [41 2 40 2 40 3 41 3] /Bounds [0 0 0 1 0.5 1 0.5 0] "
          "/GCS << /Type /GEOGCS /EPSG 4326 >> /PDU [/KM /SQKM /DEG] >> >>"
          // three points: affine
          "<< /Type /Viewport /BBox [400 0 800 400] /Name (Inset) /Measure << /Type /Measure /Subtype /GEO "
          "/LPTS [0 0 1 0 0 1] /GPTS [10 20 10 22 12 20] >> >>"
          "] >>");
    a.add(streamObj("", ""));
    const std::string pdf = a.build();
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    lp_page* page = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
    CHECK(lp_page_viewport_count(page) == 4);
    lp_page_viewport v;
    lp_page_viewport_init(&v);
    CHECK(lp_page_viewport_get(page, 0, &v) == LP_OK);
    CHECK(v.kind == LP_MEASURE_SCALE && std::string(v.name) == "Plan" && std::string(v.ratio) == "1 in = 36 ft");
    CHECK(std::string(v.units) == "ft" && std::string(v.area_units) == "sq ft" && v.x1 == 400);
    CHECK(lp_page_viewport_get(page, 2, &v) == LP_OK);
    CHECK(v.kind == LP_MEASURE_GEO && std::string(v.length_units) == "km" && std::string(v.area_units) == "km\xc2\xb2");
    CHECK(std::string(v.crs) == "EPSG:4326");
    CHECK(lp_page_viewport_get(page, 4, &v) == LP_ERR_ARGUMENT);
    // the last viewport containing a point counts
    CHECK(lp_page_viewport_at(page, 50, 50) == 0);
    CHECK(lp_page_viewport_at(page, 350, 350) == 1);
    CHECK(lp_page_viewport_at(page, 500, 500) == 2);
    CHECK(lp_page_viewport_at(page, 900, 900) == -1);

    lp_measure_point p;
    lp_measure_point_init(&p);
    CHECK(lp_page_measure_point(page, 140, 80, &p) == LP_OK);
    CHECK(p.viewport == 0 && p.kind == LP_MEASURE_SCALE && p.x == 20 && p.y == -10);
    CHECK(lp_page_measure_point(page, 310, 320, &p) == LP_OK && p.viewport == 1 && p.x == 310 && p.y == 640);
    lp_measure m;
    lp_measure_init(&m);
    const double plan[] = {100, 100, 130, 140, 130, 100};
    CHECK(lp_page_measure_length(page, plan, 2, &m) == LP_OK);
    CHECK(m.kind == LP_MEASURE_SCALE && std::fabs(m.value - 25) < 1e-9 && std::string(m.units) == "ft");
    CHECK(lp_page_measure_area(page, plan, 3, &m) == LP_OK && std::fabs(m.value - 150) < 1e-9);  // 600 pt² · 0.25
    const double detail[] = {310, 310, 310, 320};  // 10 pt up: y at twice the scale
    CHECK(lp_page_measure_length(page, detail, 2, &m) == LP_OK && std::fabs(m.value - 20) < 1e-9);
    // the map: west half valid; north up
    CHECK(lp_page_measure_point(page, 500, 800, &p) == LP_OK && p.kind == LP_MEASURE_GEO);
    CHECK(std::fabs(p.lat - 41) < 1e-9 && std::fabs(p.lon - 2.25) < 1e-9);
    CHECK(lp_page_measure_point(page, 700, 500, &p) == LP_OK && p.viewport == 2 && p.kind == LP_MEASURE_NONE);
    double x = 0, y = 0;
    CHECK(lp_page_geo_to_point(page, 2, 40.5, 2.75, &x, &y) == LP_OK && std::fabs(x - 700) < 1e-9 && std::fabs(y - 600) < 1e-9);
    CHECK(lp_page_geo_to_point(page, 0, 40.5, 2.75, &x, &y) == LP_ERR_ARGUMENT);
    // one degree of latitude along a meridian at 40-41 N on WGS 84, and the whole degree square (references:
    // the ellipsoid's arc and area integrated numerically). Starting at 400,800: only the map holds it.
    const double meridian[] = {400, 800, 400, 400};
    CHECK(lp_page_measure_length(page, meridian, 2, &m) == LP_OK && m.kind == LP_MEASURE_GEO);
    CHECK(std::fabs(m.value - 111.0443) < 0.0005);
    CHECK(std::string(m.units) == "km");
    const double square[] = {400, 800, 400, 400, 800, 400, 800, 800};
    // (the polygon's edges are geodesics, not the parallels of the reference: a few parts per million less)
    CHECK(lp_page_measure_area(page, square, 4, &m) == LP_OK && std::fabs(m.value - 9412.85) < 0.1);
    // the inset: three points, affine
    CHECK(lp_page_measure_point(page, 600, 200, &p) == LP_OK && std::fabs(p.lat - 11) < 1e-9 && std::fabs(p.lon - 21) < 1e-9);
    // no viewport: page units
    const double off[] = {900, 900, 903, 904};
    CHECK(lp_page_measure_length(page, off, 2, &m) == LP_OK && m.viewport == -1 && m.value == 5 && std::string(m.units) == "pt");
    CHECK(lp_page_measure_area(page, off, 2, &m) == LP_ERR_ARGUMENT);
    lp_page_close(page);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

// One-page documents with these contents for the visual diff test.
static lp_document* diffDoc(lp_context* ctx, const std::string& content, const char* box = "0 0 200 200") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add(std::string("<< /Type /Page /Parent 2 0 R /MediaBox [") + box +
          "] /Contents 4 0 R /Resources << /Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >> >> >>");
    b.add(streamObj("", content));
    static std::deque<std::string> kept;  // the documents read these bytes
    const std::string& pdf = kept.emplace_back(b.build());
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    return doc;
}

struct DiffRun {
    lp_diff_info info{};
    std::vector<lp_diff_region> regions;
    std::vector<uint8_t> mask;
};

static DiffRun runDiff(lp_context* ctx, const std::string& ca, const std::string& cb, const lp_diff_options* o = nullptr,
                       const char* boxA = "0 0 200 200", const char* boxB = "0 0 200 200") {
    lp_document* da = diffDoc(ctx, ca, boxA);
    lp_document* db = diffDoc(ctx, cb, boxB);
    lp_page *pa = nullptr, *pb = nullptr;
    CHECK(lp_page_load(da, 0, nullptr, &pa) == LP_OK);
    CHECK(lp_page_load(db, 0, nullptr, &pb) == LP_OK);
    DiffRun r;
    lp_diff* d = nullptr;
    CHECK(lp_page_diff(pa, pb, o, &d) == LP_OK);
    lp_diff_info_init(&r.info);
    CHECK(lp_diff_get_info(d, &r.info) == LP_OK);
    CHECK(lp_diff_count(d) == r.info.regions);
    for (int i = 0; i < lp_diff_count(d); ++i) {
        lp_diff_region g;
        lp_diff_region_init(&g);
        CHECK(lp_diff_get(d, i, &g) == LP_OK);
        r.regions.push_back(g);
    }
    r.mask.resize(size_t(r.info.width) * size_t(r.info.height));
    CHECK(lp_diff_mask(d, r.mask.data(), size_t(r.info.width)) == LP_OK);
    int64_t marked = 0;
    for (uint8_t k : r.mask) marked += k != LP_DIFF_SAME;
    CHECK(marked == r.info.pixels);
    lp_diff_close(d);
    lp_page_close(pa);
    lp_page_close(pb);
    lp_document_close(da);
    lp_document_close(db);
    return r;
}

TEST_CASE("c api: visual diff of two pages") {
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    const std::string text = "BT /F1 14 Tf 20 150 Td (Total: 1,250 EUR) Tj ET ";
    const std::string box = "0 0 1 rg 20 20 60 40 re f ";
    auto near = [](double v, double want) { return std::fabs(v - want) < 0.75; };

    // the same page: nothing
    DiffRun same = runDiff(ctx, text + box, text + box);
    CHECK(same.info.regions == 0 && same.info.pixels == 0);
    CHECK(same.info.width == 400 && same.info.height == 400 && same.info.resolution == 2);

    // a rectangle added; one gone; text changed
    DiffRun added = runDiff(ctx, text, text + box);
    CHECK(added.info.regions == 1);
    if (!added.regions.empty()) {
        const lp_diff_region& g = added.regions[0];
        CHECK(g.kind == LP_DIFF_ADDED);
        CHECK(near(g.x0, 20) && near(g.y0, 20) && near(g.x1, 80) && near(g.y1, 60));
        CHECK(g.pixels == 120 * 80);
    }
    DiffRun removed = runDiff(ctx, text + box, text);
    CHECK(removed.info.regions == 1 && !removed.regions.empty() && removed.regions[0].kind == LP_DIFF_REMOVED);
    DiffRun edited = runDiff(ctx, text + box, "BT /F1 14 Tf 20 150 Td (Total: 1,750 EUR) Tj ET " + box);
    CHECK(edited.info.regions == 1);
    if (!edited.regions.empty()) {
        const lp_diff_region& g = edited.regions[0];
        CHECK(g.kind == LP_DIFF_CHANGED);
        CHECK(g.x0 > 50 && g.x1 < 90 && g.y0 > 140 && g.y1 < 170);  // the one digit
    }
    // a colour changed at the same lightness
    DiffRun recolour = runDiff(ctx, "1 0 0 rg 20 20 60 40 re f", "0 0.5 0 rg 20 20 60 40 re f");
    CHECK(recolour.info.regions == 1 && !recolour.regions.empty() && recolour.regions[0].kind == LP_DIFF_CHANGED);

    // edges moved by less than a pixel: smoothing, not a difference unless antialias is off
    const std::string a = "0.4 w 0 g 10 10 m 190 37 l S 30.3 100.2 m 170.6 100.2 l S 60 60 37.3 21.7 re f";
    const std::string b = "0.4 w 0 g 10 10.2 m 190 37.2 l S 30.5 100.4 m 170.8 100.4 l S 60.2 60.2 37.3 21.7 re f";
    CHECK(runDiff(ctx, a, b).info.regions == 0);
    lp_diff_options o;
    lp_diff_options_init(&o);
    o.antialias = 0;
    CHECK(runDiff(ctx, a, b, &o).info.regions > 0);

    // the whole content moved: lined up within max_shift
    const std::string moved = "q 1 0 0 1 7 -5 cm " + text + box + " Q";
    CHECK(runDiff(ctx, text + box, moved).info.regions == 2);
    lp_diff_options_init(&o);
    o.max_shift = 10;
    DiffRun shifted = runDiff(ctx, text + box, moved, &o);
    CHECK(shifted.info.regions == 0);
    CHECK(near(shifted.info.dx, -7) && near(shifted.info.dy, 5));

    // specks: a pixel is kept only when asked for; a dot of 2 x 2 pixels is a difference
    lp_diff_options_init(&o);
    o.min_pixels = 1;
    o.antialias = 0;
    CHECK(runDiff(ctx, "", "0 g 100 100 0.5 0.5 re f", &o).info.regions == 1);
    CHECK(runDiff(ctx, "", "0 g 100 100 0.5 0.5 re f").info.regions == 0);
    CHECK(runDiff(ctx, "", "0 g 100 100 1 1 re f").info.regions == 1);

    // pages of different sizes: compared over both, top left aligned
    DiffRun taller = runDiff(ctx, text, text + "0 g 20 -80 60 40 re f", nullptr, "0 0 200 200", "0 -100 200 200");
    CHECK(taller.info.height == 600 && taller.info.regions == 1);
    if (!taller.regions.empty()) CHECK(taller.regions[0].kind == LP_DIFF_ADDED && near(taller.regions[0].y1, -40));

    // bad options
    lp_document* d = diffDoc(ctx, text);
    lp_page* p = nullptr;
    CHECK(lp_page_load(d, 0, nullptr, &p) == LP_OK);
    lp_diff* out = nullptr;
    lp_diff_options_init(&o);
    o.threshold = 0;
    CHECK(lp_page_diff(p, p, &o, &out) == LP_ERR_ARGUMENT && out == nullptr);
    lp_diff_options_init(&o);
    o.resolution = 0;
    CHECK(lp_page_diff(p, p, &o, &out) == LP_ERR_ARGUMENT);
    CHECK(lp_page_diff(p, nullptr, nullptr, &out) == LP_ERR_ARGUMENT);
    lp_page_close(p);
    lp_document_close(d);
    lp_context_destroy(ctx);
}


// ---- loading in pieces

namespace {

// Serves a document's bytes to a loader on request, counting the requests.
struct Remote {
    std::string bytes;
    lp_loader* loader = nullptr;
    int rounds = 0;
    // Hands in every range the loader asks for; false when it asks for nothing.
    bool serve() {
        const size_t n = lp_loader_needed(loader, nullptr, 0);
        if (n == 0) return false;
        std::vector<lp_byte_range> r(n);
        CHECK(lp_loader_needed(loader, r.data(), n) == n);
        for (const lp_byte_range& g : r) {
            CHECK(g.length > 0 && g.offset + g.length <= bytes.size());
            CHECK(lp_loader_add(loader, g.offset, bytes.data() + g.offset, size_t(g.length)) == LP_OK);
        }
        ++rounds;
        return true;
    }
    // Calls 'step' until it stops answering LP_ERR_PENDING, serving what is asked for in between.
    lp_status until(const std::function<lp_status()>& step) {
        for (int k = 0; k < 64; ++k) {
            const lp_status s = step();
            if (s != LP_ERR_PENDING) return s;
            if (!serve()) return LP_ERR_PENDING;  // pending with nothing asked for
        }
        return LP_ERR_PENDING;
    }
};

std::vector<uint32_t> drawPage(lp_document* doc, int index) {
    lp_page* page = nullptr;
    if (lp_page_load(doc, index, nullptr, &page) != LP_OK) return {};
    const double m[6] = {0.5, 0, 0, -0.5, 0, 100};
    std::vector<uint32_t> px = render(page, 100, 100, m, 1);
    lp_page_close(page);
    return px;
}

// A drawing operator list of about 'kb' kilobytes.
std::string bulk(int kb, int seed) {
    std::string s = "0.2 w 0 0 0.6 RG ";
    char line[64];
    for (int i = 0; s.size() < size_t(kb) * 1024; ++i) {
        std::snprintf(line, sizeof line, "%d %d m %d %d l S\n", (i * 37 + seed) % 200, (i * 53) % 200,
                      (i * 11 + seed) % 200, (i * 29 + 7) % 200);
        s += line;
    }
    return s;
}

const char* const kColours[] = {"1 0 0", "0 0.6 0", "0 0 1", "1 0.5 0", "0.5 0 0.5", "0 0.5 0.5"};

// Six pages, each with a coloured square and a line of text; page 5 draws 300 KB, the others 4 KB.
std::string piecesPdf(bool compressed) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    std::string kids;
    for (int i = 0; i < 6; ++i) kids += std::to_string(4 + 2 * i) + " 0 R ";
    b.add("<< /Type /Pages /Kids [" + kids + "] /Count 6 /MediaBox [0 0 200 200] >>");
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    for (int i = 0; i < 6; ++i) {
        b.add("<< /Type /Page /Parent 2 0 R /Contents " + std::to_string(5 + 2 * i) +
              " 0 R /Resources << /Font << /F1 3 0 R >> >> >>");
        b.add(streamObj("", bulk(i == 5 ? 300 : 4, i) + kColours[i] + " rg 40 40 80 80 re f BT /F1 20 Tf 30 150 Td (Page " +
                                std::to_string(i + 1) + ") Tj ET"));
    }
    return compressed ? b.buildCompressed() : b.build();
}

// A linearized file (first page, then the others; a first-page cross-reference after the linearization
// dictionary, the main one at the end). Page 1 draws 40 KB, page 2 300 KB, page 3 4 KB.
std::string linearizedPdf() {
    auto pad = [](uint64_t v) {
        char b[16];
        std::snprintf(b, sizeof b, "%010llu", static_cast<unsigned long long>(v));
        return std::string(b);
    };
    const std::string font = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>";
    auto page = [&](int contents) {
        return "<< /Type /Page /Parent 3 0 R /Contents " + std::to_string(contents) +
               " 0 R /Resources << /Font << /F1 10 0 R >> >> >>";
    };
    auto content = [&](int i, int kb) {
        return streamObj("", bulk(kb, i) + kColours[i] + " rg 40 40 80 80 re f BT /F1 20 Tf 30 150 Td (Page " +
                                 std::to_string(i + 1) + ") Tj ET");
    };
    // 1 linearization, 2 catalog, 3 pages, 4 page 1, 5 its contents, 10 font; then 6, 7 page 2; 8, 9 page 3.
    const std::vector<std::pair<int, std::string>> first = {
        {2, "<< /Type /Catalog /Pages 3 0 R >>"},
        {3, "<< /Type /Pages /Kids [4 0 R 6 0 R 8 0 R] /Count 3 /MediaBox [0 0 200 200] >>"},
        {4, page(5)}, {5, content(0, 40)}, {10, font}};
    const std::vector<std::pair<int, std::string>> rest = {{6, page(7)}, {7, content(1, 300)}, {8, page(9)},
                                                           {9, content(2, 4)}};
    std::string out;
    uint64_t L = 0, E = 0, T = 0, mainXref = 0, firstXref = 0;
    for (int pass = 0; pass < 2; ++pass) {
        std::map<int, uint64_t> offs;
        out = "%PDF-1.7\n%\xE2\xE3\xCF\xD3\n";
        offs[1] = out.size();
        out += "1 0 obj\n<< /Linearized 1 /L " + pad(L) + " /H [0 0] /O 4 /E " + pad(E) + " /N 3 /T " + pad(T) +
               " >>\nendobj\n";
        firstXref = out.size();
        // the first-page section lists objects 1-5 and 10; its offsets come from the first pass
        std::string x = "xref\n1 5\n";
        char row[32];
        static std::map<int, uint64_t> prev;
        for (int n = 1; n <= 5; ++n) {
            std::snprintf(row, sizeof row, "%010llu 00000 n \n", static_cast<unsigned long long>(prev[n]));
            x += row;
        }
        std::snprintf(row, sizeof row, "%010llu 00000 n \n", static_cast<unsigned long long>(prev[10]));
        x += "10 1\n" + std::string(row);
        out += x + "trailer\n<< /Size 11 /Root 2 0 R /Prev " + pad(mainXref) + " >>\nstartxref\n0\n%%EOF\n";
        for (const auto& [n, body] : first) {
            offs[n] = out.size();
            out += std::to_string(n) + " 0 obj\n" + body + "\nendobj\n";
        }
        E = out.size();
        for (const auto& [n, body] : rest) {
            offs[n] = out.size();
            out += std::to_string(n) + " 0 obj\n" + body + "\nendobj\n";
        }
        mainXref = T = out.size();
        out += "xref\n0 1\n0000000000 65535 f \n6 4\n";
        for (int n = 6; n <= 9; ++n) {
            std::snprintf(row, sizeof row, "%010llu 00000 n \n", static_cast<unsigned long long>(offs[n]));
            out += row;
        }
        out += "trailer\n<< /Size 11 >>\nstartxref\n" + std::to_string(firstXref) + "\n%%EOF\n";
        L = out.size();
        prev = offs;
    }
    return out;
}

}  // namespace

TEST_CASE("c api: loading a document in pieces") {
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);

    for (bool compressed : {false, true}) {
        Remote r;
        r.bytes = piecesPdf(compressed);
        lp_document* whole = nullptr;
        CHECK(lp_document_open_memory(ctx, r.bytes.data(), r.bytes.size(), nullptr, nullptr, nullptr, &whole) == LP_OK);
        CHECK(lp_loader_create(ctx, r.bytes.size(), &r.loader) == LP_OK);
        lp_document* doc = nullptr;
        CHECK(lp_loader_open(r.loader, nullptr, &doc) == LP_ERR_PENDING);
        CHECK(lp_loader_needed(r.loader, nullptr, 0) > 0);
        CHECK(r.until([&] { return lp_loader_open(r.loader, nullptr, &doc); }) == LP_OK);
        CHECK(doc != nullptr);
        if (!doc) break;
        lp_document_info info;
        lp_document_info_init(&info);
        CHECK(lp_document_get_info(doc, &info) == LP_OK);
        CHECK(info.page_count == 6 && !info.pages_complete);
        // a page not received yet
        lp_page* page = nullptr;
        CHECK(lp_page_load(doc, 2, nullptr, &page) == LP_ERR_PENDING);
        // page 1, then page 4: what each draws with, not the 300 KB of page 6
        CHECK(r.until([&] { return lp_document_page_ready(doc, 0); }) == LP_OK);
        CHECK(drawPage(doc, 0) == drawPage(whole, 0));
        CHECK(!drawPage(doc, 0).empty());
        CHECK(r.until([&] { return lp_document_page_ready(doc, 3); }) == LP_OK);
        CHECK(drawPage(doc, 3) == drawPage(whole, 3));
        lp_page_box box;
        lp_page_box_init(&box);
        CHECK(lp_document_page_box(doc, 3, &box) == LP_OK && box.x1 == 200);
        CHECK(lp_loader_received(r.loader) < r.bytes.size() / 2);
        // reading beyond a page waits for the whole file
        auto search = [&] {
            return lp_document_search(doc, "Page", nullptr, 0, -1, [](void*, int, int, int) { return 1; }, nullptr,
                                      nullptr);
        };
        CHECK(search() == LP_ERR_PENDING);
        char print[65];
        CHECK(lp_document_fingerprint(doc, print) == LP_ERR_PENDING);
        CHECK(r.until(search) == LP_OK);
        CHECK(lp_loader_received(r.loader) == r.bytes.size());
        CHECK(lp_loader_needed(r.loader, nullptr, 0) == 0);
        CHECK(drawPage(doc, 5) == drawPage(whole, 5));
        CHECK(lp_document_get_info(doc, &info) == LP_OK && info.page_count == 6);
        char a[65], b[65];
        CHECK(lp_document_fingerprint(doc, a) == LP_OK && lp_document_fingerprint(whole, b) == LP_OK);
        CHECK(std::strcmp(a, b) == 0);
        // the loader may go before its documents
        lp_loader_destroy(r.loader);
        CHECK(drawPage(doc, 2) == drawPage(whole, 2));
        lp_document_close(doc);
        CHECK(lp_document_page_ready(whole, 5) == LP_OK);
        lp_document_close(whole);
    }

    // linearized: the first page with the open, in two requests
    {
        Remote r;
        r.bytes = linearizedPdf();
        lp_document* whole = nullptr;
        CHECK(lp_document_open_memory(ctx, r.bytes.data(), r.bytes.size(), nullptr, nullptr, nullptr, &whole) == LP_OK);
        CHECK(lp_loader_create(ctx, r.bytes.size(), &r.loader) == LP_OK);
        lp_document* doc = nullptr;
        CHECK(r.until([&] { return lp_loader_open(r.loader, nullptr, &doc); }) == LP_OK);
        CHECK(r.until([&] { return lp_document_page_ready(doc, 0); }) == LP_OK);
        CHECK(r.rounds == 2);
        CHECK(lp_loader_received(r.loader) < r.bytes.size() / 2);
        CHECK(!drawPage(doc, 0).empty() && drawPage(doc, 0) == drawPage(whole, 0));
        CHECK(r.until([&] { return lp_document_page_ready(doc, 2); }) == LP_OK);
        CHECK(drawPage(doc, 2) == drawPage(whole, 2));
        CHECK(lp_loader_received(r.loader) < r.bytes.size() / 2);
        lp_document_close(doc);
        lp_document_close(whole);
        lp_loader_destroy(r.loader);
    }

    // a damaged cross-reference: repaired once the whole file is in
    {
        Remote r;
        r.bytes = piecesPdf(false);
        const size_t x = r.bytes.rfind("startxref\n") + 10;
        r.bytes.replace(x, r.bytes.find('\n', x) - x, "12");
        CHECK(lp_loader_create(ctx, r.bytes.size(), &r.loader) == LP_OK);
        lp_document* doc = nullptr;
        CHECK(r.until([&] { return lp_loader_open(r.loader, nullptr, &doc); }) == LP_OK);
        CHECK(lp_loader_received(r.loader) == r.bytes.size());
        lp_document_info info;
        lp_document_info_init(&info);
        CHECK(doc && lp_document_get_info(doc, &info) == LP_OK && info.page_count == 6);
        CHECK(doc && lp_document_page_ready(doc, 5) == LP_OK);
        lp_document_close(doc);
        lp_loader_destroy(r.loader);
    }

    // pages drawn on one thread while the rest of the file arrives on another
    {
        Remote r;
        r.bytes = piecesPdf(true);
        CHECK(lp_loader_create(ctx, r.bytes.size(), &r.loader) == LP_OK);
        lp_document* doc = nullptr;
        CHECK(r.until([&] { return lp_loader_open(r.loader, nullptr, &doc); }) == LP_OK);
        CHECK(r.until([&] { return lp_document_page_ready(doc, 1); }) == LP_OK);
        const std::vector<uint32_t> first = drawPage(doc, 1);
        std::atomic<bool> same{true};
        std::thread drawer([&] {
            for (int k = 0; k < 20; ++k)
                if (drawPage(doc, 1) != first) same = false;
        });
        for (size_t at = 0; at < r.bytes.size(); at += 4096)
            CHECK(lp_loader_add(r.loader, at, r.bytes.data() + at, std::min<size_t>(4096, r.bytes.size() - at)) == LP_OK);
        drawer.join();
        CHECK(same.load());
        CHECK(lp_document_page_ready(doc, 5) == LP_OK);
        lp_document_close(doc);
        lp_loader_destroy(r.loader);
    }

    // arguments; bytes received twice or out of order
    {
        lp_loader* l = nullptr;
        CHECK(lp_loader_create(nullptr, 10, &l) == LP_ERR_ARGUMENT);
        CHECK(lp_loader_create(ctx, 10, &l) == LP_OK);
        CHECK(lp_loader_add(l, 8, "abc", 3) == LP_ERR_ARGUMENT);
        CHECK(lp_loader_add(l, 4, "efgh", 4) == LP_OK);
        CHECK(lp_loader_add(l, 2, "cdef", 4) == LP_OK);
        CHECK(lp_loader_received(l) == 6);
        CHECK(lp_loader_add(l, 0, "abcdefghij", 10) == LP_OK);
        CHECK(lp_loader_received(l) == 10);
        lp_document* doc = nullptr;
        CHECK(lp_loader_open(l, nullptr, &doc) == LP_ERR_FORMAT);
        CHECK(lp_loader_needed(l, nullptr, 0) == 0);
        CHECK(lp_loader_needed(nullptr, nullptr, 0) == 0);
        CHECK(lp_document_page_ready(nullptr, 0) == LP_ERR_ARGUMENT);
        lp_loader_destroy(l);
    }
    lp_context_destroy(ctx);
}

namespace {

struct Event {
    int stage;
    uint64_t done, total;
};

struct Events {
    std::vector<Event> all;
    lp_cancel* fireAt = nullptr;  // fired on the first event
    static void add(void* user, int stage, uint64_t done, uint64_t total) {
        auto* e = static_cast<Events*>(user);
        e->all.push_back({stage, done, total});
        if (e->fireAt) {
            lp_cancel_fire(e->fireAt);
            // Longer than the interval between reports: any report still to come would be due by now.
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
        }
    }
    // One stage, a fixed total, never going back, ending at the total.
    bool ends(int stage, uint64_t total) const {
        if (all.empty() || all.back().done != total) return false;
        for (size_t i = 0; i < all.size(); ++i)
            if (all[i].stage != stage || all[i].total != total || (i && all[i].done < all[i - 1].done)) return false;
        return true;
    }
};

// A page drawn by a plain and a compressed content stream; 'stored' gets the bytes the two take in the file.
std::string progressPdf(uint64_t* stored) {
    std::string plain, packed;
    for (int i = 0; i < 30000; ++i) plain += "0 0 1 1 re f\n";
    for (int i = 0; i < 30000; ++i) packed += "1 0 0 rg " + std::to_string(i % 97) + " 0 1 1 re f\n";
    const std::string z = zlibCompress(packed);
    *stored = plain.size() + z.size();
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents [4 0 R 5 0 R] >>");
    b.add(streamObj("", plain));
    b.add(streamObj("/Filter /FlateDecode", z));
    return b.build();
}

// The same file with a cross-reference that cannot be found: it is rebuilt when opened.
std::string damaged(std::string pdf) {
    const size_t at = pdf.rfind("startxref\n") + 10;
    return pdf.substr(0, at) + "999999\n%%EOF\n";
}

}  // namespace

TEST_CASE("c api: progress while a page's contents are interpreted") {
    uint64_t stored = 0;
    const std::string pdf = progressPdf(&stored);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    for (int threads : {1, 4}) {
        lp_context* c = nullptr;
        lp_context_options co;
        lp_context_options_init(&co);
        co.threads = threads;
        CHECK(lp_context_create(&co, &c) == LP_OK);
        lp_document* d = nullptr;
        CHECK(lp_document_open_memory(c, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &d) == LP_OK);
        Events e;
        lp_load_options o;
        lp_load_options_init(&o);
        o.progress = Events::add;
        o.progress_user = &e;
        lp_page* page = nullptr;
        CHECK(lp_page_load(d, 0, &o, &page) == LP_OK);
        CHECK(e.ends(LP_STAGE_CONTENTS, stored));
        CHECK(!e.all.empty() && e.all.front().done == 0);
        lp_page_close(page);
        lp_document_close(d);
        lp_context_destroy(c);
    }
    // Cancelled from the callback: the load stops and no final report comes.
    lp_cancel* cancel = nullptr;
    CHECK(lp_cancel_create(&cancel) == LP_OK);
    Events e;
    e.fireAt = cancel;
    lp_load_options o;
    lp_load_options_init(&o);
    o.cancel = cancel;
    o.progress = Events::add;
    o.progress_user = &e;
    lp_page* page = nullptr;
    CHECK(lp_page_load(doc, 0, &o, &page) == LP_ERR_CANCELLED);
    CHECK(page == nullptr);
    CHECK(e.all.size() == 1 && e.all[0].done == 0);
    lp_cancel_destroy(cancel);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: progress and cancellation while a document opens") {
    uint64_t stored = 0;
    const std::string pdf = progressPdf(&stored), broken = damaged(pdf);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_open_options o;
    lp_open_options_init(&o);
    CHECK(o.size == sizeof o);
    Events e;
    o.progress = Events::add;
    o.progress_user = &e;

    // An intact file in memory: nothing to report.
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), &o, nullptr, nullptr, &doc) == LP_OK);
    CHECK(e.all.empty());
    lp_document_close(doc);

    // A damaged one is rebuilt, in bytes of the file.
    doc = nullptr;
    CHECK(lp_document_open_memory(ctx, broken.data(), broken.size(), &o, nullptr, nullptr, &doc) == LP_OK);
    CHECK(e.ends(LP_STAGE_REPAIR, broken.size()));
    lp_document_info info;
    lp_document_info_init(&info);
    CHECK(lp_document_get_info(doc, &info) == LP_OK);
    CHECK(info.page_count == 1);
    lp_document_close(doc);

    // Read through a reader: the bytes read, then nothing more for an intact file.
    struct Source {
        const std::string* data;
        static size_t read(void* user, uint64_t at, void* dst, size_t n) {
            const auto* s = static_cast<Source*>(user)->data;
            if (at >= s->size()) return 0;
            n = std::min<size_t>(n, s->size() - size_t(at));
            std::memcpy(dst, s->data() + at, n);
            return n;
        }
    } src{&pdf};
    lp_reader r;
    lp_reader_init(&r);
    r.length = pdf.size();
    r.read = Source::read;
    r.user = &src;
    e.all.clear();
    doc = nullptr;
    CHECK(lp_document_open_reader(ctx, &r, &o, &doc) == LP_OK);
    CHECK(e.ends(LP_STAGE_READ, pdf.size()));
    lp_document_close(doc);

    // Cancelled before it starts, and from the callback during the repair.
    lp_cancel* cancel = nullptr;
    CHECK(lp_cancel_create(&cancel) == LP_OK);
    o.cancel = cancel;
    lp_cancel_fire(cancel);
    e.all.clear();
    doc = nullptr;
    CHECK(lp_document_open_memory(ctx, broken.data(), broken.size(), &o, nullptr, nullptr, &doc) == LP_ERR_CANCELLED);
    CHECK(doc == nullptr);
    CHECK(e.all.empty());
    lp_cancel_reset(cancel);
    e.fireAt = cancel;
    CHECK(lp_document_open_memory(ctx, broken.data(), broken.size(), &o, nullptr, nullptr, &doc) == LP_ERR_CANCELLED);
    CHECK(doc == nullptr);
    CHECK(e.all.size() == 1);
    lp_cancel_reset(cancel);
    e.fireAt = nullptr;
    // Options of an unknown size are refused.
    o.size = 0;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), &o, nullptr, nullptr, &doc) == LP_ERR_ARGUMENT);
    lp_cancel_destroy(cancel);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: signature containers: objects, signatures, manifests, references and the PDF inside") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    auto text = [](const unsigned char* p, size_t n) { return std::string(reinterpret_cast<const char*>(p), n); };
    const std::string s1 = text(kAsicSignature1, sizeof kAsicSignature1);
    const leyenda::cms::Attribute ts{std::string(leyenda::cms::oid::kSignatureTimeStamp),
                                     {leyenda::der::Bytes(std::begin(kAsicSignature1Timestamp), std::end(kAsicSignature1Timestamp))}};
    const leyenda::der::Bytes s1ts =
        leyenda::cms::addUnsignedAttribute(reinterpret_cast<const uint8_t*>(s1.data()), s1.size(), ts);
    const leyenda::cms::Attribute cs{std::string(leyenda::cms::oid::kCounterSignature),
                                     {leyenda::der::Bytes(std::begin(kAsicCounterSignature1), std::end(kAsicCounterSignature1))}};
    const leyenda::der::Bytes s1cs = leyenda::cms::addUnsignedAttribute(s1ts.data(), s1ts.size(), cs);
    leyenda::zip::Writer w;
    w.add("mimetype", "application/vnd.etsi.asic-e+zip", false);
    w.add("notes.txt", text(kAsicNotes, sizeof kAsicNotes), true);
    w.add("document.pdf", text(kAsicPdf, sizeof kAsicPdf), true);
    w.add("META-INF/ASiCManifest001.xml", text(kAsicManifest1, sizeof kAsicManifest1), true);
    w.add("META-INF/signature001.p7s", std::string(s1cs.begin(), s1cs.end()), true);
    w.add("META-INF/ASiCManifest002.xml", text(kAsicManifest2, sizeof kAsicManifest2), true);
    w.add("META-INF/signature002.p7s", text(kAsicSignature2, sizeof kAsicSignature2), true);
    const std::string z = w.finish();

    lp_asic* a = nullptr;
    CHECK(lp_asic_open_memory(nullptr, z.data(), z.size(), nullptr, &a) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_open_memory(ctx, z.data(), z.size(), nullptr, nullptr) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_open_memory(ctx, "PK", 2, nullptr, &a) == LP_ERR_FORMAT && a == nullptr);
    CHECK(std::strstr(lp_error_message(), "ZIP") != nullptr);
    REQUIRE(lp_asic_open_memory(ctx, z.data(), z.size(), "signed.asice", &a) == LP_OK && a);

    lp_asic_info info;
    lp_asic_info_init(&info);
    CHECK(info.main_object == -1);
    REQUIRE(lp_asic_get_info(a, &info) == LP_OK);
    CHECK(info.kind == LP_ASIC_E && std::string(info.mime_type) == "application/vnd.etsi.asic-e+zip");
    CHECK(info.object_count == 2 && info.signature_count == 3 && info.manifest_count == 2);
    CHECK(info.main_object == 1 && std::string(info.problems).empty());
    CHECK(lp_asic_object_count(a) == 2 && lp_asic_signature_count(a) == 3 && lp_asic_manifest_count(a) == 2);
    CHECK(lp_asic_main_object(a) == 1 && lp_asic_main_object(nullptr) == -1 && lp_asic_object_count(nullptr) == 0);

    lp_asic_object o;
    lp_asic_object_init(&o);
    REQUIRE(lp_asic_object_get(a, 1, &o) == LP_OK);
    CHECK(std::string(o.name) == "document.pdf" && o.length == sizeof kAsicPdf && o.signature_count == 2);
    CHECK(std::string(o.mime_type) == "application/pdf");
    CHECK(lp_asic_object_get(a, 2, &o) == LP_ERR_ARGUMENT && lp_asic_object_get(a, -1, &o) == LP_ERR_ARGUMENT);
    o.size = 4;
    CHECK(lp_asic_object_get(a, 0, &o) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_object_data(a, 2, nullptr, 0) == -1);
    const int64_t n = lp_asic_object_data(a, lp_asic_main_object(a), nullptr, 0);
    REQUIRE(n == int64_t(sizeof kAsicPdf));
    std::vector<char> pdf(size_t(n), '\0');
    CHECK(lp_asic_object_data(a, 1, pdf.data(), pdf.size()) == n);
    CHECK(std::memcmp(pdf.data(), kAsicPdf, pdf.size()) == 0);
    lp_document* doc = nullptr;
    REQUIRE(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    lp_document_info di;
    lp_document_info_init(&di);
    CHECK(lp_document_get_info(doc, &di) == LP_OK && di.page_count == 1 && !di.repaired);
    lp_document_close(doc);

    for (int i = 0; i < 2; ++i) {
        const int at = i == 0 ? 0 : 2;  // the counter-signature of the first is between them
        lp_asic_signature sg;
        lp_asic_signature_init(&sg);
        CHECK(sg.manifest == -1 && sg.counter_signature_of == -1);
        REQUIRE(lp_asic_signature_get(a, at, &sg) == LP_OK);
        CHECK(sg.counter_signature_of == -1);
        CHECK(sg.format == LP_ASIC_CADES && sg.manifest == i && sg.cover_count == 2 && sg.certificate_count == 1);
        CHECK(sg.digest == LP_CHECK_PASSED && sg.value == LP_CHECK_PASSED && sg.signing_certificate == LP_CHECK_PASSED);
        CHECK(sg.references == LP_CHECK_PASSED && std::string(sg.problems).empty());
        CHECK(sg.has_signing_time && sg.signing_time > 1700000000 && std::string(sg.digest_algorithm) == "SHA-256");
        CHECK(sg.timestamped == (i == 0) && sg.level == (i == 0 ? LP_ASIC_LEVEL_B_T : LP_ASIC_LEVEL_B_B));
        CHECK(sg.timestamp == (i == 0 ? LP_CHECK_PASSED : LP_CHECK_NOT_DONE));
        CHECK(std::string(sg.signer) == (i == 0 ? "LeyendaPDF Container Signer One" : "LeyendaPDF Container Signer Two"));
        CHECK(lp_asic_signature_covers(a, at, 0) == 1 && lp_asic_signature_covers(a, at, 1) == 0);
        CHECK(lp_asic_signature_covers(a, at, 2) == -1 && lp_asic_signature_covers(a, at, -1) == -1);
        const int64_t cn = lp_asic_signature_certificate(a, at, 0, nullptr, 0);
        CHECK(cn > 100);
        std::vector<uint8_t> certDer(static_cast<size_t>(cn));
        CHECK(lp_asic_signature_certificate(a, at, 0, certDer.data(), certDer.size()) == cn && certDer[0] == 0x30);
        lp_certificate* cert = nullptr;
        CHECK(lp_certificate_open(certDer.data(), certDer.size(), &cert) == LP_OK);
        lp_certificate_close(cert);
        CHECK(lp_asic_signature_certificate(a, at, 1, nullptr, 0) == -1);
    }
    lp_asic_signature sg;
    lp_asic_signature_init(&sg);
    REQUIRE(lp_asic_signature_get(a, 1, &sg) == LP_OK);
    CHECK(sg.counter_signature_of == 0 && sg.cover_count == 0 && sg.format == LP_ASIC_CADES && sg.manifest == -1);
    CHECK(sg.digest == LP_CHECK_PASSED && sg.value == LP_CHECK_PASSED && sg.level == LP_ASIC_LEVEL_B_B);
    CHECK(lp_asic_signature_get(a, 3, &sg) == LP_ERR_ARGUMENT && lp_asic_signature_get(nullptr, 0, &sg) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_signature_covers(nullptr, 0, 0) == -1 && lp_asic_signature_certificate(a, 5, 0, nullptr, 0) == -1);

    lp_asic_manifest m;
    lp_asic_manifest_init(&m);
    CHECK(m.signature == -1);
    REQUIRE(lp_asic_manifest_get(a, 1, &m) == LP_OK);
    CHECK(std::string(m.name) == "META-INF/ASiCManifest002.xml" && !m.is_archive && !m.is_evidence_record);
    CHECK(m.signature == 2);
    CHECK(std::string(m.signature_name) == "META-INF/signature002.p7s" && m.reference_count == 2);
    CHECK(m.references == LP_CHECK_PASSED && std::string(m.problems).empty());
    CHECK(lp_asic_manifest_get(a, 2, &m) == LP_ERR_ARGUMENT);
    lp_asic_reference r;
    lp_asic_reference_init(&r);
    CHECK(r.object == -1);
    REQUIRE(lp_asic_manifest_reference(a, 1, 0, &r) == LP_OK);
    CHECK(std::string(r.uri) == "document.pdf" && std::string(r.mime_type) == "application/pdf");
    CHECK(r.object == 1 && r.found && !r.rootfile && r.digest == LP_CHECK_PASSED);
    CHECK(lp_asic_manifest_reference(a, 1, 2, &r) == LP_ERR_ARGUMENT && lp_asic_manifest_reference(a, 2, 0, &r) == LP_ERR_ARGUMENT);
    lp_asic_close(a);
    lp_asic_close(nullptr);

    // another mimetype is not a container
    leyenda::zip::Writer w2;
    w2.add("mimetype", "application/epub+zip", false);
    w2.add("a.txt", "a", false);
    const std::string epub = w2.finish();
    a = nullptr;
    CHECK(lp_asic_open_memory(ctx, epub.data(), epub.size(), nullptr, &a) == LP_ERR_FORMAT && a == nullptr);
    CHECK(std::strstr(lp_error_message(), "mimetype") != nullptr);

    // an evidence record with its manifest, and a name in code page 437
    leyenda::zip::Writer w3;
    w3.add("notes.txt", text(kAsicNotes, sizeof kAsicNotes), false);
    w3.add("META-INF/ASiCEvidenceRecordManifest001.xml",
           "<ASiCManifest xmlns=\"http://uri.etsi.org/02918/v1.2.1#\"><SigReference URI=\"META-INF/evidencerecord001.ers\"/>"
           "<DataObjectReference URI=\"notes.txt\"/></ASiCManifest>",
           false);
    w3.add("META-INF/evidencerecord001.ers", std::string("\x30\x00", 2), false);
    w3.add("plain-X.txt", "x", false);
    std::string er = w3.finish();
    for (size_t at = er.find("plain-X"); at != std::string::npos; at = er.find("plain-X", at + 1)) er[at + 6] = '\x84';
    a = nullptr;
    REQUIRE(lp_asic_open_memory(ctx, er.data(), er.size(), "records.asice", &a) == LP_OK);
    REQUIRE(lp_asic_signature_count(a) == 1 && lp_asic_manifest_count(a) == 1 && lp_asic_object_count(a) == 2);
    REQUIRE(lp_asic_signature_get(a, 0, &sg) == LP_OK);
    CHECK(sg.format == LP_ASIC_EVIDENCE_RECORD && sg.manifest == 0 && sg.cover_count == 1 && sg.digest == LP_CHECK_NOT_DONE);
    REQUIRE(lp_asic_manifest_get(a, 0, &m) == LP_OK);
    CHECK(m.is_evidence_record && !m.is_archive && m.signature == 0);
    lp_asic_object_init(&o);
    REQUIRE(lp_asic_object_get(a, 1, &o) == LP_OK);
    CHECK(std::string(o.name) == "plain-\xc3\xa4.txt");
    lp_asic_close(a);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: signature containers written: null arguments, sizes and the entries kept") {
    lp_context* ctx = nullptr;
    REQUIRE(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_asic_file f;
    lp_asic_file_init(&f);
    CHECK(f.size == sizeof f && f.name == nullptr && f.data == nullptr && f.length == 0);
    lp_asic_file_init(nullptr);
    f.name = "document.pdf";
    f.data = kAsicPdf;
    f.length = sizeof kAsicPdf;
    lp_asic* a = nullptr;
    CHECK(lp_asic_create(ctx, LP_ASIC_E, nullptr, 1, 0, &a) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_create(ctx, LP_ASIC_E, &f, 1, 0, nullptr) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_create(ctx, LP_ASIC_E, &f, 1, -5, &a) == LP_ERR_ARGUMENT);
    f.size = 4;
    CHECK(lp_asic_create(ctx, LP_ASIC_E, &f, 1, 0, &a) == LP_ERR_ARGUMENT);
    f.size = sizeof f;
    f.name = "META-INF/x.pdf";
    CHECK(lp_asic_create(ctx, LP_ASIC_E, &f, 1, 0, &a) == LP_ERR_ARGUMENT);
    CHECK(std::strstr(lp_error_message(), "reserved") != nullptr);
    f.name = "document.pdf";
    REQUIRE(lp_asic_create(ctx, LP_ASIC_E, &f, 1, 0, &a) == LP_OK && a);
    // the bytes open as they are, and give the same container
    const int64_t n = lp_asic_data(a, nullptr, 0);
    REQUIRE(n > 0);
    std::vector<char> bytes(static_cast<size_t>(n));
    CHECK(lp_asic_data(a, bytes.data(), bytes.size()) == n);
    CHECK(lp_asic_data(a, bytes.data(), 3) == n);
    lp_asic* back = nullptr;
    REQUIRE(lp_asic_open_memory(ctx, bytes.data(), bytes.size(), nullptr, &back) == LP_OK);
    CHECK(lp_asic_data(back, nullptr, 0) == n && lp_asic_object_count(back) == 1);
    lp_asic_close(back);

    lp_asic_sign_options o;
    lp_asic_sign_options_init(&o);
    lp_asic_sign_options_init(nullptr);
    CHECK(o.size == sizeof o && o.objects == nullptr && o.rootfile == nullptr && o.commitment == LP_COMMITMENT_NONE);
    o.certificate = kPkiLeaf;
    o.certificate_size = sizeof kPkiLeaf;
    lp_asic_sign_session* s = nullptr;
    CHECK(lp_asic_sign_prepare(nullptr, &o, &s) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_sign_prepare(a, nullptr, &s) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_sign_prepare(a, &o, nullptr) == LP_ERR_ARGUMENT);
    o.country = "\xff";
    CHECK(lp_asic_sign_prepare(a, &o, &s) == LP_ERR_ARGUMENT);
    o.country = nullptr;
    o.chain_count = 1;
    CHECK(lp_asic_sign_prepare(a, &o, &s) == LP_ERR_ARGUMENT);
    o.chain_count = 0;
    o.object_count = 1;
    CHECK(lp_asic_sign_prepare(a, &o, &s) == LP_ERR_ARGUMENT);
    o.object_count = 0;
    REQUIRE(lp_asic_sign_prepare(a, &o, &s) == LP_OK && s);
    CHECK(lp_asic_sign_session_data(s, LP_SIGN_DATA_DIGEST_INFO, nullptr, 0) == 51);  // RSA
    CHECK(lp_asic_sign_session_set_signature(nullptr, "x", 1, 0) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_sign_session_set_signature(s, nullptr, 1, 0) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_sign_session_set_signature(s, "x", 1, LP_SIGN_ECDSA_RAW) == LP_ERR_ARGUMENT);  // not ECDSA
    CHECK(lp_asic_sign_session_set_timestamp(nullptr, "x", 1) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_sign_session_set_timestamp(s, "x", 1) == LP_ERR_ARGUMENT);  // nothing to time-stamp yet
    lp_asic* out = nullptr;
    CHECK(lp_asic_sign_session_write(nullptr, a, &out) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_sign_session_write(s, nullptr, &out) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_sign_session_write(s, a, nullptr) == LP_ERR_ARGUMENT);
    const uint8_t value[256] = {1};
    REQUIRE(lp_asic_sign_session_set_signature(s, value, sizeof value, 0) == LP_OK);
    REQUIRE(lp_asic_sign_session_write(s, a, &out) == LP_OK && out);
    lp_asic_sign_session* none = nullptr;
    CHECK(lp_asic_sign_session_load(nullptr, 1, &none) == LP_ERR_ARGUMENT && !none);
    lp_asic_sign_session_close(s);
    lp_asic_signature sg;
    lp_asic_signature_init(&sg);
    REQUIRE(lp_asic_signature_get(out, 0, &sg) == LP_OK);
    CHECK(sg.digest == LP_CHECK_PASSED && sg.value == LP_CHECK_FAILED && sg.references == LP_CHECK_PASSED);

    lp_asic_timestamp_options t;
    lp_asic_timestamp_options_init(&t);
    lp_asic_timestamp_options_init(nullptr);
    CHECK(lp_asic_timestamp_prepare(nullptr, &t, &s) == LP_ERR_ARGUMENT);
    t.digest = 9;
    CHECK(lp_asic_timestamp_prepare(out, &t, &s) == LP_ERR_ARGUMENT);
    lp_validation* v = nullptr;
    CHECK(lp_asic_validation_begin(nullptr, &v) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_validation_begin(out, nullptr) == LP_ERR_ARGUMENT);
    REQUIRE(lp_asic_validation_begin(out, &v) == LP_OK);
    lp_asic* aug = nullptr;
    CHECK(lp_asic_validation_apply(nullptr, out, 0, &aug) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_validation_apply(v, nullptr, 0, &aug) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_validation_apply(v, out, -2, &aug) == LP_ERR_ARGUMENT);
    lp_validation_close(v);
    lp_asic_close(out);
    lp_asic_close(a);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: the background painted as the page is drawn is the one painted beforehand") {
    // Overprinting CMYK (drawn through separations when simulated), translucent RGB and text; and a page that
    // blends in CMYK (drawn through separations always). Drawn over junk with the background painted by the
    // renderer, and with background 0 over a bitmap painted that colour first.
    for (bool cmykGroup : {false, true}) {
        PdfBuilder pb;
        pb.add("<< /Type /Catalog /Pages 2 0 R >>");
        pb.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        pb.add(std::string("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 120 90] /Contents 4 0 R ") +
               (cmykGroup ? "/Group << /S /Transparency /CS /DeviceCMYK >> " : "") +
               "/Resources << /ExtGState << /O << /OP true /op true /OPM 1 >> /H << /ca 0.5 >> "
               "/M << /BM /Multiply /ca 0.8 >> >> /Font << /F1 << /Type /Font /Subtype /Type1 "
               "/BaseFont /Helvetica >> >> >> >>");
        pb.add(streamObj("", "0.8 0 0 0 k 5 5 70 50 re f q /O gs 0 0.7 0 0 k 30 20 70 50 re f 0 0 0.9 0 k 50 10 30 70 "
                             "re f Q q /H gs 0 0.3 1 rg 10 40 90 30 re f Q q /M gs 0 0.5 0.2 0.1 k 20 15 60 60 re f "
                             "0 0 0 0.6 k 60 30 50 20 re f Q BT /F1 14 Tf 12 70 Td (Backdrop) Tj ET"));
        const std::string pdf = pb.build();
        lp_context* ctx = nullptr;
        REQUIRE(lp_context_create(nullptr, &ctx) == LP_OK);
        lp_document* doc = nullptr;
        REQUIRE(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
        lp_page* page = nullptr;
        REQUIRE(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
        const int w = 241, h = 181;
        for (int overprint : {LP_OVERPRINT_OFF, LP_OVERPRINT_ON})
            for (uint32_t argb : {0xffffffffu, 0xff336699u})
                for (int threads : {1, 3}) {
                    lp_render_params rp;
                    lp_render_params_init(&rp);
                    rp.overprint = overprint;
                    rp.threads = threads;
                    rp.background = argb;
                    lp_page_box box;
                    lp_page_box_init(&box);
                    lp_page_get_box(page, &box);
                    lp_fit_matrix_size(&box, w, h, rp.matrix);
                    std::vector<uint32_t> a(size_t(w) * h, 0x5a3c1e77u);
                    lp_bitmap ba{a.data(), w, h, size_t(w) * 4, LP_RGBA8};
                    REQUIRE(lp_page_render(page, &rp, &ba) == LP_OK);
                    const uint32_t rgba = 0xff000000u | (argb >> 16 & 0xff) | (argb & 0xff00) | (argb & 0xff) << 16;
                    std::vector<uint32_t> b(size_t(w) * h, rgba);
                    lp_bitmap bb{b.data(), w, h, size_t(w) * 4, LP_RGBA8};
                    rp.background = 0;
                    REQUIRE(lp_page_render(page, &rp, &bb) == LP_OK);
                    size_t diff = 0;
                    for (size_t i = 0; i < a.size(); ++i) diff += a[i] != b[i];
                    CHECK_MSG(diff == 0, std::string(cmykGroup ? "CMYK group" : "no group") + ", overprint " +
                                             std::to_string(overprint) + ", background " + std::to_string(argb) +
                                             ", threads " + std::to_string(threads) + ": " + std::to_string(diff) +
                                             " px");
                }
        lp_page_close(page);
        lp_document_close(doc);
        lp_context_destroy(ctx);
    }
}

TEST_CASE("c api: a bitmap of more pixels than max_pixels is refused before anything is drawn") {
    PdfBuilder pb;
    pb.add("<< /Type /Catalog /Pages 2 0 R >>");
    pb.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    pb.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 30] /Contents 4 0 R >>");
    pb.add(streamObj("", "1 0 0 rg 0 0 40 30 re f"));
    const std::string pdf = pb.build();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    lp_page* page = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
    REQUIRE(page);
    std::vector<uint32_t> px(40 * 30, 0x12345678u);
    lp_bitmap b{px.data(), 40, 30, 40 * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    CHECK(rp.max_pixels == 0);  // no limit by default
    rp.max_pixels = 40 * 30 - 1;
    CHECK(lp_page_render(page, &rp, &b) == LP_ERR_MEMORY);
    CHECK(px[0] == 0x12345678u);  // nothing drawn, not even the background
    rp.max_pixels = 40 * 30;
    CHECK(lp_page_render(page, &rp, &b) == LP_OK);
    CHECK(px[0] != 0x12345678u);
    // Parameters from before max_pixels (a smaller size) draw without a limit; one byte short of them is refused.
    std::fill(px.begin(), px.end(), 0x12345678u);
    rp.max_pixels = 1;
    rp.size = uint32_t(offsetof(lp_render_params, max_pixels));
    CHECK(lp_page_render(page, &rp, &b) == LP_OK);
    CHECK(px[0] != 0x12345678u);
    rp.size -= 1;
    CHECK(lp_page_render(page, &rp, &b) == LP_ERR_ARGUMENT);
    lp_page_close(page);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: forms nested past the depth limit are reported as dropped, those within it are drawn") {
    // A chain of n forms, each drawing the next (distinct objects: not a cycle); the last fills a square.
    auto dropped = [](int n) -> uint32_t {
        PdfBuilder pb;
        pb.add("<< /Type /Catalog /Pages 2 0 R >>");
        pb.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        pb.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R "
               "/Resources << /XObject << /F 5 0 R >> >> >>");
        pb.add(streamObj("", "/F Do"));
        for (int k = 0; k < n; ++k)
            pb.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /XObject << /F " +
                                 std::to_string(6 + k) + " 0 R >> >>",
                             k == n - 1 ? "0 0 100 100 re f" : "/F Do"));
        const std::string pdf = pb.build();
        lp_context* ctx = nullptr;
        CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
        lp_document* doc = nullptr;
        CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
        lp_page* page = nullptr;
        CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
        uint32_t d = ~0u;
        if (page) {
            const double m[6] = {0.5, 0, 0, -0.5, 0, 50};
            const std::vector<uint32_t> px = render(page, 50, 50, m, 1);
            d = lp_page_dropped(page);
            if (d == 0) CHECK((px[25 * 50 + 25] & 0xffffff) == 0);  // the innermost square is drawn, black
            lp_page_close(page);
        }
        lp_document_close(doc);
        lp_context_destroy(ctx);
        return d;
    };
    // Near the limit the interpreter's stack guard may cut sooner, by how much stack each level takes here.
    CHECK(dropped(40) == 0);
    CHECK(dropped(70) == LP_DROP_FORM_DEPTH);
}

TEST_CASE("c api: the strict profile is set at open, by size, and on the document") {
    // A Type 3 glyph in render mode 3: painted only with LP_STRICT_TYPE3_RENDER_MODES.
    PdfBuilder pb;
    pb.add("<< /Type /Catalog /Pages 2 0 R >>");
    pb.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    pb.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 30] /Contents 4 0 R /Resources << /Font << /F 5 0 R >> >> >>");
    pb.add(streamObj("", "3 Tr 0 g BT /F 20 Tf 10 5 Td (a) Tj ET"));
    pb.add("<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] /FontMatrix [0.001 0 0 0.001 0 0] "
           "/CharProcs << /a 6 0 R >> /Encoding << /Differences [97 /a] >> /FirstChar 97 /LastChar 97 /Widths [1000] >>");
    pb.add(streamObj("", "1000 0 0 0 1000 1000 d1 0 0 1000 1000 re f"));
    const std::string pdf = pb.build();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const double m[6] = {1, 0, 0, -1, 0, 30};
    auto painted = [&](lp_page* page) {  // the glyph's middle, page (20, 15)
        const std::vector<uint32_t> px = render(page, 40, 30, m, 1);
        return !px.empty() && (px[size_t(15) * 40 + 20] & 0xffffffu) == 0;
    };
    auto open = [&](const lp_open_options* o, lp_document** doc) {
        *doc = nullptr;
        return lp_document_open_memory(ctx, pdf.data(), pdf.size(), o, nullptr, nullptr, doc);
    };
    lp_open_options o;
    lp_open_options_init(&o);
    CHECK(o.strict == 0);
    lp_document* doc = nullptr;
    // Default: none.
    CHECK(open(&o, &doc) == LP_OK);
    REQUIRE(doc);
    CHECK(lp_document_strict(doc) == 0);
    lp_page* before = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &before) == LP_OK);
    REQUIRE(before);
    CHECK(!painted(before));
    // The setter: pages loaded after it use the new bits, those loaded before keep theirs.
    CHECK(lp_document_set_strict(doc, LP_STRICT_TYPE3_RENDER_MODES) == LP_OK);
    CHECK(lp_document_strict(doc) == LP_STRICT_TYPE3_RENDER_MODES);
    lp_page* after = nullptr;
    CHECK(lp_page_load(doc, 0, nullptr, &after) == LP_OK);
    REQUIRE(after);
    CHECK(painted(after));
    CHECK(!painted(before));
    // Unknown bits are refused and change nothing.
    CHECK(lp_document_set_strict(doc, 32) == LP_ERR_ARGUMENT);
    CHECK(lp_document_set_strict(doc, LP_STRICT_ALL | 0x80000000u) == LP_ERR_ARGUMENT);
    CHECK(lp_document_strict(doc) == LP_STRICT_TYPE3_RENDER_MODES);
    CHECK(lp_document_set_strict(nullptr, 0) == LP_ERR_ARGUMENT);
    CHECK(lp_document_strict(nullptr) == 0);
    CHECK(lp_document_set_strict(doc, 0) == LP_OK);
    CHECK(lp_document_strict(doc) == 0);
    lp_page_close(after);
    lp_page_close(before);
    lp_document_close(doc);
    // The open option.
    o.strict = LP_STRICT_ALL;
    CHECK(open(&o, &doc) == LP_OK);
    REQUIRE(doc);
    CHECK(lp_document_strict(doc) == LP_STRICT_ALL);
    CHECK(lp_page_load(doc, 0, nullptr, &after) == LP_OK);
    REQUIRE(after);
    CHECK(painted(after));
    lp_page_close(after);
    CHECK(lp_document_set_strict(doc, LP_STRICT_POINT_BLEND) == LP_OK);
    CHECK(lp_document_strict(doc) == LP_STRICT_POINT_BLEND);
    CHECK(LP_STRICT_ALL == 31);
    lp_document_close(doc);
    // Options from before 'strict' (a smaller size) open with none; one byte short of them is refused.
    o.size = uint32_t(offsetof(lp_open_options, strict));
    CHECK(open(&o, &doc) == LP_OK);
    REQUIRE(doc);
    CHECK(lp_document_strict(doc) == 0);
    lp_document_close(doc);
    o.size -= 1;
    CHECK(open(&o, &doc) == LP_ERR_ARGUMENT);
    CHECK(doc == nullptr);
    // Unknown bits at open are refused, by every opening call.
    lp_open_options_init(&o);
    o.strict = 32;
    CHECK(open(&o, &doc) == LP_ERR_ARGUMENT);
    CHECK(doc == nullptr);
    lp_reader r;
    lp_reader_init(&r);
    r.length = pdf.size();
    r.user = const_cast<std::string*>(&pdf);
    r.read = [](void* user, uint64_t at, void* dst, size_t n) -> size_t {
        const std::string& s = *static_cast<const std::string*>(user);
        if (at > s.size()) return 0;
        n = std::min<size_t>(n, s.size() - size_t(at));
        std::memcpy(dst, s.data() + at, n);
        return n;
    };
    CHECK(lp_document_open_reader(ctx, &r, &o, &doc) == LP_ERR_ARGUMENT);
    o.strict = LP_STRICT_DEEP_NESTING;
    CHECK(lp_document_open_reader(ctx, &r, &o, &doc) == LP_OK);
    REQUIRE(doc);
    CHECK(lp_document_strict(doc) == LP_STRICT_DEEP_NESTING);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

// Frames the size of a released build's: optimized, and without a sanitizer that enlarges them.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
#define RELEASE_FRAMES 0
#elif (defined(__GNUC__) || defined(__clang__)) && !defined(__OPTIMIZE__)
#define RELEASE_FRAMES 0
#elif defined(_MSC_VER) && defined(_DEBUG)
#define RELEASE_FRAMES 0
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer) || __has_feature(memory_sanitizer)
#define RELEASE_FRAMES 0
#else
#define RELEASE_FRAMES 1
#endif
#else
#define RELEASE_FRAMES 1
#endif

namespace {

enum class Nest { Form, Alpha, Isolated, Knockout, Multiply, Darken, Hue, SoftMask, Mix, Clip, Type3, Pattern };

// A page of 100 units that draws n levels of one kind of nesting, each drawn by the one before it.
std::string nestedPage(Nest kind, int n) {
    const auto ref = [](int obj) { return std::to_string(obj) + " 0 R"; };
    const int first = 5;  // the object of the first level
    PdfBuilder pb;
    pb.add("<< /Type /Catalog /Pages 2 0 R >>");
    pb.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    const auto page = [&](const std::string& resources, const std::string& content) {
        pb.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << " + resources + " >> >>");
        pb.add(streamObj("", content));
    };
    if (kind == Nest::Type3) {
        const std::string show = "BT /T 100 Tf (a) Tj ET";
        page("/Font << /T " + ref(first) + " >>", show);
        for (int k = 0; k < n; ++k) {
            const bool last = k == n - 1;
            pb.add("<< /Type /Font /Subtype /Type3 /FontBBox [0 0 100 100] /FontMatrix [.01 0 0 .01 0 0] /CharProcs << /a " +
                   ref(first + 2 * k + 1) + " >> /Encoding << /Differences [97 /a] >> /FirstChar 97 /LastChar 97 /Widths [100]" +
                   (last ? "" : " /Resources << /Font << /T " + ref(first + 2 * (k + 1)) + " >> >>") + " >>");
            pb.add(streamObj("", "100 0 d0 " + (last ? "0 0 90 90 re f" : show)));
        }
        return pb.build();
    }
    if (kind == Nest::Pattern) {
        page("/Pattern << /P " + ref(first) + " >>", "/Pattern cs /P scn 0 0 100 100 re f");
        for (int k = 0; k < n; ++k) {
            const bool last = k == n - 1;
            pb.add(streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 50 50] /XStep 50 /YStep 50 "
                             "/Resources << " + (last ? "" : "/Pattern << /P " + ref(first + k + 1) + " >>") + " >>",
                             last ? "0 0 50 50 re f" : "/Pattern cs /P scn 0 0 50 50 re f"));
        }
        return pb.build();
    }
    const auto group = [&](int k) -> std::string {
        const std::string g = "/Group << /S /Transparency ";
        switch (kind) {
            case Nest::Form: case Nest::Clip: return "";
            case Nest::Isolated: case Nest::Multiply: return g + "/I true >>";
            case Nest::Knockout: return g + "/K true >>";
            case Nest::SoftMask: return g + "/CS /DeviceGray >>";
            case Nest::Mix: return k % 4 == 3 ? "" : g + (k % 4 == 1 ? "/I true >>" : k % 4 == 2 ? "/K true >>" : ">>");
            default: return g + ">>";
        }
    };
    // The graphics state that draws level k.
    const auto state = [&](int k) -> std::string {
        const std::string mask = "/SMask << /S /Luminosity /G " + ref(first + k) + " >>";
        switch (kind) {
            case Nest::Form: case Nest::Clip: return "";
            case Nest::Multiply: return "/BM /Multiply";
            case Nest::Darken: return "/BM /Darken";
            case Nest::Hue: return "/BM /Hue /ca .9";
            case Nest::SoftMask: return mask;
            case Nest::Mix: return k % 4 == 0 ? "/ca .9" : k % 4 == 1 ? "/BM /Multiply" : k % 4 == 2 ? mask : "/BM /Hue";
            default: return "/ca .9";
        }
    };
    const auto resources = [&](int k) {
        return "/XObject << /F " + ref(first + k) + " >> /ExtGState << /G << " + state(k) + " >> >>";
    };
    const std::string draw = kind == Nest::SoftMask ? "q /G gs 1 0 0 rg 0 0 100 100 re f Q" : "q /G gs /F Do Q";
    page(resources(0), draw);
    for (int k = 0; k < n; ++k) {
        const bool last = k == n - 1;
        const std::string clip = kind == Nest::Clip ? "5 5 m 95 9 l 90 95 l h W n " : "";
        pb.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] " + group(k) + " /Resources << " +
                             (last ? "" : resources(k + 1)) + " >>",
                         last ? "0 0 1 rg 1 1 98 98 re f" : clip + "0 1 0 rg 0 0 3 3 re f " + draw));
    }
    return pb.build();
}

}  // namespace

TEST_CASE("c api: the limits of point-sampled groups are set at open, by size, and on the document") {
    // A group composited with Difference over strips a fifth of a pixel wide, blended point by point: with no room
    // for its textures (1 byte) or no work (1 point) it is drawn from each pixel's mean colour instead.
    std::string strips = "0 0 0 RG 0.1 w", over = "1 1 1 RG 0.12 w";
    for (int i = 0; i < 200; ++i) {
        char seg[80];
        snprintf(seg, sizeof seg, " %.3f 0 m %.3f 40 l", 0.2 * i + 0.05, 0.2 * i + 0.05);
        strips += seg;
        snprintf(seg, sizeof seg, " %.3f 0 m %.3f 40 l", 0.2 * i + 0.11, 0.2 * i + 0.11);
        over += seg;
    }
    PdfBuilder pb;
    pb.add("<< /Type /Catalog /Pages 2 0 R >>");
    pb.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    pb.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 40] /Contents 4 0 R /Resources << /XObject << /F0 5 0 R >> >> >>");
    pb.add(streamObj("", "1 g 0 0 40 40 re f /F0 Do"));
    pb.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 40 40] /Group << /S /Transparency /I true >> "
                     "/Resources << /XObject << /F1 6 0 R /F2 7 0 R >> /ExtGState << /D << /BM /Difference >> >> >>",
                     "/F2 Do /D gs /F1 Do"));
    pb.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 40 40] /Group << /S /Transparency /I true >>", over + " S"));
    pb.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 40 40]", "1 g 0 0 40 40 re f " + strips + " S"));
    const std::string pdf = pb.build();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const double m[6] = {1, 0, 0, -1, 0, 40};
    auto draw = [&](lp_document* doc) {
        lp_page* page = nullptr;
        CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
        std::vector<uint32_t> px = page ? render(page, 40, 40, m, 2) : std::vector<uint32_t>{};
        lp_page_close(page);
        return px;
    };
    auto open = [&](const lp_open_options* o) -> lp_document* {
        lp_document* doc = nullptr;
        CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), o, nullptr, nullptr, &doc) == LP_OK);
        CHECK(doc != nullptr);
        if (doc) CHECK(lp_document_set_strict(doc, LP_STRICT_POINT_BLEND) == LP_OK);
        return doc;
    };
    lp_open_options o;
    lp_open_options_init(&o);
    CHECK(o.point_texture_bytes == 0);
    CHECK(o.point_work == 0);
    lp_document* doc = open(&o);
    REQUIRE(doc);
    const std::vector<uint32_t> full = draw(doc);
    REQUIRE(!full.empty());
    CHECK(lp_document_strict(doc) == LP_STRICT_POINT_BLEND);
    // On by default; LP_COMPAT_POINT_BLEND_MEAN blends from each pixel's mean colour unless the strict bit is set.
    CHECK(lp_document_set_strict(doc, 0) == LP_OK);
    CHECK(draw(doc) == full);
    CHECK(lp_document_set_compat(doc, LP_COMPAT_POINT_BLEND_MEAN) == LP_OK);
    const std::vector<uint32_t> mean = draw(doc);
    CHECK(mean != full);
    CHECK(lp_document_set_strict(doc, LP_STRICT_POINT_BLEND) == LP_OK);
    CHECK(draw(doc) == full);
    CHECK(lp_document_set_compat(doc, 0) == LP_OK);
    // The setter: renders after it take the new limits; 0 is the default.
    CHECK(lp_document_set_point_limits(doc, 1, 0) == LP_OK);
    CHECK(draw(doc) == mean);
    CHECK(lp_document_set_point_limits(doc, 0, 1) == LP_OK);
    CHECK(draw(doc) == mean);
    CHECK(lp_document_set_point_limits(doc, 0, 0) == LP_OK);
    CHECK(draw(doc) == full);
    CHECK(lp_document_set_point_limits(doc, 0, -1) == LP_ERR_ARGUMENT);
    CHECK(lp_document_set_point_limits(doc, 0, std::nan("")) == LP_ERR_ARGUMENT);
    CHECK(lp_document_set_point_limits(doc, 0, HUGE_VAL) == LP_ERR_ARGUMENT);
    CHECK(lp_document_set_point_limits(nullptr, 0, 0) == LP_ERR_ARGUMENT);
    CHECK(draw(doc) == full);
    lp_document_close(doc);
    // The open options.
    o.point_texture_bytes = 1;
    doc = open(&o);
    CHECK(draw(doc) == mean);
    lp_document_close(doc);
    o.point_texture_bytes = 0;
    o.point_work = 1;
    doc = open(&o);
    CHECK(draw(doc) == mean);
    lp_document_close(doc);
    // Options from before them (a smaller size) take the defaults.
    o.point_texture_bytes = 1;
    o.size = uint32_t(offsetof(lp_open_options, point_texture_bytes));
    doc = open(&o);
    CHECK(draw(doc) == full);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("c api: deep nesting of every kind loads and draws on a thread with a small stack") {
    // 512 KB: what a secondary thread has on macOS. Larger frames get a larger stack.
    const size_t stack = RELEASE_FRAMES ? size_t(512) << 10 : size_t(16) << 20;
    constexpr uint32_t kForm = LP_DROP_FORM_DEPTH, kGroup = LP_DROP_GROUP_DEPTH, kMask = LP_DROP_MASK_DEPTH,
                       kPattern = LP_DROP_PATTERN_DEPTH;
    struct Case {
        Nest kind;
        uint32_t plain, strict;  // what is reported dropped, without and with strict deep nesting
    };
    const Case cases[] = {
        {Nest::Form, kForm, 0},
        {Nest::Alpha, kForm | kGroup, kGroup},
        {Nest::Isolated, kForm | kGroup, kGroup},
        {Nest::Knockout, kForm | kGroup, kGroup},
        {Nest::Multiply, kForm | kGroup, kGroup},
        {Nest::Darken, kForm | kGroup, kGroup},
        {Nest::Hue, kForm | kGroup, kGroup},
        {Nest::SoftMask, kMask | kGroup, kGroup},
        {Nest::Mix, kForm | kGroup, kGroup},
        {Nest::Clip, kForm, 0},
        {Nest::Type3, kForm, 0},
        {Nest::Pattern, kPattern, kPattern},
    };
    struct Run {
        lp_document* doc;
        bool drawn;
        uint32_t dropped;
    };
    lp_context* ctx = nullptr;
    REQUIRE(lp_context_create(nullptr, &ctx) == LP_OK);
    for (const Case& c : cases) {
        const std::string pdf = nestedPage(c.kind, 200);
        for (const bool strict : {false, true}) {
            Run run{nullptr, false, 0};
            CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &run.doc) == LP_OK);
            if (!run.doc) continue;
            if (strict) CHECK(lp_document_set_strict(run.doc, LP_STRICT_DEEP_NESTING) == LP_OK);
            CHECK(leyenda::runOnLargeStack(stack, [](void* p) {
                Run& r = *static_cast<Run*>(p);
                lp_page* page = nullptr;
                if (lp_page_load(r.doc, 0, nullptr, &page) != LP_OK) return;
                const double m[6] = {2, 0, 0, -2, 0, 200};
                r.drawn = !render(page, 200, 200, m, 1).empty();
                r.dropped = lp_page_dropped(page);
                lp_page_close(page);
            }, &run));
            CHECK(run.drawn);
            const uint32_t want = strict ? c.strict : c.plain;
#if RELEASE_FRAMES
            if (c.kind == Nest::SoftMask && !strict) {
                // Each level is a mask and a form: which of their limits comes first depends on the frames.
                CHECK((run.dropped & ~kForm & ~kMask) == (want & ~kForm & ~kMask));
                CHECK((run.dropped & (kForm | kMask)) != 0);
            } else {
                CHECK(run.dropped == want);
            }
#else
            CHECK((run.dropped != 0) == (want != 0));  // the levels that fit vary with the size of the frames
#endif
            lp_document_close(run.doc);
        }
    }
    lp_context_destroy(ctx);
}

TEST_CASE("c api: compatibility switches are set at open, by size, and on the document") {
    // A red fill under a DefaultRGB that turns (r, g, b) into (b, r, g): green unless the defaults are ignored.
    PdfBuilder pb;
    pb.add("<< /Type /Catalog /Pages 2 0 R >>");
    pb.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    pb.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 30] /Contents 4 0 R /Resources << /ColorSpace << "
           "/DefaultRGB [/DeviceN [/R /G /B] /DeviceRGB 5 0 R] >> >> >>");
    pb.add(streamObj("", "1 0 0 rg 0 0 40 30 re f"));
    pb.add(streamObj("/FunctionType 4 /Domain [0 1 0 1 0 1] /Range [0 1 0 1 0 1]", "{ 3 1 roll }"));
    const std::string pdf = pb.build();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const double m[6] = {1, 0, 0, -1, 0, 30};
    auto green = [&](lp_page* page) {
        const std::vector<uint32_t> px = render(page, 40, 30, m, 1);
        return !px.empty() && (px[size_t(15) * 40 + 20] & 0xffffffu) == 0x00ff00u;
    };
    auto open = [&](const lp_open_options* o, lp_document** doc) {
        *doc = nullptr;
        return lp_document_open_memory(ctx, pdf.data(), pdf.size(), o, nullptr, nullptr, doc);
    };
    auto load = [&](lp_document* doc) {
        lp_page* page = nullptr;
        CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
        return page;
    };
    lp_open_options o;
    lp_open_options_init(&o);
    CHECK(o.compat == 0);
    lp_document* doc = nullptr;
    // Default: the defaults apply.
    CHECK(open(&o, &doc) == LP_OK);
    REQUIRE(doc);
    CHECK(lp_document_compat(doc) == 0);
    lp_page* before = load(doc);
    REQUIRE(before);
    CHECK(green(before));
    // The setter: pages loaded after it use the new bits, those loaded before keep theirs.
    CHECK(lp_document_set_compat(doc, LP_COMPAT_IGNORE_DEFAULT_COLORSPACES) == LP_OK);
    CHECK(lp_document_compat(doc) == LP_COMPAT_IGNORE_DEFAULT_COLORSPACES);
    lp_page* after = load(doc);
    REQUIRE(after);
    CHECK(!green(after));
    CHECK(green(before));
    lp_page_close(after);
    // The strict bit applies them all the same.
    CHECK(lp_document_set_strict(doc, LP_STRICT_DEFAULT_COLORSPACES) == LP_OK);
    after = load(doc);
    REQUIRE(after);
    CHECK(green(after));
    lp_page_close(after);
    CHECK(lp_document_set_strict(doc, 0) == LP_OK);
    // Unknown bits are refused and change nothing.
    CHECK(lp_document_set_compat(doc, 4) == LP_ERR_ARGUMENT);
    CHECK(lp_document_set_compat(doc, LP_COMPAT_ALL | 0x80000000u) == LP_ERR_ARGUMENT);
    CHECK(lp_document_compat(doc) == LP_COMPAT_IGNORE_DEFAULT_COLORSPACES);
    CHECK(lp_document_set_compat(nullptr, 0) == LP_ERR_ARGUMENT);
    CHECK(lp_document_compat(nullptr) == 0);
    CHECK(lp_document_set_compat(doc, 0) == LP_OK);
    CHECK(lp_document_compat(doc) == 0);
    lp_page_close(before);
    lp_document_close(doc);
    // The open option.
    o.compat = LP_COMPAT_IGNORE_DEFAULT_COLORSPACES;
    CHECK(open(&o, &doc) == LP_OK);
    REQUIRE(doc);
    CHECK(lp_document_compat(doc) == LP_COMPAT_IGNORE_DEFAULT_COLORSPACES);
    after = load(doc);
    REQUIRE(after);
    CHECK(!green(after));
    lp_page_close(after);
    lp_document_close(doc);
    CHECK(LP_COMPAT_ALL == 3);
    // Options from before 'compat' (the size up to 'strict') open with none, whatever the field holds.
    o.size = uint32_t(offsetof(lp_open_options, compat));
    CHECK(open(&o, &doc) == LP_OK);
    REQUIRE(doc);
    CHECK(lp_document_compat(doc) == 0);
    after = load(doc);
    REQUIRE(after);
    CHECK(green(after));
    lp_page_close(after);
    lp_document_close(doc);
    // Unknown bits at open are refused.
    lp_open_options_init(&o);
    o.compat = 4;
    CHECK(open(&o, &doc) == LP_ERR_ARGUMENT);
    CHECK(doc == nullptr);
    lp_context_destroy(ctx);
}
