// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "check.h"
#include "pdf_builder.h"
#include "cpu/cpu.h"
#include "syntax/filters.h"
#include "syntax/inflate_copy.h"

using namespace leyenda;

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

// Brotli vectors made with the reference encoder (quality 11).
const uint8_t kBrotliPage[] = {
        0xa1, 0x68, 0x03, 0x80, 0xe3, 0x4c, 0xb0, 0x63, 0x21, 0xe6, 0x27, 0x50, 0x40, 0x7e, 0xd9, 0x08, 0x95, 0x9e,
        0x31, 0x35, 0x66, 0x0d, 0x02, 0x53, 0xa2, 0xb0, 0x61, 0x62, 0x66, 0xe4, 0xe4, 0x59, 0x99, 0x02, 0x38, 0xe4,
        0xf8, 0xc0, 0x90, 0xb4, 0xa5, 0x9a, 0x43, 0x05, 0x40, 0x13, 0x5c, 0x84, 0x74, 0xb9, 0x00, 0x23, 0x26, 0xe6,
        0xbb, 0x40, 0x53, 0xa4, 0xe6, 0x1b, 0x6c, 0xea, 0x01};  // two filled rectangles, 110 bytes
const uint8_t kBrotliLarge[] = {
        0x55, 0xdf, 0x93, 0x84, 0xdf, 0x91, 0x60, 0xc7, 0x8e, 0x6c, 0xce, 0x24, 0x6f, 0x4a, 0x18, 0x22, 0x28, 0x1d,
        0x1c, 0x92, 0x06, 0xb8, 0xd7, 0x2b, 0x10, 0x23, 0xaa, 0xea, 0xa2, 0xf0, 0x8b, 0xa9, 0xc4, 0xc6, 0x25, 0xc4,
        0x07, 0xc5, 0x2f, 0x05, 0x12, 0xfa, 0x05, 0x80, 0xba, 0x00, 0x88, 0x58, 0xb4, 0xb1, 0xae, 0x1f, 0x81, 0xc4,
        0xa2, 0x8d, 0x75, 0xfd, 0x04, 0x24, 0x16, 0x6d, 0xac, 0xeb, 0x67, 0x20, 0xb1, 0x68, 0x63, 0x5d, 0xbf, 0x00,
        0x89, 0x45, 0x1b, 0xeb, 0xfa, 0x35, 0x90, 0x58, 0xb4, 0xb1, 0xae, 0xdf, 0x00, 0x89, 0x45, 0x1b, 0xeb, 0xfa,
        0x2d, 0x90, 0x58, 0xb4, 0xb1, 0xae, 0xdf, 0x01, 0x89, 0x45, 0x1b, 0xeb, 0xfa, 0x3d, 0x90, 0x58, 0xb4, 0xb1,
        0xee, 0xfe, 0x11, 0x40, 0x62, 0xd1, 0xc6, 0xba, 0x7e, 0x04, 0x12, 0x8b, 0x36, 0xd6, 0xf5, 0x13, 0x90, 0x58,
        0xb4, 0xb1, 0xae, 0x9f, 0x81, 0xc4, 0xa2, 0x8d, 0x75, 0xfd, 0x02, 0x24, 0x16, 0x6d, 0xac, 0xeb, 0xd7, 0x40,
        0x62, 0xd1, 0xc6, 0xba, 0x7e, 0x03, 0x24, 0x16, 0x6d, 0xac, 0xeb, 0xb7, 0x40, 0x62, 0xd1, 0xc6, 0xba, 0x7e,
        0x07, 0x24, 0x16, 0x6d, 0xac, 0xeb, 0xf7, 0x40, 0x62, 0xd1, 0xc6, 0xba, 0xfb, 0x27, 0x00, 0x89, 0x45, 0x1b,
        0xeb, 0xfa, 0x11, 0x48, 0x2c, 0xda, 0x58, 0xd7, 0x4f, 0x40, 0x62, 0xd1, 0xc6, 0xba, 0x7e, 0x06, 0x12, 0x8b,
        0x36, 0xd6, 0xf5, 0x0b, 0x90, 0x58, 0xb4, 0xb1, 0xae, 0x5f, 0x03, 0x89, 0x45, 0x1b, 0xeb, 0xfa, 0x0d, 0x90,
        0x58, 0xb4, 0xb1, 0xae, 0xdf, 0x02, 0x89, 0x45, 0x1b, 0xeb, 0xfa, 0x1d, 0x90, 0x58, 0xb4, 0xb1, 0xae, 0xdf,
        0x03, 0x89, 0x45, 0x1b, 0xeb, 0xee, 0x9f, 0x01, 0x24, 0x16, 0x6d, 0xac, 0xeb, 0x47, 0x20, 0xb1, 0x68, 0x63,
        0x5d, 0x3f, 0x01, 0x89, 0x45, 0x1b, 0xeb, 0xfa, 0x19, 0x48, 0x2c, 0xda, 0x58, 0xd7, 0x2f, 0x40, 0x62, 0xd1,
        0xc6, 0xba, 0x7e, 0x0d, 0x24, 0x16, 0x6d, 0xac, 0xeb, 0x37, 0x40, 0x62, 0xd1, 0xc6, 0xba, 0x7e, 0x0b, 0x24,
        0x16, 0x6d, 0xac, 0xeb, 0x77, 0x40, 0x62, 0xd1, 0xc6, 0xba, 0x7e, 0x0f, 0x24, 0x16, 0x6d, 0xac, 0xbb, 0x7f,
        0x01, 0x90, 0x58, 0xb4, 0xb1, 0xae, 0x1f, 0x81, 0xc4, 0xa2, 0x8d, 0x75, 0xfd, 0x04, 0x24, 0x16, 0x6d, 0xac,
        0xeb, 0x67, 0x20, 0xb1, 0x68, 0x63, 0x5d, 0xbf, 0x00, 0x89, 0x45, 0x1b, 0xeb, 0xfa, 0x35, 0x90, 0x58, 0xb4,
        0xb1, 0xae, 0xdf, 0x00, 0x89, 0x45, 0x1b, 0xeb, 0xfa, 0x2d, 0x90, 0x58, 0xb4, 0xb1, 0xae, 0xdf, 0x01, 0x89,
        0x45, 0x1b, 0xeb, 0xfa, 0x3d, 0x90, 0x58, 0xb4, 0xb1, 0xee, 0xfe, 0x35, 0x80, 0xc4, 0xa2, 0x8d, 0x75, 0xfd,
        0x08, 0x24, 0x16, 0x6d, 0xac, 0xeb, 0x27, 0x20, 0xb1, 0x68, 0x63, 0x5d, 0x3f, 0x03, 0x89, 0x45, 0x1b, 0xeb,
        0xfa, 0x05, 0x48, 0x2c, 0xda, 0x58, 0xd7, 0xaf, 0x81, 0xc4, 0xa2, 0x8d, 0x75, 0xfd, 0x06, 0x48, 0x2c, 0xda,
        0x58, 0xd7, 0x6f, 0x81, 0xc4, 0xa2, 0x8d, 0x75, 0xfd, 0x0e, 0x48, 0x2c, 0xda, 0x58, 0xd7, 0xef, 0x81, 0xc4,
        0xa2, 0x8d, 0x75, 0xf7, 0x6f, 0x00, 0x24, 0x16, 0x6d, 0xac, 0xeb, 0x47, 0x20, 0xb1, 0x68, 0x63, 0x5d, 0x3f,
        0x01, 0x89, 0x45, 0x1b, 0xeb, 0xfa, 0x19, 0x48, 0x2c, 0xda, 0x58, 0xd7, 0x2f, 0x40, 0x62, 0xd1, 0xc6, 0xba,
        0x7e, 0x0d, 0x24, 0x16, 0x6d, 0xac, 0xeb, 0x37, 0x40, 0x62, 0xd1, 0xc6, 0xba, 0x7e, 0x0b, 0x24, 0x16, 0x6d,
        0xac, 0xeb, 0x77, 0x40, 0x62, 0xd1, 0xc6, 0xba, 0x7e, 0x0f, 0x24, 0x16, 0x6d, 0xac, 0xbb, 0x7f, 0x0b, 0x20,
        0xb1, 0x68, 0x63, 0x5d, 0x3f, 0x02, 0x89, 0x45, 0x1b, 0xeb, 0xfa, 0x09, 0x48, 0x2c, 0xda, 0x58, 0xd7, 0xcf,
        0x40, 0x62, 0xd1, 0xc6, 0xba, 0x7e, 0x01, 0x12, 0x8b, 0x36, 0xd6, 0xf5, 0x6b, 0x20, 0xb1, 0x68, 0x63, 0x5d,
        0xbf, 0x01, 0x12, 0x8b, 0x36, 0xd6, 0xf5, 0x5b, 0x20, 0xb1, 0x68, 0x63, 0x5d, 0xbf, 0x03, 0x12, 0x8b, 0x36,
        0xd6, 0xf5, 0x7b, 0x20, 0xb1, 0x68, 0x63, 0xdd, 0xfd, 0x3b, 0x00, 0x89, 0x45, 0x1b, 0xeb, 0xfa, 0x11, 0x48,
        0x2c, 0xda, 0x58, 0xd7, 0x4f, 0x40, 0x62, 0xd1, 0xc6, 0xba, 0x7e, 0x06, 0x12, 0x8b, 0x36, 0xd6, 0xf5, 0x0b,
        0x90, 0x58, 0xb4, 0xb1, 0xae, 0x5f, 0x03, 0x89, 0x45, 0x1b, 0xeb, 0xfa, 0x0d, 0x90, 0x58, 0xb4, 0xb1, 0xae,
        0xdf, 0x02, 0x89, 0x45, 0x1b, 0xeb, 0xfa, 0x1d, 0x90, 0x58, 0xb4, 0xb1, 0xae, 0xdf, 0x03, 0x89, 0x45, 0x1b,
        0xeb, 0xee, 0xdf, 0x03, 0x48, 0x2c, 0xda, 0x58, 0xd7, 0x8f, 0x40, 0x62, 0xd1, 0xc6, 0xba, 0x7e, 0x02, 0x12,
        0x8b, 0x36, 0xd6, 0xf5, 0x33, 0x90, 0x58, 0xb4, 0xb1, 0xae, 0x5f, 0x80, 0xc4, 0xa2, 0x8d, 0x75, 0xfd, 0x1a,
        0x48, 0x2c, 0xda, 0x58, 0xd7, 0x6f, 0x80, 0xc4, 0xa2, 0x8d, 0x75, 0xfd, 0x16, 0x48, 0x2c, 0xda, 0x58, 0xd7,
        0xef, 0x80, 0xc4, 0xa2, 0x8d, 0x75, 0xfd, 0x1e, 0x48, 0x2c, 0xfa, 0x9b, 0x3f, 0x2a, 0x19, 0xc1, 0x69};  // "%05d PDF " for i % 997, 30000 times: 300000 bytes

