// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include <bit>
#include <climits>
#include <cmath>
#include <limits>

#include "cpu/whole.h"
#include "check.h"
#include "codec/ccitt.h"
#include "codec/jbig2.h"
#include "cpu/fork_join.h"
#include "content/parlex.h"
#include "cpu/thread_limit.h"
#include "fastpath/fast_reduce.h"
#include "image/for_rows.h"
#include "image/jpx.h"
#include "syntax/filters.h"
#include "openjpeg.h"
#include "pdf_builder.h"
#include <leyendapdf/leyendapdf.h>
#include <atomic>
#include <mutex>
#include "fixtures/generated.inc"

using namespace leyenda;

namespace {

const std::vector<uint8_t> kExpected(kBitmapPdfPolarity, kBitmapPdfPolarity + sizeof kBitmapPdfPolarity);

void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int k = 3; k >= 0; --k) v.push_back(uint8_t(x >> (8 * k)));
}

// Segment header for the embedded organisation: no referred-to segments, page 1.
void segment(std::vector<uint8_t>& v, uint32_t number, uint8_t type, const std::vector<uint8_t>& data) {
    put32(v, number);
    v.push_back(type);
    v.push_back(0);  // referred-to segment count
    v.push_back(1);  // page association
    put32(v, uint32_t(data.size()));
    v.insert(v.end(), data.begin(), data.end());
}

// A JBIG2 page holding the test bitmap as an MMR-coded immediate generic region.
std::vector<uint8_t> jbig2Mmr() {
    std::vector<uint8_t> page, region, out;
    put32(page, kBitmapWidth);
    put32(page, kBitmapHeight);
    put32(page, 0);
    put32(page, 0);
    page.push_back(0);  // flags: default pixel 0
    page.push_back(0);
    page.push_back(0);  // striping: none
    segment(out, 0, 48, page);
    put32(region, kBitmapWidth);
    put32(region, kBitmapHeight);
    put32(region, 0);
    put32(region, 0);
    region.push_back(0);  // external combination operator OR
    region.push_back(1);  // generic region flags: MMR
    region.insert(region.end(), kCcittG4, kCcittG4 + sizeof kCcittG4);
    segment(out, 1, 38, region);
    return out;
}

}  // namespace

TEST_CASE("ccitt: G4, G3 1D and G3 2D decode to the reference bitmap") {
    struct C {
        const unsigned char* data;
        size_t size;
        int k;
    } cases[] = {{kCcittG4, sizeof kCcittG4, -1}, {kCcittG3_1D, sizeof kCcittG3_1D, 0}, {kCcittG3_2D, sizeof kCcittG3_2D, 4}};
    for (auto& c : cases) {
        CcittParams p;
        p.k = c.k;
        p.columns = kBitmapWidth;
        p.rows = kBitmapHeight;
        p.maxRows = kBitmapHeight;
        std::vector<uint8_t> out;
        int rows = 0;
        CHECK(ccittDecode(c.data, c.size, p, out, &rows));
        CHECK_EQ(rows, kBitmapHeight);
        CHECK(out == kExpected);
    }
}

TEST_CASE("ccitt: polarity and damaged data") {
    CcittParams p;
    p.k = -1;
    p.columns = kBitmapWidth;
    p.blackIs1 = true;
    std::vector<uint8_t> out;
    CHECK(ccittDecode(kCcittG4, sizeof kCcittG4, p, out));
    CHECK_EQ(out.size(), kExpected.size());
    bool inverted = out.size() == kExpected.size();
    for (size_t i = 0; inverted && i < out.size(); ++i) inverted = out[i] == uint8_t(~kExpected[i]);
    CHECK(inverted);
    // Truncated data yields the rows decoded before the cut.
    p.blackIs1 = false;
    std::vector<uint8_t> part;
    int rows = 0;
    ccittDecode(kCcittG4, sizeof kCcittG4 / 2, p, part, &rows);
    CHECK(rows > 0 && rows < kBitmapHeight);
    CHECK(std::memcmp(part.data(), kExpected.data(), size_t(rows) * 8) == 0);
    std::vector<uint8_t> junk(256, 0xAA), none;
    ccittDecode(junk.data(), junk.size(), p, none);  // must not crash
}

TEST_CASE("jbig2: MMR generic region") {
    auto s = jbig2Mmr();
    std::vector<uint8_t> out;
    CHECK(jbig2Decode(s.data(), s.size(), nullptr, 0, kBitmapWidth, kBitmapHeight, out));
    CHECK(out == kExpected);
}

TEST_CASE("jbig2: hostile input is bounded") {
    // A page claiming 2^31 x 2^31 pixels must not allocate it.
    std::vector<uint8_t> page, s, out;
    put32(page, 0x7fffffff);
    put32(page, 0x7fffffff);
    put32(page, 0);
    put32(page, 0);
    page.push_back(0);
    page.push_back(0);
    page.push_back(0);
    segment(s, 0, 48, page);
    jbig2Decode(s.data(), s.size(), nullptr, 0, 100, 100, out);
    CHECK(out.size() <= 100 * 100);
    std::vector<uint8_t> junk(512);
    for (size_t i = 0; i < junk.size(); ++i) junk[i] = uint8_t(i * 37 + 11);
    jbig2Decode(junk.data(), junk.size(), junk.data(), 64, 64, 64, out);  // must not crash
}

