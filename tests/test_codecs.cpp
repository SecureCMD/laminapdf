// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <cstring>
#include <string>
#include <vector>

#include "check.h"
#include "codec/ccitt.h"
#include "codec/jbig2.h"
#include "image/jpx.h"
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
