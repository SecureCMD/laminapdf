// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The view: tiles for a scrolling, zooming viewer.
#include <laminapdf/laminapdf.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "check.h"
#include "pdf_builder.h"

using namespace lamina::test;

namespace {

// n pages of 200 x 300 points, each filled with its own colour, with a black 20 x 20 square 40 points from the
// top-left corner.
std::string colouredPages(int n) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    std::string kids;
    for (int i = 0; i < n; ++i) kids += std::to_string(3 + 2 * i) + " 0 R ";
    b.add("<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(n) + " >>");
    for (int i = 0; i < n; ++i) {
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 300] /Contents " + std::to_string(4 + 2 * i) +
              " 0 R >>");
        const double r = (i % 3 == 0) ? 1 : 0, g = (i % 3 == 1) ? 1 : 0, bl = (i % 3 == 2) ? 1 : 0;
        b.add(streamObj("", std::to_string(r) + " " + std::to_string(g) + " " + std::to_string(bl) +
                                " rg 0 0 200 300 re f 0 g 40 240 20 20 re f"));
    }
    return b.build();
}

uint32_t pageColour(int i) {
    return i % 3 == 0 ? 0xff0000u : i % 3 == 1 ? 0x00ff00u : 0x0000ffu;
}

// What an app does: takes tiles, keeps their pixels, drops evicted ones, draws the list.
struct App {
    struct Held {
        int page, level, w, h;
        double x, y, width, height;
        std::vector<uint8_t> px;
    };
    std::mutex m;
    std::condition_variable cv;
    int wakes = 0;
    std::map<uint64_t, Held> held;
    std::set<uint64_t> evicted;
    bool drewEvicted = false, drewMixed = false;

    static void wake(void* user) {
        App* a = static_cast<App*>(user);
        {
            std::lock_guard<std::mutex> lk(a->m);
            ++a->wakes;
        }
        a->cv.notify_all();
    }

    void pump(lp_view* v) {
        lp_view_tile t[16];
        for (int n; (n = lp_view_take_ready(v, t, 16)) > 0;)
            for (int i = 0; i < n; ++i) {
                Held h{t[i].page, t[i].level, t[i].pixel_width, t[i].pixel_height, t[i].x, t[i].y, t[i].width,
                       t[i].height, {}};
                for (int y = 0; y < h.h; ++y) {
                    const uint8_t* row = static_cast<const uint8_t*>(t[i].pixels) + size_t(y) * t[i].stride;
                    h.px.insert(h.px.end(), row, row + size_t(h.w) * 4);
                }
                held[t[i].id] = std::move(h);
                lp_view_free_pixels(v, t[i].id);
            }
        uint64_t ids[16];
        for (int n; (n = lp_view_take_evicted(v, ids, 16)) > 0;)
            for (int i = 0; i < n; ++i) {
                held.erase(ids[i]);
                evicted.insert(ids[i]);
            }
    }

    // Takes until the screen is complete (or a time limit); returns the last draw list.
    std::vector<lp_view_draw> settle(lp_view* v, uint32_t* state, int sharpLevel) {
        std::vector<lp_view_draw> list;
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        for (;;) {
            pump(v);
            list.resize(4096);
            const int n = lp_view_draw_list(v, list.data(), int(list.size()), state);
            list.resize(size_t(n));
            // A page whose preview is not there yet may show any tiles of it (rather than nothing); the rule
            // checked is for pages drawn over their preview.
            std::set<int> withPreview;
            for (const lp_view_draw& d : list) {
                auto it = held.find(d.id);
                if (it != held.end() && it->second.level == LP_VIEW_PREVIEW) withPreview.insert(it->second.page);
            }
            bool sharp = false, other = false;
            for (const lp_view_draw& d : list) {
                auto it = held.find(d.id);
                if (it == held.end()) {
                    drewEvicted = true;
                    continue;
                }
                if (it->second.level == LP_VIEW_PREVIEW || !withPreview.count(it->second.page)) continue;
                (it->second.level == sharpLevel ? sharp : other) = true;
            }
            if ((sharp && !(*state & LP_VIEW_COMPLETE)) || (sharp && other)) {
                drewMixed = true;
            }
            if (!(*state & LP_VIEW_BUSY) || std::chrono::steady_clock::now() > end) return list;
            std::unique_lock<std::mutex> lk(m);
            cv.wait_for(lk, std::chrono::milliseconds(20));
        }
    }

