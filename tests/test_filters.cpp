// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <algorithm>
#include <string>
#include <vector>

#include "check.h"
#include "syntax/filters.h"

using namespace lamina;

namespace {
std::vector<uint8_t> bytes(const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); }

std::vector<uint8_t> deflate(const std::vector<uint8_t>& in) {
    uLongf n = compressBound(uLong(in.size()));
    std::vector<uint8_t> out(n);
    compress(out.data(), &n, in.data(), uLong(in.size()));
    out.resize(n);
    return out;
}
}  // namespace

TEST_CASE("filters: flate round trip and damaged data") {
    std::vector<uint8_t> src;
    for (int i = 0; i < 100000; ++i) src.push_back(uint8_t((i * 7) ^ (i >> 5)));
    auto z = deflate(src);
    std::vector<uint8_t> out;
    CHECK(flateDecode(z.data(), z.size(), out));
    CHECK(out == src);
    // Truncated stream: what was decoded before the cut is kept.
    std::vector<uint8_t> part;
    CHECK(flateDecode(z.data(), z.size() / 2, part));
    CHECK(!part.empty() && part.size() < src.size());
    CHECK(std::equal(part.begin(), part.end(), src.begin()));
    std::vector<uint8_t> none;
    const uint8_t garbage[] = {1, 2, 3, 4};
    CHECK(!flateDecode(garbage, sizeof garbage, none));
}

TEST_CASE("filters: LZW (ISO 32000 example)") {
    const uint8_t enc[] = {0x80, 0x0B, 0x60, 0x50, 0x22, 0x0C, 0x0C, 0x85, 0x01};
    std::vector<uint8_t> out;
    lzwDecode(enc, sizeof enc, out);
    CHECK(out == bytes("-----A---B"));
    std::vector<uint8_t> bad;
    const uint8_t badCode[] = {0xFF, 0xFF, 0xFF};
    lzwDecode(badCode, sizeof badCode, bad);  // must not crash
}

TEST_CASE("filters: ASCII85, ASCIIHex, RunLength") {
    std::vector<uint8_t> out;
    auto a85 = bytes("87cURD]i,\"Ebo7~>");
    ascii85Decode(a85.data(), a85.size(), out);
    CHECK(out == bytes("Hello World"));
    out.clear();
    auto z = bytes("z!!~>");
    ascii85Decode(z.data(), z.size(), out);
    CHECK_EQ(out.size(), 5u);
    out.clear();
    auto hex = bytes("48 65 6c 6C 6f 7>");
    asciiHexDecode(hex.data(), hex.size(), out);
    CHECK(out == bytes("Hellop"));
    out.clear();
    const uint8_t rl[] = {2, 'a', 'b', 'c', 254, 'x', 128, 'z'};
    runLengthDecode(rl, sizeof rl, out);
    CHECK(out == bytes("abcxxx"));
}

TEST_CASE("filters: PNG and TIFF predictors") {
    // Two RGB rows of 2 pixels: Sub on row 0, Up on row 1, Paeth on row 2.
    std::vector<uint8_t> data = {1, 10, 20, 30, 5, 5, 5,     //
                                 2, 1, 1, 1, 1, 1, 1,        //
                                 4, 0, 0, 0, 0, 0, 0};
    applyPredictor(data, {12, 3, 8, 2});
    std::vector<uint8_t> expect = {10, 20, 30, 15, 25, 35, 11, 21, 31, 16, 26, 36, 11, 21, 31, 16, 26, 36};
    CHECK(data == expect);
    std::vector<uint8_t> tiff = {10, 1, 1, 1};
    applyPredictor(tiff, {2, 1, 8, 4});
    CHECK(tiff == (std::vector<uint8_t>{10, 11, 12, 13}));
    // Hostile parameters leave data untouched instead of overflowing.
    std::vector<uint8_t> keep = {1, 2, 3};
    applyPredictor(keep, {15, 1000, 8, 1 << 30});
    CHECK(keep == (std::vector<uint8_t>{1, 2, 3}));
}

