// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The view: tiles for a scrolling, zooming viewer.
#include <leyendapdf/leyendapdf.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <lcms2.h>
#include <turbojpeg.h>

#include "check.h"
#include "cmyk_profile.h"
#include "pdf_builder.h"

using namespace leyenda::test;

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

lp_view* makeView(lp_document* doc, App& app, size_t budget, int threads = 3, int exact = 0) {
    lp_view_options o;
    lp_view_options_init(&o);
    o.exact_scale = exact;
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

TEST_CASE("view: at rest, the sharp tiles can be drawn at the viewport's own scale") {
    Fixture f(2);
    if (!f.doc) return;
    App app;
    lp_view* v = makeView(f.doc, app, size_t(64) << 20, 2, 1);
    if (!v) return;
    const auto rects = column(2);
    CHECK(lp_view_set_layout(v, rects.data(), 2) == LP_OK);
    lp_viewport vp;
    lp_viewport_init(&vp);
    vp.x = 0, vp.y = 0, vp.width = 200, vp.height = 300;
    vp.scale = 1.3;
    lp_view_stats s;
    lp_view_stats_init(&s);
    // Moving: the steps of 2^(1/2).
    vp.flags = LP_VIEWPORT_MOVING;
    CHECK(lp_view_update(v, &vp) == LP_OK);
    lp_view_get_stats(v, &s);
    CHECK_EQ(s.level, 1);
    // At rest: 1.3 itself.
    vp.flags = 0;
    CHECK(lp_view_update(v, &vp) == LP_OK);
    lp_view_get_stats(v, &s);
    const int exact = LP_VIEW_EXACT + int(std::lround(1.3 * 65536));
    CHECK_EQ(s.level, exact);
    uint32_t state = 0;
    const auto list = app.settle(v, &state, exact);
    CHECK(state & LP_VIEW_COMPLETE);
    CHECK(!app.drewMixed);
    // Page 0 is 260 x 390 pixels in tiles of 64 that start at whole multiples of 64; the square (40-60 units
    // from the left) covers pixels 52-77 of the first row of tiles.
    int width = 0, sharp = 0;
    for (const lp_view_draw& d : list) {
        const auto& h = app.held[d.id];
        if (h.level != exact || h.page != 0) continue;
        ++sharp;
        CHECK(std::abs(d.x * 1.3 - std::lround(d.x * 1.3)) < 1e-6);
        if (d.y == 0) width += h.w;
        if (d.y == 0 && d.x == 0) {
            auto at = [&](int x, int y) { return h.px[(size_t(y) * h.w + size_t(x)) * 4]; };  // red byte
            CHECK_EQ(at(51, 60), 255);  // the page, red
            CHECK_EQ(at(52, 60), 0);    // the square
        }
        if (d.y == 0 && std::abs(d.x * 1.3 - 64) < 1e-6) {
            auto at = [&](int x, int y) { return h.px[(size_t(y) * h.w + size_t(x)) * 4]; };
            CHECK_EQ(at(77 - 64, 60), 0);
            CHECK_EQ(at(78 - 64, 60), 255);
        }
    }
    CHECK(sharp > 0);
    CHECK_EQ(width, 260);
    // A scale that is one of the steps keeps its level.
    vp.scale = 2;
    CHECK(lp_view_update(v, &vp) == LP_OK);
    lp_view_get_stats(v, &s);
    CHECK_EQ(s.level, 2);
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

TEST_CASE("view: pages moved while their tiles render") {
    Fixture f(3);
    if (!f.doc) return;
    for (int round = 0; round < 8; ++round) {
        App app;
        lp_view* v = makeView(f.doc, app, size_t(64) << 20);
        if (!v) return;
        auto rects = column(3);
        CHECK(lp_view_set_layout(v, rects.data(), 3) == LP_OK);
        lp_viewport vp;
        lp_viewport_init(&vp);
        vp.width = 200, vp.height = 900, vp.scale = 2 + round % 3;
        CHECK(lp_view_update(v, &vp) == LP_OK);
        // Moved at once (same size), while the first tiles are being drawn; then again.
        for (int i = 0; i < 3; ++i) rects[size_t(4 * i)] += 37 + round;
        CHECK(lp_view_set_layout(v, rects.data(), 3) == LP_OK);
        for (int i = 0; i < 3; ++i) rects[size_t(4 * i + 1)] += 11;
        CHECK(lp_view_set_layout(v, rects.data(), 3) == LP_OK);
        uint32_t state = 0;
        const auto list = app.settle(v, &state, 0);
        for (const lp_view_draw& d : list) {
            auto it = app.held.find(d.id);
            if (it == app.held.end()) continue;
            const double* r = &rects[size_t(4 * it->second.page)];
            CHECK((d.x >= r[0] - 1e-6 && d.y >= r[1] - 1e-6 && d.x + d.width <= r[0] + r[2] + 1e-6 &&
                   d.y + d.height <= r[1] + r[3] + 1e-6));
        }
        lp_view_destroy(v);
    }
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
    App other;
    lp_view* r = makeView(f.doc, other, 1 << 20);
    if (!r) return;
    o.tile_size = 64;
    o.format = lp_pixel_format(7);  // unknown, within the type's range
    CHECK(lp_view_create(f.doc, &o, &w) == LP_ERR_ARGUMENT && w == nullptr);
    lp_render_params p;
    lp_render_params_init(&p);
    p.levels = 1;
    CHECK(lp_view_set_render(r, &p) == LP_ERR_ARGUMENT);
    p.levels = 16;
    p.contrast = 101;
    CHECK(lp_view_set_render(r, &p) == LP_ERR_ARGUMENT);
    p.contrast = 20;
    CHECK(lp_view_set_render(r, &p) == LP_OK);
    lp_view_destroy(r);
}

namespace {

namespace fs = std::filesystem;

// A fresh folder under the system's temporary folder, removed with the object.
struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device rd;
        path = fs::temp_directory_path() / ("lp-view-disk-" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    std::string str() const { return path.string(); }
};

// One run of an app over the coloured pages with a disk cache: the screen settled, its sharp tiles' pixels by
// tile, and the view's counts.
struct DiskRun {
    std::map<std::vector<int>, std::vector<uint8_t>> sharp;
    std::vector<int> colours;
    lp_view_stats stats{};
    uint64_t usage = 0;
};

DiskRun diskRun(const std::string& pdf, const std::string& dir, uint64_t limit, uint32_t look = 0,
                const char* fontDir = nullptr) {
    DiskRun r;
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = fontDir;
    co.system_fonts = 0;  // the same output on every machine
    co.disk_cache_dir = dir.c_str();
    co.disk_cache_limit = limit;
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return r;
    App app;
    lp_view* v = makeView(doc, app, size_t(64) << 20);
    if (v) {
        if (look) {
            lp_render_params p;
            lp_render_params_init(&p);
            p.look = look;
            CHECK(lp_view_set_render(v, &p) == LP_OK);
        }
        const auto rects = column(6);
        CHECK(lp_view_set_layout(v, rects.data(), 6) == LP_OK);
        lp_viewport vp;
        lp_viewport_init(&vp);
        vp.x = 0, vp.y = 150, vp.width = 200, vp.height = 400;
        vp.scale = 1.5;
        CHECK(lp_view_update(v, &vp) == LP_OK);
        uint32_t state = 0;
        const auto list = app.settle(v, &state, 2);
        CHECK(state & LP_VIEW_COMPLETE);
        for (double y : {200.0, 400.0, 360.0}) r.colours.push_back(app.colourAt(list, 100, y));
        r.colours.push_back(app.colourAt(list, 50, 360));
        for (const lp_view_draw& d : list) {
            const auto& h = app.held[d.id];
            if (h.level == 2) r.sharp[{h.page, int(d.x), int(d.y)}] = h.px;
        }
        lp_view_stats_init(&r.stats);
        lp_view_get_stats(v, &r.stats);
        lp_view_destroy(v);
    }
    lp_document_close(doc);
    r.usage = lp_context_disk_cache_usage(ctx);
    lp_context_destroy(ctx);
    return r;
}

}  // namespace

TEST_CASE("view: the disk cache gives the previews and the screen back in a later run") {
    TempDir dir;
    const std::string pdf = colouredPages(6);
    const DiskRun first = diskRun(pdf, dir.str(), 0);
    CHECK_EQ(first.stats.from_disk, 0);
    CHECK(first.usage > 0);
    CHECK(!first.sharp.empty());

    const DiskRun second = diskRun(pdf, dir.str(), 0);
    CHECK(second.colours == first.colours);
    CHECK(second.sharp == first.sharp);  // the same pixels
    // Every preview and every screen tile came from the disk.
    CHECK(second.stats.from_disk >= int64_t(6 + first.sharp.size()));
    CHECK(first.stats.disk_misses > 0 && first.stats.disk_read_ms == 0);
    CHECK(second.stats.disk_read_ms > 0);

    // Other render settings are other pixels: nothing is reused.
    const DiskRun night = diskRun(pdf, dir.str(), 0, LP_LOOK_NIGHT);
    CHECK_EQ(night.stats.from_disk, 0);
    CHECK(night.colours != first.colours);

    // Damaged entries are drawn again, and replaced.
    for (const auto& d : fs::recursive_directory_iterator(dir.path))
        if (d.is_regular_file() && d.path().extension() == ".lpt") fs::resize_file(d.path(), 20);
    const DiskRun damaged = diskRun(pdf, dir.str(), 0);
    CHECK_EQ(damaged.stats.from_disk, 0);
    CHECK(damaged.colours == first.colours);
    const DiskRun again = diskRun(pdf, dir.str(), 0);
    CHECK(again.stats.from_disk >= int64_t(6 + first.sharp.size()));
    CHECK(again.sharp == first.sharp);
}

TEST_CASE("view: pages cached are not reused once the substitute fonts change") {
    TempDir dir, fonts;
    const std::string pdf = colouredPages(6);
    const std::string fd = fonts.str();
    CHECK(diskRun(pdf, dir.str(), 0, 0, fd.c_str()).stats.from_disk == 0);
    CHECK(diskRun(pdf, dir.str(), 0, 0, fd.c_str()).stats.from_disk > 0);
    // A font arrives in the same folder.
    {
        std::ofstream f(fonts.path / "LiberationSans-Regular.ttf", std::ios::binary);
        f << "font";
    }
    CHECK_EQ(diskRun(pdf, dir.str(), 0, 0, fd.c_str()).stats.from_disk, 0);
    CHECK(diskRun(pdf, dir.str(), 0, 0, fd.c_str()).stats.from_disk > 0);
}

TEST_CASE("view: the disk cache stays within its limit and can be emptied") {
    TempDir dir;
    const std::string pdf = colouredPages(6);
    const DiskRun r = diskRun(pdf, dir.str(), 1500);
    CHECK(r.usage > 0 && r.usage <= 1500);
    lp_context_options co;
    lp_context_options_init(&co);
    const std::string d = dir.str();
    co.disk_cache_dir = d.c_str();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    CHECK(lp_context_disk_cache_usage(ctx) == r.usage);  // found again on disk
    CHECK(lp_context_clear_disk_cache(ctx) == LP_OK);
    CHECK_EQ(lp_context_disk_cache_usage(ctx), uint64_t(0));
    lp_context_destroy(ctx);
    size_t files = 0;
    for (const auto& e : fs::recursive_directory_iterator(dir.path))
        if (e.is_regular_file()) ++files;
    CHECK_EQ(files, size_t(0));
    lp_context* plain = nullptr;
    CHECK(lp_context_create(nullptr, &plain) == LP_OK);
    CHECK(lp_context_clear_disk_cache(plain) == LP_ERR_UNSUPPORTED);
    CHECK_EQ(lp_context_disk_cache_usage(plain), uint64_t(0));
    lp_context_destroy(plain);
}

TEST_CASE("view: diagnostics for a developer overlay") {
    Fixture f(40);
    if (!f.doc) return;
    App app;
    lp_view* v = makeView(f.doc, app, size_t(64) << 20, 2);
    if (!v) return;
    const auto rects = column(40);
    CHECK(lp_view_set_layout(v, rects.data(), 40) == LP_OK);
    lp_viewport vp;
    lp_viewport_init(&vp);
    vp.x = 0, vp.y = 150, vp.width = 200, vp.height = 400;
    vp.scale = 1.5;
    CHECK(lp_view_update(v, &vp) == LP_OK);
    // Right after the update: the work the viewport needs, in its states.
    std::vector<lp_view_tile_info> infos(4096);
    int n = lp_view_tile_infos(v, infos.data(), int(infos.size()));
    CHECK(n > 0 && n <= int(infos.size()));
    lp_view_stats s;
    lp_view_stats_init(&s);
    lp_view_get_stats(v, &s);
    CHECK_EQ(s.queued_by_priority[0] + s.queued_by_priority[1] + s.queued_by_priority[2] + s.queued_by_priority[3],
             s.queued);
    CHECK_EQ(s.budget, size_t(64) << 20);
    CHECK_EQ(s.updates, int64_t(1));
    int prev = -1;  // queued entries come in priority order
    for (int i = 0; i < n; ++i)
        if (infos[size_t(i)].state == LP_TILE_QUEUED) {
            CHECK(infos[size_t(i)].priority >= prev);
            prev = infos[size_t(i)].priority;
        }
    CHECK(lp_view_tile_infos(v, nullptr, 0) > 0);  // counts only

    uint32_t state = 0;
    app.settle(v, &state, 2);
    CHECK(state & LP_VIEW_COMPLETE);
    n = lp_view_tile_infos(v, infos.data(), int(infos.size()));
    lp_view_get_stats(v, &s);
    int drawable = 0;
    for (int i = 0; i < n; ++i) {
        const lp_view_tile_info& t = infos[size_t(i)];
        CHECK(t.state == LP_TILE_DRAWABLE);  // settled: nothing waiting
        CHECK(t.ms > 0 && t.from_disk == 0 && t.priority == -1);
        CHECK(t.width > 0 && t.height > 0);
        ++drawable;
    }
    CHECK_EQ(drawable, s.tiles + s.previews);
    CHECK_EQ(s.pixel_bytes, size_t(0));  // the app freed every tile's pixels
    CHECK(s.render_ms_p95 > 0 && s.render_ms_p95 <= s.render_ms_max);
    CHECK(s.preview_ms > 0 && s.page_loads > 0 && s.page_load_ms > 0);
    CHECK(s.disk_misses == 0 && s.disk_usage == 0 && s.disk_pending == 0);  // no disk cache
    // The same viewport again: every screen tile is already there.
    const int64_t wanted = s.screen_wanted, present = s.screen_present;
    CHECK(lp_view_update(v, &vp) == LP_OK);
    lp_view_get_stats(v, &s);
    CHECK(s.screen_wanted > wanted);
    CHECK_EQ(s.screen_present - present, s.screen_wanted - wanted);
    lp_view_destroy(v);
}

TEST_CASE("view: tuning at run time: threads, prefetch, background work") {
    Fixture f(40);
    if (!f.doc) return;
    App app;
    lp_view* v = makeView(f.doc, app, size_t(64) << 20, 3);
    if (!v) return;
    lp_view_tuning t;
    lp_view_tuning_init(&t);
    CHECK(t.threads == 0 && t.prefetch == 8 && t.background == 1);
    t.threads = 1;
    t.prefetch = 0;
    t.background = 0;
    CHECK(lp_view_tune(v, &t) == LP_OK);
    const auto rects = column(40);
    CHECK(lp_view_set_layout(v, rects.data(), 40) == LP_OK);
    lp_viewport vp;
    lp_viewport_init(&vp);
    vp.x = 0, vp.y = 150, vp.width = 200, vp.height = 400;  // pages 0 and 1
    vp.scale = 1.5;
    CHECK(lp_view_update(v, &vp) == LP_OK);
    // One thread at a time, and only the screen's work.
    lp_view_stats s;
    lp_view_stats_init(&s);
    int most = 0;
    uint32_t state = 0;
    for (int i = 0; i < 200; ++i) {
        lp_view_get_stats(v, &s);
        most = std::max(most, s.rendering);
        app.pump(v);
        lp_view_draw_list(v, nullptr, 0, &state);
        if (!(state & LP_VIEW_BUSY)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    app.settle(v, &state, 2);
    CHECK(state & LP_VIEW_COMPLETE);
    CHECK(most <= 1);
    std::vector<lp_view_tile_info> infos(1024);
    const int n = lp_view_tile_infos(v, infos.data(), int(infos.size()));
    for (int i = 0; i < n; ++i) CHECK(infos[size_t(i)].page <= 1);
    lp_view_get_stats(v, &s);
    CHECK_EQ(s.previews, 2);

    // Background previews wait while the viewport moves, and do not keep the view busy. Moving first:
    // background work allowed at rest would start at once.
    vp.flags = LP_VIEWPORT_MOVING;
    CHECK(lp_view_update(v, &vp) == LP_OK);
    t.threads = 0;
    t.background = 1;
    CHECK(lp_view_tune(v, &t) == LP_OK);
    app.settle(v, &state, 2);
    CHECK(!(state & LP_VIEW_BUSY));
    lp_view_get_stats(v, &s);
    CHECK(s.held_back > 0 && s.queued_by_priority[3] == s.held_back);
    CHECK_EQ(s.previews, 2);
    // At rest they are drawn.
    vp.flags = 0;
    CHECK(lp_view_update(v, &vp) == LP_OK);
    app.settle(v, &state, 2);
    lp_view_get_stats(v, &s);
    CHECK(s.previews > 2 && s.held_back == 0);

    t.prefetch = 9;
    CHECK(lp_view_tune(v, &t) == LP_ERR_ARGUMENT);
    t.prefetch = 2;
    t.threads = -1;
    CHECK(lp_view_tune(v, &t) == LP_ERR_ARGUMENT);
    t.threads = 99;  // more than created: all of them
    CHECK(lp_view_tune(v, &t) == LP_OK);
    CHECK(lp_view_tune(nullptr, &t) == LP_ERR_ARGUMENT);
    lp_view_destroy(v);
}

TEST_CASE("view: an edited page is drawn again, the others are kept") {
    Fixture f(3);
    if (!f.doc) return;
    App app;
    lp_view* v = makeView(f.doc, app, size_t(64) << 20);
    if (!v) return;
    const auto rects = column(3);
    CHECK(lp_view_set_layout(v, rects.data(), 3) == LP_OK);
    lp_viewport vp;
    lp_viewport_init(&vp);
    vp.x = 0, vp.y = 150, vp.width = 200, vp.height = 400;
    vp.scale = 1.5;
    CHECK(lp_view_update(v, &vp) == LP_OK);
    uint32_t state = 0;
    auto list = app.settle(v, &state, 2);
    CHECK_EQ(app.colourAt(list, 100, 460), int(pageColour(1)));
    std::set<uint64_t> page0;
    for (const lp_view_draw& d : list)
        if (app.held[d.id].page == 0) page0.insert(d.id);
    CHECK(!page0.empty());
    // A black line across page 1, 150 units from its bottom: layout y 310 + 150.
    lp_ink_style st;
    lp_ink_style_init(&st);
    st.width = 20;
    const float pts[] = {20, 150, 180, 150};
    lp_ink_stroke s{pts, nullptr, 2};
    CHECK(lp_document_add_ink(f.doc, 1, &s, 1, &st, nullptr, 0) == LP_OK);
    CHECK(lp_view_update(v, &vp) == LP_OK);
    list = app.settle(v, &state, 2);
    CHECK(state & LP_VIEW_COMPLETE);
    CHECK_EQ(app.colourAt(list, 100, 460), 0);
    CHECK_EQ(app.colourAt(list, 100, 400), int(pageColour(1)));
    for (uint64_t id : page0) CHECK(!app.evicted.count(id));
    lp_view_destroy(v);
}

namespace {

// An RGB display profile with the sRGB curve: sRGB's primaries, or Display P3's.
std::vector<uint8_t> displayProfile(bool p3) {
    cmsCIExyY white = {0.3127, 0.3290, 1.0};
    cmsCIExyYTRIPLE prim = p3 ? cmsCIExyYTRIPLE{{0.680, 0.320, 1}, {0.265, 0.690, 1}, {0.150, 0.060, 1}}
                              : cmsCIExyYTRIPLE{{0.640, 0.330, 1}, {0.300, 0.600, 1}, {0.150, 0.060, 1}};
    const double par[5] = {2.4, 1 / 1.055, 0.055 / 1.055, 1 / 12.92, 0.04045};
    cmsToneCurve* c = cmsBuildParametricToneCurve(nullptr, 4, par);
    cmsToneCurve* tc[3] = {c, c, c};
    cmsHPROFILE p = cmsCreateRGBProfile(&white, &prim, tc);
    cmsFreeToneCurve(c);
    cmsUInt32Number n = 0;
    cmsSaveProfileToMem(p, nullptr, &n);
    std::vector<uint8_t> out(n);
    cmsSaveProfileToMem(p, out.data(), &n);
    cmsCloseProfile(p);
    return out;
}

bool near(uint32_t a, uint32_t b, int tol) {
    for (int k = 0; k < 24; k += 8)
        if (std::abs(int(a >> k & 0xff) - int(b >> k & 0xff)) > tol) return false;
    return true;
}

// As intentPage, with two red 30 x 40 images at x 10 and 50, under soft masks of gray 0 | gray 128 (left half, right
// half): one of bytes as they are, and one of JPEG data.
std::string intentMaskPage(const std::string& where, const std::vector<uint8_t>& profile) {
    const std::string oi = "[<< /Type /OutputIntent /S /GTS_PDFX /OutputConditionIdentifier (test) /DestOutputProfile 6 0 R >>]";
    std::vector<uint8_t> gray(32 * 16);
    for (size_t i = 0; i < gray.size(); ++i) gray[i] = i % 32 < 16 ? 0 : 128;
    tjhandle tj = tj3Init(TJINIT_COMPRESS);
    tj3Set(tj, TJPARAM_QUALITY, 100);
    tj3Set(tj, TJPARAM_SUBSAMP, TJSAMP_GRAY);
    unsigned char* jpg = nullptr;
    size_t n = 0;
    CHECK(tj3Compress8(tj, gray.data(), 32, 0, 16, TJPF_GRAY, &jpg, &n) == 0);
    const std::string coded(reinterpret_cast<const char*>(jpg), n);
    tj3Free(jpg);
    tj3Destroy(tj);
    const std::string mask = "/Type /XObject /Subtype /Image /Width 32 /Height 16 /BitsPerComponent 8 /ColorSpace /DeviceGray";
    const std::string image = "/Type /XObject /Subtype /Image /Width 1 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceRGB /SMask ";
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R" + std::string(where == "catalog" ? " /OutputIntents " + oi : "") + " >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 60] /Contents 4 0 R" +
          std::string(where == "page" ? " /OutputIntents " + oi : "") + " /Resources << /XObject << /A 5 0 R /B 7 0 R >> >> >>");
    b.add(streamObj("", "q 30 0 0 40 10 10 cm /A Do Q q 30 0 0 40 50 10 cm /B Do Q"));
    b.add(streamObj(image + "8 0 R", std::string("\xff\0\0", 3)));
    b.add(streamObj("/N 4", std::string(profile.begin(), profile.end())));
    b.add(streamObj(image + "9 0 R", std::string("\xff\0\0", 3)));
    b.add(streamObj(mask, std::string(gray.begin(), gray.end())));
    b.add(streamObj(mask + " /Filter /DCTDecode", coded));
    return b.build();
}

}  // namespace

TEST_CASE("display profile: colours converted once for the display") {
    lp_display_profile* bad = nullptr;
    const char junk[200] = {1, 2, 3};
    CHECK(lp_display_profile_create(junk, sizeof junk, &bad) == LP_ERR_ARGUMENT && bad == nullptr);
    const std::vector<uint8_t> srgb = displayProfile(false), p3 = displayProfile(true);
    lp_display_profile *s = nullptr, *d = nullptr;
    CHECK(lp_display_profile_create(srgb.data(), srgb.size(), &s) == LP_OK);
    CHECK(lp_display_profile_create(p3.data(), p3.size(), &d) == LP_OK);
    if (!s || !d) return;
    CHECK(lp_display_profile_is_srgb(s) == 1 && lp_display_profile_is_srgb(d) == 0);
    CHECK(lp_display_color(s, 0xff0000) == 0xff0000u);
    // sRGB red is less saturated on a P3 display: about (234, 51, 35); white and black stay.
    CHECK(near(lp_display_color(d, 0xff0000), 0xea3323, 3));
    CHECK(lp_display_color(d, 0xffffff) == 0xffffffu && lp_display_color(d, 0x000000) == 0u);

    // A page drawn for the display: its red is the display's red; with the sRGB profile, unchanged.
    Fixture f(1);
    if (!f.doc) return;
    lp_page* page = nullptr;
    CHECK(lp_page_load(f.doc, 0, nullptr, &page) == LP_OK);
    std::vector<uint32_t> px(200 * 300);
    lp_bitmap bm{px.data(), 200, 300, 200 * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    rp.matrix[0] = 1, rp.matrix[3] = -1, rp.matrix[5] = 300;
    auto rgbAt = [&](int x, int y) {
        const uint32_t c = px[size_t(y) * 200 + size_t(x)];
        return (c & 0xff) << 16 | (c & 0xff00) | (c >> 16 & 0xff);
    };
    CHECK(lp_page_render(page, &rp, &bm) == LP_OK);
    CHECK(rgbAt(150, 150) == 0xff0000u);
    rp.display = s;
    CHECK(lp_page_render(page, &rp, &bm) == LP_OK);
    CHECK(rgbAt(150, 150) == 0xff0000u);
    rp.display = d;
    CHECK(lp_page_render(page, &rp, &bm) == LP_OK);
    CHECK(rgbAt(150, 150) == lp_display_color(d, 0xff0000));
    CHECK(rgbAt(50, 50) == 0u);  // the black square
    lp_page_close(page);

    // The app's own drawing: straight and premultiplied, half transparent.
    uint32_t own[2] = {0xff0000ffu, 0x80000080u};  // RGBA bytes: opaque red; premultiplied half red
    lp_bitmap ob{own, 2, 1, 8, LP_RGBA8_PREMULTIPLIED};
    CHECK(lp_display_apply(d, &ob) == LP_OK);
    const uint32_t red = lp_display_color(d, 0xff0000);
    CHECK((own[0] & 0xff) == (red >> 16) && (own[0] >> 24) == 0xff);
    CHECK((own[1] >> 24) == 0x80 && std::abs(int(own[1] & 0xff) - int((red >> 16) * 128 / 255)) <= 1);
    CHECK(lp_display_apply(nullptr, &ob) == LP_ERR_ARGUMENT);
    lp_display_profile_destroy(s);
    lp_display_profile_destroy(d);
}

TEST_CASE("view: tiles drawn for a display profile, which the app may destroy at once") {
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
    auto list = app.settle(v, &state, 0);
    CHECK(app.colourAt(list, 100, 100) == int(pageColour(0)));
    const std::vector<uint8_t> p3 = displayProfile(true);
    lp_display_profile* d = nullptr;
    CHECK(lp_display_profile_create(p3.data(), p3.size(), &d) == LP_OK);
    if (!d) return;
    const uint32_t red = lp_display_color(d, 0xff0000), green = lp_display_color(d, 0x00ff00);
    lp_render_params rp;
    lp_render_params_init(&rp);
    rp.display = d;
    CHECK(lp_view_set_render(v, &rp) == LP_OK);
    lp_display_profile_destroy(d);
    list = app.settle(v, &state, 0);
    CHECK(state & LP_VIEW_COMPLETE);
    CHECK(app.colourAt(list, 100, 100) == int(red));
    CHECK(app.colourAt(list, 100, 400) == int(green));
    lp_view_destroy(v);
}

TEST_CASE("view: a preview draws lines thinner than its pixels by their share, not a pixel wide") {
    // One page with a 0.1 point black rule across it; the app asks for thin lines one pixel wide.
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 300] /Contents 4 0 R >>");
    b.add(streamObj("", "1 g 0 0 200 300 re f 0 G 0.1 w 0 150 m 200 150 l S"));
    const std::string pdf = b.build();
    lp_context* ctx = nullptr;
    lp_document* doc = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    App app;
    lp_view* v = makeView(doc, app, size_t(64) << 20);
    if (v) {
        lp_render_params rp;
        lp_render_params_init(&rp);
        rp.thin_lines = 0;
        CHECK(lp_view_set_render(v, &rp) == LP_OK);
        const auto rects = column(1);
        CHECK(lp_view_set_layout(v, rects.data(), 1) == LP_OK);
        lp_viewport vp;
        lp_viewport_init(&vp);
        vp.x = 0, vp.y = 0, vp.width = 200, vp.height = 300;
        vp.scale = 2;
        CHECK(lp_view_update(v, &vp) == LP_OK);
        uint32_t state = 0;
        app.settle(v, &state, 0);
        // The rule's ink in the preview, in square points: about its 200 x 0.1, not a preview pixel tall.
        bool found = false;
        for (const auto& [id, h] : app.held) {
            if (h.level != LP_VIEW_PREVIEW) continue;
            found = true;
            double ink = 0;
            for (size_t i = 0; i < h.px.size(); i += 4) ink += (255 - h.px[i]) / 255.0;
            ink *= (200.0 / h.w) * (300.0 / h.h);
            CHECK(ink < 40.0);
        }
        CHECK(found);
        lp_view_destroy(v);
    }
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("view: pages shown cropped") {
    // Left half red, right half blue; the view shows only the left half, stretched to its rectangle.
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 300] /Contents 4 0 R >>");
    b.add(streamObj("", "1 0 0 rg 0 0 100 300 re f 0 0 1 rg 100 0 100 300 re f"));
    const std::string pdf = b.build();
    lp_context* ctx = nullptr;
    lp_document* doc = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    if (!doc) return;
    App app;
    lp_view* v = makeView(doc, app, size_t(64) << 20);
    if (v) {
        CHECK(lp_view_set_crops(v, nullptr, 1) == LP_ERR_ARGUMENT);
        CHECK(lp_view_set_crops(nullptr, nullptr, 0) == LP_ERR_ARGUMENT);
        const double crop[4] = {0, 0, 100, 300};
        CHECK(lp_view_set_crops(v, crop, 1) == LP_OK);
        const double rect[4] = {0, 0, 100, 300};
        CHECK(lp_view_set_layout(v, rect, 1) == LP_OK);
        lp_viewport vp;
        lp_viewport_init(&vp);
        vp.x = 0, vp.y = 0, vp.width = 100, vp.height = 300;
        vp.scale = 1;
        CHECK(lp_view_update(v, &vp) == LP_OK);
        uint32_t state = 0;
        app.settle(v, &state, 0);
        size_t tiles = 0, blue = 0;
        for (const auto& [id, h] : app.held) {
            ++tiles;
            for (size_t i = 0; i + 3 < h.px.size(); i += 4) blue += h.px[i + 2] > 128;
        }
        CHECK(tiles > 0);
        CHECK_MSG(blue == 0, std::to_string(blue));
        // all zeros: the whole page again, in a rectangle of its size
        const double none[4] = {0, 0, 0, 0}, whole[4] = {0, 0, 200, 300};
        CHECK(lp_view_set_crops(v, none, 1) == LP_OK);
        CHECK(lp_view_set_layout(v, whole, 1) == LP_OK);
        vp.width = 200;
        CHECK(lp_view_update(v, &vp) == LP_OK);
        app.settle(v, &state, 0);
        blue = 0;
        for (const auto& [id, h] : app.held)
            for (size_t i = 0; i + 3 < h.px.size(); i += 4) blue += h.px[i + 2] > 128;
        CHECK(blue > 0);
        lp_view_destroy(v);
    }
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

namespace {

// A CMYK output profile unlike any press: cyan turns red, black ink darkens fast (L* = 100 (1 - K)^2).
std::vector<uint8_t> oddCmykProfile() {
    cmsHPROFILE p = cmsCreateProfilePlaceholder(nullptr);
    cmsSetProfileVersion(p, 2.1);
    cmsSetDeviceClass(p, cmsSigOutputClass);
    cmsSetColorSpace(p, cmsSigCmykData);
    cmsSetPCS(p, cmsSigLabData);
    cmsWriteTag(p, cmsSigMediaWhitePointTag, cmsD50_XYZ());
    cmsStage* clut = cmsStageAllocCLut16bit(nullptr, 5, 4, 3, nullptr);
    cmsStageSampleCLut16bit(
        clut,
        [](const cmsUInt16Number in[], cmsUInt16Number out[], void*) -> cmsInt32Number {
            const double c = in[0] / 65535.0, k = in[3] / 65535.0;
            const double L = 100 * (1 - k) * (1 - k) * (1 - 0.3 * c), a = 60 * c, b = 0;
            out[0] = cmsUInt16Number(L / 100 * 65535 + 0.5);
            out[1] = cmsUInt16Number((a + 128) * 257 + 0.5);
            out[2] = cmsUInt16Number((b + 128) * 257 + 0.5);
            return 1;
        },
        nullptr, 0);
    cmsPipeline* a2b = cmsPipelineAlloc(nullptr, 4, 3);
    cmsPipelineInsertStage(a2b, cmsAT_END, clut);
    cmsWriteTag(p, cmsSigAToB0Tag, a2b);
    cmsPipelineFree(a2b);
    cmsUInt32Number n = 0;
    cmsSaveProfileToMem(p, nullptr, &n);
    std::vector<uint8_t> out(n);
    cmsSaveProfileToMem(p, out.data(), &n);
    cmsCloseProfile(p);
    return out;
}

// A 200 x 60 page: cyan, gray 25%, black ink 75%, and a red square under a soft mask drawn in 50% gray (half shown).
// 'where': where the output intent is ("catalog", "page", or "" for none); 'kind': its /S.
std::string intentPage(const std::string& where, const std::string& kind, const std::vector<uint8_t>& profile) {
    const std::string oi = "[<< /Type /OutputIntent /S /" + kind + " /OutputConditionIdentifier (test) /DestOutputProfile 6 0 R >>]";
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R" + std::string(where == "catalog" ? " /OutputIntents " + oi : "") + " >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 60] /Contents 4 0 R" +
          std::string(where == "page" ? " /OutputIntents " + oi : "") +
          " /Resources << /ExtGState << /M 5 0 R >> >> >>");
    b.add(streamObj("", "1 0 0 0 k 10 10 30 40 re f 0.25 g 50 10 30 40 re f 0 0 0 0.75 k 90 10 30 40 re f "
                        "q /M gs 1 0 0 rg 150 10 30 40 re f Q"));
    b.add("<< /Type /ExtGState /SMask << /S /Luminosity /G 7 0 R >> >>");
    b.add(streamObj("/N 4", std::string(profile.begin(), profile.end())));
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 200 60] /Group << /S /Transparency /CS /DeviceGray >>",
                    "0.5 g 0 0 200 60 re f"));
    return b.build();
}

}  // namespace

