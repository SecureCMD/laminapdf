// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The C API: passwords, and one page rendered from many threads at once.
#include <laminapdf/laminapdf.h>

#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "fixtures/generated.inc"
#include "pdf_builder.h"

using namespace lamina::test;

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

TEST_CASE("c api: passwords") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    if (!ctx) return;
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, kPdfAes256, sizeof kPdfAes256, nullptr, nullptr, nullptr, &doc) ==
          LP_ERR_PASSWORD);
    CHECK(doc == nullptr);
    CHECK(lp_document_open_memory(ctx, kPdfAes256, sizeof kPdfAes256, "wrong", nullptr, nullptr, &doc) ==
          LP_ERR_PASSWORD);
    for (const char* pw : {"user", "owner"}) {
        CHECK(lp_document_open_memory(ctx, kPdfAes256, sizeof kPdfAes256, pw, nullptr, nullptr, &doc) == LP_OK);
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
    const std::string path = std::string(LAMINA_TEST_TMP_DIR) + "/fingerprint.pdf";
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