TEST_CASE("filters: row streaming matches whole decoding") {
    // 300 RGB rows of 50 pixels with every PNG filter type, decoded whole and row by row.
    const size_t rowLen = 150;
    std::vector<uint8_t> enc;
    uint32_t seed = 7;
    for (int r = 0; r < 300; ++r) {
        enc.push_back(uint8_t(r % 5));
        for (size_t i = 0; i < rowLen; ++i) {
            seed = seed * 1664525u + 1013904223u;
            enc.push_back(uint8_t(seed >> 24));
        }
    }
    const std::vector<uint8_t> z = deflate(enc);
    std::vector<uint8_t> whole;
    CHECK(flateDecode(z.data(), z.size(), whole));
    const PredictorParams pp{15, 3, 8, 50};
    applyPredictor(whole, pp);
    std::vector<uint8_t> rows;
    size_t n = flateRows(z.data(), z.size(), rowLen, pp, [&](const uint8_t* row) {
        rows.insert(rows.end(), row, row + rowLen);
        return true;
    });
    CHECK(n == 300);
    CHECK(rows == whole);
    // Without a predictor, and stopping early.
    const std::vector<uint8_t> zr = deflate(whole);
    size_t seen = 0;
    n = flateRows(zr.data(), zr.size(), rowLen, PredictorParams{}, [&](const uint8_t* row) {
        CHECK(std::equal(row, row + rowLen, whole.begin() + std::ptrdiff_t(seen * rowLen)));
        return ++seen < 10;
    });
    CHECK(n == 10);
    // Damaged data: the rows before the damage.
    std::vector<uint8_t> bad(zr.begin(), zr.begin() + std::ptrdiff_t(zr.size() / 2));
    n = flateRows(bad.data(), bad.size(), rowLen, PredictorParams{}, [](const uint8_t*) { return true; });
    CHECK(n > 0 && n < 300);
}

namespace {
// Compresses with the given level and strategy; 'flushEvery' > 0 flushes (sync, or full) every that many bytes.
std::vector<uint8_t> deflateWith(const std::vector<uint8_t>& in, int level, int strategy, size_t flushEvery,
                                 int flush) {
    z_stream zs{};
    deflateInit2(&zs, level, Z_DEFLATED, 15, 8, strategy);
    std::vector<uint8_t> out(deflateBound(&zs, uLong(in.size())) + in.size() / 8 + 1024);
    zs.next_out = out.data();
    zs.avail_out = uInt(out.size());
    size_t at = 0;
    while (at < in.size()) {
        const size_t k = flushEvery ? std::min(flushEvery, in.size() - at) : in.size() - at;
        zs.next_in = const_cast<Bytef*>(in.data() + at);
        zs.avail_in = uInt(k);
        at += k;
        deflate(&zs, at == in.size() ? Z_FINISH : flushEvery ? flush : Z_NO_FLUSH);
    }
    out.resize(zs.total_out);
    deflateEnd(&zs);
    return out;
}

std::vector<uint8_t> serial(const std::vector<uint8_t>& z) {
    std::vector<uint8_t> out;
    flateChunks(z.data(), z.size(), 4096, [&](const uint8_t* b, size_t n) {
        out.insert(out.end(), b, b + n);
        return true;
    });
    return out;
}

bool parallelMatches(const std::vector<uint8_t>& z, size_t chunk, int threads) {
    std::vector<uint8_t> out;
    if (!flateParallel(z.data(), z.size(), [&](std::vector<uint8_t>&& b) {
            out.insert(out.end(), b.begin(), b.end());
            return true;
        }, chunk, threads))
        return false;
    return out == serial(z);
}

// Data that compresses in several ways: noise, runs, repeats near and 32 KB away.
std::vector<uint8_t> mixed(size_t n, uint32_t seed) {
    std::vector<uint8_t> v;
    v.reserve(n);
    uint32_t r = seed;
    auto rnd = [&] { r = r * 1664525u + 1013904223u; return r >> 8; };
    while (v.size() < n) {
        switch (rnd() % 5) {
            case 0: for (int i = 0, k = int(rnd() % 3000); i < k; ++i) v.push_back(uint8_t(rnd())); break;
            case 1: v.insert(v.end(), rnd() % 2000, uint8_t(rnd())); break;
            case 2: for (int i = 0, k = int(rnd() % 4000); i < k; ++i) v.push_back(uint8_t(64 + rnd() % 8)); break;
            default: {
                if (v.size() < 10) break;
                const size_t back = 1 + rnd() % std::min<size_t>(v.size(), 32768), len = 3 + rnd() % 5000;
                for (size_t i = 0; i < len; ++i) v.push_back(v[v.size() - back]);
            }
        }
    }
    v.resize(n);
    return v;
}
}  // namespace