TEST_CASE("render: overprint in a PDF/X document whose profile has no tables to its inks keeps RGB colours") {
    // The output profile converts only from its inks (A2B0). An RGB green page, and black ink overprinted in
    // mode 1 at half opacity on its left half: overprint is simulated (PDF/X), and the green must stay green.
    const std::vector<uint8_t> prof = cmykProfile(96, 70);
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /OutputIntents [<< /Type /OutputIntent /S /GTS_PDFX "
          "/OutputConditionIdentifier (test) /DestOutputProfile 5 0 R >>] >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 60] /Contents 4 0 R "
          "/Resources << /ExtGState << /G << /OP true /op true /OPM 1 /ca 0.5 >> >> >> >>");
    b.add(streamObj("", "0.06 0.56 0.37 rg 0 0 200 60 re f /G gs 0 0 0 1 k 0 0 100 60 re f"));
    b.add(streamObj("/N 4", std::string(prof.begin(), prof.end())));
    const std::string pdf = b.build();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
    lp_page* page = nullptr;
    if (doc) CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
    std::vector<uint32_t> px(200 * 60, 0);
    if (page) {
        lp_bitmap bm{px.data(), 200, 60, 200 * 4, LP_RGBA8};
        lp_render_params rp;
        lp_render_params_init(&rp);
        rp.matrix[0] = 1, rp.matrix[3] = -1, rp.matrix[5] = 60;
        CHECK(lp_page_render(page, &rp, &bm) == LP_OK);
    }
    const uint32_t bare = px[size_t(30) * 200 + 150], inked = px[size_t(30) * 200 + 50];
    auto ch = [](uint32_t c, int k) { return int(c >> (8 * k) & 0xff); };
    CHECK_MSG(ch(bare, 1) > ch(bare, 0) + 60, std::to_string(ch(bare, 0)) + " " + std::to_string(ch(bare, 1)));
    CHECK_MSG(ch(inked, 1) > ch(inked, 0) + 20, std::to_string(ch(inked, 0)) + " " + std::to_string(ch(inked, 1)));
    CHECK(ch(inked, 1) < ch(bare, 1));  // the black ink darkens it
    lp_page_close(page);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("render: output intents of the document and of a page") {
    const std::vector<uint8_t> prof = oddCmykProfile();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    // pixels at the middle of the four squares
    int xs[4] = {25, 65, 105, 165};
    auto draw = [&](const std::string& pdf, uint32_t* out) {
        lp_document* doc = nullptr;
        CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
        lp_page* page = nullptr;
        if (doc) CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
        if (!page) { lp_document_close(doc); return; }
        std::vector<uint32_t> px(200 * 60, 0);
        lp_bitmap bm{px.data(), 200, 60, 200 * 4, LP_RGBA8};
        lp_render_params rp;
        lp_render_params_init(&rp);
        rp.matrix[0] = 1, rp.matrix[3] = -1, rp.matrix[5] = 60;
        CHECK(lp_page_render(page, &rp, &bm) == LP_OK);
        for (int i = 0; i < 4; ++i) out[i] = px[size_t(30) * 200 + size_t(xs[i])] & 0xffffffu;
        lp_page_close(page);
        lp_document_close(doc);
    };
    auto r = [](uint32_t c) { return int(c & 0xff); };
    auto bl = [](uint32_t c) { return int(c >> 16 & 0xff); };
    uint32_t none[4] = {}, cat[4] = {}, pg[4] = {}, pga[4] = {};
    draw(intentPage("", "GTS_PDFX", prof), none);
    draw(intentPage("catalog", "GTS_PDFX", prof), cat);
    draw(intentPage("page", "GTS_PDFX", prof), pg);
    draw(intentPage("page", "GTS_PDFA1", prof), pga);
    // no intent: cyan is blue-green, gray 25% is gray 25%
    CHECK(bl(none[0]) > r(none[0]) + 50);
    CHECK(std::abs(r(none[1]) - 64) <= 2);
    // a PDF/X intent: cyan through its profile (red), gray as black ink, the same as 75% black
    CHECK(r(cat[0]) > bl(cat[0]) + 30);
    CHECK(near(cat[1], cat[2], 2) && r(cat[1]) < 40);
    // the soft mask drawn in gray masks by that gray, whatever the intent: red half over white
    CHECK(near(none[3], 0x8080ff, 2) && near(cat[3], none[3], 1));
    // the page's own intent: as the catalog's
    for (int i = 0; i < 4; ++i) CHECK(near(pg[i], cat[i], 1));
    // a page intent that is not PDF/X: its profile for CMYK, gray stays gray
    CHECK(near(pga[0], cat[0], 1) && std::abs(r(pga[1]) - 64) <= 2);
    // the soft mask of an image is no colour either: nothing where it is black, half where it is half gray
    xs[0] = 15, xs[1] = 35, xs[2] = 55, xs[3] = 75;
    for (const char* where : {"", "catalog", "page"}) {
        uint32_t m[4] = {};
        draw(intentMaskPage(where, prof), m);
        CHECK(near(m[0], 0xffffff, 1) && near(m[2], 0xffffff, 1));
        CHECK(near(m[1], 0x7f7fff, 3) && near(m[3], 0x7f7fff, 3));
    }
    lp_context_destroy(ctx);
}

namespace {

// A 120 x 40 page of two squares: magenta under black with blend mode Difference, and cyan under 50% magenta
// with Luminosity; 'cs': the page group's blending colour space ("" for no page group). 'mixed': also a CMYK
// group in a corner, blending inside on its own.
std::string blendPage(const std::string& cs, bool mixed = false) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 120 40] /Contents 4 0 R" +
          std::string(cs.empty() ? "" : " /Group << /S /Transparency /CS /" + cs + " >>") +
          " /Resources << /ExtGState << /D 5 0 R /L 6 0 R >> /XObject << /G 7 0 R >> >> >>");
    b.add(streamObj("", "0 1 0 0 k 10 10 30 20 re f q /D gs 0 0 0 1 k 10 10 30 20 re f Q "
                        "1 0 0 0 k 70 10 30 20 re f q /L gs 0 0.5 0 0 k 70 10 30 20 re f Q" +
                        std::string(mixed ? " /G Do" : "")));
    b.add("<< /Type /ExtGState /BM /Difference >>");
    b.add("<< /Type /ExtGState /BM /Luminosity >>");
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 5 5] /Group << /S /Transparency /CS /DeviceCMYK >> "
                    "/Resources << /ExtGState << /D 5 0 R >> >>",
                    "1 0 0 0 k 0 0 5 5 re f /D gs 0 1 0 0 k 0 0 5 5 re f"));
    return b.build();
}

}  // namespace

