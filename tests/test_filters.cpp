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