TEST_CASE("jbig2: halftone grid cells count against the work budget, which only an image size enlarges") {
    // A page, a dictionary of one 1 x 1 pattern and a 64 x 64 halftone region at the origin, black by default,
    // whose grid of gw x gh cells steps one pixel to the right.
    auto stream = [](uint32_t pageW, uint32_t pageH, uint32_t gw, uint32_t gh) {
        std::vector<uint8_t> page, dict = {0, 1, 1, 0, 0, 0, 0, 0, 0}, ht, s;
        put32(page, pageW);
        put32(page, pageH);
        put32(page, 0);
        put32(page, 0);
        page.insert(page.end(), {0, 0, 0});
        segment(s, 0, 48, page);
        segment(s, 1, 16, dict);  // arithmetic, 1 x 1, gray max 0
        put32(ht, 64);
        put32(ht, 64);
        put32(ht, 0);
        put32(ht, 0);
        ht.insert(ht.end(), {0, 0x80});  // OR; arithmetic, no skipping, default pixel 1
        put32(ht, gw);
        put32(ht, gh);
        put32(ht, 0);
        put32(ht, 0);
        ht.insert(ht.end(), {1, 0, 0, 0});  // vector (256, 0): one pixel
        put32(s, 2);
        s.insert(s.end(), {22, 1 << 5, 1, 1});  // immediate halftone region, referring to segment 1, page 1
        put32(s, uint32_t(ht.size()));
        s.insert(s.end(), ht.begin(), ht.end());
        return s;
    };
    std::vector<uint8_t> out;
    auto s = stream(64, 64, 64, 64);
    CHECK(jbig2Decode(s.data(), s.size(), nullptr, 0, 64, 64, out));
    CHECK(out.size() == 64 * 64 / 8);
    CHECK(std::all_of(out.begin(), out.end(), [](uint8_t b) { return b == 0; }));  // the region is drawn
    // 2^28 cells over 4096 pixels: more work than the page allows, and the region is dropped before it is done.
    s = stream(64, 64, 16384, 16384);
    CHECK(jbig2Decode(s.data(), s.size(), nullptr, 0, 64, 64, out));
    CHECK(out.size() == 64 * 64 / 8);
    CHECK(std::all_of(out.begin(), out.end(), [](uint8_t b) { return b == 0xff; }));
    // 2^25 cells: within 8 areas of a 4096 x 8192 image, past the base budget when no image size is given, whatever
    // page the stream declares.
    s = stream(4096, 8192, 4096, 8192);
    CHECK(jbig2Decode(s.data(), s.size(), nullptr, 0, 4096, 8192, out));
    CHECK((out.size() == 4096 * 8192 / 8 && out[0] == 0));
    CHECK(jbig2Decode(s.data(), s.size(), nullptr, 0, 0, 0, out));
    CHECK((out.size() == 4096 * 8192 / 8 && out[0] == 0xff));
}

namespace {

// 8 x 8 JP2, two components (0 everywhere, 1 everywhere) and a palette (0 red, 1 blue) mapped from component 1.
const uint8_t kJp2PaletteOfSecond[] = {
        0x00, 0x00, 0x00, 0x0c, 0x6a, 0x50, 0x20, 0x20, 0x0d, 0x0a, 0x87, 0x0a, 0x00, 0x00, 0x00, 0x14, 0x66, 0x74,
        0x79, 0x70, 0x6a, 0x70, 0x32, 0x20, 0x00, 0x00, 0x00, 0x00, 0x6a, 0x70, 0x32, 0x20, 0x00, 0x00, 0x00, 0x55,
        0x6a, 0x70, 0x32, 0x68, 0x00, 0x00, 0x00, 0x16, 0x69, 0x68, 0x64, 0x72, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00,
        0x00, 0x08, 0x00, 0x02, 0x07, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0f, 0x63, 0x6f, 0x6c, 0x72, 0x01, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x14, 0x70, 0x63, 0x6c, 0x72, 0x00, 0x02, 0x03, 0x07, 0x07,
        0x07, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x14, 0x63, 0x6d, 0x61, 0x70, 0x00, 0x01, 0x01,
        0x00, 0x00, 0x01, 0x01, 0x01, 0x00, 0x01, 0x01, 0x02, 0x00, 0x00, 0x00, 0x96, 0x6a, 0x70, 0x32, 0x63, 0xff,
        0x4f, 0xff, 0x51, 0x00, 0x2c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x02, 0x07, 0x01, 0x01, 0x07, 0x01, 0x01, 0xff, 0x52, 0x00, 0x0c, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x01, 0x04, 0x04, 0x00, 0x01, 0xff, 0x5c, 0x00, 0x07, 0x40, 0x40, 0x48, 0x48, 0x50, 0xff, 0x64,
        0x00, 0x25, 0x00, 0x01, 0x43, 0x72, 0x65, 0x61, 0x74, 0x65, 0x64, 0x20, 0x62, 0x79, 0x20, 0x4f, 0x70, 0x65,
        0x6e, 0x4a, 0x50, 0x45, 0x47, 0x20, 0x76, 0x65, 0x72, 0x73, 0x69, 0x6f, 0x6e, 0x20, 0x32, 0x2e, 0x35, 0x2e,
        0x34, 0xff, 0x90, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e, 0x00, 0x01, 0xff, 0x93, 0xdf, 0x80, 0x20,
        0x11, 0x50, 0x49, 0x9f, 0xcf, 0xb4, 0x10, 0x11, 0x50, 0x54, 0xaf, 0x80, 0x80, 0xff, 0xd9};

}  // namespace

TEST_CASE("jpx: a palette is applied to the component its mapping names") {
    leyenda::JpxImage im;
    CHECK(leyenda::jpxDecode(kJp2PaletteOfSecond, sizeof kJp2PaletteOfSecond, 0, nullptr, false, im));
    CHECK_EQ(im.w, 8);
    CHECK_EQ(im.comps, 3);
    if (im.px.size() < 3) return;
    CHECK(im.px[0] == 0 && im.px[1] == 0 && im.px[2] == 255);  // blue: component 1 read through the palette
}