    // The colour (0xRRGGBB) the draw list shows at layout point (x, y), from the topmost tile there.
    int colourAt(const std::vector<lp_view_draw>& list, double x, double y) {
        int c = -1;
        for (const lp_view_draw& d : list) {
            if (x < d.x || y < d.y || x >= d.x + d.width || y >= d.y + d.height) continue;
            auto it = held.find(d.id);
            if (it == held.end()) continue;
            const Held& h = it->second;
            const int px = std::min(h.w - 1, int((x - d.x) / d.width * h.w));
            const int py = std::min(h.h - 1, int((y - d.y) / d.height * h.h));
            const uint8_t* p = &h.px[(size_t(py) * h.w + px) * 4];
            c = (p[0] << 16) | (p[1] << 8) | p[2];  // LP_RGBA8_PREMULTIPLIED, opaque
        }
        return c;
    }
};

struct Fixture {
    lp_context* ctx = nullptr;
    lp_document* doc = nullptr;
    std::string pdf;
    explicit Fixture(int pages) : pdf(colouredPages(pages)) {
        CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
        CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    }
    ~Fixture() {
        lp_document_close(doc);
        lp_context_destroy(ctx);
    }
};

// Pages one under the other, 10 units apart.
std::vector<double> column(int n) {
    std::vector<double> r;
    for (int i = 0; i < n; ++i) r.insert(r.end(), {0.0, i * 310.0, 200.0, 300.0});
    return r;
}

lp_view* makeView(lp_document* doc, App& app, size_t budget, int threads = 3) {
    lp_view_options o;
    lp_view_options_init(&o);
    o.threads = threads;
    o.tile_size = 64;
    o.preview_size = 32;
    o.format = LP_RGBA8_PREMULTIPLIED;
    o.memory_budget = budget;
    o.wake = App::wake;
    o.user = &app;
    lp_view* v = nullptr;
    CHECK(lp_view_create(doc, &o, &v) == LP_OK);
    return v;
}

}  // namespace

TEST_CASE("view: the screen completes with sharp tiles in the right places") {
    Fixture f(6);
    if (!f.doc) return;
    App app;
    lp_view* v = makeView(f.doc, app, size_t(64) << 20);
    if (!v) return;
    const auto rects = column(6);
    CHECK(lp_view_set_layout(v, rects.data(), 6) == LP_OK);
    lp_viewport vp;
    lp_viewport_init(&vp);
    vp.x = 0, vp.y = 150, vp.width = 200, vp.height = 400;  // the lower half of page 0, page 1, top of page 2
    vp.scale = 1.5;
    CHECK(lp_view_update(v, &vp) == LP_OK);
    lp_view_stats s;
    lp_view_stats_init(&s);
    lp_view_get_stats(v, &s);
    CHECK_EQ(s.level, 2);  // 2^(2/2) = 2 pixels per unit: the first level at least as sharp as 1.5
    uint32_t state = 0;
    const auto list = app.settle(v, &state, 2);
    CHECK(state & LP_VIEW_COMPLETE);
    CHECK(!(state & LP_VIEW_BUSY));
    CHECK(!app.drewEvicted);
    CHECK(!app.drewMixed);
    // Colours where the pages are, the square on page 1 (40-60 right, 40-60 down from its top at 310).
    CHECK_EQ(app.colourAt(list, 100, 200), int(pageColour(0)));
    CHECK_EQ(app.colourAt(list, 100, 400), int(pageColour(1)));
    CHECK_EQ(app.colourAt(list, 50, 360), 0);
    CHECK_EQ(app.colourAt(list, 30, 360), int(pageColour(1)));
    CHECK_EQ(app.colourAt(list, 100, 305), -1);  // the gap between pages: nothing drawn
    // Every sharp tile drawn is 64 pixels or less at 2 pixels per unit, and the sharp tiles cover the screen's
    // part of each visible page exactly once.
    double area = 0;
    for (const lp_view_draw& d : list) {
        const auto& h = app.held[d.id];
        if (h.level != 2) continue;
        CHECK(h.w <= 64 && h.h <= 64);
        CHECK(std::abs(d.width * 2 - h.w) < 1e-6 && std::abs(d.height * 2 - h.h) < 1e-6);
        const double x0 = std::max(d.x, vp.x), y0 = std::max(d.y, vp.y);
        const double x1 = std::min(d.x + d.width, vp.x + vp.width), y1 = std::min(d.y + d.height, vp.y + vp.height);
        if (x1 > x0 && y1 > y0) area += (x1 - x0) * (y1 - y0);
    }
    CHECK(std::abs(area - 200 * (150 + 240)) < 1e-6);  // page 0: 150 units, page 1: 240 units (to 550)
    lp_view_get_stats(v, &s);
    CHECK(s.previews >= 3);  // the visible pages' previews, and others in the background
    CHECK(s.rendered > 0 && s.render_ms > 0);
    lp_view_destroy(v);
}