TEST_CASE("filters: parallel inflate gives the serial output") {
    const auto src = mixed(1 << 20, 7);
    struct Way { int level, strategy; size_t every; int flush; };
    const Way ways[] = {
        {1, Z_DEFAULT_STRATEGY, 0, 0}, {6, Z_DEFAULT_STRATEGY, 0, 0}, {9, Z_FILTERED, 0, 0},
        {6, Z_HUFFMAN_ONLY, 0, 0},     {6, Z_RLE, 0, 0},              {6, Z_FIXED, 0, 0},
        {0, Z_DEFAULT_STRATEGY, 0, 0}, {1, Z_DEFAULT_STRATEGY, 100000, Z_SYNC_FLUSH},
        {6, Z_DEFAULT_STRATEGY, 77777, Z_FULL_FLUSH},
    };
    int bad = 0, cases = 0;
    for (const Way& w : ways) {
        const auto z = deflateWith(src, w.level, w.strategy, w.every, w.flush);
        for (size_t chunk : {size_t(1000), size_t(40000)})
            for (int threads : {1, 3}) {
                ++cases;
                bad += !parallelMatches(z, chunk, threads);
            }
    }
    CHECK(cases == 36);
    CHECK(bad == 0);
}

TEST_CASE("filters: parallel inflate of truncated and damaged streams stops where the serial one does") {
    const auto src = mixed(1 << 20, 11);
    const auto z = deflateWith(src, 6, Z_DEFAULT_STRATEGY, 0, 0);
    int bad = 0;
    for (size_t cut : {size_t(3), z.size() / 3, z.size() / 2 + 1, z.size() - 5}) {
        const std::vector<uint8_t> t(z.begin(), z.begin() + ptrdiff_t(cut));
        bad += !parallelMatches(t, 4096, 4);
    }
    CHECK(z.size() > 64);
    uint32_t r = 5;
    for (int k = 0; k < 24; ++k) {
        auto d = z;
        r = r * 1664525u + 1013904223u;
        const size_t at = 2 + (r >> 8) % (d.size() - 2);
        if (at < d.size()) d[at] ^= uint8_t(1 + (r & 0x7f));  // always true; tells GCC the write is in bounds
        bad += !parallelMatches(d, 4096, 4);
    }
    CHECK(bad == 0);
    // Data after the final block is not part of the stream, even when it would decode: here a stored block
    // in place of the checksum, after a final block that spans many chunks.
    {
        auto t = deflateWith(mixed(300000, 3), 0, Z_DEFAULT_STRATEGY, 0, 0);
        t.resize(t.size() - 4);
        t.insert(t.end(), {0x01, 0x03, 0x00, 0xfc, 0xff, 'a', 'b', 'c'});
        CHECK(serial(t).size() == 300000);
        CHECK(parallelMatches(t, 4096, 3));
    }
    // Not worth it on its own for small streams, nor for data that is not zlib-wrapped.
    CHECK(!flateParallel(z.data(), z.size(), [](std::vector<uint8_t>&&) { return true; }));
    const std::vector<uint8_t> raw(z.begin() + 2, z.end());
    CHECK(!flateParallel(raw.data(), raw.size(), [](std::vector<uint8_t>&&) { return true; }, 4096, 4));
}