TEST_CASE("threads: work split by cores keeps to the threads of the call it serves") {
    using leyenda::ThreadLimit;
    constexpr int64_t kLarge = int64_t(1) << 26;  // pixels, and compressed bytes: enough for each to split its work
    const int cores = ThreadLimit::threads(1024);
    CHECK(cores >= 1);
    CHECK(ThreadLimit::threads(1) == 1);
    CHECK(leyenda::FastReduce::threads(kLarge) == std::min(cores, 8));
    CHECK(leyenda::ParallelLexer::wanted(uint64_t(kLarge), 0) == (cores >= 4));
    {
        const ThreadLimit two(2);
        CHECK(ThreadLimit::threads(8) == std::min(cores, 2));
        CHECK(leyenda::FastReduce::threads(kLarge) == std::min(cores, 2));
        CHECK(!leyenda::ParallelLexer::wanted(uint64_t(kLarge), 0));
    }
    const ThreadLimit one(1);
    CHECK(ThreadLimit::threads(8) == 1);
    CHECK(leyenda::FastReduce::threads(kLarge) == 1);
    CHECK(!leyenda::ParallelLexer::wanted(uint64_t(kLarge), 0));
    // A Flate stream of stored blocks, large enough to be read on several threads: left to the caller's.
    std::vector<uint8_t> z = {0x78, 0x01};
    const std::vector<uint8_t> block(65535, 0x41);
    for (int i = 0; i < 520; ++i) {
        const uint8_t head[5] = {0, 0xff, 0xff, 0, 0};
        z.insert(z.end(), head, head + 5);
        z.insert(z.end(), block.begin(), block.end());
    }
    const uint8_t last[5] = {1, 0, 0, 0xff, 0xff};
    z.insert(z.end(), last, last + 5);
    CHECK(!leyenda::flateParallel(z.data(), z.size(), [](leyenda::FlateBuf&&) { return true; }));
}

TEST_CASE("jpx: a decode keeps to the threads of the call it serves") {
    using leyenda::ThreadLimit;
    const int free = leyenda::jpxThreads();  // what the machine gives
    CHECK(free >= 1);
    {
        const ThreadLimit one(1);
        CHECK(leyenda::jpxThreads() == 1);
        int seen[3] = {};
        leyenda::forkJoin(3, [&](int i) { seen[i] = leyenda::jpxThreads(); });  // and on the threads it starts
        CHECK(seen[0] == 1 && seen[1] == 1 && seen[2] == 1);
        const ThreadLimit more(8);  // an inner call gets no more than the outer one
        CHECK(leyenda::jpxThreads() == 1);
        const ThreadLimit none(0);
        CHECK(leyenda::jpxThreads() == 1);
    }
    CHECK(leyenda::jpxThreads() == free);
    {
        const ThreadLimit many(64);
        CHECK(leyenda::jpxThreads() == free);
    }
}

TEST_CASE("whole numbers: rounding and counting bits as the standard library does") {
    using namespace leyenda;
    std::vector<double> at = {0.0, -0.0, 0.5, -0.5, 1e-45, -1e-45, 0.49999997, 0.99999994, 8388607.5, -8388607.5, 16777216.0,
                              2147483520.0, -2147483520.0, 2147483646.5, 2147483647.0, 2147483648.0, -2147483647.5, -2147483648.0, -2147483649.0};
    uint64_t seed = 1;
    const auto next = [&seed] { return seed = seed * 6364136223846793005ull + 1442695040888963407ull; };
    for (int i = -3000; i <= 3000; ++i) at.push_back(i), at.push_back(std::nextafter(double(i), 1e9)), at.push_back(std::nextafter(double(i), -1e9)),
        at.push_back(std::nextafter(float(i), 1e9f)), at.push_back(std::nextafter(float(i), -1e9f));
    for (int i = 0; i < 200000; ++i) at.push_back((double(next() >> 11) / 9007199254740992.0 - 0.5) * std::ldexp(1.0, int(next() >> 59) + 1));
    int wrong = 0;
    for (const double v : at) {
        const double lo = std::clamp(std::floor(v), -2147483648.0, 2147483647.0), hi = std::clamp(std::ceil(v), -2147483648.0, 2147483647.0);
        wrong += floorIntSat(v) != int(lo) || ceilIntSat(v) != int(hi);
        const float f = float(v);
        if (f > -2147483648.f && f < 2147483648.f) wrong += floorInt(f) != int(std::floor(f)) || ceilInt(f) != int(std::ceil(f));
        const uint64_t b = next() & next();
        wrong += bitsSet(b) != std::popcount(b);
    }
    CHECK_EQ(wrong, 0);
    const double inf = std::numeric_limits<double>::infinity(), nan = std::numeric_limits<double>::quiet_NaN();
    CHECK(floorIntSat(inf) == INT_MAX && ceilIntSat(inf) == INT_MAX && floorIntSat(-inf) == INT_MIN && ceilIntSat(-inf) == INT_MIN);
    CHECK(floorIntSat(nan) == INT_MAX && ceilIntSat(nan) == INT_MAX);
    CHECK(bitsSet(0) == 0 && bitsSet(~uint64_t(0)) == 64);
}