TEST_CASE("view: zooming in shows the coarser level until the sharp one is complete") {
    Fixture f(2);
    if (!f.doc) return;
    App app;
    lp_view* v = makeView(f.doc, app, size_t(64) << 20, 1);
    if (!v) return;
    const auto rects = column(2);
    CHECK(lp_view_set_layout(v, rects.data(), 2) == LP_OK);
    lp_viewport vp;
    lp_viewport_init(&vp);
    vp.x = 0, vp.y = 0, vp.width = 200, vp.height = 300;
    vp.scale = 1;
    CHECK(lp_view_update(v, &vp) == LP_OK);
    uint32_t state = 0;
    app.settle(v, &state, 0);
    CHECK(state & LP_VIEW_COMPLETE);
    // Zoom in on the square: level 4 (4 pixels per unit). Right after the update nothing of level 4 is taken:
    // the list must be the complete level 0.
    vp.x = 30, vp.y = 30, vp.width = 50, vp.height = 50;
    vp.scale = 4;
    CHECK(lp_view_update(v, &vp) == LP_OK);
    std::vector<lp_view_draw> list(256);
    const int n = lp_view_draw_list(v, list.data(), 256, &state);
    CHECK(!(state & LP_VIEW_COMPLETE));
    bool level0 = false;
    for (int i = 0; i < n; ++i) level0 = level0 || app.held[list[size_t(i)].id].level == 0;
    CHECK(level0);
    const auto done = app.settle(v, &state, 4);
    CHECK(state & LP_VIEW_COMPLETE);
    CHECK(!app.drewMixed);
    CHECK_EQ(app.colourAt(done, 50, 50), 0);
    CHECK_EQ(app.colourAt(done, 35, 35), int(pageColour(0)));
    lp_view_destroy(v);
}

TEST_CASE("view: memory stays within the budget while scrolling") {
    Fixture f(40);
    if (!f.doc) return;
    App app;
    // 400 x 600 pixel pages at level 2: the screen needs about 1 MB; the budget holds about two screens.
    const size_t budget = size_t(2) << 20;
    lp_view* v = makeView(f.doc, app, budget);
    if (!v) return;
    const auto rects = column(40);
    CHECK(lp_view_set_layout(v, rects.data(), 40) == LP_OK);
    lp_viewport vp;
    lp_viewport_init(&vp);
    vp.width = 200, vp.height = 400, vp.scale = 2;
    size_t peak = 0;
    for (int step = 0; step < 30; ++step) {
        vp.y = step * 400.0;
        vp.vy = 400;
        CHECK(lp_view_update(v, &vp) == LP_OK);
        uint32_t state = 0;
        const auto list = app.settle(v, &state, 2);
        CHECK(state & LP_VIEW_COMPLETE);
        const int page = int((vp.y + 200) / 310);
        const double y = vp.y + 200;
        if (y - page * 310.0 < 300) CHECK_EQ(app.colourAt(list, 100, y), int(pageColour(page)));
        lp_view_stats s;
        lp_view_stats_init(&s);
        lp_view_get_stats(v, &s);
        peak = std::max(peak, s.bytes);
    }
    CHECK(peak <= budget);
    CHECK(!app.drewEvicted);
    CHECK(!app.evicted.empty());
    size_t heldBytes = 0;
    for (auto& [id, h] : app.held) heldBytes += h.px.size();
    CHECK(heldBytes <= budget);
    lp_view_destroy(v);
}