TEST_CASE("render: blend modes in a CMYK blending colour space") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    auto draw = [&](const std::string& pdf, uint32_t* out) {
        lp_document* doc = nullptr;
        CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
        lp_page* page = nullptr;
        if (doc) CHECK(lp_page_load(doc, 0, nullptr, &page) == LP_OK);
        if (!page) { lp_document_close(doc); return; }
        std::vector<uint32_t> px(120 * 40, 0);
        lp_bitmap bm{px.data(), 120, 40, 120 * 4, LP_RGBA8};
        lp_render_params rp;
        lp_render_params_init(&rp);
        rp.matrix[0] = 1, rp.matrix[3] = -1, rp.matrix[5] = 40;
        CHECK(lp_page_render(page, &rp, &bm) == LP_OK);
        out[0] = px[size_t(20) * 120 + 25] & 0xffffffu;
        out[1] = px[size_t(20) * 120 + 85] & 0xffffffu;
        lp_page_close(page);
        lp_document_close(doc);
    };
    auto ch = [](uint32_t c, int i) { return int(c >> (8 * i) & 0xff); };
    uint32_t cmyk[2] = {}, rgb[2] = {}, none[2] = {}, mixed[2] = {};
    draw(blendPage("DeviceCMYK"), cmyk);
    draw(blendPage("DeviceRGB"), rgb);
    draw(blendPage(""), none);
    draw(blendPage("", true), mixed);
    // on the inks: magenta and black differ in cyan and yellow, which make green
    CHECK(ch(cmyk[0], 1) > ch(cmyk[0], 0) + 60);
    CHECK(ch(cmyk[0], 1) > ch(cmyk[0], 2));
    // the light magenta only lends its lightness, taken from cyan, magenta and yellow together: cyan stays
    CHECK(ch(cmyk[1], 2) > ch(cmyk[1], 0) + 60);
    CHECK(ch(cmyk[1], 1) > ch(cmyk[1], 0) + 30);
    // on RGB colours: magenta and black differ in red and blue
    CHECK(ch(rgb[0], 0) > ch(rgb[0], 1) + 60);
    CHECK(near(none[0], rgb[0], 1) && near(none[1], rgb[1], 1));
    // blending in colour on the page and on the inks in a group: the page is blended in colour throughout
    CHECK(near(mixed[0], rgb[0], 1) && near(mixed[1], rgb[1], 1));
    lp_context_destroy(ctx);
}