namespace {

// A JPEG 2000 codestream of a w x h test picture (nc components of 8 bits, smooth and noisy parts), in tiles
// of tile x tile (0: one tile), with the given progression, tile-parts split by resolution when tp, and a
// progression order change halfway through the resolutions when poc.
std::vector<uint8_t> encodeJ2k(int w, int h, int nc, int tile, OPJ_PROG_ORDER prog, bool tp, bool poc, bool lossless) {
    std::vector<opj_image_cmptparm_t> cp(static_cast<size_t>(nc));
    for (auto& c : cp) {
        c = opj_image_cmptparm_t{};
        c.dx = c.dy = 1, c.w = OPJ_UINT32(w), c.h = OPJ_UINT32(h), c.prec = 8, c.sgnd = 0;
    }
    opj_image_t* im = opj_image_create(OPJ_UINT32(nc), cp.data(), nc == 3 ? OPJ_CLRSPC_SRGB : OPJ_CLRSPC_GRAY);
    if (!im) return {};
    im->x1 = OPJ_UINT32(w), im->y1 = OPJ_UINT32(h);
    uint32_t r = 12345;
    for (int c = 0; c < nc; ++c)
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                r = r * 1103515245u + 12345u;
                const int v = x < w / 2 ? (x * 3 + y * (c + 1)) & 255 : int(r >> 24);
                im->comps[c].data[size_t(y) * w + x] = v;
            }
    opj_cparameters_t prm;
    opj_set_default_encoder_parameters(&prm);
    prm.prog_order = prog;
    prm.numresolution = 5;
    prm.irreversible = lossless ? 0 : 1;
    prm.tcp_numlayers = 3;
    prm.tcp_rates[0] = 40, prm.tcp_rates[1] = 10, prm.tcp_rates[2] = lossless ? 0 : 4;
    prm.cp_disto_alloc = 1;
    prm.tcp_mct = nc == 3 ? 1 : 0;
    if (tile > 0) prm.tile_size_on = OPJ_TRUE, prm.cp_tdx = tile, prm.cp_tdy = tile;
    if (tp) prm.tp_on = 1, prm.tp_flag = 'R';
    if (poc) {
        prm.numpocs = 2;
        prm.POC[0] = {};
        prm.POC[0].tile = 1, prm.POC[0].resno0 = 0, prm.POC[0].compno0 = 0, prm.POC[0].layno1 = 3, prm.POC[0].resno1 = 3;
        prm.POC[0].compno1 = OPJ_UINT32(nc), prm.POC[0].prg1 = OPJ_RLCP;
        prm.POC[1] = {};
        prm.POC[1].tile = 1, prm.POC[1].resno0 = 3, prm.POC[1].compno0 = 0, prm.POC[1].layno1 = 3, prm.POC[1].resno1 = 5;
        prm.POC[1].compno1 = OPJ_UINT32(nc), prm.POC[1].prg1 = OPJ_CPRL;
    }
    std::vector<uint8_t> out;
    opj_codec_t* codec = opj_create_compress(OPJ_CODEC_J2K);
    opj_stream_t* st = opj_stream_create(1 << 16, OPJ_FALSE);
    opj_stream_set_user_data(st, &out, nullptr);
    opj_stream_set_write_function(st, [](void* buf, OPJ_SIZE_T n, void* u) -> OPJ_SIZE_T {
        auto* v = static_cast<std::vector<uint8_t>*>(u);
        v->insert(v->end(), static_cast<uint8_t*>(buf), static_cast<uint8_t*>(buf) + n);
        return n;
    });
    opj_stream_set_skip_function(st, [](OPJ_OFF_T n, void* u) -> OPJ_OFF_T {
        auto* v = static_cast<std::vector<uint8_t>*>(u);
        v->resize(v->size() + size_t(n));
        return n;
    });
    opj_stream_set_seek_function(st, [](OPJ_OFF_T, void*) -> OPJ_BOOL { return OPJ_FALSE; });
    const bool ok = opj_setup_encoder(codec, &prm, im) && opj_start_compress(codec, im, st) && opj_encode(codec, st) &&
                    opj_end_compress(codec, st);
    opj_stream_destroy(st);
    opj_destroy_codec(codec);
    opj_image_destroy(im);
    if (!ok) out.clear();
    return out;
}

}  // namespace

TEST_CASE("forRows: every row once, in bands in order; small images and one thread run on the caller") {
    using leyenda::forRows;
    using leyenda::kForRowsMinPx;
    const int cores = leyenda::ThreadLimit::threads(1024);
    for (int h : {1, 7, 1000, 4097}) {
        for (int64_t px : {int64_t(0), kForRowsMinPx - 1, kForRowsMinPx * 2, kForRowsMinPx * 3 + 5, kForRowsMinPx * 1000}) {
            std::vector<std::atomic<int>> seen(static_cast<size_t>(h));
            std::mutex mu;
            std::vector<std::pair<int, int>> bands;
            forRows(h, px, [&](int y0, int y1) {
                for (int y = y0; y < y1; ++y) seen[size_t(y)]++;
                std::lock_guard<std::mutex> lk(mu);
                bands.push_back({y0, y1});
            });
            int once = 0;
            for (auto& v : seen) once += v.load() == 1;
            CHECK_EQ(once, h);
            std::sort(bands.begin(), bands.end());
            for (size_t i = 0; i < bands.size(); ++i) {
                CHECK(bands[i].first < bands[i].second);
                CHECK(bands[i].first == (i ? bands[i - 1].second : 0));
            }
            const int64_t want = std::min<int64_t>({int64_t(cores), std::max<int64_t>(1, px / kForRowsMinPx), int64_t(h)});
            CHECK_EQ(int64_t(bands.size()), want);
        }
    }
    int calls = 0;
    forRows(0, kForRowsMinPx * 8, [&](int, int) { ++calls; });
    CHECK_EQ(calls, 0);
    {
        const leyenda::ThreadLimit one(1);
        const std::thread::id me = std::this_thread::get_id();
        bool here = true;
        forRows(1000, kForRowsMinPx * 64, [&](int y0, int y1) {
            ++calls;
            here = here && std::this_thread::get_id() == me && y0 == 0 && y1 == 1000;
        });
        CHECK_EQ(calls, 1);
        CHECK(here);
    }
}