TEST_CASE("view: a new layout or new render settings drop the old tiles") {
    Fixture f(3);
    if (!f.doc) return;
    App app;
    lp_view* v = makeView(f.doc, app, size_t(64) << 20);
    if (!v) return;
    auto rects = column(3);
    CHECK(lp_view_set_layout(v, rects.data(), 3) == LP_OK);
    lp_viewport vp;
    lp_viewport_init(&vp);
    vp.width = 200, vp.height = 900, vp.scale = 1;
    CHECK(lp_view_update(v, &vp) == LP_OK);
    uint32_t state = 0;
    app.settle(v, &state, 0);
    std::set<uint64_t> page0;
    for (auto& [id, h] : app.held)
        if (h.page == 0) page0.insert(id);
    CHECK(!page0.empty());
    // Page 0 twice as wide: its tiles go, the others stay.
    rects[2] = 400;
    CHECK(lp_view_set_layout(v, rects.data(), 3) == LP_OK);
    app.pump(v);
    for (uint64_t id : page0) CHECK(app.evicted.count(id) == 1);
    for (uint64_t id : page0) CHECK(app.held.count(id) == 0);  // new tiles of page 0 may already be there
    auto list = app.settle(v, &state, 0);
    CHECK(state & LP_VIEW_COMPLETE);
    CHECK_EQ(app.colourAt(list, 300, 100), int(pageColour(0)));  // page 0 stretched to 400 units wide
    // Night mode: every tile again, dark.
    lp_render_params rp;
    lp_render_params_init(&rp);
    rp.look = LP_LOOK_NIGHT;
    std::set<uint64_t> before;
    for (auto& [id, h] : app.held) before.insert(id);
    CHECK(lp_view_set_render(v, &rp) == LP_OK);
    app.pump(v);
    for (uint64_t id : before) CHECK(app.held.count(id) == 0);  // tiles drawn by night may already be there
    list = app.settle(v, &state, 0);
    CHECK(state & LP_VIEW_COMPLETE);
    const int c = app.colourAt(list, 50, 360);  // the black square on page 1 is light at night
    CHECK(c >= 0 && (c & 0xff) > 0x80 && ((c >> 8) & 0xff) > 0x80 && ((c >> 16) & 0xff) > 0x80);
    lp_view_destroy(v);
}

TEST_CASE("view: destroyed while working, and bad arguments") {
    Fixture f(30);
    if (!f.doc) return;
    for (int round = 0; round < 5; ++round) {
        App app;
        lp_view* v = makeView(f.doc, app, size_t(8) << 20, 4);
        if (!v) return;
        const auto rects = column(30);
        lp_view_set_layout(v, rects.data(), 30);
        lp_viewport vp;
        lp_viewport_init(&vp);
        vp.width = 200, vp.height = 400, vp.scale = 3;
        for (int i = 0; i < 20; ++i) {
            vp.y = i * 137.0;
            vp.scale = 1 + (i % 5);
            vp.flags = (i % 2) ? LP_VIEWPORT_MOVING : 0;
            vp.vy = 3000;
            vp.target_x = 100, vp.target_y = 5000, vp.target_scale = 2;
            lp_view_update(v, &vp);
            app.pump(v);
        }
        lp_view_destroy(v);  // while tiles are being rendered
    }
    App app;
    lp_view* v = makeView(f.doc, app, 1 << 20);
    if (!v) return;
    lp_viewport vp;
    lp_viewport_init(&vp);
    vp.scale = 0;
    CHECK(lp_view_update(v, &vp) == LP_ERR_ARGUMENT);
    vp.scale = NAN;
    CHECK(lp_view_update(v, &vp) == LP_ERR_ARGUMENT);
    vp.scale = 1;
    vp.width = INFINITY;
    CHECK(lp_view_update(v, &vp) == LP_ERR_ARGUMENT);
    const double bad[4] = {0, 0, NAN, -5};
    CHECK(lp_view_set_layout(v, bad, 1) == LP_OK);  // the page is not shown
    CHECK(lp_view_set_layout(v, nullptr, 3) == LP_ERR_ARGUMENT);
    uint32_t state = 7;
    CHECK_EQ(lp_view_draw_list(v, nullptr, 0, &state), 0);
    CHECK_EQ(state, 0u);  // no viewport yet
    vp.width = 100, vp.height = 100, vp.y = -5000;  // above every page
    CHECK(lp_view_update(v, &vp) == LP_OK);
    CHECK_EQ(lp_view_draw_list(v, nullptr, 0, &state), 0);
    CHECK(state & LP_VIEW_COMPLETE);
    lp_view_destroy(v);
    lp_view_options o;
    lp_view_options_init(&o);
    o.tile_size = 3;
    lp_view* w = nullptr;
    CHECK(lp_view_create(f.doc, &o, &w) == LP_ERR_ARGUMENT && w == nullptr);
}