TEST_CASE("filters: Brotli, whole and damaged") {
    std::vector<uint8_t> out;
    CHECK(brotliDecode(kBrotliPage, sizeof kBrotliPage, out));
    CHECK_EQ(out.size(), 110u);
    CHECK(std::string(out.begin(), out.begin() + 25) == "1 0 0 rg 10 10 30 30 re f");
    // output hundreds of times the input
    std::vector<uint8_t> large;
    bool damaged = false;
    CHECK(brotliDecode(kBrotliLarge, sizeof kBrotliLarge, large, &damaged));
    CHECK(!damaged);
    CHECK_EQ(large.size(), 300000u);
    std::string expect;
    for (int i = 0; i < 30000; ++i) {
        char b[16];
        std::snprintf(b, sizeof b, "%05d PDF ", i % 997);
        expect += b;
    }
    CHECK(std::string(large.begin(), large.end()) == expect);
    // cut short: what was decoded before the cut, flagged
    std::vector<uint8_t> part;
    damaged = false;
    CHECK(brotliDecode(kBrotliLarge, sizeof kBrotliLarge / 2, part, &damaged));
    CHECK(damaged && !part.empty() && part.size() < large.size());
    CHECK(std::equal(part.begin(), part.end(), large.begin()));
    std::vector<uint8_t> none;
    const uint8_t garbage[] = {0xff, 0xff, 0xff, 0xff};
    damaged = false;
    CHECK(!brotliDecode(garbage, sizeof garbage, none, &damaged));
    CHECK(damaged && none.empty());
    CHECK(!brotliDecode(nullptr, 0, none));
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

TEST_CASE("filters: the length of LZW data is where its end-of-data code is") {
    const uint8_t iso[] = {0x80, 0x0B, 0x60, 0x50, 0x22, 0x0C, 0x0C, 0x85, 0x01};
    CHECK_EQ(lzwStreamLength(iso, sizeof iso), sizeof iso);
    std::string noise;  // enough different bytes to fill the table more than once
    uint32_t x = 12345;
    for (int k = 0; k < 20000; ++k) {
        x = x * 1103515245u + 12345u;
        noise.push_back(char(x >> 24 & 0x3f));
    }
    for (int early : {0, 1})
        for (const std::string& in : {std::string("A"), std::string(5000, 'x'), std::string("ABABABA EI Q"), noise}) {
            const std::string about = std::to_string(in.size()) + " bytes, early change " + std::to_string(early);
            const std::string enc = leyenda::test::lzwEncode(in, early);
            std::vector<uint8_t> out;
            lzwDecode(reinterpret_cast<const uint8_t*>(enc.data()), enc.size(), out, early);
            CHECK_MSG(out == bytes(in), about);
            // Followed by more bytes: the same length.
            const std::string more = enc + " EI Q\n%\xf1 0 0 1 rg";
            bool cut = true;
            CHECK_MSG(lzwStreamLength(reinterpret_cast<const uint8_t*>(more.data()), more.size(), early,
                                      kMaxDecoded, &cut) == enc.size(), about);
            CHECK_MSG(!cut, about);
            // Cut before its end: 0, and cut.
            CHECK_MSG(lzwStreamLength(reinterpret_cast<const uint8_t*>(enc.data()), enc.size() - 1, early,
                                      kMaxDecoded, &cut) == 0, about);
            CHECK_MSG(cut, about);
            // Without an end-of-data code: 0.
            const std::string open = leyenda::test::lzwEncode(in, early, false);
            CHECK_MSG(lzwStreamLength(reinterpret_cast<const uint8_t*>(open.data()), open.size(), early) == 0, about);
            // Decoding past the limit: 0.
            if (in.size() > 100)
                CHECK_MSG(lzwStreamLength(reinterpret_cast<const uint8_t*>(enc.data()), enc.size(), early, 100) == 0,
                          about);
        }
    const uint8_t bad[] = {0xFF, 0xFF, 0xFF};  // a first code that is not a byte: damaged
    bool cut = true;
    CHECK(lzwStreamLength(bad, sizeof bad, 1, kMaxDecoded, &cut) == 0);
    CHECK(!cut);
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
    // A character that is neither a hex digit nor white space ends the data: what follows is not read.
    auto bad = bytes("48\r\n65\t6c\x1a" "6c6f>");
    asciiHexDecode(bad.data(), bad.size(), out);
    CHECK(out == bytes("Hel"));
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
    // TIFF on 16-bit samples (big-endian, carried across the byte), two components, rows apart.
    std::vector<uint8_t> t16 = {0x00, 0xFF, 0x10, 0x00, 0x00, 0x02, 0x01, 0x00,  //
                                0xFF, 0xFF, 0x00, 0x01, 0x00, 0x02, 0xFF, 0xFF};
    applyPredictor(t16, {2, 2, 16, 2});
    CHECK(t16 == (std::vector<uint8_t>{0x00, 0xFF, 0x10, 0x00, 0x01, 0x01, 0x11, 0x00,  //
                                       0xFF, 0xFF, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00}));
    // and on 4-bit samples, modulo 16
    std::vector<uint8_t> t4 = {0x31, 0x2F};
    applyPredictor(t4, {2, 1, 4, 4});
    CHECK(t4 == (std::vector<uint8_t>{0x34, 0x65}));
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
// PNG un-prediction byte by byte, as the specification states it: the reference for the faster code.
std::vector<uint8_t> unpredictReference(const std::vector<uint8_t>& data, size_t rowLen, size_t bpp) {
    std::vector<uint8_t> out, prev(rowLen, 0), cur(rowLen);
    for (size_t i = 0; i < data.size();) {
        const int type = data[i++];
        const size_t k = std::min(rowLen, data.size() - i);
        std::fill(cur.begin(), cur.end(), 0);
        std::copy(data.begin() + std::ptrdiff_t(i), data.begin() + std::ptrdiff_t(i + k), cur.begin());
        i += k;
        for (size_t x = 0; x < rowLen; ++x) {
            const int a = x >= bpp ? cur[x - bpp] : 0, b = prev[x], c = x >= bpp ? prev[x - bpp] : 0;
            const int pa = std::abs(b - c), pb = std::abs(a - c), pc = std::abs(a + b - 2 * c);
            const int pth = (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
            const int add = type == 1 ? a : type == 2 ? b : type == 3 ? (a + b) / 2 : type == 4 ? pth : 0;
            cur[x] = uint8_t(cur[x] + add);
        }
        out.insert(out.end(), cur.begin(), cur.end());
        prev = cur;
        if (k < rowLen) break;
    }
    return out;
}
}  // namespace

TEST_CASE("filters: PNG predictors match the byte-by-byte definition") {
    // Every filter type in turn (and unknown ones), pixels of 1 to 9 bytes, rows that are not whole pixels'
    // worth of bytes, a partial last row; through applyPredictor and flateRows.
    uint32_t seed = 99;
    auto rnd = [&] {
        seed = seed * 1664525u + 1013904223u;
        return uint8_t(seed >> 24);
    };
    const int shapes[][3] = {{1, 8, 37}, {2, 8, 19}, {3, 8, 41}, {4, 8, 23}, {3, 16, 11}, {4, 16, 9},
                             {5, 8, 13}, {9, 8, 7},  {1, 1, 61}, {3, 4, 17}, {1, 2, 3},  {1, 8, 1}};
    for (const auto& sh : shapes) {
        const PredictorParams pp{15, sh[0], sh[1], sh[2]};
        const size_t rowLen = (size_t(sh[0]) * size_t(sh[1]) * size_t(sh[2]) + 7) / 8;
        const size_t bpp = std::max<size_t>(1, (size_t(sh[0]) * size_t(sh[1]) + 7) / 8);
        std::vector<uint8_t> enc;
        for (int r = 0; r < 40; ++r) {
            enc.push_back(uint8_t(r % 7));  // 5 and 6: unknown types, left as they are
            for (size_t i = 0; i < rowLen; ++i) enc.push_back(rnd());
        }
        std::vector<uint8_t> partial = enc;
        partial.resize(partial.size() - rowLen / 2 - 1);
        for (const auto* in : {&enc, &partial}) {
            const std::vector<uint8_t> want = unpredictReference(*in, rowLen, bpp);
            std::vector<uint8_t> got = *in;
            applyPredictor(got, pp);
            CHECK_MSG(got == want, "colors " + std::to_string(sh[0]) + " bpc " + std::to_string(sh[1]));
        }
        const std::vector<uint8_t> z = deflate(enc), want = unpredictReference(enc, rowLen, bpp);
        std::vector<uint8_t> rows;
        flateRows(z.data(), z.size(), rowLen, pp, [&](const uint8_t* row) {
            rows.insert(rows.end(), row, row + rowLen);
            return true;
        });
        CHECK(rows == want);
    }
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

bool parallelMatches(const std::vector<uint8_t>& z, size_t chunk, int threads, bool bytes = true) {
    std::vector<uint8_t> out;
    if (!flateParallel(z.data(), z.size(), [&](FlateBuf&& b) {
            out.insert(out.end(), b.data(), b.data() + b.size());
            return true;
        }, chunk, threads, nullptr, bytes))
        return false;
    return out == serial(z);
}

// Data that compresses in several ways: noise, runs, short periods, repeats near and 32 KB away.
std::vector<uint8_t> mixed(size_t n, uint32_t seed) {
    std::vector<uint8_t> v;
    v.reserve(n);
    uint32_t r = seed;
    auto rnd = [&] { r = r * 1664525u + 1013904223u; return r >> 8; };
    while (v.size() < n) {
        switch (rnd() % 6) {
            case 0: for (int i = 0, k = int(rnd() % 3000); i < k; ++i) v.push_back(uint8_t(rnd())); break;
            case 1: v.insert(v.end(), rnd() % 2000, uint8_t(rnd())); break;
            case 2: for (int i = 0, k = int(rnd() % 4000); i < k; ++i) v.push_back(uint8_t(64 + rnd() % 8)); break;
            case 3:
                for (int m = 0; m < 40; ++m) {  // a few bytes, then copies of them a few bytes back
                    const size_t p = 1 + rnd() % 17, len = 3 + rnd() % 300;
                    for (size_t i = 0; i < p; ++i) v.push_back(uint8_t(rnd()));
                    for (size_t i = 0; i < len; ++i) v.push_back(v[v.size() - p]);
                }
                break;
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

// One zlib stream written as several compressors would write it: each segment with its own level and strategy
// (stored, fixed codes, Huffman only, runs, ordinary), switched with deflateParams in the middle of the stream.
static std::vector<uint8_t> deflateSegments(const std::vector<uint8_t>& in, const std::vector<std::pair<int, int>>& ways,
                                     size_t segment) {
    z_stream zs{};
    deflateInit2(&zs, ways[0].first, Z_DEFLATED, 15, 8, ways[0].second);
    std::vector<uint8_t> out(deflateBound(&zs, uLong(in.size())) * 2 + (1 << 20));
    zs.next_out = out.data();
    zs.avail_out = uInt(out.size());
    size_t at = 0, w = 0;
    while (at < in.size()) {
        if (at) {
            const auto& way = ways[++w % ways.size()];
            deflateParams(&zs, way.first, way.second);
        }
        const size_t k = std::min(segment + (w * 7919) % segment, in.size() - at);
        zs.next_in = const_cast<Bytef*>(in.data() + at);
        zs.avail_in = uInt(k);
        at += k;
        deflate(&zs, at == in.size() ? Z_FINISH : Z_NO_FLUSH);
    }
    out.resize(zs.total_out);
    deflateEnd(&zs);
    return out;
}

TEST_CASE("filters: parallel inflate of a stream mixing every kind of block gives the serial output") {
    const auto src = mixed(6 << 20, 11);
    const std::vector<std::pair<int, int>> ways = {
        {0, Z_DEFAULT_STRATEGY}, {1, Z_DEFAULT_STRATEGY}, {6, Z_FIXED}, {6, Z_HUFFMAN_ONLY},
        {9, Z_RLE},              {0, Z_DEFAULT_STRATEGY}, {4, Z_FILTERED}, {1, Z_FIXED},
    };
    int bad = 0;
    for (size_t segment : {size_t(70000), size_t(300000)}) {
        const auto z = deflateSegments(src, ways, segment);
        for (size_t chunk : {size_t(4096), size_t(65536), size_t(400000)})
            for (int threads : {1, 4}) bad += !parallelMatches(z, chunk, threads);
    }
    CHECK(bad == 0);

    // Stored blocks are places to start from: a stream of nothing else is decoded mostly by the threads (before
    // they were known, zlib decoded every chunk but the first). Some chunks still go to zlib: in noise a guessed
    // dynamic header before the stored one can decode to the chunk's end, and the join then refuses it.
    std::vector<uint8_t> noise(3 << 20);
    uint32_t r = 5;
    for (auto& b : noise) b = uint8_t((r = r * 1664525u + 1013904223u) >> 24);
    const auto stored = deflateWith(noise, 0, Z_DEFAULT_STRATEGY, 0, 0);
    const uint64_t before = g_flateZlibRuns.load();
    CHECK(parallelMatches(stored, 200000, 4));  // several 64 KB stored blocks in each chunk
    const size_t chunks = (stored.size() + 199999) / 200000;
    CHECK_MSG(g_flateZlibRuns.load() - before <= chunks / 4, std::to_string(g_flateZlibRuns.load() - before));
}

TEST_CASE("filters: streams of fixed-code blocks are decoded by our own decoders") {
    // The fixed distance code has 32 codes of 5 bits, 30 and 31 invalid: built from 30 lengths it is incomplete,
    // which the table builder refuses, and every match failed. The serial decoder then handed the rest of the
    // stream to zlib, and the parallel one every chunk of such blocks.
    const auto src = mixed(2 << 20, 13);
    const auto z = deflateWith(src, 6, Z_FIXED, 0, 0);
    std::vector<uint8_t> out;
    bool finished = false;
    const size_t got = inflateSerial(z.data(), z.size(), 2, size_t(1) << 16, [&](const uint8_t* b, size_t n) {
        out.insert(out.end(), b, b + n);
        return true;
    }, nullptr, finished);
    CHECK(finished);
    CHECK(got == src.size() && out == src);
    const uint64_t before = g_flateZlibRuns.load();
    CHECK(parallelMatches(z, 100000, 4));
    CHECK_MSG(g_flateZlibRuns.load() - before <= 2, std::to_string(g_flateZlibRuns.load() - before));
}

TEST_CASE("filters: a guessed start that ends in a final block far from the end is not taken") {
    // Data stored as it is, with bytes here and there that read as an empty stored block marked final (header bit
    // 5 set, the type bits after it clear, LEN 0 and NLEN 0xffff). Taken as the start of a chunk, such a guess
    // "decoded" at once to the end of the stream, the join refused it, and the chunk was decoded again from where
    // the one before ends. A final block far before the end of the data is no start: the search goes on to the
    // real one.
    std::vector<uint8_t> data(3 << 20);
    uint32_t r = 9;
    for (auto& b : data) b = uint8_t((r = r * 1664525u + 1013904223u) >> 24);
    const uint8_t fake[] = {0x20, 0x00, 0x00, 0xff, 0xff};
    for (size_t at = 1000; at + sizeof fake < data.size(); at += 5000) memcpy(data.data() + at, fake, sizeof fake);
    const auto z = deflateWith(data, 0, Z_DEFAULT_STRATEGY, 0, 0);
    const uint64_t zlib = g_flateZlibRuns.load(), redone = g_flateRedone.load();
    CHECK(parallelMatches(z, 200000, 4));
    const size_t chunks = (z.size() + 199999) / 200000;
    CHECK_MSG(g_flateRedone.load() - redone <= chunks / 4, std::to_string(g_flateRedone.load() - redone));
    CHECK(g_flateZlibRuns.load() - zlib <= chunks / 4);
}

TEST_CASE("filters: parallel inflate with chunks going on as bytes gives the serial output") {
    // Once the 32 KB behind a block boundary hold nothing from before the chunk, the chunk goes on as plain bytes.
    // On and off, over every kind of block and chunks of several sizes; the bit off decodes no chunk as bytes.
    const auto src = mixed(4 << 20, 17);
    const std::vector<std::pair<int, int>> ways = {
        {1, Z_DEFAULT_STRATEGY}, {6, Z_FIXED}, {0, Z_DEFAULT_STRATEGY}, {6, Z_HUFFMAN_ONLY}, {9, Z_RLE}, {4, Z_FILTERED},
    };
    const auto z = deflateSegments(src, ways, 90000);
    int bad = 0;
    uint64_t before = g_flateByteChunks.load();
    for (size_t chunk : {size_t(40000), size_t(150000), size_t(700000)})
        for (int threads : {1, 4}) bad += !parallelMatches(z, chunk, threads, false);
    CHECK(g_flateByteChunks.load() == before);
    for (size_t chunk : {size_t(40000), size_t(150000), size_t(700000)})
        for (int threads : {1, 4}) bad += !parallelMatches(z, chunk, threads, true);
    CHECK(g_flateByteChunks.load() > before);
    CHECK(bad == 0);

    // Near misses: a 32000-byte block of noise repeated, so that every match reaches back into the chunk before
    // and what lies behind each boundary is never all known (no chunk goes on as bytes); and the same with a
    // single change every 200 KB, after which a chunk's window is its own.
    std::vector<uint8_t> block(32000), rep;
    uint32_t r = 3;
    for (auto& b : block) b = uint8_t((r = r * 1664525u + 1013904223u) >> 24);
    while (rep.size() < (3u << 20)) rep.insert(rep.end(), block.begin(), block.end());
    const auto zr = deflateWith(rep, 6, Z_DEFAULT_STRATEGY, 0, 0);
    before = g_flateByteChunks.load();
    CHECK(parallelMatches(zr, 4000, 4));
    CHECK(g_flateByteChunks.load() == before);
    for (size_t at = 100000; at < rep.size(); at += 200000)
        for (size_t k = 0; k < 40000 && at + k < rep.size(); ++k) rep[at + k] = uint8_t(rep[at + k] * 7 + 1);
    const auto zc = deflateWith(rep, 6, Z_DEFAULT_STRATEGY, 0, 0);
    CHECK(parallelMatches(zc, 4000, 4));
    CHECK(parallelMatches(zc, 4000, 4, false));

    // Chunks whose output nears what their buffer holds (long runs between noise, small chunks): the bytes go in
    // the symbol buffer after the symbols, so the switch is taken only where they fit.
    std::vector<uint8_t> runs;
    while (runs.size() < (6u << 20)) {
        for (int i = 0; i < 40000; ++i) runs.push_back(uint8_t((r = r * 1664525u + 1013904223u) >> 24));
        runs.insert(runs.end(), 300000 + (r >> 8) % 700000, uint8_t(r));
    }
    for (int level : {1, 9}) {
        const auto zz = deflateWith(runs, level, Z_DEFAULT_STRATEGY, 0, 0);
        for (size_t chunk : {size_t(1000), size_t(3000), size_t(20000)}) {
            CHECK(parallelMatches(zz, chunk, 4));
            CHECK(parallelMatches(zz, chunk, 1));
        }
    }
}

TEST_CASE("filters: pieces of parallel inflate stay valid while kept, after it returns too") {
    // A chunk's bytes go to the reader in the decoder's own buffer, which comes back for later chunks only when
    // the reader drops it: pieces kept (all of them, or some while others are dropped at once) hold the output,
    // also once flateParallel has returned; a reader that stops early leaves nothing behind.
    const auto src = mixed(5 << 20, 23);
    const auto z = deflateWith(src, 6, Z_DEFAULT_STRATEGY, 0, 0);
    for (int keepEvery : {1, 3}) {
        std::vector<std::pair<size_t, FlateBuf>> kept;  // where each kept piece starts in the output
        size_t at = 0, k = 0;
        const bool ran = flateParallel(z.data(), z.size(), [&](FlateBuf&& b) {
            const size_t n = b.size();
            if (k++ % size_t(keepEvery) == 0) kept.emplace_back(at, std::move(b));
            at += n;
            return true;
        }, 20000, 4);
        CHECK(ran);
        CHECK(at == src.size());
        CHECK(kept.size() > 8);
        int bad = 0;
        for (const auto& [off, b] : kept)
            bad += off + b.size() > src.size() || memcmp(b.data(), src.data() + off, b.size()) != 0;
        CHECK(bad == 0);
    }
    size_t pieces = 0;
    CHECK(flateParallel(z.data(), z.size(), [&](FlateBuf&&) { return ++pieces < 3; }, 20000, 4));
    CHECK(pieces == 3);
}

TEST_CASE("filters: PNG rows undone on several threads equal the rows undone one by one") {
    uint32_t r = 3;
    auto rnd = [&] { r = r * 1664525u + 1013904223u; return r >> 8; };
    int bad = 0;
    for (size_t bpp : {size_t(1), size_t(3), size_t(4), size_t(5), size_t(8)})
        for (int mix = 0; mix < 3; ++mix) {  // types: all five, only those that need the row above, mostly Paeth
            const size_t rowBytes = 9000 + bpp * 7, unit = rowBytes + 1, count = 400;
            std::vector<uint8_t> rows(unit * count);
            for (size_t k = 0; k < count; ++k) {
                uint8_t* row = rows.data() + k * unit;
                row[0] = uint8_t(mix == 0 ? rnd() % 6 : mix == 1 ? 2 + rnd() % 3 : (rnd() % 10 ? 4 : rnd() % 2));
                for (size_t x = 1; x < unit; ++x) row[x] = uint8_t(rnd());
            }
            std::vector<uint8_t> want = rows, prevA(rowBytes), prevB(rowBytes);
            for (size_t k = 0; k < count; ++k) unpredictPngRow(want.data() + k * unit, prevA.data(), rowBytes, bpp);
            PngRows undo(rowBytes, bpp, 4);
            for (size_t at = 0; at < count;) {  // batches of different sizes, the row above carried between them
                const size_t n = std::min(count - at, size_t(120 + at % 97));
                undo.run(rows.data() + at * unit, n, prevB.data());
                at += n;
            }
            for (size_t k = 0; k < count; ++k)
                bad += memcmp(rows.data() + k * unit + 1, want.data() + k * unit + 1, rowBytes) != 0;
            bad += prevA != prevB;
        }
    CHECK(bad == 0);
}

TEST_CASE("filters: Flate streams decode as zlib decodes them, also damaged") {
    // Pieces and their sizes, from our decoder or from zlib alone.
    auto pieces = [](const std::vector<uint8_t>& z, size_t piece, int ours) {
        g_inflateSerial = ours;
        std::vector<uint8_t> out;
        std::vector<size_t> sizes;
        flateChunks(z.data(), z.size(), piece, [&](const uint8_t* b, size_t n) {
            out.insert(out.end(), b, b + n);
            sizes.push_back(n);
            return true;
        });
        g_inflateSerial = 1;
        return std::make_pair(out, sizes);
    };
    const auto src = mixed(300000, 11);
    uint32_t r = 5;
    auto rnd = [&] { r = r * 1664525u + 1013904223u; return r >> 8; };
    int bad = 0, cases = 0;
    for (int level : {0, 1, 6, 9})
        for (int strategy : {Z_DEFAULT_STRATEGY, Z_HUFFMAN_ONLY, Z_FIXED}) {
            const auto z = deflateWith(src, level, strategy, 50000, Z_SYNC_FLUSH);
            for (int v = 0; v < 8; ++v) {
                auto c = z;
                if (v == 1) c.resize(c.size() - 5);  // no checksum
                if (v == 2) c.resize(2 + rnd() % (c.size() - 2));
                if (v >= 3) c[2 + rnd() % (c.size() - 2)] ^= uint8_t(1u << (rnd() % 8));
                if (v >= 6) c[2 + rnd() % (c.size() - 2)] ^= uint8_t(1u << (rnd() % 8));
                for (size_t piece : {size_t(4096), size_t(65536 + 17), size_t(1) << 20}) {
                    ++cases;
                    bad += pieces(c, piece, 1) != pieces(c, piece, 0);
                }
            }
        }
    // Stopping early: the same first pieces.
    const auto z = deflateWith(src, 6, Z_DEFAULT_STRATEGY, 0, 0);
    std::vector<uint8_t> first[2];
    for (int ours : {0, 1}) {
        g_inflateSerial = ours;
        int n = 0;
        flateChunks(z.data(), z.size(), 10000, [&](const uint8_t* b, size_t k) {
            first[ours].insert(first[ours].end(), b, b + k);
            return ++n < 3;
        });
    }
    g_inflateSerial = 1;
    CHECK(cases == 288);
    CHECK(bad == 0);
    CHECK(first[0].size() == 30000 && first[0] == first[1]);
}

TEST_CASE("filters: every build of the match copy gives the portable output") {
    using namespace leyenda::flatecopy;
    int levels = 0;
    for (cpu::Level l : {cpu::kNeon, cpu::kSse41, cpu::kAvx2, cpu::kAvx512}) {
        const CopyFn f = copyKernel(l);
        if (!f || !cpu::supports(l)) continue;
        ++levels;
        for (size_t d = 1; d <= 40; ++d)
            for (size_t len = 3; len <= 258; ++len) {
                // 64 symbols before the copy, the copy, and 16 symbols of slack.
                std::vector<uint16_t> a(64 + 258 + 16), b;
                for (size_t i = 0; i < 64; ++i) a[i] = uint16_t(i * 7919 % 65536);
                b = a;
                f(a.data() + 64, d, len);
                portableCopy()(b.data() + 64, d, len);
                CHECK(std::equal(a.begin(), a.begin() + 64 + long(len), b.begin()));
            }
    }
    std::printf("  match copy: %d levels besides the portable one\n", levels);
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
    CHECK(!flateParallel(z.data(), z.size(), [](FlateBuf&&) { return true; }));
    const std::vector<uint8_t> raw(z.begin() + 2, z.end());
    CHECK(!flateParallel(raw.data(), raw.size(), [](FlateBuf&&) { return true; }, 4096, 4));
}

TEST_CASE("filters: decoded output stops at the limit") {
    // Flate: a megabyte of zeros, kept to 5000 bytes.
    const std::string zeros(1 << 20, '\0');
    uLongf zn = compressBound(uLong(zeros.size()));
    std::vector<uint8_t> z(zn);
    CHECK(compress(z.data(), &zn, reinterpret_cast<const Bytef*>(zeros.data()), uLong(zeros.size())) == Z_OK);
    z.resize(zn);
    std::vector<uint8_t> out;
    bool damaged = false;
    CHECK(flateDecode(z.data(), z.size(), out, &damaged, 5000));
    CHECK_EQ(out.size(), 5000u);
    CHECK(damaged);
    out.clear();
    damaged = false;
    CHECK(flateDecode(z.data(), z.size(), out, &damaged));
    CHECK_EQ(out.size(), zeros.size());
    CHECK(!damaged);
    // Brotli
    out.clear();
    damaged = false;
    CHECK(brotliDecode(kBrotliLarge, sizeof kBrotliLarge, out, &damaged, 1000));
    CHECK_EQ(out.size(), 1000u);
    CHECK(damaged);
    CHECK(std::string(out.begin(), out.begin() + 10) == "00000 PDF ");
    // RunLength: 128 copies at a time
    std::vector<uint8_t> rl;
    for (int i = 0; i < 1000; ++i) rl.insert(rl.end(), {129, 'a'});
    out.clear();
    runLengthDecode(rl.data(), rl.size(), out, 300);
    CHECK_EQ(out.size(), 300u);
    // LZW: a run of one byte grows a code per step
    const uint8_t lzwRun[] = {0x80, 0x0b, 0x60, 0x50, 0x22, 0x0c, 0x0c, 0x85, 0x01};  // "-----A---B", EOD
    out.clear();
    lzwDecode(lzwRun, sizeof lzwRun, out, 1, 4);
    CHECK_EQ(out.size(), 4u);
    CHECK(std::string(out.begin(), out.end()) == "----");
}

TEST_CASE("filters: empty input decodes to nothing") {
    // An empty buffer's data() may be null: no decoder may do arithmetic on it (undefined behaviour).
    const std::vector<uint8_t> none;
    std::vector<uint8_t> out;
    bool damaged = false;
    CHECK(!flateDecode(none.data(), none.size(), out, &damaged));
    CHECK(out.empty());
    CHECK(!brotliDecode(none.data(), none.size(), out, &damaged));
    CHECK(out.empty());
    CHECK_EQ(flateRows(none.data(), none.size(), 8, PredictorParams{}, [](const uint8_t*) { return true; }), 0u);
}