TEST_CASE("jpx: gray, RGB and CMYK images converted in bands of rows give the pixels of one thread") {
    // Each picture is drawn 1:1 over a page of its size, so every decoded sample reaches a pixel: rendered with
    // one thread, the rows are converted in one piece; with the machine's threads, in bands.
    using leyenda::test::PdfBuilder;
    using leyenda::test::streamObj;
    const int w = 733, h = 611;  // 447863 pixels: three bands or more where there are the cores
    struct Case { int nc; const char* cs; };
    for (const Case c : {Case{1, "/DeviceGray"}, Case{3, "/DeviceRGB"}, Case{4, "/DeviceCMYK"}}) {
        const std::vector<uint8_t> j2k = encodeJ2k(w, h, c.nc, 256, OPJ_LRCP, false, false, false);
        CHECK(!j2k.empty());
        if (j2k.empty()) continue;
        const std::string W = std::to_string(w), H = std::to_string(h);
        PdfBuilder pb;
        pb.add("<< /Type /Catalog /Pages 2 0 R >>");
        pb.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        pb.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 " + W + " " + H + "] /Contents 4 0 R "
               "/Resources << /XObject << /Im 5 0 R >> >> >>");
        pb.add(streamObj("", "q " + W + " 0 0 " + H + " 0 0 cm /Im Do Q"));
        pb.add(streamObj("/Type /XObject /Subtype /Image /Width " + W + " /Height " + H + " /BitsPerComponent 8 "
                         "/ColorSpace " + c.cs + " /Filter /JPXDecode",
                         std::string(j2k.begin(), j2k.end())));
        const std::string pdf = pb.build();
        auto draw = [&](int threads) {
            std::vector<uint32_t> px(size_t(w) * h, 0);
            lp_context* ctx = nullptr;
            lp_document* doc = nullptr;
            lp_page* page = nullptr;
            bool ok = lp_context_create(nullptr, &ctx) == LP_OK &&
                      lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK &&
                      lp_page_load(doc, 0, nullptr, &page) == LP_OK;
            if (ok) {
                lp_render_params rp;
                lp_render_params_init(&rp);
                const double m[6] = {1, 0, 0, -1, 0, double(h)};
                std::copy(m, m + 6, rp.matrix);
                rp.threads = threads;
                lp_bitmap bm = {reinterpret_cast<unsigned char*>(px.data()), w, h, size_t(w) * 4, LP_RGBA8};
                ok = lp_page_render(page, &rp, &bm) == LP_OK;
            }
            lp_page_close(page);
            lp_document_close(doc);
            lp_context_destroy(ctx);
            CHECK(ok);
            return px;
        };
        const std::vector<uint32_t> one = draw(1), all = draw(0);
        size_t inked = 0, differ = 0;
        for (size_t i = 0; i < one.size(); ++i) inked += (one[i] & 0xffffffu) != 0xffffffu, differ += one[i] != all[i];
        CHECK_MSG(inked > one.size() / 2, c.cs);  // the picture is there
        CHECK_MSG(differ == 0, c.cs);
        CHECK_MSG(draw(2) == one, c.cs);
    }
}

TEST_CASE("jpx: a tiled image decoded in pieces of whole tiles gives the samples of one decode, scaled or raw") {
    struct Case { int w, h, nc, tile; OPJ_PROG_ORDER prog; bool tp, poc, lossless; };
    const Case cases[] = {
        {1129, 793, 3, 256, OPJ_LRCP, false, false, false},   // a grid with partial tiles at the right and bottom
        {1024, 768, 1, 128, OPJ_RPCL, true, false, false},    // tile-parts, resolution first
        {900, 700, 3, 200, OPJ_PCRL, false, true, false},     // a progression order change in every tile
        {777, 1001, 3, 160, OPJ_CPRL, true, false, true},     // reversible, component first
        {300, 260, 1, 128, OPJ_LRCP, false, false, false},    // small: 3 x 3 tiles just over the least size
        {1297, 845, 4, 256, OPJ_LRCP, false, false, false},   // four components, each piece written by its own thread
        {800, 640, 3, 0, OPJ_LRCP, false, false, false},      // one tile: decoded whole either way
    };
    if (leyenda::jpxThreads() < 2) return;  // one core: nothing is decoded in pieces
    for (const Case& c : cases) {
        const std::vector<uint8_t> j2k = encodeJ2k(c.w, c.h, c.nc, c.tile, c.prog, c.tp, c.poc, c.lossless);
        CHECK(!j2k.empty());
        if (j2k.empty()) continue;
        for (int reduce : {0, 1, 2})
        for (bool raw : {false, true}) {
            leyenda::JpxImage whole, pieces;
            {
                const leyenda::ThreadLimit one(1);  // one thread: one decode of the whole image
                CHECK(leyenda::jpxDecode(j2k.data(), j2k.size(), reduce, nullptr, raw, whole));
            }
            {
                const leyenda::ThreadLimit three(3);  // another cut: three threads
                leyenda::JpxImage third;
                CHECK(leyenda::jpxDecode(j2k.data(), j2k.size(), reduce, nullptr, raw, third));
                CHECK(third.px == whole.px);
            }
            CHECK(leyenda::jpxDecode(j2k.data(), j2k.size(), reduce, nullptr, raw, pieces));
            CHECK_EQ(pieces.w, whole.w);
            CHECK_EQ(pieces.h, whole.h);
            CHECK_EQ(pieces.comps, whole.comps);
            CHECK(!whole.px.empty());
            CHECK(pieces.px == whole.px);
        }
    }
}

