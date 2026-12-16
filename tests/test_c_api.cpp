// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The C API: passwords, and one page rendered from many threads at once.
#include <laminapdf/laminapdf.h>

#include <cstring>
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