TEST_CASE("jpx: read raw, the palette is left for the PDF's own colour space") {
    leyenda::JpxImage im;
    CHECK(leyenda::jpxDecode(kJp2PaletteOfSecond, sizeof kJp2PaletteOfSecond, 0, nullptr, true, im));
    CHECK_EQ(im.w, 8);
    CHECK_EQ(im.comps, 2);  // the components as coded: the second holds palette indices
    if (im.px.size() < 2) return;
    CHECK(im.px[0] == 0 && im.px[1] == 1);
}

TEST_CASE("jpx: tiny code-blocks over a huge image are refused before decoding") {
    // 16384 x 16384, one tile, ten levels, 4 x 4 code-blocks: about 22 million blocks in a few dozen bytes.
    std::vector<uint8_t> j2k = {
        0xff, 0x4f,                                                                    // SOC
        0xff, 0x51, 0x00, 0x29, 0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x40, 0x00,  // SIZ
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x40, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01, 0x01,
        0xff, 0x52, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x01, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x01,  // COD
        0xff, 0x5c, 0x00, 0x22, 0x40};                                                 // QCD, no quantization
    for (int k = 0; k < 31; ++k) j2k.push_back(0x48);
    const uint8_t tail[] = {0xff, 0x90, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x01,  // SOT
                            0xff, 0x93, 0xff, 0xd9};                                                 // SOD, EOC
    j2k.insert(j2k.end(), tail, tail + sizeof tail);
    leyenda::JpxInfo info;
    CHECK(leyenda::jpxInfo(j2k.data(), j2k.size(), info));
    CHECK_EQ(info.w, 16384);
    CHECK(info.codeBlocks > (int64_t(1) << 24));
    leyenda::JpxImage im;
    CHECK(!leyenda::jpxDecode(j2k.data(), j2k.size(), 6, nullptr, false, im));
    // An ordinary small image still decodes.
    CHECK(leyenda::jpxDecode(kJp2PaletteOfSecond, sizeof kJp2PaletteOfSecond, 0, nullptr, false, im));
}

TEST_CASE("jpx: one-pixel precincts over a huge image are refused before decoding") {
    // 8192 x 8192, one resolution, 64 x 64 code-blocks but 1 x 1 precincts: code-blocks are cut to their precinct,
    // 67 million of each to set up.
    std::vector<uint8_t> j2k = {
        0xff, 0x4f,                                                                    // SOC
        0xff, 0x51, 0x00, 0x29, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x20, 0x00,  // SIZ
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x20, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01, 0x01,
        0xff, 0x52, 0x00, 0x0d, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x04, 0x00, 0x01, 0x00,  // COD, precincts
        0xff, 0x5c, 0x00, 0x04, 0x40, 0x48,                                            // QCD, no quantization
        0xff, 0x90, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x01,        // SOT
        0xff, 0x93, 0xff, 0xd9};                                                       // SOD, EOC
    leyenda::JpxInfo info;
    CHECK(leyenda::jpxInfo(j2k.data(), j2k.size(), info));
    CHECK_EQ(info.w, 8192);
    CHECK(info.codeBlocks > (int64_t(1) << 26));
    if (info.codeBlocks <= (int64_t(1) << 26)) return;  // not refused: decoding would set them all up
    leyenda::JpxImage im;
    CHECK(!leyenda::jpxDecode(j2k.data(), j2k.size(), 0, nullptr, false, im));
}

TEST_CASE("jpx: an ordinary large image counts its code-blocks, not its pixels") {
    // 8192 x 8192, six resolutions, 64 x 64 code-blocks: about 16 000 of them, whether the precincts are left at their
    // largest or set to 128 x 128 at every resolution.
    for (bool precincts : {false, true}) {
        std::vector<uint8_t> j2k = {
            0xff, 0x4f,                                                                    // SOC
            0xff, 0x51, 0x00, 0x29, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x20, 0x00,  // SIZ
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x20, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01, 0x01};
        const uint8_t cod[] = {0xff, 0x52, 0x00, uint8_t(precincts ? 0x12 : 0x0c), uint8_t(precincts ? 1 : 0),
                               0x00, 0x00, 0x01, 0x00, 0x05, 0x04, 0x04, 0x00, 0x01};      // COD, five decompositions
        j2k.insert(j2k.end(), cod, cod + sizeof cod);
        if (precincts) j2k.insert(j2k.end(), 6, 0x77);                                     // 128 x 128 precincts
        const uint8_t qcd[] = {0xff, 0x5c, 0x00, 0x13, 0x40};                              // QCD, no quantization
        j2k.insert(j2k.end(), qcd, qcd + sizeof qcd);
        j2k.insert(j2k.end(), 16, 0x48);
        const uint8_t tail[] = {0xff, 0x90, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x01,  // SOT
                                0xff, 0x93, 0xff, 0xd9};                                   // SOD, EOC
        j2k.insert(j2k.end(), tail, tail + sizeof tail);
        leyenda::JpxInfo info;
        CHECK(leyenda::jpxInfo(j2k.data(), j2k.size(), info));
        CHECK_EQ(info.levels, 5);
        CHECK(info.codeBlocks > 10000);
        CHECK(info.codeBlocks < 30000);
    }
}

namespace {

// G4 (MMR) lines for tests, against an all-white reference line.
struct G4Writer {
    std::vector<uint8_t> out;
    int n = 0;
    void put(uint32_t code, int len) {
        for (int i = len - 1; i >= 0; --i) {
            if (n % 8 == 0) out.push_back(0);
            if ((code >> i) & 1) out.back() |= uint8_t(0x80 >> (n % 8));
            ++n;
        }
    }
};

}  // namespace

TEST_CASE("ccitt: lines wider than a filter's are decoded when the caller allows them") {
    // One line of 1 100 000 white pixels and 8 black ones (horizontal mode), then EOFB: a JBIG2 height class
    // holds all its symbols side by side in such a line.
    constexpr int kWhite = 1100000, kCols = kWhite + 8;
    G4Writer w;
    w.put(0x1, 3);                                       // horizontal mode
    for (int k = 0; k < kWhite / 2560; ++k) w.put(0x1f, 12);  // white makeup 2560
    w.put(0x9b, 9);                                      // white makeup 1728 (1100000 - 429 x 2560 = 1760)
    w.put(0x1b, 8);                                      // white terminating 32
    w.put(0x5, 6);                                       // black terminating 8
    w.put(0x1, 12);                                      // EOFB
    w.put(0x1, 12);
    leyenda::CcittParams p;
    p.k = -1; p.columns = kCols; p.rows = 1; p.blackIs1 = true; p.exactRows = true;
    std::vector<uint8_t> rows;
    int got = 0;
    CHECK(!leyenda::ccittDecode(w.out.data(), w.out.size(), p, rows, &got, nullptr));  // over the filter's limit
    p.maxColumns = 1 << 24;
    CHECK(leyenda::ccittDecode(w.out.data(), w.out.size(), p, rows, &got, nullptr));
    CHECK_EQ(got, 1);
    CHECK_EQ(rows.size(), size_t(kCols + 7) / 8);
    if (rows.size() < size_t(kCols + 7) / 8) return;
    CHECK_EQ(int(rows[kWhite / 8 - 1]), 0);
    CHECK_EQ(int(rows[kWhite / 8]), 0xff);  // 1100000 is a multiple of 8: the black run fills one byte
}

namespace {

// MQ arithmetic encoder (T.88 Annex E.2), to make generic regions the decoder must read back exactly.
struct MqEncoder {
    struct Qe { uint16_t qe; uint8_t nmps, nlps, sw; };
    static constexpr Qe kQe[47] = {
        {0x5601, 1, 1, 1},  {0x3401, 2, 6, 0},   {0x1801, 3, 9, 0},   {0x0AC1, 4, 12, 0},  {0x0521, 5, 29, 0},
        {0x0221, 38, 33, 0}, {0x5601, 7, 6, 1},  {0x5401, 8, 14, 0},  {0x4801, 9, 14, 0},  {0x3801, 10, 14, 0},
        {0x3001, 11, 17, 0}, {0x2401, 12, 18, 0}, {0x1C01, 13, 20, 0}, {0x1601, 29, 21, 0}, {0x5601, 15, 14, 1},
        {0x5401, 16, 14, 0}, {0x5101, 17, 15, 0}, {0x4801, 18, 16, 0}, {0x3801, 19, 17, 0}, {0x3401, 20, 18, 0},
        {0x3001, 21, 19, 0}, {0x2801, 22, 19, 0}, {0x2401, 23, 20, 0}, {0x2201, 24, 21, 0}, {0x1C01, 25, 22, 0},
        {0x1801, 26, 23, 0}, {0x1601, 27, 24, 0}, {0x1401, 28, 25, 0}, {0x1201, 29, 26, 0}, {0x1101, 30, 27, 0},
        {0x0AC1, 31, 28, 0}, {0x09C1, 32, 29, 0}, {0x08A1, 33, 30, 0}, {0x0521, 34, 31, 0}, {0x0441, 35, 32, 0},
        {0x02A1, 36, 33, 0}, {0x0221, 37, 34, 0}, {0x0141, 38, 35, 0}, {0x0111, 39, 36, 0}, {0x0085, 40, 37, 0},
        {0x0049, 41, 38, 0}, {0x0025, 42, 39, 0}, {0x0015, 43, 40, 0}, {0x0009, 44, 41, 0}, {0x0005, 45, 42, 0},
        {0x0001, 45, 43, 0}, {0x5601, 46, 46, 0},
    };
    uint32_t a = 0x8000, c = 0;
    int ct = 12;
    int b = -1;  // the byte not yet written (-1: none, the one before the first)
    std::vector<uint8_t> out;
    std::vector<uint8_t> cx = std::vector<uint8_t>(65536, 0);  // index << 1 | mps

    void emit() {
        if (b >= 0) out.push_back(uint8_t(b));
    }
    void byteOut() {
        if (b == 0xff) {
            emit(); b = int(c >> 20); c &= 0xfffff; ct = 7;
        } else if (c < 0x8000000) {
            emit(); b = int(c >> 19); c &= 0x7ffff; ct = 8;
        } else {
            ++b;
            if (b == 0xff) { c &= 0x7ffffff; emit(); b = int(c >> 20); c &= 0xfffff; ct = 7; }
            else { emit(); b = int(c >> 19); c &= 0x7ffff; ct = 8; }
        }
    }
    void renorm() {
        do {
            a <<= 1; c <<= 1;
            if (--ct == 0) byteOut();
        } while (!(a & 0x8000));
    }
    void encode(uint32_t context, int d) {
        uint8_t& s = cx[context];
        int idx = s >> 1, mps = s & 1;
        const uint32_t qe = kQe[idx].qe;
        a -= qe;
        if (d == mps) {
            if (a & 0x8000) { c += qe; return; }
            if (a < qe) a = qe; else c += qe;
            idx = kQe[idx].nmps;
        } else {
            if (a < qe) c += qe; else a = qe;
            if (kQe[idx].sw) mps = 1 - mps;
            idx = kQe[idx].nlps;
        }
        s = uint8_t(idx << 1 | mps);
        renorm();
    }
    std::vector<uint8_t> finish() {
        const uint32_t t = c + a;
        c |= 0xffff;
        if (c >= t) c -= 0x8000;
        c <<= ct; byteOut();
        c <<= ct; byteOut();
        emit();
        out.push_back(0xff); out.push_back(0xac);
        return out;
    }
};

struct GenTemplate { int tmpl; std::vector<std::pair<int, int>> at; };

// A page holding 'bits' (w x h, one byte per pixel) as an arithmetic generic region.
std::vector<uint8_t> jbig2Arith(const std::vector<uint8_t>& bits, int w, int h, const GenTemplate& t, bool tpgdon) {
    static const std::vector<std::pair<int, int>> kBase[4] = {
        {{-1, -2}, {0, -2}, {1, -2}, {-2, -1}, {-1, -1}, {0, -1}, {1, -1}, {2, -1}, {-4, 0}, {-3, 0}, {-2, 0}, {-1, 0}},
        {{-1, -2}, {0, -2}, {1, -2}, {2, -2}, {-2, -1}, {-1, -1}, {0, -1}, {1, -1}, {2, -1}, {-3, 0}, {-2, 0}, {-1, 0}},
        {{-1, -2}, {0, -2}, {1, -2}, {-2, -1}, {-1, -1}, {0, -1}, {1, -1}, {-2, 0}, {-1, 0}},
        {{-3, -1}, {-2, -1}, {-1, -1}, {0, -1}, {1, -1}, {-4, 0}, {-3, 0}, {-2, 0}, {-1, 0}},
    };
    static const uint32_t kSltp[4] = {0x9B25, 0x0795, 0x00E5, 0x0195};
    auto px = kBase[t.tmpl];
    px.insert(px.end(), t.at.begin(), t.at.end());
    std::stable_sort(px.begin(), px.end(), [](auto p, auto q) { return p.second != q.second ? p.second < q.second : p.first < q.first; });
    auto at = [&](int x, int y) { return x >= 0 && y >= 0 && x < w && y < h ? bits[size_t(y) * w + x] : 0; };
    MqEncoder e;
    int ltp = 0;
    for (int y = 0; y < h; ++y) {
        if (tpgdon) {
            bool same = true;
            for (int x = 0; x < w && same; ++x) same = at(x, y) == at(x, y - 1);
            e.encode(kSltp[t.tmpl], int(same) ^ ltp);
            ltp = same;
            if (same) continue;
        }
        for (int x = 0; x < w; ++x) {
            uint32_t c = 0;
            for (auto [dx, dy] : px) c = c << 1 | at(x + dx, y + dy);
            e.encode(c & 0xffff, at(x, y));
        }
    }
    std::vector<uint8_t> page, region, out;
    put32(page, uint32_t(w)); put32(page, uint32_t(h)); put32(page, 0); put32(page, 0);
    page.push_back(0); page.push_back(0); page.push_back(0);
    segment(out, 0, 48, page);
    put32(region, uint32_t(w)); put32(region, uint32_t(h)); put32(region, 0); put32(region, 0);
    region.push_back(0);
    region.push_back(uint8_t(t.tmpl << 1 | (tpgdon ? 8 : 0)));
    for (auto [dx, dy] : t.at) { region.push_back(uint8_t(int8_t(dx))); region.push_back(uint8_t(int8_t(dy))); }
    auto data = e.finish();
    region.insert(region.end(), data.begin(), data.end());
    segment(out, 1, 38, region);
    return out;
}

}  // namespace

TEST_CASE("jbig2: arithmetic generic regions read back exactly, every template") {
    const int w = 203, h = 61;
    std::vector<uint8_t> bits(size_t(w) * h);
    uint32_t rnd = 12345;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            rnd = rnd * 1103515245u + 12345u;
            const bool shape = (x - 100) * (x - 100) / 4 + (y - 30) * (y - 30) < 500 && (x / 7 + y / 5) % 3 != 0;
            bits[size_t(y) * w + x] = uint8_t(shape ^ ((rnd >> 16) % 23 == 0));
        }
    for (int y = 40; y < 46; ++y) std::copy_n(&bits[size_t(39) * w], w, &bits[size_t(y) * w]);  // repeated rows
    std::vector<uint8_t> expect(size_t((w + 7) / 8) * h, 0xff);  // as PDF samples: 0 black
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            if (bits[size_t(y) * w + x]) expect[size_t(y) * ((w + 7) / 8) + size_t(x >> 3)] &= uint8_t(~(0x80 >> (x & 7)));
    const GenTemplate cases[] = {
        {0, {{3, -1}, {-3, -1}, {2, -2}, {-2, -2}}},   // the usual positions: rows of consecutive pixels
        {0, {{5, -1}, {-3, -1}, {2, -2}, {-7, -4}}},   // a gap in a row
        {0, {{1, -1}, {-3, -1}, {2, -2}, {-2, -2}}},   // a pixel twice
        {1, {{3, -1}}}, {2, {{2, -1}}}, {3, {{2, -1}}}, {3, {{-5, 0}}},
    };
    for (const auto& t : cases)
        for (bool tp : {false, true}) {
            auto s = jbig2Arith(bits, w, h, t, tp);
            std::vector<uint8_t> out;
            CHECK(jbig2Decode(s.data(), s.size(), nullptr, 0, w, h, out));
            CHECK(out == expect);
        }
}
