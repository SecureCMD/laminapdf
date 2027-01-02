// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// End-to-end rendering: synthetic pages through the interpreter, the display list and the CPU rasterizer.
#include <chrono>
#include <algorithm>
#include <atomic>
#include <functional>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numbers>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <jpeglib.h>
#include <turbojpeg.h>
#include <lcms2.h>

#include "check.h"
#include "fastpath/fast_reduce.h"
#include "color/color.h"
#include "cpu/thread_limit.h"
#include "content/interpreter.h"
#include "displaylist/display_list.h"
#include "fastpath/fast_paths.h"
#include "font/font.h"
#include "image/image.h"
#include "cmyk_profile.h"
#include "pdf_builder.h"
#include "cpu/big_stack.h"
#include "cpu/cpu.h"
#include "fastpath/fast_clip_rings.h"
#include "raster/raster.h"
#include "raster/rkernels.h"
#include "raster/separations.h"
#include "syntax/document.h"


namespace leyenda {
extern int g_parLexMode;
extern int g_parInterpMode;
extern uint32_t g_parInterpOps;
}  // namespace leyenda

using namespace leyenda;
using leyenda::test::PdfBuilder;
using leyenda::test::streamObj;
using leyenda::test::zlibCompress;

namespace {

class OwnedBytes final : public ByteSource {
public:
    explicit OwnedBytes(std::string s) : s_(std::move(s)) {}
    const uint8_t* data() const override { return reinterpret_cast<const uint8_t*>(s_.data()); }
    size_t size() const override { return s_.size(); }

private:
    std::string s_;
};

// One page of 100 x 100 units with the given content stream and extra resources / page entries.
std::string onePage(const std::string& content, const std::string& resources = "",
                    const std::string& pageExtra = "", const std::vector<std::string>& extraObjects = {}) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << " + resources +
          " >> " + pageExtra + " >>");
    b.add(streamObj("", content));
    for (const auto& o : extraObjects) b.add(o);  // numbered from 5
    return b.build();
}

struct Rendered {
    int w = 0, h = 0;
    std::vector<uint32_t> px;
    RasterStats st;
    PageDL pd;
    bool ok = false;
    // Device pixel at (x, y), y down; returns 0 outside.
    uint32_t at(int x, int y) const { return x >= 0 && y >= 0 && x < w && y < h ? px[size_t(y) * w + x] : 0; }
};

struct RenderSetup {
    int width = 100;
    bool compact = true;
    bool thinFull = true;
    bool thinDensity = false;
    bool sharedEdges = true;
    bool pointGroups = true;
    int threads = 2;
    bool simd = true;
    bool exactOverlaps = false;
    ColorOptions color;
    ImageStore* images = nullptr;  // shared across renders (default: a fresh one); one store per document,
    Document* doc = nullptr;       // so a shared store comes with the document (and colours) it was made for
    ColorStore* colorStore = nullptr;
    bool compactLive = false;      // compact while interpreting, in batches of compactBatch coordinates
    size_t compactBatch = 64;
    double zoom = 1;               // device = fitted page scaled by this about the top-left corner
    bool index = true;             // through a page index
    bool instanceForms = true;
    int bandH = 0;                 // 0: the default
    size_t imageBoxBytes = 0;      // budget of images reduced for the whole page (0: the default)
    size_t pointBytes = 0;         // budget of point-sampled group textures (0: the default)
    bool strictJpx = false;
    std::shared_ptr<SystemFontSource> systemFonts;  // installed fonts, null none
    GlyphPhase glyphPhase = GlyphPhase::kExact;
    GlyphCache* glyphCache = nullptr;
    size_t page = 0;               // the page drawn
    uint32_t fastPaths = kFastAll; // FastPath bits for interpreter and raster
    uint32_t strict = 0;           // InterpOptions::strict
    bool defaultColorSpaces = InterpOptions{}.defaultColorSpaces;
    uint32_t paper = 0xffffffffu;  // the backdrop, painted before drawing
    bool bandPaper = false;        // paper painted by the bands as they draw (RasterOptions::background), over junk
    const std::atomic<bool>* cancel = nullptr;
};

Rendered render(const std::string& pdf, const RenderSetup& rs = {}) {
    Rendered r;
    std::string err;
    std::unique_ptr<Document> ownDoc;
    if (!rs.doc) ownDoc = Document::open(std::make_unique<OwnedBytes>(pdf), err, "");
    Document* doc = rs.doc ? rs.doc : ownDoc.get();
    if (!doc || doc->pageCount() <= rs.page) return r;
    FontStore fonts(LEYENDA_TEST_FONT_DIR);
    fonts.setSystemFonts(rs.systemFonts);
    ColorStore ownColor(*doc, rs.color);
    ColorStore& color = rs.colorStore ? *rs.colorStore : ownColor;
    ImageStore ownImages;
    ImageStore& images = rs.images ? *rs.images : ownImages;
    images.color = &color;
    InterpOptions io;
    io.fonts = &fonts;
    io.images = &images;
    io.compact = rs.compactLive;
    io.compactBatchPts = rs.compactBatch;
    io.color = &color;
    io.instanceForms = rs.instanceForms;
    io.fastPaths = rs.fastPaths;
    io.strict = rs.strict;
    io.defaultColorSpaces = rs.defaultColorSpaces;
    const Page pg = doc->page(rs.page);
    interpretPage(*doc, pg, r.pd, io);
    if (rs.compact) compactDL(r.pd);
    Viewport vp = fitViewport(r.pd, pg.rotate, rs.width, 0);
    vp.m = vp.m.mul(Mat{rs.zoom, 0, 0, rs.zoom, 0, 0});
    r.w = vp.w;
    r.h = vp.h;
    r.px.assign(size_t(vp.w) * vp.h, rs.bandPaper ? 0x5a3c1e77u : rs.paper);
    RasterOptions ro;
    if (rs.bandPaper) ro.background = rs.paper;
    ro.cancel = rs.cancel;
    ro.threads = rs.threads;
    ro.thinFull = rs.thinFull;
    ro.thinDensity = rs.thinDensity;
    ro.strictJpx = rs.strictJpx;
    ro.sharedEdges = rs.sharedEdges;
    ro.pointGroups = rs.pointGroups;
    ro.simd = rs.simd;
    ro.exactOverlaps = rs.exactOverlaps;
    ro.fastPaths = rs.fastPaths;
    ro.glyphPhase = rs.glyphPhase;
    ro.glyphCache = rs.glyphCache;
    if (rs.bandH > 0) ro.bandH = rs.bandH;
    ro.pointBytes = rs.pointBytes;
    ro.imageBoxBytes = rs.imageBoxBytes;
    PageIndex ix;
    buildIndex(r.pd, ix);
    rasterize(r.pd, vp, r.px.data(), ro, &r.st, rs.index ? &ix : nullptr);
    r.ok = true;
    return r;
}

int R(uint32_t p) { return int(p & 255); }
int G(uint32_t p) { return int((p >> 8) & 255); }
int B(uint32_t p) { return int((p >> 16) & 255); }
bool near(uint32_t p, int r, int g, int b, int tol = 3) {
    return std::abs(R(p) - r) <= tol && std::abs(G(p) - g) <= tol && std::abs(B(p) - b) <= tol;
}

}  // namespace

TEST_CASE("render: filled rectangle") {
    Rendered r = render(onePage("1 0 0 rg 10 10 30 30 re f"));
    CHECK(r.ok);
    CHECK_EQ(r.w, 100);
    CHECK_EQ(r.h, 100);
    CHECK(near(r.at(25, 75), 255, 0, 0));  // page y 25 -> device row 75
    CHECK(near(r.at(80, 20), 255, 255, 255));
    CHECK(near(r.at(25, 25), 255, 255, 255));
    // Pixel-aligned edges are exact: no bleed outside, full coverage inside.
    CHECK(near(r.at(9, 75), 255, 255, 255, 0));
    CHECK(near(r.at(10, 75), 255, 0, 0, 0));
    CHECK(near(r.at(39, 75), 255, 0, 0, 0));
    CHECK(near(r.at(40, 75), 255, 255, 255, 0));
}

TEST_CASE("render: long runs of white space in large contents") {
    // Contents large enough to be read in pieces, mostly white space, with an operation split across it.
    std::string block, ws;
    uint32_t x = 12345;
    const char kWs[] = {'\0', '\t', '\n', '\f', '\r', ' '};
    for (size_t i = 0; i < (size_t(1) << 20); ++i) {
        x = x * 1103515245u + 12345u;
        block += kWs[(x >> 16) % 6];
    }
    for (int i = 0; i < 22; ++i) ws += block;  // repeats beyond the compressor's window
    const std::string content = "1 0 0 rg 10 10" + ws + "30 30 re" + ws.substr(0, size_t(3) << 20) + "f";
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R >>");
    b.add(streamObj("/Filter /FlateDecode", zlibCompress(content)));
    const std::string pdf = b.build();
    CHECK(pdf.size() > (size_t(8) << 20));  // read in pieces on every system
    Rendered r = render(pdf);
    CHECK(r.ok);
    CHECK(near(r.at(25, 75), 255, 0, 0));
    CHECK(near(r.at(80, 20), 255, 255, 255));
}

namespace {
// A page using a Type 3 font (object 5) whose glyphs a, b, c are the content streams given (objects 6, 7, 8).
std::string type3Page(const std::string& content, const std::string& ga, const std::string& gb = "1000 0 d0",
                      const std::string& gc = "1000 0 d0", const std::string& fontExtra = "") {
    return onePage(content, "/Font << /F1 5 0 R >>", "",
                   {"<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] /FontMatrix [0.001 0 0 0.001 0 0] "
                    "/CharProcs << /a 6 0 R /b 7 0 R /c 8 0 R >> /Encoding << /Differences [97 /a /b /c] >> "
                    "/FirstChar 97 /LastChar 99 /Widths [1000 500 1000] " + fontExtra + " >>",
                    streamObj("", ga), streamObj("", gb), streamObj("", gc)});
}
}  // namespace

TEST_CASE("render: Type 3 glyphs") {
    // d1: the glyph takes the text colour; its own colour operators are ignored.
    Rendered r = render(type3Page("0 0 1 rg BT /F1 40 Tf 10 10 Td (a) Tj ET", "1000 0 0 0 1000 1000 d1 1 0 0 rg 0 0 1000 1000 re f"));
    CHECK(r.ok);
    CHECK(near(r.at(30, 70), 0, 0, 255));
    CHECK(near(r.at(60, 70), 255, 255, 255));  // one glyph 40 wide from x 10
    // d0: the glyph's own colours.
    r = render(type3Page("0 0 1 rg BT /F1 40 Tf 10 10 Td (a) Tj ET", "1000 0 d0 1 0 0 rg 0 0 1000 1000 re f"));
    CHECK(near(r.at(30, 70), 255, 0, 0));
    // Advances from Widths, character and word spacing; the same glyph drawn twice in two colours.
    r = render(type3Page("BT /F1 20 Tf 10 10 Td 1 0 0 rg (ab) Tj 0 1 0 rg (a) Tj ET",
                         "1000 0 0 0 1000 1000 d1 0 0 1000 1000 re f", "500 0 0 0 500 500 d1 0 0 500 500 re f"));
    CHECK(near(r.at(20, 80), 255, 0, 0));    // a at 10-30
    CHECK(near(r.at(35, 85), 255, 0, 0));    // b at 30-40, 10 high
    CHECK(near(r.at(35, 75), 255, 255, 255));
    CHECK(near(r.at(50, 80), 0, 255, 0));    // the second a at 40-60
    RenderSetup flat;  // glyphs drawn in place
    flat.instanceForms = false;
    r = render(type3Page("BT /F1 20 Tf 10 10 Td 1 0 0 rg (ab) Tj 0 1 0 rg (a) Tj ET",
                         "1000 0 0 0 1000 1000 d1 0 0 1000 1000 re f", "500 0 0 0 500 500 d1 0 0 500 500 re f"), flat);
    CHECK(near(r.at(20, 80), 255, 0, 0));
    CHECK(near(r.at(35, 75), 255, 255, 255));
    CHECK(near(r.at(50, 80), 0, 255, 0));
    // A glyph that shows text in another glyph of its own font, and one that shows itself: drawn once, no loop.
    r = render(type3Page("0 g BT /F1 40 Tf 10 10 Td (c) Tj ET", "1000 0 0 0 1000 1000 d1 0 0 500 500 re f", "1000 0 d0",
                         "1000 0 d0 BT /F1 1000 Tf 0 0 Td (ac) Tj ET", "/Resources << /Font << /F1 5 0 R >> >>"));
    CHECK(r.ok);
    CHECK(near(r.at(15, 85), 0, 0, 0));
    // Text render mode 3: nothing drawn.
    r = render(type3Page("3 Tr BT /F1 40 Tf 10 10 Td (a) Tj ET", "1000 0 0 0 1000 1000 d1 0 0 1000 1000 re f"));
    CHECK(near(r.at(30, 70), 255, 255, 255));
}

TEST_CASE("render: half-covered pixel is blended") {
    Rendered r = render(onePage("0 g 10.5 10 20 20 re f"));
    const uint32_t p = r.at(10, 80);
    CHECK(R(p) > 100 && R(p) < 155);
    CHECK(near(r.at(20, 80), 0, 0, 0, 0));
}

TEST_CASE("render: shapes meeting edge to edge leave no seam") {
    RenderSetup plain;
    plain.sharedEdges = false;
    // Two rectangles sharing the edge x = 10.5: the pixel column they share is covered half by each.
    const std::string side = onePage("0 g 0 0 10.5 100 re f 10.5 0 89.5 100 re f");
    Rendered a = render(side), b = render(side, plain);
    CHECK(near(a.at(10, 50), 0, 0, 0, 1));
    CHECK(R(b.at(10, 50)) > 40);  // each blended on its own: a quarter of the white shows
    // The same along a horizontal edge, y = 40.5 in page units (row 59 from the top).
    const std::string flat = onePage("0 g 0 0 100 40.5 re f 0 40.5 100 59.5 re f");
    Rendered h = render(flat), hp = render(flat, plain);
    CHECK(near(h.at(50, 59), 0, 0, 0, 1));
    CHECK(R(hp.at(50, 59)) > 40);
    // A square cut along its diagonal into two triangles.
    const std::string diag = onePage("0 0 1 rg 20 20 m 80 20 l 20 80 l f 80 20 m 80 80 l 20 80 l f");
    Rendered c = render(diag), e = render(diag, plain);
    int worstShared = 255, worstPlain = 255;
    for (int y = 25; y < 75; ++y)
        for (int x = 25; x < 75; ++x) {
            worstShared = std::min(worstShared, 255 - R(c.at(x, y)));
            worstPlain = std::min(worstPlain, 255 - R(e.at(x, y)));
        }
    CHECK(worstShared >= 252);  // solid blue all along the diagonal
    CHECK(worstPlain < 230);
    // Translucent ones: the shared column takes the same alpha as the rest.
    const std::string res = "/ExtGState << /GS0 << /ca 0.5 >> >>";
    Rendered t = render(onePage("/GS0 gs 0 g 0 0 10.5 100 re f 10.5 0 89.5 100 re f", res));
    CHECK(near(t.at(10, 50), R(t.at(40, 50)), R(t.at(40, 50)), R(t.at(40, 50)), 2));
}

TEST_CASE("render: a form drawn again just as before is drawn once, not under a soft mask") {
    auto instances = [](const Rendered& r) {
        int k = 0;
        for (const DL& d : r.pd.dls)
            for (const Cmd& c : d.cmds) k += c.op == Op::Instance;
        return k;
    };
    // Six levels of forms, each drawing the next ten times, down to a triangle: one instance per level, and the
    // page's own.
    std::vector<std::string> objs;
    for (int i = 0; i < 6; ++i) {
        const std::string next = std::to_string(6 + i);
        objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /XObject << /A " + next +
                                     " 0 R >> >>",
                                 "/A Do /A Do /A Do /A Do /A Do /A Do /A Do /A Do /A Do /A Do"));
    }
    objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", "0 0 0.6 rg 10.3 20.7 m 90.2 30.1 l 50.5 90.9 l h f"));
    Rendered nested = render(onePage("/F Do", "/XObject << /F 5 0 R >>", "", objs));
    CHECK(nested.ok);
    CHECK(instances(nested) == 7);
    CHECK((B(nested.at(50, 50)) > 100 && R(nested.at(50, 50)) < 60));
    // One form drawn twice comes out as drawn once; under a soft mask that lets half through, twice is darker
    // and both are kept.
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << >>",
                                       "0 0 0.6 rg 10.3 20.7 m 90.2 30.1 l 50.5 90.9 l h f");
    const std::string mask = streamObj(
        "/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceGray >>", "0.5 g 0 0 100 100 re f");
    const std::string res = "/XObject << /F 5 0 R >> /ExtGState << /M << /SMask << /S /Luminosity /G 6 0 R >> >> >>";
    Rendered once = render(onePage("/F Do", res, "", {form, mask})), twice = render(onePage("/F Do /F Do", res, "", {form, mask}));
    CHECK(once.ok);
    CHECK(twice.ok);
    CHECK(once.px == twice.px);
    Rendered mOnce = render(onePage("/M gs /F Do", res, "", {form, mask}));
    Rendered mTwice = render(onePage("/M gs /F Do /F Do", res, "", {form, mask}));
    CHECK(instances(mTwice) == 2);
    CHECK(R(mTwice.at(50, 50)) + 20 < R(mOnce.at(50, 50)));
}

TEST_CASE("render: a form drawn again under another dash or line cap draws with the state it inherits") {
    // A line across the page; drawn first solid, 30 units lower, and then with a dash of 10 on, 10 off.
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", "0 50 m 100 50 l S");
    const std::string res = "/XObject << /F 5 0 R >>";
    Rendered r = render(onePage("20 w 1 0 0 RG q 1 0 0 1 0 -30 cm /F Do Q [10 10] 0 d /F Do", res, "", {form}));
    CHECK(r.ok);
    CHECK(near(r.at(15, 80), 255, 0, 0, 2));    // the first, solid, in the gap of the dash
    CHECK(near(r.at(5, 50), 255, 0, 0, 2));     // the second, in a dash
    CHECK(near(r.at(15, 50), 255, 255, 255, 2));  // and in its gap
    // The same line from x = 20 to 80: with a square cap the second reaches 10 units further.
    const std::string shortLine = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", "20 50 m 80 50 l S");
    Rendered c = render(onePage("20 w 0 0 1 RG q 1 0 0 1 0 -30 cm /F Do Q 2 J /F Do", res, "", {shortLine}));
    CHECK(c.ok);
    CHECK(near(c.at(15, 80), 255, 255, 255, 2));  // butt cap: nothing before x = 20
    CHECK(near(c.at(15, 50), 0, 0, 255, 2));      // square cap: up to x = 10
    // A form that shows text with the font it inherits, drawn again after another font size.
    const std::string font = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>";
    const std::string text = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", "BT 10 60 Td (I) Tj ET");
    Rendered t = render(onePage("0 g BT /H 10 Tf ET /F Do BT /H 60 Tf ET q 1 0 0 1 40 -60 cm /F Do Q",
                                res + " /Font << /H 6 0 R >>", "", {text, font}));
    CHECK(t.ok);
    int small = 0, large = 0;
    for (int y = 0; y < 100; ++y)
        for (int x = 0; x < 100; ++x) (x < 40 ? small : large) += R(t.at(x, y)) < 128;
    CHECK(large > 4 * small);  // the second I, six times the size
    CHECK(small > 0);
}

// Forms in `levels` levels, each drawing the next ten times (`draws`), down to `leaf`; every form carries `group`.
std::string tenTimes(int levels, const std::string& group, const std::string& leaf,
                     const std::string& draws = "/A Do /A Do /A Do /A Do /A Do /A Do /A Do /A Do /A Do /A Do",
                     const std::string& page = "0.9 0.8 0.3 rg 0 0 100 100 re f /F Do") {
    const std::string res = "/ExtGState << /M << /BM /Multiply >> /H << /ca .3 /CA .3 >> /S << /SMask << /S /Luminosity /G " +
                            std::to_string(5 + levels) + " 0 R >> >> >>";
    std::vector<std::string> objs;
    for (int i = 0; i + 1 < levels; ++i)
        objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] " + group + " /Resources << /XObject << /A " +
                                     std::to_string(6 + i) + " 0 R >> " + res + " >>",
                                 draws));
    objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] " + group + " /Resources << " + res + " >>", leaf));
    objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceGray >>",
                             "0.6 g 0 0 100 100 re f 0.2 g 0 0 50 100 re f"));
    return onePage(page, "/XObject << /F 5 0 R >> " + res, "", objs);
}

TEST_CASE("render: round caps at the edge of covering the clip's rows come out as with no fast path") {
    // kFastCoverRows takes a corner of the rows beyond a round cap when it lies within hw cos(pi / 2 segs) less a
    // pixel of the end: inside the fan of 'segs' pieces the cap is drawn as. Segments pointing away from the page
    // whose start cap reaches its farthest corner by 2% and 2 px more or less than that, for half widths from 16
    // to 400 px (segs 10 to 32), pages of 40 to 240 px and several band heights: the same pixels either way.
    const std::string under = "0.2 0.3 0.8 rg 10.3 10.3 m 50.5 80.2 l 90.1 20.7 l h f ";
    uint64_t seed = 0x9e3779b97f4a7c15ull;
    auto rnd = [&] {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return double(seed >> 11) / double(1ull << 53);
    };
    int taken = 0, cases = 0;
    for (int i = 0; i < 160; ++i) {
        const int widths[] = {40, 64, 100, 240};
        const int px = widths[i % 4];
        const double s = px / 100.0;  // device px per unit
        const double hwPx = 16 + rnd() * 384;
        const int segs = std::clamp(int(2.5f * std::sqrt(float(hwPx))), 4, 32);
        const double accept = hwPx * std::cos(3.14159265358979 / (2 * segs)) - 1;  // device px
        const double reach = (accept + (2 * rnd() - 1) * (0.02 * hwPx + 2)) / s;      // units
        // the end at t along u from the page's centre, where its farthest corner lies at 'reach'
        const double ang = rnd() * 6.28318530717959, ux = std::cos(ang), uy = std::sin(ang);
        auto farthest = [&](double t) {
            double m = 0;
            for (double cx : {0.0, 100.0})
                for (double cy : {0.0, 100.0}) m = std::max(m, std::hypot(cx - 50 - ux * t, cy - 50 - uy * t));
            return m;
        };
        if (!(reach > farthest(0))) continue;
        double lo = 0, hi = 1e6;
        for (int k = 0; k < 100; ++k) (farthest((lo + hi) / 2) < reach ? lo : hi) = (lo + hi) / 2;
        const double ex = 50 + ux * lo, ey = 50 + uy * lo;
        char seg[200];
        snprintf(seg, sizeof seg, "0.1 0.6 0.9 RG 1 J %.4f w %.4f %.4f m %.4f %.4f l S", 2 * hwPx / s, ex, ey, ex + ux * 30, ey + uy * 30);
        RenderSetup on, off;
        on.width = off.width = px;
        on.bandH = off.bandH = (i % 3) * 7;
        off.fastPaths = kFastAll & ~uint32_t(kFastCoverRows);
        const std::string pdf = onePage(under + seg);
        const Rendered a = render(pdf, on), b = render(pdf, off);
        CHECK_MSG(a.px == b.px, std::string(seg) + " at " + std::to_string(px) + " px");
        taken += a.st.coverRows > 0;
        ++cases;
    }
    CHECK(taken > cases / 8);  // the cap taken often enough to tell
    CHECK(taken < cases);      // and refused too
}

TEST_CASE("render: shapes covering the clip's rows whole come out as with no fast path") {
    // kFastCoverRows: a rectangle or one wide stroke segment (its caps too) holding every pixel of the clip's rows in a band is
    // drawn without its edges. The page is the one the general path draws, in bands of a few rows, with shared
    // edges (samples) and without, over and under shapes whose edges meet, with a rectangular clip and for every
    // cap. Where it must not apply (a clip mask, a blend other than Normal) no row is drawn that way, and soft
    // masks, knockout and isolated groups and opacities below 1 come out the same either way.
    const std::string under = "0.2 0.3 0.8 rg 10.3 10.3 m 50.5 80.2 l 90.1 20.7 l h f 0.8 0.2 0.1 rg 10.3 10.3 m 50.5 80.2 l 4.7 61.3 l h f ";
    const std::string over = " 0 0.5 0 rg 30.2 30.6 m 70.4 35.1 l 52.3 77.7 l h f";
    const std::vector<std::string> covering = {
        "0.9 0.8 0.3 rg -10 -10 120 120 re f",
        "0.9 0.8 0.3 rg 0 0 100 100 re f",
        "0.9 0.8 0.3 rg 0 100 m 100 100 l 100 0 l 0 0 l h f",
        "0.9 0.8 0.3 rg -5 -5 110 110 re f*",
        "0.1 0.6 0.9 RG 200 w -20 50 m 120 50 l S",
        "0.1 0.6 0.9 RG 2 J 180 w 0 50 m 100 50 l S",
        "0.1 0.6 0.9 RG 1 J 300 w -20 -20 m 120 120 l S",
        "0.1 0.6 0.9 RG 0 J 250 w 120 -20 m -20 120 l S",
        "0.1 0.6 0.9 RG 1 J 400 w 50 50 m 52 51 l S",    // covered by its round caps: a short segment
        "0.1 0.6 0.9 RG 1 J 260 w 110 50 m 130 50 l S",  // a segment off the page, its cap over it
    };
    for (const std::string& cover : covering)
        for (const std::string& clip : {std::string(""), std::string("25 25 50 50 re W n ")})
            for (bool shared : {true, false})
                for (int bandH : {0, 7}) {
                    RenderSetup on, off;
                    on.width = off.width = 240;
                    on.sharedEdges = off.sharedEdges = shared;
                    on.bandH = off.bandH = bandH;
                    off.fastPaths = kFastAll & ~uint32_t(kFastCoverRows);
                    for (const std::string& content : {clip + cover, under + clip + cover + over, "q " + clip + cover + " Q" + over}) {
                        const std::string pdf = onePage(content);
                        Rendered a = render(pdf, on), b = render(pdf, off);
                        CHECK(a.ok);
                        CHECK(b.ok);
                        CHECK(a.px == b.px);
                        CHECK(a.st.coverRows > 0);
                        CHECK(b.st.coverRows == 0);
                    }
                }
    // Not covered whole: a rectangle short of the page's side by a fraction of a pixel, strokes too narrow, a round
    // cap that does not reach the far corners.
    for (const std::string& near : {std::string("0.9 0.8 0.3 rg 0.3 0 100 100 re f"), std::string("0.1 0.6 0.9 RG 5 w 0 0 m 100 100 l S"),
                                    std::string("0.1 0.6 0.9 RG 60 w 50 -30 m 50 130 l S"), std::string("0.1 0.6 0.9 RG 100 w 0 50 m 100 50 l S"),
                                    std::string("0.1 0.6 0.9 RG 1 J 200 w 110 50 m 130 50 l S")}) {
        RenderSetup on;
        on.width = 240;
        Rendered a = render(onePage(near), on);
        CHECK(a.ok);
        CHECK(a.st.coverRows == 0);
    }
    // Where it must not apply, or may not: the same page either way, and no row drawn without its edges where
    // the clip is a mask or the blend is not Normal.
    const std::string mask = streamObj(
        "/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceGray >>", "0.5 g 0 0 100 100 re f 1 g 0 0 50 100 re f");
    const std::string res = "/XObject << /K 6 0 R /I 7 0 R >> /ExtGState << /M << /BM /Multiply >> /H << /ca .4 /CA .4 >> "
                            "/S << /SMask << /S /Luminosity /G 5 0 R >> >> >>";
    const std::string bg = "0.9 0.8 0.3 rg -10 -10 120 120 re f 0.1 0.6 0.9 RG 200 w -20 50 m 120 50 l S";
    const std::string formRes = " /Resources << /ExtGState << /H << /ca .4 /CA .4 >> >> >>";
    const std::string knock = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /K true >>" + formRes, under + "/H gs " + bg);
    const std::string iso = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /I true >>" + formRes, under + "/H gs " + bg);
    struct Case { std::string content; bool never; };
    const std::vector<Case> cases = {
        {under + "50 50 m 95 50 l 50 95 l h W n " + bg, true},
        {under + "/M gs " + bg, true},
        {under + "/S gs " + bg, false},
        {under + "/H gs " + bg, false},
        {"0.3 g 0 0 100 100 re f /K Do", false},
        {"0.3 g 0 0 100 100 re f /I Do", false},
    };
    for (const Case& k : cases) {
        RenderSetup on, off;
        on.width = off.width = 240;
        off.fastPaths = kFastAll & ~uint32_t(kFastCoverRows);
        const std::string pdf = onePage(k.content, res, "", {mask, knock, iso});
        Rendered a = render(pdf, on), b = render(pdf, off);
        CHECK(a.ok);
        CHECK(b.ok);
        CHECK(a.px == b.px);
        if (k.never) CHECK(a.st.coverRows == 0);
    }
}

TEST_CASE("render: forms drawn again and again as the one before come out as with no fast path") {
    // Repeats a pass leaves unchanged are skipped: the page is the one drawn pass by pass, for groups of each kind
    // and blends and opacities that change the page for several passes. Near misses take the general path: an
    // operator between the repeats, a soft mask, the repeats cut by band boundaries (a tall page in bands of a few
    // rows), forms that each draw the next at another place.
    RenderSetup off;
    off.fastPaths = 0;
    const std::string leafM = "/M gs 0.8 0.6 0.9 rg 10.3 20.7 50.2 40.5 re f";
    const std::string leafH = "/H gs 0.1 0.2 0.8 rg 20 20 m 70 25 l 45 80 l h f";
    const std::string tri = "0 0 0.6 rg 10.3 20.7 m 90.2 30.1 l 50.5 90.9 l h f";
    const std::string grp = "/Group << /S /Transparency >>";
    struct Case { std::string group, leaf, draws, page; };
    const std::string ten = "/A Do /A Do /A Do /A Do /A Do /A Do /A Do /A Do /A Do /A Do";
    const std::string bg = "0.9 0.8 0.3 rg 0 0 100 100 re f /F Do";
    const std::vector<Case> cases = {
        {grp, leafM, ten, bg},
        {grp, leafH, ten, bg},
        {"/Group << /S /Transparency /I true >>", leafM, ten, bg},
        {"/Group << /S /Transparency /K true >>", leafH, ten, bg},
        {"", leafH, ten, bg},
        {"", tri, ten, bg},
        {grp, leafM, "/A Do /A Do 0 0 0 rg 0 0 1 1 re f /A Do /A Do /A Do", bg},
        {grp, leafH, "/A Do q /S gs /A Do /A Do Q /A Do", bg},
        {grp, leafH, ten, "0.9 0.8 0.3 rg 0 0 100 100 re f /S gs /F Do"},
        {grp, leafM, "/A Do 1 0 0 1 3.3 1.7 cm /A Do 1 0 0 1 3.3 1.7 cm /A Do /A Do", bg},
    };
    for (const Case& k : cases)
        for (int levels = 2; levels <= 3; ++levels) {
            const std::string pdf = tenTimes(levels, k.group, k.leaf, k.draws, k.page);
            Rendered a = render(pdf), b = render(pdf, off);
            CHECK(a.ok);
            CHECK(b.ok);
            CHECK(a.px == b.px);
        }
    RenderSetup tall, tallOff;
    tall.width = tallOff.width = 400;
    tallOff.fastPaths = 0;
    const std::string pdf = tenTimes(3, grp, leafH);
    CHECK(render(pdf, tall).px == render(pdf, tallOff).px);
    // Sixteen levels (10^15 passes drawn one by one) of a group that multiplies: a few passes per level. The
    // rectangle multiplied over and over goes dark; the page beside it keeps its colour.
    Rendered deep = render(tenTimes(16, grp, leafM));
    CHECK(deep.ok);
    CHECK(R(deep.at(30, 60)) < 60);
    CHECK(near(deep.at(90, 10), 230, 204, 77, 2));
}

TEST_CASE("render: a shape drawn twice over itself is drawn once") {
    RenderSetup plain;
    plain.sharedEdges = false;
    const std::string once = onePage("0 g 10.3 10.3 40.4 40.4 re f");
    const std::string twice = onePage("0 g 10.3 10.3 40.4 40.4 re f 10.3 10.3 40.4 40.4 re f");
    Rendered a = render(once), b = render(twice), c = render(twice, plain);
    int worst = 0, plainWorst = 0;
    for (int y = 0; y < 100; ++y)
        for (int x = 0; x < 100; ++x) {
            worst = std::max(worst, std::abs(R(a.at(x, y)) - R(b.at(x, y))));
            plainWorst = std::max(plainWorst, std::abs(R(a.at(x, y)) - R(c.at(x, y))));
        }
    CHECK(worst <= 1);
    CHECK(plainWorst > 40);  // blended twice, the edge pixels darken
}

TEST_CASE("render: a stroke that goes over itself thousands of times marks nothing beside it") {
    // A zigzag stroked 5 wide with round caps and joins, there and back 2760 times in one path: windings
    // thousands deep in the cells along its edges. Every pixel farther than 2 px from where one pass marks
    // stays white, within a level (a residue of the area sums would run on to the end of the row).
    const char* zig = "10 60 m 30 20 l 50 70 l 70 25 l";
    std::string path = zig;
    for (int k = 0; k < 2760; ++k) path += k % 2 ? " 30 20 l 50 70 l 70 25 l" : " 50 70 l 30 20 l 10 60 l";
    Rendered one = render(onePage(std::string("0 0 0.6 RG 5 w 1 J 1 j ") + zig + " S"));
    Rendered many = render(onePage("0 0 0.6 RG 5 w 1 J 1 j " + path + " S"));
    CHECK(one.ok);
    CHECK(many.ok);
    if (!one.ok || !many.ok) return;
    int stray = 0;
    for (int y = 0; y < one.h; ++y)
        for (int x = 0; x < one.w; ++x) {
            bool near = false;
            for (int dy = -2; dy <= 2 && !near; ++dy)
                for (int dx = -2; dx <= 2 && !near; ++dx) near = (one.at(x + dx, y + dy) & 0xffffffu) != 0xffffffu;
            const uint32_t m = many.at(x, y);
            if (!near && std::min({R(m), G(m), B(m)}) < 254) ++stray;
        }
    CHECK(stray == 0);
    CHECK(B(many.at(40, 45)) > 100);  // on the stroke (the arm from (30, 20) to (50, 70)), still drawn
    CHECK(R(many.at(40, 45)) < 60);
}

TEST_CASE("render: exact glyphs are drawn alike whatever bands hold them") {
    // Text of many sizes (some under a pixel, some taller than the bands), turned, sheared, outlined and with
    // shapes over it, so that some glyphs share their pixels with others: bands of a few rows hold pieces of
    // most glyphs, and miss the rest by fractions of a pixel. Every band height draws what one band draws.
    const std::string font = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> "
                             "/F2 << /Type /Font /Subtype /Type1 /BaseFont /Times-Roman >> >> "
                             "/ExtGState << /H << /ca 0.6 >> >>";
    std::string content = "0 g";
    for (int i = 0; i < 9; ++i) {
        const double size = 0.4 + 2.7 * i, y = 4 + 10.7 * i;
        content += " BT /F" + std::to_string(1 + i % 2) + " " + std::to_string(size) + " Tf " + std::to_string(i % 3) +
                   " Tr 0.3 w 1 0 " + std::to_string(0.13 * (i % 4)) + " 1 " + std::to_string(2 + 3.1 * i) + " " +
                   std::to_string(y) + " Tm (Bands hold glyphs QgjW) Tj ET";
    }
    content += " BT /F2 23 Tf 0.8 0.6 -0.6 0.8 30 10 Tm (Turned text) Tj ET";
    content += " q /H gs 1 0 0 rg 20 30 40 25 re f 0 0 1 RG 0.4 w 5 5 m 95 90 l S Q";
    const std::string pdf = onePage(content, font);
    for (bool shared : {true, false})
        for (int width : {97, 301}) {
            RenderSetup one;
            one.width = width;
            one.sharedEdges = shared;
            one.threads = 1;
            one.bandH = 4096;
            const Rendered whole = render(pdf, one);
            CHECK(whole.ok);
            if (!whole.ok) return;
            for (int bandH : {1, 2, 3, 5, 16, 64})
                for (int threads : {1, 3}) {
                    RenderSetup rs = one;
                    rs.bandH = bandH;
                    rs.threads = threads;
                    const Rendered r = render(pdf, rs);
                    CHECK(r.ok);
                    if (!r.ok) return;
                    size_t diff = 0;
                    for (size_t i = 0; i < r.px.size(); ++i) diff += r.px[i] != whole.px[i];
                    CHECK_MSG(diff == 0, "shared " + std::to_string(shared) + " width " + std::to_string(width) +
                                             " band " + std::to_string(bandH) + " threads " + std::to_string(threads) +
                                             ": " + std::to_string(diff) + " px");
                }
        }
}

TEST_CASE("render: fast glyphs are drawn alike at one quarter-pixel phase and reused from the cache") {
    const std::string font = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>";
    // 4 px per unit: the two glyphs start at x = 41.2 and 161.28 px (phases 0.2 and 0.28: both a quarter).
    const std::string pdf = onePage("0 g BT /F1 12 Tf 10.3 50 Td (H) Tj ET BT /F1 12 Tf 40.32 50 Td (H) Tj ET", font);
    auto alike = [](const Rendered& r) {  // the 40 px from each glyph's whole-pixel origin, row by row
        for (int y = 0; y < r.h; ++y)
            for (int x = 39; x < 79; ++x)
                if (r.at(x, y) != r.at(x + 120, y)) return false;
        return true;
    };
    RenderSetup exact, fast;
    exact.width = fast.width = 400;
    fast.glyphPhase = GlyphPhase::kQuarter;
    const Rendered e = render(pdf, exact), f = render(pdf, fast);
    CHECK(e.ok);
    CHECK(f.ok);
    if (!e.ok || !f.ok) return;
    CHECK(!alike(e));  // at their own phases
    CHECK(alike(f));
    CHECK(e.px != f.px);
    // Within 1/8 px of where they belong: the ink lies in the same columns, give or take one.
    int ink = 0, far = 0;
    for (int y = 0; y < e.h; ++y)
        for (int x = 0; x < e.w; ++x) {
            const int d = std::abs(G(e.at(x, y)) - G(f.at(x, y)));
            ink += G(e.at(x, y)) < 128;
            far += d > 128;
        }
    CHECK(ink > 500);
    CHECK(far == 0);
    // The cache gives the same pixels; a second render finds every glyph there.
    GlyphCache cache;
    fast.glyphCache = &cache;
    const Rendered c1 = render(pdf, fast);
    CHECK(c1.px == f.px);
    CHECK(c1.st.glyphMisses >= 1);
    CHECK(c1.st.glyphHits >= 1);  // the second H
    // The same page drawn again (its font programs kept): every glyph found.
    std::vector<uint32_t> again(c1.px.size(), 0xffffffffu);
    RasterOptions ro;
    ro.glyphPhase = GlyphPhase::kQuarter;
    ro.glyphCache = &cache;
    RasterStats st2;
    rasterize(c1.pd, fitViewport(c1.pd, 0, 400, 0), again.data(), ro, &st2);
    CHECK(again == f.px);
    CHECK(st2.glyphMisses == 0);
    CHECK(st2.glyphHits >= 2);
    // At another scale (12 and 48 px per em: doubles alike in their low bits; the same phases) the glyphs are drawn anew.
    {
        const Viewport half = fitViewport(c1.pd, 0, 100, 0);
        std::vector<uint32_t> own(size_t(half.w) * size_t(half.h), 0xffffffffu), cached = own;
        RasterOptions bare;
        bare.glyphPhase = GlyphPhase::kQuarter;
        rasterize(c1.pd, half, own.data(), bare, nullptr);
        RasterStats st3;
        rasterize(c1.pd, half, cached.data(), ro, &st3);
        CHECK(cached == own);
        CHECK(st3.glyphMisses >= 1);
    }
    // Another document's font program is another glyph, though its outline is the same.
    const Rendered c2 = render(pdf, fast);
    CHECK(c2.px == f.px);
    CHECK(c2.st.glyphMisses >= 1);
    CHECK(cache.bytes() > 0);
    cache.clear();
    CHECK(cache.bytes() == 0);
    const Rendered c3 = render(pdf, fast);
    CHECK(c3.px == f.px);
    CHECK(c3.st.glyphMisses >= 1);
    // Every band height and thread count gives the same pixels.
    RenderSetup thin = fast;
    thin.bandH = 8;
    thin.threads = 4;
    CHECK(render(pdf, thin).px == f.px);
}

TEST_CASE("render: lines of width 0 drawn as a given hairline under coverage") {
    RenderSetup cov;
    cov.thinFull = false;
    const Rendered r = render(onePage("0 G 0 w 10 50.3 m 90 50.3 l S 1 w 10 20.3 m 90 20.3 l S"));
    CHECK(r.ok);
    if (!r.ok) return;
    auto ink = [&](float hairline, bool full) {  // the darkest pixel of column 50 around each line: its ink, 0-255
        RasterOptions ro;
        ro.thinFull = full;
        ro.hairline = hairline;
        const Viewport vp = fitViewport(r.pd, 0, 100, 0);
        std::vector<uint32_t> px(size_t(vp.w) * vp.h, 0xffffffffu);
        rasterize(r.pd, vp, px.data(), ro, nullptr);
        int zero = 0, one = 0;
        for (int y = 0; y < vp.h; ++y) {
            const int v = 255 - G(px[size_t(y) * vp.w + 50]);
            (y < vp.h / 2 ? zero : one) = std::max(y < vp.h / 2 ? zero : one, v);
        }
        return std::pair{zero, one};
    };
    const auto [z0, o0] = ink(0.f, false);   // a whole device pixel
    const auto [zq, oq] = ink(0.25f, false); // a quarter of one
    const auto [zf, of] = ink(0.25f, true);  // full mode: drawn a pixel wide as before
    CHECK(z0 > 200);
    CHECK(zq > 40);
    CHECK(zq < 100);
    CHECK(zf == z0);
    CHECK(oq == o0);  // lines of a positive width keep their own
    CHECK(of == o0);
}

TEST_CASE("render: text drawn twice is combined with itself, text alone draws as it is") {
    RenderSetup plain;
    plain.sharedEdges = false;
    const std::string font = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>";
    const std::string run = "BT /F1 11 Tf 8.3 40.2 Td (Weighed ink) Tj ET ";
    RenderSetup big, bigPlain = plain;
    big.width = bigPlain.width = 500;
    Rendered once = render(onePage("0 g " + run, font), big), twice = render(onePage("0 g " + run + run, font), big),
             plainTwice = render(onePage("0 g " + run + run, font), bigPlain);
    CHECK(once.px.size() == twice.px.size());
    CHECK(once.px.size() == plainTwice.px.size());
    if (once.px.size() != twice.px.size() || once.px.size() != plainTwice.px.size()) return;
    size_t darker = 0, plainDarker = 0;  // pixels the second run darkens
    for (size_t i = 0; i < once.px.size(); ++i) {
        darker += std::abs(int(once.px[i] & 0xff) - int(twice.px[i] & 0xff)) > 1;
        plainDarker += std::abs(int(once.px[i] & 0xff) - int(plainTwice.px[i] & 0xff)) > 1;
    }
    CHECK(plainDarker > 1000);
    CHECK(darker * 10 < plainDarker);  // only edges finer than the samples, along a few rows
    // Runs apart from each other: nothing to combine, the same pixels as blended on their own.
    const std::string apart = onePage("0 g BT /F1 9 Tf 5 80 Td (Apart) Tj ET BT /F1 9 Tf 5 20 Td (Apart) Tj ET", font);
    Rendered a = render(apart), b = render(apart, plain);
    CHECK(a.px == b.px);
}

TEST_CASE("render: text that meets other shapes gives the same pixels whether every glyph is sampled or not") {
    // Runs over an image's interior and edge, over the seam of two abutting fills (pixels holding regions), runs
    // side by side, glyphs over each other within a run, runs a translucent box, a thin bar and another run are
    // drawn over later, text in a form drawn into the page, in an isolated knockout group and under a soft mask.
    // The same page drawn inside a clip that is not a rectangle but holds the whole page: no command inside it
    // is known alone, so every glyph is sampled. The two give the same pixels, at band heights from 1 to 64
    // rows and at one and three threads. (Exact glyphs: glyphs drawn from their masks are drawn so only alone,
    // which the clip changes.)
    const std::string font = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>";
    std::string rgb;
    for (int i = 0; i < 16; ++i) rgb += std::string(1, char(40 + 13 * i)) + char(200 - 9 * i) + char(90 + 5 * (i % 4));
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 4 /Height 4 /ColorSpace /DeviceRGB "
                                      "/BitsPerComponent 8", rgb);
    const std::string group = streamObj(
        "/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /I true /K true >> /Resources << " +
            font + " /ExtGState << /GS1 << /ca 0.5 >> >> >>",
        "/GS1 gs 0.9 0.1 0.1 rg 52.3 20.2 20 10 re f 0 0 1 rg BT /F1 8 Tf 50.5 22.1 Td (Grouped ink) Tj ET "
        "BT /F1 8 Tf 51.5 26.1 Td (Grouped ink) Tj ET");
    const std::string smask = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency "
                                        "/CS /DeviceGray >>",
                                        "0.3 g 0 0 100 100 re f 1 g 0 0 50 100 re f");
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << " + font + " >>",
                                       "0 0 0 rg BT /F1 7 Tf 55.1 8.3 Td (Formed text) Tj ET 0.5 0.5 0.5 rg 70.2 7.5 10 4 re f "
                                       "BT /F1 7 Tf 55.1 2.3 Td (Formed apart) Tj ET");
    const std::string res = font + " /XObject << /Im0 5 0 R /Fg0 6 0 R /Fm0 8 0 R >> /ExtGState << /GS1 << /ca 0.5 >> "
                                   "/GS2 << /SMask << /S /Luminosity /G 7 0 R >> >> >>";
    const std::string content =
        "1 0.9 0.8 rg 0 0 100 100 re f q 40.3 55.2 30.1 20.4 cm /Im0 Do Q "
        "0.2 0.5 0.8 rg 10.25 10.3 20.4 15.1 re f 0.8 0.3 0.2 rg 30.65 10.3 15.3 15.1 re f 0 0 0 rg "
        "BT /F1 9 Tf 35.3 66.4 Td (Over the image) Tj ET BT /F1 9 Tf 46.1 60.2 Td (inside) Tj ET "
        "BT /F1 8 Tf 8.1 30.2 Td [(Kerned)400(together)300(ink)] TJ ET "
        "BT /F1 8 Tf 12.7 18.6 Td (Abutting) Tj ET BT /F1 8 Tf 12.7 12.1 Td (seam) Tj ET "
        "BT /F1 7 Tf 5.2 45.1 Td (Side) Tj ET BT /F1 7 Tf 19.9 45.1 Td (by side) Tj ET "
        "BT /F1 7 Tf 4.6 88.3 Td (Struck later and apart) Tj ET BT /F1 7 Tf 4.6 80.3 Td (Under later text) Tj ET "
        "/Fm0 Do /Fg0 Do q /GS2 gs 0.1 0.4 0.1 rg BT /F1 8 Tf 5.5 52.4 Td (Under a mask) Tj ET Q "
        "q /GS1 gs 0 0.6 0 rg 20.3 86.1 15.2 5.4 re f Q 0 0 0 rg 40.2 87.0 0.7 4 re f "
        "0.6 0 0.6 rg BT /F1 7 Tf 30.2 79.6 Td (over) Tj ET ";
    const std::vector<std::string> objs{img, group, smask, form};
    const std::string page = onePage(content, res, "", objs),
                      sampled = onePage("q -50 -50 m 150 -50 l 160 150 l -50 150 l h W n " + content + "Q", res, "", objs);
    for (int width : {300, 613})
        for (int threads : {1, 3})
            for (int bandH : {0, 1, 2, 3, 7, 16, 33, 64}) {
                RenderSetup rs;
                rs.width = width, rs.threads = threads, rs.bandH = bandH;
                const Rendered a = render(page, rs), b = render(sampled, rs);
                CHECK(a.ok);
                CHECK(a.px.size() == b.px.size());
                if (a.px.size() != b.px.size()) return;
                size_t off = 0;
                for (size_t i = 0; i < a.px.size(); ++i) off += a.px[i] != b.px[i];
                CHECK_MSG(off == 0, std::to_string(width) + " px, " + std::to_string(threads) + " threads, bands of " +
                                        std::to_string(bandH) + ": " + std::to_string(off) + " pixels differ");
            }
    // Glyphs drawn from their masks: where every command is shared either way (the run struck later, the box and
    // the bar over it), the glyphs not sampled are still drawn as their run is, not from masks.
    for (int threads : {1, 3}) {
        RenderSetup rs;
        rs.width = 613, rs.threads = threads, rs.glyphPhase = GlyphPhase::kQuarter;
        const Rendered a = render(page, rs), b = render(sampled, rs);
        CHECK(a.ok);
        if (a.px.size() != b.px.size()) continue;
        size_t off = 0;
        const double s = a.w / 100.0;
        for (int y = int((100 - 95.5) * s); y < int((100 - 86.5) * s); ++y)
            for (int x = int(4 * s); x < int(60 * s); ++x) off += a.at(x, y) != b.at(x, y);
        CHECK_MSG(off == 0, "glyphs from masks, " + std::to_string(threads) + " threads: " + std::to_string(off));
    }
}

TEST_CASE("render: a solid straight stroke is the rectangle it fills, for text alone and text combined") {
    // Bars drawn as short thick strokes (two pieces, butt caps), text inside them, text drawn twice across their
    // edges and a translucent box: as a solid stroke the bars are known as rectangles; dashed longer than they
    // are, the same bars are known only by their boxes. Both draw the same pixels.
    const std::string font = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>";
    const std::string run = "BT /F1 9 Tf 6.3 31.7 Td (Weighed ink) Tj ET ";
    auto page = [&](const std::string& dash) {
        return onePage("0.2 0.3 0.4 RG 30.3 w 0 J " + dash + " 50.2 40 m 50.2 41.5 l 50.2 70 m 50.2 71.5 l S 0 g " +
                           "BT /F1 8 Tf 20.4 37.2 Td (inside) Tj ET " + run + run +
                           "/GS1 gs 1 0 0 rg 60.6 30.3 20 50 re f",
                       font + " /ExtGState << /GS1 << /ca 0.5 >> >>");
    };
    RenderSetup rs;
    rs.width = 400;
    Rendered solid = render(page(""), rs), dashed = render(page("[1000] 0 d"), rs);
    CHECK(solid.ok);
    CHECK(solid.px.size() == dashed.px.size());
    CHECK(solid.px == dashed.px);
    size_t ink = 0;  // the bars, the text and the box are there
    for (uint32_t v : solid.px) ink += (v & 0xffffff) != 0xffffff;
    CHECK(ink > 10000);
}

TEST_CASE("render: clips meeting or repeated inside a pixel") {
    RenderSetup plain;
    plain.sharedEdges = false;
    // The same diamond clip set 20 times over itself, then a fill: as with the clip set once.
    const std::string diamond = "50.3 10.2 m 90.1 50.3 l 50.3 90.4 l 10.2 50.3 l h W n ";
    std::string many;
    for (int i = 0; i < 20; ++i) many += diamond;
    const std::string once = onePage(diamond + "0 g 0 0 100 100 re f");
    const std::string repeated = onePage(many + "0 g 0 0 100 100 re f");
    Rendered a = render(once), b = render(repeated), c = render(repeated, plain);
    int worst = 0, plainWorst = 0;
    for (int y = 0; y < 100; ++y)
        for (int x = 0; x < 100; ++x) {
            worst = std::max(worst, std::abs(R(a.at(x, y)) - R(b.at(x, y))));
            plainWorst = std::max(plainWorst, std::abs(R(a.at(x, y)) - R(c.at(x, y))));
        }
    CHECK(worst <= 2);
    CHECK(plainWorst > 40);  // each edge pixel taken to the 20th power
    // Two fills, each in one of two triangle clips sharing the diagonal: no seam along it.
    const std::string halves = onePage(
        "q 0 0 m 100 0 l 0 100 l h W n 0 g 0 0 100 100 re f Q "
        "q 100 0 m 100 100 l 0 100 l h W n 0 g 0 0 100 100 re f Q");
    Rendered h = render(halves), hp = render(halves, plain);
    int lightest = 0, plainLightest = 0;
    for (int y = 5; y < 95; ++y)
        for (int x = 5; x < 95; ++x) {
            lightest = std::max(lightest, R(h.at(x, y)));
            plainLightest = std::max(plainLightest, R(hp.at(x, y)));
        }
    CHECK(lightest <= 3);
    CHECK(plainLightest > 40);
}

TEST_CASE("render: one shape per pixel draws exactly as the plain blend") {
    RenderSetup plain;
    plain.sharedEdges = false;
    // Shapes apart from each other, curves, strokes, text and translucency: no pixel has two partial shapes.
    const std::string pdf = onePage(
        "1 0 0 rg 5.3 5.7 20 20 re f 0 0 1 RG 1.7 w 40 10 m 60 30 l S "
        "/GS0 gs 0 g 70 70 m 90 70 90 90 70 90 c f BT /F1 9 Tf 10 50 Td (Ink) Tj ET",
        "/ExtGState << /GS0 << /ca 0.6 >> >> /Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>");
    for (int width : {100, 96, 237}) {
        RenderSetup s1, s2 = plain;
        s1.width = s2.width = width;
        Rendered a = render(pdf, s1), b = render(pdf, s2);
        CHECK(a.px.size() == b.px.size());
        if (a.px.size() != b.px.size()) continue;
        size_t diff = 0;
        for (size_t i = 0; i < a.px.size(); ++i) diff += a.px[i] != b.px[i];
        CHECK(diff == 0);
    }
}

TEST_CASE("render: shared edges at the right border of widths in whole blocks") {
    // 96 and 112 px: the band's last block ends at the width, and edges reach it.
    for (int width : {96, 112, 128}) {
        RenderSetup s;
        s.width = width;
        Rendered r = render(onePage("0 g 50 0 50.2 100 re f 0 0 1 rg 99.7 0 m 101 50 l 99.7 100 l f 30 30 m 100.4 31 l 100.4 33 l f"), s);
        CHECK(r.ok);
        CHECK(near(r.at(width - 1, 2), 0, 0, 0, 255));
    }
}

TEST_CASE("render: nonzero and even-odd fill rules") {
    const std::string rings = "0 0 1 rg 10 10 80 80 re 30 30 40 40 re ";
    Rendered nz = render(onePage(rings + "f"));
    Rendered eo = render(onePage(rings + "f*"));
    CHECK(near(nz.at(50, 50), 0, 0, 255));
    CHECK(near(eo.at(50, 50), 255, 255, 255));
    CHECK(near(eo.at(15, 50), 0, 0, 255));
}

// Text stroked with a pen as wide as its size: the stroke reaches further above the baseline than an em (cap height
// plus half the width), past the outlines' box.
static const std::string kWideStrokeFont = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>";

TEST_CASE("render: wide strokes of text are drawn whole whatever bands and views hold them") {
    const std::string text = "0 0 1 RG 10 w 0 j 1 Tr BT /F1 10 Tf 8 64.5 Td (HEH) Tj ET";
    const std::string page = onePage(text, kWideStrokeFont);
    RenderSetup one;
    one.width = 300, one.threads = 1, one.bandH = 300;
    const Rendered whole = render(page, one);
    CHECK(whole.ok);
    int ink = 0;
    for (uint32_t p : whole.px) ink += p != 0xffffffffu;
    CHECK(ink > 2000);
    // Bands of a few rows: the strokes' tops lie in bands their outlines' box does not reach.
    for (int bandH : {1, 3, 5, 16}) {
        RenderSetup rs = one;
        rs.bandH = bandH;
        const Rendered r = render(page, rs);
        CHECK_MSG(r.px == whole.px, "band height " + std::to_string(bandH));
    }
    // A view of the page's top-left corner, zoomed twelve times (x 0 to 8.3, y 91.7 to 100): its bottom edge
    // crosses the strokes' tops, above their outlines' box (y 91); drawn through the page index and without it.
    const std::string high = onePage("0 0 1 RG 10 w 0 j 1 Tr BT /F1 10 Tf 1 81 Td (HEH) Tj ET", kWideStrokeFont);
    RenderSetup zoomed = one;
    zoomed.width = 100, zoomed.zoom = 12, zoomed.bandH = 0;
    zoomed.index = false;
    const Rendered all = render(high, zoomed);
    zoomed.index = true;
    const Rendered viaIndex = render(high, zoomed);
    CHECK(all.ok);
    int seen = 0;
    for (uint32_t p : all.px) seen += p != 0xffffffffu;
    CHECK(seen > 100);  // the strokes' tops are in view
    CHECK(viaIndex.px == all.px);
}

TEST_CASE("render: a shape that the wide stroke of text drawn later reaches is not taken for alone") {
    // An opaque bar just above the strokes' tops, beyond the outlines' box, at sub-pixel steps: at some of them
    // its bottom edge and the stroke's top share a pixel. The same page inside a clip that is not a rectangle but
    // holds the whole page, where nothing is known alone, gives the same pixels.
    for (int step = 0; step <= 40; ++step) {
        const double y = 75.6 + step * 0.05;
        char bar[96];
        std::snprintf(bar, sizeof bar, "0 0 1 rg 5 %.2f 40 6 re f ", y);
        const std::string content = std::string(bar) + "0 0 1 RG 10 w 0 j 1 Tr BT /F1 10 Tf 8 64.5 Td (HEH) Tj ET ";
        const std::string page = onePage(content, kWideStrokeFont),
                          sampled = onePage("q -50 -50 m 150 -50 l 160 150 l -50 150 l h W n " + content + "Q", kWideStrokeFont);
        RenderSetup rs;
        rs.width = 300, rs.threads = 1;
        const Rendered a = render(page, rs), b = render(sampled, rs);
        CHECK(a.ok);
        int differ = 0;
        for (size_t k = 0; k < a.px.size(); ++k) differ += a.px[k] != b.px[k];
        CHECK_MSG(differ == 0, "bar at step " + std::to_string(step) + ": " + std::to_string(differ) + " pixels differ");
    }
}

TEST_CASE("render: a rectangular clip thinner than a pixel across a pixel edge keeps what it holds") {
    // 0.7 units tall, across the edge between rows 48 and 49: the page filled inside it leaves the ink of the
    // rectangle filled alone, and the same rectangle filled inside it shows.
    const std::string band = "10 50.6 80 0.7 re";
    for (bool thinFull : {false, true}) {
        RenderSetup rs;
        rs.thinFull = thinFull;
        const Rendered alone = render(onePage("0 g " + band + " f"), rs);
        const Rendered page = render(onePage("q " + band + " W n 0 g 0 0 100 100 re f Q"), rs);
        const Rendered same = render(onePage("q " + band + " W n 0 g " + band + " f Q"), rs);
        CHECK(alone.ok);
        CHECK(page.ok);
        CHECK(same.ok);
        int inkAlone = 0, inkPage = 0, inkSame = 0;
        for (int y = 44; y < 54; ++y) {
            inkAlone += 255 - int(alone.at(50, y) & 0xff);
            inkPage += 255 - int(page.at(50, y) & 0xff);
            inkSame += 255 - int(same.at(50, y) & 0xff);
        }
        const std::string at = thinFull ? "thin lines a pixel wide: " : "thin lines by coverage: ";
        CHECK_MSG(inkAlone > 100, at + std::to_string(inkAlone));
        CHECK_MSG(std::abs(inkPage - inkAlone) <= 4, at + std::to_string(inkPage) + " vs " + std::to_string(inkAlone));
        CHECK_MSG(inkSame > 40, at + std::to_string(inkSame));
        CHECK(int(page.at(50, 40) & 0xff) == 255);
    }
}

TEST_CASE("render: rectangular and path clips") {
    Rendered r = render(onePage("0 0 50 100 re W n 0 1 0 rg 0 0 100 100 re f"));
    CHECK(near(r.at(25, 50), 0, 255, 0));
    CHECK(near(r.at(75, 50), 255, 255, 255));
    // A triangular clip: inside near the base, outside near the apex corners.
    Rendered t = render(onePage("10 10 m 90 10 l 50 90 l h W n 1 0 0 rg 0 0 100 100 re f"));
    CHECK(near(t.at(50, 85), 255, 0, 0));
    CHECK(near(t.at(12, 15), 255, 255, 255));
    CHECK(near(t.at(88, 15), 255, 255, 255));
    // q/Q restores the clip.
    Rendered q = render(onePage("q 0 0 10 10 re W n Q 0 g 50 50 10 10 re f"));
    CHECK(near(q.at(55, 45), 0, 0, 0));
}

TEST_CASE("render: strokes and hairlines") {
    Rendered r = render(onePage("0 g 4 w 10 50 m 90 50 l S"));
    CHECK(near(r.at(50, 49), 0, 0, 0));
    CHECK(near(r.at(50, 51), 0, 0, 0));
    CHECK(near(r.at(50, 45), 255, 255, 255));
    // Zero-width lines are one device pixel, fully opaque by default.
    Rendered h = render(onePage("0 g 0 w 10 50.5 m 90 50.5 l S"));
    CHECK(near(h.at(50, 49), 0, 0, 0, 0));
    // With proportional coverage a 0.25 unit line is drawn light.
    RenderSetup cov;
    cov.thinFull = false;
    Rendered t = render(onePage("0 g 0.25 w 10 50.5 m 90 50.5 l S"), cov);
    CHECK(R(t.at(50, 49)) > 150);
}

TEST_CASE("render: a thin line drawn by coverage that comes back over its own pixels keeps the ink of its area") {
    // One subpath of four 0.1 unit strips 80 units long, 0.2 apart, all inside one pixel row: its area is 32 px.
    // Widened to a pixel, the strips would share that row and count once (8 px). Composited subpath by subpath
    // (Normal) and as a whole path (Multiply, which over white gives the same black), each must keep its area.
    // A straight line and a large circle, drawn as before, keep theirs too.
    auto ink = [](const Rendered& r) {
        double s = 0;
        for (uint32_t v : r.px) s += 1 - (R(v) + G(v) + B(v)) / (3 * 255.0);
        return s;
    };
    RenderSetup cov;
    cov.thinFull = false;
    const std::string zig = "0 g 0.1 w 1 j 10 50.2 m 90 50.2 l 90 50.4 l 10 50.4 l 10 50.6 l 90 50.6 l 90 50.8 l 10 50.8 l S";
    for (const std::string pre : {"", "/M gs "}) {
        Rendered r = render(onePage(pre + zig, "/ExtGState << /M << /BM /Multiply >> >>"), cov);
        CHECK(std::fabs(ink(r) / 32.06 - 1) < 0.04);
    }
    Rendered line = render(onePage("0 g 0.1 w 10 50.5 m 90 50.5 l S"), cov);
    CHECK(std::fabs(ink(line) / 8.0 - 1) < 0.03);
    Rendered ring = render(onePage("0 g 0.1 w 90 50 m 90 72.09 72.09 90 50 90 c 27.91 90 10 72.09 10 50 c "
                                   "10 27.91 27.91 10 50 10 c 72.09 10 90 27.91 90 50 c S"), cov);
    CHECK(std::fabs(ink(ring) / (2 * 3.14159265 * 40 * 0.1) - 1) < 0.03);
}

TEST_CASE("render: a group blended with Difference over detail finer than a pixel blends each point") {
    // Abutting strips a quarter of a pixel wide, white and black, in a group composited with Difference over grey.
    // At every point of the page the group is white or black, so the result is grey (|0.5 - 1| = |0.5 - 0|);
    // blending the pixel's mean colour instead (mid grey) would give black.
    std::string white = "1 1 1 RG 0.25 w", black = "0 0 0 RG 0.25 w";
    for (int i = 0; i < 160; ++i) {
        char seg[64];
        snprintf(seg, sizeof seg, " %.3f 10 m %.3f 90 l", 10.375 + 0.5 * i, 10.375 + 0.5 * i);
        white += seg;
        snprintf(seg, sizeof seg, " %.3f 10 m %.3f 90 l", 10.125 + 0.5 * i, 10.125 + 0.5 * i);
        black += seg;
    }
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /I true >>",
                                       white + " S " + black + " S");
    const std::string page = onePage("0.5 g 0 0 100 100 re f /D gs /F0 Do", "/XObject << /F0 5 0 R >> /ExtGState << /D << /BM /Difference >> >>",
                                     "", {form});
    for (bool thinFull : {false, true}) {
        RenderSetup rs;
        rs.thinFull = thinFull;
        Rendered r = render(page, rs);
        double sum = 0;
        for (int y = 20; y < 80; ++y)
            for (int x = 20; x < 80; ++x) sum += R(r.at(x, y));
        CHECK_MSG(std::fabs(sum / (60 * 60) - 128) < 12, "thinFull " + std::to_string(thinFull) + ": " + std::to_string(sum / 3600));
    }
    // Inside such a group a point stands for a pixel: the balanced thin-line mode, which fades hatches of thin
    // lines on the page, leaves its lines as the default mode draws them.
    RenderSetup bal;
    bal.thinDensity = true;
    Rendered a = render(page), b = render(page, bal);
    CHECK(a.px == b.px);
}

TEST_CASE("render: a Multiply group over detail finer than a pixel blends the groups inside it point by point") {
    // A group composited with Multiply over white places a form of abutting strips a quarter of a pixel wide, white
    // and black, and over them a group composited with Difference whose white strips lie on the black ones. At every point the
    // Multiply group is white (1 over white, |0 - 1| over black), so the page stays white. Blending the Difference
    // group with the mean of the strips below it (mid grey) would give mid grey.
    std::string white = "1 1 1 RG 0.25 w", black = "0 0 0 RG 0.25 w", over = white;
    for (int i = 0; i < 160; ++i) {
        char seg[64];
        snprintf(seg, sizeof seg, " %.3f 10 m %.3f 90 l", 10.375 + 0.5 * i, 10.375 + 0.5 * i);
        white += seg;
        snprintf(seg, sizeof seg, " %.3f 10 m %.3f 90 l", 10.125 + 0.5 * i, 10.125 + 0.5 * i);
        black += seg;
        over += seg;  // white strips on the black ones
    }
    const std::string grp = "/Group << /S /Transparency /I true >>";
    const std::string inner = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] " + grp, over + " S");
    const std::string strips = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] " + grp, white + " S " + black + " S");
    const std::string outer = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] " + grp +
                                            " /Resources << /XObject << /F1 6 0 R /F2 7 0 R >> /ExtGState << /D << /BM /Difference >> >> >>",
                                        "/F2 Do /D gs /F1 Do");
    const std::string page = onePage("1 g 0 0 100 100 re f /M gs /F0 Do", "/XObject << /F0 5 0 R >> /ExtGState << /M << /BM /Multiply >> >>",
                                     "", {outer, inner, strips});
    for (bool thinFull : {false, true}) {
        RenderSetup rs;
        rs.thinFull = thinFull;
        Rendered r = render(page, rs);
        double sum = 0;
        for (int y = 20; y < 80; ++y)
            for (int x = 20; x < 80; ++x) sum += R(r.at(x, y));
        CHECK_MSG(sum / (60 * 60) > 230, "thinFull " + std::to_string(thinFull) + ": " + std::to_string(sum / 3600));
    }
}

// Debug builds and builds with sanitizers, where one page of large textures takes seconds.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
static constexpr bool kSlowBuild = true;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer) || __has_feature(memory_sanitizer)
static constexpr bool kSlowBuild = true;
#else
static constexpr bool kSlowBuild = false;
#endif
#else
static constexpr bool kSlowBuild = false;
#endif

TEST_CASE("render: groups blended point by point past their texture budget are drawn the same by any threads and bands") {
    // The strips of the previous case twice, as two forms, in the upper and lower halves of a group composited with
    // Difference, turned a little, under a triangular clip, 300 px wide: each form's texture is 2048 texels a side,
    // 96 MB with its sample masks. Past the budget (the default 128 MB, or 12 MB) the first form met would take it
    // and the second be refused, in the bands that reach it only. The page decides before its bands to draw both
    // at 1024 or 512 a side instead: still blended point by point (grey), and the same whatever threads and band
    // heights draw it. Within the budget (1 GB) too, the bands' heights (and the clip's extent in each) do not move
    // the points looked up.
    std::string white = "1 1 1 RG 0.25 w", black = "0 0 0 RG 0.25 w";
    for (int i = 0; i < 160; ++i) {
        char seg[64];
        snprintf(seg, sizeof seg, " %.3f 10 m %.3f 90 l", 10.375 + 0.5 * i, 10.375 + 0.5 * i);
        white += seg;
        snprintf(seg, sizeof seg, " %.3f 10 m %.3f 90 l", 10.125 + 0.5 * i, 10.125 + 0.5 * i);
        black += seg;
    }
    const std::string strips = white + " S " + black + " S";
    const std::vector<std::string> objs = {
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /I true >> /Resources << /XObject << /A 6 0 R /B 7 0 R >> >>",
                  "q 1 0 0 0.5 0 50 cm /A Do Q q 1 0 0 0.5 0 0 cm /B Do Q"),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", strips),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", strips),
    };
    const std::string page = onePage("0.5 g 0 0 100 100 re f 5 5 m 95 5 l 50 95 l h W n /D gs q 0.9 0.3 -0.3 0.9 18 -12 cm /G Do Q",
                                     "/XObject << /G 5 0 R >> /ExtGState << /D << /BM /Difference >> >>", "", objs);
    // over both forms, inside the clip
    auto mean = [](const Rendered& r) {
        double sum = 0;
        for (int y = 100; y < 260; ++y)
            for (int x = 120; x < 180; ++x) sum += R(r.at(x, y));
        return sum / (160 * 60);
    };
    RenderSetup big;
    big.pointBytes = size_t(1) << 30;
    for (size_t budget : {size_t(1) << 30, size_t(0), size_t(12) << 20}) {
        for (bool thinFull : {false, true}) {
            if (kSlowBuild && thinFull) continue;
            RenderSetup rs;
            rs.width = 300;
            rs.thinFull = thinFull;
            rs.pointBytes = budget;
            const Rendered a = render(page, rs);
            const std::string what = "budget " + std::to_string(budget) + " thinFull " + std::to_string(thinFull);
            CHECK_MSG(std::fabs(mean(a) - 128) < 12, what + ": " + std::to_string(mean(a)));
            for (int threads : {1, 2, 8})
                for (int bandH : {0, 16, 32, 64}) {
                    // the two ends in a slow build: low bands on one thread, tall ones on eight
                    if (kSlowBuild && !(threads == 1 && bandH == 16) && !(threads == 8 && bandH == 64)) continue;
                    RenderSetup o = rs;
                    o.threads = threads;
                    o.bandH = bandH;
                    CHECK_MSG(render(page, o).px == a.px, what + " threads " + std::to_string(threads) + " band " + std::to_string(bandH));
                }
            if (budget != big.pointBytes) {
                RenderSetup full = rs;
                full.pointBytes = big.pointBytes;
                CHECK_MSG(render(page, full).px != a.px, what);  // drawn from the smaller textures
            }
        }
    }
}

TEST_CASE("render: the band with the most to draw inside forms is taken first") {
    // A page of four bands with a form in each: as many commands for every band, but the lowest form holds 400
    // outlines of 40 lines and the others one square. Forms in forms count too, and those off the page not.
    std::string dense = "1 0 0 rg ";
    for (int i = 0; i < 400; ++i) {
        dense += std::to_string(5 + i % 80) + " 5 m ";
        for (int k = 0; k < 40; ++k) dense += std::to_string(5 + (i * 7 + k * 31) % 90) + " " + std::to_string(1 + (k * 13 + i) % 20) + " l ";
        dense += "f ";
    }
    const std::string leaf = "/Type /XObject /Subtype /Form /BBox [0 0 100 24]";
    const std::vector<std::string> objs = {streamObj(leaf, dense), streamObj(leaf, "0 0 1 rg 10 5 10 10 re f"),
                                           streamObj(leaf + " /Resources << /XObject << /H 5 0 R >> >>", "/H Do")};
    for (const char* heavy : {"/H", "/N"})
        for (int at = 0; at < 4; ++at) {  // from the top
            std::string page = std::string("q 1 0 0 1 0 500 cm ") + heavy + " Do Q ";
            for (int k = 0; k < 4; ++k) page += "q 1 0 0 1 0 " + std::to_string(75 - 25 * k) + " cm " + (k == at ? heavy : "/L") + " Do Q ";
            const std::string pdf = onePage(page, "/XObject << /H 5 0 R /L 6 0 R /N 7 0 R >>", "", objs);
            RenderSetup one;
            one.width = 256;
            one.threads = 1;
            RenderSetup four = one;
            four.threads = 4;
            const Rendered a = render(pdf, one), b = render(pdf, four);
            CHECK(a.px == b.px);
            CHECK_EQ(b.st.firstBand, at);
        }
}

TEST_CASE("render: groups blended point by point draw the same page every time, however little of them fits") {
    // Forms of thin strips, two textures each with sample masks: 24 bytes a texel, 1.5 MB at the least side (256).
    std::string white = "1 1 1 RG 0.25 w", black = "0 0 0 RG 0.25 w";
    for (int i = 0; i < 160; ++i) {
        char seg[64];
        snprintf(seg, sizeof seg, " %.3f 10 m %.3f 90 l", 10.375 + 0.5 * i, 10.375 + 0.5 * i);
        white += seg;
        snprintf(seg, sizeof seg, " %.3f 10 m %.3f 90 l", 10.125 + 0.5 * i, 10.125 + 0.5 * i);
        black += seg;
    }
    const std::string strips = white + " S " + black + " S";
    auto place = [](double s, double x, double y, const std::string& name) {
        char b[96];
        snprintf(b, sizeof b, "q %.3f 0 0 %.3f %.2f %.2f cm /%s Do Q ", s, s, x, y, name.c_str());
        return std::string(b);
    };
    const std::string leaf = "/Type /XObject /Subtype /Form /BBox [0 0 100 100]";
    const std::string group = leaf + " /Group << /S /Transparency /I true >>";
    const std::string blend = "/ExtGState << /D << /BM /Difference >> >>";
    auto sameEveryTime = [&](const std::string& page, size_t budget, const char* what) {
        RenderSetup rs;
        rs.width = 300;
        rs.pointBytes = budget;
        rs.threads = 1;
        const Rendered a = render(page, rs);
        for (int threads : {1, 3, 8})
            for (int bandH : {0, 16}) {
                if (threads == 1 && bandH == 0) continue;  // 'a' itself
                rs.threads = threads;
                rs.bandH = bandH;
                CHECK_MSG(render(page, rs).px == a.px, std::string(what) + ", threads " + std::to_string(threads) + " band " + std::to_string(bandH));
            }
        return a;
    };
    auto mean = [](const Rendered& r, int x0, int y0, int side) {
        double sum = 0;
        for (int y = y0; y < y0 + side; ++y)
            for (int x = x0; x < x0 + side; ++x) sum += R(r.at(x, y));
        return sum / (side * side);
    };
    {
        // One large form and, after it, six small ones at the least side already. Halved once, the large one takes
        // 24 MB and the small ones go over 26 MB; halved again there is room for all.
        std::string in = place(0.9, 5, 5, "A"), res = "/A 6 0 R";
        std::vector<std::string> objs{"", streamObj(leaf, strips)};
        for (int i = 0; i < 6; ++i) {
            const std::string name = "S" + std::to_string(i);
            in += place(0.06, 10 + 14 * i, i % 2 ? 1 : 93, name);
            res += " /" + name + " " + std::to_string(7 + i) + " 0 R";
            objs.push_back(streamObj(leaf, strips));
        }
        objs[0] = streamObj(group + " /Resources << /XObject << " + res + " >> >>", in);
        const std::string page = onePage("0.5 g 0 0 100 100 re f /D gs /G Do", "/XObject << /G 5 0 R >> " + blend, "", objs);
        const Rendered a = sameEveryTime(page, size_t(26) << 20, "second halving");
        CHECK_MSG(std::fabs(mean(a, 100, 100, 100) - 128) < 12, std::to_string(mean(a, 100, 100, 100)));
    }
    {
        // Four groups of their own, each with its form, where two forms fit at the least side: the two smaller groups
        // are blended point by point (grey), the two larger as groups without it (darker), on every thread.
        std::string content = "0.5 g 0 0 100 100 re f /D gs ", res;
        std::vector<std::string> objs;
        const double at[4][3] = {{0.50, 0, 50}, {0.44, 52, 50}, {0.36, 2, 5}, {0.30, 55, 5}};
        for (int i = 0; i < 4; ++i) {
            const std::string name = "G" + std::to_string(i);
            content += place(at[i][0], at[i][1], at[i][2], name);
            res += "/" + name + " " + std::to_string(5 + 2 * i) + " 0 R ";
            objs.push_back(streamObj(group + " /Resources << /XObject << /A " + std::to_string(6 + 2 * i) + " 0 R >> >>", "/A Do"));
            objs.push_back(streamObj(leaf, strips));
        }
        const Rendered a = sameEveryTime(onePage(content, "/XObject << " + res + ">> " + blend, "", objs), (size_t(3) << 20) + 4096, "none fit");
        double m[4];
        for (int i = 0; i < 4; ++i)  // the middle of each
            m[i] = mean(a, int(3 * (at[i][1] + 50 * at[i][0])) - 15, int(3 * (100 - at[i][2] - 50 * at[i][0])) - 15, 30);
        const std::string all = std::to_string(m[0]) + " " + std::to_string(m[1]) + " " + std::to_string(m[2]) + " " + std::to_string(m[3]);
        CHECK_MSG(m[0] < 100 && m[1] < 100, all);
        CHECK_MSG(std::fabs(m[2] - 128) < 14 && std::fabs(m[3] - 128) < 14, all);
    }
}

TEST_CASE("render: paths that go over the same edges very many times draw as edge by edge") {
    // Straight edges between a few points, 70,000 of them: lines across the page, and a walk on a coarse grid that
    // comes back over its own edges and winds both ways. As fills and as clips, under both rules, each different edge
    // drawn once with its count gives what the edges give one by one, but for what those round off. A path that does
    // not repeat its edges, or has a curve, is drawn as ever.
    const int n = kSlowBuild ? 66000 : 70000;
    auto zigzag = [&](int step) {
        std::string c = "0 0 m ";
        for (int i = 0; i < n; ++i) c += std::to_string(i * step % 100) + (i & 1 ? " 100 l " : " 0 l ");
        return c;
    };
    uint32_t seed = 99;
    auto rnd = [&](uint32_t k) { seed = seed * 1664525u + 1013904223u; return int((seed >> 12) % k); };
    std::string walk = "50 50 m ";
    for (int i = 0, x = 50, y = 50; i < n; ++i) {
        x = std::clamp(x + 7 * (rnd(3) - 1), 8, 92);
        y = std::clamp(y + 7 * (rnd(3) - 1), 8, 92);
        walk += std::to_string(x) + " " + std::to_string(y) + (i % 5000 == 4999 ? " m " : " l ");
    }
    std::string once = "0 0 m ";
    for (int i = 0; i < n; ++i) once += std::to_string(rnd(100000) / 1000.0) + " " + std::to_string(rnd(100000) / 1000.0) + " l ";
    struct Case { const char* name; std::string path; bool merged; };
    const std::vector<Case> cases = {{"lines", zigzag(37), true},
                                     {"walk", walk, true},
                                     {"no repeats", once, false},
                                     {"a curve", zigzag(37) + "10 10 20 90 90 20 c ", false}};
    for (const Case& c : cases)
        for (const char* op : {"h 1 0 0 rg f", "h 1 0 0 rg f*", "h W n 1 0 0 rg 0 0 100 100 re f", "h W* n 1 0 0 rg 0 0 100 100 re f"}) {
            const std::string pdf = onePage(c.path + op);
            RenderSetup off;
            off.width = 150;
            off.fastPaths = kFastAll & ~uint32_t(kFastRepeatedEdges);
            const Rendered b = render(pdf, off);
            CHECK_EQ(b.st.mergedFills, uint64_t(0));
            for (int threads : {1, 4}) {
                RenderSetup on = off;
                on.fastPaths = kFastAll;
                on.threads = threads;
                const Rendered a = render(pdf, on);
                const std::string what = std::string(c.name) + ", " + op + ", threads " + std::to_string(threads);
                CHECK_MSG((a.st.mergedFills > 0) == c.merged, what + ": merged " + std::to_string(a.st.mergedFills));
                if (!c.merged) CHECK_MSG(a.px == b.px, what);
                int most = 0;
                for (size_t i = 0; i < a.px.size(); ++i)
                    most = std::max({most, std::abs(R(a.px[i]) - R(b.px[i])), std::abs(G(a.px[i]) - G(b.px[i])), std::abs(B(a.px[i]) - B(b.px[i]))});
                CHECK_MSG(most <= 2, what + ": " + std::to_string(most) + " levels apart");
            }
        }
}

TEST_CASE("render: small forms held by copies of a larger one placed a little larger all get their tiles") {
    // A form of 60 small copies of a three-square form, too large for a tile itself, placed twice: at scale 1, and 3 % larger. The
    // two placements fall in one scale bin, but the small copies in them in two: each gets its tile, drawn once,
    // as when either placement is drawn alone; missed, the second's 60 copies would draw their squares one by one.
    const std::string leaf = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]",
                                       "0 0 1 rg 0 0 40 40 re f 1 0 0 rg 60 0 40 40 re f 0 1 0 rg 0 60 100 40 re f");
    std::string held;
    for (int i = 0; i < 60; ++i)
        held += "q 0.0296 0 0 0.0296 " + std::to_string(i % 10 * 9) + " " + std::to_string(i / 10 * 8) + " cm /L Do Q ";
    const std::string mid = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 50] /Resources << /XObject << /L 6 0 R >> >>", held);
    const auto page = [&](const std::string& content) {
        RenderSetup rs;
        rs.threads = 1;
        return render(onePage(content, "/XObject << /M 5 0 R >>", "", {mid, leaf}), rs);
    };
    const Rendered a = page("q 1 0 0 1 2 2 cm /M Do Q"), b = page("q 1.03 0 0 1.03 2 50 cm /M Do Q"),
                   ab = page("q 1 0 0 1 2 2 cm /M Do Q q 1.03 0 0 1.03 2 50 cm /M Do Q");
    CHECK((a.ok && b.ok && ab.ok));
    CHECK(a.st.pathsDrawn < 60 * 3);  // the copies come from a tile
    CHECK(ab.st.pathsDrawn <= a.st.pathsDrawn + b.st.pathsDrawn);
}

TEST_CASE("render: small forms past the budget of their tiles are drawn the same by any threads and bands") {
    // 40 forms, each a triangle and a thin line of its own colours, 7 units (42 px) across and each placed twice:
    // every one would be drawn once into a tile of 256 px a side (about 480 KB with its reductions), 19 MB in
    // all, past the 8 MB the tiles of a page take. The page decides before its bands which are drawn through a
    // tile (the first met, in its order) and which directly; a thread's bands would otherwise fill the budget in
    // the order they come, and the forms past it would change with the threads and band heights.
    std::vector<std::string> objs;
    std::string xobjs, content;
    for (int i = 0; i < 40; ++i) {
        char body[192];
        snprintf(body, sizeof body, "%.2f %.2f 0.3 rg 0.3 0.2 m 6.7 %.2f l %.2f 6.8 l h f 0 0.2 %.2f RG 0.1 w 0.5 6.5 m 6.5 0.5 l S",
                 i / 40.0, 1 - i / 40.0, 0.5 + 0.1 * (i % 7), 1.0 + 0.1 * (i % 5), i / 40.0);
        objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 7 7]", body));
        xobjs += " /F" + std::to_string(i) + " " + std::to_string(5 + i) + " 0 R";
    }
    for (int k = 0; k < 80; ++k) {  // each form twice: cells k and k + 40 of a grid 10 across, 8 down
        char place[96];
        snprintf(place, sizeof place, "q 1 0 0 1 %d %.1f cm /F%d Do Q ", 10 * (k % 10) + 1, 12.5 * (k / 10) + 1, k % 40);
        content += place;
    }
    const std::string page = onePage(content, "/XObject <<" + xobjs + " >>", "", objs);
    RenderSetup one;
    one.width = 600;
    one.threads = 1;
    const Rendered a = render(page, one);
    CHECK(a.ok);
    for (int threads : {1, 4})
        for (int bandH : {0, 16, 64}) {
            RenderSetup rs = one;
            rs.threads = threads;
            rs.bandH = bandH;
            CHECK_MSG(render(page, rs).px == a.px, "threads " + std::to_string(threads) + " band " + std::to_string(bandH));
        }
}

TEST_CASE("render: a fill of pieces one over another covers their union, however sparse") {
    // Slivers 0.5 wide and 4 tall, leaning a little, one in each cell of 1 x 5, each drawn twice in the same path.
    const auto slivers = [](int times) {
        std::string s;
        for (int row = 0; row < 18; ++row)
            for (int col = 0; col < 90; ++col)
                for (int k = 0; k < times; ++k) {
                    char b[160];
                    const double x = 5 + col + 0.13, y = 5 + row * 5 + 0.21;
                    snprintf(b, sizeof b, "%.2f %.2f m %.2f %.2f l %.2f %.2f l %.2f %.2f l h ", x, y, x + 0.5, y, x + 0.8, y + 4, x + 0.3, y + 4);
                    s += b;
                }
        return s + "f";
    };
    const std::string once = onePage(slivers(1)), twice = onePage(slivers(2));
    const auto ink = [](const Rendered& r) {
        double sum = 0;
        for (int y = 10; y < 90; ++y)
            for (int x = 10; x < 90; ++x) sum += 255 - R(r.at(x, y));
        return sum / (80 * 80 * 255);
    };
    const double a = ink(render(once));
    CHECK_MSG(std::fabs(a - 0.4) < 0.01, std::to_string(a));
    const Rendered two = render(twice);
    CHECK_MSG(std::fabs(ink(two) - a) < 0.02, std::to_string(ink(two)));  // added, 0.8
    for (int threads : {1, 4})
        for (int bandH : {0, 16, 32, 64}) {
            RenderSetup rs;
            rs.threads = threads;
            rs.bandH = bandH;
            CHECK(render(twice, rs).px == two.px);
        }
    // Boxes that overlap by a tenth of a pixel and leave nothing uncovered: still covered whole.
    std::string boxes;
    for (int i = 0; i < 60 * 60; ++i) {
        char b[64];
        snprintf(b, sizeof b, "%.3f %.3f 1.6 1.6 re ", 2.5 + (i % 60) * 1.5, 2.5 + (i / 60) * 1.5);
        boxes += b;
    }
    const Rendered full = render(onePage(boxes + "f"));
    int light = 0;
    for (int y = 12; y < 90; ++y)
        for (int x = 8; x < 88; ++x) light += R(full.at(x, y)) != 0;
    CHECK_EQ(light, 0);
}

TEST_CASE("render: a form without a group ends or replaces the soft mask it is placed under") {
    // /M masks to a half, /Q to a quarter, /N is /None. Each form paints the lower half of the page black under a
    // state of its own; the page then paints the upper half, under /M again.
    const std::string gray = "/Group << /S /Transparency /CS /DeviceGray >>";
    const std::string states = "/ExtGState << /M << /SMask << /S /Luminosity /G 6 0 R >> >> /Q << /SMask << /S /Luminosity /G 7 0 R >> >> "
                               "/N << /SMask /None >> >>";
    const auto form = [](const std::string& more, const std::string& content) {
        return streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] " + more, content);
    };
    const auto draw = [&](const std::string& page, const std::string& f, const std::string& inner, int& low, int& high, int threads = 1) {
        RenderSetup rs;
        rs.threads = threads;
        const Rendered r = render(onePage(page, "/XObject << /F 5 0 R >> " + states, "",
                                          {f, form(gray, "0.5 g 0 0 100 100 re f"), form(gray, "0.25 g 0 0 100 100 re f"), inner}), rs);
        CHECK(r.ok);
        low = R(r.at(50, 75));
        high = R(r.at(50, 25));
    };
    const std::string box = "0 g 0 0 100 50 re f", after = " 0 g 0 50 100 50 re f", none;
    const std::string own = "/Resources << " + states + " >>";
    const auto about = [](int a, int b) { return std::abs(a - b) <= 2; };
    struct Case {
        const char* what;
        std::string page, form, inner;
        int low;
    };
    const Case cases[] = {
        {"ended", "/M gs /F Do" + after, form(own, "/N gs " + box), none, 0},
        {"ended inside q and Q only", "/M gs /F Do" + after, form(own, "q /N gs Q " + box), none, 128},
        {"replaced, not added to", "/M gs /F Do" + after, form(own, "/Q gs " + box), none, 191},
        {"kept", "/M gs /F Do" + after, form(own, box), none, 128},
        {"ended under clips of the page and of the form", "/M gs q 0 0 100 50 re W n /F Do Q" + after,
         form(own, "10 0 80 50 re W n /N gs " + box), none, 0},
        {"ended in a form within the form", "/M gs /F Do" + after, form("/Resources << /XObject << /G 8 0 R >> >>", "/G Do"),
         form(own, "/N gs " + box), 0},
        {"a group is masked whole", "/M gs /F Do" + after, form(own + " /Group << /S /Transparency >>", "/N gs " + box), none, 128},
        {"placed twice", "/M gs /F Do /F Do" + after, form(own, "/N gs " + box), none, 0},
    };
    for (const Case& k : cases)
        for (int threads : {1, 4}) {
            int low = -1, high = -1;
            draw(k.page, k.form, k.inner.empty() ? form("", "") : k.inner, low, high, threads);
            CHECK_MSG(about(low, k.low), std::string(k.what) + ": " + std::to_string(low));
            CHECK_MSG(about(high, 128), std::string(k.what) + ", after it: " + std::to_string(high));
        }
}

TEST_CASE("render: forms under a soft mask that multiply end") {
    // Twelve forms, each placing the next ten times, the last ending the mask: drawn in place they would be 10^12.
    std::vector<std::string> objs = {streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceGray >>",
                                               "0.5 g 0 0 100 100 re f")};
    for (int i = 0; i < 12; ++i) {
        std::string c;
        for (int k = 0; k < 10; ++k) c += "q 0.999 0 0 1 0 0 cm /F Do Q ";
        objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /XObject << /F " + std::to_string(7 + i) + " 0 R >> >>", c));
    }
    objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /ExtGState << /N << /SMask /None >> >> >>",
                             "/N gs 0 g 0 0 1 1 re f"));
    std::string err;
    const auto doc = Document::open(std::make_unique<OwnedBytes>(
        onePage("/M gs /F Do", "/XObject << /F 6 0 R >> /ExtGState << /M << /SMask << /S /Luminosity /G 5 0 R >> >> >>", "", objs)), err, "");
    CHECK(doc);
    if (!doc) return;
    FontStore fonts(LEYENDA_TEST_FONT_DIR);
    ColorStore color(*doc);
    ImageStore images;
    images.color = &color;
    InterpOptions io;
    io.fonts = &fonts;
    io.images = &images;
    io.color = &color;
    PageDL pd;
    interpretPage(*doc, doc->page(0), pd, io);
    CHECK(pd.st.ops > 200'000);  // drawn in place up to the limit
    CHECK(pd.st.ops < 1'000'000);
}

TEST_CASE("render: strips finer than a pixel blended point by point come out near their exact mean") {
    // White and black strokes, abutting, in a form blended with Difference over grey 0.25: a point gives 0.75 on white
    // and 0.25 on black, so the exact pixel is 0.25 + 0.5 x its white fraction, which the strips' phase moves across
    // the columns. The points of each pixel estimate that fraction, the closer the more of them there are. Six widths,
    // one per band of rows, so that no count of points is favoured by strips that fall on its lattice.
    constexpr double kW[] = {0.21, 0.26, 0.29, 0.34, 0.39, 0.43};
    constexpr double kX0 = 10, kX1 = 90;
    std::string strips;  // one path of each colour per band
    for (int b = 0; b < 6; ++b) {
        const double w = kW[b], y0 = 90 - 13 * (b + 1), y1 = y0 + 13;  // band b: rows 13b + 10 to 13b + 23 from the top
        for (int c = 0; c < 2; ++c) {
            char s[96];
            snprintf(s, sizeof s, " %d G %.6f w", 1 - c, w);
            strips += s;
            for (double a = kX0; a + 2 * w <= kX1; a += 2 * w) {
                const double x = a + (c + 0.5) * w;
                snprintf(s, sizeof s, " %.6f %.6f m %.6f %.6f l", x, y0, x, y1);
                strips += s;
            }
            strips += " S";
        }
    }
    const std::vector<std::string> objs = {
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /I true >> /Resources << /XObject << /A 6 0 R >> >>",
                  "/A Do"),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", strips),
    };
    const std::string page = onePage("0.25 g 0 0 100 100 re f /D gs /G Do",
                                     "/XObject << /G 5 0 R >> /ExtGState << /D << /BM /Difference >> >>", "", objs);
    RenderSetup rs;
    rs.width = 100;
    const Rendered r = render(page, rs);
    CHECK(r.ok);
    if (!r.ok) return;
    double err = 0;
    int n = 0;
    for (int b = 0; b < 6; ++b) {
        const double w = kW[b];
        for (int x = 12; x < 86; ++x) {
            double fw = 0;  // white fraction of column [x, x + 1)
            for (double a = kX0; a + 2 * w <= kX1; a += 2 * w) fw += std::max(0.0, std::min(a + w, x + 1.0) - std::max(a, double(x)));
            const double want = (0.25 + 0.5 * fw) * 255;
            for (int y = 13 * b + 13; y < 13 * b + 21; y += 2) {
                err += std::abs(double(r.at(x, y) & 0xff) - want);
                ++n;
            }
        }
    }
    err /= n;
    // 8 x 8 points per pixel miss the exact pixels by 6.2 of 255 on average here, 12 x 12 by 5.4, 16 x 16 by 3.5
    CHECK_MSG(err < 5.8, "mean error " + std::to_string(err));
}

TEST_CASE("render: the textures of forms blended point by point are the same drawn on any threads") {
    // A form blended with Difference over strips finer than a pixel and many small shapes: its texture is drawn in
    // blocks of rows, on as many threads as the page has, and every block must come out as one thread draws it.
    std::string white = "1 1 1 RG 0.25 w", black = "0 0 0 RG 0.25 w", shapes = "0.2 0.6 0.9 rg";
    for (int i = 0; i < 160; ++i) {
        char seg[64];
        snprintf(seg, sizeof seg, " %.3f 10 m %.3f 90 l", 10.375 + 0.5 * i, 10.375 + 0.5 * i);
        white += seg;
        snprintf(seg, sizeof seg, " %.3f 10 m %.3f 90 l", 10.125 + 0.5 * i, 10.125 + 0.5 * i);
        black += seg;
    }
    const std::string strips = white + " S " + black;
    for (int row = 0; row < 40; ++row)
        for (int k = 0; k < 40; ++k) {
            char tri[96];
            const double x = 10 + 2 * k + 0.3 * (row % 3), y = 10 + 2 * row;
            snprintf(tri, sizeof tri, " %.2f %.2f m %.2f %.2f l %.2f %.2f l h", x, y, x + 0.9, y + 0.2, x + 0.4, y + 0.8);
            shapes += tri;
        }
    const std::vector<std::string> objs = {
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /I true >> /Resources << /XObject << /A 6 0 R >> >>",
                  "/A Do"),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", strips + " S" + shapes + " f"),
    };
    const std::string page = onePage("0.5 g 0 0 100 100 re f /D gs /G Do",
                                     "/XObject << /G 5 0 R >> /ExtGState << /D << /BM /Difference >> >>", "", objs);
    RenderSetup one;
    one.width = 300;
    one.threads = 1;
    const Rendered a = render(page, one);
    CHECK(a.ok);
    if (!a.ok) return;
    for (int threads : {2, 3, 8})
        for (int bandH : {0, 16}) {
            RenderSetup o = one;
            o.threads = threads;
            o.bandH = bandH;
            CHECK_MSG(render(page, o).px == a.px, "threads " + std::to_string(threads) + " band " + std::to_string(bandH));
        }
    RenderSetup mean = one;
    mean.pointGroups = false;
    CHECK(render(page, mean).px != a.px);  // blended point by point
}

TEST_CASE("render: groups blended point by point past their work budget are drawn as before") {
    // A form of 100 abutting white and black strips 0.01 wide, each its own command (finer than the pixels of a
    // small form's tile, too), placed 50 x 32 times by a second form, inside a group composited with Difference:
    // each point of the group costs the 100 commands of the form it lands in.
    std::string strips;
    for (int i = 0; i < 50; ++i) {
        char seg[96];
        snprintf(seg, sizeof seg, "1 1 1 RG 0.01 w %.3f 0 m %.3f 1 l S 0 0 0 RG %.3f 0 m %.3f 1 l S ", 0.005 + 0.02 * i,
                 0.005 + 0.02 * i, 0.015 + 0.02 * i, 0.015 + 0.02 * i);
        strips += seg;
    }
    auto grid = [](int nx, int ny) {
        std::string g;
        for (int y = 0; y < ny; ++y)
            for (int x = 0; x < nx; ++x) g += "q 1 0 0 1 " + std::to_string(x) + " " + std::to_string(y) + " cm /L Do Q ";
        return g;
    };
    const std::vector<std::string> objs = {
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 1 1]", strips),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 50 32] /Resources << /XObject << /L 5 0 R >> >>", grid(50, 32)),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 50 32] /Group << /S /Transparency /I true >> /Resources << /XObject << /M 6 0 R >> >>", "/M Do"),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 20 16] /Group << /S /Transparency /I true >> /Resources << /XObject << /M 9 0 R >> >>", "/M Do"),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 20 16] /Resources << /XObject << /L 5 0 R >> >>", grid(20, 16)),
    };
    const std::string res = "/XObject << /G 7 0 R /S 8 0 R >> /ExtGState << /D << /BM /Difference >> >>";
    auto same = [](const Rendered& a, const Rendered& b) { return a.w == b.w && a.h == b.h && a.px == b.px; };
    auto check = [&](int width, const int big[4], const int small[4]) {
        RenderSetup on, off;
        on.width = off.width = width;
        off.pointGroups = false;
        const std::string page = onePage("0.5 g 0 0 100 100 re f /D gs /G Do q 1 0 0 1 60 60 cm /S Do Q", res, "", objs);
        const Rendered a = render(page, on), b = render(page, off);
        bool bigSame = true;
        for (int y = big[1]; y < big[3]; ++y)
            for (int x = big[0]; x < big[2]; ++x) bigSame = bigSame && a.at(x, y) == b.at(x, y);
        CHECK_MSG(bigSame, "width " + std::to_string(width));
        int differ = 0;
        for (int y = small[1]; y < small[3]; ++y)
            for (int x = small[0]; x < small[2]; ++x) differ += a.at(x, y) != b.at(x, y);
        CHECK_MSG(differ * 2 > (small[2] - small[0]) * (small[3] - small[1]), "width " + std::to_string(width) + ": " + std::to_string(differ));
        // The choice depends on the page alone, not on the threads or bands that draw it.
        RenderSetup one = on, many = on;
        one.threads = 1;
        many.threads = 4;
        many.bandH = 16;
        CHECK(same(render(page, one), a));
        CHECK(same(render(page, many), a));
    };
    // At 7 px per unit the large group (350 x 224 px) exceeds the budget of a group and is drawn as before; the
    // small one (140 x 112 px), the same forms at the same scale, is blended point by point.
    const int big7[4] = {5, 481, 345, 695}, small7[4] = {425, 175, 555, 275};
    check(700, big7, small7);
    // Blended point by point, each point of the small group is white or black, so it comes out grey 128: the
    // strips' edges are looked up in the samples they cover, not in their textures' mean colour.
    for (bool thinFull : {false, true}) {
        RenderSetup rs;
        rs.width = 700;
        rs.thinFull = thinFull;
        const Rendered r = render(onePage("0.5 g 0 0 100 100 re f /D gs /G Do q 1 0 0 1 60 60 cm /S Do Q", res, "", objs), rs);
        double sum = 0;
        for (int y = small7[1]; y < small7[3]; ++y)
            for (int x = small7[0]; x < small7[2]; ++x) sum += R(r.at(x, y));
        const double mean = sum / ((small7[2] - small7[0]) * (small7[3] - small7[1]));
        CHECK_MSG(std::fabs(mean - 128) < 12, "thinFull " + std::to_string(thinFull) + ": " + std::to_string(mean));
    }
    // At 5.9 px per unit the large group is within the budget of a group, but with the small one the page's is
    // exceeded: the small one, taken first, is blended point by point, and the large one is drawn as before.
    const int big59[4] = {5, 406, 290, 585}, small59[4] = {359, 147, 467, 231};
    check(590, big59, small59);
}

TEST_CASE("render: zero-length subpaths paint only with round caps") {
    // ISO 32000 8.5.3.2: a degenerate subpath paints a disc with round caps and nothing with butt or square caps.
    for (const char* path : {"50 50 m h", "50 50 m 50 50 l", "50 50 m h 52 50 m h"}) {
        for (int cap = 0; cap < 3; ++cap) {
            Rendered r = render(onePage("0 g 40 w " + std::to_string(cap) + " J " + path + " S"));
            const bool painted = R(r.at(50, 50)) < 10 && R(r.at(50, 35)) < 10;
            CHECK_MSG(painted == (cap == 1), std::string(path) + " with cap " + std::to_string(cap));
        }
    }
    // Zero-length dashes stay the dots of dotted lines with square caps.
    Rendered d = render(onePage("0 g 6 w 2 J [0 20] 0 d 10 50 m 90 50 l S"));
    CHECK(R(d.at(30, 50)) < 10);
    CHECK(R(d.at(40, 50)) > 245);
}

TEST_CASE("render: miter joins are drawn up to the file's limit, however long") {
    // A turn so sharp that its miter is 300 times the line width. With the limit at 600 the miter is drawn and
    // reaches the middle of the page from a vertex 350 units to its left, beyond 100 half widths; with the limit
    // at 150 it is beveled.
    const double ratio = 300, dx = 2000, dy = dx * std::tan(std::asin(1 / ratio));
    char v[160];
    snprintf(v, sizeof v, "%g %.4f m -300 50 l %g %.4f l S", -300 - dx, 50 + dy, -300 - dx, 50 - dy);
    auto darkest = [](const Rendered& r) {  // the miter is a sliver about the middle row
        int m = 255;
        for (int y = 47; y <= 52; ++y) m = std::min(m, R(r.at(50, y)));
        return m;
    };
    Rendered drawn = render(onePage("0 g 4 w 0 j 600 M " + std::string(v)));
    CHECK(darkest(drawn) < 60);
    Rendered beveled = render(onePage("0 g 4 w 0 j 150 M " + std::string(v)));
    CHECK(darkest(beveled) > 245);
    // A thick stroke: the miter covers the page.
    Rendered thick = render(onePage("0 g 80 w 0 j 600 M " + std::string(v)));
    CHECK(R(thick.at(50, 50)) < 10);
}

TEST_CASE("render: colour spaces") {
    Rendered gray = render(onePage("0.5 g 0 0 100 100 re f"));
    CHECK(near(gray.at(50, 50), 128, 128, 128, 2));
    Rendered k = render(onePage("0 0 0 1 k 0 0 100 100 re f"));
    CHECK(R(k.at(50, 50)) < 60);
    RenderSetup naive;
    naive.color.cmyk = ColorOptions::Cmyk::Naive;
    Rendered c = render(onePage("1 0 0 0 k 0 0 100 100 re f"), naive);
    CHECK(near(c.at(50, 50), 0, 255, 255, 1));
    // Separation with an exponential tint transform to DeviceRGB.
    Rendered sep = render(onePage("/CS0 cs 1 scn 0 0 100 100 re f", "/ColorSpace << /CS0 [/Separation /Spot /DeviceRGB "
                                  "<< /FunctionType 2 /Domain [0 1] /C0 [1 1 1] /C1 [0 0 1] /N 1 >>] >>"));
    CHECK(near(sep.at(50, 50), 0, 0, 255, 2));
    // Indexed palette.
    Rendered idx = render(onePage("/CS0 cs 1 sc 0 0 100 100 re f",
                                  "/ColorSpace << /CS0 [/Indexed /DeviceRGB 1 <FF0000 00FF00>] >>"));
    CHECK(near(idx.at(50, 50), 0, 255, 0, 1));
}

TEST_CASE("render: constant alpha from ExtGState") {
    Rendered r = render(onePage("/GS0 gs 0 g 0 0 100 100 re f", "/ExtGState << /GS0 << /ca 0.5 >> >>"));
    CHECK(near(r.at(50, 50), 128, 128, 128, 3));
}

TEST_CASE("render: axial shading") {
    Rendered r = render(onePage("/Sh0 sh", "/Shading << /Sh0 << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0] "
                                           "/Function << /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0 1] /N 1 >> "
                                           "/Extend [true true] >> >>"));
    CHECK(R(r.at(2, 50)) > 240 && B(r.at(2, 50)) < 15);
    CHECK(B(r.at(97, 50)) > 240 && R(r.at(97, 50)) < 15);
    CHECK(std::abs(R(r.at(50, 50)) - 128) < 8);
}

TEST_CASE("render: inline image") {
    // 2 x 2 RGB, nearest-neighbour expanded over the 100 x 100 page (image row 0 is the top).
    static const char kData[] = "\xFF\x00\x00\x00\xFF\x00\x00\x00\xFF\xFF\xFF\x00";
    const std::string content = "q 100 0 0 100 0 0 cm BI /W 2 /H 2 /CS /RGB /BPC 8 ID\n" +
                                std::string(kData, sizeof kData - 1) + "\nEI Q";
    Rendered r = render(onePage(content));
    CHECK(near(r.at(20, 20), 255, 0, 0, 4));
    CHECK(near(r.at(80, 20), 0, 255, 0, 4));
    CHECK(near(r.at(20, 80), 0, 0, 255, 4));
    CHECK(near(r.at(80, 80), 255, 255, 0, 4));
}

TEST_CASE("render: image XObject with Flate and an image mask") {
    std::string gray(16, '\0');
    for (int i = 0; i < 16; ++i) gray[size_t(i)] = char(i < 8 ? 0 : 255);  // 4 x 4: top half black
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 4 /Height 4 /ColorSpace /DeviceGray "
                                      "/BitsPerComponent 8 /Filter /FlateDecode", zlibCompress(gray));
    Rendered r = render(onePage("q 100 0 0 100 0 0 cm /Im0 Do Q", "/XObject << /Im0 5 0 R >>", "", {img}));
    CHECK(near(r.at(50, 10), 0, 0, 0, 4));
    CHECK(near(r.at(50, 90), 255, 255, 255, 4));
    // A stencil mask paints the fill colour where the sample is 0.
    const std::string mask = streamObj("/Type /XObject /Subtype /Image /Width 8 /Height 1 /ImageMask true "
                                       "/BitsPerComponent 1", std::string("\x0F", 1));
    Rendered m = render(onePage("1 0 0 rg q 100 0 0 100 0 0 cm /Im0 Do Q", "/XObject << /Im0 5 0 R >>", "", {mask}));
    CHECK(near(m.at(20, 50), 255, 0, 0, 4));
    CHECK(near(m.at(80, 50), 255, 255, 255, 4));
}

TEST_CASE("render: thin lines in tiny repeated forms keep their true coverage") {
    // A form whose square outline is 0.8 units wide in 1000, drawn 2 500 times 2 px wide: a texture. Widened to
    // a pixel in each copy, the outlines would paint the page nearly black; their true coverage is about 0.3 %.
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 1000 1000]",
                                       "0 0 0 RG 0.8 w 100 100 800 800 re S");
    std::string many;
    for (int y = 0; y < 50; ++y)
        for (int x = 0; x < 50; ++x)
            many += "q 0.002 0 0 0.002 " + std::to_string(x * 2) + " " + std::to_string(y * 2) + " cm /F0 Do Q ";
    Rendered r = render(onePage(many, "/XObject << /F0 5 0 R >>", "", {form}));
    double sum = 0;
    for (int y = 10; y < 90; ++y)
        for (int x = 10; x < 90; ++x) sum += R(r.at(x, y));
    CHECK(sum / (80 * 80) > 240);
    // The same form drawn once, large: its outline, far thinner than a pixel, stays one pixel wide and dark.
    Rendered one = render(onePage("q 0.1 0 0 0.1 0.5 0 cm /F0 Do Q", "/XObject << /F0 5 0 R >>", "", {form}));
    CHECK(R(one.at(10, 50)) < 60);
}

TEST_CASE("render: contents naming one blank stream many times are read once") {
    // 5 000 references to one 4 MB stream of spaces, then a square: 20 GB of white space to read as written,
    // nothing to draw. The square is drawn, and quickly.
    PdfBuilder b;
    std::string refs;
    for (int i = 0; i < 5000; ++i) refs += "4 0 R ";
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 6 0 R >>");
    b.add(streamObj("/Filter /FlateDecode", zlibCompress(std::string(4 << 20, ' '))));
    b.add(streamObj("", "0 0 1 rg 20 20 60 60 re f"));
    b.add("[" + refs + "5 0 R 4 0 R]");
    const auto t0 = std::chrono::steady_clock::now();
    const Rendered r = render(b.build());
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK(r.ok);
    CHECK(s < 10);  // read as written, it takes half a minute or more
    CHECK(near(r.at(50, 50), 0, 0, 255));
    CHECK(near(r.at(10, 10), 255, 255, 255));
}

TEST_CASE("render: contents past the page's budget of decoded bytes are left out and reported") {
    // A square, then one 1 MB stream of "q Q" named 40 times, then another square. With the budget lowered to
    // 16 MB, the first square is drawn, the second is not, and the page says why, read serially or in parallel.
    PdfBuilder b;
    std::string refs;
    for (int i = 0; i < 40; ++i) refs += "5 0 R ";
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 7 0 R >>");
    b.add(streamObj("", "0 0 1 rg 10 10 30 30 re f"));
    std::string qq;
    while (qq.size() < (size_t(1) << 20)) qq += "q Q\n";
    b.add(streamObj("/Filter /FlateDecode", zlibCompress(qq)));
    b.add(streamObj("", "1 0 0 rg 60 60 30 30 re f"));
    b.add("[4 0 R " + refs + "6 0 R]");
    const std::string pdf = b.build();
    leyenda::g_maxPageSaves = ~uint64_t(0);  // 10 million saves: past their own budget
    const Rendered whole = render(pdf);
    CHECK(whole.pd.dropped == 0);
    CHECK(near(whole.at(75, 25), 255, 0, 0));
    leyenda::g_maxPageContent = uint64_t(16) << 20;
    for (const int mode : {2, 1}) {
        const char* how = mode == 1 ? "parallel" : "serial";
        leyenda::g_parLexMode = mode;
        const Rendered r = render(pdf);
        CHECK_MSG(r.ok, how);
        CHECK_MSG((r.pd.dropped & kDropContentSize) != 0, how);
        CHECK_MSG(near(r.at(25, 75), 0, 0, 255), how);
        CHECK_MSG(near(r.at(75, 25), 255, 255, 255), how);
        CHECK_MSG(r.pd.st.contentBytes <= (uint64_t(17) << 20), how);
    }
    leyenda::g_maxPageContent = kMaxPageContent;
    leyenda::g_maxPageSaves = kMaxPageSaves;
    leyenda::g_parLexMode = 0;
    CHECK(droppedNames(kDropContentSize) == "content-size");
}

TEST_CASE("render: a page past its budgets of operators and saves stops at the same operator in parallel") {
    // 400 squares in four colours, a form of ten squares placed 31 times (read once: about 1 350 operators in
    // all), and 33 saves. With the budgets lowered, the page stops part way, and read in segments it stops at the
    // same operator as read at once.
    std::string s;
    for (int i = 0; i < 400; ++i) {
        const std::string x = std::to_string(i % 20 * 5), y = std::to_string(i / 20 * 5);
        s += std::string(i % 4 == 0 ? "1 0 0 rg " : i % 4 == 1 ? "0 0 1 rg " : i % 4 == 2 ? "0 1 0 rg " : "0 g ");
        s += x + " " + y + " 4 4 re f\n";
        if (i % 13 == 0) s += "q 1 0 0 1 " + x + " " + y + " cm /F Do Q\n";
    }
    std::string form;
    for (int k = 0; k < 10; ++k) form += std::to_string(k) + " 0 1 1 re f ";
    const std::string pdf = onePage(s + "q Q q Q 1 1 0 rg 0 0 100 100 re f", "/XObject << /F 5 0 R >>", "",
                                    {streamObj("/Type /XObject /Subtype /Form /BBox [0 0 10 1]", form)});
    const Rendered whole = render(pdf);
    CHECK(whole.pd.dropped == 0);
    struct Budget { uint64_t ops, saves; };
    for (const Budget b : {Budget{777, ~uint64_t(0)}, Budget{~uint64_t(0), 20}, Budget{1200, ~uint64_t(0)}}) {
        leyenda::g_maxPageOps = b.ops;
        leyenda::g_maxPageSaves = b.saves;
        leyenda::g_parLexMode = 2;
        leyenda::g_parInterpMode = 2;
        const Rendered one = render(pdf);
        const std::string what = "budget " + std::to_string(b.ops) + " / " + std::to_string(b.saves);
        CHECK_MSG(one.ok && (one.pd.dropped & kDropContentSize) != 0, what);
        CHECK_MSG(one.px != whole.px, what);
        leyenda::g_parLexMode = 1;
        leyenda::g_parInterpMode = 1;
        for (const uint32_t ops : {3u, 17u, 200u}) {
            leyenda::g_parInterpOps = ops;
            const Rendered par = render(pdf);
            CHECK_MSG(par.ok && par.px == one.px && par.pd.dropped == one.pd.dropped,
                      what + ", " + std::to_string(ops) + " operators a segment");
        }
        leyenda::g_parInterpOps = 0;
    }
    leyenda::g_maxPageOps = kMaxPageOps;
    leyenda::g_maxPageSaves = kMaxPageSaves;
    leyenda::g_parLexMode = leyenda::g_parInterpMode = 0;
}

TEST_CASE("render: forms placing each other twice, forty levels deep, are drawn within the page's budget of work") {
    // Each form draws the next twice, a hair apart: 2^40 copies of the square at the bottom, written in a few KB.
    // Copies past the page's budget of work are left out and reported; the square is there.
    std::vector<std::string> objs;
    const int n = 40;
    for (int i = 0; i < n; ++i)
        objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /XObject << /F " +
                                     std::to_string(6 + i) + " 0 R >> >>",
                                 "q /F Do Q q 1 0 0 1 .00" + std::to_string(i % 9 + 1) + " 0 cm /F Do Q"));
    objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", "0 0 1 rg 20 20 60 60 re f"));
    const auto t0 = std::chrono::steady_clock::now();
    const Rendered r = render(onePage("/F Do", "/XObject << /F 5 0 R >>", "", objs));
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK(r.ok);
    CHECK(s < 30);  // unbounded, it would not end
    CHECK((r.st.dropped & kDropFormDepth) != 0);
    CHECK(near(r.at(50, 50), 0, 0, 255));
    CHECK(near(r.at(10, 10), 255, 255, 255));
}

TEST_CASE("render: forms nested sixty deep, one copy each, are all drawn") {
    // Deep but narrow nesting asks for little work: no level is left out.
    std::vector<std::string> objs;
    const int n = 60;
    for (int i = 0; i < n; ++i)
        objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /XObject << /F " +
                                     std::to_string(6 + i) + " 0 R >> >>",
                                 "/F Do"));
    objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", "0 0 1 rg 20 20 60 60 re f"));
    const Rendered r = render(onePage("/F Do", "/XObject << /F 5 0 R >>", "", objs));
    CHECK(r.ok);
    CHECK((r.st.dropped & kDropFormDepth) == 0);
    CHECK(near(r.at(50, 50), 0, 0, 255));
}

TEST_CASE("render: sub-pixel images in small repeated forms come out as the forms drawn once") {
    // A form 10 px across holding an image 6 px wide and 0.4 px high (a hyphen, as pages that set text as bitmaps
    // in forms draw it) and a square, placed twice: a page that widens thin shapes draws the image a pixel high
    // and dark, as it does for the form drawn once. Through a tile it would be averaged to its 40 % coverage.
    const std::vector<std::string> objs = {
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 10 10] /Resources << /XObject << /Im 6 0 R >> >>",
                  "q 6 0 0 0.4 2 5.3 cm /Im Do Q 0 0 1 rg 1 1 2 2 re f"),
        streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceGray /BitsPerComponent 8",
                  std::string(1, '\0')),
    };
    const Rendered twice = render(onePage("q 1 0 0 1 10 10 cm /F Do Q q 1 0 0 1 50 50 cm /F Do Q", "/XObject << /F 5 0 R >>", "", objs));
    const Rendered once = render(onePage("q 1 0 0 1 10 10 cm /F Do Q", "/XObject << /F 5 0 R >>", "", objs));
    const Rendered moved = render(onePage("q 1 0 0 1 50 50 cm /F Do Q", "/XObject << /F 5 0 R >>", "", objs));
    CHECK((twice.ok && once.ok && moved.ok));
    int darkest = 255;
    for (int y = 0; y < 100; ++y)
        for (int x = 0; x < 100; ++x) {
            const bool first = x < 30 && y > 70, second = x >= 50 && y <= 50;
            if (first) CHECK_MSG(twice.at(x, y) == once.at(x, y), std::to_string(x) + "," + std::to_string(y));
            if (second) CHECK_MSG(twice.at(x, y) == moved.at(x, y), std::to_string(x) + "," + std::to_string(y));
            if (first && x >= 12 && x < 18) darkest = std::min(darkest, R(twice.at(x, y)));
        }
    CHECK(darkest < 60);
}

TEST_CASE("render: form XObject drawn twice") {
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 10 10]", "0 0 1 rg 0 0 10 10 re f");
    Rendered r = render(onePage("/F0 Do 1 0 0 1 50 50 cm /F0 Do", "/XObject << /F0 5 0 R >>", "", {form}));
    CHECK(near(r.at(5, 95), 0, 0, 255));
    CHECK(near(r.at(55, 45), 0, 0, 255));
    CHECK(near(r.at(30, 70), 255, 255, 255));
}

TEST_CASE("render: a function shading is evaluated at each pixel centre's page point, rounded once") {
    // A 100 pt page at 1008 px: pixel (2, 0)'s centre is at page (2.5 * 100 / 1008, 100 - 0.5 * 100 / 1008). The
    // function is white only at exactly that point, as one division gives it; multiplying by an inverted scale
    // lands an ulp away.
    RenderSetup rs;
    rs.width = 1008;
    Rendered r = render(onePage("/S sh", "/Shading << /S << /ShadingType 1 /ColorSpace /DeviceGray /Domain [0 100 0 100] "
                                         "/Function 5 0 R >> >>",
                                "",
                                {streamObj("/FunctionType 4 /Domain [0 100 0 100] /Range [0 1]",
                                           "{ exch 0.24801587301587302 eq exch 99.95039682539682 eq and { 1 } { 0 } ifelse }")}),
                        rs);
    CHECK(r.ok);
    CHECK(R(r.at(2, 0)) == 255);
    CHECK(R(r.at(3, 0)) == 0);
}

TEST_CASE("render: G, RGB and CMYK name colour-space resources outside inline images") {
    const std::string blue = "[/Separation /Ink /DeviceRGB << /FunctionType 2 /Domain [0 1] /C0 [1 1 1] /C1 [0 0 1] /N 1 >>]";
    for (const char* n : {"RGB", "G", "CMYK"}) {
        Rendered r = render(onePage(std::string("/") + n + " cs 1 scn 0 0 100 100 re f",
                                    std::string("/ColorSpace << /") + n + " " + blue + " >>"));
        CHECK(near(r.at(50, 50), 0, 0, 255));
    }
    // With no such resource, the abbreviation still stands for its device space.
    CHECK(near(render(onePage("/RGB cs 0 1 0 scn 0 0 100 100 re f")).at(50, 50), 0, 255, 0));
}

TEST_CASE("render: colorant None never marks the page, whatever its tint transform") {
    const std::string sep = "<< /FunctionType 2 /Domain [0 1] /C0 [1 1 1] /C1 [1 0 0] /N 1 >>";
    const std::string res = "/ColorSpace << /N [/Separation /None /DeviceRGB " + sep + "] /S [/Separation /Spot /DeviceRGB " +
                            sep + "] >> /ExtGState << /H << /ca 0.5 /CA 0.5 >> >>";
    Rendered r = render(onePage("/N cs 1 scn 0 0 50 100 re f /S cs 1 scn 50 0 50 100 re f "
                                "/N CS 1 SCN 10 w 0 20 m 100 20 l S /N cs 1 scn /H gs 0 80 100 10 re f",
                                res));
    CHECK(near(r.at(25, 50), 255, 255, 255));
    CHECK(near(r.at(75, 50), 255, 0, 0));
    CHECK(near(r.at(25, 80), 255, 255, 255));  // the stroke
    CHECK(near(r.at(25, 15), 255, 255, 255));  // after a change of opacity
    // In a knockout group, where opacity 0 still knocks out, None leaves what an earlier member drew.
    Rendered k = render(onePage("/K Do", "/XObject << /K 5 0 R >>", "",
                                {streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /K true >> "
                                           "/Resources << " + res + " >>",
                                           "0 0 1 rg 0 0 100 100 re f /N cs 1 scn 0 0 50 100 re f")}));
    CHECK(near(k.at(25, 50), 0, 0, 255));
}

TEST_CASE("render: a sampled function of thirteen inputs interpolates between its samples") {
    // DeviceN of 13 inks into DeviceGray; each sample is the share of inks at 1, so 0.5 everywhere gives 0.5.
    std::string data(size_t(1) << 13, '\0');
    for (size_t i = 0; i < data.size(); ++i) data[i] = char(255 * std::popcount(unsigned(i)) / 13);
    std::string names, size, domain, tints;
    for (int i = 0; i < 13; ++i) {
        names += " /T" + std::to_string(i);
        size += " 2";
        domain += " 0 1";
        tints += " 0.5";
    }
    Rendered r = render(onePage("/C cs" + tints + " scn 0 0 100 100 re f",
                                "/ColorSpace << /C [/DeviceN [" + names + "] /DeviceGray 5 0 R] >>", "",
                                {streamObj("/FunctionType 0 /Domain [" + domain + "] /Range [0 1] /Size [" + size +
                                               "] /BitsPerSample 8",
                                           data)}));
    CHECK(near(r.at(50, 50), 128, 128, 128, 4));
}

TEST_CASE("render: a DeviceN image of sixteen inks interpolates its tint transform at every pixel") {
    // 16 inputs, 2 samples each: each sample is the share of inks at 1, so a pixel's gray is the mean of its tints.
    // Every pixel is a different colour, so nothing is memoized.
    std::string data(size_t(1) << 16, '\0');
    for (size_t i = 0; i < data.size(); ++i) data[i] = char(255 * std::popcount(unsigned(i)) / 16);
    std::string names, size, domain;
    for (int i = 0; i < 16; ++i) names += " /T" + std::to_string(i), size += " 2", domain += " 0 1";
    const int w = 100;  // one sample a device pixel
    std::string img(size_t(w * w * 16), '\0');
    uint32_t seed = 7;
    for (char& b : img) seed = seed * 1664525u + 1013904223u, b = char(seed >> 24);
    Rendered r = render(onePage("q 100 0 0 100 0 0 cm /I Do Q", "/XObject << /I 6 0 R >>", "",
                                {streamObj("/FunctionType 0 /Domain [" + domain + "] /Range [0 1] /Size [" + size +
                                               "] /BitsPerSample 8",
                                           data),
                                 streamObj("/Type /XObject /Subtype /Image /Width 100 /Height 100 /BitsPerComponent 8 "
                                           "/ColorSpace [/DeviceN [" + names + "] /DeviceGray 5 0 R]",
                                           img)}));
    CHECK(r.ok);
    for (int y : {3, 30, 60})
        for (int x : {5, 33, 58}) {
            const unsigned char* p = reinterpret_cast<const unsigned char*>(img.data()) + size_t((y * w + x) * 16);
            int sum = 0;
            for (int i = 0; i < 16; ++i) sum += p[i];
            const int want = sum / 16;
            CHECK(std::abs(int(R(r.at(x, y))) - want) <= 4);
        }
}

namespace {
// A 400 x 400 grey image of crossed stripes (3 of 7 columns, 2 of 5 rows): its means over a pixel's footprint vary
// with where the footprint's edges fall.
std::string stripes400() {
    std::string img(400 * 400, '\0');
    for (int y = 0; y < 400; ++y)
        for (int x = 0; x < 400; ++x) img[size_t(y * 400 + x)] = char(((x % 7 < 3) != (y % 5 < 2)) ? 30 : 220);
    return img;
}
double stripesMean(double u0, double u1, double v0, double v1) {  // over samples [u0, u1) x [v0, v1)
    auto part = [](int k, double a, double b) { return std::max(0.0, std::min(b, k + 1.0) - std::max(a, double(k))); };
    double s = 0, a = 0;
    for (int y = int(std::floor(v0)); y < int(std::ceil(v1)); ++y)
        for (int x = int(std::floor(u0)); x < int(std::ceil(u1)); ++x) {
            const double wgt = part(x, u0, u1) * part(y, v0, v1);
            s += wgt * (((x % 7 < 3) != (y % 5 < 2)) ? 30 : 220);
            a += wgt;
        }
    return s / a;
}
}  // namespace

TEST_CASE("render: an image drawn eight times smaller or more is reduced exactly to its pixels") {
    // 400 x 400 samples drawn 41.3 x 41.3 px at (20.35, 28.1) from the top: each pixel the exact mean of the samples
    // under it, and the pixels on its edges that mean over the part they cover, on the background.
    const std::string pdf = onePage("q 41.3 0 0 41.3 20.35 30.6 cm /I Do Q", "/XObject << /I 5 0 R >>", "",
                                    {streamObj("/Type /XObject /Subtype /Image /Width 400 /Height 400 /ColorSpace "
                                               "/DeviceGray /BitsPerComponent 8", stripes400())});
    const double x0 = 20.35, y0 = 100 - 71.9, side = 41.3, k = 400 / side;
    for (const uint32_t bits : {uint32_t(kFastAll), uint32_t(kFastAll & ~kFastImageBox)}) {
        RenderSetup rs;
        rs.fastPaths = bits;
        const Rendered r = render(pdf, rs);
        CHECK(r.ok);
        if (!r.ok) return;
        double worst = 0, worstEdge = 0;
        for (int y = 30; y < 68; ++y)
            for (int x = 20; x <= 61; ++x) {
                const double a = std::max(double(x), x0), b = std::min(x + 1.0, x0 + side);
                const double mean = stripesMean((a - x0) * k, (b - x0) * k, (y - y0) * k, (y + 1 - y0) * k);
                const double cover = b - a, want = mean * cover + 255 * (1 - cover);
                const double d = std::fabs(double(G(r.at(x, y))) - want);
                (x == 20 || x == 61 ? worstEdge : worst) = std::max(x == 20 || x == 61 ? worstEdge : worst, d);
            }
        if (bits & kFastImageBox) {
            CHECK_MSG(worst <= 1.0, "inside: " + std::to_string(worst));
            CHECK_MSG(worstEdge <= 1.5, "edges: " + std::to_string(worstEdge));
            CHECK(r.st.imagesDrawn > 0);
        } else {
            CHECK_MSG(worst > 3, "the other way, inside: " + std::to_string(worst));  // what it mends
        }
    }
}

TEST_CASE("render: an image's exact reduction stays whole while other places push it out of the image's cache") {
    // The image keeps the reductions of its last two grids of device pixels. A band drawing from one holds it while
    // other bands, on other threads, reduce the same image for two more places and push it out: what it holds must
    // stay the pixels it was given until it lets go.
    const std::string pdf = onePage("q 41.3 0 0 41.3 20.35 30.6 cm /I Do Q", "/XObject << /I 5 0 R >>", "",
                                    {streamObj("/Type /XObject /Subtype /Image /Width 400 /Height 400 /ColorSpace "
                                               "/DeviceGray /BitsPerComponent 8", stripes400())});
    std::string err;
    auto doc = Document::open(std::make_unique<OwnedBytes>(pdf), err, "");
    CHECK(doc);
    if (!doc) return;
    ColorStore colours(*doc, ColorOptions{});
    ImageStore store;
    RenderSetup rs;
    rs.images = &store;
    rs.doc = doc.get();
    rs.colorStore = &colours;
    const Rendered r = render(pdf, rs);
    CHECK(r.ok);
    CHECK(r.pd.images.size() == 1);
    if (!r.ok || r.pd.images.size() != 1 || !r.pd.images[0]) return;
    ImageEntry& ie = *r.pd.images[0];
    CHECK(ie.boxable());
    const auto grid = [](int x0, int side) {  // the image drawn side x side px at (x0, 10)
        BoxGrid g;
        g.x0 = x0, g.y0 = 10, g.nx = side, g.ny = side;
        g.ua = 400.0 / side, g.ue = -x0 * 400.0 / side;
        g.va = 400.0 / side, g.ve = -10 * 400.0 / side;
        return g;
    };
    const auto held = ie.boxLevel(grid(3, 37));
    CHECK(held);
    if (!held) return;
    const std::vector<uint32_t> was = held->px;
    const int w = held->w, h = held->h;
    CHECK(w == 37);
    CHECK(ie.boxLevel(grid(50, 41)));
    CHECK(ie.boxLevel(grid(7, 29)));  // the first grid is now out of the image's two
    CHECK(held->w == w);
    CHECK(held->h == h);
    CHECK(held->px == was);
    const auto again = ie.boxLevel(grid(3, 37));  // made again: the same pixels
    CHECK(again);
    if (again) CHECK(again->px == was);
}

TEST_CASE("render: an image drawn many times far smaller than its samples is the same as each copy drawn alone") {
    // 25 copies of an 800 x 800 image of noise, 44 px across, each at its own fraction of a pixel. One ends where a
    // band of the page does (64 rows down), and has nothing to draw in the next.
    std::string noise(800 * 800 * 3, '\0');
    uint32_t seed = 11;
    for (char& b : noise) seed = seed * 1664525u + 1013904223u, b = char(seed >> 24);
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 800 /Height 800 /ColorSpace /DeviceRGB "
                                      "/BitsPerComponent 8", noise);
    std::vector<std::string> copies;
    for (int i = 0; i < 25; ++i)
        copies.push_back("q 11.03 0 0 11.03 " + std::to_string(i % 5 * 20 + 4 + i * 0.0137) + " " +
                         std::to_string(i / 5 * 20 + 4 + i % 5 * 0.0291) + " cm /I Do Q ");
    std::string all;
    for (int i = 0; i < 25; ++i) all += copies[size_t(i * 7 % 25)];  // not from one end of the page to the other
    RenderSetup rs;
    rs.width = 400;
    rs.threads = 4;
    const Rendered whole = render(onePage(all, "/XObject << /I 5 0 R >>", "", {img}), rs);
    CHECK(whole.ok);
    if (!whole.ok) return;
    for (int i = 0; i < 25; ++i) {
        const Rendered one = render(onePage(copies[size_t(i)], "/XObject << /I 5 0 R >>", "", {img}), rs);
        int off = 0;
        const int x0 = i % 5 * 80, y0 = 320 - i / 5 * 80;
        for (int y = y0; y < y0 + 80; ++y)
            for (int x = x0; x < x0 + 80; ++x) off += whole.at(x, y) != one.at(x, y);
        CHECK_MSG(one.ok && off == 0, "copy " + std::to_string(i) + ": " + std::to_string(off) + " pixels");
    }
    // Its samples decoded once for all the copies, and once a band at most where their levels would take too much:
    // the same pixels. In a form and in a group too.
    CHECK_MSG(whole.st.imagePasses == 1, std::to_string(whole.st.imagePasses) + " passes");
    RenderSetup tight = rs;
    tight.threads = 2;
    tight.imageBoxBytes = 550000;  // under what the 25 take, and over what those of two bands do
    const Rendered cut = render(onePage(all, "/XObject << /I 5 0 R >>", "", {img}), tight);
    CHECK_MSG(cut.ok && cut.px == whole.px, "a band at a time");
    CHECK_MSG(cut.st.imagePasses > 1 && cut.st.imagePasses <= 7, std::to_string(cut.st.imagePasses) + " passes a band at a time");
    // Only a few of a band's at a time: made for the draws that come next in it.
    RenderSetup few = rs;
    few.threads = 2;
    few.imageBoxBytes = 320000;
    const Rendered bits = render(onePage(all, "/XObject << /I 5 0 R >>", "", {img}), few);
    CHECK_MSG(bits.ok && bits.px == whole.px, "a few at a time");
    CHECK_MSG(bits.st.imagePasses > 7 && bits.st.imagePasses <= 14, std::to_string(bits.st.imagePasses) + " passes a few at a time");
    // Samples that cannot be read a row at a time.
    std::string hex;
    for (char b : noise) hex += "0123456789abcdef"[uint8_t(b) >> 4], hex += "0123456789abcdef"[uint8_t(b) & 15];
    const std::string coded = streamObj("/Type /XObject /Subtype /Image /Width 800 /Height 800 /ColorSpace /DeviceRGB "
                                        "/BitsPerComponent 8 /Filter /ASCIIHexDecode", hex + ">");
    for (const RenderSetup& how : {rs, few}) {
        const Rendered r = render(onePage(all, "/XObject << /I 5 0 R >>", "", {coded}), how);
        CHECK_MSG(r.ok && r.px == whole.px, "read whole, budget " + std::to_string(how.imageBoxBytes));
    }
    for (const char* group : {"", " /Group << /S /Transparency /I true /K true >>"}) {
        const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /XObject << "
                                           "/I 5 0 R >> >>" + std::string(group), all);
        const std::string pdf = onePage("/F Do", "/XObject << /F 6 0 R >>", "", {img, form});
        const Rendered in = render(pdf, rs);
        // (a group's own layer may round the edges of the copies otherwise than the page does)
        const Rendered as = *group ? render(pdf, tight) : whole;
        CHECK_MSG(in.ok && as.ok && in.px == as.px, std::string("in a form") + group);
        CHECK_MSG(in.st.imagePasses == 1, std::to_string(in.st.imagePasses) + " passes in a form" + group);
    }
}

TEST_CASE("render: many images drawn once, far smaller than their samples, are decoded once each") {
    // However little the budget of the page: each is no more than the image keeps anyway.
    std::string content, names;
    std::vector<std::string> images;
    for (int i = 0; i < 12; ++i) {
        content += "q 100 0 0 100 " + std::to_string(i * 0.1) + " 0 cm /I" + std::to_string(i) + " Do Q ";
        names += " /I" + std::to_string(i) + " " + std::to_string(5 + i) + " 0 R";
        images.push_back(streamObj("/Type /XObject /Subtype /Image /Width 2000 /Height 2000 /ColorSpace /DeviceGray "
                                   "/BitsPerComponent 8", std::string(2000 * 2000, char(20 + 5 * i))));
    }
    RenderSetup rs;
    rs.width = 200;
    rs.imageBoxBytes = 1000;
    const Rendered r = render(onePage(content, "/XObject <<" + names + " >>", "", images), rs);
    CHECK(r.ok && G(r.at(100, 100)) == 75);
    CHECK_MSG(r.st.imagePasses == 12, std::to_string(r.st.imagePasses) + " passes");
}

TEST_CASE("render: images reduced exactly that abut leave no seam between them") {
    // Two flat images side by side, the edge between them at x = 50.45, both reduced 10 times or more: the pixel they
    // share takes the one colour on the samples each covers, with nothing of the white page between them.
    const std::string flat(1000 * 400, char(80));
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 1000 /Height 400 /ColorSpace /DeviceGray "
                                      "/BitsPerComponent 8", flat);
    const std::string pdf = onePage("q 40.15 0 0 40 10.3 30 cm /I Do Q q 39.2 0 0 40 50.45 30 cm /I Do Q",
                                    "/XObject << /I 5 0 R >>", "", {img});
    const Rendered r = render(pdf);
    CHECK(r.ok);
    if (!r.ok) return;
    CHECK(r.st.imagesDrawn >= 2);
    for (int y = 35; y < 65; y += 7) {
        CHECK_MSG(std::abs(int(G(r.at(50, y))) - 80) <= 1, "between them: " + std::to_string(G(r.at(50, y))));
        CHECK_MSG(std::abs(int(G(r.at(10, y))) - int(std::lround(0.7 * 80 + 0.3 * 255))) <= 1,
                  "left edge: " + std::to_string(G(r.at(10, y))));
        CHECK(G(r.at(30, y)) == 80);
    }
}

TEST_CASE("render: images the exact reduction does not take draw as before") {
    // Reduced under eight times, with a soft mask, and turned: the other paths' pixels, byte for byte.
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 400 /Height 400 /ColorSpace /DeviceGray "
                                      "/BitsPerComponent 8", stripes400());
    const std::string masked = streamObj("/Type /XObject /Subtype /Image /Width 400 /Height 400 /ColorSpace /DeviceGray "
                                         "/BitsPerComponent 8 /SMask 5 0 R", stripes400());
    for (const char* content : {"q 80.3 0 0 80.3 10.2 10.6 cm /I Do Q", "q 30.3 0 0 30.3 10.2 10.6 cm /M Do Q",
                                "q 21.4 21.4 -21.4 21.4 50.2 20.6 cm /I Do Q"}) {
        const std::string pdf = onePage(content, "/XObject << /I 5 0 R /M 6 0 R >>", "", {img, masked});
        RenderSetup on, off;
        off.fastPaths = kFastAll & ~kFastImageBox;
        const Rendered a = render(pdf, on), b = render(pdf, off);
        CHECK_MSG(a.ok && b.ok && a.px == b.px, content);
    }
}

TEST_CASE("render: copies of a group smaller than a few pixels keep the colours of what they hold") {
    // A group of fine stripes blended with Difference over a red half, 900 copies of it 3 px across: each pixel
    // shows the mean of what a copy holds, as the same page drawn 8 times larger and reduced shows it.
    std::string stripes = "1 0 0 rg 0 0 5 10 re f /D gs 0 0 1 rg";
    for (int i = 0; i < 40; ++i) stripes += " " + std::to_string(i * 0.25) + " 0 0.125 10 re f";
    std::string page;
    for (int y = 0; y < 30; ++y)
        for (int x = 0; x < 30; ++x)
            page += "q 0.3 0 0 0.3 " + std::to_string(5 + x * 3) + " " + std::to_string(5 + y * 3) + " cm /F Do Q ";
    const std::string pdf =
        onePage(page, "/XObject << /F 5 0 R >>", "",
                {streamObj("/Type /XObject /Subtype /Form /BBox [0 0 10 10] /Group << /S /Transparency /I true >> "
                           "/Resources << /ExtGState << /D << /BM /Difference >> >> >>",
                           stripes)});
    RenderSetup one, big;
    one.pointGroups = big.pointGroups = false;
    one.thinFull = big.thinFull = false;  // thin shapes keep their true coverage
    big.width = 800;
    const Rendered a = render(pdf, one), b = render(pdf, big);
    CHECK((a.ok && b.ok));
    if (!a.ok || !b.ok) return;
    double signedSum = 0, absSum = 0;
    int n = 0;
    for (int y = 6; y < 94; ++y)
        for (int x = 6; x < 94; ++x)
            for (int k = 0; k < 24; k += 8) {
                double m = 0;
                for (int j = 0; j < 8; ++j)
                    for (int i = 0; i < 8; ++i) m += (b.at(8 * x + i, 8 * y + j) >> k) & 0xff;
                const double d = double((a.at(x, y) >> k) & 0xff) - m / 64;
                signedSum += d, absSum += std::fabs(d), ++n;
            }
    const std::string got = "signed " + std::to_string(signedSum / n) + " mean " + std::to_string(absSum / n);
    CHECK_MSG(std::fabs(signedSum / n) < 0.5, got);
    CHECK_MSG(absSum / n < 3.0, got);
}

TEST_CASE("render: text with a substituted standard font") {
    const std::string res = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>";
    Rendered r = render(onePage("BT /F1 40 Tf 10 30 Td (HI) Tj ET", res));
    CHECK(r.st.glyphsDrawn >= 2);
    int dark = 0;
    for (int y = 20; y < 75; ++y)
        for (int x = 5; x < 70; ++x) dark += R(r.at(x, y)) < 64;
    CHECK(dark > 150);
    // Rendering mode 3 (invisible) draws nothing.
    Rendered inv = render(onePage("BT /F1 40 Tf 3 Tr 10 30 Td (HI) Tj ET", res));
    int marks = 0;
    for (uint32_t p : inv.px) marks += p != 0xffffffffu;
    CHECK_EQ(marks, 0);
}

TEST_CASE("render: glyphs smaller than a pixel keep their ink wherever they fall") {
    const std::string res = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>";
    // 100 glyphs of about 2/3 px, each inside one pixel (offset 0.15) or across a pixel edge (offset 0.6): the
    // same ink either way.
    auto page = [&](double dx) {
        std::string c = "BT /F1 1.2 Tf ";
        for (int j = 0; j < 10; ++j)
            for (int i = 0; i < 10; ++i)
                c += "1 0 0 1 " + std::to_string(10 + 8 * i + dx) + " " + std::to_string(10 + 8 * j + dx) + " Tm (o) Tj ";
        return onePage(c + "ET", res);
    };
    auto ink = [](const Rendered& r) {
        long n = 0;
        for (uint32_t p : r.px) n += 255 - R(p);
        return n;
    };
    Rendered in = render(page(0.15)), across = render(page(0.6));
    CHECK(in.st.glyphsDrawn >= 100);
    const long a = ink(in), b = ink(across);
    CHECK(a > 500);
    CHECK(std::abs(a - b) * 50 < a);  // within 2 %
    // Inside one pixel, all of a glyph's ink is in that pixel.
    long inCells = 0;
    for (int j = 0; j < 10; ++j)
        for (int i = 0; i < 10; ++i) inCells += 255 - R(in.at(10 + 8 * i, 100 - (10 + 8 * j) - 1));
    CHECK_EQ(inCells, a);
}

TEST_CASE("render: glyph runs off one baseline, and runs sharing a matrix") {
    const std::string res =
        "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /SansTest /FirstChar 72 /LastChar 72 /Widths [500] >> >>";
    auto inkIn = [](const Rendered& r, int x0, int y0, int x1, int y1) {
        int n = 0;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) n += R(r.at(x, y)) < 128;
        return n;
    };
    // Text turned 90 degrees: the glyph origins differ in y, so the run keeps its pairs. Each H lands
    // further up the page along one column.
    Rendered v = render(onePage("BT /F1 20 Tf 0 1 -1 0 60 5 Tm (HHHH) Tj ET", res));
    CHECK(v.st.glyphsDrawn >= 4);
    for (int k = 0; k < 4; ++k) {  // device y runs down: the k-th H sits about 10 px above the previous one
        const int yb = 94 - 10 * k;
        CHECK(inkIn(v, 44, yb - 8, 62, yb) > 20);
        CHECK_EQ(inkIn(v, 44, yb - 10, 62, yb - 8), 0);  // the gap between two glyphs
    }
    CHECK_EQ(inkIn(v, 0, 0, 42, 100), 0);
    CHECK_EQ(inkIn(v, 63, 0, 100, 100), 0);
    CHECK_EQ(inkIn(v, 0, 0, 100, 50), 0);
    // Two strings at one size and the same rotation share one run matrix: both are drawn where they belong.
    Rendered h = render(onePage("BT /F1 20 Tf 10 70 Td (HH) Tj 0 -50 Td (HH) Tj ET", res));
    for (int yb : {16, 66})
        for (int x0 : {11, 21}) {  // two H, 10 px apart, with a 2 px gap
            CHECK(inkIn(h, x0, yb, x0 + 8, yb + 14) > 25);
            CHECK_EQ(inkIn(h, x0 + 8, yb, x0 + 10, yb + 14), 0);
        }
    CHECK_EQ(inkIn(h, 31, 0, 100, 100), 0);
    CHECK_EQ(inkIn(h, 0, 31, 100, 65), 0);
}

TEST_CASE("render: page rotation and crop box") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 100] /Rotate 90 /Contents 4 0 R >>");
    b.add(streamObj("", "1 0 0 rg 0 0 20 100 re f"));
    Rendered r = render(b.build());
    CHECK_EQ(r.w, 100);
    CHECK_EQ(r.h, 200);
    CHECK(near(r.at(50, 5), 255, 0, 0));      // the left strip ends up at the top
    CHECK(near(r.at(50, 195), 255, 255, 255));
    Rendered c = render(onePage("1 0 0 rg 50 50 50 50 re f", "", "/CropBox [50 50 100 100]"));
    CHECK_EQ(c.w, 100);
    CHECK(near(c.at(50, 50), 255, 0, 0));
}

TEST_CASE("render: Brotli-compressed content") {
    // "1 0 0 rg 10 10 30 30 re f / 0 0 1 rg 50 50 30 30 re f", quality 11 (reference encoder)
    const uint8_t br[] = {
        0xa1, 0x68, 0x03, 0x80, 0xe3, 0x4c, 0xb0, 0x63, 0x21, 0xe6, 0x27, 0x50, 0x40, 0x7e, 0xd9, 0x08, 0x95, 0x9e,
        0x31, 0x35, 0x66, 0x0d, 0x02, 0x53, 0xa2, 0xb0, 0x61, 0x62, 0x66, 0xe4, 0xe4, 0x59, 0x99, 0x02, 0x38, 0xe4,
        0xf8, 0xc0, 0x90, 0xb4, 0xa5, 0x9a, 0x43, 0x05, 0x40, 0x13, 0x5c, 0x84, 0x74, 0xb9, 0x00, 0x23, 0x26, 0xe6,
        0xbb, 0x40, 0x53, 0xa4, 0xe6, 0x1b, 0x6c, 0xea, 0x01};
    const std::string data(reinterpret_cast<const char*>(br), sizeof br);
    for (const char* filter : {"/Filter /BrotliDecode", "/Filter [/Br]"}) {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R >>");
        b.add(streamObj(filter, data));
        Rendered r = render(b.build());
        CHECK(r.ok);
        CHECK(near(r.at(25, 75), 255, 0, 0));
        CHECK(near(r.at(65, 35), 0, 0, 255));
        CHECK(near(r.at(90, 10), 255, 255, 255));
    }
}

TEST_CASE("render: page boxes given by any two opposite corners") {
    // MediaBox [0 100 200 0] is the same page as [0 0 200 100]; CropBox [100 100 50 50] as [50 50 100 100].
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [200 100 0 0] /Contents 4 0 R >>");
    b.add(streamObj("", "1 0 0 rg 0 0 20 100 re f"));
    Rendered r = render(b.build());
    CHECK(r.ok);
    CHECK_EQ(r.w, 100);
    CHECK_EQ(r.h, 50);
    CHECK(near(r.at(5, 25), 255, 0, 0));
    CHECK(near(r.at(50, 25), 255, 255, 255));
    Rendered c = render(onePage("1 0 0 rg 50 50 50 50 re f", "", "/CropBox [100 100 50 50]"));
    CHECK_EQ(c.w, 100);
    CHECK(near(c.at(50, 50), 255, 0, 0));
}

TEST_CASE("render: CID widths out of range are skipped") {
    // W entries with CIDs beyond 65535, negative or not finite: the valid ones still apply.
    const std::string font =
        "<< /Type /Font /Subtype /Type0 /BaseFont /X /Encoding /Identity-H /DescendantFonts [6 0 R] >>";
    const std::string cid = "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /X /CIDSystemInfo << /Registry (Adobe) "
                            "/Ordering (Identity) /Supplement 0 >> /DW 500 "
                            "/W [9007199254740993 [100] -5 [200] 1e400 9e15 300 70000 80000 400 1 [700] 2 5 600] >>";
    Rendered r = render(onePage("BT /F1 10 Tf 10 50 Td <00010002> Tj ET", "/Font << /F1 5 0 R >>", "", {font, cid}));
    CHECK(r.ok);
}

TEST_CASE("render: compacted display list renders like the raw one") {
    std::string content = "0 g 0.7 w ";
    for (int i = 0; i < 40; ++i) {
        const double a = i * 2.3;
        content += std::to_string(5 + a) + " 5 m " + std::to_string(30 + a) + " 95 " + std::to_string(60 - a / 2) +
                   " 10 95 " + std::to_string(50 + a / 3) + " c S ";
    }
    content += "1 0 0 rg 20 20 m 80 30 l 50 80 l h f";
    RenderSetup raw, packed;
    raw.compact = false;
    raw.width = packed.width = 400;
    Rendered a = render(onePage(content), raw);
    Rendered c = render(onePage(content), packed);
    CHECK_EQ(a.px.size(), c.px.size());
    int maxd = 0;
    for (size_t i = 0; i < a.px.size() && i < c.px.size(); ++i)
        for (int s = 0; s < 24; s += 8) maxd = std::max(maxd, std::abs(int((a.px[i] >> s) & 255) - int((c.px[i] >> s) & 255)));
    CHECK(maxd <= 8);
    CHECK(c.pd.bytes() < a.pd.bytes());
}

TEST_CASE("render: thread count does not change the output") {
    std::string content;
    for (int i = 0; i < 30; ++i)
        content += std::to_string(i / 30.0) + " 0.3 0.6 rg " + std::to_string(i * 3) + " " + std::to_string(i * 2) +
                   " 40 30 re f ";
    RenderSetup one, many;
    one.threads = 1;
    many.threads = 8;
    one.width = many.width = 333;
    Rendered a = render(onePage(content), one);
    Rendered b = render(onePage(content), many);
    CHECK(a.px == b.px);
}

TEST_CASE("render: a long command list gives the same output on one thread and on several") {
    // Overlapping fills in changing colours, with clips in between: any change of order in a band shows.
    std::string content = "q ";
    char buf[96];
    for (int i = 0; i < 140000; ++i) {
        if (i % 20000 == 19999) {
            snprintf(buf, sizeof buf, "Q q %d %d 60 70 re W n ", (i / 20000) * 5, (i / 20000) * 3);
            content += buf;
        }
        snprintf(buf, sizeof buf, "%.2f %.2f %.2f rg %d %d %d %d re f ", (i % 7) / 7.0, (i % 11) / 11.0,
                 (i % 13) / 13.0, (i * 37) % 97, (i * 53) % 89, 1 + i % 9, 1 + i % 5);
        content += buf;
    }
    content += "Q";
    for (bool index : {true, false}) {
        RenderSetup one, many;
        one.threads = 1;
        many.threads = 8;
        one.index = many.index = index;
        one.width = many.width = 333;
        Rendered a = render(onePage(content), one);
        Rendered b = render(onePage(content), many);
        CHECK(a.ok);
        CHECK(a.px == b.px);
    }
}

TEST_CASE("render: buffers reused across frames of different sizes keep the output") {
    std::string content = "0.2 w ";
    for (int i = 0; i < 40; ++i)
        content += std::to_string(i / 40.0) + " 0.4 0.7 rg " + std::to_string(i * 2.3) + " " + std::to_string(i * 1.7) +
                   " m " + std::to_string(97 - i) + " " + std::to_string(20 + i) + " l " + std::to_string(i) +
                   " 95 l h f 0 0 0 RG " + std::to_string(i * 2.5) + " 0 m 100 " + std::to_string(i * 2.5) + " l S ";
    RenderSetup a, b, one;
    a.width = 333; b.width = 1000; one.width = 333;
    a.threads = b.threads = 8;
    one.threads = 1;
    Rendered first = render(onePage(content), a);
    render(onePage(content), b);  // larger frame in between: worker buffers grow, then are reused
    Rendered again = render(onePage(content), a);
    Rendered single = render(onePage(content), one);
    CHECK(first.px == again.px);
    CHECK(first.px == single.px);
}

TEST_CASE("render: annotations without an appearance are drawn from their entries") {
    const std::string annots =
        "/Annots [5 0 R 6 0 R 7 0 R 8 0 R 9 0 R 10 0 R 11 0 R 12 0 R]";
    const std::vector<std::string> objs = {
        // 5: highlight, quads in the common order (upper-left, upper-right, lower-left, lower-right)
        "<< /Type /Annot /Subtype /Highlight /Rect [10 80 40 90] /C [1 1 0] /QuadPoints [10 90 40 90 10 80 40 80] >>",
        // 6: square, red border, no fill
        "<< /Type /Annot /Subtype /Square /Rect [55 55 95 95] /C [1 0 0] /BS << /W 2 >> >>",
        // 7: free text in blue Helvetica
        "<< /Type /Annot /Subtype /FreeText /Rect [10 50 50 66] /Contents (HHHH) /DA (/Helv 12 Tf 0 0 1 rg) >>",
        // 8: ink, blue
        "<< /Type /Annot /Subtype /Ink /Rect [8 8 42 42] /C [0 0 1] /BS << /W 3 >> /InkList [[10 10 40 40]] >>",
        // 9: line, green
        "<< /Type /Annot /Subtype /Line /Rect [58 8 92 42] /C [0 1 0] /L [60 10 90 40] /BS << /W 3 >> >>",
        // 10: hidden: not drawn
        "<< /Type /Annot /Subtype /Square /Rect [0 0 6 6] /F 2 /C [1 0 0] /IC [1 0 0] >>",
        // 11: a link: never drawn without an appearance
        "<< /Type /Annot /Subtype /Link /Rect [0 94 6 100] /C [1 0 0] >>",
        // 12: no colour: a line with nothing to draw
        "<< /Type /Annot /Subtype /Line /Rect [0 40 10 50] /L [0 45 10 45] >>",
    };
    Rendered r = render(onePage("", "", annots, objs));
    CHECK(r.ok);
    CHECK(r.pd.st.annots >= 5);
    // Highlight: yellow (multiplied over white).
    const uint32_t hl = r.at(25, 15);
    CHECK((R(hl) > 230 && G(hl) > 230 && B(hl) < 40));
    // Square: red on its border, white inside.
    const uint32_t sb = r.at(56, 25), si = r.at(75, 25);
    CHECK((R(sb) > 200 && G(sb) < 60 && B(sb) < 60));
    CHECK(si == 0xffffffffu);
    // Free text: blue glyphs inside its rectangle.
    int blue = 0;
    for (int y = 34; y < 50; ++y)
        for (int x = 10; x < 50; ++x) blue += B(r.at(x, y)) > 150 && R(r.at(x, y)) < 100;
    CHECK(blue > 20);
    // Ink: blue along the diagonal; line: green along its diagonal.
    CHECK((B(r.at(25, 75)) > 150 && R(r.at(25, 75)) < 100));
    CHECK((G(r.at(75, 75)) > 150 && R(r.at(75, 75)) < 100));
    // Hidden square, link and the colourless line leave the page white.
    CHECK(r.at(3, 97) == 0xffffffffu);
    CHECK(r.at(3, 3) == 0xffffffffu);
    CHECK(r.at(5, 55) == 0xffffffffu);
}

TEST_CASE("render: form fields drawn from their values") {
    // Page objects: 5 a text field whose appearance is stale (a red box), 6 a text field without one, 7 a combo
    // box without one, 8 the stale appearance, 9 Helvetica in the form's resources.
    auto pdf = [](bool need) {
        PdfBuilder b;
        b.add(std::string("<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R 6 0 R 7 0 R] ") +
              "/DR << /Font << /Helv 9 0 R >> >> /DA (/Helv 0 Tf 0 g)" + (need ? " /NeedAppearances true" : "") +
              " >> >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Annots [5 0 R 6 0 R 7 0 R] >>");
        b.add(streamObj("", ""));
        b.add("<< /Type /Annot /Subtype /Widget /FT /Tx /T (a) /V (HHHH) /Rect [5 75 95 95] /AP << /N 8 0 R >> >>");
        b.add("<< /Type /Annot /Subtype /Widget /FT /Tx /T (b) /V (HHHH) /Rect [5 45 95 65] >>");
        b.add("<< /Type /Annot /Subtype /Widget /FT /Ch /Ff 131072 /T (c) /V (m) /Opt [[(s) (Small)] [(m) (HHHH)]] "
              "/Rect [5 15 95 35] >>");
        b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 90 20]", "1 0 0 rg 0 0 90 20 re f"));
        b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>");
        return b.build();
    };
    auto dark = [](const Rendered& r, int y0, int y1) {
        int n = 0;
        for (int y = y0; y < y1; ++y)
            for (int x = 5; x < 95; ++x) n += R(r.at(x, y)) < 100 && G(r.at(x, y)) < 100 && B(r.at(x, y)) < 100;
        return n;
    };
    const Rendered keep = render(pdf(false)), redraw = render(pdf(true));
    CHECK(keep.ok);
    CHECK(redraw.ok);
    // Without /NeedAppearances the field's own appearance is drawn; with it, the value is.
    CHECK((R(keep.at(50, 15)) > 200 && G(keep.at(50, 15)) < 60));
    CHECK(dark(keep, 5, 25) == 0);
    CHECK(redraw.at(50, 15) != keep.at(50, 15));
    CHECK(dark(redraw, 5, 25) > 20);
    // Fields without an appearance show their values either way: the text, and the combo's display text.
    for (const Rendered* r : {&keep, &redraw}) {
        CHECK(dark(*r, 35, 55) > 20);
        CHECK(dark(*r, 65, 85) > 20);
    }
}

TEST_CASE("render: check boxes whose appearances cannot be drawn are drawn from the field when the form asks for it") {
    // 5 checked, its appearance a stream without a BBox; 6 unchecked, its /Off entry a name; 7 checked with a
    // proper appearance (a red box), kept. Each box has a blue border and a light grey background (/MK).
    auto pdf = [](bool need) {
        PdfBuilder b;
        b.add(std::string("<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R 6 0 R 7 0 R]") +
              (need ? " /NeedAppearances true" : "") + " >> >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Annots [5 0 R 6 0 R 7 0 R] >>");
        b.add(streamObj("", ""));
        const std::string mk = " /MK << /BC [0 0 1] /BG [0.9 0.9 0.9] >> /BS << /W 2 >> ";
        b.add("<< /Type /Annot /Subtype /Widget /FT /Btn /T (a) /V /Yes /AS /Yes /Rect [10 60 40 90]" + mk +
              "/AP << /N << /Yes 8 0 R /Off /Off >> >> >>");
        b.add("<< /Type /Annot /Subtype /Widget /FT /Btn /T (b) /AS /Off /Rect [60 60 90 90]" + mk +
              "/AP << /N << /Yes 8 0 R /Off /Off >> >> >>");
        b.add("<< /Type /Annot /Subtype /Widget /FT /Btn /T (c) /V /Yes /AS /Yes /Rect [10 10 40 40]" + mk +
              "/AP << /N << /Yes 9 0 R >> >> >>");
        b.add(streamObj("", "0 0 0.4 rg 0 0 30 30 re f"));
        b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 30 30]", "1 0 0 rg 0 0 30 30 re f"));
        return b.build();
    };
    const Rendered keep = render(pdf(false)), redraw = render(pdf(true));
    CHECK(keep.ok);
    CHECK(redraw.ok);
    auto blue = [](uint32_t c) { return B(c) > 200 && R(c) < 60 && G(c) < 60; };
    auto grey = [](uint32_t c) { return R(c) > 215 && R(c) < 240 && G(c) > 215 && B(c) > 215; };
    // Without /NeedAppearances the broken ones draw nothing; the proper one is drawn either way.
    CHECK(keep.at(25, 11) == 0xffffffffu);
    CHECK(keep.at(75, 11) == 0xffffffffu);
    for (const Rendered* r : {&keep, &redraw}) CHECK((R(r->at(25, 75)) > 200 && G(r->at(25, 75)) < 60));
    // With it, both broken ones get their frame, and only the checked one a mark.
    CHECK(blue(redraw.at(25, 10)));
    CHECK(blue(redraw.at(75, 10)));
    CHECK(grey(redraw.at(65, 25)));
    CHECK(grey(redraw.at(77, 25)));
    int mark = 0;
    for (int y = 14; y < 36; ++y)
        for (int x = 14; x < 36; ++x) mark += R(redraw.at(x, y)) < 100 && G(redraw.at(x, y)) < 100;
    CHECK(mark > 10);
}

TEST_CASE("render: XFA documents show their static fallback") {
    // The page's own content (a black bar) and an AcroForm field drawn from its value; the XFA packet is not laid
    // out. 'only': a dynamic form that asks for XFA rendering (/NeedsRendering) and keeps the page as it is.
    auto pdf = [](bool only) {
        PdfBuilder b;
        b.add(std::string("<< /Type /Catalog /Pages 2 0 R ") + (only ? "/NeedsRendering true " : "") +
              "/AcroForm << /Fields [5 0 R] /XFA 6 0 R /DA (/Helv 0 Tf 0 g) >> >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Annots [5 0 R] >>");
        b.add(streamObj("", "0 g 5 80 90 10 re f"));
        b.add("<< /Type /Annot /Subtype /Widget /FT /Tx /T (a) /V (HHHH) /Rect [5 30 95 50] >>");
        b.add(streamObj("", "<xdp:xdp xmlns:xdp=\"http://ns.adobe.com/xdp/\"><template/></xdp:xdp>"));
        return b.build();
    };
    for (bool only : {false, true}) {
        const Rendered r = render(pdf(only));
        CHECK(r.ok);
        CHECK((R(r.at(50, 15)) < 40 && G(r.at(50, 15)) < 40 && B(r.at(50, 15)) < 40));  // rows from the top
        int dark = 0;
        for (int y = 50; y < 70; ++y)
            for (int x = 5; x < 95; ++x) dark += R(r.at(x, y)) < 100 && G(r.at(x, y)) < 100 && B(r.at(x, y)) < 100;
        CHECK(dark > 20);
        CHECK(R(r.at(50, 35)) == 255);
    }
}

TEST_CASE("render: NoRotate annotations stay upright on turned pages, about their upper-left corner") {
    for (int flags : {16, 0}) {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Rotate 90 /Contents 4 0 R /Annots [5 0 R] >>");
        b.add(streamObj("", ""));
        b.add("<< /Type /Annot /Subtype /Square /F " + std::to_string(flags) +
              " /Rect [10 20 50 30] /AP << /N 6 0 R >> >>");
        b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 40 10]", "1 0 0 rg 0 0 40 10 re f"));
        const Rendered r = render(b.build());
        CHECK(r.ok);
        int x0 = 100, y0 = 100, x1 = -1, y1 = -1;
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 100; ++x)
                if (R(r.at(x, y)) > 200 && G(r.at(x, y)) < 60) x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
        // The Rect's upper-left corner (10, 30) is at (30, 10) on the turned page.
        if (flags) CHECK((x0 == 30 && y0 == 10 && x1 == 69 && y1 == 19));  // 40 across, 10 down
        else CHECK((x0 == 20 && y0 == 10 && x1 == 29 && y1 == 49));        // turned with the page
    }
}

namespace {

// A page drawn as separations (overprint simulated), 100 x 100 px, y down.
struct Separated {
    std::vector<uint32_t> px = std::vector<uint32_t>(100 * 100, 0xffffffffu);
    bool overprint = false;
    size_t planes = 0;
    uint32_t at(int x, int y) const { return px[size_t(y) * 100 + size_t(x)]; }
};

Separated separate(const std::string& pdf, bool overprint = true) {
    Separated r;
    std::string err;
    auto doc = Document::open(std::make_unique<OwnedBytes>(pdf), err, "");
    if (!doc || doc->pageCount() == 0) return r;
    FontStore fonts(LEYENDA_TEST_FONT_DIR);
    ColorStore color(*doc);
    ImageStore images;
    images.color = &color;
    InterpOptions io;
    io.fonts = &fonts;
    io.images = &images;
    io.color = &color;
    io.compact = true;
    io.overprint = overprint;
    const Page pg = doc->page(0);
    PageDL pd;
    if (!interpretPage(*doc, pg, pd, io)) return r;
    r.overprint = pd.overprint;
    Separations seps;
    if (!buildSeparations(*doc, pg, pd, io, seps)) return r;
    r.planes = seps.planes.size();
    const Viewport vp = fitViewport(pd, 0, 100, 0);
    RasterOptions ro;
    drawSeparations(seps, seps.toRGB ? *seps.toRGB : color.deviceCmyk(), vp, r.px.data(), ro, nullptr);
    return r;
}

bool near(uint32_t a, uint32_t b, int tol = 3) {
    for (int k = 0; k < 24; k += 8)
        if (std::abs(int(a >> k & 0xff) - int(b >> k & 0xff)) > tol) return false;
    return true;
}

}  // namespace

TEST_CASE("render: a page blending in an ICC-based CMYK space shows its colours through that space's profile") {
    // The page group blends in a CMYK profile unlike the DeviceCMYK conversion, and a small square is drawn in
    // Multiply, so the page is drawn on the inks of that space. On the left, colour in that profile (bottom) and
    // DeviceGray black (top); on the right, an RGB colour (top) and DeviceCMYK (bottom).
    const std::vector<uint8_t> prof = test::cmykProfile(96, 70);
    const std::string icc = streamObj("/N 4", std::string(prof.begin(), prof.end()));
    const std::string res = "/ColorSpace << /CS0 [/ICCBased 5 0 R] >> /ExtGState << /GS1 << /BM /Multiply >> >>";
    const std::string group = "/Group << /S /Transparency /CS [/ICCBased 5 0 R] >>";
    const std::string colours = "/CS0 cs 0.31 0.08 0.09 0 scn 0 0 50 50 re f 0 g 0 50 50 50 re f "
                                "0.55 0.6 0.5 rg 50 50 50 50 re f 0.1 0.3 0.2 0.1 k 50 0 50 50 re f ";
    const std::string square = "q /GS1 gs /CS0 cs 0 0 0 0.1 scn 45 45 10 10 re f Q";
    const Separated blended = separate(onePage(colours + square, res, group, {icc}), false);
    // The same colours drawn plainly: each as the page shows it without blending in the CMYK space.
    const Rendered plain = render(onePage(colours, res, "", {icc}));
    const Rendered black = render(onePage("/CS0 cs 0 0 0 1 scn 0 0 100 100 re f", res, "", {icc}));
    CHECK(plain.ok);
    CHECK(black.ok);
    CHECK(near(blended.at(20, 80), plain.at(20, 80), 1));  // colour in the profile: as the profile shows it
    CHECK(near(blended.at(20, 20), black.at(20, 20), 1));  // DeviceGray black: that profile's black ink
    CHECK(near(blended.at(80, 20), plain.at(80, 20), 3));  // RGB and DeviceCMYK: their own colours, near enough
    CHECK(near(blended.at(80, 80), plain.at(80, 80), 3));
    CHECK(!near(plain.at(20, 80), render(onePage("0.31 0.08 0.09 0 k 0 0 100 100 re f")).at(20, 80), 10));  // a profile unlike DeviceCMYK
}

TEST_CASE("render: overprint simulated with separations") {
    // Squares of 30 units, each starting with cyan: (A) magenta overprinted in mode 0, (B) magenta in mode 1,
    // (C) white in mode 1, (D) a spot (Gold) overprinted, (E) the spot knocking out, (F) DeviceGray black
    // overprinted, (G) cyan through a luminosity soft mask, white on the left and black on the right, (H) white
    // knocking out with mode 1 still set.
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << /ExtGState << "
          "/O0 << /OP true /op true /OPM 0 >> /O1 << /OP true /op true /OPM 1 >> /N << /OP false /op false >> "
          "/SM << /SMask << /S /Luminosity /G 6 0 R >> >> >> "
          "/ColorSpace << /Gold [/Separation /Gold /DeviceCMYK 5 0 R] >> >> >>");
    b.add(streamObj("",
                    "1 0 0 0 k 0 70 30 30 re f /O0 gs 0 1 0 0 k 0 70 30 30 re f /N gs "
                    "1 0 0 0 k 35 70 30 30 re f /O1 gs 0 1 0 0 k 35 70 30 30 re f /N gs "
                    "1 0 0 0 k 70 70 30 30 re f /O1 gs 0 0 0 0 k 70 70 30 30 re f /N gs "
                    "1 0 0 0 k 0 35 30 30 re f /O0 gs /Gold cs 1 scn 0 35 30 30 re f /N gs "
                    "1 0 0 0 k 35 35 30 30 re f /Gold cs 1 scn 35 35 30 30 re f "
                    "1 0 0 0 k 70 35 30 30 re f /O0 gs 0 g 70 35 30 30 re f /N gs "
                    "q /SM gs 1 0 0 0 k 0 0 30 30 re f Q "
                    "1 0 0 0 k 35 0 30 30 re f /O1 gs /N gs 0 0 0 0 k 35 0 30 30 re f"));
    b.add("<< /FunctionType 2 /Domain [0 1] /C0 [0 0 0 0] /C1 [0 0.3 1 0] /N 1 >>");
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceGray >>",
                    "1 g 0 0 15 30 re f 0 g 15 0 15 30 re f"));
    const Separated r = separate(b.build());
    CHECK(r.overprint);
    CHECK(r.planes == 5);  // C, M, Y, K and Gold
    const CmykGrid& g = CmykGrid::reference();
    CHECK(near(r.at(15, 15), g.toRGBA(0, 255, 0, 0)));     // A: mode 0 paints every process ink: magenta
    CHECK(near(r.at(50, 15), g.toRGBA(255, 255, 0, 0)));   // B: mode 1 keeps the cyan: blue
    CHECK(near(r.at(85, 15), g.toRGBA(255, 0, 0, 0)));     // C: white paints nothing in mode 1
    CHECK(near(r.at(15, 50), g.toRGBA(255, 77, 255, 0)));  // D: gold over cyan
    CHECK(near(r.at(50, 50), g.toRGBA(0, 77, 255, 0)));    // E: gold alone
    CHECK(near(r.at(85, 50), g.toRGBA(0, 0, 0, 255)));     // F: grey paints the process inks
    CHECK(near(r.at(7, 85), g.toRGBA(255, 0, 0, 0)));      // G: cyan where the mask is white
    CHECK(r.at(22, 85) == 0xffffffffu);                    //    nothing where it is black
    CHECK(r.at(50, 85) == 0xffffffffu);                    // H: the mode applies only while overprinting
}

TEST_CASE("render: overprint simulation keeps RGB colours") {
    // RGB content becomes inks that the page's CMYK conversion turns back into the same colour: (A) a green fill,
    // (B) a 1 x 1 RGB image, (C) a mid grey, (D) a dark blue; all with an overprinting cyan square elsewhere.
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << /ExtGState << "
          "/O << /OP true /op true /OPM 1 >> >> /XObject << /I 5 0 R >> >> >>");
    b.add(streamObj("", "0.2 0.6 0.3 rg 0 70 30 30 re f q 30 0 0 30 35 70 cm /I Do Q "
                        "0.5 0.5 0.5 rg 70 70 30 30 re f 0.2 0.25 0.5 rg 0 35 30 30 re f "
                        "/O gs 1 0 0 0 k 70 0 30 30 re f"));
    b.add(streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceRGB",
                    std::string("\xc8\x78\x32", 3)));
    const Separated r = separate(b.build());
    CHECK(r.overprint);
    auto rgb = [](int R, int G, int B) { return 0xff000000u | uint32_t(B) << 16 | uint32_t(G) << 8 | uint32_t(R); };
    CHECK(near(r.at(15, 15), rgb(51, 153, 77), 4));   // A
    CHECK(near(r.at(50, 15), rgb(200, 120, 50), 4));  // B
    CHECK(near(r.at(85, 15), rgb(128, 128, 128), 4)); // C
    CHECK(near(r.at(15, 50), rgb(51, 64, 128), 4));   // D
}

TEST_CASE("render: overprint simulated for images") {
    // Cyan squares under a 1 x 1 image: (A) Gold (a spot) overprinted, (B) DeviceCMYK magenta overprinted (images
    // paint every process ink, whatever the overprint mode), (C) an inline Gold image overprinted, (D) an indexed
    // image over Gold overprinted (only the spot ink).
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << /ExtGState << "
          "/O << /OP true /op true /OPM 1 >> /O0 << /OP true /OPM 0 >> >> /ColorSpace << /Gold [/Separation /Gold /DeviceCMYK 5 0 R] >> "
          "/XObject << /G 6 0 R /M 7 0 R /I 8 0 R >> >> >>");
    b.add(streamObj("", "1 0 0 0 k 0 70 30 30 re f 35 70 30 30 re f 70 70 30 30 re f 0 35 30 30 re f /O gs "
                        "q 30 0 0 30 0 70 cm /G Do Q q 30 0 0 30 35 70 cm /M Do Q "
                        "q 30 0 0 30 70 70 cm BI /W 1 /H 1 /BPC 8 /CS /Gold ID \xff EI Q "
                        "q 30 0 0 30 0 35 cm /I Do Q"));
    b.add("<< /FunctionType 2 /Domain [0 1] /C0 [0 0 0 0] /C1 [0 0.3 1 0] /N 1 >>");
    b.add(streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /BitsPerComponent 8 "
                    "/ColorSpace [/Separation /Gold /DeviceCMYK 5 0 R]", std::string("\xff", 1)));
    b.add(streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceCMYK",
                    std::string("\x00\xff\x00\x00", 4)));
    b.add(streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /BitsPerComponent 8 "
                    "/ColorSpace [/Indexed [/Separation /Gold /DeviceCMYK 5 0 R] 0 <ff>]", std::string("\x00", 1)));
    const Separated r = separate(b.build());
    CHECK(r.planes == 5);
    const CmykGrid& g = CmykGrid::reference();
    CHECK(near(r.at(15, 15), g.toRGBA(255, 77, 255, 0)));  // A: gold over cyan
    CHECK(near(r.at(50, 15), g.toRGBA(0, 255, 0, 0)));     // B: magenta replaces the cyan
    CHECK(near(r.at(85, 15), g.toRGBA(255, 77, 255, 0)));  // C: the inline image, as A
    CHECK(near(r.at(15, 50), g.toRGBA(255, 77, 255, 0)));  // D: the indexed image, as A
}

TEST_CASE("render: separations without overprint draw cyan, magenta and yellow in one pass, spots on their own") {
    // No overprinted paint: the planes drawn together (overprint not simulated) give the page the planes drawn one
    // by one give, process inks and a spot alike.
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << "
          "/ColorSpace << /Gold [/Separation /Gold /DeviceCMYK 5 0 R] >> >> >>");
    b.add(streamObj("", "0.2 0.4 0.6 0.1 k 0 0 60 60 re f 0 0 0 0.8 k 40 40 60 60 re f "
                        "/Gold cs 0.7 scn 20 20 60 30 re f 1 0.5 0 0 k 50 0 50 20 re f"));
    b.add("<< /FunctionType 2 /Domain [0 1] /C0 [0 0 0 0] /C1 [0 0.3 1 0] /N 1 >>");
    const std::string pdf = b.build();
    const Separated one = separate(pdf, false), each = separate(pdf, true);
    CHECK(one.planes == 5);
    CHECK(each.planes == 5);
    CHECK(one.px == each.px);
    CHECK(one.at(10, 90) != 0xffffffffu);  // ink was drawn
    CHECK(one.at(50, 65) != one.at(10, 90));  // the spot changes the page
}

namespace pixelmath {
#include "raster/rkernels_scalar.inc"
}  // namespace pixelmath

TEST_CASE("render: a page layer is unpremultiplied by table, and its opaque pixels are copied") {
    const uint8_t* un = pixelmath::unpremultiplyTable();
    int bad = 0;
    for (uint32_t a = 1; a < 256; ++a)
        for (uint32_t v = 0; v < 256; ++v)
            if (un[a * 256 + v] != std::min(255u, (v * 255u + a / 2) / a)) ++bad;
    CHECK_EQ(bad, 0);
    // At alpha 255 a channel unpremultiplies to itself, and source-over at alpha 1 stores the colour: the pixel of a
    // page layer, or of a Normal group drawn at full opacity, is the result whatever was under it. The same holds
    // down to alpha 254 (0.996), not at 253.
    const uint32_t colours[] = {0xff000000u, 0xffffffffu, 0xff123456u, 0xff80ff01u, 0xfffe0102u};
    const uint32_t unders[] = {0xffffffffu, 0xff000000u, 0xff7f7f7fu, 0xff20c040u};
    for (uint32_t sv : colours) {
        const uint8_t* u = un + 255 * 256;
        const uint32_t c = uint32_t(u[sv & 0xff]) | uint32_t(u[(sv >> 8) & 0xff]) << 8 | uint32_t(u[(sv >> 16) & 0xff]) << 16;
        CHECK_EQ(c, sv & 0xffffffu);
        for (uint32_t under : unders) {
            uint32_t d1 = under, d2 = under, d3 = under, d4 = under;
            pixelmath::blend(d1, c, 255 / 255.f);
            pixelmath::blendOpaque(d2, c, 255 / 255.f);
            pixelmath::blend(d3, c, 254 / 255.f);
            pixelmath::blendOpaque(d4, c, 254 / 255.f);
            CHECK_EQ(d1, sv);
            CHECK_EQ(d2, sv);
            CHECK_EQ(d3, sv);
            CHECK_EQ(d4, sv);
        }
    }
    uint32_t d = 0xffffffffu;
    pixelmath::blendOpaque(d, 0x000000u, 253 / 255.f);
    CHECK(d != 0xff000000u);  // under 0.996 the paper still shows
}

TEST_CASE("color: a CMYK grid made on first use") {
    auto fn = [](const uint16_t* in, uint8_t* out, size_t n) {
        for (size_t i = 0; i < n; ++i)
            for (int k = 0; k < 3; ++k) out[3 * i + k] = uint8_t(((65535 - in[4 * i + k]) >> 8) * (65535 - in[4 * i + 3]) / 65535);
    };
    std::shared_ptr<CmykGrid> now = CmykGrid::fromBatch(fn);
    int calls = 0;
    std::shared_ptr<CmykGrid> later = CmykGrid::deferred([&](uint8_t* nodes) {
        ++calls;
        CmykGrid::fillBatch(fn, nodes);
        return true;
    });
    CHECK(calls == 0);  // nothing made until asked
    bool same = true;
    for (uint32_t v = 0; v < 256; v += 17) same = same && later->toRGBA(v, 255 - v, v / 2, 40) == now->toRGBA(v, 255 - v, v / 2, 40);
    CHECK(same);
    CHECK(later->toRGBAf(0.3f, 0.1f, 0.7f, 0.2f) == now->toRGBAf(0.3f, 0.1f, 0.7f, 0.2f));
    CHECK(calls == 1);
    // a conversion that fails: the built-in table
    std::shared_ptr<CmykGrid> failed = CmykGrid::deferred([](uint8_t*) { return false; });
    CHECK(failed->toRGBA(10, 200, 30, 0) == CmykGrid::reference().toRGBA(10, 200, 30, 0));
}

TEST_CASE("color: a CMYK conversion's inverse given by its profile") {
    std::shared_ptr<CmykGrid> g = CmykGrid::naive();
    // black generation of its own: black from red, cyan from blue, nothing else
    // (magenta: the intent, in eighths)
    g->setInverse([](int intent, const uint16_t* in, uint16_t* out, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            out[4 * i] = in[3 * i + 2];
            out[4 * i + 1] = uint16_t(intent * 65535 / 8);
            out[4 * i + 2] = 0;
            out[4 * i + 3] = in[3 * i];
        }
    });
    float k[4];
    g->fromRGB(0.5f, 0.2f, 0.25f, k);
    CHECK(std::abs(k[0] - 0.25f) < 0.01f && std::abs(k[1] - 0.125f) < 0.01f && k[2] == 0 && std::abs(k[3] - 0.5f) < 0.01f);
    CHECK(int(g->inkFromRGB(0xff4000ffu, 0)) == 0x40 && int(g->inkFromRGB(0xff4000ffu, 3)) == 0xff);
    // each intent its own table
    g->fromRGB(0.5f, 0.2f, 0.25f, k, 2);
    CHECK(std::abs(k[1] - 0.25f) < 0.01f);
    CHECK(int(g->inkFromRGB(0xff4000ffu, 1, 0)) == 0 && int(g->inkFromRGB(0xff4000ffu, 1, 3)) == 0x60);
}

TEST_CASE("render: hostile content streams") {
    const char* cases[] = {
        "q q q q q q q q q q q q q q q q q q q q q q q q q q q q q q q q q q q q q q q q 0 g 0 0 1 1 re f",
        "Q Q Q Q 0 g 0 0 10 10 re f",
        "1e30 w 1 j 10 10 m 50 90 l 90 10 l S 3e38 w 10 10 m 50 50 l 90 12 l S",
        "1e308 1e308 1e308 1e308 re f 0 0 m 1e38 -1e38 l S",
        "0 0 0 0 0 0 cm 0 g 0 0 100 100 re f",
        "BT /F9 12 Tf (no font) Tj ET /X9 Do /Sh9 sh /GS9 gs",
        "BI /W 100000 /H 100000 /CS /RGB /BPC 8 ID \x01\x02 EI",
        "BI /W 1000000000000000 /H 1000000000000000 /CS /CMYK /BPC 1000000000000000 ID \x01\x02 EI",
        "BI /W 4294967296 /H 4294967297 /CS /RGB /BPC 16 ID \x01\x02 EI 0 g 0 0 1 1 re f",
        "[ [ [ [ ( << >> ) ] ] 0 g",
        "10 10 m 20 20 l 30 c v y W* n f B b* S s",
        "1 0 0 rg 0 0 100 100 re f 0 w 1e-30 0 0 1e-30 0 0 cm 0 0 1 1 re S",
    };
    for (const char* c : cases) {
        Rendered r = render(onePage(c));
        CHECK(r.ok);
    }
    // A form that draws itself.
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 10 10] /Resources << /XObject << /F0 5 0 R >> >>",
                                       "/F0 Do 0 g 0 0 1 1 re f");
    Rendered r = render(onePage("/F0 Do", "/XObject << /F0 5 0 R >>", "", {form}));
    CHECK(r.ok);
}

// The CPU levels this machine runs that have a rasterizer build of their own.
static std::vector<cpu::Level> rasterLevels() {
    std::vector<cpu::Level> out;
    for (cpu::Level l : {cpu::kNeon, cpu::kSse41, cpu::kAvx2, cpu::kAvx512})
        if (cpu::supports(l) && rk::kernels(l)) out.push_back(l);
    std::printf("  raster: %d levels besides the portable one\n", int(out.size()));
    return out;
}

TEST_CASE("render: SIMD kernels match the scalar reference") {
    std::string content = "0.2 w ";
    for (int i = 0; i < 25; ++i) {
        const double a = i * 3.7;
        content += std::to_string(0.1 + i * 0.03) + " 0.5 " + std::to_string(1 - i * 0.03) + " rg " +
                   std::to_string(5 + a) + " " + std::to_string(3 + a / 2) + " m " + std::to_string(95 - a / 3) + " " +
                   std::to_string(20 + a) + " " + std::to_string(40 + a / 4) + " 97 " + std::to_string(10 + a / 5) +
                   " 60 c h " + (i % 2 ? "f* " : "f ");
        content += "0 0 0 RG " + std::to_string(a) + " 0 m " + std::to_string(100 - a) + " 100 l S ";
    }
    content += "/GS0 gs 0 0 1 rg 13.3 17.7 60.1 50.9 re f q 20 20 40 40 re W n 1 0 0 rg 0 0 100 100 re f Q ";
    // Under a non-rectangular clip (an anti-aliased mask): a filled span, thin strokes and an even-odd fill.
    content += "q 50 5 m 95 50 l 50 95 l 5 50 l h W n 0 0.6 0 rg 0 0 100 100 re f 0.3 0 0.7 RG 0.4 w ";
    for (int i = 0; i < 12; ++i) content += std::to_string(i * 8.3) + " 0 m " + std::to_string(100 - i * 6.1) + " 100 l S ";
    content += "0.9 0.5 0 rg 10 10 m 90 30 l 20 90 l h 15 15 m 85 85 l 70 10 l h f* Q";
    const std::string res = "/ExtGState << /GS0 << /ca 0.37 >> >>";
    for (cpu::Level l : rasterLevels())
        for (int width : {100, 333, 1000}) {
            RenderSetup vec, ref;
            vec.width = ref.width = width;
            ref.simd = false;
            cpu::setLimit(l);
            Rendered a = render(onePage(content, res), vec);
            cpu::setLimit(cpu::kTop);
            Rendered b = render(onePage(content, res), ref);
            CHECK_MSG(a.px == b.px, "level " + std::to_string(int(l)) + " width " + std::to_string(width));
        }
}

TEST_CASE("render: axis-aligned images give the portable result at every CPU level") {
    // Noise images (so every fraction and channel matters): RGB, a soft mask of the same size, a 1-bit stencil.
    uint32_t seed = 12345;
    auto noise = [&](size_t n) {
        std::string s(n, '\0');
        for (char& c : s) {
            seed = seed * 1664525u + 1013904223u;
            c = char(seed >> 24);
        }
        return s;
    };
    const std::string rgb = noise(37 * 23 * 3), alpha = noise(37 * 23), big = noise(301 * 203 * 3), bits = noise(5 * 40);
    for (size_t k = 0; k < alpha.size() / 3; ++k) const_cast<char&>(alpha[k]) = '\xff';  // a run of opaque samples
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 37 /Height 23 /ColorSpace /DeviceRGB "
                                      "/BitsPerComponent 8", rgb);
    const std::string smask = streamObj("/Type /XObject /Subtype /Image /Width 37 /Height 23 /ColorSpace /DeviceGray "
                                        "/BitsPerComponent 8", alpha);
    const std::string soft = streamObj("/Type /XObject /Subtype /Image /Width 37 /Height 23 /ColorSpace /DeviceRGB "
                                       "/BitsPerComponent 8 /SMask 6 0 R", rgb);
    const std::string large = streamObj("/Type /XObject /Subtype /Image /Width 301 /Height 203 /ColorSpace /DeviceRGB "
                                        "/BitsPerComponent 8", big);
    const std::string stencil = streamObj("/Type /XObject /Subtype /Image /Width 40 /Height 40 /ImageMask true "
                                          "/BitsPerComponent 1", bits);
    const std::string res = "/XObject << /A 5 0 R /B 7 0 R /M 8 0 R /S 9 0 R >> /ExtGState << /H << /ca 0.6 >> >>";
    const std::string content =
        "0.2 0.5 0.8 rg 0 0 100 100 re f 1 1 0 rg 20 20 60 30 re f "
        "q 61.3 0 0 37.7 3.2 5.1 cm /A Do Q "            // upscaled
        "q 40 0 0 30 55.5 60.25 cm /B Do Q "             // soft mask: partial alpha
        "q /H gs 50 0 0 40 30 30 cm /A Do Q "            // constant alpha
        "q 0 45 -35 0 95 2 cm /A Do Q "                  // turned 90 degrees
        "q 9.7 0 0 6.3 70 10 cm /M Do Q "                // reduced
        "q 50 50 m 90 60 l 60 95 l 20 70 l h W n 80 0 0 80 10 10 cm /B Do Q "  // under a clip mask
        "q 0.8 0.1 0.1 rg 33 0 0 33 5 60 cm /S Do Q "    // stencil
        "q 25.3 0 0 15.1 70.4 80.2 cm /B Do Q "          // soft mask, reduced (at 100 px wide)
        "q 0.1 0.6 0.3 rg 25.5 0 0 25.5 60.2 30.7 cm /S Do Q";  // stencil, reduced (at 100 px wide)
    for (cpu::Level l : rasterLevels())
        for (int width : {100, 333, 1000}) {
            RenderSetup vec, ref;
            vec.width = ref.width = width;
            ref.simd = false;
            cpu::setLimit(l);
            Rendered a = render(onePage(content, res, "", {img, smask, soft, large, stencil}), vec);
            cpu::setLimit(cpu::kTop);
            Rendered b = render(onePage(content, res, "", {img, smask, soft, large, stencil}), ref);
            CHECK(a.ok);
            CHECK(a.st.imagesDrawn >= 9);
            CHECK_MSG(a.px == b.px, "level " + std::to_string(int(l)) + " width " + std::to_string(width));
        }
}

TEST_CASE("render: blending rounds to the nearest") {
    // Black at half opacity (128/255 once stored) over white: 255 - 128 = 127 exactly; truncation gave 126.
    for (bool simd : {true, false}) {
        RenderSetup rs;
        rs.simd = simd;
        Rendered r = render(onePage("/G gs 0 g 0 0 100 100 re f", "/ExtGState << /G << /ca 0.5 >> >>"), rs);
        CHECK(r.ok);
        CHECK_MSG((r.at(50, 50) & 0xff) == 127, std::to_string(r.at(50, 50) & 0xff));
    }
}

TEST_CASE("render: paint repeated at low opacity reaches its colour") {
    // Sixty fills at 10% opacity leave 0.9^60 (0.2%) of what was under them: the colour itself, within a level,
    // going lighter and going darker (rounding alone stops where a step is under half a level).
    for (bool simd : {true, false})
        for (const char* under : {"0 g", "1 g"}) {
            std::string content = std::string(under) + " 0 0 100 100 re f /G gs 0.5 g ";
            for (int i = 0; i < 60; ++i) content += "0 0 100 100 re f ";
            RenderSetup rs;
            rs.simd = simd;
            Rendered r = render(onePage(content, "/ExtGState << /G << /ca 0.1 >> >>"), rs);
            Rendered ref = render(onePage("0.5 g 0 0 100 100 re f"), rs);
            CHECK(r.ok);
            CHECK_MSG(std::abs(int(r.at(50, 50) & 0xff) - int(ref.at(50, 50) & 0xff)) <= 1,
                      std::string(under) + ": " + std::to_string(r.at(50, 50) & 0xff));
        }
}

TEST_CASE("render: an image drawn smaller averages what each pixel covers") {
    // Eight one-sample columns, black and white in turn, drawn 5 px wide: each pixel is the share of white
    // under it (1.6 columns), not the colour at its centre.
    std::string data;
    for (int y = 0; y < 8; ++y) data += std::string("\x00\xff\x00\xff\x00\xff\x00\xff", 8);
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 8 /Height 8 /ColorSpace /DeviceGray "
                                      "/BitsPerComponent 8", data);
    Rendered r = render(onePage("q 5 0 0 5 10 10 cm /I Do Q", "/XObject << /I 5 0 R >>", "", {img}));
    CHECK(r.ok);
    for (int i = 0; i < 5; ++i) {
        double white = 0;  // columns [1.6 i, 1.6 (i + 1)), odd columns white
        for (int c = 0; c < 8; ++c) {
            const double lo = std::max(1.6 * i, double(c)), hi = std::min(1.6 * (i + 1), double(c + 1));
            if (hi > lo && c % 2) white += hi - lo;
        }
        const int want = int(std::lround(255 * white / 1.6));
        CHECK(std::abs(int(r.at(10 + i, 87) & 0xff) - want) <= 1);
    }
}

TEST_CASE("render: reduced images leave the pixels around them alone") {
    // Images of different sizes and offsets, one after another (the per-image tables are reused): nothing
    // outside each image's pixel centres changes from the white page.
    std::string rgb;
    for (int i = 0; i < 24 * 24; ++i) rgb += "\x10\x20\x30";
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 24 /Height 24 /ColorSpace /DeviceRGB "
                                      "/BitsPerComponent 8", rgb);
    std::string content;
    for (int k = 0; k < 6; ++k)
        content += "q " + std::to_string(12.0 + k * 0.7) + " 0 0 " + std::to_string(12.0 + k * 0.7) + " " +
                   std::to_string(3.0 + k * 15.31) + " " + std::to_string(40.0 + k * 0.37) + " cm /I Do Q ";
    Rendered r = render(onePage(content, "/XObject << /I 5 0 R >>", "", {img}));
    CHECK(r.ok);
    for (int k = 0; k < 6; ++k) {
        const double x0 = 3.0 + k * 15.31, s = 12.0 + k * 0.7;
        const int left = int(std::lround(x0)) - 1, right = int(std::lround(x0 + s));  // first pixels outside
        CHECK_MSG(r.at(left, 50) == 0xffffffffu, std::to_string(k));
        CHECK_MSG(r.at(right, 50) == 0xffffffffu, std::to_string(k));
    }
}

TEST_CASE("render: a reduced image's edges follow pixel centres") {
    // A white image drawn smaller than its samples on black, from x = 10.5 to 15.5: pixels whose centre is inside
    // (10 .. 14) are white, 15 stays black; two such images side by side leave no seam.
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 8 /Height 8 /ColorSpace /DeviceGray "
                                      "/BitsPerComponent 8", std::string(64, '\xff'));
    Rendered r = render(onePage("0 g 0 0 100 100 re f q 5 0 0 5 10.5 10 cm /I Do Q q 5 0 0 5 15.5 10 cm /I Do Q",
                                "/XObject << /I 5 0 R >>", "", {img}));
    CHECK(r.ok);
    for (int x = 10; x < 20; ++x) CHECK_MSG((r.at(x, 87) & 0xff) == 255, std::to_string(x));
    CHECK((r.at(9, 87) & 0xff) == 0);
    CHECK((r.at(20, 87) & 0xff) == 0);
    CHECK((r.at(12, 85) & 0xff) == 255);
    CHECK((r.at(12, 84) & 0xff) == 0);
}

TEST_CASE("render: nested clips, each followed by a fill") {
    // Circles that shrink and drift, each one a clip inside the previous; after most of them an opaque
    // rectangle over the whole page, after others a partial, a translucent or a non-rectangular fill. Some
    // clips are even-odd, some rectangles; a few q/Q pairs pop clips and push new ones over the same masks.
    auto circle = [](double cx, double cy, double r) {
        const double k = 0.5523 * r;
        auto f = [](double v) { return std::to_string(v) + " "; };
        return f(cx + r) + f(cy) + "m " + f(cx + r) + f(cy + k) + f(cx + k) + f(cy + r) + f(cx) + f(cy + r) + "c " +
               f(cx - k) + f(cy + r) + f(cx - r) + f(cy + k) + f(cx - r) + f(cy) + "c " + f(cx - r) + f(cy - k) +
               f(cx - k) + f(cy - r) + f(cx) + f(cy - r) + "c " + f(cx + k) + f(cy - r) + f(cx + r) + f(cy - k) +
               f(cx + r) + f(cy) + "c h ";
    };
    std::string content;
    double cx = 50, cy = 52, r = 47;
    for (int i = 0; i < 160; ++i) {
        if (i % 37 == 5) content += "q ";
        if (i % 23 == 7) content += std::to_string(cx - r * 0.8) + " " + std::to_string(cy - r * 0.7) + " " +
                                    std::to_string(r * 1.5) + " " + std::to_string(r * 1.4) + " re W n ";
        content += circle(cx, cy, r) + (i % 11 == 3 ? circle(cx + 3, cy - 2, r * 0.5) + "W* n " : "W n ");
        content += std::to_string((i * 37 % 100) / 100.0) + " " + std::to_string((i * 61 % 100) / 100.0) + " " +
                   std::to_string((i * 17 % 100) / 100.0) + " rg ";
        switch (i % 9) {
            case 4: content += "20 30 40 25 re f "; break;
            case 6: content += "/GS0 gs -5 -5 110 110 re f /GS1 gs "; break;
            case 8: content += circle(cx + 5, cy, r * 0.7) + "f "; break;
            default: content += "-5 -5 110 110 re f "; break;
        }
        if (i % 37 == 30) content += "Q ";
        cx += 0.21 * ((i % 5) - 2);
        cy += 0.17 * ((i % 3) - 1);
        r *= 0.985;
    }
    const std::string res = "/ExtGState << /GS0 << /ca 0.4 >> /GS1 << /ca 1 >> >>";
    for (cpu::Level l : rasterLevels())
        for (int width : {100, 377, 1000})
            for (int band : {4, 16, 64}) {
                RenderSetup vec, ref;
                vec.width = ref.width = width;
                vec.bandH = ref.bandH = band;
                ref.simd = false;
                cpu::setLimit(l);
                Rendered a = render(onePage(content, res), vec);
                cpu::setLimit(cpu::kTop);
                Rendered b = render(onePage(content, res), ref);
                CHECK(a.ok);
                CHECK_MSG(a.px == b.px, "level " + std::to_string(int(l)) + " width " + std::to_string(width));
            }
}

TEST_CASE("render: the picture does not depend on the band height") {
    // Dashed curves and lines, a fill of thousands of overlapping triangles, a packed path of hairlines, a
    // looser one in a large box, slanted edges, and curves reaching far off the page: every band height gives
    // the same pixels.
    uint32_t r = 12345;
    auto rnd = [&] { r = r * 1664525u + 1013904223u; return double(r >> 8) / double(1 << 24); };
    auto f = [](double v) { return std::to_string(v) + " "; };
    std::string content = "0.8 w [3 2] 1.5 d 0.1 0.2 0.7 RG ";
    for (int i = 0; i < 6; ++i)
        content += f(5 + i * 15) + "5 m " + f(40 - i * 5) + "40 " + f(i * 12) + "70 " + f(90 - i * 7) + "95 c S ";
    content += "[0.3 0.2] 0 d 0.3 w 2 3 m 97 98 l S [] 0 d ";
    content += "0.8 0.1 0.1 rg ";  // overlapping slivers: many crossings per pixel
    for (int i = 0; i < 1400; ++i) {
        const double x = 20 + rnd() * 25, y = 10 + rnd() * 30;
        content += f(x) + f(y) + "m " + f(x + 4 * rnd()) + f(y + 6 * rnd()) + "l " + f(x + 3 * rnd()) + f(y - 2) + "l h ";
    }
    content += "f 0.05 w 0.1 0.5 0.1 RG ";  // packed hairlines
    for (int i = 0; i < 2200; ++i) {
        const double x = 55 + rnd() * 30, y = 50 + rnd() * 20;
        content += f(x) + f(y) + "m " + f(x + 3 * rnd()) + f(y + 3 * rnd()) + "l ";
    }
    content += "S 0.1 w 0.5 0.3 0 RG ";  // hairlines in a large box, fewer of them
    for (int i = 0; i < 900; ++i) {
        const double x = 5 + rnd() * 90, y = 72 + rnd() * 25;
        content += f(x) + f(y) + "m " + f(x + 8 * rnd() - 4) + f(y + 8 * rnd() - 4) + "l ";
    }
    content += "S 0 0 0.6 rg 3 60 m 30 61.3 l 27 99 l h f ";
    // Curves with control points far off the page, some right after a closepath, filled and stroked with fine
    // dashes and square caps.
    content +=
        "[0.432 0 0.572 28.25] -40.7447 d 1.4930 w 0 J 2 j 38.3378 M 0.2801 0.9840 0.1208 RG "
        "7674360.3749 -9189057.4991 m 96.8674 75.1958 l 79.5861 32.4586 l h -6079382.2117 "
        "-8294815.2668 -1.5453 21.4984 54.0366 4.1822 c h h -8638140.6464 7218821.5389 23.9297 "
        "6.1305 52.7672 15.2334 c 104.6786 55.2288 l 8080914.5850 -4427708.0458 43.0838 58.1880 "
        "6.5375 4.7958 c 38.1460 46.1531 l -4020774.6097 2642229.4189 79.0815 16.1612 48.6630 "
        "50.1881 c 105.0107 43.2778 l 49.4628 96.4802 l 32.6482 36.9159 l 91.5470 107.4688 m "
        "-8372541.8618 8986185.3036 100.9543 37.4139 33.3534 3.9383 c 22.4393 66.8448 l B ";
    content +=
        "[0.0290 4.205 33.29] -13.1247 d 2.2874 w 2 J 1 j 35.1790 M 0.3811 0.5116 0.7637 RG "
        "45585.2672 -23674.0259 m 4.4553 102.8356 l -1.1810 8.0692 l 53.9137 66.2371 l -7.6786 "
        "-5.4292 l -99786.4031 -52280.0315 43.8062 39.3474 101.8022 101.9079 c 22844.3925 "
        "-28573.6196 67.1490 -3.2042 12.5534 88.9984 c 49.2667 89.9114 l -65822.9040 -6890.5133 "
        "92.5912 31.9815 104.2525 13.3032 c 12.8383 23.8956 l 68.3024 79.9209 l h 109.4837 72.4694 l "
        "70.7678 63.5630 l 22.8751 0.2804 l 92.9353 34.6780 l -10370.7116 -52988.3561 41.7379 "
        "16.9036 41.4775 13.1196 c 85.3249 27.3950 l 85282.5579 83040.7714 90.1712 49.6733 51.9283 "
        "-7.8787 c 766.7765 -31699.0104 92.4392 80.2665 84.3889 30.8969 c 55488.2647 81477.3325 "
        "48.4588 76.0028 57.7488 17.2237 c h -65308.6987 16116.9259 93.0350 9.1907 9.8553 66.1847 c "
        "81.6253 63.0881 l 44.3364 106.8656 l 58.0173 41.8556 l 35.7608 -9.4698 m 55.2872 79.7196 l "
        "77452.1403 -51371.5918 65.9707 90.0079 96.6034 86.6056 c -16069.2980 84617.7909 79.1511 "
        "41.7739 102.8211 95.8287 c 103.9287 103.6342 m 38.2636 107.0334 l 103.6448 89.0280 l s ";
    content +=
        "[10.30 0 37.71 0.046] 6.7568 d 0.6901 w 2 J 2 j 18.5950 M 0.9578 0.0333 0.3742 RG "
        "37520.2706 20195.1211 m -60803.3370 57721.8515 77.4979 102.2640 5.0600 1.7536 c 1661.1539 "
        "62597.1619 1.6518 94.6334 17.2349 73.9050 c 46.5236 3.2175 l 32.3659 94.6821 l h h h "
        "32.8332 57.8460 m 57.5286 37.4573 l 52.3279 16.5124 m 90.9719 35.5841 l 62.4224 101.0915 l "
        "-8.1772 10.4355 l 52294.0190 -85079.0482 51.3482 64.7016 47.1812 86.2245 c 81.1014 62.9349 "
        "l h 88718.8296 81898.9299 99.7307 66.5989 104.2125 89.5435 c -57727.0547 -13672.5128 "
        "108.0298 94.0178 12.0819 46.3752 c 1.8101 77.6503 l 5480.2289 -78382.9700 43.2705 68.3150 "
        "39.6884 34.3098 c 6.8526 78.6974 l h 82.7448 49.3634 l 58.0804 73.4042 l 8.0681 55.2133 l "
        "-90662.8536 24409.6551 75.4692 35.4475 -7.3343 26.3274 c h 63.5182 78.0819 l 59.5710 "
        "22.7793 l h 12591.8157 -31456.8541 -3.7381 3.7514 40.1175 98.7930 c 51944.9837 19532.1517 "
        "-2.3756 50.9450 98.3954 68.3543 c -7.8547 87.1609 l 93263.7096 56323.2240 24.5155 74.5708 "
        "50.2873 80.5942 c 29.7332 45.5073 l 34187.2833 87939.4836 107.2691 66.5638 72.3220 72.7010 "
        "c S ";
    content += "[] 0 d ";
    for (int width : {100, 377, 1000}) {
        RenderSetup base;
        base.width = width;
        base.bandH = 64;
        const Rendered ref = render(onePage(content), base);
        CHECK(ref.ok);
        for (int band : {4, 16, 48, 100, 4096}) {
            RenderSetup rs = base;
            rs.bandH = band;
            const Rendered a = render(onePage(content), rs);
            CHECK(a.px == ref.px);
        }
    }
}

TEST_CASE("render: pieces of one fill side by side with opposite orientations leave no seam") {
    // A checkerboard of squares written one by one in one path, every other one the other way round: with either
    // rule the board is one solid fill, as when every square turns the same way (opposite windings meeting inside
    // a pixel must not cancel), and one solid clip. Widths put the squares' edges at every fraction of a pixel and
    // across bands.
    auto board = [](bool alternate, const char* op) {
        std::string c = "0 0 1 rg\n";
        char buf[160];
        for (int j = 0; j < 24; ++j)
            for (int i = 0; i < 24; ++i) {
                double x0 = 10 + i * 3.3, y0 = 10 + j * 3.3, x1 = x0 + 3.3, y1 = y0 + 3.3;
                if (alternate && (i + j) % 2)
                    std::snprintf(buf, sizeof buf, "%.3f %.3f m %.3f %.3f l %.3f %.3f l %.3f %.3f l h\n", x0, y0, x0, y1, x1, y1, x1, y0);
                else
                    std::snprintf(buf, sizeof buf, "%.3f %.3f m %.3f %.3f l %.3f %.3f l %.3f %.3f l h\n", x0, y0, x1, y0, x1, y1, x0, y1);
                c += buf;
            }
        return onePage(c + op);
    };
    for (const char* op : {"f", "f*", "W n 0 0 100 100 re f", "W* n 0 0 100 100 re f"})
        for (int width : {100, 173, 400}) {
            RenderSetup rs;
            rs.width = width;
            const Rendered a = render(board(true, op), rs), b = render(board(false, op), rs);
            CHECK((a.ok && b.ok && a.w == b.w && a.h == b.h));
            if (!a.ok || !b.ok || a.w != b.w || a.h != b.h) continue;
            // inside the board, away from its outline (there the coverage of a corner pixel may differ slightly)
            const int lo = int(std::ceil(0.108 * width)) + 2, hi = int(0.892 * width) - 2;  // the board: 10.8 to 89.2
            int seams = 0;
            for (int y = lo; y < hi; ++y)
                for (int x = lo; x < hi; ++x) seams += std::abs(R(a.at(x, y)) - R(b.at(x, y))) > 2;
            CHECK_MSG(seams == 0, std::string(op) + " at " + std::to_string(width) + " px: " + std::to_string(seams) + " pixels off");
        }
}

TEST_CASE("render: shapes inside a curved clip combine alike whatever draws first in the band") {
    // A clip that is not a rectangle; a fill at the top, then a shading, then two shapes meeting along a slanted
    // edge over it. In short bands the shading is the first thing drawn through the clip in the bands of the two
    // shapes, in tall ones the fill at the top is: both must give the shapes the same edge.
    const std::string content =
        "0 0 m 100 0 l 100 100 l 50 110 0 100 c h W n "
        "0 0 1 rg 10 85 20 5 re f "
        "q 0 30 100 20 re W n /Sh0 sh Q "
        "1 0 0 rg 20 32 m 60.3 32 l 40.3 48 l 20 48 l h f 60.3 32 m 80 32 l 80 48 l 40.3 48 l h f ";
    const std::string res =
        "/Shading << /Sh0 << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0] "
        "/Function << /FunctionType 2 /Domain [0 1] /C0 [1 1 0] /C1 [0 1 1] /N 1 >> >> >>";
    RenderSetup base;
    base.bandH = 64;
    const Rendered ref = render(onePage(content, res), base);
    CHECK(ref.ok);
    for (int band : {4, 16, 20, 100}) {
        RenderSetup rs = base;
        rs.bandH = band;
        const Rendered a = render(onePage(content, res), rs);
        size_t differ = 0;
        for (size_t i = 0; i < a.px.size() && i < ref.px.size(); ++i) differ += a.px[i] != ref.px[i];
        CHECK_MSG(differ == 0, "band " + std::to_string(band) + ": " + std::to_string(differ) + " pixels differ");
    }
}

TEST_CASE("render: only the two low bits of a mesh's edge flag count") {
    // Triangles and patches whose flags also have the other six bits set draw as without them.
    const std::string dict = " /ColorSpace /DeviceRGB /BitsPerCoordinate 8 /BitsPerComponent 8 /BitsPerFlag 8 /Decode [0 100 0 100 0 1 0 1 0 1]";
    auto meshes = [](int high) {
        auto v = [&](int flag, int x, int y, int r, int g, int b) {
            return std::string{char(high | flag), char(x), char(y), char(r), char(g), char(b)};
        };
        const std::string tri = v(0, 0, 0, 255, 0, 0) + v(0, 255, 0, 0, 255, 0) + v(0, 0, 255, 0, 0, 255) + v(1, 255, 255, 255, 255, 0);
        std::string patch(1, char(high));
        for (int p : {0, 0, 0, 40, 0, 80, 0, 120, 85, 120, 170, 120, 255, 120, 255, 80, 255, 40, 255, 0, 170, 0, 85, 0}) patch += char(p);
        for (int c : {255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 0}) patch += char(c);
        patch += char(high | 1);  // from the edge at the top of the first
        for (int p : {255, 160, 255, 200, 255, 255, 170, 255, 85, 255, 0, 255, 0, 200, 0, 160}) patch += char(p);
        for (int c : {255, 0, 255, 0, 255, 255}) patch += char(c);
        return std::pair(tri, patch);
    };
    const auto plain = meshes(0), marked = meshes(0xfc);
    auto draw = [&](const char* type, const std::string& data) {
        return render(onePage("/S sh", "/Shading << /S 5 0 R >>", "", {streamObj(type + dict, data)}));
    };
    for (const auto& [type, a, b] : {std::tuple("/ShadingType 4", plain.first, marked.first), std::tuple("/ShadingType 6", plain.second, marked.second)}) {
        const Rendered r = draw(type, a), q = draw(type, b);
        CHECK(r.ok && q.ok);
        CHECK(r.px == q.px);
        CHECK(!near(r.at(80, 20), 255, 255, 255, 3));  // the second piece is there
        CHECK(!near(r.at(20, 20), 255, 255, 255, 3));
    }
}

TEST_CASE("render: meshes in Lab are interpolated in Lab") {
    // From a* = 90 on the left to -90 on the right: each column as a flat fill of its own Lab colour, which RGB
    // interpolation between the two sides misses by far.
    const std::string lab = "[/Lab << /WhitePoint [.9505 1 1.089] /Range [-100 100 -100 100] >>]";
    const std::string dict = " /ColorSpace " + lab + " /BitsPerCoordinate 8 /BitsPerComponent 8 /Decode [0 100 0 100 0 100 -90 90 -100 100]";
    auto v = [](int x, int y, int a) { return std::string{char(x), char(y), '\xb8', char(a), '\x80'}; };
    const std::string f(1, '\0'), w = v(0, 0, 255), x = v(255, 0, 0), y = v(0, 255, 255), z = v(255, 255, 0);
    std::string patch = f;
    for (int p : {0, 0, 0, 85, 0, 170, 0, 255, 85, 255, 170, 255, 255, 255, 255, 170, 255, 85, 255, 0, 170, 0, 85, 0}) patch += char(p);
    for (int a : {255, 255, 0, 0}) patch += std::string{'\xb8', char(a), '\x80'};
    const std::string meshes[] = {streamObj("/ShadingType 4 /BitsPerFlag 8" + dict, f + w + f + x + f + z + f + w + f + z + f + y),
                                  streamObj("/ShadingType 5 /VerticesPerRow 2" + dict, w + x + y + z),
                                  streamObj("/ShadingType 6 /BitsPerFlag 8" + dict, patch)};
    for (const std::string& m : meshes) {
        const Rendered r = render(onePage("/S sh", "/Shading << /S 5 0 R >>", "", {m}));
        CHECK(r.ok && r.pd.dropped == 0);
        for (const int px : {3, 20, 50, 77, 96}) {
            const double a = 90 - 180 * (px + 0.5) / 100;
            const Rendered flat = render(onePage("/L cs " + std::to_string(18400.0 / 255) + " " + std::to_string(a) + " " +
                                                 std::to_string(-100 + 200 * 128.0 / 255) + " sc 0 0 100 100 re f", "/ColorSpace << /L " + lab + " >>"));
            const uint32_t c = flat.at(50, 50);
            for (const int py : {10, 50, 90}) CHECK(near(r.at(px, py), int(c & 255), int(c >> 8 & 255), int(c >> 16 & 255), 4));
        }
    }
}

TEST_CASE("render: lattice mesh (type 5) at every level of detail") {
    // A G x G lattice over the page, left half red, right half blue. At 100 px the raster uses a coarse level;
    // the page must still be covered with no gaps, and the colours stay where they are.
    auto lattice = [](int G) {
        std::string d;
        for (int j = 0; j < G; ++j)
            for (int i = 0; i < G; ++i) {
                const unsigned x = unsigned(65535.0 * i / (G - 1) + 0.5), y = unsigned(65535.0 * j / (G - 1) + 0.5);
                const bool left = i < G / 2;
                d += char(x >> 8); d += char(x & 255); d += char(y >> 8); d += char(y & 255);
                d += char(left ? 255 : 0); d += char(0); d += char(left ? 0 : 255);
            }
        return streamObj("/ShadingType 5 /ColorSpace /DeviceRGB /BitsPerCoordinate 16 /BitsPerComponent 8 "
                         "/VerticesPerRow " + std::to_string(G) + " /Decode [0 100 0 100 0 1 0 1 0 1] "
                         "/Filter /FlateDecode", zlibCompress(d));
    };
    for (int G : {2, 7, 600}) {
        Rendered r = render(onePage("/Sh0 sh", "/Shading << /Sh0 5 0 R >>", "", {lattice(G)}));
        CHECK(r.pd.dropped == 0);
        int white = 0;
        for (int y = 0; y < r.h; ++y)
            for (int x = 0; x < r.w; ++x) white += r.at(x, y) == 0xffffffffu;
        CHECK(white == 0);
        if (G > 2) {
            CHECK(near(r.at(10, 50), 255, 0, 0, 4));
            CHECK(near(r.at(90, 50), 0, 0, 255, 4));
        }
    }
}

TEST_CASE("render: large lattice meshes draw the same with and without their fast path") {
    // Lattices big enough for the fast path (a stream of more than 8 MB: noisy colours keep it from
    // compressing), folded over themselves (rows going back and forth) and plain, by colour and by t; and
    // near misses it must leave to the general path: a damaged stream, a colour space it does not take.
    int G = 0;  // vertices per row and rows: 1400 for records of 7 bytes, 1800 for records of 5
    uint32_t seed = 12345;
    auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 24; };
    auto data = [&](bool folded, int bytesColour) {
        std::string d;
        d.reserve(size_t(G) * G * (4 + bytesColour));
        for (int j = 0; j < G; ++j)
            for (int i = 0; i < G; ++i) {
                double fx = double(i) / (G - 1), fy = double(j) / (G - 1);
                if (folded) fx = 0.5 + 0.45 * std::sin(fx * 40.0 + fy * 3.0), fy = 0.5 + 0.45 * std::cos(fy * 31.0 + fx);
                const unsigned x = unsigned(65000.0 * fx) + rnd(), y = unsigned(65000.0 * fy) + rnd();
                d += char(x >> 8); d += char(x & 255); d += char(y >> 8); d += char(y & 255);
                for (int k = 0; k < bytesColour; ++k) d += char(rnd());
            }
        return d;
    };
    struct Case { const char* name; std::string dict; bool folded; int bytes; bool damage; };
    auto head = [](int n) { return "/ShadingType 5 /BitsPerCoordinate 16 /BitsPerComponent 8 /VerticesPerRow " + std::to_string(n); };
    const std::vector<Case> cases = {
        {"rgb", head(1400) + " /ColorSpace /DeviceRGB /Decode [0 100 0 100 0 1 0 1 0 1]", false, 3, false},
        {"rgb folded", head(1400) + " /ColorSpace /DeviceRGB /Decode [0 100 0 100 0 1 0 1 0 1]", true, 3, false},
        {"t", head(1800) + " /ColorSpace /DeviceRGB /Decode [0 100 0 100 0 1] /Function << /FunctionType 2 /Domain [0 1] "
              "/C0 [1 0 0] /C1 [0 0 1] /N 1 >>", true, 1, false},
        {"gray", head(1800) + " /ColorSpace /DeviceGray /Decode [0 100 0 100 0 1]", false, 1, false},
        {"rgb damaged", head(1400) + " /ColorSpace /DeviceRGB /Decode [0 100 0 100 0 1 0 1 0 1]", true, 3, true},
    };
    for (const Case& c : cases) {
        G = c.bytes == 3 ? 1400 : 1800;
        std::string z = zlibCompress(data(c.folded, c.bytes));
        if (z.size() < (size_t(8) << 20)) {
            CHECK_MSG(false, std::string(c.name) + ": stream too small for the fast path");
            continue;
        }
        if (c.damage) z.resize(z.size() * 2 / 3);
        const std::string pdf = onePage("/Sh0 sh", "/Shading << /Sh0 5 0 R >>", "", {streamObj(c.dict + " /Filter /FlateDecode", z)});
        for (int threads : {1, 4}) {
            RenderSetup on, off;
            on.width = off.width = 160;
            on.threads = off.threads = threads;
            off.fastPaths = 0;
            const Rendered a = render(pdf, on), b = render(pdf, off);
            CHECK_MSG(a.px.size() == b.px.size() && a.px == b.px, std::string(c.name) + ", threads " + std::to_string(threads));
            CHECK(a.pd.dropped == b.pd.dropped);
        }
    }
}

TEST_CASE("render: large meshes decoded on several threads hold the same triangles") {
    // Records with random flags and random points and colours, in every form a mesh is stored in: each must give,
    // bit for bit, the triangles the general path makes of it, whole or cut short, up to the limit of a mesh.
    uint32_t seed = 4711;
    auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    struct Case {
        const char* name;
        int type, records, bpc, bpcomp, bpf, comps;
        std::string space;
        int freeOf;         // one record in this many starts anew (flag 0)
        bool big = false;   // points all over the page: patches in many steps
        bool cut = false;   // the data ends in the middle of a record
        bool plain = false; // a stream that hardly compresses, read through the pipe
    };
    const std::string rgb = "/ColorSpace /DeviceRGB";
    const std::string fn = rgb + " /Function << /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0.5 1] /N 1.7 >>";
    const std::vector<Case> cases = {
        {"triangles", 4, 5000, 16, 8, 8, 3, rgb, 9},
        {"triangles, odd bits", 4, 5000, 13, 5, 2, 3, rgb, 50, false, true},
        {"triangles by t", 4, 5000, 24, 16, 4, 1, fn, 7},
        {"triangles, four inks", 4, 5000, 32, 8, 8, 4, "/ColorSpace /DeviceCMYK", 1000000},
        {"triangles over the limit", 4, 2200000, 8, 4, 8, 1, "/ColorSpace /DeviceGray", 1000000},
        {"triangles through the pipe", 4, 1500000, 16, 8, 8, 3, rgb, 9, false, true, true},
        {"lattice", 5, 90 * 90, 16, 8, 0, 3, rgb, 1},
        {"lattice, odd bits", 5, 90 * 90 + 31, 11, 3, 0, 4, "/ColorSpace /DeviceCMYK", 1, false, true},
        {"lattice by t", 5, 90 * 90, 16, 16, 0, 1, fn, 1},
        {"coons", 6, 1500, 16, 8, 8, 3, rgb, 6},
        {"coons, odd bits", 6, 1500, 15, 7, 2, 3, rgb, 40, false, true},
        {"coons, one chain", 6, 1500, 16, 8, 8, 4, "/ColorSpace /DeviceCMYK", 1000000},
        {"tensor", 7, 1500, 32, 16, 4, 3, rgb, 6},
        {"tensor by t", 7, 1500, 16, 8, 8, 1, fn, 3, false, true},
        {"tensor over the limit", 7, 2600, 16, 8, 8, 3, rgb, 5, true},
        {"tensor through the pipe", 7, 150000, 32, 8, 8, 3, rgb, 9, false, false, true},
    };
    for (const Case& c : cases) {
        std::string d;
        uint64_t acc = 0;
        int have = 0;
        auto put = [&](uint32_t v, int bits) {
            for (int i = bits - 1; i >= 0; --i) {
                acc = acc << 1 | ((v >> i) & 1);
                if (++have == 8) d += char(acc & 255), have = 0;
            }
        };
        auto any = [&](int bits) { put(rnd() ^ (rnd() << 16), bits); };
        // Points: near one that wanders (small patches), or anywhere.
        const double top = double((uint64_t(1) << c.bpc) - 1);
        double cx = 0.5, cy = 0.5;
        auto point = [&] {
            if (c.plain && c.bpc == 32) {  // small patches, all but the top byte noise
                put(uint32_t(cx * 4e9) + rnd(), 32);
                put(uint32_t(cy * 4e9) + rnd(), 32);
                return;
            }
            if (c.big || c.plain) { any(c.bpc); any(c.bpc); return; }
            put(uint32_t(std::clamp(cx + (rnd() % 1000) * 4e-5, 0.0, 1.0) * top), c.bpc);
            put(uint32_t(std::clamp(cy + (rnd() % 1000) * 4e-5, 0.0, 1.0) * top), c.bpc);
        };
        for (int k = 0; k < c.records; ++k) {
            cx = (rnd() % 1000) / 1000.0, cy = (rnd() % 1000) / 1000.0;
            const int f = k == 0 || int(rnd() % uint32_t(c.freeOf)) == 0 ? 0 : 1 + int(rnd() % (c.type == 4 ? 2 : 3));
            if (c.type != 5) put(uint32_t(f), c.bpf);
            const int points = c.type <= 5 ? 1 : (f ? 8 : 12) + (c.type == 7 ? 4 : 0), colours = c.type <= 5 ? 1 : f ? 2 : 4;
            for (int i = 0; i < points; ++i) point();
            for (int i = 0; i < colours * c.comps; ++i) any(c.bpcomp);
            while (c.type == 4 && have) put(0, 1);
        }
        while (have) put(0, 1);
        if (c.cut) d.resize(d.size() - 3);
        std::string dict = "/ShadingType " + std::to_string(c.type) + " " + c.space + " /BitsPerCoordinate " + std::to_string(c.bpc) +
                           " /BitsPerComponent " + std::to_string(c.bpcomp) + " /Decode [0 100 0 100";
        for (int i = 0; i < c.comps; ++i) dict += " 0 1";
        dict += "]";
        if (c.type == 5) dict += " /VerticesPerRow 90";
        else dict += " /BitsPerFlag " + std::to_string(c.bpf);
        const std::string z = zlibCompress(d);
        if (c.plain) CHECK(z.size() >= (size_t(8) << 20));
        const std::string pdf = onePage("/Sh0 sh", "/Shading << /Sh0 5 0 R >>", "", {streamObj(dict + " /Filter /FlateDecode", z)});
        RenderSetup on, off;
        on.width = off.width = 40;
        off.fastPaths = kFastAll & ~uint32_t(kFastMeshSplit);
        const Rendered a = render(pdf, on), b = render(pdf, off);
        CHECK_EQ(b.pd.st.splitMeshes, uint64_t(0));
        if (ThreadLimit::threads(8) > 1) CHECK_MSG(a.pd.st.splitMeshes == 1, std::string(c.name) + ": not split");
        CHECK_EQ(a.pd.dropped, b.pd.dropped);
        CHECK_EQ(a.pd.shadings.size(), size_t(1));
        CHECK_EQ(b.pd.shadings.size(), size_t(1));
        if (a.pd.shadings.size() != 1 || b.pd.shadings.size() != 1) continue;
        const Shading &s = a.pd.shadings[0], &t = b.pd.shadings[0];
        CHECK_MSG(!t.tri.empty() || !t.lattice.empty(), std::string(c.name) + ": nothing to compare");
        CHECK_MSG(s.tri == t.tri && s.triC == t.triC && s.triT == t.triT, std::string(c.name) + ": triangles differ");
        bool same = s.lattice.size() == t.lattice.size() && std::equal(s.latBox, s.latBox + 4, t.latBox);
        for (size_t i = 0; same && i < s.lattice.size(); ++i)
            same = s.lattice[i].w == t.lattice[i].w && s.lattice[i].h == t.lattice[i].h && s.lattice[i].xy == t.lattice[i].xy &&
                   s.lattice[i].c == t.lattice[i].c && s.lattice[i].t == t.lattice[i].t;
        CHECK_MSG(same, std::string(c.name) + ": lattice differs");
        CHECK_MSG(a.px == b.px, std::string(c.name) + ": pixels differ");
    }
}

// A chain of nested forms, each placing five turned half-size copies of the one below in groups with the blend
// modes 'modes' (the fourth under a luminosity soft mask), down to a form that only paints (a star filled with a
// function shading through a calculator function, and stroked); 'depth' levels. 'variant' breaks the pattern:
// "stroke" paints in a form that places forms, "clip" clips one with a triangle, "knockout" makes a group knock out.
static std::string nestedGroupsPdf(const char* const modes[4], int depth, const std::string& variant = "") {
    auto star = [](double r0, double r1, int n, double turn) {
        std::string p;
        for (int i = 0; i < 2 * n; ++i) {
            const double a = turn + 3.14159265358979 * i / n, r = i % 2 ? r1 : r0;
            char b[64];
            snprintf(b, sizeof b, "%.2f %.2f %s ", 500 + r * std::cos(a), 500 + r * std::sin(a), i ? "l" : "m");
            p += b;
        }
        return p + "h";
    };
    auto place = [](double s, double deg, double x, double y) {
        const double a = deg * 3.14159265358979 / 180, c = s * std::cos(a), n = s * std::sin(a);
        char b[160];
        snprintf(b, sizeof b, "%.5f %.5f %.5f %.5f %.4f %.4f cm", c, n, -n, c, x - (c * 500 - n * 500), y - (n * 500 + c * 500));
        return std::string(b);
    };
    std::vector<std::string> objs;
    objs.push_back(streamObj("/FunctionType 4 /Domain [0 1000 0 1000] /Range [0 1 0 1 0 1]",
                             "{ 2 copy mul 0.0123 mul sin 1 add 2 div 3 1 roll 0.9 mul sin exch 1.3 mul cos add 2 add 4 div dup 1 exch sub }"));
    objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 1000 1000] /Group << /S /Transparency /CS /DeviceGray >> "
                             "/Resources << /Shading << /M << /ShadingType 3 /ColorSpace /DeviceGray /Coords [500 500 0 500 500 520] "
                             "/Function << /FunctionType 2 /Domain [0 1] /C0 [1] /C1 [0] /N 1.5 >> /Extend [true true] >> >> >>",
                             "/M sh"));
    objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 1000 1000] /Resources << /Shading << /S << /ShadingType 1 "
                             "/ColorSpace /DeviceRGB /Domain [0 1000 0 1000] /Function 5 0 R >> >> >>",
                             "q " + star(480, 200, 7, 0.1) + " W n /S sh Q 0.8 w 0.12 0.05 0.25 RG 1 j " + star(420, 150, 5, 0.4) + " S"));
    const std::string gs = std::string("/ExtGState << /G0 << /ca 0.75 /BM /") + modes[0] + " >> /G1 << /ca 0.9 /BM /" + modes[1] +
                           " >> /G2 << /BM /" + modes[2] + " /SMask << /Type /Mask /S /Luminosity /G 6 0 R >> >> /G3 << /ca 0.85 /BM /" +
                           modes[3] + " >> >>";
    for (int lvl = 1; lvl <= depth; ++lvl) {
        std::string content = "q /G0 gs " + place(0.5, 2, 250, 250) + " /F Do Q q /G1 gs " + place(0.5, -3, 750, 250) +
                              " /F Do Q q /G3 gs " + place(0.5, 4, 250, 750) + " /F Do Q q /G0 gs " + place(0.5, -2, 750, 750) +
                              " /F Do Q q /G2 gs " + place(0.48, 45, 500, 500) + " /F Do Q";
        std::string group = "/Group << /S /Transparency /I true /CS /DeviceRGB";
        if (lvl == 3 && variant == "stroke") content += " 0 0 1 RG 5 w 100 100 m 900 900 l S";
        if (lvl == 3 && variant == "clip") content = "100 100 m 900 100 l 500 900 l h W n " + content;
        if (lvl == 2 && variant == "knockout") group += " /K true";
        objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 1000 1000] " + group + " >> /Resources << /XObject << /F " +
                                     std::to_string(6 + lvl) + " 0 R >> " + gs + " >>",
                                 content));
    }
    return onePage("0.9 0.95 1 rg 0 0 100 100 re f q 0.1 0 0 0.1 0 0 cm /F Do Q",
                   "/XObject << /F " + std::to_string(7 + depth) + " 0 R >>", "/Group << /S /Transparency /CS /DeviceRGB >>", objs);
}

TEST_CASE("render: nested groups blended point by point draw the same with and without their fast path") {
    // Leaves of about half a pixel under eight levels of groups: the groups are blended point by point. The fast
    // path draws the same points by rows, and must give the same bytes for every blend mode, threads and bands,
    // and also when the textures do not fit the budget.
    const char* const sets[4][4] = {{"Multiply", "Screen", "Difference", "Luminosity"},
                                    {"Normal", "Overlay", "Darken", "Lighten"},
                                    {"ColorDodge", "ColorBurn", "HardLight", "SoftLight"},
                                    {"Exclusion", "Hue", "Saturation", "Color"}};
    for (const auto& modes : sets) {
        const std::string pdf = nestedGroupsPdf(modes, 8);
        for (size_t budget : {size_t(0), size_t(1) << 20}) {
            RenderSetup off;
            off.width = 160;
            off.fastPaths = 0;
            off.pointBytes = budget;
            const Rendered ref = render(pdf, off);
            const std::string what = std::string(modes[0]) + " budget " + std::to_string(budget);
            CHECK(ref.ok);
            RenderSetup lin = off;
            lin.pointGroups = false;
            if (budget == 0) CHECK_MSG(render(pdf, lin).px != ref.px, what);  // point by point indeed
            for (int threads : {1, 4})
                for (int band : {0, 4, 7, 100}) {
                    RenderSetup on = off;
                    on.fastPaths = kFastAll;
                    on.threads = threads;
                    on.bandH = band;
                    // Past the budget with no plan for it, the bands take textures first come first served, so
                    // the page may differ with the bands and threads: there, fast against general at the same ones.
                    if (budget && threads > 1) continue;
                    RenderSetup gen = on;
                    gen.fastPaths = 0;
                    const Rendered a = render(pdf, on), g = budget ? render(pdf, gen) : ref;
                    CHECK_MSG(a.px == g.px, what + " threads " + std::to_string(threads) + " band " + std::to_string(band));
                    if (budget == 0) CHECK_MSG(a.st.fastPointGroups > 0, what);
                    RenderSetup only = on;
                    only.fastPaths = kFastPointQuadrature;
                    if (threads == 1 && band == 0) CHECK_MSG(render(pdf, only).px == g.px, what);
                }
        }
    }
}

TEST_CASE("render: nested groups the point-sampled fast path does not take draw the same with it on") {
    // Near misses: a stroke in a form that places forms, a triangular clip around copies, a knockout group. The
    // groups above them are not blended point by point (the general path draws them as before), and the fast
    // path must leave every byte as it was.
    const char* const modes[4] = {"Multiply", "Screen", "Difference", "Luminosity"};
    for (const char* variant : {"stroke", "clip", "knockout"}) {
        const std::string pdf = nestedGroupsPdf(modes, 8, variant);
        for (int threads : {1, 4})
            for (int band : {0, 7}) {
                RenderSetup on, off;
                on.width = off.width = 160;
                on.threads = off.threads = threads;
                on.bandH = off.bandH = band;
                off.fastPaths = 0;
                const Rendered a = render(pdf, on), b = render(pdf, off);
                CHECK(a.ok);
                CHECK_MSG(a.px == b.px, std::string(variant) + " threads " + std::to_string(threads) + " band " + std::to_string(band));
            }
    }
}

TEST_CASE("render: meshes of many overlapping triangles draw the same with and without their fast path") {
    // 30,000 free triangles (type 4) piled on each other over part of the page, later ones over earlier ones,
    // some tiny, some long and thin across many bands, some outside the page: the last triangle over each pixel
    // centre must win either way.
    uint32_t seed = 777;
    auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    std::string d;
    auto vtx = [&](double x, double y, int r, int g, int b) {
        const unsigned px = unsigned(std::clamp(x / 140 * 65535, 0.0, 65535.0)), py = unsigned(std::clamp(y / 140 * 65535, 0.0, 65535.0));
        d += char(0);
        d += char(px >> 8); d += char(px & 255); d += char(py >> 8); d += char(py & 255);
        d += char(r); d += char(g); d += char(b);
    };
    for (int i = 0; i < 30000; ++i) {
        // six sweeps down the page (triangles near each other in the list are near each other on the page, as
        // in meshes), each over the ones before
        const double cx = double(rnd() % 7000) / 100, cy = 90.0 * (i % 5000) / 5000 + double(rnd() % 100) / 100;
        const double s = i % 211 == 0 ? 40.0 : (i % 3 == 0 ? 0.3 : 2.5);
        const int r = int(rnd() & 255), g = int(rnd() & 255), b = int(rnd() & 255);
        vtx(cx, cy, r, g, b);
        vtx(cx + s * double(rnd() % 100) / 100, cy + (i % 307 == 0 ? 60.0 : s * double(rnd() % 100) / 100), g, b, r);
        vtx(cx - s * double(rnd() % 100) / 100, cy + s * double(rnd() % 100) / 100, b, r, g);
    }
    const std::string sh = streamObj("/ShadingType 4 /ColorSpace /DeviceRGB /BitsPerCoordinate 16 /BitsPerComponent 8 "
                                     "/BitsPerFlag 8 /Decode [-20 120 -20 120 0 1 0 1 0 1] /Filter /FlateDecode", zlibCompress(d));
    const std::string pdf = onePage("/Sh0 sh", "/Shading << /Sh0 5 0 R >>", "", {sh});
    for (int threads : {1, 4})
        for (int band : {0, 4, 7}) {
            RenderSetup on, off;
            on.width = off.width = 300;
            on.threads = off.threads = threads;
            on.bandH = off.bandH = band;
            off.fastPaths = 0;
            const Rendered a = render(pdf, on), b = render(pdf, off);
            CHECK_MSG(a.px.size() == b.px.size() && a.px == b.px, "threads " + std::to_string(threads) + " band " + std::to_string(band));
        }
}

TEST_CASE("render: a patch drawn over thousands of thin patches is not lost") {
    // 7,000 strips of 0.4 x 100 units sweep the page seven times; one more patch on top covers the middle. Each
    // strip needs few steps across it: tessellated as finely as its length every way, they would use up the
    // vertices of the mesh and leave out the last patch.
    std::string d;
    auto patch = [&](double x, double y, double w, double h, int r, int g, int b) {
        static const int t[12][2] = {{0, 0}, {0, 1}, {0, 2}, {0, 3}, {1, 3}, {2, 3},
                                     {3, 3}, {3, 2}, {3, 1}, {3, 0}, {2, 0}, {1, 0}};
        d += char(0);
        for (const auto& q : t) {
            const unsigned px = unsigned(std::lround((x + w * q[0] / 3) / 100 * 65535));
            const unsigned py = unsigned(std::lround((y + h * q[1] / 3) / 100 * 65535));
            d += char(px >> 8); d += char(px & 255); d += char(py >> 8); d += char(py & 255);
        }
        for (int k = 0; k < 4; ++k) { d += char(r); d += char(g); d += char(b); }
    };
    const int n = 1000;
    for (int i = 0; i < 7 * n; ++i) patch(100.0 * (i % n) / n, 0, 0.4, 100, 0, 200, 0);
    patch(30, 30, 40, 40, 220, 20, 60);
    const std::string sh = streamObj("/ShadingType 6 /ColorSpace /DeviceRGB /BitsPerCoordinate 16 /BitsPerComponent 8 "
                                     "/BitsPerFlag 8 /Decode [0 100 0 100 0 1 0 1 0 1] /Filter /FlateDecode",
                                     zlibCompress(d));
    Rendered r = render(onePage("/Sh0 sh", "/Shading << /Sh0 5 0 R >>", "", {sh}));
    CHECK(r.pd.dropped == 0);
    CHECK(near(r.at(50, 50), 220, 20, 60, 4));
    CHECK(near(r.at(10, 50), 0, 200, 0, 4));
}

TEST_CASE("render: an image cut into strips of half a pixel keeps its colour when drawn by coverage") {
    // 40 strips of a red image, each half a pixel high, one on another: every pixel centre lies on the edge
    // between two strips. The strip the sampling takes there is drawn; the other, with no centre, by its coverage.
    std::string content;
    for (int i = 0; i < 40; ++i) content += "q 80 0 0 0.5 10 " + std::to_string(30 + 0.5 * i) + " cm /I0 Do Q ";
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceRGB "
                                      "/BitsPerComponent 8", std::string("\xff\0\0", 3));
    RenderSetup rs;
    rs.thinFull = false;
    Rendered r = render(onePage(content, "/XObject << /I0 5 0 R >>", "", {img}), rs);
    CHECK(r.ok);
    for (int y = 52; y < 69; ++y) CHECK_MSG(near(r.at(50, y), 255, 0, 0, 3), "row " + std::to_string(y));
}

TEST_CASE("render: images squashed into a line keep their mean, with soft masks of their size or another") {
    // A black image of 8 x 4096 samples drawn 80 x 2 units: thousands of rows a pixel, reduced down the rows far
    // more than across. Its soft mask lets every other row through: of the image's size, or half as many rows.
    auto mask = [](int rows) {
        std::string m;
        for (int y = 0; y < rows; ++y) m += std::string(8, char(y % 2 ? 255 : 0));
        return streamObj("/Type /XObject /Subtype /Image /Width 8 /Height " + std::to_string(rows) +
                         " /ColorSpace /DeviceGray /BitsPerComponent 8 /Filter /FlateDecode", zlibCompress(m));
    };
    for (int rows : {4096, 2048}) {
        const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 8 /Height 4096 /ColorSpace /DeviceGray "
                                          "/BitsPerComponent 8 /SMask 6 0 R /Filter /FlateDecode",
                                          zlibCompress(std::string(8 * 4096, '\0')));
        Rendered r = render(onePage("q 80 0 0 2 10 50 cm /I0 Do Q", "/XObject << /I0 5 0 R >>", "", {img, mask(rows)}));
        CHECK(r.ok);
        for (int x : {20, 50, 80})
            for (int y : {48, 49}) CHECK_MSG(near(r.at(x, y), 128, 128, 128, 6), std::to_string(rows) + " rows at " + std::to_string(x) + "," + std::to_string(y));
    }
}

TEST_CASE("render: an image reduced while decoding keeps its edges in place when its width is not a multiple") {
    // 4100 x 4100 samples, black up to column 3900, drawn 100 px wide: decoded in blocks of 32 samples, 129 of
    // them, the last only 4 samples wide. Spread evenly over the image, each block stood for 31.8 samples, and
    // the edge drifted half a pixel to the left by the time it got to column 3900 (device x 95.1).
    const int n = 4100;
    std::string row(size_t(n), '\xff');
    std::fill(row.begin(), row.begin() + 3900, '\0');
    std::string data;
    data.reserve(size_t(n) * n);
    for (int y = 0; y < n; ++y) data += row;
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 4100 /Height 4100 /ColorSpace /DeviceGray "
                                      "/BitsPerComponent 8 /Filter /FlateDecode",
                                      zlibCompress(data));
    Rendered r = render(onePage("q 100 0 0 100 0 0 cm /I0 Do Q", "/XObject << /I0 5 0 R >>", "", {img}));
    CHECK(r.ok);
    for (int y : {10, 50, 90}) {
        CHECK(R(r.at(93, y)) < 8);
        // the edge inside pixel 95; the level's samples are 0.8 px wide, so some of its ink reaches into 94
        const int a = R(r.at(94, y)), b = R(r.at(95, y));
        CHECK_MSG(a < 48 && b >= 170 && b <= 240, std::to_string(a) + " " + std::to_string(b));
        CHECK(std::abs((510 - a - b) - 286) <= 16);  // the ink of samples 3854-3936 (82 of them, 46 black)
        CHECK(R(r.at(96, y)) > 240);
    }
}

TEST_CASE("render: two-colour images reduced while decoding give what their samples one a byte give") {
    // The same samples, one bit each and one byte each, through an indexed palette of two colours that differ
    // in every channel: reduced in blocks (some short at the right and bottom edges), they average alike. Rows
    // and columns of one colour, runs of one block repeated and runs that change every block are all there.
    for (int wd : {203, 64, 37, 517})
        for (int ht : {157, 96, 41}) {
            std::string bits, bytes;
            uint32_t seed = uint32_t(wd * 131 + ht);
            const int rowBytes = (wd + 7) / 8;
            for (int y = 0; y < ht; ++y) {
                std::string row(size_t(rowBytes), '\0');
                for (int x = 0; x < wd; ++x) {
                    seed = seed * 1103515245u + 12345u;
                    bool on = (seed >> 16) % 3 == 0;
                    if (y % 17 < 5) on = false;           // runs of one colour
                    else if (y % 17 < 8) on = x % 2;      // a change every sample
                    else if (x > wd * 2 / 3) on = true;   // the other colour up to the edge
                    if (on) row[size_t(x / 8)] = char(uint8_t(row[size_t(x / 8)]) | (0x80u >> (x % 8)));
                    bytes += on ? '\1' : '\0';
                }
                bits += row;
            }
            const std::string cs = "/ColorSpace [/Indexed /DeviceRGB 1 <2050A0E0C010>] ";
            const std::string dims = "/Width " + std::to_string(wd) + " /Height " + std::to_string(ht) + " ";
            const std::string one = streamObj("/Type /XObject /Subtype /Image " + dims + cs + "/BitsPerComponent 1 "
                                              "/Filter /FlateDecode", zlibCompress(bits));
            const std::string eight = streamObj("/Type /XObject /Subtype /Image " + dims + cs + "/BitsPerComponent 8 "
                                                "/Filter /FlateDecode", zlibCompress(bytes));
            const std::string draw = "q 100 0 0 100 0 0 cm /I0 Do Q";
            for (int width : {9, 23, 50, 61, 100}) {
                RenderSetup rs;
                rs.width = width;
                const Rendered a = render(onePage(draw, "/XObject << /I0 5 0 R >>", "", {one}), rs);
                const Rendered b = render(onePage(draw, "/XObject << /I0 5 0 R >>", "", {eight}), rs);
                CHECK(a.ok);
                CHECK(b.ok);
                if (!a.ok || !b.ok) return;
                size_t diff = 0;
                for (size_t i = 0; i < a.px.size(); ++i) diff += a.px[i] != b.px[i];
                CHECK_MSG(diff == 0, std::to_string(wd) + " x " + std::to_string(ht) + " at " + std::to_string(width) +
                                         " px: " + std::to_string(diff));
            }
        }
}

TEST_CASE("render: images reduced on several threads without divisions give what the general code gives") {
    // Noise and flat stretches in every kind of samples, at sizes under and over the one from which rows are split,
    // with short blocks at the edges; whole, cut short, Flate-coded and not; reduced alike both ways and unevenly.
    struct Kind { const char* cs; int comps, bpc; };
    const Kind kinds[] = {{"[/Indexed /DeviceRGB 1 <2050A0E0C011>]", 1, 1}, {"/DeviceGray", 1, 8}, {"/DeviceRGB", 3, 8},
                          {"/DeviceGray", 1, 4}, {"/DeviceCMYK", 4, 8}};
    for (const Kind& k : kinds)
        for (auto [wd, ht] : {std::pair{203, 157}, std::pair{1613, 1401}}) {
            const size_t rowBytes = (size_t(wd) * size_t(k.comps * k.bpc) + 7) / 8;
            std::string data(rowBytes * size_t(ht), '\0');
            uint32_t seed = uint32_t(wd + k.comps * 7 + k.bpc);
            for (size_t i = 0; i < data.size(); ++i) {
                seed = seed * 1103515245u + 12345u;
                const size_t y = i / rowBytes;
                data[i] = char(y % 19 < 4 ? 0xff : y % 19 < 7 ? 0x00 : (seed >> 16) & 0xff);
            }
            for (int form = 0; form < 3; ++form) {  // Flate; as it is; Flate, a third of the rows and a bit missing
                std::string body = form == 2 ? data.substr(0, data.size() * 2 / 3 + 5) : data;
                if (form != 1) body = zlibCompress(body);
                const std::string img = streamObj("/Type /XObject /Subtype /Image /Width " + std::to_string(wd) + " /Height " +
                                                      std::to_string(ht) + " /ColorSpace " + k.cs + " /BitsPerComponent " +
                                                      std::to_string(k.bpc) + (form != 1 ? " /Filter /FlateDecode" : ""),
                                                  body);
                for (const char* draw : {"q 100 0 0 100 0 0 cm /I0 Do Q", "q 100 0 0 9 0 40 cm /I0 Do Q"}) {
                    const std::string pdf = onePage(draw, "/XObject << /I0 5 0 R >>", "", {img});
                    for (int width : {wd * 2 / 5, wd / 5}) {
                        RenderSetup on, off;
                        on.width = off.width = width;
                        off.fastPaths = kFastAll & ~uint32_t(kFastReduce);
                        const Rendered a = render(pdf, on), b = render(pdf, off);
                        CHECK(a.ok && b.ok);
                        CHECK_MSG(a.px == b.px, std::string(k.cs) + " " + std::to_string(k.bpc) + " bits, " + std::to_string(wd) +
                                                    " x " + std::to_string(ht) + " form " + std::to_string(form) + " at " +
                                                    std::to_string(width));
                    }
                }
            }
        }
}

TEST_CASE("render: images with PNG predictors reduced on several threads give what the general code gives") {
    // Every filter type, alone and mixed (also one that does not exist), so that threads can and cannot start where
    // they are split; streams under and over the size inflated on helper threads; whole, cut short (the rows, the
    // coded data) and with more rows than the image has.
    struct Kind { const char* cs; int comps, bpc; };
    const Kind kinds[] = {{"/DeviceRGB", 3, 8}, {"/DeviceGray", 1, 8}, {"[/Indexed /DeviceRGB 1 <2050A0E0C011>]", 1, 1}};
    const int wd = 1613, ht = 1401;
    for (const Kind& k : kinds)
        for (const char* types : {"1", "4", "1111111111111111111111111112", "0123456"})
            for (int form = 0; form < 5; ++form) {  // dense; sparse, then: rows cut, more rows, coded data cut
                const size_t rowBytes = (size_t(wd) * size_t(k.comps * k.bpc) + 7) / 8, nt = std::char_traits<char>::length(types);
                const size_t rows = form == 2 ? size_t(ht) * 2 / 3 : form == 3 ? size_t(ht) + 40 : size_t(ht);
                std::string data;
                data.reserve(rows * (rowBytes + 1));
                uint32_t seed = uint32_t(k.comps * 7 + form);
                for (size_t y = 0; y < rows; ++y) {
                    data += char(types[(y * 7 + y / 50) % nt] - '0');
                    for (size_t x = 0; x < rowBytes; ++x) {
                        seed = seed * 1103515245u + 12345u;
                        data += char(form == 0 || (seed >> 24) < 6 ? (seed >> 16) & 0xff : 0);
                    }
                }
                if (form == 2) data.resize(data.size() - rowBytes / 3);
                std::string body = zlibCompress(data);
                if (form == 4) body.resize(body.size() * 3 / 5);
                const std::string img = streamObj("/Type /XObject /Subtype /Image /Width " + std::to_string(wd) + " /Height " +
                                                      std::to_string(ht) + " /ColorSpace " + k.cs + " /BitsPerComponent " +
                                                      std::to_string(k.bpc) + " /Filter /FlateDecode /DecodeParms << /Predictor 15 /Colors " +
                                                      std::to_string(k.comps) + " /BitsPerComponent " + std::to_string(k.bpc) +
                                                      " /Columns " + std::to_string(wd) + " >>",
                                                  body);
                for (const char* draw : {"q 100 0 0 100 0 0 cm /I0 Do Q", "q 100 0 0 9 0 40 cm /I0 Do Q"}) {
                    if (form != 1 && draw[10] != '1') continue;  // squashed: once
                    const std::string pdf = onePage(draw, "/XObject << /I0 5 0 R >>", "", {img});
                    RenderSetup on, off;
                    on.width = off.width = wd * 2 / 5;
                    off.fastPaths = kFastAll & ~uint32_t(kFastReduce);
                    const Rendered a = render(pdf, on), b = render(pdf, off);
                    CHECK(a.ok && b.ok);
                    CHECK_MSG(a.px == b.px, std::string(k.cs) + " types " + types + " form " + std::to_string(form));
                }
            }
}

TEST_CASE("render: block means without a division are the quotients, for every size and sum") {
    std::vector<uint32_t> s(4 * 64), o(64);
    int bad = 0;
    for (uint32_t n = 1; n <= FastReduce::kMaxN; ++n)
        for (uint32_t v = 0; v <= 255 * n; v += 64 * 4) {
            for (uint32_t i = 0; i < s.size(); ++i) s[i] = std::min(v + i, 255 * n);
            FastReduce::means(o.data(), s.data(), 64, n);
            for (uint32_t i = 0; i < s.size(); ++i) bad += ((o[i / 4] >> (8 * (i % 4))) & 0xff) != (s[i] + n / 2) / n;
        }
    CHECK(bad == 0);
}

TEST_CASE("render: an image of one colour reduced in blocks with a short last one keeps its colour exactly") {
    // Each sample of the level is spread over the blocks it overlaps when the last block is short; weights that
    // add up to one leave a single colour as it is, exactly, in every channel.
    for (const char* rgb : {"\x20\x40\x80", "\xfe\xfe\xfe", "\x01\x02\x03", "\xff\xff\xff", "\x00\x00\x00"})
        for (auto [wd, ht] : {std::pair{1001, 777}, std::pair{4100, 333}, std::pair{263, 2049}}) {
            std::string data;
            data.reserve(size_t(wd) * size_t(ht) * 3);
            for (int i = 0; i < wd * ht; ++i) data.append(rgb, 3);
            const std::string img = streamObj("/Type /XObject /Subtype /Image /Width " + std::to_string(wd) +
                                                  " /Height " + std::to_string(ht) +
                                                  " /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode",
                                              zlibCompress(data));
            for (int width : {37, 100}) {
                RenderSetup rs;
                rs.width = width;
                const Rendered r = render(onePage("q 100 0 0 100 0 0 cm /I0 Do Q", "/XObject << /I0 5 0 R >>", "", {img}), rs);
                CHECK(r.ok);
                if (!r.ok) return;
                const uint32_t want = 0xff000000u | uint32_t(uint8_t(rgb[0])) | uint32_t(uint8_t(rgb[1])) << 8 |
                                      uint32_t(uint8_t(rgb[2])) << 16;
                int off = 0;
                for (int y = 1; y + 1 < r.h; ++y)
                    for (int x = 1; x + 1 < r.w; ++x) off += r.at(x, y) != want;
                CHECK_MSG(off == 0, std::to_string(wd) + " x " + std::to_string(ht) + " at " + std::to_string(width) +
                                        ": " + std::to_string(off));
            }
        }
}

TEST_CASE("render: one transparent sample anywhere in an image keeps it from being drawn as opaque") {
    // A 13 x 11 image under a soft mask that is opaque but for one sample: first, last of a run of 64, first of
    // the next, in the last partial run, and the very last. Drawn over red, that sample shows the red; an image
    // taken for opaque would cover it with its blue.
    const int w = 13, h = 11;
    std::string rgb;
    for (int i = 0; i < w * h; ++i) rgb += std::string("\x00\x00\xff", 3);
    for (int hole : {0, 63, 64, 127, 128, 135, w * h - 1}) {
        std::string alpha(size_t(w * h), '\xff');
        alpha[size_t(hole)] = '\0';
        const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 13 /Height 11 /ColorSpace /DeviceRGB "
                                          "/BitsPerComponent 8 /SMask 6 0 R", rgb);
        const std::string smask = streamObj("/Type /XObject /Subtype /Image /Width 13 /Height 11 /ColorSpace /DeviceGray "
                                            "/BitsPerComponent 8", alpha);
        RenderSetup rs;
        rs.width = 130;
        const Rendered r = render(onePage("1 0 0 rg 0 0 100 100 re f q 100 0 0 100 0 0 cm /I0 Do Q",
                                          "/XObject << /I0 5 0 R >>", "", {img, smask}), rs);
        CHECK(r.ok);
        if (!r.ok) return;
        // the hole's sample centre (sample rows from the top)
        const int cx = int((hole % w + 0.5) * r.w / w), cy = int((hole / w + 0.5) * r.h / h);
        const uint32_t c = r.at(cx, cy);
        CHECK_MSG((c & 0xff) > 200 && ((c >> 16) & 0xff) < 50, "hole " + std::to_string(hole) + ": " + std::to_string(c));
        const uint32_t o = r.at(int((((hole + 2) % w) + 0.5) * r.w / w), int((((hole + 2 * w) / w % h) + 0.5) * r.h / h));
        CHECK_MSG(((o >> 16) & 0xff) > 200, "beside hole " + std::to_string(hole) + ": " + std::to_string(o));
    }
}

TEST_CASE("render: dots thinner than a pixel drawn by coverage carry their own area") {
    // 400 zero-length round-capped strokes 0.8 units wide, 2 units apart, each its own stroke (points as a CAD
    // plan writes them). By coverage a dot is widened to a pixel at an opacity of its width, as lines are; a dot's
    // ink goes with its area, though: 0.503 px each, 0.1257 of the 40 x 40 px they cover.
    std::string ops = "0 G 0.8 w 1 J\n";
    for (int i = 0; i < 20; ++i)
        for (int j = 0; j < 20; ++j) {
            const std::string x = std::to_string(11 + 2 * i), y = std::to_string(11 + 2 * j);
            ops += x + " " + y + " m " + x + " " + y + " l S\n";
        }
    RenderSetup rs;
    rs.thinFull = false;
    Rendered r = render(onePage(ops), rs);
    CHECK(r.ok);
    double sum = 0;
    for (int y = 50; y < 90; ++y)
        for (int x = 10; x < 50; ++x) sum += R(r.at(x, y));
    const double mean = sum / 1600;
    CHECK_MSG(std::fabs(mean - 255 * (1 - 0.12566)) <= 2, std::to_string(mean));
}

TEST_CASE("render: curved patches that share their edges leave no gaps between them") {
    // A grid of Coons patches over the whole page, of uneven widths and heights, the inner edges curved (their
    // control points pushed off the straight line, the same points in the two patches on either side). Each side
    // of an edge has to draw it as the same polyline: patches of other sizes sampled it at other points, and
    // background pixels showed through along the seams.
    const int G = 7;
    double gx[G + 1], gy[G + 1];
    for (int i = 0; i <= G; ++i) {
        gx[i] = 100.0 * (i * i + 3 * i) / (G * G + 3 * G);
        gy[i] = 100.0 * i / G;
    }
    uint32_t seed = 11;
    auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return double(seed >> 8) / double(1u << 24) - 0.5; };
    // control points of the edges: vertical edge (i, j) from (gx[i], gy[j]) to (gx[i], gy[j + 1]); horizontal edge
    // (i, j) from (gx[i], gy[j]) to (gx[i + 1], gy[j]); outer edges straight
    struct Q { double x, y; };
    std::vector<std::array<Q, 2>> vert(size_t((G + 1) * G)), hori(size_t(G * (G + 1)));
    for (int i = 0; i <= G; ++i)
        for (int j = 0; j < G; ++j) {
            const double x = gx[i], y0 = gy[j], y1 = gy[j + 1], w = (i == 0 || i == G) ? 0 : 6;
            vert[size_t(i * G + j)] = {Q{x + w * rnd(), y0 + (y1 - y0) / 3}, Q{x + w * rnd(), y0 + 2 * (y1 - y0) / 3}};
        }
    for (int i = 0; i < G; ++i)
        for (int j = 0; j <= G; ++j) {
            const double y = gy[j], x0 = gx[i], x1 = gx[i + 1], h = (j == 0 || j == G) ? 0 : 6;
            hori[size_t(i * (G + 1) + j)] = {Q{x0 + (x1 - x0) / 3, y + h * rnd()}, Q{x0 + 2 * (x1 - x0) / 3, y + h * rnd()}};
        }
    std::string d;
    auto pt = [&](const Q& q) {
        const unsigned px = unsigned(std::lround(std::clamp(q.x, 0.0, 100.0) / 100 * 65535));
        const unsigned py = unsigned(std::lround(std::clamp(q.y, 0.0, 100.0) / 100 * 65535));
        d += char(px >> 8); d += char(px & 255); d += char(py >> 8); d += char(py & 255);
    };
    for (int j = 0; j < G; ++j)
        for (int i = 0; i < G; ++i) {
            const Q p00{gx[i], gy[j]}, p03{gx[i], gy[j + 1]}, p33{gx[i + 1], gy[j + 1]}, p30{gx[i + 1], gy[j]};
            const auto& L = vert[size_t(i * G + j)];
            const auto& R = vert[size_t((i + 1) * G + j)];
            const auto& B = hori[size_t(i * (G + 1) + j)];
            const auto& T = hori[size_t(i * (G + 1) + j + 1)];
            d += char(0);
            // stream order: p00 p01 p02 p03 p13 p23 p33 p32 p31 p30 p20 p10 (u across, v up)
            pt(p00); pt(L[0]); pt(L[1]); pt(p03); pt(T[0]); pt(T[1]);
            pt(p33); pt(R[1]); pt(R[0]); pt(p30); pt(B[1]); pt(B[0]);
            for (int k = 0; k < 4; ++k) {
                d += char(40 + 25 * i); d += char(200 - 20 * j); d += char(60 + 10 * k);
            }
        }
    const std::string sh = streamObj("/ShadingType 6 /ColorSpace /DeviceRGB /BitsPerCoordinate 16 /BitsPerComponent 8 "
                                     "/BitsPerFlag 8 /Decode [0 100 0 100 0 1 0 1 0 1] /Filter /FlateDecode",
                                     zlibCompress(d));
    for (int width : {300, 700, 1300}) {
        RenderSetup rs;
        rs.width = width;
        Rendered r = render(onePage("/Sh0 sh", "/Shading << /Sh0 5 0 R >>", "", {sh}), rs);
        int white = 0;
        for (int y = 0; y < r.h; ++y)
            for (int x = 0; x < r.w; ++x) white += r.at(x, y) == 0xffffffffu;
        CHECK(white == 0);
    }
}

TEST_CASE("render: a Flate mesh read as it is inflated matches the same mesh stored plain") {
    // 12-bit coordinates and 4-bit colours: vertices (and rows) do not fall on byte boundaries, so the window
    // over the inflated data is moved on in the middle of them. About 5 MB of mesh data, noisy colours so that
    // it stays large compressed (it is inflated on a helper thread from 1 MB compressed on).
    const int W = 1201, H = 900;
    uint32_t seed = 7;
    std::string d;
    uint64_t acc = 0;
    int nb = 0;
    auto put = [&](unsigned v, int bits) {
        acc = acc << bits | v;
        nb += bits;
        while (nb >= 8) { d += char(uint8_t(acc >> (nb - 8))); nb -= 8; }
    };
    for (int j = 0; j < H; ++j)
        for (int i = 0; i < W; ++i) {
            put(unsigned(4095.0 * i / (W - 1) + 0.5), 12);
            put(unsigned(4095.0 * j / (H - 1) + 0.5), 12);
            for (int k = 0; k < 3; ++k) {
                seed = seed * 1664525u + 1013904223u;
                put(seed >> 28, 4);
            }
        }
    if (nb) put(0, 8 - nb);
    const std::string dict = "/ShadingType 5 /ColorSpace /DeviceRGB /BitsPerCoordinate 12 /BitsPerComponent 4 "
                             "/VerticesPerRow " + std::to_string(W) + " /Decode [0 100 0 100 0 1 0 1 0 1]";
    const std::string z = zlibCompress(d);
    CHECK(z.size() > (1u << 20));
    RenderSetup rs;
    rs.width = 300;
    Rendered plain = render(onePage("/Sh0 sh", "/Shading << /Sh0 5 0 R >>", "", {streamObj(dict, d)}), rs);
    Rendered flate = render(onePage("/Sh0 sh", "/Shading << /Sh0 5 0 R >>", "",
                                    {streamObj(dict + " /Filter /FlateDecode", z)}), rs);
    CHECK(plain.ok && flate.ok);
    CHECK(plain.pd.dropped == 0);
    CHECK(plain.px == flate.px);
}

TEST_CASE("render: mesh shadings with out-of-range integers draw nothing and do not fail") {
    for (const char* rows : {"1e300", "-1e300", "4294967296", "3"}) {
        const std::string dict = std::string("/ShadingType 5 /ColorSpace /DeviceRGB /BitsPerCoordinate 1e40 "
                                             "/BitsPerComponent 8 /VerticesPerRow ") + rows +
                                 " /Decode [0 100 0 100 0 1 0 1 0 1]";
        Rendered r = render(onePage("/Sh0 sh", "/Shading << /Sh0 5 0 R >>", "", {streamObj(dict, std::string(64, 'x'))}));
        CHECK(r.ok);
    }
}

TEST_CASE("render: blend modes see an unpainted page as transparent") {
    // The page starts transparent and the paper goes under it at the end: Difference over the left half,
    // painted, mixes; over the right half, never painted, the colour shows as it is.
    Rendered r = render(onePage("0.8 0.2 0.4 rg 0 0 50 100 re f /D gs 0.2 0.6 0.1 rg 0 0 100 100 re f",
                                "/ExtGState << /D << /BM /Difference >> >>"));
    CHECK(r.ok);
    CHECK(near(r.at(25, 50), 153, 102, 77));  // |0.8 - 0.2|, |0.2 - 0.6|, |0.4 - 0.1|
    CHECK(near(r.at(75, 50), 51, 153, 26));   // the colour, not inverted against white
    // A page painted with Normal only is drawn as before.
    Rendered n = render(onePage("0.2 0.6 0.1 rg 0 0 100 50 re f"));
    CHECK(near(n.at(50, 75), 51, 153, 26, 0));
    CHECK(near(n.at(50, 25), 255, 255, 255, 0));
}

TEST_CASE("render: fill and stroke with transparency are one object") {
    // B with a translucent stroke: where the stroke falls it is drawn over the backdrop, not over the fill.
    Rendered r = render(onePage("0.9 0.85 0.25 rg 0 0 100 100 re f /GS gs 0.1 0.25 0.8 rg 0.85 0.25 0.35 RG 20 w "
                                "20 20 60 60 re B",
                                "/ExtGState << /GS << /CA 0.4 /ca 0.9 >> >>"));
    CHECK(r.ok);
    auto mix = [](double b, double c, double a) { return int(std::lround(255 * (b + a * (c - b)))); };
    // Inside the rectangle, under the inner half of the stroke: the stroke at 0.4 over the yellow.
    CHECK(near(r.at(25, 50), mix(0.9, 0.85, 0.4), mix(0.85, 0.25, 0.4), mix(0.25, 0.35, 0.4)));
    // The middle, fill only: the fill at 0.9 over the yellow.
    CHECK(near(r.at(50, 50), mix(0.9, 0.1, 0.9), mix(0.85, 0.25, 0.9), mix(0.25, 0.8, 0.9)));
    // Outside the rectangle, under the outer half of the stroke.
    CHECK(near(r.at(15, 50), mix(0.9, 0.85, 0.4), mix(0.85, 0.25, 0.4), mix(0.25, 0.35, 0.4)));
}

TEST_CASE("render: in fill and stroke, a stroke thinned by fine dashes or width knocks out the fill by its coverage") {
    // B is a knockout group (11.7.4.4): the stroke replaces the fill in proportion to its shape, and its opacity
    // only sets what it replaces it with. Dashes finer than a pixel are drawn solid at their coverage (here half),
    // which is shape: half the fill stays. Backdrop a, fill b, stroke c, all over the page.
    const double a[3] = {0.94, 0.24, 0.08}, b[3] = {0.67, 0.05, 0.50}, c[3] = {0.42, 0.75, 0.43};
    auto rgb = [](const double* v) {
        return std::to_string(v[0]) + " " + std::to_string(v[1]) + " " + std::to_string(v[2]);
    };
    const std::string back = rgb(a) + " rg 0 0 100 100 re f ";
    const std::string path = " 200 w [.02 .02] 0 d -80 -80 m -80 80 l 180 80 l 180 -80 l h B";
    auto px = [](double v) { return int(std::lround(255 * v)); };
    for (bool full : {false, true}) {
        RenderSetup rs;
        rs.thinFull = full;
        {   // stroke at opacity 0.5: half the fill, half the stroke over the backdrop
            Rendered r = render(onePage(back + "/A gs " + rgb(b) + " rg " + rgb(c) + " RG" + path,
                                        "/ExtGState << /A << /CA .5 >> >>"), rs);
            CHECK(r.ok);
            CHECK_MSG(near(r.at(50, 50), px(0.5 * b[0] + 0.25 * (a[0] + c[0])), px(0.5 * b[1] + 0.25 * (a[1] + c[1])),
                           px(0.5 * b[2] + 0.25 * (a[2] + c[2])), 4), full ? "thin full" : "coverage");
        }
        {   // Multiply at opacity 1: half the fill on the backdrop, half the stroke on the backdrop
            Rendered r = render(onePage(back + "/M gs " + rgb(b) + " rg " + rgb(c) + " RG" + path,
                                        "/ExtGState << /M << /BM /Multiply >> >>"), rs);
            CHECK(r.ok);
            CHECK_MSG(near(r.at(50, 50), px(0.5 * a[0] * (b[0] + c[0])), px(0.5 * a[1] * (b[1] + c[1])),
                           px(0.5 * a[2] * (b[2] + c[2])), 4), full ? "thin full" : "coverage");
        }
    }
    {   // the same dashes stroked after the fill, as two objects: the stroke at a quarter over the fill
        Rendered r = render(onePage(back + rgb(b) + " rg -80 -80 260 260 re f /A gs " + rgb(c) +
                                        " RG 200 w [.02 .02] 0 d -80 -80 m -80 80 l 180 80 l 180 -80 l h S",
                                    "/ExtGState << /A << /CA .5 >> >>"));
        CHECK(near(r.at(50, 50), px(0.75 * b[0] + 0.25 * c[0]), px(0.75 * b[1] + 0.25 * c[1]), px(0.75 * b[2] + 0.25 * c[2]), 4));
    }
}

TEST_CASE("render: shadings use the blend mode of the graphics state") {
    // Red under a green shading: Multiply gives black, Normal gives green.
    const std::string sh = "/Shading << /Sh0 << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0] "
                           "/Function << /FunctionType 2 /Domain [0 1] /C0 [0 1 0] /C1 [0 1 0] /N 1 >> "
                           "/Extend [true true] >> >>";
    Rendered m = render(onePage("1 0 0 rg 0 0 100 100 re f /GS0 gs /Sh0 sh",
                                sh + " /ExtGState << /GS0 << /BM /Multiply >> >>"));
    CHECK(near(m.at(50, 50), 0, 0, 0, 4));
    Rendered n = render(onePage("1 0 0 rg 0 0 100 100 re f /Sh0 sh", sh));
    CHECK(near(n.at(50, 50), 0, 255, 0, 4));
}

TEST_CASE("render: content left out at a limit is reported") {
    // Isolated groups at half opacity 200 levels deep (distinct objects, so not a cycle) pass the group depth. Plain
    // forms that deep are drawn whole.
    std::vector<std::string> forms;
    std::vector<std::string> groups;
    for (int k = 0; k < 200; ++k) {
        const std::string head = "/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /ExtGState << /G << /ca 0.5 "
                                 ">> >> /XObject << /F " + std::to_string(6 + k) + " 0 R >> >>";
        forms.push_back(streamObj(head, k == 199 ? "0 0 1 1 re f" : "/F Do"));
        groups.push_back(streamObj(head + " /Group << /S /Transparency /I true >>", k == 199 ? "0 0 1 1 re f" : "0 0 50 50 re f /G gs /F Do"));
    }
    const Rendered whole = render(onePage("/F Do", "/XObject << /F 5 0 R >>", "", forms));
    CHECK(whole.pd.dropped == 0);
    CHECK(whole.st.dropped == 0);
    Rendered r = render(onePage("/F Do", "/XObject << /F 5 0 R >>", "", groups));
    CHECK(r.ok);
    CHECK(r.pd.dropped == 0);
    CHECK(droppedNames(r.st.dropped) == "group-depth");
    CHECK(droppedNames(kDropMeshSize | kDropGroupDepth) == "mesh-size,group-depth");
    Rendered ok = render(onePage("0 0 1 1 re f"));
    CHECK(ok.pd.dropped == 0 && ok.st.dropped == 0);
}

TEST_CASE("render: the graphics state can set the font") {
    // ExtGState /Font [font size] sets them as Tf does, the font by reference, with no /Font resource.
    const std::string helv = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>";
    Rendered a = render(onePage("/G gs BT 10 40 Td (HHH) Tj ET", "/ExtGState << /G << /Font [5 0 R 30] >> >>", "", {helv}));
    Rendered b = render(onePage("BT /F1 30 Tf 10 40 Td (HHH) Tj ET", "/Font << /F1 5 0 R >>", "", {helv}));
    CHECK(a.ok && b.ok);
    CHECK(a.px == b.px);
    int ink = 0;
    for (uint32_t p : a.px) ink += (p & 0xff) < 128;
    CHECK(ink > 100);
}

TEST_CASE("render: a non-embedded CID font draws the scripts its substitute lacks") {
    // Times New Roman, not embedded, Identity-H with a ToUnicode to Cyrillic: the letters come from a second
    // substitute when the first has no Cyrillic.
    const std::string cmap =
        "/CIDInit /ProcSet findresource begin 12 dict begin begincmap /CMapName /X def\n"
        "1 begincodespacerange <0000> <FFFF> endcodespacerange\n"
        "3 beginbfchar <0244> <0414> <0245> <0430> <0246> <0442> endbfchar\n"
        "endcmap CMapName currentdict /CMap defineresource pop end end";
    Rendered r = render(onePage(
        "BT /F1 40 Tf 10 40 Td <024402450246> Tj ET", "/Font << /F1 5 0 R >>", "",
        {"<< /Type /Font /Subtype /Type0 /BaseFont /TimesNewRoman /Encoding /Identity-H /DescendantFonts [6 0 R] "
         "/ToUnicode 8 0 R >>",
         "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /TimesNewRoman /CIDSystemInfo << /Registry (Adobe) "
         "/Ordering (Identity) /Supplement 0 >> /DW 500 /FontDescriptor 7 0 R >>",
         "<< /Type /FontDescriptor /FontName /TimesNewRoman /Flags 34 /FontBBox [-568 -216 2046 693] /ItalicAngle 0 "
         "/Ascent 891 /Descent -216 /CapHeight 693 /StemV 80 >>",
         streamObj("", cmap)}));
    CHECK(r.ok);
    int ink = 0;
    for (uint32_t p : r.px) ink += (p & 0xff) < 128;
    CHECK(ink > 100);
}

TEST_CASE("render: colours premultiplied against a soft mask's Matte are taken back out") {
    // Red under a half alpha, stored premultiplied against black (128 0 0): drawn over white it is red at half,
    // not dark red at half.
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 2 /Height 1 /ColorSpace /DeviceRGB "
                                      "/BitsPerComponent 8 /SMask 6 0 R",
                                      std::string("\xff\x00\x00\x80\x00\x00", 6));
    const std::string mask = streamObj("/Type /XObject /Subtype /Image /Width 2 /Height 1 /ColorSpace /DeviceGray "
                                       "/BitsPerComponent 8 /Matte [0 0 0]",
                                       std::string("\xff\x80", 2));
    Rendered r = render(onePage("q 100 0 0 100 0 0 cm /I Do Q", "/XObject << /I 5 0 R >>", "", {img, mask}));
    CHECK(r.ok);
    CHECK(near(r.at(25, 50), 255, 0, 0, 8));
    CHECK(near(r.at(75, 50), 255, 127, 127, 10));
}

TEST_CASE("render: hairlines side by side in one path add up as their areas do") {
    // Ten lines 0.1 wide every 0.1 in one path: together a band one pixel wide, drawn by coverage. As one union
    // of lines widened to a pixel it showed the opacity of one line (0.1); each adds its own.
    RenderSetup cov;
    cov.thinFull = false;
    std::string stack = "0 G 0.1 w ";
    for (int i = 0; i < 10; ++i) stack += std::to_string(50.05 + 0.1 * i) + " 20 m " + std::to_string(50.05 + 0.1 * i) + " 80 l ";
    Rendered r = render(onePage(stack + "S"), cov);
    CHECK(r.ok);
    CHECK(R(r.at(50, 50)) < 120);
    // One alone keeps its coverage.
    Rendered one = render(onePage("0 G 0.1 w 50.5 20 m 50.5 80 l S"), cov);
    CHECK(R(one.at(50, 50)) > 215);
    CHECK(R(one.at(50, 50)) < 245);
}

TEST_CASE("render: a packed thin stroke drawn at its true width unites lines drawn over each other") {
    // 250 lines 0.01 wide every 0.3, at 20.8 degrees, in one path, each line drawn twice (pieces of 8/3 units: well
    // over the verbs that make a stroke dense). Measured dense, the stroke is drawn at its true width; the edges at
    // that width cross fewer rows, and judged again from them it was left to area accumulation, where the two
    // passes added up: twice the ink. The union is one pass: 0.01 / 0.3 of the area.
    RenderSetup cov;
    cov.thinFull = false;
    const double c = std::cos(20.8 * std::numbers::pi / 180), sn = std::sin(20.8 * std::numbers::pi / 180);
    char head[160];
    std::snprintf(head, sizeof head, "q %.6f %.6f %.6f %.6f 50 50 cm 0 G 0.01 w ", c, sn, -sn, c);
    std::string content = head;
    char seg[96];
    for (int pass = 0; pass < 2; ++pass)
        for (int i = 0; i < 250; ++i)
            for (int k = 0; k < 30; ++k) {
                const double y = -40 + 0.3 * i, x0 = -40 + k * (80.0 / 30);
                std::snprintf(seg, sizeof seg, "%.4f %.4f m %.4f %.4f l ", x0, y, x0 + 80.0 / 30, y);
                content += seg;
            }
    content += "S Q";
    const Rendered r = render(onePage(content), cov);
    CHECK(r.ok);
    if (!r.ok) return;
    double ink = 0;
    for (int y = 30; y < 70; ++y)
        for (int x = 30; x < 70; ++x) ink += 255 - G(r.at(x, y));
    ink /= 40 * 40;
    const double exact = 255 * 0.01 / 0.3;  // 8.5
    CHECK_MSG(std::fabs(ink - exact) < 1.5, "mean ink " + std::to_string(ink) + ", exact " + std::to_string(exact));
}

TEST_CASE("render: a thin stroke is dense or not for all of it, not block by block") {
    // A grid of 49 x 49 closed squares of 1.406 at -20.8 degrees, 0.1 wide, one path, drawn by coverage. Its density
    // is near the threshold: decided block by block (64 rows), the upper block drew it at its true width and the
    // lower one widened, with a seam between them (35 against 26 levels of ink). One decision for the stroke.
    RenderSetup cov;
    cov.thinFull = false;
    const double c = std::cos(-20.8 * std::numbers::pi / 180), sn = std::sin(-20.8 * std::numbers::pi / 180), s = 1.406, o = -49 * s / 2;
    char buf[200];
    std::snprintf(buf, sizeof buf, "q %.6f %.6f %.6f %.6f 50 50 cm 0 G 0.1 w ", c, sn, -sn, c);
    std::string content = buf;
    for (int i = 0; i < 49; ++i)
        for (int j = 0; j < 49; ++j) {
            const double x = o + i * s, y = o + j * s;
            std::snprintf(buf, sizeof buf, "%.4f %.4f m %.4f %.4f l %.4f %.4f l %.4f %.4f l h ", x, y, x + s, y, x + s, y + s, x, y + s);
            content += buf;
        }
    content += "S Q";
    const Rendered r = render(onePage(content), cov);
    CHECK(r.ok);
    if (!r.ok) return;
    auto ink = [&](int y0, int y1) {
        double sum = 0;
        for (int y = y0; y < y1; ++y)
            for (int x = 40; x < 60; ++x) sum += 255 - G(r.at(x, y));
        return sum / ((y1 - y0) * 20);
    };
    const double above = ink(40, 62), below = ink(66, 80);
    CHECK_MSG(std::fabs(above - below) < 3, "ink above row 64 " + std::to_string(above) + ", below " + std::to_string(below));
}

TEST_CASE("render: thin lines closer than a pixel keep the ink they add up to") {
    // By coverage, a thin stroke not judged dense is widened to a pixel at its width's opacity, as one union. Lines
    // closer than that overlap once widened, and the union kept the opacity of one line over all of them: 250
    // horizontal lines 0.01 wide every 0.3 (in pieces: well over the verbs that make a stroke dense) gave 3 levels of
    // ink against 0.01 / 0.3 of 255, 8.5. Horizontal, they cross no rows, so the crossings never judged them dense.
    RenderSetup cov;
    cov.thinFull = false;
    std::string content = "q 1 0 0 1 50 50 cm 0 G 0.01 w ";
    char seg[96];
    for (int i = 0; i < 250; ++i)
        for (int k = 0; k < 30; ++k) {
            const double y = -40 + 0.3 * i, x0 = -40 + k * (80.0 / 30);
            std::snprintf(seg, sizeof seg, "%.4f %.4f m %.4f %.4f l ", x0, y, x0 + 80.0 / 30, y);
            content += seg;
        }
    content += "S Q";
    const Rendered r = render(onePage(content), cov);
    CHECK(r.ok);
    if (!r.ok) return;
    double ink = 0;
    for (int y = 30; y < 70; ++y)
        for (int x = 30; x < 70; ++x) ink += 255 - G(r.at(x, y));
    ink /= 40 * 40;
    const double exact = 255 * 0.01 / 0.3;  // 8.5
    CHECK_MSG(std::fabs(ink - exact) < 1.5, "mean ink " + std::to_string(ink) + ", exact " + std::to_string(exact));
}

TEST_CASE("render: dashes of a pixel with gaps of a pixel stay visible when units do not divide pixels exactly") {
    // 14.4 units over 992 px: a dash and a gap of one pixel each, written in units, make a period that the scale
    // turns into 2 px give or take a rounding error. It is drawn dash by dash, not as a solid line at half tone.
    const double u = 14.4 / 992;
    char content[160];
    std::snprintf(content, sizeof content, "0 g %.6f w [%.9f %.9f] 0 d 1 50 m 13 50 l S", 5 * u, u, u);
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 14.4 100] /Contents 4 0 R >>");
    b.add(streamObj("", content));
    RenderSetup rs;
    rs.width = 992;
    const Rendered r = render(b.build(), rs);
    CHECK(r.ok);
    if (!r.ok) return;
    const int y = int(std::lround((100 - 50) / u));
    int lo = 255, hi = 0;
    for (int x = 100; x < 140; ++x) {
        lo = std::min(lo, G(r.at(x, y)));
        hi = std::max(hi, G(r.at(x, y)));
    }
    CHECK_MSG(hi - lo > 150, "darkest " + std::to_string(lo) + ", lightest " + std::to_string(hi));
}

TEST_CASE("render: a dash array of over a thousand lengths uses the last ones too") {
    // Six hundred dash-and-gap pairs of 0.05 (30 units of half tone), then a dash of 200: past x = 30 the line is solid.
    std::string lens;
    for (int i = 0; i < 600; ++i) lens += ".05 .05 ";
    const std::string dash = "[" + lens + "200 .05]";
    for (const bool viaGs : {false, true}) {
        const std::string content = viaGs ? "/D gs 0 g 20 w 0 50 m 100 50 l S" : "0 g 20 w " + dash + " 0 d 0 50 m 100 50 l S";
        const Rendered r = render(onePage(content, viaGs ? "/ExtGState << /D << /D [" + dash + " 0] >> >>" : ""));
        CHECK(r.ok);
        CHECK_MSG(G(r.at(70, 50)) < 10, std::string(viaGs ? "ExtGState" : "d") + ": " + std::to_string(G(r.at(70, 50))));
        CHECK(G(r.at(10, 50)) > 60);  // the fine part stays half tone
    }
    // Two long arrays that differ only at the end, in turn, and under a form drawn with each: none takes the other's.
    const std::string other = "[" + lens + ".05 200]";
    const std::string states = "/ExtGState << /D << /D [" + dash + " 0] >> /E << /D [" + other + " 0] >> >>";
    const std::string line = "0 g 10 w 0 50 m 100 50 l S";
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", line);
    const std::string down = " 1 0 0 1 0 -30 cm ";
    for (const bool viaForm : {false, true}) {
        const std::string mark = viaForm ? "/F Do" : line;
        const Rendered r = render(onePage("/D gs " + mark + down + "/E gs " + mark, states + " /XObject << /F 5 0 R >>", "", {form}));
        CHECK(r.ok);
        CHECK(G(r.at(70, 50)) < 10);
        CHECK(G(r.at(70, 80)) > 245);
    }
}

TEST_CASE("render: a long dash array set or stroked many times is read once") {
    std::string lens;
    for (int i = 0; i < 32768; ++i) lens += "1 2 ";
    const std::string res = "/ExtGState << /G << /D [[" + lens + "] 0] >> >>";
    const auto read = [&](const std::string& content, PageDL& pd) {
        std::string err;
        const auto doc = Document::open(std::make_unique<OwnedBytes>(onePage(content, res)), err, "");
        CHECK(doc);
        if (!doc) return 1e9;
        FontStore fonts(LEYENDA_TEST_FONT_DIR);
        ColorStore color(*doc);
        ImageStore images;
        images.color = &color;
        InterpOptions io;
        io.fonts = &fonts;
        io.images = &images;
        io.color = &color;
        const auto t0 = std::chrono::steady_clock::now();
        interpretPage(*doc, doc->page(0), pd, io);
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    };
    // Reading the lengths each time takes minutes for the first and the second.
    std::string set, saved, strokes;
    for (int i = 0; i < 1000000; ++i) set += "/G gs\n";
    saved = "/G gs\n";
    for (int i = 0; i < 300000; ++i) saved += "q Q\n";
    for (int i = 0; i < 20000; ++i) strokes += "/G gs 0 50 m 9 50 l S\n";
    for (const std::string* c : {&set, &saved, &strokes}) {
        PageDL pd;
        const double s = read(*c, pd);
        CHECK_MSG(s < 10, std::to_string(s));
        CHECK(pd.dashes.size() == (c == &strokes ? 1u : 0u));
    }
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(render(onePage(strokes, res)).ok);
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK_MSG(s < 10, std::to_string(s));
}

TEST_CASE("render: dashes finer than a pixel cover the line their caps fill") {
    // Dashes and gaps of 0.001 on a 20-unit line: with square caps each dash reaches 10 past its ends, so the
    // line is solid; with butt caps it is half covered.
    Rendered sq = render(onePage("0 0 0 RG 20 w 2 J [0.001 0.001] 0 d 10 50 m 90 50 l S"));
    Rendered bt = render(onePage("0 0 0 RG 20 w 0 J [0.001 0.001] 0 d 10 50 m 90 50 l S"));
    CHECK(near(sq.at(50, 50), 0, 0, 0, 8));
    CHECK(near(bt.at(50, 50), 128, 128, 128, 16));
}

TEST_CASE("render: a stroke that turns straight back has its join there") {
    // m A l B h: closed over two points, it turns back at B and at A. With round joins those ends are half
    // discs (joins, not caps: butt caps do not cut them); with miter joins, flat.
    Rendered rj = render(onePage("0 0 0 RG 20 w 0 J 1 j 30 50 m 70 50 l h S"));
    Rendered mj = render(onePage("0 0 0 RG 20 w 0 J 0 j 30 50 m 70 50 l h S"));
    CHECK(near(rj.at(76, 50), 0, 0, 0, 8));
    CHECK(near(rj.at(23, 50), 0, 0, 0, 8));
    CHECK(near(mj.at(76, 50), 255, 255, 255, 8));
}

TEST_CASE("render: blend modes inside a small reused form act on what is below it") {
    // A non-isolated group of two Multiply fills, drawn twice at 10 px over yellow: green x yellow = green,
    // blue x yellow = black. Composited from a tile drawn over transparency it would show blue.
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency >> "
                                       "/Resources << /ExtGState << /M << /BM /Multiply >> >> >>",
                                       "/M gs 0 1 0 rg 0 0 50 100 re f 0 0 1 rg 50 0 50 100 re f");
    Rendered r = render(onePage("1 1 0 rg 0 0 100 100 re f q 0.12 0 0 0.12 20 40 cm /F Do Q q 0.12 0 0 0.12 60 40 cm /F Do Q",
                                "/XObject << /F 5 0 R >>", "", {form}));
    CHECK(r.ok);
    CHECK(near(r.at(23, 54), 0, 255, 0, 24));  // left half of the first copy
    CHECK(near(r.at(29, 54), 0, 0, 0, 24));    // right half
    CHECK(near(r.at(69, 54), 0, 0, 0, 24));
}

TEST_CASE("render: a small image drawn smaller still shows the mean of its samples") {
    // 40 x 40 one-sample stripes, black and white, drawn at 7.7 px (a bitmap glyph's size): five stripe
    // pairs per pixel, so the inside is mid grey, not stripes of whatever samples the pixel centres hit.
    std::string px;
    for (int y = 0; y < 40; ++y) px += std::string(5, char(0x55));
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 40 /Height 40 /ImageMask true "
                                      "/BitsPerComponent 1", px);
    Rendered r = render(onePage("q 7.7 0 0 7.7 40.3 40.3 cm /Im0 Do Q", "/XObject << /Im0 5 0 R >>", "", {img}));
    CHECK(r.ok);
    int bad = 0;
    for (int y = 52; y < 59; ++y)  // device rows of 41.3..47 in page space: inside the image
        for (int x = 41; x < 47; ++x) bad += !near(r.at(x, y), 128, 128, 128, 24);
    CHECK(bad == 0);
}

TEST_CASE("render: large Flate image is box-filtered while decoding") {
    // 4800 x 4000 gray (19 M samples, above the whole-decode budget): top half black, bottom half white, with
    // a PNG predictor. Drawn at 100 px it is decoded straight to a reduced level.
    const int W = 4800, H = 4000;
    std::string raw;
    raw.reserve(size_t(W + 1) * H);
    for (int y = 0; y < H; ++y) {
        raw += char(y == 0 ? 0 : 2);  // None, then Up
        for (int x = 0; x < W; ++x) raw += char(y == 0 ? 0 : (y == H / 2 ? 255 : 0));
    }
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 4800 /Height 4000 /ColorSpace "
                                      "/DeviceGray /BitsPerComponent 8 /Filter /FlateDecode /DecodeParms "
                                      "<< /Predictor 15 /Colors 1 /Columns 4800 >>", zlibCompress(raw));
    Rendered r = render(onePage("q 100 0 0 100 0 0 cm /Im0 Do Q", "/XObject << /Im0 5 0 R >>", "", {img}));
    CHECK(near(r.at(50, 20), 0, 0, 0, 4));
    CHECK(near(r.at(50, 80), 255, 255, 255, 4));
}

TEST_CASE("render: a large RGB image reduced while it is inflated matches the same image unfiltered") {
    // 5000 x 4600 RGB noise (69 MB, streamed by rows; compressed well over the size inflated on a helper
    // thread). The same samples stored plain, Flate with and without a PNG predictor (piped), and Flate as a
    // one-filter array with the default /Decode spelled out: all must agree.
    const int W = 5000, H = 4600;
    std::string raw(size_t(W) * 3 * H, '\0');
    uint32_t seed = 7;
    for (size_t i = 0; i < raw.size(); i += 3) {
        seed = seed * 1103515245u + 12345u;
        const uint32_t v = seed >> 8;
        raw[i] = char(v & 0xff); raw[i + 1] = char((v >> 8) & 0x3f); raw[i + 2] = char(0x80 | ((v >> 14) & 0x0f));
    }
    std::string png;
    png.reserve(raw.size() + H);
    for (int y = 0; y < H; ++y) {
        const char* r = raw.data() + size_t(y) * W * 3;
        png += char(1);  // Sub
        for (int x = 0; x < W * 3; ++x) png += char(uint8_t(r[x]) - (x >= 3 ? uint8_t(r[x - 3]) : 0));
    }
    const std::string head = "/Type /XObject /Subtype /Image /Width 5000 /Height 4600 /ColorSpace /DeviceRGB "
                             "/BitsPerComponent 8 ";
    const std::string zf = zlibCompress(raw), zp = zlibCompress(png);
    CHECK(zf.size() > (size_t(4) << 20));
    auto draw = [&](const std::string& img) {
        RenderSetup rs;
        rs.width = 230;
        return render(onePage("q 230 0 0 211.6 0 0 cm /Im0 Do Q", "/XObject << /Im0 5 0 R >>", "", {img}), rs);
    };
    Rendered plain = draw(streamObj(head, raw));
    Rendered spelled = draw(streamObj(head + "/Filter [/FlateDecode] /Decode [0 1. 0 1 +0 1]", zf));
    Rendered flate = draw(streamObj(head + "/Filter /FlateDecode", zf));
    Rendered pred = draw(streamObj(head + "/Filter /FlateDecode /DecodeParms << /Predictor 15 /Colors 3 /Columns 5000 >>", zp));
    CHECK(plain.ok);
    CHECK(plain.px.size() > 40000);
    CHECK(plain.px == flate.px);
    CHECK(plain.px == pred.px);
    CHECK(plain.px == spelled.px);
    // Not a flat colour: the reduction kept the per-channel means apart.
    CHECK(G(plain.at(100, 100)) < 0x30);
    CHECK(B(plain.at(100, 100)) > 0x80);
}

TEST_CASE("render: a comment inside an operand array is skipped") {
    const std::string line = " 0 d 4 w 0 50 m 100 50 l S";
    Rendered plain = render(onePage("[6 3 2 3]" + line));
    Rendered commented = render(onePage("[6 3 2 %917\n3]" + line));
    Rendered digits = render(onePage("[6 3 2 917 3]" + line));
    CHECK(plain.ok);
    CHECK(plain.px == commented.px);
    CHECK(plain.px != digits.px);
}

TEST_CASE("render: overlapping transparency groups in one band each start from a clear layer") {
    // Two groups at half alpha whose boxes overlap; the second paints only the right part of its box,
    // so nothing of the first may show through it there.
    const std::string grp = "/Type /XObject /Subtype /Form /Group << /S /Transparency >> ";
    Rendered r = render(onePage("/GS0 gs /F1 Do /F2 Do", "/XObject << /F1 5 0 R /F2 6 0 R >> /ExtGState << /GS0 7 0 R >>", "",
                                {streamObj(grp + "/BBox [10 40 30 60]", "0 0 1 rg 10 40 20 20 re f 10 40 10 20 re f"),
                                 streamObj(grp + "/BBox [20 40 40 60]", "1 0 0 rg 30 40 10 20 re f 30 40 5 20 re f"),
                                 "<< /Type /ExtGState /ca 0.5 >>"}));
    CHECK(r.ok);
    CHECK(near(r.at(5, 50), 255, 255, 255));
    CHECK(near(r.at(15, 50), 127, 127, 255, 4));
    CHECK(near(r.at(25, 50), 127, 127, 255, 4));
    CHECK(near(r.at(35, 50), 255, 127, 127, 4));
    CHECK(near(r.at(45, 50), 255, 255, 255));
}

TEST_CASE("render: in a knockout group an element at opacity 0 still knocks out earlier members") {
    // Green page, then a group with a red square and, at opacity 0: a fill and a transparency group over the
    // upper half, a thick stroke along the top and text in the lower half. With /K they show the green
    // backdrop under them; without, the red stays.
    auto draw = [](const std::string& k) {
        const std::string grp = "/Type /XObject /Subtype /Form /Group << /S /Transparency" + k + " >> ";
        return render(onePage("0 1 0 rg 0 0 100 100 re f /F1 Do", "/XObject << /F1 5 0 R >>", "",
                              {streamObj(grp + "/BBox [0 0 100 100] /Resources << /XObject << /F2 6 0 R >> "
                                               "/ExtGState << /Z 7 0 R >> /Font << /T << /Type /Font /Subtype "
                                               "/Type1 /BaseFont /Helvetica >> >> >>",
                                         "1 0 0 rg 10 10 80 80 re f q /Z gs 0 0 1 rg 0 0 1 RG 20 50 30 30 re f "
                                         "/F2 Do 6 w 10 85 m 90 85 l S BT /T 30 Tf 14 18 Td (HHH) Tj ET Q"),
                               streamObj("/Type /XObject /Subtype /Form /Group << /S /Transparency >> /BBox [0 0 100 100]",
                                         "0 0 1 rg 50 50 30 30 re f"),
                               "<< /Type /ExtGState /ca 0 /CA 0 >>"}));
    };
    auto greenInText = [](const Rendered& r) {
        int n = 0;
        for (int y = 55; y < 85; ++y)
            for (int x = 12; x < 88; ++x) n += near(r.at(x, y), 0, 255, 0);
        return n;
    };
    Rendered ko = draw(" /K true");
    CHECK(ko.ok);
    CHECK(near(ko.at(15, 35), 255, 0, 0));
    CHECK(near(ko.at(35, 35), 0, 255, 0));  // fill
    CHECK(near(ko.at(65, 35), 0, 255, 0));  // group
    CHECK(near(ko.at(85, 35), 255, 0, 0));
    CHECK(near(ko.at(50, 15), 0, 255, 0));  // stroke
    CHECK(near(ko.at(5, 50), 0, 255, 0));
    CHECK_MSG(greenInText(ko) > 150, std::to_string(greenInText(ko)));
    Rendered plain = draw("");
    CHECK(near(plain.at(35, 35), 255, 0, 0));
    CHECK(near(plain.at(65, 35), 255, 0, 0));
    CHECK(near(plain.at(50, 15), 255, 0, 0));
    CHECK_EQ(greenInText(plain), 0);
}

TEST_CASE("render: thin strokes packed denser than a pixel fall back to coverage") {
    // 400 hairlines across a 100 px page are 4 per pixel: drawn as full one-pixel lines they would paint
    // the page solid black. A single hairline keeps its full weight.
    std::string dense = "0.01 w ";
    for (int i = 0; i < 400; ++i) dense += "0 " + std::to_string(i * 0.25) + " m 100 " + std::to_string(i * 0.25) + " l ";
    dense += "S";
    Rendered d = render(onePage(dense));
    CHECK(R(d.at(50, 50)) > 60);
    Rendered s = render(onePage("0.01 w 0 50.5 m 100 50.5 l S"));
    CHECK(R(s.at(50, 49)) < 40);
}

TEST_CASE("render: balanced thin lines fade where many separate strokes pack a region") {
    // A hatch drawn one stroke per line, 0.05 wide every 0.25: each stroke alone is a sparse thin line, so the
    // default draws them all 1 px opaque and the band turns black. Balanced draws the band near its own ink;
    // a lone hairline next to it stays opaque in both.
    std::string hatch = "0.05 w ";
    for (int i = 0; i < 160; ++i) hatch += "0 " + std::to_string(20 + i * 0.25) + " m 60 " + std::to_string(20 + i * 0.25) + " l S ";
    hatch += "0 80.5 m 100 80.5 l S";
    const std::string pdf = onePage(hatch);
    Rendered full = render(pdf);
    RenderSetup bal;
    bal.thinDensity = true;
    Rendered b = render(pdf, bal);
    RenderSetup cov;
    cov.thinFull = false;
    Rendered c = render(pdf, cov);
    double fullMean = 0, balMean = 0, covMean = 0;
    for (int y = 45; y < 55; ++y)
        for (int x = 20; x < 40; ++x) fullMean += R(full.at(x, y)), balMean += R(b.at(x, y)), covMean += R(c.at(x, y));
    fullMean /= 200, balMean /= 200, covMean /= 200;
    CHECK(fullMean < 30);
    CHECK(balMean > fullMean + 60);
    CHECK(balMean < covMean);  // still heavier than its own ink
    CHECK(R(b.at(80, 19)) < 40);
    CHECK(R(full.at(80, 19)) < 40);
    // Nothing thin and dense: balanced is the default, pixel for pixel.
    const std::string sparse = onePage("0.05 w 10 10 m 90 90 l S 0.05 w 10 90 m 90 10 l S 2 w 10 50 m 90 50 l S");
    CHECK(render(sparse, bal).px == render(sparse).px);
}

namespace {

// A coordinate as contents write it: no exponent.
std::string plain(double v) {
    char b[400];
    snprintf(b, sizeof b, "%.4f", v);
    return b;
}

// 'c' with {X} the far coordinate, {2X} twice it, and {Y} the height 5 + X / 2, the same line at every X.
std::string farContents(std::string c, double x) {
    auto all = [&c](const std::string& what, const std::string& with) {
        for (size_t at; (at = c.find(what)) != std::string::npos;) c.replace(at, what.size(), with);
    };
    all("{2X}", plain(2 * x));
    all("{X}", plain(x));
    all("{Y}", plain(5 + x / 2));
    return c;
}

int worstDifference(const Rendered& a, const Rendered& b) {
    if (!a.ok || !b.ok || a.px.size() != b.px.size()) return 999;
    int worst = 0;
    for (size_t i = 0; i < a.px.size(); ++i)
        for (int k = 0; k < 32; k += 8)
            worst = std::max(worst, std::abs(int(a.px[i] >> k & 255) - int(b.px[i] >> k & 255)));
    return worst;
}

// Powers of two, so that every dash pattern below repeats a whole number of times up to each.
const double kFarAt[] = {std::ldexp(1, 20), std::ldexp(1, 21), std::ldexp(1, 24), std::ldexp(1, 30),
                         std::ldexp(1, 34), std::ldexp(1, 40), std::ldexp(1, 50), std::ldexp(1, 67)};
// So far away a whole dash is less than a double tells apart: where the dashes fall means nothing.
bool dashesLost(const std::string& shape, double x) { return x > 1e15 && shape.find("] ") != std::string::npos; }

const char* const kFarShapes[] = {
    "3 w 10 10.5 m {X} 10.5 l S",                                            // level, upright, sloped
    "3 w 10.5 10 m 10.5 {X} l S",
    "3 w 10 10 m {X} {Y} l S",
    "3 w -{X} 30.5 m {X} 30.5 l S",                                          // far at both ends
    "3 w -{X} -{X} m {X} {X} l S",
    "3 w 10 10 m {X} 10 l {X} {X} l 10 {X} l s",                             // joined far away
    "10 10 m {X} 10 l {X} {Y} l f",                                          // filled: closed by the fill, or not
    "{X} 10 m 10 10 l {X} {Y} l f",
    "10 10 m {X} 10 l {X} {Y} l h f",
    "{X} {Y} m {X} 10 l 10 10 l f",
    "-{X} 10 {2X} 50 re f",
    "-{X} -{X} {2X} {2X} re f 1 g 20 20 30 9 re f",
    "-{X} -{X} {2X} {2X} re 30 20 30 50 re f*",                              // windings kept
    "-{X} -{X} {2X} {2X} re 30 20 30 50 re f",
    "3 w 0.9 0.2 0.1 RG -{X} 10 m {X} 10 l {X} {X} l -{X} {X} l B",          // filled and stroked
    "3 w 0.9 0.2 0.1 RG 10 10 m {X} 10 l {X} {Y} l B",
    "/G gs 9 w 0.9 0.2 0.1 RG 10 10 m {X} 10 l {X} {Y} l b",
    "-{X} 10 {2X} 50 re W n 20 0 30 90 re f",                                // clips
    "10 10 m {X} 10 l {X} {Y} l W n 0 0 100 100 re f",
    "3 w [5 3] 0 d 10 10.5 m {X} 10.5 l S",                                  // dashes, from here and from there
    "3 w [5 3] 1 d {X} 10.5 m 10 10.5 l S",
    "3 w [5 3] 2 d {X} 20.5 m -{X} 20.5 l S",
    "3 w [5 3] 0 d 20 20 m {X} 20 l {X} 60 l 20 60 l S",
    "2 0 0 1 0 0 cm 3 w [5 3] 1 d {X} 10.5 m 10 10.5 l S",
    "1 J 1 j 4 w 20 20 m 60 20 l {X} 20 l {X} 70 l 20 70 l S",               // caps and joins
    "60 w 50 {X} m 50 50 l S",                                               // wide strokes, one from outside
    "1850 w -{X} 1000 m {X} 1000 l S",
    "500 M 2 w 10 50 m 80 52 l 10 54 l {X} 54 l S",                          // a sharp corner
};

}  // namespace

TEST_CASE("render: a path with points very far away draws as cut by hand, and leaves the rest of the page alone") {
    const std::string res = "/ExtGState << /G << /CA 0.5 /ca 0.5 >> >>";
    const std::string rest = " [] 0 d 0.5 g 50.25 50 20 30 re f 1 w 0 G 5 90.5 m 95 88 l S";
    for (const char* shape : kFarShapes) {
        const std::string what = shape;
        auto page = [&](double x) { return onePage("q " + farContents(shape, x) + " Q" + rest, res); };
        for (const int mode : {0, 1, 2}) {  // compacted at the end, while interpreting, not at all
            RenderSetup rs;
            rs.compact = mode != 2;
            rs.compactLive = mode == 1;
            const Rendered hand = render(page(1024), rs);
            CHECK(std::count_if(hand.px.begin(), hand.px.end(), [](uint32_t p) { return p != 0xffffffffu; }) > 600);
            for (const double x : kFarAt) {
                if (dashesLost(what, x)) continue;
                const int d = worstDifference(render(page(x), rs), hand);
                if (d > 1) printf("  %s, at %g, mode %d: off by %d\n", shape, x, mode, d);
                CHECK(d <= 1);
            }
        }
    }
}

TEST_CASE("render: what is drawn beside a path with points very far away is the same to the last bit") {
    const std::string rest = "0.5 g 50.3 50.7 20 30 re f 1 w 5 90.5 m 95 88 l S 0 0 1 rg 20 70 m 30 95 45 60 47 81 c f";
    const Rendered alone = render(onePage(rest));
    for (const double x : kFarAt)
        for (const char* far : {"{X} 10 m {X} 50 l S ", "{X} {X} 10 10 re f ", "-{X} 200 m 0 200 {X} 300 {X} 200 c B ",
                                "{X} 10 m 300 20 l 300 {X} l h f "})
            for (const bool live : {false, true}) {
                RenderSetup rs;
                rs.compactLive = live;
                CHECK(render(onePage(farContents(far, x) + rest), rs).px == alone.px);
                CHECK(render(onePage(rest + " " + farContents(far, x)), rs).px == alone.px);
            }
}

TEST_CASE("render: curves with control points very far away draw as their own lines cut by hand") {
    for (const double x : kFarAt) {
        if (x > 1e13) continue;  // the points worked out below are no longer exact
        const double c[][8] = {{10, 10, 30, 10, x, 40, x, 60},
                               {10, 80, x, 80, x, 20, 10, 20},
                               {-x, 30, -x / 3, 30, x / 3, 30, x, 30},
                               {50, 10, 50, x, 60, x, 60, 10}};
        for (const auto& p : c) {
            std::string curve = "3 w " + plain(p[0]) + " " + plain(p[1]) + " m";
            for (int i = 2; i < 8; ++i) curve += " " + plain(p[i]);
            // As lines: the part within 2000 units, its parameter in steps that grow with the distance.
            std::string lines = "3 w 1 j";
            bool first = true;
            auto at = [&](double t, double u) {
                const double w[4] = {u * u * u, 3 * u * u * t, 3 * u * t * t, t * t * t};
                const double px = w[0] * p[0] + w[1] * p[2] + w[2] * p[4] + w[3] * p[6];
                const double py = w[0] * p[1] + w[1] * p[3] + w[2] * p[5] + w[3] * p[7];
                if (std::fabs(px) < 4000 && std::fabs(py) < 4000) {
                    lines += " " + plain(px) + " " + plain(py) + (first ? " m" : " l");
                    first = false;
                } else if (!first) {
                    lines += " S";
                    first = true;
                }
            };
            at(0, 1);
            for (double t = 1e-16; t < 0.5; t *= 1.01) at(t, 1 - t);
            if (std::fabs(p[0] + p[6]) < 1)  // through the middle
                lines += first ? " -2000 30 m 2000 30 l" : "";
            for (double u = 0.5; u > 1e-16; u /= 1.01) at(1 - u, u);
            at(1, 0);
            lines += " S";
            for (const bool compact : {true, false}) {
                RenderSetup rs;
                rs.compact = compact;
                const int d = worstDifference(render(onePage(curve + " c S"), rs), render(onePage(lines), rs));
                if (d > 6) printf("  curve %d at %g: off by %d\n", int(&p - c), x, d);
                CHECK(d <= 6);
            }
        }
    }
}

TEST_CASE("render: a turned pattern of very narrow or very low cells keeps its bands along their long side") {
    // Bands 20 wide every 40, blue on red, at 30 degrees: cells far narrower than a pixel one way, 40 long the other.
    for (const double small : {0.3, 0.02})
        for (const bool low : {false, true}) {
            const std::string a = std::to_string(small), b = std::to_string(-small), w = std::to_string(3 * small), e = std::to_string(2 * small);
            const std::string dict = low ? "/BBox [0 " + b + " 40 " + e + "] /XStep 40 /YStep " + a : "/BBox [" + b + " 0 " + e + " 40] /XStep " + a + " /YStep 40";
            const std::string cell = low ? "0 0 1 rg 0 " + b + " 20 " + w + " re f" : "0 0 1 rg " + b + " 0 " + w + " 20 re f";
            const Rendered r = render(onePage(
                "1 0 0 rg 0 0 100 100 re f /Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "",
                {streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 " + dict +
                           " /Resources << >> /Matrix [.8660254 .5 -.5 .8660254 0 0]", cell)}));
            CHECK(r.ok);
            int blue = 0, red = 0;
            for (int y = 0; y < 100; ++y)
                for (int x = 0; x < 100; ++x) {
                    const double X = x + .5, Y = 99.5 - y;
                    const double along = low ? .8660254 * X + .5 * Y : -.5 * X + .8660254 * Y;
                    const double at = along - 40 * std::floor(along / 40);
                    if (at > 2 && at < 18) blue += near(r.at(x, y), 0, 0, 255, 3) ? 1 : -10000;
                    if (at > 22 && at < 38) red += near(r.at(x, y), 255, 0, 0, 3) ? 1 : -10000;
                }
            CHECK(blue > 3000 && red > 3000);
        }
}

TEST_CASE("render: forms and pattern cells with points very far away draw as cut by hand wherever they are placed") {
    const std::string uses = "q 1 0 0 1 3 4 cm /F Do Q q 0.3 0.1 -0.1 0.3 60 50 cm /F Do Q q 40 0 0 40 -900 -890 cm /F Do Q "
                             "/Pattern cs /P scn 5 60 50 35 re f";
    for (const char* shape : kFarShapes) {
        const std::string what = shape;
        if (what.find("/G gs") != std::string::npos) continue;
        for (const bool instance : {true, false}) {
            RenderSetup rs;
            rs.instanceForms = instance;
            auto page = [&](double x) {
                const std::string c = farContents(shape, x);
                return onePage(uses, "/XObject << /F 5 0 R >> /Pattern << /P 6 0 R >>", "",
                               {streamObj("/Type /XObject /Subtype /Form /BBox [0 0 40 40] /Resources << >>", c),
                                streamObj("/PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 40 40] /XStep 45 /YStep 45 "
                                          "/Matrix [0.5 0 0 0.5 0 0] /Resources << >>", c)});
            };
            const Rendered hand = render(page(4096), rs);
            for (const double x : kFarAt) {
                if (dashesLost(what, x)) continue;
                // Drawn into the page's list, turned: near enough to be kept as it is at the first distance, and
                // at the last ones past what the doubles of the turned points hold.
                if (!instance && (x < 1.5e6 || x > 1e14)) continue;
                const int d = worstDifference(render(page(x), rs), hand);
                if (d > 2) printf("  %s, at %g, instanced %d: off by %d\n", shape, x, int(instance), d);
                CHECK(d <= 2);
            }
        }
    }
}

namespace {

// A page of many small fills, on and past its edges, a few large ones, strokes and nested clips.
std::string scattered() {
    std::string c;
    uint32_t seed = 7;
    auto next = [&seed](int n) { seed = seed * 1103515245u + 12345u; return int((seed >> 16) % uint32_t(n)); };
    for (int i = 0; i < 900; ++i) {
        const std::string at = std::to_string(next(1200) / 10.0 - 10) + " " + std::to_string(next(1200) / 10.0 - 10) + " ";
        c += "0." + std::to_string(next(10)) + " 0." + std::to_string(next(10)) + " 0.5 rg ";
        if (i % 90 == 50) c += "q " + at + "40 30 re W n ";
        if (i % 90 == 80) c += "Q ";
        if (i % 7 == 3) c += std::to_string(next(4)) + " w " + at + "m " + std::to_string(next(100)) + " 50 l S ";
        else if (i % 101 == 5) c += at + "70 60 re f ";
        else c += at + std::to_string(next(90) / 10.0) + " " + std::to_string(next(90) / 10.0) + " re f ";
    }
    return c;
}

}  // namespace

TEST_CASE("render: the page index lists in each cell the commands that touch it, in order") {
    const Rendered r = render(onePage(scattered()), RenderSetup{});
    CHECK(r.ok);
    PageIndex ix;
    buildIndex(r.pd, ix);
    const PageIndex::Lists& l = ix.lists(r.pd);
    const DL& d = r.pd.dls[0];
    auto cell = [&ix](double v) { return std::clamp(int(std::floor(v)), 0, ix.g - 1); };
    CHECK_EQ(l.from.size(), size_t(ix.g) * size_t(ix.g) + 1);
    CHECK(l.from.front() == 0 && l.from.back() == l.items.size());
    size_t listed = 0;
    int bad = 0;
    for (int y = 0; y < ix.g; ++y)
        for (int x = 0; x < ix.g; ++x) {
            std::vector<uint32_t> want;  // fills, found by looking at every command (a stroke also takes its width)
            for (uint32_t i = 0; i < d.cmds.size(); ++i) {
                const Cmd& c = d.cmds[i];
                if (c.op != Op::Path || (c.flags & kStroke) || !(d.box(c)[0] <= d.box(c)[2])) continue;
                const int x0 = cell((d.box(c)[0] - ix.x0) / ix.cw), x1 = cell((d.box(c)[2] - ix.x0) / ix.cw);
                const int y0 = cell((d.box(c)[1] - ix.y0) / ix.ch), y1 = cell((d.box(c)[3] - ix.y0) / ix.ch);
                if ((x1 - x0 + 1) * (y1 - y0 + 1) * 4 > ix.g * ix.g) continue;  // in 'always'
                if (x0 <= x && x <= x1 && y0 <= y && y <= y1) want.push_back(i);
            }
            const size_t k = size_t(y) * size_t(ix.g) + size_t(x);
            std::vector<uint32_t> got;
            for (size_t j = l.from[k]; j < l.from[k + 1]; ++j) {
                bad += j > l.from[k] && l.items[j] <= l.items[j - 1];
                if (!(d.cmds[l.items[j]].flags & kStroke)) got.push_back(l.items[j]);
            }
            bad += got != want;
            listed += got.size();
        }
    CHECK(bad == 0);
    CHECK(listed > 2000);
    CHECK(!l.always.empty());
    for (double zoom : {2.0, 3.0, 7.0}) {  // part of the page: the same pixels through the index or not
        RenderSetup on, off;
        on.width = off.width = 200;
        on.zoom = off.zoom = zoom;
        off.index = false;
        const Rendered a = render(onePage(scattered()), on), b = render(onePage(scattered()), off);
        CHECK(a.ok && b.ok);
        CHECK(a.px == b.px);
    }
}

TEST_CASE("render: threads drawing parts of a page at once make its index once and draw as alone") {
    const Rendered r = render(onePage(scattered()), RenderSetup{});
    CHECK(r.ok);
    PageIndex ready;
    buildIndex(r.pd, ready);
    const PageIndex::Lists& want = ready.lists(r.pd);  // made before anything is drawn
    const int kThreads = 8;
    auto view = [&](int t) {  // an eighth of the page each way, somewhere else for each thread
        Viewport vp = fitViewport(r.pd, 0, 1600, 1);
        vp.w = vp.h = 200;
        vp.m = vp.m.mul(Mat{1, 0, 0, 1, -170.0 * t, -150.0 * (kThreads - 1 - t)});
        return vp;
    };
    auto draw = [&](int t, const PageIndex& ix) {
        std::vector<uint32_t> px(200 * 200, 0xffffffffu);
        RasterOptions ro;
        ro.threads = 1;
        rasterize(r.pd, view(t), px.data(), ro, nullptr, &ix);
        return px;
    };
    std::vector<std::vector<uint32_t>> alone;
    for (int t = 0; t < kThreads; ++t) alone.push_back(draw(t, ready));
    int bad = 0;
    for (int round = 0; round < 20; ++round) {
        PageIndex ix;
        buildIndex(r.pd, ix);
        std::vector<std::vector<uint32_t>> px(kThreads);
        std::vector<const PageIndex::Lists*> seen(kThreads);
        std::atomic<int> started{0};
        std::vector<std::thread> ts;
        for (int t = 0; t < kThreads; ++t)
            ts.emplace_back([&, t] {
                started.fetch_add(1);
                while (started.load() < kThreads) std::this_thread::yield();  // all at once
                px[size_t(t)] = draw(t, ix);
                seen[size_t(t)] = &ix.lists(r.pd);
            });
        for (auto& t : ts) t.join();
        const PageIndex::Lists& l = ix.lists(r.pd);
        bad += l.from != want.from || l.items != want.items || l.always != want.always || l.clips != want.clips || l.popOf != want.popOf;
        for (int t = 0; t < kThreads; ++t) bad += px[size_t(t)] != alone[size_t(t)] || seen[size_t(t)] != &l;
    }
    CHECK(bad == 0);
    CHECK(alone[0] != alone[7]);
}

TEST_CASE("render: images are cached at the needed level, evicted by budget and decoded again on zoom") {
    // 400 x 400 RGB with a fine checker (2-sample squares), Flate: drawn at 100 px it needs a quarter of it.
    std::string raw;
    for (int y = 0; y < 400; ++y)
        for (int x = 0; x < 400; ++x) {
            const bool on = ((x / 2) + (y / 2)) & 1;
            raw += char(on ? 255 : 0); raw += char(x * 255 / 399); raw += char(y * 255 / 399);
        }
    const std::string pdf = onePage("q 100 0 0 100 0 0 cm /Im0 Do Q", "/XObject << /Im0 5 0 R >>", "",
                                    {streamObj("/Type /XObject /Subtype /Image /Width 400 /Height 400 /ColorSpace "
                                               "/DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode", zlibCompress(raw))});
    // The store is the document's: every render below draws the same open document.
    std::string err;
    auto doc = Document::open(std::make_unique<OwnedBytes>(pdf), err, "");
    CHECK(doc);
    if (!doc) return;
    ColorStore colours(*doc, ColorOptions{});
    ImageStore store;
    RenderSetup small;
    small.images = &store;
    small.doc = doc.get();
    small.colorStore = &colours;
    Rendered a = render(pdf, small);
    CHECK(store.bytes() > 0);
    CHECK(store.bytes() < size_t(400 * 400 * 4) / 4);  // the 100 x 100 level and its mips, not the native samples
    // Evicted: nothing kept, and the next frame decodes again to the same pixels.
    CHECK(store.trim(0) == 0);
    CHECK(store.bytes() == 0);
    Rendered b = render(pdf, small);
    CHECK(a.px == b.px);
    // A budget keeps the most recently used levels.
    CHECK(store.trim(store.bytes() / 2) <= store.bytes());
    // Zoomed in after the small render, the same store gives what a fresh one gives.
    RenderSetup big;
    big.width = 800;
    big.images = &store;
    big.doc = doc.get();
    big.colorStore = &colours;
    Rendered z = render(pdf, big);
    RenderSetup fresh;
    fresh.width = 800;
    Rendered f = render(pdf, fresh);
    CHECK(z.px == f.px);
    CHECK(near(z.at(1, 1), 0, 0, 0, 40) || near(z.at(1, 1), 255, 0, 0, 40));  // the checker is resolved again
    // Zoomed out again, with the native samples now in the store: still what a fresh store gives.
    Rendered o = render(pdf, small);
    CHECK(o.px == a.px);
}

TEST_CASE("render: compacting while interpreting gives the same page") {
    // Many small paths (many batches), repeated geometry (shared encodings across batches), a long path split
    // into groups, a clip, and a form; then the same with a path far outside the quantum's range, which makes
    // the early compaction fall back to the raw encoding.
    auto content = [](bool far) {
        std::string s = "0.2 w ";
        for (int i = 0; i < 300; ++i) {
            const int x = (i * 37) % 97, y = (i * 53) % 89;
            s += std::to_string(x) + " " + std::to_string(y) + " m " + std::to_string(x + 3) + " " +
                 std::to_string(y + 1) + " l " + std::to_string(x + 1) + " " + std::to_string(y + 4) + " l h " +
                 (i % 3 ? "S " : "f ");
            if (i % 50 == 0) s += "10 10 5 5 re f ";  // the same rectangle again and again
            if (far && i == 150) s += "4000000 4000000 m 4000010 4000000 l S ";
        }
        s += "q 5 5 80 80 re W n ";
        for (int k = 0; k < 400; ++k) s += std::to_string(k % 2 ? 5 + k / 5 : 85 - k / 5) + " " + std::to_string(5 + k / 5) + (k ? " l " : " m ");
        s += "S Q /F Do";
        return s;
    };
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", "20 20 m 80 30 l 50 90 l f");
    for (bool far : {false, true}) {
        const std::string pdf = onePage(content(far), "/XObject << /F 5 0 R >>", "", {form});
        RenderSetup raw;
        raw.compact = false;
        RenderSetup after;  // compactDL once interpretation is over
        RenderSetup live;
        live.compactLive = true;
        live.compact = false;
        Rendered a = render(pdf, raw), b = render(pdf, after), c = render(pdf, live);
        CHECK(a.ok && b.ok && c.ok);
        CHECK(b.px == c.px);
        CHECK(c.pd.dls[0].gq != 0);  // compacted in the end either way
        int diff = 0;
        for (size_t i = 0; i < a.px.size(); ++i) diff += a.px[i] != c.px[i];
        CHECK(diff < int(a.px.size() / 100));  // compaction quantizes points to 1/512 unit
    }
}

TEST_CASE("render: large Flate contents read through a window give the same page as plain contents") {
    // About 30 MB of contents: the compressed stream is inflated on a helper thread and read through a sliding
    // window. Tokens of every kind are cut by the window edges, and some are longer than the window margin
    // (a string, an array, a name, a comment), so they must be read again with more data.
    uint32_t seed = 12345;
    auto rnd = [&](uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 16) % n; };
    std::string s;
    s.reserve(31u << 20);
    const char kImg[] = "BI /W 4 /H 2 /BPC 8 /CS /G ID \x10\x80\xf0\x45\x49\x20\x00\xff EI ";
    const std::string img(kImg, sizeof kImg - 1);  // binary data, with a NUL and "EI" inside
    int i = 0;
    while (s.size() < (30u << 20)) {
        const int x = int(rnd(90)), y = int(rnd(90));
        s += "0." + std::to_string(rnd(10)) + " g " + std::to_string(x) + "." + std::to_string(rnd(100)) + " " +
             std::to_string(y) + " " + std::to_string(rnd(9) + 1) + " " + std::to_string(rnd(9) + 1) + " re f\n";
        if (++i % 5000 == 0) s += "q " + std::to_string(x) + " 0 0 5 0 " + std::to_string(y) + " cm " + img + "Q\n";
        if (i % 7001 == 0) s += "(" + std::string(rnd(300), 'a') + ") xx [1 (b) <0a0b> /N] yy << /K [1 2] >> zz\n";
        if (i % 10 == 0) {  // noise, so that the stream stays large compressed
            s += "<";
            for (int k = 0; k < 400; ++k) s += "0123456789abcdef"[rnd(16)];
            s += "> xx\n";
        }
        if (i == 70000) {  // longer than what the window holds ahead of the reader
            const size_t big = 4500000;
            s += "(" + std::string(big, 's') + ") xx\n[" + std::string(big, ' ') + "1] xx\n/" +
                 std::string(big, 'n') + " xx\n%" + std::string(big, 'c') + "\n" + std::string(big, 'o') +
                 "\nq 50 0 0 50 10 10 cm BI /W 2500000 /H 1 /BPC 8 /CS /G ID " + std::string(2500000, '\x7f') +
                 " EI Q\n";
        }
    }
    auto page = [](const std::string& contentObj) {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << >> >>");
        b.add(contentObj);
        return b.build();
    };
    const std::string z = zlibCompress(s);
    CHECK(z.size() > (1u << 20));  // large enough to be piped
    Rendered a = render(page(streamObj("", s))), b = render(page(streamObj("/Filter /FlateDecode", z)));
    CHECK(a.ok && b.ok);
    CHECK(a.pd.st.ops == b.pd.st.ops);
    CHECK(a.pd.st.paths == b.pd.st.paths);
    CHECK(a.pd.st.inlineImages == b.pd.st.inlineImages);
    CHECK(a.pd.st.inlineImages > 0);
    CHECK(a.px == b.px);
}

TEST_CASE("render: a function-based shading is evaluated at every pixel") {
    // A 70 x 70 checkerboard over the page: cells of 1.43 px, finer than any fixed sampling grid would keep.
    const std::string fn = streamObj("/FunctionType 4 /Domain [0 1 0 1] /Range [0 1]",
                                     "{ 70 mul floor exch 70 mul floor add 2 mod }");
    Rendered r = render(onePage("/Sh sh", "/Shading << /Sh 6 0 R >>", "",
                                {fn, "<< /ShadingType 1 /ColorSpace /DeviceGray /Domain [0 1 0 1] "
                                     "/Matrix [100 0 0 100 0 0] /Function 5 0 R >>"}));
    CHECK(r.ok && r.w == 100 && r.h == 100);
    int bad = 0;
    for (int y = 0; y < r.h; ++y)
        for (int x = 0; x < r.w; ++x) {
            const double u = (x + 0.5) / 100, v = 1 - (y + 0.5) / 100;
            const int want = (int(std::floor(u * 70)) + int(std::floor(v * 70))) % 2 ? 255 : 0;
            bad += !near(r.at(x, y), want, want, want, 1);
        }
    CHECK(bad == 0);
}

TEST_CASE("render: a function-based shading finer than its pixels shows their mean") {
    // A 200 x 200 checkerboard over 50 x 50 px: four cells per pixel each way, so every pixel is half black.
    const std::string fn = streamObj("/FunctionType 4 /Domain [0 1 0 1] /Range [0 1]",
                                     "{ 200 mul floor exch 200 mul floor add 2 mod }");
    Rendered r = render(onePage("/Sh sh", "/Shading << /Sh 6 0 R >>", "",
                                {fn, "<< /ShadingType 1 /ColorSpace /DeviceGray /Domain [0 1 0 1] "
                                     "/Matrix [50 0 0 50 25 25] /Function 5 0 R >>"}));
    CHECK(r.ok);
    int bad = 0;
    for (int y = 27; y < 73; ++y)
        for (int x = 27; x < 73; ++x) bad += !near(r.at(x, y), 128, 128, 128, 40);
    CHECK(bad == 0);
}

TEST_CASE("render: small shapes sharing pixels cover them as their areas do") {
    // A form of 16 x 16 abutting black squares, drawn twice at 10 px: squares of 0.625 px, their seams
    // inside pixels. Together they cover the form's box, so its inside is black, not grey at the seams.
    std::string squares;
    for (int j = 0; j < 16; ++j)
        for (int i = 0; i < 16; ++i)
            squares += std::to_string(i * 6.25) + " " + std::to_string(j * 6.25) + " 6.25 6.25 re f ";
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", squares);
    Rendered r = render(onePage("q 0.1 0 0 0.1 20.3 40.3 cm /F Do Q q 0.1 0 0 0.1 60.7 40.7 cm /F Do Q",
                                "/XObject << /F 5 0 R >>", "", {form}));
    CHECK(r.ok);
    int worst = 0;
    for (int x0 : {21, 62})
        for (int y = 51; y < 58; ++y)  // device y runs down: the form spans rows 49.7..59.7 (and 49.3..59.3)
            for (int x = x0; x < x0 + 8; ++x) worst = std::max(worst, int(r.at(x, y) & 0xff));
    CHECK(worst <= 8);
}

TEST_CASE("render: a Mandelbrot set computed by the page's own function") {
    std::string ps = "{ 0 0 0\n";
    for (int i = 0; i < 2000; ++i)
        ps += "2 copy dup mul exch dup mul add 4 lt {2 copy mul 2 mul 3 1 roll dup mul exch dup mul exch sub 4 index add "
              "exch 3 index add 3 -1 roll 1 add 3 1 roll} if\n";
    ps += "pop pop 3 1 roll pop pop 2000 ge { 0 } { 1 } ifelse }";
    // Domain [-2 1] x [-1.5 1.5] over the page: inside the set is black.
    Rendered r = render(onePage("/Sh sh", "/Shading << /Sh 6 0 R >>", "",
                                {streamObj("/FunctionType 4 /Domain [-2 1 -1.5 1.5] /Range [0 1]", ps),
                                 "<< /ShadingType 1 /ColorSpace /DeviceGray /Domain [-2 1 -1.5 1.5] "
                                 "/Matrix [33.333333 0 0 33.333333 66.666667 50] /Function 5 0 R >>"}));
    CHECK(r.ok);
    auto px = [&](double cx, double cy) { return r.at(int((cx + 2) * 100 / 3), int((1.5 - cy) * 100 / 3)); };
    CHECK(near(px(-0.2, 0.0), 0, 0, 0));        // main cardioid
    CHECK(near(px(-1.0, 0.0), 0, 0, 0));        // period-2 bulb
    CHECK(near(px(0.5, 0.0), 255, 255, 255));   // escapes
    CHECK(near(px(-1.9, 1.2), 255, 255, 255));
}

TEST_CASE("render: an iterated function shading draws the same with and without its fast path") {
    // An escape-time step written several equivalent ways (2x as x + x, x + 1 as x - -1, b - a as -(a - b), a
    // comparison as the negation of its opposite), then a step with a trap after the first 300; and integer
    // rounds of a Feistel network, linear and quadratic, modulo a prime and in 12 bits.
    const char* forms[] = {
        "2 copy dup mul exch dup mul add 4 lt { 2 copy mul 2 mul 3 1 roll dup mul exch dup mul exch sub abs 4 index "
        "add exch 3 index add 3 -1 roll 1 add 3 1 roll } if\n",
        "2 copy dup mul exch dup mul add 4 ge not { 2 copy mul dup add 3 -2 roll dup mul exch dup mul sub neg abs 4 "
        "index add exch 3 index add 3 2 roll -1 sub 3 1 roll } if\n",
        "2 copy 0 index mul exch dup mul exch add 4 exch gt { 2 copy exch mul 2 exch mul 3 1 roll dup mul exch 1 copy "
        "mul exch sub abs 4 index exch add 2 1 roll 3 index add 3 -1 roll 1 exch add 3 -2 roll } if\n",
    };
    std::string ps = "{ 0 0 0\n";
    for (int i = 0; i < 1500; ++i) {
        ps += forms[(i * 7 + i / 5) % 3];
        if (i >= 300) ps += "2 copy 9000 mul sin exch 9000 mul sin mul 0.85 gt { exch pop 100 exch } if\n";
    }
    ps += "pop pop 3 -2 roll pop pop dup 1500 ge { pop 0 } { 0.37 mul sin 1 add 2 div } ifelse }";
    std::string rounds = "{ cvi exch cvi exch\n";
    for (int i = 0; i < 3000; ++i) {
        const int k = (i * 7919) % 3001, c = 2 + (i * 104729) % 2999;
        if (i < 1500) rounds += i % 3 == 1 ? "dup dup mul " + std::to_string(k) + " add 3 -1 roll add 3001 mod\n"
                                           : "dup " + std::to_string(c) + " mul " + std::to_string(k) + " exch add 3 2 roll exch add 3001 mod\n";
        else rounds += std::string(i % 2 ? "dup 1 copy mul " : "dup " + std::to_string(c % 4096) + " mul ") + std::to_string(k) +
                       " add 3 -1 roll " + (i % 4 < 2 ? "xor" : "add") + (i % 3 ? " 4095 and\n" : " 4096 mod\n");
    }
    rounds += "exch 4095 div exch 4095 div 1 2 index sub }";
    const std::string shadings[] = {
        "<< /ShadingType 1 /ColorSpace /DeviceGray /Domain [-1.7195 1.0031 -1.3177 1.4049] "
        "/Matrix [0 -36.72959670903 36.72959670903 0 48.39858958349 36.84345845883] /Function 5 0 R >>",
        "<< /ShadingType 1 /ColorSpace /DeviceRGB /Domain [0 1000 0 1000] /Matrix [0.1 0 0 0.1 0 0] /Function 5 0 R >>",
    };
    const std::string functions[] = {
        streamObj("/FunctionType 4 /Domain [-1.7195 1.0031 -1.3177 1.4049] /Range [0 1]", ps),
        streamObj("/FunctionType 4 /Domain [0 1000 0 1000] /Range [0 1 0 1 0 1]", rounds),
    };
    for (int t = 0; t < 2; ++t) {
        const std::string pdf = onePage("/Sh sh", "/Shading << /Sh 6 0 R >>", "", {functions[t], shadings[t]});
        RenderSetup on, off;
        off.fastPaths = 0;
        on.fastPaths = kFastCalculator;
        for (const int threads : {1, 4}) {
            on.threads = off.threads = threads;
            const Rendered a = render(pdf, on), b = render(pdf, off);
            CHECK(a.ok && b.ok && a.w == 100 && a.h == 100);
            CHECK(a.px == b.px);
        }
    }
}

TEST_CASE("render: an iterated function shading gets each pixel centre's exact domain point") {
    // 2000 escape-time steps of |x^2 - y^2| + cx, 1.96xy + cy, the count's parity as grey: near the set's edge a
    // domain point one double ulp away gives another parity. /Matrix turns and moves the domain onto the page,
    // so float inputs or float constants change many pixels.
    const std::string step = "2 copy dup mul exch dup mul add 4 lt { 2 copy mul 1.96 mul 3 -2 roll dup mul exch dup mul exch "
                             "sub abs 4 index add exch 3 index add 3 2 roll 1 add 3 1 roll } if\n";
    std::string ps = "{ 0 0 0\n";
    for (int i = 0; i < 2000; ++i) ps += step;
    ps += "pop pop 3 1 roll pop pop 2 mod }";
    const double s = 36.72959670903, e = 48.39858958349, f = 36.84345845883;
    Rendered r = render(onePage("/Sh sh", "/Shading << /Sh 6 0 R >>", "",
                                {streamObj("/FunctionType 4 /Domain [-1.7195 1.0031 -1.3177 1.4049] /Range [0 1]", ps),
                                 "<< /ShadingType 1 /ColorSpace /DeviceGray /Domain [-1.7195 1.0031 -1.3177 1.4049] "
                                 "/Matrix [0 -36.72959670903 36.72959670903 0 48.39858958349 36.84345845883] /Function 5 0 R >>"}));
    CHECK(r.ok && r.w == 100 && r.h == 100);
    int bad = 0, edge = 0;
    for (int y = 0; y < r.h; ++y)
        for (int x = 0; x < r.w; ++x) {
            // page point (x + 0.5, 100 - (y + 0.5)) -> domain: u = (f - py) / s, v = (px - e) / s, exactly, then rounded
            const long double px = x + 0.5L, py = 100 - (y + 0.5L);
            const double cx = double((f - py) / s), cy = double((px - e) / s);
            if (cx < -1.7195 || cx > 1.0031 || cy < -1.3177 || cy > 1.4049) continue;
            double a = 0, b = 0;
            int n = 0;
            for (int i = 0; i < 2000; ++i)
                if (b * b + a * a < 4) {
                    const double p = a * b * 1.96, q = std::fabs(a * a - b * b);
                    a = q + cx, b = p + cy, ++n;
                }
            const int want = n % 2 ? 255 : 0;
            bad += !near(r.at(x, y), want, want, want, 1);
            edge += n > 20 && n < 2000;
        }
    // A double off by an ulp still moves some edge pixels (about 13 % of them here); float constants or float
    // inputs move about 23 %.
    CHECK(edge > 500);  // enough pixels near the edge for the test to mean something
    CHECK(bad * 100 <= edge * 17);
}

TEST_CASE("render: tiling patterns nested 200 deep") {
    // The innermost cell is green, and all the others paint is the next pattern: cells larger than the page, then
    // cells far smaller than a pixel.
    for (const bool large : {true, false}) {
        std::vector<std::string> objs;
        const int levels = 200;
        for (int k = 0; k < levels; ++k) {
            const bool last = k == levels - 1;
            const std::string side = large || k == 0 ? "100" : ".06", step = large ? "150" : side;
            objs.push_back(streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 " + side + " " + side +
                                     "] /XStep " + step + " /YStep " + step + " /Resources << " +
                                         (last ? std::string() : "/Pattern << /P " + std::to_string(6 + k) + " 0 R >>") + " >>",
                                     (last ? "0 1 0 rg 0 0 " : "/Pattern cs /P scn 0 0 ") + side + " " + side + " re f"));
        }
        const Rendered r = render(onePage("1 0 0 rg 0 0 100 100 re f /Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "", objs));
        CHECK(r.ok && r.pd.dropped == 0 && r.st.dropped == 0);
        for (const int at : {3, 50, 96}) CHECK(near(r.at(at, at), 0, 255, 0));
    }
}

TEST_CASE("render: tiling patterns nested 40 deep") {
    // Each cell is nine tenths the next level's pattern, scaled down tenfold, and one tenth black; the deepest is
    // white. Every level counts: the page's mean is 0.9^40 of white, about 4 / 255.
    std::vector<std::string> objs;
    const int levels = 40;
    for (int k = 0; k < levels; ++k) {
        const bool last = k == levels - 1;
        const std::string m = k == 0 ? "1 0 0 1 0 0" : "0.1 0 0 0.1 0 0";
        objs.push_back(streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 100 100] /XStep 100 "
                                 "/YStep 100 /Matrix [" + m + "] /Resources << " +
                                     (last ? std::string() : "/Pattern << /P " + std::to_string(6 + k) + " 0 R >>") + " >>",
                                 last ? "1 g 0 0 100 100 re f" : "/Pattern cs /P scn 0 0 100 100 re f 0 g 0 0 10 100 re f"));
    }
    Rendered r = render(onePage("/Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "", objs));
    CHECK(r.ok && r.pd.dropped == 0 && r.st.dropped == 0);
    double sum = 0;
    for (uint32_t p : r.px) sum += G(p);
    const double mean = sum / double(r.px.size());
    CHECK(mean < 9 && mean > 1);
    CHECK(near(r.at(5, 50), 0, 0, 0));  // level 0's own black tenth
}

TEST_CASE("render: blend modes inside a pattern act on the page under it") {
    // Over yellow (255, 255, 0): Multiply with cyan is green, Difference with cyan (255, 0, 255).
    const auto cell = [](const std::string& box, const std::string& step, const std::string& mode, const std::string& ops) {
        return streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [" + box + "] /XStep " + step + " /YStep " + step +
                             " /Resources << /ExtGState << /M << /BM /" + mode + " >> >> >>", ops);
    };
    const auto draw = [](const std::string& obj, const std::string& ops) {
        return render(onePage("1 1 0 rg 0 0 100 100 re f /Pattern cs /P scn " + ops, "/Pattern << /P 5 0 R >>", "", {obj}));
    };
    const std::string all = "0 0 100 100 re f";
    // One mode for the whole cell: small cells, and a stroke and a part of the page as well.
    const Rendered a = draw(cell("0 0 2 2", "2", "Difference", "/M gs 0 1 1 rg 0 0 2 2 re f"), all);
    CHECK(a.ok && near(a.at(50, 50), 255, 0, 255) && near(a.at(3, 96), 255, 0, 255));
    const Rendered b = draw(cell("0 0 10 10", "10", "Multiply", "/M gs 0 1 1 rg 0 0 10 10 re f"), "/Pattern CS /P SCN 20 w 50 0 m 50 100 l S");
    CHECK(b.ok && near(b.at(50, 50), 0, 255, 0) && near(b.at(20, 50), 255, 255, 0));
    // Two modes: blue in Normal on the left half of each cell, cyan in Multiply on the right; a hole in the fill.
    const Rendered c = draw(cell("0 0 20 20", "20", "Multiply", "0 0 1 rg 0 0 10 20 re f /M gs 0 1 1 rg 10 0 10 20 re f"),
                            "0 0 100 100 re 40 40 20 20 re f*");
    CHECK(c.ok && c.pd.dropped == 0);
    for (const int y : {5, 30, 90}) CHECK(near(c.at(5, y), 0, 0, 255) && near(c.at(15, y), 0, 255, 0) && near(c.at(85, y), 0, 0, 255));
    CHECK(near(c.at(50, 50), 255, 255, 0));
    // A shading pattern with a mode in its own graphics state; the same shading without it stays Normal.
    const std::string sh = "<< /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0] /Extend [true true] "
                           "/Function << /FunctionType 2 /Domain [0 1] /N 1 /C0 [0 1 1] /C1 [0 1 1] >> >>";
    const Rendered d = render(onePage("1 1 0 rg 0 0 100 100 re f /Pattern cs /P scn 0 0 50 100 re f /Q scn 50 0 50 100 re f",
                                      "/Pattern << /P << /PatternType 2 /Shading 5 0 R /ExtGState << /BM /Multiply >> >> "
                                      "/Q << /PatternType 2 /Shading 5 0 R >> >>", "", {sh}));
    CHECK(d.ok && near(d.at(25, 50), 0, 255, 0) && near(d.at(75, 50), 0, 255, 255));
}

TEST_CASE("render: a tiling pattern magnified far beyond the view") {
    // One cell is red on its left half and blue on its right; at 1e12 times, the page centre sits on the line
    // between them. (PDF numbers have no exponent: the matrix is written out.)
    Rendered r = render(onePage("/Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "",
                                {streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 100 100] "
                                           "/XStep 100 /YStep 100 /Matrix [1000000000000 0 0 1000000000000 -49999999999950 -49999999999950] "
                                           "/Resources << >>",
                                           "1 0 0 rg 0 0 50 100 re f 0 0 1 rg 50 0 50 100 re f")}));
    CHECK(r.ok && r.pd.dropped == 0);
    CHECK(near(r.at(20, 50), 255, 0, 0));
    CHECK(near(r.at(80, 50), 0, 0, 255));
    CHECK(near(r.at(48, 10), 255, 0, 0) && near(r.at(52, 90), 0, 0, 255));
}

TEST_CASE("render: a narrow pattern cell taller than the view repeats across the page") {
    // A cell one unit wide holding a bar, repeated over a fill 24 units wide: as tall as the page (over 512 px
    // from 512 px of page width up) or 20 units tall, the same pixels, at both sizes.
    auto page = [](int h) {
        return onePage("/Pattern cs /P scn 30 10 24 4 re f", "/Pattern << /P 5 0 R >>", "",
                       {streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 1 " +
                                      std::to_string(h) + "] /XStep 1 /YStep " + std::to_string(h) + " /Resources << >>",
                                  "0 0 1 rg 0 10 1 4 re f")});
    };
    for (int width : {300, 1000}) {
        RenderSetup rs;
        rs.width = width;
        const Rendered tall = render(page(100), rs), low = render(page(20), rs);
        CHECK(tall.ok && low.ok && tall.px.size() == low.px.size());
        size_t off = 0, blue = 0;
        for (size_t i = 0; i < tall.px.size() && i < low.px.size(); ++i) {
            off += tall.px[i] != low.px[i];
            blue += near(low.px[i], 0, 0, 255);
        }
        const size_t s = size_t(width / 100);
        CHECK_MSG(blue == 24 * 4 * s * s, std::to_string(width) + " px: " + std::to_string(blue) + " blue");
        CHECK_MSG(off == 0, std::to_string(width) + " px: " + std::to_string(off) + " pixels differ");
    }
}

TEST_CASE("render: an annotation's blend mode works on the page as it lies on its paper") {
    // Yellow with Difference: over the white paper, blue. The page's own content is a group that starts
    // transparent, so the same yellow in it stays yellow (as an annotation over it would see white there).
    const std::string ap = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 40 40] /Resources << /ExtGState << /G 7 0 R >> >>",
                                     "/G gs 1 1 0 rg 0 0 40 40 re f");
    const std::string annot = "<< /Type /Annot /Subtype /Square /Rect [10 10 50 50] /AP << /N 5 0 R >> >>";
    const std::string gs = "<< /Type /ExtGState /BM /Difference >>";
    for (const char* content : {"", "q 1 0 0 1 55 55 cm /X Do Q"}) {
        Rendered r = render(onePage(content, "/XObject << /X 5 0 R >>", "/Annots [6 0 R]", {ap, annot, gs}));
        CHECK(r.ok);
        CHECK(near(r.at(30, 70), 0, 0, 255, 2));  // the annotation (y down)
        if (*content) CHECK(near(r.at(75, 25), 255, 255, 0, 2));  // the page's own Difference: on transparency
    }
}

TEST_CASE("render: a device colour set after a pattern paints stencil masks in that colour") {
    // A red tiling pattern becomes the fill, then rg, g and k each set a device colour (and colour space): the
    // stencil mask drawn next is that colour, not the pattern's. The two strokes check G, RG and K the same way.
    const std::string pat = streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] "
                                      "/XStep 10 /YStep 10 /Resources << >>", "1 0 0 rg 0 0 10 10 re f");
    const std::string mask = streamObj("/Type /XObject /Subtype /Image /Width 8 /Height 1 /ImageMask true "
                                       "/BitsPerComponent 1", std::string("\x00", 1));
    const std::string res = "/Pattern << /P 5 0 R >> /XObject << /Im0 6 0 R >>";
    for (const char* op : {"0 0 1 rg", "0 g", "1 0 0 0 k"}) {
        Rendered r = render(onePage(std::string("/Pattern cs /P scn ") + op + " q 100 0 0 100 0 0 cm /Im0 Do Q", res, "",
                                    {pat, mask}));
        CHECK(r.ok);
        CHECK(R(r.at(50, 50)) < 40);  // blue, black or cyan: no red
    }
    for (const char* op : {"0 0 1 RG", "0 G", "1 0 0 0 K"}) {
        Rendered r = render(onePage(std::string("/Pattern CS /P SCN ") + op + " 20 w 0 50 m 100 50 l S", res, "", {pat, mask}));
        CHECK(r.ok);
        CHECK(R(r.at(50, 50)) < 40);
    }
}

TEST_CASE("render: a tiny pattern cell enlarged by its matrix keeps its shapes' size") {
    // A cell a hundredth of a unit wide, enlarged 3000 times by the pattern matrix: a black square 0.002 to 0.008
    // in each 0.01 cell is 18 px wide from px 6, every 30 px, as the same cell drawn 30 units wide gives.
    auto page = [](const char* bbox, const char* step, const char* matrix, const char* cell) {
        return onePage("1 1 1 rg 0 0 100 100 re f /Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "",
                       {streamObj(std::string("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [") + bbox +
                                      "] /XStep " + step + " /YStep " + step + " /Matrix [" + matrix + "] /Resources << >>",
                                  cell)});
    };
    const Rendered tiny = render(page("0 0 0.01 0.01", "0.01", "3000 0 0 3000 0 0", "0 0 0 rg 0.002 0.002 0.006 0.006 re f"));
    const Rendered unit = render(page("0 0 30 30", "30", "1 0 0 1 0 0", "0 0 0 rg 6 6 18 18 re f"));
    CHECK(tiny.ok);
    CHECK(unit.ok);
    for (int x : {5, 24, 35, 54}) CHECK_MSG(R(tiny.at(x, 85)) == 255, std::to_string(x));
    for (int x : {6, 23, 36, 53}) CHECK_MSG(R(tiny.at(x, 85)) == 0, std::to_string(x));
    CHECK(tiny.px == unit.px);
}

TEST_CASE("render: a rotated tiling pattern gives each pixel the coverage of what it covers") {
    // Cells of 3 px, black on their left half and white on the right, turned 30 degrees: each pixel is compared
    // with the share of it the black halves cover, from 16 x 16 samples of the exact stripes.
    const double cell = 3, c = std::cos(std::numbers::pi / 6), s = std::sin(std::numbers::pi / 6);
    char m[96];
    std::snprintf(m, sizeof m, "%.6f %.6f %.6f %.6f 0 0", c * cell / 10, s * cell / 10, -s * cell / 10, c * cell / 10);
    Rendered r = render(onePage("/Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "",
                                {streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] "
                                           "/XStep 10 /YStep 10 /Matrix [" + std::string(m) + "] /Resources << >>",
                                           "1 g 0 0 10 10 re f 0 g 0 0 5 10 re f")}));
    CHECK(r.ok);
    double err = 0;
    int n = 0;
    for (int j = 10; j < 90; ++j)
        for (int i = 10; i < 90; ++i) {
            int black = 0;
            for (int b = 0; b < 16; ++b)
                for (int a = 0; a < 16; ++a) {
                    const double x = i + (a + 0.5) / 16, y = 100 - (j + (b + 0.5) / 16);  // user space
                    const double u = (c * x + s * y) / cell;                              // in cells
                    black += u - std::floor(u) < 0.5;
                }
            err += std::fabs(G(r.at(i, j)) - 255.0 * (1 - black / 256.0));
            ++n;
        }
    CHECK(err / n < 6);  // a tile at device resolution, filtered at one point per pixel: about 24
}

TEST_CASE("render: pattern cells below two pixels inside a turned pattern") {
    // Cells of 20 px turned 30 degrees, each filled with a pattern of cells of 1.25 px, black on their left half.
    const double c = std::cos(std::numbers::pi / 6), s = std::sin(std::numbers::pi / 6);
    char m[96];
    std::snprintf(m, sizeof m, "%.6f %.6f %.6f %.6f 0 0", c * 2, s * 2, -s * 2, c * 2);
    const std::string page = onePage("/Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "",
                                {streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] "
                                           "/XStep 10 /YStep 10 /Matrix [" + std::string(m) + "] /Resources << /Pattern << /Q 6 0 R >> >>",
                                           "/Pattern cs /Q scn 0 0 10 10 re f"),
                                 streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] "
                                           "/XStep 10 /YStep 10 /Matrix [0.0625 0 0 0.0625 0 0] /Resources << >>",
                                           "1 g 0 0 10 10 re f 0 g 0 0 5 10 re f")});
    Rendered r = render(page);
    CHECK(r.ok);
#if !defined(LEYENDA_PATTERN_MEAN_TONE)
    // Each pixel holds the mean of the cells over its own area: the page drawn 4 times finer, box-reduced.
    RenderSetup fine;
    fine.width = 4 * r.w;
    const Rendered f = render(page, fine);
    CHECK((r.ok && f.ok && f.w == 4 * r.w));
    if (!r.ok || !f.ok || f.w != 4 * r.w) return;
    double diff = 0, area = 0;
    int k = 0;
    for (int j = 20; j < 80; ++j)
        for (int i = 20; i < 80; ++i) {
            double g = 0;
            for (int y = 0; y < 4; ++y)
                for (int x = 0; x < 4; ++x) g += G(f.at(4 * i + x, 4 * j + y)) / 16.0;
            diff += std::fabs(G(r.at(i, j)) - g);
            area += std::fabs(127.5 - g);
            ++k;
        }
    CHECK(area / k > 20);  // the area means vary: the case this checks
    CHECK(diff / k < 6);   // 1.25 px is 7.5 tile px: read at that period, not at a whole number of them
    return;
#endif
    // Painted in their mean colour (LEYENDA_PATTERN_AREA_AVERAGE=OFF): every pixel half gray, without grain.
    double sum = 0, sq = 0;
    int n = 0;
    for (int j = 20; j < 80; ++j)
        for (int i = 20; i < 80; ++i) {
            const double g = G(r.at(i, j));
            sum += g;
            sq += g * g;
            ++n;
        }
    const double mean = sum / n, sd = std::sqrt(std::max(0.0, sq / n - mean * mean));
    CHECK(std::fabs(mean - 127.5) < 4);
    CHECK(sd < 3);
}

TEST_CASE("render: a tiny pattern cell half filled with another tiny pattern shows the part of it that it holds") {
    // Cells far smaller than a pixel. The inner pattern is blue on its left half and green on its right one; the outer
    // cell, as large, fills only its left half with it: red and blue, no green. Then with the inner cell moved by half.
    for (const bool moved : {false, true}) {
        const Rendered r = render(onePage(
            "1 0 0 rg 0 0 100 100 re f /Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "",
            {streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 1 1] /XStep 1 /YStep 1 "
                       "/Resources << /Pattern << /Q 6 0 R >> >> /Matrix [.04 0 0 .04 0 0]", "/Pattern cs /Q scn 0 0 .5 1 re f"),
             streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 1 1] /XStep 1 /YStep 1 /Resources << >>" +
                           std::string(moved ? " /Matrix [1 0 0 1 .5 0]" : ""),
                       "0 0 1 rg 0 0 .5 1 re f 0 1 0 rg .5 0 .5 1 re f")}));
        CHECK(r.ok);
        CHECK(near(r.at(50, 50), 128, moved ? 128 : 0, moved ? 0 : 128, 3) && near(r.at(7, 81), 128, moved ? 128 : 0, moved ? 0 : 128, 3));
    }
}

TEST_CASE("render: a pattern cell smaller than a pixel shows the exact mean of its area, curves included") {
    // Cells of 100 units drawn a hundredth of a pixel wide, so each pixel is their average colour: white, with eight
    // black discs of radius 9 (four Bezier arcs each), a black frame 3 wide along the edges and a block that falls
    // between the pixels of any coarse grid. The discs keep their area however small the cell is drawn to average it.
    std::string cell = "1 g 0 0 100 100 re f 0 g 3 w 1.5 1.5 97 97 re S 25.37 12.61 13 10 re f";
    for (const char* at : {"-20 -36", "0 -36", "20 -36", "40 -36", "-20 -6", "0 -6", "20 -6", "40 -6"})
        cell += std::string(" q 1 0 0 1 ") + at + " cm 44 81 m 44 85.9706 39.9706 90 35 90 c 30.0294 90 26 85.9706 26 81 c "
                "26 76.0294 30.0294 72 35 72 c 39.9706 72 44 76.0294 44 81 c h f Q";
    const Rendered r = render(onePage("/Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "",
        {streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 100 100] /XStep 100 /YStep 100 "
                   "/Resources << >> /Matrix [.01 0 0 .01 0 0]", cell)}));
    CHECK(r.ok);
    // the four arcs enclose pi r^2 to within 0.03 %
    const double black = (1 - 0.94 * 0.94) + (130.0 + 8 * 3.14159265 * 81) / 1e4;
    const double grey = 255.0 * (1 - black);
    for (int k = 0; k < 3; ++k) CHECK(std::abs(int(r.at(50, 50) >> (8 * k) & 0xff) - grey) <= 0.75);
}

TEST_CASE("render: a turned pattern nested in a turned pattern is filtered once") {
    // Cells of 8 units turned 30 degrees, each a red square on stripes from a pattern turned 30 degrees more: drawn at
    // 200 px, the picture stays near the same page drawn 4 times finer and box-reduced (a nested tile filtered on
    // its own, then again with its parent, is blurred twice).
    const std::string page =
        onePage("/Pattern cs /P1 scn 0 0 100 100 re f", "/Pattern << /P1 5 0 R >>", "",
                {streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 8 8] /XStep 8 /YStep 8 "
                           "/Matrix [1.299038 0.75 -0.75 1.299038 0 0] /Resources << /Pattern << /P2 6 0 R >> >>",
                           "/Pattern cs /P2 scn 0 0 8 8 re f 1 0 0 rg 0 0 3 3 re f"),
                 streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 2 2] /XStep 2 /YStep 2 "
                           "/Matrix [0.866 0.5 -0.5 0.866 0 0] /Resources << >>",
                           "0 g 0 0 0.5 2 re f 0.5 g 1 0 1 2 re f")});
    RenderSetup one, fine;
    one.width = 200;
    fine.width = 800;
    const Rendered a = render(page, one), b = render(page, fine);
    CHECK((a.ok && b.ok && a.w == 200 && b.w == 800));
    if (!a.ok || !b.ok || a.w != 200 || b.w != 800) return;
    double diff = 0;
    for (int y = 0; y < a.h; ++y)
        for (int x = 0; x < a.w; ++x)
            for (int c = 0; c < 3; ++c) {
                int sum = 0;
                for (int j = 0; j < 4; ++j)
                    for (int i = 0; i < 4; ++i) sum += int(b.at(4 * x + i, 4 * y + j) >> (8 * c) & 0xff);
                diff += std::abs(int(a.at(x, y) >> (8 * c) & 0xff) - (sum + 8) / 16);
            }
    diff /= 3.0 * a.w * a.h;
    CHECK(diff < 7.4);
}

TEST_CASE("render: a fine turned pattern nested in a turned pattern gives each pixel the mean over its area") {
    // Cells of 10 px turned 30 degrees, filled with a pattern of cells of 1.2 px turned 25 degrees more, a fifth
    // of each black: each pixel is compared with the share of it the black stripes cover, from 32 x 32 samples.
    const double a1 = std::numbers::pi / 6, a2 = 25 * std::numbers::pi / 180, k2 = 0.12;
    const double c1 = std::cos(a1), s1 = std::sin(a1), c2 = std::cos(a2), s2 = std::sin(a2);
    char m1[96], m2[96];
    std::snprintf(m1, sizeof m1, "%.9f %.9f %.9f %.9f 0 0", c1, s1, -s1, c1);
    std::snprintf(m2, sizeof m2, "%.9f %.9f %.9f %.9f 0 0", k2 * c2, k2 * s2, -k2 * s2, k2 * c2);
    for (const bool thin : {true, false}) {
        RenderSetup rs;
        rs.thinFull = thin;
        Rendered r = render(onePage("/Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "",
                                    {streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] "
                                               "/XStep 10 /YStep 10 /Matrix [" + std::string(m1) +
                                                   "] /Resources << /Pattern << /Q 6 0 R >> >>",
                                               "/Pattern cs /Q scn 0 0 10 10 re f"),
                                     streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] "
                                               "/XStep 10 /YStep 10 /Matrix [" + std::string(m2) + "] /Resources << >>",
                                               "1 g 0 0 10 10 re f 0 g 0 0 2 10 re f")}),
                            rs);
        CHECK(r.ok);
        if (!r.ok) return;
        double err = 0;
        int n = 0;
        for (int j = 10; j < 90; ++j)
            for (int i = 10; i < 90; ++i) {
                int black = 0;
                for (int b = 0; b < 32; ++b)
                    for (int a = 0; a < 32; ++a) {
                        const double x = i + (a + 0.5) / 32, y = 100 - (j + (b + 0.5) / 32);  // user space
                        double px = c1 * x + s1 * y, py = -s1 * x + c1 * y;  // in the outer cell (each copy
                        px -= 10 * std::floor(px / 10), py -= 10 * std::floor(py / 10);  // starts the inner one)
                        const double u = (c2 * px + s2 * py) / (10 * k2);                    // in inner cells
                        black += u - std::floor(u) < 0.2;
                    }
                err += std::fabs(G(r.at(i, j)) - 255.0 * (1 - black / 1024.0));
                ++n;
            }
        // The inner tile read at single points of the outer one's px: about 2.6. Filtered over their area: 2.5 with
        // footprints rounded to whole tile px, 1.9 by area with the outer tile's means one tile px apart.
        CHECK_MSG(err / n < 1.6, std::to_string(err / n));
    }
}

TEST_CASE("render: a tiling pattern that draws itself ends") {
    Rendered r = render(onePage("/Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "",
                                {streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] "
                                           "/XStep 10 /YStep 10 /Matrix [0.5 0 0 0.5 0 0] /Resources << /Pattern << /P 5 0 R >> >>",
                                           "/Pattern cs /P scn 0 0 10 10 re f 1 0 0 rg 0 0 5 5 re f")}));
    CHECK(r.ok);
}

TEST_CASE("render: pieces of one fill overlapping inside a pixel are unioned") {
    // 2000 copies of a half-pixel strip: their areas sum to 1000 pixels, their union is half of one.
    std::string same = "0 0 1 rg ", both = "0 0 1 rg ";
    for (int i = 0; i < 2000; ++i) same += "10 0 0.5 100 re ";
    for (int i = 0; i < 1000; ++i)  // a quarter-pixel strip, and one beside it with the opposite winding
        both += "10 0 0.25 100 re 10.25 0 m 10.25 100 l 10.5 100 l 10.5 0 l h ";
    Rendered a = render(onePage(same + "f"));
    Rendered b = render(onePage(both + "f"));
    CHECK(near(a.at(10, 50), 128, 128, 255, 12));
    CHECK(near(b.at(10, 50), 128, 128, 255, 12));  // opposite windings side by side no longer cancel
    CHECK(near(a.at(11, 50), 255, 255, 255));
    CHECK(near(a.at(9, 50), 255, 255, 255));

    // Stacked copies keep the antialiasing of their edges: the top edge covers 30 % of its pixel row.
    std::string stack = "0 0 1 rg ";
    for (int i = 0; i < 3000; ++i) stack += "10 10.3 50 50 re ";
    Rendered c = render(onePage(stack + "f"));
    CHECK(near(c.at(30, 39), 178, 178, 255, 6));
    CHECK(near(c.at(30, 89), 77, 77, 255, 6));
    CHECK(near(c.at(30, 60), 0, 0, 255));
}

TEST_CASE("render: thin strokes packed into a pixel are drawn at their true width") {
    // 2500 parallel lines 0.01 wide, 0.0001 apart, in a quarter-pixel column: a quarter covered, where the
    // thin-line policy would have drawn them a pixel wide.
    std::string lines = "0 0 1 RG 0.01 w ";
    char buf[64];
    for (int i = 0; i < 2500; ++i) {
        const double x = 20.005 + i * 0.0001;
        std::snprintf(buf, sizeof buf, "%.6f 0 m %.6f 100 l ", x, x);
        lines += buf;
    }
    lines += "S";
    Rendered r = render(onePage(lines));
    CHECK(near(r.at(20, 50), 191, 191, 255, 8));
    CHECK(near(r.at(21, 50), 255, 255, 255));
}

TEST_CASE("render: a form reused at a few pixels keeps its structure") {
    // 400 instances, 3 px each, of a form whose left half is blue: drawn from a cached tile, each pixel
    // column still shows full, half and no coverage.
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 10 10]", "0 0 1 rg 0 0 5 10 re f");
    std::string content;
    char buf[96];
    for (int j = 0; j < 20; ++j)
        for (int i = 0; i < 20; ++i) {
            std::snprintf(buf, sizeof buf, "q 0.3 0 0 0.3 %d %d cm /F0 Do Q ", 10 + 3 * i, 10 + 3 * j);
            content += buf;
        }
    Rendered r = render(onePage(content, "/XObject << /F0 5 0 R >>", "", {form}));
    for (int y : {31, 60, 88}) {  // image rows: the instances span y 10..70 on the page
        CHECK(near(r.at(31, y), 0, 0, 255, 16));
        CHECK(near(r.at(32, y), 128, 128, 255, 16));
        CHECK(near(r.at(33, y), 255, 255, 255, 16));
    }
}

TEST_CASE("render: thin fills along a pixel axis") {
    // An area painted with rows of slivers a third of a pixel high, each made of two triangles: solid.
    std::string rows = "0 0 1 rg ";
    char buf[160];
    for (int i = 0; i < 60; ++i) {
        const double y = 20 + i / 3.0, t = y + 1 / 3.0;
        std::snprintf(buf, sizeof buf, "10 %.4f m 60 %.4f l 60 %.4f l f 10 %.4f m 60 %.4f l 10 %.4f l f ", y, y, t, y,
                      t, t);
        rows += buf;
    }
    // a lone thin rectangle keeps the weight of a hairline; a speck keeps its coverage
    rows += "10 70.2 50 0.3 re f 80 30.2 0.3 0.3 re f";
    Rendered r = render(onePage(rows));
    int light = 0;
    for (int y = 61; y < 80; ++y)  // device rows of the painted area (y down)
        for (int x = 15; x < 55; ++x) light += !near(r.at(x, y), 0, 0, 255, 8);
    CHECK_EQ(light, 0);
    CHECK(near(r.at(30, 29), 0, 0, 255, 8));
    CHECK(R(r.at(80, 69)) > 200);
    RenderSetup cover;
    cover.thinFull = false;  // drawn by coverage
    Rendered c = render(onePage(rows), cover);
    CHECK(R(c.at(30, 29)) > 100);
}

// A TrueType program of 'n' glyphs, glyph 'square' a square over the em and the others empty, with the given
// 'cmap' and 'post' tables.
static std::string squareTrueType(int n, int square, const std::string& cmap, const std::string& post, const std::string& name = {}) {
    auto u16 = [](std::string& o, uint32_t v) { o += char(v >> 8); o += char(v & 0xff); };
    auto u32 = [&](std::string& o, uint32_t v) { u16(o, v >> 16); u16(o, v & 0xffff); };
    std::string head, hhea, maxp, hmtx, loca, glyf;
    u32(head, 0x10000); u32(head, 0x10000); u32(head, 0); u32(head, 0x5F0F3CF5); u16(head, 0); u16(head, 1000);
    for (int i = 0; i < 4; ++i) u32(head, 0);   // created, modified
    u16(head, 0); u16(head, 0); u16(head, 1000); u16(head, 1000); u16(head, 0); u16(head, 8); u16(head, 2);
    u16(head, 1); u16(head, 0);                 // long loca, glyph data format
    u32(hhea, 0x10000); u16(hhea, 900); u16(hhea, 0xFF38); u16(hhea, 0); u16(hhea, 1000); u16(hhea, 0); u16(hhea, 0);
    u16(hhea, 1000); u16(hhea, 1); u16(hhea, 0); u16(hhea, 0);
    for (int i = 0; i < 5; ++i) u16(hhea, 0);
    u16(hhea, uint32_t(n));
    u32(maxp, 0x10000); u16(maxp, uint32_t(n)); u16(maxp, 4); u16(maxp, 1); u16(maxp, 0); u16(maxp, 0); u16(maxp, 1);
    for (int i = 0; i < 8; ++i) u16(maxp, 0);
    for (int g = 0; g < n; ++g) { u16(hmtx, 1000); u16(hmtx, 0); }
    std::string sq;  // one contour, the square 0,0 - 1000,900
    u16(sq, 1); u16(sq, 0); u16(sq, 0); u16(sq, 1000); u16(sq, 900); u16(sq, 3); u16(sq, 0);
    for (int i = 0; i < 4; ++i) sq += char(1);  // on curve, 16-bit coordinates
    for (int dx : {0, 1000, 0, -1000}) u16(sq, uint16_t(dx));
    for (int dy : {0, 0, 900, 0}) u16(sq, uint16_t(dy));
    for (int g = 0; g <= n; ++g) {
        u32(loca, uint32_t(glyf.size()));
        if (g == square) glyf += sq;
    }
    std::vector<std::pair<std::string, std::string>> t = {{"cmap", cmap}, {"glyf", glyf}, {"head", head}, {"hhea", hhea},
                                                          {"hmtx", hmtx}, {"loca", loca}, {"maxp", maxp}, {"post", post}};
    if (!name.empty()) t.insert(t.end() - 1, {"name", name});
    std::string out;
    u32(out, 0x10000); u16(out, uint16_t(t.size())); u16(out, 128); u16(out, 3); u16(out, 0);
    const uint32_t off = 12 + 16 * uint32_t(t.size());
    std::string body;
    for (auto& [tag, data] : t) {
        out += tag; u32(out, 0); u32(out, off + uint32_t(body.size())); u32(out, uint32_t(data.size()));
        body += data;
        while (body.size() % 4) body += char(0);
    }
    return out + body;
}

static void be16(std::string& o, uint32_t v) { o += char(v >> 8); o += char(v & 0xff); }
static void be32(std::string& o, uint32_t v) { be16(o, v >> 16); be16(o, v & 0xffff); }

// A format 4 (3,1) cmap subtable body of single-code segments code -> glyph, with the final 0xFFFF segment.
static std::string cmapFormat4(const std::vector<std::pair<uint16_t, uint16_t>>& m) {
    std::string s;
    const uint32_t seg = uint32_t(m.size()) + 1;
    be16(s, 4); be16(s, 16 + 8 * seg); be16(s, 0); be16(s, 2 * seg); be16(s, 2); be16(s, 0); be16(s, 0);
    for (auto& [c, g] : m) be16(s, c);
    be16(s, 0xFFFF); be16(s, 0);
    for (auto& [c, g] : m) be16(s, c);
    be16(s, 0xFFFF);
    for (auto& [c, g] : m) be16(s, uint16_t(g - c));
    be16(s, 1);
    for (uint32_t i = 0; i < seg; ++i) be16(s, 0);
    return s;
}

// A glyph 0 named "space" (empty) and glyph 1 named "percent" (the square), with a (3,1) cmap U+0020 -> 0 and
// U+0025 -> 1: a subset with no .notdef, its space first.
static std::string spaceFirstTrueType() {
    std::string cmap, post;
    be16(cmap, 0); be16(cmap, 1); be16(cmap, 3); be16(cmap, 1); be32(cmap, 12);
    cmap += cmapFormat4({{0x20, 0}, {0x25, 1}});
    be32(post, 0x20000); be32(post, 0); be16(post, 0); be16(post, 0); be32(post, 0);
    for (int i = 0; i < 4; ++i) be32(post, 0);
    be16(post, 2); be16(post, 3); be16(post, 8);  // Macintosh names: space, percent
    return squareTrueType(2, 1, cmap, post);
}

TEST_CASE("fonts: a TrueType subset whose glyph 0 is its space draws the space there, not the next glyph") {
    // Codes 1 and 2 named space and percent. The cmap gives glyph 0 for the space, as "none" would read; taking
    // the code for a glyph index instead would draw glyph 1, the square, for every space.
    const std::string ttf = spaceFirstTrueType();
    const std::string font = "<< /Type /Font /Subtype /TrueType /BaseFont /AAAAAA+Sans /FirstChar 1 /LastChar 2 /Widths [500 1000] "
                             "/Encoding << /Type /Encoding /Differences [1 /space /percent] >> /FontDescriptor 6 0 R >>";
    const std::string desc = "<< /Type /FontDescriptor /FontName /AAAAAA+Sans /Flags 32 /FontBBox [0 0 1000 900] /ItalicAngle 0 "
                             "/Ascent 900 /Descent 0 /CapHeight 900 /StemV 80 /FontFile2 7 0 R >>";
    const std::string fontFile = streamObj("/Length1 " + std::to_string(ttf.size()), ttf);
    auto inkOf = [&](const std::string& text) {
        Rendered r = render(onePage("BT /F1 40 Tf 10 30 Td " + text + " Tj ET", "/Font << /F1 5 0 R >>", "", {font, desc, fontFile}));
        int n = 0;
        for (uint32_t v : r.px) n += R(v) < 128;
        return n;
    };
    CHECK(inkOf("<0202>") > 2000);  // the squares are drawn
    CHECK_EQ(inkOf("<0101>"), 0);   // the spaces are not
}

TEST_CASE("fonts: glyphs far smaller than a pixel add up their ink") {
    // Squares of 1 x 0.9 em, 1/100 unit wide or less, one every 1.4 em in both directions, a run (Tj) to a row:
    // they cover 0.9/1.96 of the six units they fill, at any size. Black on white, each pixel inside is
    // 255 * (1 - 0.9/1.96) grey, though one run alone adds far less than 1/255 of a pixel.
    const std::string ttf = spaceFirstTrueType();
    const std::string font = "<< /Type /Font /Subtype /TrueType /BaseFont /AAAAAA+Sans /FirstChar 1 /LastChar 2 /Widths [500 1000] "
                             "/Encoding << /Type /Encoding /Differences [1 /space /percent] >> /FontDescriptor 6 0 R >>";
    const std::string desc = "<< /Type /FontDescriptor /FontName /AAAAAA+Sans /Flags 32 /FontBBox [0 0 1000 900] /ItalicAngle 0 "
                             "/Ascent 900 /Descent 0 /CapHeight 900 /StemV 80 /FontFile2 7 0 R >>";
    const std::string fontFile = streamObj("/Length1 " + std::to_string(ttf.size()), ttf);
    // 'between': drawn between two rows now and then, out of the way.
    auto page = [&](double size, const std::string& between) {
        const double step = 1.4 * size;
        const int n = int(6 / step);
        char head[800], next[400];  // room for any double in %f
        std::snprintf(head, sizeof head, "BT /F1 %g Tf %.6f Tc 40 40 Td ", size, step - size);
        std::snprintf(next, sizeof next, ") Tj 0 %.6f Td ", step);
        std::string content = head;
        const std::string row(size_t(n), '\x02');
        for (int i = 0; i < n; ++i) {
            content += "(" + row + next;
            if (!between.empty() && i % 97 == 50) content += "ET " + between + " " + head + "0 " + std::to_string(step * (i + 1)) + " Td ";
        }
        content += "ET";
        return onePage(content, "/Font << /F1 5 0 R >>", "", {font, desc, fontFile});
    };
    const double want = 255 * (1 - 0.9 / 1.96);
    for (double size : {0.1, 0.01, 0.005}) {
        const Rendered r = render(page(size, ""));
        CHECK(r.ok);
        for (int y = 55; y < 59; ++y)
            for (int x = 41; x < 45; ++x)
                CHECK_MSG(std::abs(R(r.at(x, y)) - want) <= 4,
                          std::to_string(size) + " at " + std::to_string(x) + "," + std::to_string(y) + ": " +
                              std::to_string(R(r.at(x, y))));
        CHECK(R(r.at(30, 30)) == 255);
    }
    // The same pixels whatever the bands and threads, with a fill between rows that only some bands meet.
    const std::string pdf = page(0.01, "1 0 0 rg 5 5 2 2 re f 0 g");
    RenderSetup one;
    one.threads = 1;
    one.bandH = 4096;
    const Rendered ref = render(pdf, one);
    // where the fill cuts the rows, their two parts blend one over the other: less than their areas' sum
    CHECK(R(ref.at(42, 57)) >= want - 4);
    CHECK(R(ref.at(42, 57)) <= want + 16);
    for (int bandH : {1, 16, 64})
        for (int threads : {1, 4}) {
            RenderSetup rs;
            rs.bandH = bandH;
            rs.threads = threads;
            CHECK_MSG(render(pdf, rs).px == ref.px, std::to_string(bandH) + "/" + std::to_string(threads));
        }
}

TEST_CASE("fonts: tiny glyph runs drawn over one another cover a pixel at most once") {
    // 300 runs of one square of 0.8 x 0.72 pixel on the same spot: their summed areas come to far more than
    // the pixel, which is then the fill colour exactly, not beyond it.
    const std::string ttf = spaceFirstTrueType();
    const std::string font = "<< /Type /Font /Subtype /TrueType /BaseFont /AAAAAA+Sans /FirstChar 1 /LastChar 2 /Widths [500 1000] "
                             "/Encoding << /Type /Encoding /Differences [1 /space /percent] >> /FontDescriptor 6 0 R >>";
    const std::string desc = "<< /Type /FontDescriptor /FontName /AAAAAA+Sans /Flags 32 /FontBBox [0 0 1000 900] /ItalicAngle 0 "
                             "/Ascent 900 /Descent 0 /CapHeight 900 /StemV 80 /FontFile2 7 0 R >>";
    const std::string fontFile = streamObj("/Length1 " + std::to_string(ttf.size()), ttf);
    std::string content = "0 0 1 rg BT /F1 0.8 Tf 40.1 40.1 Td ";
    for (int i = 0; i < 300; ++i) content += "(\x02) Tj 0 0 Td ";  // back to the same spot
    content += "ET";
    for (bool full : {true, false}) {
        RenderSetup rs;
        rs.thinFull = full;
        const Rendered r = render(onePage(content, "/Font << /F1 5 0 R >>", "", {font, desc, fontFile}), rs);
        CHECK(r.ok);
        CHECK_MSG(r.at(40, 59) == 0xffff0000u, std::to_string(r.at(40, 59)));  // opaque blue, as the other tests read it
        CHECK(r.at(42, 59) == 0xffffffffu);
    }
}

TEST_CASE("fonts: Cyrillic and Greek glyph names of the Adobe Glyph List find their glyphs") {
    // A TrueType whose (3,1) cmap maps U+041F (Pe) and U+03B1 (alpha) to the square; the encoding names them
    // afii10033 and alpha. Read by code instead, 0xCF and 0xE1 are in no table: nothing is drawn.
    std::string cmap, post;
    be16(cmap, 0); be16(cmap, 1); be16(cmap, 3); be16(cmap, 1); be32(cmap, 12);
    cmap += cmapFormat4({{0x3B1, 1}, {0x41F, 1}});
    be32(post, 0x30000); be32(post, 0); be16(post, 0); be16(post, 0); be32(post, 0);
    for (int i = 0; i < 4; ++i) be32(post, 0);
    const std::string ttf = squareTrueType(2, 1, cmap, post);
    for (const char* name : {"/afii10033", "/alpha"}) {
        const std::string font = std::string("<< /Type /Font /Subtype /TrueType /BaseFont /AAAAAA+Cyr /FirstChar 207 /LastChar 207 "
                                             "/Widths [1000] /Encoding << /BaseEncoding /WinAnsiEncoding /Differences [207 ") +
                                 name + "] >> /FontDescriptor 6 0 R >>";
        const std::string desc = "<< /Type /FontDescriptor /FontName /AAAAAA+Cyr /Flags 32 /FontBBox [0 0 1000 900] /ItalicAngle 0 "
                                 "/Ascent 900 /Descent 0 /CapHeight 900 /StemV 80 /FontFile2 7 0 R >>";
        Rendered r = render(onePage("BT /F1 40 Tf 10 30 Td <CFCF> Tj ET", "/Font << /F1 5 0 R >>", "",
                                    {font, desc, streamObj("/Length1 " + std::to_string(ttf.size()), ttf)}));
        int n = 0;
        for (uint32_t v : r.px) n += R(v) < 128;
        CHECK(n > 2000);
    }
}

TEST_CASE("fonts: the ligature glyph names ff, ffi and ffl find their glyphs in a TrueType font") {
    // The (3,1) cmap maps U+FB00, U+FB03 and U+FB04 to the square; the encoding names code 0xCF ff, ffi or ffl,
    // which the standard glyph list gives those code points. Without the name, nothing is drawn.
    std::string cmap, post;
    be16(cmap, 0); be16(cmap, 1); be16(cmap, 3); be16(cmap, 1); be32(cmap, 12);
    cmap += cmapFormat4({{0xFB00, 1}, {0xFB03, 1}, {0xFB04, 1}});
    be32(post, 0x30000); be32(post, 0); be16(post, 0); be16(post, 0); be32(post, 0);
    for (int i = 0; i < 4; ++i) be32(post, 0);
    const std::string ttf = squareTrueType(2, 1, cmap, post);
    for (const char* name : {"/ff", "/ffi", "/ffl"}) {
        const std::string font = std::string("<< /Type /Font /Subtype /TrueType /BaseFont /AAAAAA+Lig /FirstChar 207 /LastChar 207 "
                                             "/Widths [1000] /Encoding << /BaseEncoding /WinAnsiEncoding /Differences [207 ") +
                                 name + "] >> /FontDescriptor 6 0 R >>";
        const std::string desc = "<< /Type /FontDescriptor /FontName /AAAAAA+Lig /Flags 32 /FontBBox [0 0 1000 900] /ItalicAngle 0 "
                                 "/Ascent 900 /Descent 0 /CapHeight 900 /StemV 80 /FontFile2 7 0 R >>";
        Rendered r = render(onePage("BT /F1 40 Tf 10 30 Td <CFCF> Tj ET", "/Font << /F1 5 0 R >>", "",
                                    {font, desc, streamObj("/Length1 " + std::to_string(ttf.size()), ttf)}));
        int n = 0;
        for (uint32_t v : r.px) n += R(v) < 128;
        CHECK_MSG(n > 2000, name);
    }
}

TEST_CASE("fonts: a TrueType font flagged symbolic that names an encoding takes its glyphs by name") {
    // Code 0xFC is udieresis in WinAnsi. The (3,1) cmap holds U+00FC (glyph 1, the square); the Mac Roman (1,0)
    // table, read by code, gives 0xFC (its caron) as glyph 2, empty. Flagged symbolic (4) with /WinAnsiEncoding,
    // the font is read by name, as by the mature readers; with no encoding, by code.
    std::string cmap, post;
    be16(cmap, 0); be16(cmap, 2);
    be16(cmap, 1); be16(cmap, 0); be32(cmap, 20);
    std::string mac;  // format 6: codes 0xFC.. -> glyph 2
    be16(mac, 6); be16(mac, 12); be16(mac, 0); be16(mac, 0xFC); be16(mac, 1); be16(mac, 2);
    be16(cmap, 3); be16(cmap, 1); be32(cmap, 20 + uint32_t(mac.size()));
    cmap += mac + cmapFormat4({{0xFC, 1}});
    be32(post, 0x30000); be32(post, 0); be16(post, 0); be16(post, 0); be32(post, 0);
    for (int i = 0; i < 4; ++i) be32(post, 0);
    const std::string ttf = squareTrueType(3, 1, cmap, post);
    auto inkWith = [&](const std::string& enc) {
        const std::string font = "<< /Type /Font /Subtype /TrueType /BaseFont /AAAAAA+Sym /FirstChar 252 /LastChar 252 /Widths [1000] " +
                                 enc + " /FontDescriptor 6 0 R >>";
        const std::string desc = "<< /Type /FontDescriptor /FontName /AAAAAA+Sym /Flags 4 /FontBBox [0 0 1000 900] /ItalicAngle 0 "
                                 "/Ascent 900 /Descent 0 /CapHeight 900 /StemV 80 /FontFile2 7 0 R >>";
        Rendered r = render(onePage("BT /F1 40 Tf 10 30 Td <FCFC> Tj ET", "/Font << /F1 5 0 R >>", "",
                                    {font, desc, streamObj("/Length1 " + std::to_string(ttf.size()), ttf)}));
        int n = 0;
        for (uint32_t v : r.px) n += R(v) < 128;
        return n;
    };
    CHECK(inkWith("/Encoding /WinAnsiEncoding") > 2000);
    CHECK_EQ(inkWith(""), 0);
}

TEST_CASE("fonts: those no page holds are dropped, those held are kept") {
    std::string ttf;
    {
        std::ifstream f(std::string(LEYENDA_TEST_FONT_DIR) + "/LiberationSans-Regular.ttf", std::ios::binary);
        CHECK(f.good());
        if (!f) return;
        ttf.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    // n pages, each with its own font dictionary embedding the same program.
    const int n = 120;
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    std::string kids;
    for (int i = 0; i < n; ++i) kids += std::to_string(5 + 3 * i) + " 0 R ";
    b.add("<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(n) + " >>");
    b.add(streamObj("/Length1 " + std::to_string(ttf.size()), ttf));
    b.add("<< /Type /FontDescriptor /FontName /Sans /Flags 32 /FontBBox [0 -200 1000 900] /ItalicAngle 0 "
          "/Ascent 900 /Descent -200 /CapHeight 700 /StemV 80 /FontFile2 3 0 R >>");
    for (int i = 0; i < n; ++i) {
        const int page = 5 + 3 * i;
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents " + std::to_string(page + 1) +
              " 0 R /Resources << /Font << /F1 " + std::to_string(page + 2) + " 0 R >> >> >>");
        b.add(streamObj("", "BT /F1 40 Tf 10 30 Td (H) Tj ET"));
        b.add("<< /Type /Font /Subtype /TrueType /BaseFont /Sans /FirstChar 32 /LastChar 126 "
              "/Encoding /WinAnsiEncoding /FontDescriptor 4 0 R >>");
    }
    std::string err;
    auto doc = Document::open(std::make_unique<OwnedBytes>(b.build()), err, "");
    CHECK(doc && doc->pageCount() == n);
    if (!doc || doc->pageCount() != n) return;
    FontStore fonts(LEYENDA_TEST_FONT_DIR);
    InterpOptions io;
    io.fonts = &fonts;
    auto load = [&](int i, PageDL& pd) { interpretPage(*doc, doc->page(i), pd, io); };
    PageDL first;
    load(0, first);
    CHECK(first.fonts.size() == 1 && first.fonts[0] && first.fonts[0]->valid());
    for (int i = 1; i < n; ++i) {
        PageDL pd;
        load(i, pd);
    }
    const size_t kept = fonts.fontCount();
    CHECK(kept < size_t(n) / 2);  // the rest were dropped as pages were read
    CHECK(kept >= 2);
    fonts.trim(0);
    CHECK(fonts.fontCount() == 1);  // the first page still holds its font
    CHECK(first.fonts[0]->valid());
    Viewport vp = fitViewport(first, 0, 100, 0);
    std::vector<uint32_t> px(size_t(vp.w) * vp.h, 0xffffffffu);
    RasterOptions ro;
    rasterize(first, vp, px.data(), ro, nullptr);
    int dark = 0;
    for (uint32_t p : px) dark += (p & 0xff) < 128;
    CHECK(dark > 50);  // the H is drawn
    first = PageDL{};
    fonts.trim(0);
    CHECK(fonts.fontCount() == 0);
}

TEST_CASE("render: clips added without q are removed together, and the clip below stays whole") {
    // Clip paths: an octagon around (cx, cy), radius rr.
    auto octagon = [](double cx, double cy, double rr) {
        std::string p;
        for (int k = 0; k < 8; ++k) {
            const double a = k * 3.14159265358979 / 4;
            p += std::to_string(cx + rr * std::cos(a)) + " " + std::to_string(cy + rr * std::sin(a)) + (k ? " l " : " m ");
        }
        return p + "h ";
    };
    // The same clips, one after the other at one level, or each in its own q: the page must be the same.
    std::string chained = octagon(50, 50, 48) + "W n q ", nested = octagon(50, 50, 48) + "W n q ", closes;
    for (int k = 0; k < 60; ++k) {
        const std::string clip = k % 5 == 4 ? std::to_string(10 + k % 7) + " 12 70 75 re W n "
                                            : octagon(50 + 8 * std::cos(k * 0.7), 50 + 8 * std::sin(k * 0.7), 44 - k * 0.5) + "W n ";
        const std::string fill = std::to_string((k * 37 % 100) / 100.0) + " " + std::to_string((k * 61 % 100) / 100.0) +
                                 " 0.5 rg 0 0 100 100 re f ";
        chained += clip + fill;
        nested += "q " + clip + fill;
        closes += "Q ";
    }
    chained += "Q 0 0 1 rg 0 0 100 100 re f";        // back to the first clip only
    nested += closes + "Q 0 0 1 rg 0 0 100 100 re f";
    RenderSetup rs;
    rs.width = 200;
    Rendered a = render(onePage(chained), rs), b = render(onePage(nested), rs);
    CHECK(a.ok && b.ok);
    CHECK(a.px == b.px);
    CHECK(near(a.at(100, 100), 0, 0, 255));  // the last fill, under the first clip
    CHECK(near(a.at(2, 2), 255, 255, 255));  // outside it
    rs.zoom = 3;  // part of the page, through the page index or not
    Rendered c = render(onePage(chained), rs);
    rs.index = false;
    Rendered d = render(onePage(chained), rs);
    CHECK(c.px == d.px);
}

namespace {

// A 16 x 16 grey JPEG, dark on the left and light on the right; its scan header is at kGradSos.
const std::string kGradJpeg(
    "\xff\xd8\xff\xe0\x00\x10\x4a\x46\x49\x46\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00\xff\xdb\x00\x43\x00\x03\x02\x02\x03\x02\x02\x03"
    "\x03\x03\x03\x04\x03\x03\x04\x05\x08\x05\x05\x04\x04\x05\x0a\x07\x07\x06\x08\x0c\x0a\x0c\x0c\x0b\x0a\x0b\x0b\x0d\x0e\x12\x10\x0d"
    "\x0e\x11\x0e\x0b\x0b\x10\x16\x10\x11\x13\x14\x15\x15\x15\x0c\x0f\x17\x18\x16\x14\x18\x12\x14\x15\x14\xff\xc0\x00\x0b\x08\x00\x10"
    "\x00\x10\x01\x01\x11\x00\xff\xc4\x00\x1f\x00\x00\x01\x05\x01\x01\x01\x01\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x01\x02\x03\x04"
    "\x05\x06\x07\x08\x09\x0a\x0b\xff\xc4\x00\xb5\x10\x00\x02\x01\x03\x03\x02\x04\x03\x05\x05\x04\x04\x00\x00\x01\x7d\x01\x02\x03\x00"
    "\x04\x11\x05\x12\x21\x31\x41\x06\x13\x51\x61\x07\x22\x71\x14\x32\x81\x91\xa1\x08\x23\x42\xb1\xc1\x15\x52\xd1\xf0\x24\x33\x62\x72"
    "\x82\x09\x0a\x16\x17\x18\x19\x1a\x25\x26\x27\x28\x29\x2a\x34\x35\x36\x37\x38\x39\x3a\x43\x44\x45\x46\x47\x48\x49\x4a\x53\x54\x55"
    "\x56\x57\x58\x59\x5a\x63\x64\x65\x66\x67\x68\x69\x6a\x73\x74\x75\x76\x77\x78\x79\x7a\x83\x84\x85\x86\x87\x88\x89\x8a\x92\x93\x94"
    "\x95\x96\x97\x98\x99\x9a\xa2\xa3\xa4\xa5\xa6\xa7\xa8\xa9\xaa\xb2\xb3\xb4\xb5\xb6\xb7\xb8\xb9\xba\xc2\xc3\xc4\xc5\xc6\xc7\xc8\xc9"
    "\xca\xd2\xd3\xd4\xd5\xd6\xd7\xd8\xd9\xda\xe1\xe2\xe3\xe4\xe5\xe6\xe7\xe8\xe9\xea\xf1\xf2\xf3\xf4\xf5\xf6\xf7\xf8\xf9\xfa\xff\xda"
    "\x00\x08\x01\x01\x00\x00\x3f\x00\xf8\xff\x00\xf6\x6d\xff\x00\x97\x5f\xc2\xbf\x55\x7f\x66\xdf\xf9\x75\xfc\x2b\xf2\xab\xf6\x6d\xff"
    "\x00\x97\x5f\xc2\xbf\x55\x7f\x66\xdf\xf9\x75\xfc\x2b\xff\xd9",
    367);
constexpr size_t kGradSos = 318;

std::string fileBytes(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

// A JPEG drawn over the middle of the page: its left column dark, its right light.
void checkGradient(const Rendered& r) {
    CHECK(r.ok);
    CHECK(R(r.at(30, 50)) < 90);
    CHECK(R(r.at(70, 50)) > 160);
}

}  // namespace

TEST_CASE("render: a subset TrueType font whose only Unicode cmap is on the Unicode platform") {
    const std::string ttf = fileBytes(std::string(LEYENDA_TEST_FONT_DIR) + "/LiberationSans-Regular.ttf");
    CHECK(ttf.size() > 1000);
    if (ttf.size() <= 1000) return;
    auto u16 = [&](const std::string& b, size_t o) { return size_t(uint8_t(b[o])) << 8 | uint8_t(b[o + 1]); };
    auto u32 = [&](const std::string& b, size_t o) { return u16(b, o) << 16 | u16(b, o + 2); };
    // The same program with its (3,1) table moved to (0,3), the Macintosh tables to another platform and no
    // glyph names: only the Unicode platform's table maps characters to glyphs.
    std::string uni = ttf;
    const size_t tables = u16(ttf, 4);
    size_t moved = 0;
    for (size_t i = 0; i < tables; ++i) {
        const size_t rec = 12 + 16 * i, off = u32(ttf, rec + 8);
        if (ttf.compare(rec, 4, "cmap") == 0) {
            const size_t n = u16(ttf, off + 2);
            for (size_t k = 0; k < n; ++k) {
                const size_t e = off + 4 + 8 * k;
                const size_t plat = u16(ttf, e), enc = u16(ttf, e + 2);
                if (plat == 3 && enc == 1) { uni[e + 1] = 0; uni[e + 3] = 3; ++moved; }
                else if (plat == 1 || plat == 3) uni[e + 1] = 2;
            }
        } else if (ttf.compare(rec, 4, "post") == 0) {
            uni[off] = 0; uni[off + 1] = 3; uni[off + 2] = 0; uni[off + 3] = 0;  // version 3: no names
        }
    }
    CHECK(moved == 1);
    auto page = [](const std::string& program) {
        return onePage("BT /F1 40 Tf 5 30 Td (Hag) Tj ET", "/Font << /F1 5 0 R >>", "",
                       {"<< /Type /Font /Subtype /TrueType /BaseFont /ABCDEF+Sans /FirstChar 32 /LastChar 126 "
                        "/Encoding /WinAnsiEncoding /FontDescriptor 6 0 R >>",
                        "<< /Type /FontDescriptor /FontName /ABCDEF+Sans /Flags 32 /FontBBox [0 -200 1000 900] "
                        "/ItalicAngle 0 /Ascent 900 /Descent -200 /CapHeight 700 /StemV 80 /FontFile2 7 0 R >>",
                        streamObj("/Length1 " + std::to_string(program.size()), program)});
    };
    Rendered a = render(page(ttf)), b = render(page(uni));
    CHECK(a.ok && b.ok);
    size_t ink = 0;
    for (uint32_t p : a.px) ink += R(p) < 128;
    CHECK(ink > 100);
    CHECK(a.px == b.px);
}

TEST_CASE("render: JPEG images after stray bytes, or slightly off the standard") {
    // Inline: "ID" followed by CR LF, so that one stray byte comes before the JPEG's start.
    checkGradient(render(onePage("q 50 0 0 50 25 25 cm BI /W 16 /H 16 /CS /G /BPC 8 /F [/DCT] /I true ID\r\n" +
                                 kGradJpeg + "\r\nEI Q")));
    // A sequential scan whose header says a spectral end of 0: decoders warn and decode it as usual.
    std::string odd = kGradJpeg;
    CHECK(uint8_t(odd[kGradSos + 1]) == 0xDA);
    odd[kGradSos + 8] = 0;  // Se
    checkGradient(render(onePage("q 50 0 0 50 25 25 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
                                 {streamObj("/Type /XObject /Subtype /Image /Width 16 /Height 16 /ColorSpace "
                                            "/DeviceGray /BitsPerComponent 8 /Filter /DCTDecode", odd)})));
}

namespace {

// A baseline JPEG of w x h pixels, nc samples each (all equal to `sample`), stored in colour space `stored`
// (from `given`); quality 100. JPEG markers as libjpeg writes them for that space.
std::string jpegOf(int w, int h, int nc, const std::vector<uint8_t>& sample, J_COLOR_SPACE given, J_COLOR_SPACE stored) {
    jpeg_compress_struct ci;
    jpeg_error_mgr je;
    ci.err = jpeg_std_error(&je);
    jpeg_create_compress(&ci);
    unsigned char* mem = nullptr;
    unsigned long size = 0;
    jpeg_mem_dest(&ci, &mem, &size);
    ci.image_width = JDIMENSION(w);
    ci.image_height = JDIMENSION(h);
    ci.input_components = nc;
    ci.in_color_space = given;
    jpeg_set_defaults(&ci);
    jpeg_set_colorspace(&ci, stored);
    jpeg_set_quality(&ci, 100, TRUE);
    jpeg_start_compress(&ci, TRUE);
    std::vector<uint8_t> row(size_t(w) * size_t(nc));
    for (size_t i = 0; i < row.size(); ++i) row[i] = sample[i % size_t(nc)];
    while (ci.next_scanline < ci.image_height) {
        JSAMPROW r = row.data();
        jpeg_write_scanlines(&ci, &r, 1);
    }
    jpeg_finish_compress(&ci);
    std::string out(reinterpret_cast<const char*>(mem), size);
    jpeg_destroy_compress(&ci);
    free(mem);
    return out;
}

Rendered drawJpeg(const std::string& jpeg, const std::string& dict) {
    return render(onePage("q 50 0 0 50 25 25 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
                          {streamObj("/Type /XObject /Subtype /Image /BitsPerComponent 8 /Filter /DCTDecode " + dict,
                                     jpeg)}));
}

}  // namespace

TEST_CASE("render: a large JPEG with restart markers draws as its whole decode") {
    // Large enough to be decoded in pieces; textured, so that every piece and seam matters. Each case is drawn at
    // one image pixel per device pixel, against the same samples decoded at once and given uncompressed, and at
    // half that (a scaled decode), where one thread, which decodes the image whole, and several, which cut it
    // into pieces taken in turn, must agree.
    struct Case { int nc, h, samp, restartRows; };
    for (const Case& c : {Case{3, 1536, 2, 1}, Case{3, 1531, 1, 1}, Case{1, 1536, 1, 2}, Case{3, 1530, 2, 3},
                          Case{4, 1536, 1, 1}}) {
        const int w = 1536, h = c.h;
        jpeg_compress_struct ci;
        jpeg_error_mgr je;
        ci.err = jpeg_std_error(&je);
        jpeg_create_compress(&ci);
        unsigned char* mem = nullptr;
        unsigned long size = 0;
        jpeg_mem_dest(&ci, &mem, &size);
        ci.image_width = JDIMENSION(w);
        ci.image_height = JDIMENSION(h);
        ci.input_components = c.nc;
        ci.in_color_space = c.nc == 4 ? JCS_CMYK : c.nc == 3 ? JCS_RGB : JCS_GRAYSCALE;
        jpeg_set_defaults(&ci);
        jpeg_set_quality(&ci, 85, TRUE);
        if (c.nc == 3) ci.comp_info[0].h_samp_factor = ci.comp_info[0].v_samp_factor = c.samp;
        ci.restart_in_rows = c.restartRows;
        jpeg_start_compress(&ci, TRUE);
        std::vector<uint8_t> row(size_t(w) * size_t(c.nc));
        while (ci.next_scanline < ci.image_height) {
            const int y = int(ci.next_scanline);
            for (int x = 0; x < w; ++x)
                for (int k = 0; k < c.nc; ++k)
                    row[size_t(x * c.nc + k)] = uint8_t((x * (k + 3) + y * (5 - k) + ((x * y) >> (6 + k))) & 0xff);
            JSAMPROW r = row.data();
            jpeg_write_scanlines(&ci, &r, 1);
        }
        jpeg_finish_compress(&ci);
        const std::string jpeg(reinterpret_cast<const char*>(mem), size);
        jpeg_destroy_compress(&ci);
        free(mem);
        CHECK(jpeg.find("\xff\xdd") != std::string::npos);  // a restart interval
        tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
        std::string samples(size_t(w) * size_t(h) * size_t(c.nc), '\0');
        const bool decoded = tj && tj3Decompress8(tj, reinterpret_cast<const uint8_t*>(jpeg.data()), jpeg.size(),
                                                  reinterpret_cast<uint8_t*>(samples.data()), 0,
                                                  c.nc == 4 ? TJPF_CMYK : c.nc == 3 ? TJPF_RGB : TJPF_GRAY) == 0;
        if (tj) tj3Destroy(tj);
        CHECK(decoded);
        if (!decoded) continue;
        const std::string dict = "/Type /XObject /Subtype /Image /Width " + std::to_string(w) + " /Height " +
                                 std::to_string(h) + " /ColorSpace " +
                                 (c.nc == 4 ? "/DeviceCMYK" : c.nc == 3 ? "/DeviceRGB" : "/DeviceGray") + " /BitsPerComponent 8";
        auto draw = [&](const std::string& image, int width, int threads) {
            const leyenda::ThreadLimit limit(threads);  // the decode's threads as well as the bands'
            RenderSetup rs;
            rs.width = width;
            rs.threads = threads;
            return render(onePage("q 100 0 0 100 0 0 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "", {image}), rs);
        };
        const std::string dct = streamObj(dict + " /Filter /DCTDecode", jpeg);
        const Rendered b = draw(streamObj(dict, samples), w, 4);
        CHECK(b.ok);
        for (int threads : {1, 3, 8}) {
            const Rendered a = draw(dct, w, threads);
            CHECK(a.ok);
            CHECK(a.w == w);
            CHECK(a.px == b.px);
        }
        const Rendered half = draw(dct, w / 2, 1);
        CHECK(half.ok);
        for (int threads : {3, 8}) CHECK(draw(dct, w / 2, threads).px == half.px);
    }
}

TEST_CASE("render: a colour image under a finer soft mask scales up the same on any number of threads") {
    // The colour scaled up to the mask's grid is worked out in bands of rows when large: one thread, which does it
    // at once, and several must give the same pixels. Textured, so that every row and seam matters.
    const int cw = 256, mw = 1024;
    std::string colour(size_t(cw) * cw * 3, '\0'), mask(size_t(mw) * mw, '\0');
    for (int y = 0; y < cw; ++y)
        for (int x = 0; x < cw; ++x)
            for (int k = 0; k < 3; ++k) colour[size_t((y * cw + x) * 3 + k)] = char((x * (k + 3) + y * (5 - k) + ((x * y) >> (4 + k))) & 0xff);
    for (int y = 0; y < mw; ++y)
        for (int x = 0; x < mw; ++x) mask[size_t(y * mw + x)] = char(((x ^ y) * 7 + (x * y >> 9)) & 0xff);
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 256 /Height 256 /ColorSpace /DeviceRGB "
                                      "/BitsPerComponent 8 /SMask 6 0 R", colour);
    const std::string sm = streamObj("/Type /XObject /Subtype /Image /Width 1024 /Height 1024 /ColorSpace /DeviceGray "
                                     "/BitsPerComponent 8", mask);
    auto draw = [&](int threads) {
        const leyenda::ThreadLimit limit(threads);
        RenderSetup rs;
        rs.width = mw;
        rs.threads = threads;
        return render(onePage("q 100 0 0 100 0 0 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "", {img, sm}), rs);
    };
    const Rendered one = draw(1), eight = draw(8);
    CHECK(one.ok && eight.ok);
    CHECK(one.w == mw);
    CHECK(one.px == eight.px);
}

TEST_CASE("render: a fill in any blend mode over nothing in an isolated group draws the source colour") {
    // With nothing below (a clear pixel) every blend mode gives the source colour (11.3.6): the same pixel for each
    // of them, at the value the full blend arithmetic gives.
    static const char* const modes[] = {"Multiply", "Screen", "Overlay", "Darken", "Lighten", "ColorDodge", "ColorBurn", "HardLight",
                                        "SoftLight", "Difference", "Exclusion", "Hue", "Saturation", "Color", "Luminosity"};
    const struct { const char* ca; uint32_t px; } cases[] = {{"0.5", 0xfff28fe4u}, {"0.3", 0xfff7bbefu}};
    for (const auto& [ca, px] : cases) {
        std::vector<uint32_t> at;
        for (const char* m : modes) {
            const std::string form = streamObj(std::string("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /I true >> "
                                                           "/Resources << /ExtGState << /B << /BM /") + m + " /ca " + ca + " >> >> >>",
                                               "/B gs 0.7883 0.1216 0.898 rg 0 0 100 100 re f");
            RenderSetup rs;
            rs.width = 100;
            const Rendered r = render(onePage("/Fm1 Do", "/XObject << /Fm1 5 0 R >>", "", {form}), rs);
            CHECK(r.ok);
            at.push_back(r.at(50, 50));
        }
        for (uint32_t p : at) CHECK(p == px);
    }
}

TEST_CASE("render: bands drawn beside a large image's decode give the same page on any number of threads") {
    // A large image is decoded on a thread of its own while the bands that do not draw it go on: the page must not
    // depend on which gets there first, and a decode that fails or is refused must not leave a band waiting.
    const int w = 1024, h = 768;  // over the size that gets a thread of its own
    std::string px(size_t(w) * h * 3, '\0');
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int k = 0; k < 3; ++k) px[size_t((y * w + x) * 3 + k)] = char((x * (k + 1) + y * (3 - k) + ((x ^ y) >> k)) & 0xff);
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 1 1] /Resources << /XObject << /Im1 6 0 R >> >>",
                                       "/Im1 Do");
    const std::string good = streamObj("/Type /XObject /Subtype /Image /Width 1024 /Height 768 /ColorSpace /DeviceRGB "
                                       "/BitsPerComponent 8", px);
    const std::string broken = streamObj("/Type /XObject /Subtype /Image /Width 1024 /Height 768 /ColorSpace /DeviceRGB "
                                         "/BitsPerComponent 8 /Filter /FlateDecode", std::string(4096, '\x5a'));
    const std::string refused = streamObj("/Type /XObject /Subtype /Image /Width 90000 /Height 90000 /ColorSpace /DeviceRGB "
                                          "/BitsPerComponent 8", px);
    // The image in a form over the top half, stripes over the whole page: every band has work of its own.
    std::string content = "q 100 0 0 50 0 50 cm /Fm1 Do Q";
    for (int i = 0; i < 20; ++i)
        content += " " + std::to_string(0.05 * i) + " " + std::to_string(1 - 0.05 * i) + " 0.5 rg 0 " + std::to_string(5 * i) +
                   " 100 2.5 re f";
    for (const std::string* image : {&good, &broken, &refused}) {
        auto draw = [&](int threads) {
            const leyenda::ThreadLimit limit(threads);
            RenderSetup rs;
            rs.width = 1000;
            rs.threads = threads;
            return render(onePage(content, "/XObject << /Fm1 5 0 R >>", "", {form, *image}), rs);
        };
        const Rendered one = draw(1), three = draw(3), eight = draw(8);
        CHECK(one.ok);
        CHECK(one.w == 1000);
        CHECK(one.px == three.px);
        CHECK(one.px == eight.px);
    }
}

TEST_CASE("render: JPEG images whose frame height is unknown or larger than the image's") {
    std::string j = jpegOf(16, 16, 1, {60}, JCS_GRAYSCALE, JCS_GRAYSCALE);
    size_t sof = j.find("\xff\xc0");
    CHECK(sof != std::string::npos);
    if (sof == std::string::npos) return;
    CHECK((uint8_t(j[sof + 5]) == 0 && uint8_t(j[sof + 6]) == 16));
    for (int tall : {0xFFFF, 40}) {
        std::string t = j;
        t[sof + 5] = char(tall >> 8), t[sof + 6] = char(tall & 0xFF);
        Rendered r = drawJpeg(t, "/Width 16 /Height 16 /ColorSpace /DeviceGray");
        CHECK(r.ok);
        CHECK(near(r.at(50, 30), 60, 60, 60));
        CHECK(near(r.at(50, 70), 60, 60, 60));
    }
}

TEST_CASE("render: JPEG images by their /ColorTransform") {
    const std::string ycc = jpegOf(16, 16, 3, {200, 30, 30}, JCS_RGB, JCS_YCbCr);  // JFIF: YCbCr
    const std::string rgb = jpegOf(16, 16, 3, {200, 30, 30}, JCS_RGB, JCS_RGB);    // Adobe marker: no transform
    const std::string rgbSpace = "/Width 16 /Height 16 /ColorSpace /DeviceRGB";
    CHECK(near(drawJpeg(ycc, rgbSpace).at(50, 50), 200, 30, 30));
    CHECK(near(drawJpeg(rgb, rgbSpace).at(50, 50), 200, 30, 30));
    CHECK(near(drawJpeg(ycc, rgbSpace + " /DecodeParms << /ColorTransform 1 >>").at(50, 50), 200, 30, 30));
    // 0: the samples are the colour as stored: the YCbCr values of (200, 30, 30)
    CHECK(near(drawJpeg(ycc, rgbSpace + " /DecodeParms << /ColorTransform 0 >>").at(50, 50), 81, 99, 213));
    // Adobe's marker, when there, says the transform: /ColorTransform is not read.
    CHECK(near(drawJpeg(rgb, rgbSpace + " /DecodeParms << /ColorTransform 1 >>").at(50, 50), 200, 30, 30));
    CHECK(near(drawJpeg(rgb, rgbSpace + " /DecodeParms [<< /ColorTransform 0 >>]").at(50, 50), 200, 30, 30));
    const std::string ycck = jpegOf(16, 16, 4, {20, 200, 40, 10}, JCS_CMYK, JCS_YCCK);  // Adobe marker: YCCK
    const std::string cmykSpace = "/Width 16 /Height 16 /ColorSpace /DeviceCMYK";
    const uint32_t cmyk = drawJpeg(ycck, cmykSpace).at(50, 50);
    CHECK(drawJpeg(ycck, cmykSpace + " /DecodeParms << /ColorTransform 0 >>").at(50, 50) == cmyk);
    CHECK(drawJpeg(ycck, cmykSpace + " /DecodeParms << /ColorTransform 1 >>").at(50, 50) == cmyk);
    const std::string plainCmyk = jpegOf(16, 16, 4, {20, 200, 40, 10}, JCS_CMYK, JCS_CMYK);  // Adobe marker: none
    CHECK(drawJpeg(plainCmyk, cmykSpace + " /DecodeParms << /ColorTransform 1 >>").at(50, 50) ==
          drawJpeg(plainCmyk, cmykSpace).at(50, 50));
}

TEST_CASE("render: a colour-key /Mask applies to JPEG samples, and a soft mask overrides it") {
    const std::string red = jpegOf(16, 16, 3, {200, 30, 30}, JCS_RGB, JCS_RGB);
    const std::string rgb = "/Width 16 /Height 16 /ColorSpace /DeviceRGB";
    CHECK(near(drawJpeg(red, rgb + " /Mask [190 210 20 40 20 40]").at(50, 50), 255, 255, 255));  // keyed out
    CHECK(near(drawJpeg(red, rgb + " /Mask [0 100 0 255 0 255]").at(50, 50), 200, 30, 30));      // red is outside the key
    const std::string gray = jpegOf(16, 16, 1, {60}, JCS_GRAYSCALE, JCS_GRAYSCALE);
    CHECK(near(drawJpeg(gray, "/Width 16 /Height 16 /ColorSpace /DeviceGray /Mask [50 70]").at(50, 50), 255, 255, 255));
    // An opaque /SMask overrides the key, on a JPEG and on samples given as they are.
    const std::string smask = streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceGray "
                                        "/BitsPerComponent 8", std::string(1, '\xff'));
    Rendered j = render(onePage("q 50 0 0 50 25 25 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
                                {streamObj("/Type /XObject /Subtype /Image /BitsPerComponent 8 /Filter /DCTDecode " + rgb +
                                               " /Mask [190 210 20 40 20 40] /SMask 6 0 R", red),
                                 smask}));
    CHECK(near(j.at(50, 50), 200, 30, 30));
    Rendered raw = render(onePage("q 50 0 0 50 25 25 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
                                  {streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceRGB "
                                             "/BitsPerComponent 8 /Mask [200 200 30 30 30 30] /SMask 6 0 R",
                                             std::string("\xc8\x1e\x1e", 3)),
                                   smask}));
    CHECK(near(raw.at(50, 50), 200, 30, 30));
}

TEST_CASE("render: Indexed and two-colourant JPEG images") {
    // Indexed: each sample is an index into the palette.
    const std::string idx = jpegOf(16, 16, 1, {1}, JCS_GRAYSCALE, JCS_GRAYSCALE);
    CHECK(near(drawJpeg(idx, "/Width 16 /Height 16 /ColorSpace [/Indexed /DeviceRGB 2 <FFFFFF FF0000 0000FF>]")
                   .at(50, 50), 255, 0, 0, 0));
    CHECK(near(drawJpeg(idx, "/Width 16 /Height 16 /ColorSpace [/Indexed /DeviceRGB 2 <FFFFFF FF0000 0000FF>] "
                             "/Decode [0 255]").at(50, 50), 255, 0, 0, 0));
    // Two colourants into DeviceRGB: (a, b) -> (1 - b, 1 - a, 1 - a).
    const std::string fn = "{ exch 1 exch sub dup 3 -1 roll 1 exch sub 3 1 roll }";
    const std::string space = "/Width 16 /Height 16 /ColorSpace [/DeviceN [/A /B] /DeviceRGB 6 0 R]";
    for (int a : {0, 1}) {
        const std::string two = jpegOf(16, 16, 2, {uint8_t(255 * a), uint8_t(255 * (1 - a))}, JCS_UNKNOWN, JCS_UNKNOWN);
        Rendered r = render(onePage("q 50 0 0 50 25 25 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
                                    {streamObj("/Type /XObject /Subtype /Image /BitsPerComponent 8 /Filter "
                                               "/DCTDecode " + space, two),
                                     streamObj("/FunctionType 4 /Domain [0 1 0 1] /Range [0 1 0 1 0 1]", fn)}));
        CHECK(r.ok);
        if (a) CHECK(near(r.at(50, 50), 255, 0, 0));
        else CHECK(near(r.at(50, 50), 0, 255, 255));
    }
}

TEST_CASE("render: four-component JPEG images whose samples are all at full value") {
    // Every sample 255: plain CMYK is full ink (dark); four colourants into DeviceRGB take the function's colour.
    // Repeated colours are converted once, and the very first pixel is no exception.
    const std::string full = jpegOf(16, 16, 4, {255, 255, 255, 255}, JCS_CMYK, JCS_CMYK);
    const uint32_t ink = drawJpeg(full, "/Width 16 /Height 16 /ColorSpace /DeviceCMYK").at(50, 50);
    CHECK((ink >> 24 == 255 && R(ink) < 60 && G(ink) < 60 && B(ink) < 60));
    Rendered r = render(onePage("q 50 0 0 50 25 25 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
                                {streamObj("/Type /XObject /Subtype /Image /BitsPerComponent 8 /Filter /DCTDecode "
                                           "/Width 16 /Height 16 /ColorSpace [/DeviceN [/A /B /C /D] /DeviceRGB 6 0 R]", full),
                                 streamObj("/FunctionType 4 /Domain [0 1 0 1 0 1 0 1] /Range [0 1 0 1 0 1]", "{ pop pop pop 0 1 0 }")}));
    CHECK(r.ok);
    CHECK(near(r.at(50, 50), 0, 255, 0));
    CHECK(near(r.at(26, 26), 0, 255, 0));
}

TEST_CASE("render: a three-colourant JPEG image goes through its tint function") {
    // [/Cyan /Magenta /Yellow] into DeviceCMYK, stored as YCbCr: full cyan, then full yellow.
    for (int k : {0, 2}) {
        std::vector<uint8_t> px(3, 0);
        px[size_t(k)] = 255;
        const std::string jpg = jpegOf(16, 16, 3, px, JCS_RGB, JCS_YCbCr);
        Rendered r = render(onePage("q 50 0 0 50 25 25 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
                                    {streamObj("/Type /XObject /Subtype /Image /BitsPerComponent 8 /Filter /DCTDecode "
                                               "/Width 16 /Height 16 /ColorSpace [/DeviceN [/Cyan /Magenta /Yellow] "
                                               "/DeviceCMYK 6 0 R]", jpg),
                                     streamObj("/FunctionType 4 /Domain [0 1 0 1 0 1] /Range [0 1 0 1 0 1 0 1]", "{ 0 }")}));
        CHECK(r.ok);
        const uint32_t c = r.at(50, 50);
        if (k == 0) CHECK((R(c) < 80 && B(c) > 180));  // cyan
        else CHECK((B(c) < 80 && R(c) > 200 && G(c) > 200));  // yellow
    }
}

TEST_CASE("render: a Separation whose alternate is its colorant's name takes the function's output space") {
    auto fill = [](const std::string& c0, const std::string& c1) {
        Rendered r = render(onePage("/CS0 cs 1 scn 0 0 100 100 re f",
                                    "/ColorSpace << /CS0 [/Separation /Spot /Spot << /FunctionType 2 /Domain [0 1] "
                                    "/C0 " + c0 + " /C1 " + c1 + " /N 1 >>] >>"));
        CHECK(r.ok);
        return r.at(50, 50);
    };
    CHECK(near(fill("[1 1 1]", "[0 0 1]"), 0, 0, 255));  // three outputs: RGB
    CHECK(near(fill("[1]", "[0.25]"), 64, 64, 64, 2));  // one: gray
    const uint32_t cmyk = fill("[0 0 0 0]", "[1 0.5 0 0]");  // four: CMYK, a blue
    CHECK(B(cmyk) - R(cmyk) > 80);
}

TEST_CASE("render: a number run into other characters is one bad token, which drops the operands before it") {
    // Each damaged line would end near the bottom left corner if read as numbers.
    for (const char* bad : {"2 2.5.5 l", "2 3l 2 l", "4 2.5 2.5.5 l"}) {
        Rendered r = render(onePage("4 w 10 50 m 90 50 l " + std::string(bad) + " 90 90 l S"));
        CHECK(r.ok);
        CHECK(R(r.at(50, 50)) < 64);  // the line before
        CHECK(R(r.at(90, 30)) < 64);  // the one after, from where the path was
        int stray = 0;
        for (int y = 60; y < 100; ++y)
            for (int x = 0; x < 100; ++x) stray += R(r.at(x, y)) < 128;
        CHECK(stray == 0);
    }
}

TEST_CASE("render: substitutes for standard fonts keep their glyphs' widths, others fit /Widths") {
    // "mmm" at 40 pt with every advance 300: ink width of the run (its last glyph shows the glyph's own width).
    auto inkWidth = [](const std::string& name, int width) {
        std::string widths;
        for (int i = 32; i <= 126; ++i) widths += std::to_string(width) + " ";
        Rendered r = render(onePage("BT /F1 40 Tf 5 30 Td (mmm) Tj ET", "/Font << /F1 5 0 R >>", "",
                                    {"<< /Type /Font /Subtype /TrueType /BaseFont /" + name +
                                     " /FirstChar 32 /LastChar 126 /Widths [" + widths +
                                     "] /Encoding /WinAnsiEncoding /FontDescriptor 6 0 R >>",
                                     "<< /Type /FontDescriptor /FontName /" + name +
                                     " /Flags 32 /FontBBox [0 -200 1000 900] /ItalicAngle 0 /Ascent 900 /Descent -200 "
                                     "/CapHeight 700 /StemV 80 >>"}));
        CHECK(r.ok);
        int x0 = 100, x1 = -1;
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 100; ++x)
                if (R(r.at(x, y)) < 128) x0 = std::min(x0, x), x1 = std::max(x1, x);
        return x1 - x0;
    };
    const int natural = inkWidth("Helvetica", 833);  // m's own advance
    CHECK(natural > 80);
    for (const char* name : {"Helvetica", "Arial,Bold", "TimesNewRomanPSMT", "ABCDEF+Helvetica"})
        CHECK(inkWidth(name, 300) > 2 * 12 + 25);  // two advances of 12 px, then a glyph of its own ~33 px
    CHECK(inkWidth("FooSans", 300) < 2 * 12 + 22);  // fitted: half as wide at most
}

TEST_CASE("render: text outlines stroked under a pixel wide take their share of one") {
    // Black text filled, then its outline stroked in white (Tr 1) at width w: ink left inside the glyphs.
    auto ink = [](const std::string& tr, const std::string& w, bool full) {
        RenderSetup rs;
        rs.thinFull = full;
        Rendered r = render(onePage("BT /F1 14 Tf 0 g 5 40 Td (mmmm) Tj " + tr + " Tr 1 G " + w + " w 0 0 Td (mmmm) Tj ET",
                                    "/Font << /F1 5 0 R >>", "",
                                    {"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>"}),
                            rs);
        CHECK(r.ok);
        long sum = 0;
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 100; ++x) sum += 255 - R(r.at(x, y));
        return sum;
    };
    for (bool full : {true, false}) {
        const long filled = ink("3", "1", full);  // the second run invisible
        CHECK(filled > 0);
        CHECK(ink("1", "0", full) == filled);           // width 0 on glyphs: nothing
        CHECK(ink("1", "0.1", full) > filled * 3 / 4);  // a tenth of a pixel: a tenth of one pixel's cover
        CHECK(ink("1", "0.1", full) < filled);
        CHECK(ink("1", "3", full) < filled / 4);        // wide enough to cover the strokes
    }
}

TEST_CASE("fonts: installed fonts by PostScript name, then family and style") {
    auto q = [](const char* n, bool b = false, bool i = false) { return parseFontName(n, b, i); };
    CHECK_EQ(q("Arial,BoldItalic").familyKey, std::string("arial"));
    CHECK_EQ(q("Arial-BoldMT").familyKey, std::string("arial"));
    CHECK_EQ(q("ArialMT").familyKey, std::string("arial"));
    CHECK_EQ(q("ArialBold").familyKey, std::string("arial"));
    CHECK_EQ(q("TimesNewRomanPS-ItalicMT").familyKey, std::string("timesnewroman"));
    CHECK_EQ(q("TimesNewRoman,Bold").familyKey, std::string("timesnewroman"));
    CHECK_EQ(q("Arial-Black").psKey, std::string("arialblack"));
    CHECK_EQ(q("Arial-Black").familyKey, std::string("arialblack"));  // another family, not a style of Arial
    CHECK_EQ(q("Helvetica-Narrow-Bold").familyKey, std::string("helveticanarrowbold"));
    CHECK_EQ(q("Times-BoldItalic").familyKey, std::string("times"));
    const std::vector<SystemFace> faces = {{"a", "Arial-Black", "Arial Black", true, false},
                                           {"b", "Arial-BoldMT", "Arial", true, false},
                                           {"c", "ArialMT", "Arial", false, false}};
    auto pick = [&](const FontQuery& x) { const SystemFace* f = pickFace(faces, x); return f ? f->path : std::string(); };
    CHECK_EQ(pick(q("Arial-Black", true)), std::string("a"));  // the PostScript name first
    CHECK_EQ(pick(q("Arial,Bold", true)), std::string("b"));
    CHECK_EQ(pick(q("Arial", false)), std::string("c"));
    CHECK_EQ(pick(q("Arial,Italic", false, true)), std::string());  // no italic installed: none, not the upright
    CHECK_EQ(pick(q("Helvetica")), std::string());

    // Drawn through a store that may use installed fonts: here the fonts of a folder stand for them.
    auto installed = [](const std::string& name, int flags, bool on) {
        RenderSetup rs;
        if (on) rs.systemFonts = folderFontSource(LEYENDA_TEST_FONT_DIR);
        Rendered r = render(onePage("BT /F1 40 Tf 10 30 Td (Hg) Tj ET", "/Font << /F1 5 0 R >>", "",
                                    {"<< /Type /Font /Subtype /TrueType /BaseFont /" + name +
                                     " /Encoding /WinAnsiEncoding /FontDescriptor 6 0 R >>",
                                     "<< /Type /FontDescriptor /FontName /" + name + " /Flags " + std::to_string(flags) +
                                     " /FontBBox [0 -200 1000 900] /ItalicAngle 0 /Ascent 900 /Descent -200 "
                                     "/CapHeight 700 /StemV 80 >>"}),
                            rs);
        CHECK(r.ok);
        int ink = 0;
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 100; ++x) ink += R(r.at(x, y)) < 128;
        CHECK(ink > 100);  // drawn either way
        return r.pd.fonts.size() == 1 && r.pd.fonts[0] ? r.pd.fonts[0]->installed() : std::string("?");
    };
    CHECK_EQ(installed("LiberationSerif-Bold", 2, true), std::string("LiberationSerif-Bold"));
    CHECK_EQ(installed("LiberationSans,BoldItalic", 32 | 64, true), std::string("LiberationSans-BoldItalic"));
    CHECK_EQ(installed("LiberationMono", 1, true), std::string("LiberationMono"));
    CHECK_EQ(installed("FooSans", 32, true), std::string());               // not installed: the substitute
    CHECK_EQ(installed("LiberationSerif-Bold", 2, false), std::string());  // installed fonts off
}

// A file of a folder of installed fonts: one glyph, the square, by this name and for this character.
static void writeSquareFont(const std::filesystem::path& to, const std::string& family, const std::string& psName,
                            const std::string& glyph, uint16_t ch) {
    std::string cmap, post, name, text;
    be16(cmap, 0); be16(cmap, 1); be16(cmap, 3); be16(cmap, 1); be32(cmap, 12);
    cmap += cmapFormat4({{ch, 1}});
    be32(post, 0x20000); be32(post, 0); be16(post, 0); be16(post, 0); be32(post, 0);
    for (int i = 0; i < 4; ++i) be32(post, 0);
    be16(post, 2); be16(post, 0); be16(post, 258);  // .notdef, and a name of its own
    post += char(glyph.size()); post += glyph;
    be16(name, 0); be16(name, 3); be16(name, 6 + 3 * 12);
    for (const auto& [id, v] : {std::pair{1, family}, {2, std::string("Regular")}, {6, psName}}) {
        be16(name, 1); be16(name, 0); be16(name, 0); be16(name, uint32_t(id));
        be16(name, uint32_t(v.size())); be16(name, uint32_t(text.size()));
        text += v;
    }
    const std::string ttf = squareTrueType(2, 1, cmap, post, name + text);
    std::ofstream(to, std::ios::binary).write(ttf.data(), std::streamsize(ttf.size()));
}

TEST_CASE("fonts: Symbol and ZapfDingbats installed are drawn with their own files") {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "leyenda-installed-symbol-fonts";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir / "own");
    std::filesystem::create_directories(dir / "other");
    writeSquareFont(dir / "own" / "Symbol.ttf", "Symbol", "Symbol", "universal", 0x2200);
    writeSquareFont(dir / "own" / "ZapfDingbats.ttf", "Zapf Dingbats", "ZapfDingbatsITC", "a1", 0x2701);
    writeSquareFont(dir / "other" / "Symbol.ttf", "Symbol", "Symbol", "percent", 0x25);  // another font of that name
    const auto drawn = [&](const std::string& font, const std::string& code, const char* folder) {
        RenderSetup rs;
        if (*folder) rs.systemFonts = folderFontSource((dir / folder).string());
        Rendered r = render(onePage("BT /F1 50 Tf 10 20 Td <" + code + "> Tj ET", "/Font << /F1 5 0 R >>", "",
                                    {"<< /Type /Font /Subtype /Type1 /BaseFont /" + font + " >>"}), rs);
        CHECK(r.ok);
        CHECK(r.pd.fonts.size() == 1 && r.pd.fonts[0]);
        if (r.pd.fonts.size() != 1 || !r.pd.fonts[0]) return std::string("?");
        int ink = 0;  // in the square, which the file's glyph fills
        for (int y = 40; y < 78; ++y)
            for (int x = 12; x < 32; ++x) ink += R(r.at(x, y)) < 128;
        CHECK((ink == 38 * 20) == !r.pd.fonts[0]->installed().empty());
        return r.pd.fonts[0]->installed();
    };
    for (const char* name : {"Symbol", "SymbolMT", "Symbol,Bold"}) CHECK_EQ(drawn(name, "22", "own"), std::string("Symbol"));
    for (const char* name : {"ZapfDingbats", "ITCZapfDingbats"}) CHECK_EQ(drawn(name, "21", "own"), std::string("ZapfDingbatsITC"));
    CHECK_EQ(drawn("Symbol", "22", ""), std::string());            // installed fonts off
    CHECK_EQ(drawn("Symbol", "22", "other"), std::string());       // not that font, for all its name
    CHECK_EQ(drawn("ItcSymbol-Book", "22", "own"), std::string());  // another family
    std::filesystem::remove_all(dir);
}

TEST_CASE("fonts: this platform's installed fonts answer by name") {
    // Whatever is installed: every face offered for a name bears it, and its file opens as that face.
    const std::shared_ptr<SystemFontSource> src = platformFontSource();
    CHECK(src);
    if (!src) return;
    int found = 0;
    for (const char* name : {"Helvetica", "Arial", "ArialMT", "TimesNewRoman", "DejaVuSans", "LiberationSans", "Roboto",
                             "NotoSans-Regular"}) {
        const FontQuery q = parseFontName(name, false, false);
        for (const SystemFace& f : src->candidates(q)) {
            CHECK((normName(f.psName) == q.psKey || normName(f.family) == q.familyKey));
            CHECK(!f.path.empty());
            ++found;
            // Asked for by its own PostScript name, the same face comes back.
            const FontQuery own = parseFontName(f.psName, f.bold, f.italic);
            const std::vector<SystemFace> again = src->candidates(own);
            const SystemFace* p = pickFace(again, own);
            CHECK((p && p->psName == f.psName));
        }
    }
    std::printf("  installed fonts: %d faces for common names\n", found);
}

TEST_CASE("render: image masks under a pixel across keep one pixel") {
    // A 1 x 1 stencil stretched into a rule 0.4 px tall (device rows 49.0 to 49.4: no pixel centre inside), and
    // turned into a column 0.4 px wide, upside down as TeX draws its rules.
    const std::string rule = "BI /W 1 /H 1 /IM true /BPC 1 ID \x7f EI";
    for (bool full : {true, false}) {
        RenderSetup rs;
        rs.thinFull = full;
        Rendered r = render(onePage("q 80 0 0 -0.4 10 51 cm " + rule + " Q q 0 60 0.4 0 30 20 cm " + rule + " Q"), rs);
        CHECK(r.ok);
        const int row = R(r.at(50, 49)), col = R(r.at(30, 50));
        if (full) CHECK((row < 16 && col < 16));
        else CHECK((std::abs(row - 153) < 12 && std::abs(col - 153) < 12));  // 0.4 of black
        CHECK((R(r.at(50, 48)) == 255 && R(r.at(50, 50)) == 255 && R(r.at(29, 50)) == 255 && R(r.at(31, 50)) == 255));
    }
    // An image cut into abutting strips 0.4 px high (as some writers draw them) fills its rows solidly: the strips
    // with a pixel centre are sampled, not each widened at its own opacity.
    std::string strips;
    for (int i = 0; i < 100; ++i) strips += "q 80 0 0 -0.4 10 " + std::to_string(70 - 0.4 * i) + " cm " + rule + " Q ";
    for (bool full : {true, false}) {
        RenderSetup rs;
        rs.thinFull = full;
        Rendered r = render(onePage(strips), rs);
        CHECK(r.ok);
        int light = 0;
        for (int y = 32; y < 68; ++y)
            for (int x = 12; x < 88; ++x) light += R(r.at(x, y)) > 8;
        CHECK_EQ(light, 0);
    }
}

TEST_CASE("render: only an sRGB profile by name goes unconverted, not e-sRGB") {
    // A linear-light RGB profile with sRGB's primaries: 0.5 is sRGB's 188. Named e-sRGB it is converted; named
    // sRGB it is taken as sRGB itself.
    auto fill = [](const char* name) {
        cmsCIExyY white = {0.3127, 0.3290, 1.0};
        cmsCIExyYTRIPLE prim = {{0.640, 0.330, 1}, {0.300, 0.600, 1}, {0.150, 0.060, 1}};
        cmsToneCurve* c = cmsBuildGamma(nullptr, 1.0);
        cmsToneCurve* tc[3] = {c, c, c};
        cmsHPROFILE p = cmsCreateRGBProfile(&white, &prim, tc);
        cmsFreeToneCurve(c);
        cmsMLU* d = cmsMLUalloc(nullptr, 1);
        cmsMLUsetASCII(d, "en", "US", name);
        cmsWriteTag(p, cmsSigProfileDescriptionTag, d);
        cmsMLUfree(d);
        cmsUInt32Number n = 0;
        cmsSaveProfileToMem(p, nullptr, &n);
        std::string icc(n, '\0');
        cmsSaveProfileToMem(p, icc.data(), &n);
        cmsCloseProfile(p);
        Rendered r = render(onePage("/CS0 cs 0.5 0.5 0.5 sc 0 0 100 100 re f", "/ColorSpace << /CS0 [/ICCBased 5 0 R] >>",
                                    "", {streamObj("/N 3", icc)}));
        CHECK(r.ok);
        return R(r.at(50, 50));
    };
    CHECK(std::abs(fill("e-sRGB") - 188) <= 3);
    CHECK(std::abs(fill("Linear RGB") - 188) <= 3);
    CHECK(std::abs(fill("sRGB IEC61966-2.1") - 128) <= 1);
    CHECK(std::abs(fill("IEC 61966-2.1 Default RGB colour space - sRGB") - 128) <= 1);
}

TEST_CASE("render: a soft mask set after a clip replaces the one before it, which Q brings back") {
    // GS A lets the left half through, GS B the right half (luminosity over a black backdrop). A is set, then
    // after q and a clip B: the fill shows on the right only, not where both meet (nowhere). After Q, A again.
    auto mask = [](const char* rect) {
        return streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceRGB >>",
                         std::string("1 g ") + rect + " re f");
    };
    for (const char* clip : {"5 5 90 90 re W n", "5 5 m 95 5 l 95 95 l 5 95 l h W n"}) {
        const std::string res = "/ExtGState << /A << /SMask << /S /Luminosity /G 5 0 R /BC [0 0 0] >> >> "
                                "/B << /SMask << /S /Luminosity /G 6 0 R /BC [0 0 0] >> >> >>";
        Rendered r = render(onePage("/A gs q " + std::string(clip) + " /B gs 1 0 0 rg 0 0 100 100 re f Q "
                                    "0 0 1 rg 0 0 100 30 re f", res, "", {mask("0 0 50 100"), mask("50 0 50 100")}));
        CHECK(r.ok);
        CHECK((R(r.at(75, 40)) > 200 && G(r.at(75, 40)) < 60));   // red on the right, inside the clip
        CHECK(R(r.at(25, 40)) == 255);                             // not on the left
        CHECK((B(r.at(25, 85)) > 200 && R(r.at(25, 85)) < 60));   // after Q: blue on the left
        CHECK((G(r.at(75, 85)) < 60 && R(r.at(75, 85)) > 200));   // and the red, not blue, on the right
    }
}

// A clip of a circle (k = 0) or of a sixteen-point star (k = 1) around (cx, cy), radius r, turned by a.
static std::string chainClip(int k, double cx, double cy, double r, double a, bool eo) {
    char buf[96];
    std::string s;
    if (k == 0) {
        const double h = 4.0 / 3.0 * std::tan(std::numbers::pi / 8);
        for (int i = 0; i < 4; ++i) {
            const double a0 = a + i * std::numbers::pi / 2, a1 = a0 + std::numbers::pi / 2;
            const double x0 = cx + r * std::cos(a0), y0 = cy + r * std::sin(a0);
            const double x1 = cx + r * std::cos(a1), y1 = cy + r * std::sin(a1);
            if (i == 0) std::snprintf(buf, sizeof buf, "%.3f %.3f m ", x0, y0), s += buf;
            std::snprintf(buf, sizeof buf, "%.3f %.3f %.3f %.3f %.3f %.3f c ", x0 - h * r * std::sin(a0),
                          y0 + h * r * std::cos(a0), x1 + h * r * std::sin(a1), y1 - h * r * std::cos(a1), x1, y1);
            s += buf;
        }
    } else {
        for (int i = 0; i < 16; ++i) {
            const double t = a + i * std::numbers::pi / 8, q = i % 2 ? r : r * 1.25;
            std::snprintf(buf, sizeof buf, "%.3f %.3f %s ", cx + q * std::cos(t), cy + q * std::sin(t), i ? "l" : "m");
            s += buf;
        }
    }
    return s + (eo ? "h W* n " : "h W n ");
}

TEST_CASE("render: the clip chain fast path gives the general path's pixels") {
    // Clips that only ever narrow, each followed by the whole page painted in another colour, written five ways.
    const char* paint[] = {"0 0 100 100 re f", "-5 -5 110 110 re f", "0 100 100 -100 re f",
                           "0 0 m 100 0 l 100 100 l 0 100 l h f", "-50 -50 200 200 re f*"};
    auto chain = [&](int n, int shape, int from, const std::string& breakAt, double top = 1) {
        std::string c;
        char col[48];
        for (int i = 0; i < n; ++i) {
            const double t = double(i) / n;
            c += chainClip(shape == 2 ? i % 2 : shape, 50 + 6 * std::sin(i * 0.3), 50 * top + 6 * std::cos(i * 0.21),
                           (46 - 40 * t) * top, i * 0.07, i % 3 == 0);
            std::snprintf(col, sizeof col, "%.3f %.3f %.3f rg ", 0.5 + 0.5 * std::cos(i * 0.1), 0.5 + 0.5 * std::sin(i * 0.13),
                          double(i % 7) / 6);
            c += col + std::string(paint[(i + from) % 5]) + " ";
            if (i == n / 2) c += breakAt;
        }
        return c;
    };
    struct Case {
        const char* what;
        std::string content, res;
        bool taken = true;  // the detector accepts a run of it
    };
    const std::string blend = "/ExtGState << /M << /BM /Multiply /ca 0.8 >> /S << /SMask << /S /Luminosity /G 5 0 R >> >> >>";
    const std::vector<std::string> maskForm = {
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceRGB >>",
                  "0.6 g 0 0 100 100 re f")};
    const std::vector<Case> cases = {
        {"circles", chain(120, 0, 0, ""), ""},
        {"stars, some even-odd", chain(120, 1, 2, ""), ""},
        {"circles and stars", chain(120, 2, 1, ""), ""},
        {"broken by a stroke", chain(120, 0, 3, "0 0 1 RG 3 w 0 0 m 100 100 l S "), ""},
        {"broken by an image", chain(120, 2, 4, "q 60 0 0 60 20 20 cm BI /W 2 /H 2 /CS /RGB /BPC 8 ID\n\xff\x00\x00\x00\xff\x00"
                                                "\x00\x00\xff\xff\xff\x00 EI Q "), ""},
        {"broken by a fill not opaque", chain(120, 0, 1, "/M gs 1 0 0 rg 0 0 100 100 re f "), blend},
        {"broken by a soft mask", chain(120, 1, 0, "/S gs 0 1 0 rg 0 0 100 100 re f "), blend},
        {"broken by a half-covering fill", chain(120, 2, 2, "0 0 0 rg 0 0 100 50.3 re f "), ""},
        {"broken by a clip pop", "q " + chain(120, 0, 1, "Q q ") + "Q", ""},
        {"ending mid-band, then text", "q " + chain(60, 1, 3, "", 0.5) + "Q 0 0 1 rg 10 80 30 7 re f", ""},
        {"starting mid-band", "0 1 0 rg 0 0 100 100 re f q 20 40 60 30 re W n " + chain(60, 0, 0, ""), ""},
        {"page blending elsewhere", chain(120, 2, 4, "") + "/M gs 0 0 1 rg 30 30 40 40 re f", blend},
        {"huge coordinates", chain(60, 0, 2, "1e30 1e30 m 2e30 1e30 l 2e30 2e30 l h W n 1 0 0 rg 0 0 100 100 re f "), ""},
        {"too short a chain", chain(6, 0, 0, ""), "", false},
        {"fills in a blend mode", "/M gs " + chain(60, 0, 0, ""), blend, false},
        {"strokes, not fills", [] {
             std::string c;
             for (int i = 0; i < 40; ++i) c += chainClip(0, 50, 50, 45 - i, 0, false) + "1 0 0 RG 200 w 0 50 m 100 50 l S ";
             return c;
         }(), "", false},
    };
    for (const Case& k : cases) {
        const std::string pdf = onePage(k.content, k.res, "", k.res.empty() ? std::vector<std::string>{} : maskForm);
        RenderSetup whole;
        whole.fastPaths = 0;
        whole.bandH = 100;
        whole.threads = 1;
        const Rendered ref = render(pdf, whole);
        CHECK_MSG(ref.ok, k.what);
        for (int bandH : {4, 7, 100})
            for (int threads : {1, 4})
                for (bool shared : {true, false}) {
                    RenderSetup a, b;
                    a.bandH = b.bandH = bandH;
                    a.threads = b.threads = threads;
                    a.sharedEdges = b.sharedEdges = shared;
                    a.fastPaths = kFastAll & ~kFastClipRings;  // chains this long are the rings' (judged)
                    b.fastPaths = 0;
                    const Rendered ra = render(pdf, a), rb = render(pdf, b);
                    const std::string what = std::string(k.what) + ", band " + std::to_string(bandH) + ", threads " +
                                             std::to_string(threads) + (shared ? "" : ", no shared edges");
                    CHECK_MSG(ra.ok, what);
                    CHECK_MSG(ra.px == rb.px, what);
                    if (shared) CHECK_MSG(ra.px == ref.px, what);
                    CHECK_MSG((ra.st.rowsDeferred > 0) == k.taken, what);  // the fast path took the chain, or declined
                    CHECK_MSG(rb.st.rowsDeferred == 0, what);
                }
    }
}

TEST_CASE("render: the clip ring fast path settles chains of star-shaped clips with exact areas") {
    const char* paint[] = {"0 0 100 100 re f", "-5 -5 110 110 re f", "0 100 100 -100 re f",
                           "0 0 m 100 0 l 100 100 l 0 100 l h f", "-50 -50 200 200 re f*"};
    // Clips that narrow around a centre that wanders a little (circles, sixteen-point stars, or both), each
    // followed by the whole page painted in another colour; 'extra' is put after step 'at'. All of them hold the
    // middle of the clips' common box, so they are seen whole from there.
    auto chain = [&](int n, int shape, const std::string& extra = "", int at = -1) {
        std::string c;
        char col[64];
        for (int i = 0; i < n; ++i) {
            const double t = double(i) / n;
            c += chainClip(shape == 2 ? i % 2 : shape, 50 + 2 * std::sin(i * 0.3), 50 + 2 * std::cos(i * 0.21), 46 - 38 * t,
                           i * 0.07, i % 3 == 0);
            std::snprintf(col, sizeof col, "%.3f %.3f %.3f rg ", 0.5 + 0.5 * std::cos(i * 0.1), 0.5 + 0.5 * std::sin(i * 0.13),
                          double(i % 7) / 6);
            c += col + std::string(paint[i % 5]) + " ";
            if (i == at) c += extra;
        }
        return c;
    };
    const std::string blend = "/ExtGState << /M << /BM /Multiply /ca 0.8 >> /S << /SMask << /S /Luminosity /G 5 0 R >> >> >>";
    const std::vector<std::string> maskForm = {
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceRGB >>",
                  "0.6 g 0 0 100 100 re f")};
    // A disc painted, then a clip of the page with a hole of the same outline (the run is drawn around it).
    const std::string disc = chainClip(0, 30, 70, 12, 0.3, false);
    const std::string holed = "0.9 0.2 0.5 rg " + disc.substr(0, disc.size() - 4) + "f 0 0 100 100 re " +
                              disc.substr(0, disc.size() - 4) + "W* n ";
    struct Case {
        const char* what;
        std::string content, res;
        bool taken;
    };
    const std::vector<Case> cases = {
        {"circles", chain(120, 0), "", true},
        {"stars, some even-odd", chain(120, 1), "", true},
        {"circles and stars", chain(120, 2), "", true},
        {"inside a clip with a hole, over what was drawn", "0 0 1 rg 0 0 100 100 re f q " + holed + chain(120, 2) + "Q", "", true},
        {"page blending elsewhere", "q " + chain(120, 0) + "Q /M gs 0 0 1 rg 30 30 40 40 re f", blend, true},
        {"a clip of huge coordinates", chain(120, 0, "-1e30 -1e30 m 1e30 -1e30 l 1e30 1e30 l -1e30 1e30 l h W n ", 60), "", true},
        {"too short a chain", chain(40, 0), "", false},
        {"broken by a stroke", chain(120, 0, "0 0 1 RG 3 w 0 0 m 100 100 l S ", 60), "", false},
        {"broken by a fill not covering the page", chain(120, 2, "0 0 0 rg 0 0 100 50.3 re f ", 60), "", false},
        {"a mark before the pops", "q " + chain(120, 0) + "0 0 1 RG 1 w 0 0 m 100 100 l S Q", "", false},
        {"a clip around no common point", chain(120, 0, "70 70 m 95 70 l 95 95 l 70 95 l h W n ", 60), "", false},
        {"a clip that turns back around the point",
         chain(120, 0, "5 5 m 95 5 l 95 95 l 5 95 l 5 52 l 60 52 l 60 48 l 5 48 l h W n ", 60), "", false},
        {"a soft mask in force", "/S gs " + chain(120, 0), blend, false},
    };
    for (const Case& k : cases) {
        const std::string pdf = onePage(k.content, k.res, "", k.res.empty() ? std::vector<std::string>{} : maskForm);
        // The exact picture: the general path at 16 x 16 points per pixel, averaged.
        std::vector<double> exact;
        if (k.taken) {
            RenderSetup e;
            e.fastPaths = 0;
            e.width = 1600;
            e.threads = 4;
            const Rendered re = render(pdf, e);
            CHECK(re.ok);
            if (!re.ok) continue;
            exact.assign(100 * 100 * 3, 0.0);
            for (int y = 0; y < 1600; ++y)
                for (int x = 0; x < 1600; ++x) {
                    const uint32_t p = re.px[size_t(y) * 1600 + x];
                    double* c = &exact[(size_t(y / 16) * 100 + size_t(x / 16)) * 3];
                    c[0] += R(p) / 256.0, c[1] += G(p) / 256.0, c[2] += B(p) / 256.0;
                }
        }
        std::vector<uint32_t> first[2];
        for (int bandH : {4, 7, 100})
            for (int threads : {1, 4})
                for (bool shared : {true, false}) {
                    RenderSetup a, b;
                    a.bandH = b.bandH = bandH;
                    a.threads = b.threads = threads;
                    a.sharedEdges = b.sharedEdges = shared;
                    b.fastPaths = kFastAll & ~kFastClipRings;
                    const Rendered ra = render(pdf, a), rb = render(pdf, b);
                    const std::string what = std::string(k.what) + ", band " + std::to_string(bandH) + ", threads " +
                                             std::to_string(threads) + (shared ? "" : ", no shared edges");
                    CHECK_MSG(ra.ok && rb.ok, what);
                    CHECK_MSG((ra.st.ringRows > 0) == k.taken, what);  // settled by the rings, or declined
                    if (!k.taken) {
                        CHECK_MSG(ra.px == rb.px, what);
                        continue;
                    }
                    // the same bytes whatever the bands and threads
                    if (first[shared].empty()) first[shared] = ra.px;
                    CHECK_MSG(ra.px == first[shared], what);
                    // inside the rings (where the general path's pixel and its eight neighbours agree), its bytes
                    size_t inner = 0, same = 0;
                    for (int y = 1; y < 99; ++y)
                        for (int x = 1; x < 99; ++x) {
                            bool flat = true;
                            for (int dy = -1; dy <= 1 && flat; ++dy)
                                for (int dx = -1; dx <= 1 && flat; ++dx) flat = rb.at(x + dx, y + dy) == rb.at(x, y);
                            if (!flat) continue;
                            ++inner;
                            same += ra.at(x, y) == rb.at(x, y);
                        }
                    CHECK_MSG(inner > 0 && same == inner, what);
                    if (!shared || bandH != 100 || threads != 4) continue;
                    // nearer the exact picture than the general path: on average, and at worst
                    double ea = 0, eb = 0, ma = 0, mb = 0;
                    for (size_t i = 0; i < 100 * 100; ++i) {
                        const uint32_t pa = ra.px[i], pb = rb.px[i];
                        const double* c = &exact[i * 3];
                        const double da = std::max({std::abs(R(pa) - c[0]), std::abs(G(pa) - c[1]), std::abs(B(pa) - c[2])});
                        const double db = std::max({std::abs(R(pb) - c[0]), std::abs(G(pb) - c[1]), std::abs(B(pb) - c[2])});
                        ea += da, eb += db, ma = std::max(ma, da), mb = std::max(mb, db);
                    }
                    CHECK_MSG(ea <= eb, what + ": mean error " + std::to_string(ea / 1e4) + " vs " + std::to_string(eb / 1e4));
                    CHECK_MSG(ma <= mb + 1, what + ": largest error " + std::to_string(ma) + " vs " + std::to_string(mb));
                }
    }
    // Work beyond the budget: the rings give up before drawing anything.
    {
        const Rendered r = render(onePage(chain(120, 0), "", "", {}));
        CHECK(r.ok);
        const Viewport vp = fitViewport(r.pd, 0, 100, 0);
        fastpath::ClipRings rings;
        CHECK(rings.build(r.pd, r.pd.paints, vp.m, vp.w, vp.h, nullptr));
        CHECK(!rings.build(r.pd, r.pd.paints, vp.m, vp.w, vp.h, nullptr, nullptr, 1e-6));
        CHECK(rings.declined != nullptr && std::string(rings.declined) == "work budget");
    }
}

TEST_CASE("render: /SMask /None ends a soft mask that clips were pushed under") {
    // Mask A shows the left half. A clip to the top half is set while A is active, then /SMask /None: the red
    // fill covers the whole top half. Without the /None, only its left quarter.
    const std::string mask = streamObj(
        "/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceGray >>", "1 g 0 0 50 100 re f");
    const std::string res = "/ExtGState << /A << /SMask << /S /Luminosity /G 5 0 R >> >> /N << /SMask /None >> >>";
    for (const char* clip : {"0 50 100 50 re W n", "0 50 m 100 50 l 100 100 l 0 100 l h W n"})
        for (bool none : {true, false}) {
            Rendered r = render(onePage("q /A gs " + std::string(clip) + (none ? " /N gs" : "") +
                                            " 1 0 0 rg 0 0 100 100 re f Q",
                                        res, "", {mask}));
            CHECK(r.ok);
            CHECK((R(r.at(25, 25)) > 200 && G(r.at(25, 25)) < 60));  // top left: red either way
            if (none) CHECK((R(r.at(75, 25)) > 200 && G(r.at(75, 25)) < 60));  // top right: red, the mask is gone
            else CHECK(G(r.at(75, 25)) == 255);                                  // or masked out
            CHECK(G(r.at(25, 75)) == 255);                                       // bottom: clipped either way
        }
}

TEST_CASE("render: a soft mask ended inside q comes back at Q, and clips pushed again are the ones set") {
    // Mask A shows the left half. Ended in a q with no clip of its own, it is back after the Q: the blue fill
    // after it shows only on the left.
    const std::string mask = streamObj(
        "/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceGray >>", "1 g 0 0 50 100 re f");
    const std::string res = "/ExtGState << /A << /SMask << /S /Luminosity /G 5 0 R >> >> /N << /SMask /None >> >>";
    {
        Rendered r = render(onePage("/A gs q /N gs Q 0 0 1 rg 0 0 100 100 re f", res, "", {mask}));
        CHECK(r.ok);
        CHECK((B(r.at(25, 50)) > 200 && R(r.at(25, 50)) < 60));
        CHECK(R(r.at(75, 50)) == 255);
    }
    // Ended under a clip to the top half, in a q inside the one that set the clip (both Qs push the clip
    // again), then in a block clipped to the bottom half: the blue fill covers the bottom half, not the clip
    // pushed again before it.
    for (const char* clips : {"0 50 100 50 re W n|0 0 100 50 re W n",
                              "0 50 m 100 50 l 100 100 l 0 100 l h W n|0 0 m 100 0 l 100 50 l 0 50 l h W n"}) {
        const std::string c(clips), top = c.substr(0, c.find('|')), bottom = c.substr(c.find('|') + 1);
        Rendered r = render(onePage("/A gs q " + top + " q /N gs Q Q q " + bottom + " /N gs 0 0 1 rg 0 0 100 100 re f Q", res,
                                    "", {mask}));
        CHECK(r.ok);
        CHECK((B(r.at(25, 75)) > 200 && R(r.at(25, 75)) < 60));  // bottom: blue across, the mask is gone
        CHECK((B(r.at(75, 75)) > 200 && R(r.at(75, 75)) < 60));
        CHECK(R(r.at(25, 25)) == 255);  // top: clipped
        CHECK(R(r.at(75, 25)) == 255);
    }
}

TEST_CASE("render: an image's own soft mask overrides the graphics state's") {
    // The graphics state's mask is an empty luminosity group: black backdrop, nothing would show through it.
    // The image carries its own (opaque) soft mask, which takes the place of that one while it is drawn; the
    // rectangle after it is still masked.
    const std::string pdf = onePage(
        "/GS gs q 50 0 0 50 25 25 cm /Im1 Do Q 0 0 1 rg 80 80 10 10 re f", "/ExtGState << /GS 5 0 R >> /XObject << /Im1 7 0 R >>",
        "",
        {"<< /Type /ExtGState /SMask << /Type /Mask /S /Luminosity /G 6 0 R >> >>",
         streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceCMYK >>",
                   "q Q"),
         streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceGray /BitsPerComponent 8 "
                   "/SMask 8 0 R",
                   std::string(1, '\0')),
         streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceGray /BitsPerComponent 8",
                   std::string(1, '\xff'))});
    Rendered r = render(pdf);
    CHECK(r.ok);
    CHECK(near(r.at(50, 50), 0, 0, 0, 3));
    CHECK(near(r.at(85, 15), 255, 255, 255, 3));  // the rectangle: still masked
}

TEST_CASE("render: an older cross-reference section numbered one off") {
    // An image, object 1, reached only through the first section, written as "1 6" though its entries start at
    // object 0 (read as written, object 1 is free); the update after it is right.
    PdfBuilder b;
    b.add(streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceGray /BitsPerComponent 8",
                    std::string(1, '\0')));
    b.add("<< /Type /Catalog /Pages 3 0 R >>");
    b.add("<< /Type /Pages /Kids [4 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 3 0 R /MediaBox [0 0 100 100] /Contents 5 0 R /Resources << /XObject << /Im1 1 0 R >> >> >>");
    b.add(streamObj("", "q 50 0 0 50 25 25 cm /Im1 Do Q"));
    std::string pdf = b.build("2 0 R");
    const size_t x = pdf.rfind("xref\n0 6\n");
    CHECK(x != std::string::npos);
    if (x == std::string::npos) return;
    pdf[x + 5] = '1';
    std::string upd;
    std::vector<size_t> offs;
    for (int i = 1; i < 5; ++i) {
        offs.push_back(pdf.size() + upd.size());
        upd += std::to_string(i + 1) + " 0 obj\n" + b.objects[size_t(i)] + "\nendobj\n";
    }
    const size_t nx = pdf.size() + upd.size();
    upd += "xref\n2 4\n";
    char line[32];
    for (size_t o : offs) {
        std::snprintf(line, sizeof line, "%010zu 00000 n \n", o);
        upd += line;
    }
    upd += "trailer\n<< /Size 6 /Root 2 0 R /Prev " + std::to_string(x) + " >>\nstartxref\n" + std::to_string(nx) +
           "\n%%EOF\n";
    Rendered r = render(pdf + upd);
    CHECK(r.ok);
    CHECK(near(r.at(50, 50), 0, 0, 0, 3));
}

TEST_CASE("render: a crop box reaching outside the media box is cut to it") {
    // The crop box runs 50 units past the media box's right side: the page is its left half, 50 x 100.
    Rendered r = render(onePage("0 0 1 rg 0 0 100 100 re f", "", "/CropBox [50 0 150 100]"));
    CHECK(r.ok);
    CHECK_EQ(r.h, 2 * r.w);
    CHECK(near(r.at(r.w - 2, r.h / 2), 0, 0, 255));  // blue to its right edge: nothing of the area outside
    // A crop box that misses the media box altogether: the media box.
    Rendered m = render(onePage("0 0 1 rg 0 0 100 100 re f", "", "/CropBox [200 200 300 250]"));
    CHECK(m.ok);
    CHECK_EQ(m.h, m.w);
}

TEST_CASE("render: a mask image without ImageMask is a soft mask") {
    // A black image whose /Mask is a 2 x 1 grey image (8 bits, no /ImageMask): its left sample makes the
    // image's left half transparent, its right sample the right half opaque.
    const std::string pdf = onePage(
        "q 100 0 0 100 0 0 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
        {streamObj("/Type /XObject /Subtype /Image /Width 2 /Height 1 /ColorSpace /DeviceGray /BitsPerComponent 8 "
                   "/Mask 6 0 R",
                   std::string(2, '\0')),
         streamObj("/Type /XObject /Subtype /Image /Width 2 /Height 1 /ColorSpace /DeviceGray /BitsPerComponent 8",
                   std::string("\x00\xff", 2))});
    Rendered r = render(pdf);
    CHECK(r.ok);
    CHECK(near(r.at(20, 50), 255, 255, 255, 3));
    CHECK(near(r.at(80, 50), 0, 0, 0, 3));
}

TEST_CASE("render: Lab colours are adapted from their white point") {
    // Under a D50 white point, L* 100 is white and L* 50 a neutral grey: no tint from reading them as D65.
    const std::string lab = "[/Lab << /WhitePoint [0.9642 1 0.8249] /Range [-100 100 -100 100] >>]";
    Rendered r = render(onePage("/L cs 100 0 0 sc 0 0 50 100 re f 50 0 0 sc 50 0 50 100 re f", "/ColorSpace << /L " + lab + " >>"));
    CHECK(r.ok);
    CHECK(near(r.at(25, 50), 255, 255, 255, 2));
    const uint32_t g = r.at(75, 50);
    CHECK(std::abs(R(g) - G(g)) <= 2);
    CHECK(std::abs(B(g) - G(g)) <= 2);
}

TEST_CASE("render: an image mask filled with a shading or a tiling pattern") {
    // A 1 x 1 stencil over the whole page, painted with an axial shading from red (left) to blue (right).
    const std::string stencil =
        streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /ImageMask true /BitsPerComponent 1 /Decode [1 0]",
                  std::string(1, '\xff'));
    Rendered s = render(onePage(
        "/Pattern cs /P sc q 100 0 0 100 0 0 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >> /Pattern << /P 6 0 R >>", "",
        {stencil, "<< /PatternType 2 /Shading << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0] "
                  "/Function << /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0 1] /N 1 >> >> >>"}));
    CHECK(s.ok);
    CHECK(R(s.at(5, 50)) > 220);
    CHECK(B(s.at(5, 50)) < 40);
    CHECK(B(s.at(95, 50)) > 220);
    CHECK(R(s.at(95, 50)) < 40);
    // The same stencil painted with a tiling pattern of green cells.
    Rendered t = render(onePage(
        "/Pattern cs /P sc q 100 0 0 100 0 0 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >> /Pattern << /P 6 0 R >>", "",
        {stencil, streamObj("/PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] /XStep 10 /YStep 10 "
                            "/Resources << >>",
                            "0 1 0 rg 0 0 10 10 re f")}));
    CHECK(t.ok);
    CHECK(near(t.at(50, 50), 0, 255, 0, 3));
}

TEST_CASE("render: a pattern that cannot be made paints nothing") {
    // A tiling pattern without /XStep and /YStep: the rectangle filled with it stays blank.
    Rendered r = render(onePage("/Pattern cs /P sc 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "",
                                {streamObj("/PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] /Resources << >>",
                                           "0 0 1 rg 0 0 10 10 re f")}));
    CHECK(r.ok);
    CHECK(near(r.at(50, 50), 255, 255, 255, 0));
}

TEST_CASE("render: a membership dictionary naming one group by itself") {
    // /OCGs as a single reference, not an array: the group is off, so is the content marked with it.
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [5 0 R] /D << /OFF [5 0 R] >> >> >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R "
          "/Resources << /Properties << /M 6 0 R >> >> >>");
    b.add(streamObj("", "/OC /M BDC 0 0 1 rg 0 0 100 100 re f EMC"));
    b.add("<< /Type /OCG /Name (Hidden) >>");
    b.add("<< /Type /OCMD /OCGs 5 0 R >>");
    Rendered r = render(b.build());
    CHECK(r.ok);
    CHECK(near(r.at(50, 50), 255, 255, 255, 0));
}

TEST_CASE("render: deeply nested marked content") {
    // A million marked-content levels inside a hidden group: what is drawn inside stays hidden, and what
    // follows the group's EMC is drawn. Closing each level must not look through all the open ones.
    constexpr int kLevels = 1000000;
    std::string ops = "1 0 0 rg /OC /M BDC ";
    ops.reserve(size_t(kLevels) * 10 + 200);
    for (int k = 0; k < kLevels; ++k) ops += "/a BMC ";
    ops += "0 0 100 50 re f ";
    for (int k = 0; k < kLevels; ++k) ops += "EMC ";
    ops += "0 50 100 50 re f EMC 0 0 1 rg 0 50 100 50 re f";
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [5 0 R] /D << /OFF [5 0 R] >> >> >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R "
          "/Resources << /Properties << /M 5 0 R >> >> >>");
    b.add(streamObj("", ops));
    b.add("<< /Type /OCG /Name (Hidden) >>");
    Rendered r = render(b.build());
    CHECK(r.ok);
    CHECK(near(r.at(50, 75), 255, 255, 255, 0));  // the bottom half, drawn inside the hidden group
    CHECK(near(r.at(50, 25), 0, 0, 255, 0));      // the top half, drawn after it
}

TEST_CASE("render: lines stroked under a non-uniform transform") {
    // Under 1 0 0 0.25 cm a line 20 units wide is 20 wide across vertical runs and 5 across horizontal ones:
    // the pen is a circle in user space. A round pen of the transform's mean scale would make both 10.
    auto check = [](const Rendered& r) {
        CHECK(r.ok);
        CHECK(near(r.at(50, 50), 0, 0, 0, 3));   // the horizontal line at y 50
        CHECK(near(r.at(50, 46), 255, 255, 255, 3));  // 5 tall: 47.5 to 52.5
        CHECK(near(r.at(82, 20), 0, 0, 0, 3));   // the vertical line at x 90, 20 wide: 80 to 100
    };
    check(render(onePage("1 0 0 0.25 0 0 cm 20 w 10 200 m 75 200 l S 90 40 m 90 360 l S")));
    // The same lines in the cell of a pattern whose matrix scales the same way.
    check(render(onePage("/Pattern cs /P sc 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "",
                         {streamObj("/PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 100 400] /XStep 100 "
                                    "/YStep 400 /Matrix [1 0 0 0.25 0 0] /Resources << >>",
                                    "20 w 10 200 m 75 200 l S 90 40 m 90 360 l S")})));
}

namespace {

// A bare CFF font (not CID-keyed) of three glyphs: .notdef, an empty one, and a square (100..900 units).
const std::string kBoxCff(
    "\x01\x00\x04\x01\x00\x01\x01\x01\x04\x42\x6f\x78\x00\x01\x01\x01\x12\x1d\x00\x00\x00\x26\x11\x1d\x00\x00\x00"
    "\x00\x1d\x00\x00\x00\x3c\x12\x00\x00\x00\x00\x00\x03\x01\x01\x02\x03\x10\x0e\x0e\xef\x8b\x15\xf9\xb4\x06\xf9"
    "\xb4\x07\xfd\xb4\x06\x0e",
    60);

}  // namespace

namespace {

// A bare CFF font with StandardEncoding as its built-in encoding: .notdef (empty) and "A", a square (100..900 units).
const std::string kSquareACff(
    "\x01\x00\x04\x01\x00\x01\x01\x01\x03\x53\x71\x00\x01\x01\x01\x12\xf8\x1b\x02\xef\xef\xfa\x18\xfa\x18\x05\xb5"
    "\x0f\x8b\xce\x12\xb8\x11\x00\x01\x01\x01\x03\x53\x71\x00\x00\x00\x00\x22\x00\x02\x01\x01\x04\x11\xfa\x7c\x0e"
    "\xfa\x7c\xef\xef\x15\xf9\xb4\xf9\xb4\xfd\xb4\x06\x0e",
    67);

}  // namespace

TEST_CASE("render: a code Differences names .notdef draws nothing, not the built-in encoding's glyph") {
    auto page = [](const std::string& differences) {
        return onePage("0 g BT /F1 50 Tf 20 30 Td (A) Tj ET", "/Font << /F1 5 0 R >>", "",
                       {"<< /Type /Font /Subtype /Type1 /BaseFont /Sq /FirstChar 65 /LastChar 65 /Widths [1000] "
                        "/FontDescriptor 6 0 R" + differences + " >>",
                        "<< /Type /FontDescriptor /FontName /Sq /Flags 4 /FontBBox [0 0 1000 1000] /ItalicAngle 0 "
                        "/Ascent 1000 /Descent 0 /CapHeight 1000 /StemV 80 /FontFile3 7 0 R >>",
                        streamObj("/Subtype /Type1C", kSquareACff)});
    };
    const Rendered plain = render(page(""));  // the built-in encoding: code 65 is the square
    CHECK(plain.ok);
    CHECK(near(plain.at(45, 50), 0, 0, 0, 3));
    const Rendered notdef = render(page(" /Encoding << /Type /Encoding /Differences [65 /.notdef] >>"));
    CHECK(notdef.ok);
    CHECK_MSG(near(notdef.at(45, 50), 255, 255, 255, 3), std::to_string(G(notdef.at(45, 50))));
}

TEST_CASE("render: a name with a byte past ASCII is the same name written as the byte or as #xx") {
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", "0 0 1 rg 0 0 100 100 re f");
    for (const auto& [use, key] : {std::pair<std::string, std::string>{"/F\xe9", "/F#E9"}, {"/F#e9", "/F\xe9"}}) {
        const Rendered r = render(onePage("1 0 0 rg 0 0 100 100 re f " + use + " Do", "/XObject << " + key + " 5 0 R >>",
                                          "", {form}));
        CHECK(r.ok);
        CHECK(near(r.at(50, 50), 0, 0, 255, 3));
    }
}

TEST_CASE("render: sixty transparency groups one inside another keep the opacity of the innermost") {
    // Forms 5..63 each place the next in Multiply (a layer each); form 64 places form 65 at half opacity.
    const std::string grp = "/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency >> ";
    std::vector<std::string> objs;
    for (int i = 0; i < 59; ++i)
        objs.push_back(streamObj(grp + "/Resources << /ExtGState << /M << /BM /Multiply >> >> /XObject << /F " +
                                     std::to_string(6 + i) + " 0 R >> >>",
                                 "/M gs /F Do"));
    objs.push_back(streamObj(grp + "/Resources << /ExtGState << /A << /ca 0.5 >> >> /XObject << /F 65 0 R >> >>", "/A gs /F Do"));
    objs.push_back(streamObj(grp, "1 0 0 rg 0 0 100 100 re f 0 0 1 rg 0 0 100 100 re f"));
    const Rendered r = render(onePage("/F Do", "/XObject << /F 5 0 R >>", "", objs));
    CHECK(r.ok);
    CHECK(near(r.at(50, 50), 128, 128, 255, 3));
    CHECK((r.st.dropped & kDropGroupDepth) == 0);
}

TEST_CASE("render: dashes too fine to draw start again in every subpath") {
    // Each subpath is shorter than the first dash, so each is drawn whole (8.4.3.6): a solid band, not the
    // pattern's half coverage. One long subpath with the same dashes keeps the mean.
    std::string shortOnes;
    for (int i = 0; i < 2000; ++i) {  // side by side: each starts before the one before it ends
        char b[64];
        std::snprintf(b, sizeof b, "%.4f 50 m %.4f 50 l ", 45 + 0.005 * i, 45 + 0.005 * i + 0.0055);
        shortOnes += b;
    }
    RenderSetup big;
    big.width = 1000;  // each subpath some hundredths of a pixel long
    const Rendered r = render(onePage("0 0 1 RG 20 w [.006 .006] 0 d " + shortOnes + "S"), big);
    CHECK(r.ok);
    CHECK(near(r.at(500, 500), 0, 0, 255, 3));
    const Rendered longOne = render(onePage("0 0 1 RG 20 w [.006 .006] 0 d 30 50 m 70 50 l S"), big);
    CHECK(near(longOne.at(500, 500), 128, 128, 255, 3));
    // With a long subpath among them, the path keeps the long one's mean.
    const Rendered mixed = render(onePage("0 0 1 RG 20 w [.006 .006] 0 d 30 50 m 70 50 l " + shortOnes + "S"), big);
    CHECK(near(mixed.at(500, 500), 128, 128, 255, 3));
}

TEST_CASE("render: a CID font whose CFF is not CID-keyed maps CIDs through its CIDToGIDMap") {
    // CID 1 maps to glyph 2, the square; glyph 1 is empty.
    const std::string pdf = onePage(
        "BT /F1 50 Tf 20 30 Td <0001> Tj ET", "/Font << /F1 5 0 R >>", "",
        {"<< /Type /Font /Subtype /Type0 /BaseFont /Box /Encoding /Identity-H /DescendantFonts [6 0 R] >>",
         "<< /Type /Font /Subtype /CIDFontType0 /BaseFont /Box /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) "
         "/Supplement 0 >> /FontDescriptor 7 0 R /DW 1000 /CIDToGIDMap 9 0 R >>",
         "<< /Type /FontDescriptor /FontName /Box /Flags 4 /FontBBox [0 0 1000 1000] /ItalicAngle 0 /Ascent 1000 "
         "/Descent 0 /CapHeight 1000 /StemV 80 /FontFile3 8 0 R >>",
         streamObj("/Subtype /CIDFontType0C", kBoxCff), streamObj("", std::string("\x00\x00\x00\x02", 4))});
    Rendered r = render(pdf);
    CHECK(r.ok);
    CHECK(near(r.at(45, 50), 0, 0, 0, 3));
}

namespace {

// An OpenType file whose 'CFF ' table is keyed by CID: glyph 1 (empty) is CID 2 and glyph 2, a square from 100 to
// 900 units, is CID 300.
const std::string kBoxCidOtf(
    "\x4f\x54\x54\x4f\x00\x05\x00\x40\x00\x02\x00\x10\x43\x46\x46\x20\x00\x00\x00\x00\x00\x00\x00\x5c\x00\x00\x00"
    "\xb0\x68\x65\x61\x64\x00\x00\x00\x00\x00\x00\x01\x0c\x00\x00\x00\x36\x68\x68\x65\x61\x00\x00\x00\x00\x00\x00"
    "\x01\x44\x00\x00\x00\x24\x68\x6d\x74\x78\x00\x00\x00\x00\x00\x00\x01\x68\x00\x00\x00\x0c\x6d\x61\x78\x70\x00"
    "\x00\x00\x00\x00\x00\x01\x74\x00\x00\x00\x06\x01\x00\x04\x04\x00\x01\x04\x00\x00\x00\x01\x00\x00\x00\x04\x42"
    "\x6f\x78\x00\x01\x04\x00\x00\x00\x01\x00\x00\x00\x33\x1d\x00\x00\x01\x87\x1d\x00\x00\x01\x88\x1d\x00\x00\x00"
    "\x00\x0c\x1e\x1d\x00\x00\x01\x2d\x0c\x22\x1d\x00\x00\x00\x6d\x0f\x1d\x00\x00\x00\x76\x11\x1d\x00\x00\x00\x98"
    "\x0c\x24\x1d\x00\x00\x00\x72\x0c\x25\x00\x02\x04\x00\x00\x00\x01\x00\x00\x00\x06\x00\x00\x00\x0e\x41\x64\x6f"
    "\x62\x65\x49\x64\x65\x6e\x74\x69\x74\x79\x00\x00\x00\x00\x02\x01\x2c\x00\x00\x00\x00\x00\x03\x04\x00\x00\x00"
    "\x01\x00\x00\x00\x02\x00\x00\x00\x03\x00\x00\x00\x10\x0e\x0e\xef\xef\x15\xf9\xb4\x06\xf9\xb4\x07\xfd\xb4\x06"
    "\x0e\x00\x01\x04\x00\x00\x00\x01\x00\x00\x00\x0c\x1d\x00\x00\x00\x02\x1d\x00\x00\x00\xae\x12\x8b\x14\x00\x01"
    "\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x5f\x0f\x3c\xf5\x00\x03\x03\xe8\x00\x00\x00\x00\x00\x00\x00\x00\x00"
    "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x03\xe8\x03\xe8\x00\x00\x00\x03\x00\x02\x00\x00\x00\x00\x00\x00"
    "\x00\x01\x00\x00\x03\xe8\x00\x00\x00\x00\x03\xe8\x00\x00\x00\x00\x03\xe8\x00\x01\x00\x00\x00\x00\x00\x00\x00"
    "\x00\x00\x00\x00\x00\x00\x00\x00\x03\x03\xe8\x00\x00\x03\xe8\x00\x00\x03\xe8\x00\x64\x00\x00\x50\x00\x00\x03"
    "\x00\x00",
    380);

}  // namespace

TEST_CASE("render: a CID-keyed CFF in an OpenType file finds its glyphs through its charset") {
    // CID 300 is the square; as a glyph index it is past the end of the font.
    const std::string pdf = onePage(
        "BT /F1 50 Tf 20 30 Td <012C> Tj ET", "/Font << /F1 5 0 R >>", "",
        {"<< /Type /Font /Subtype /Type0 /BaseFont /Box /Encoding /Identity-H /DescendantFonts [6 0 R] >>",
         "<< /Type /Font /Subtype /CIDFontType0 /BaseFont /Box /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) "
         "/Supplement 0 >> /FontDescriptor 7 0 R /DW 1000 >>",
         "<< /Type /FontDescriptor /FontName /Box /Flags 4 /FontBBox [0 0 1000 1000] /ItalicAngle 0 /Ascent 1000 "
         "/Descent 0 /CapHeight 1000 /StemV 80 /FontFile3 8 0 R >>",
         streamObj("/Subtype /OpenType", kBoxCidOtf)});
    Rendered r = render(pdf);
    CHECK(r.ok);
    CHECK(near(r.at(45, 50), 0, 0, 0, 3));
}

namespace {

// An 8 x 8 grey JPEG 2000 codestream (lossless): the left half 0, the right half 255.
const std::string kHalfJ2k(
    "\xff\x4f\xff\x51\x00\x29\x00\x00\x00\x00\x00\x08\x00\x00\x00\x08\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
    "\x08\x00\x00\x00\x08\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01\x07\x01\x01\xff\x52\x00\x0c\x00\x00\x00\x01\x00"
    "\x00\x04\x04\x00\x01\xff\x5c\x00\x04\x40\x40\xff\x90\x00\x0a\x00\x00\x00\x00\x00\x47\x00\x01\xff\x93\xdf\x81"
    "\xb0\x11\x50\x42\x76\xc2\xc3\xa7\x47\x38\x06\x12\x04\xfd\x60\x00\x02\xfc\x4e\x5d\x51\xb5\x69\xfb\x11\xcd\x87"
    "\xe6\xc3\xf3\x61\xf9\xb0\xfc\xd8\x7e\x6c\x3f\x36\x1f\x9b\x0f\xcd\x87\xe6\xc3\xf3\x61\xf9\xb0\xfc\xd8\x7e\x6c"
    "\x3f\xff\xd9",
    138);

}  // namespace

TEST_CASE("render: a JPEG 2000 soft mask is decoded") {
    // A black image whose soft mask is JPEG 2000 coded: transparent on the left, opaque on the right.
    const std::string pdf = onePage(
        "q 100 0 0 100 0 0 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
        {streamObj("/Type /XObject /Subtype /Image /Width 8 /Height 8 /ColorSpace /DeviceGray /BitsPerComponent 8 "
                   "/SMask 6 0 R",
                   std::string(64, '\0')),
         streamObj("/Type /XObject /Subtype /Image /Width 8 /Height 8 /ColorSpace /DeviceGray /BitsPerComponent 8 "
                   "/Filter /JPXDecode",
                   kHalfJ2k)});
    Rendered r = render(pdf);
    CHECK(r.ok);
    CHECK(near(r.at(20, 50), 255, 255, 255, 3));
    CHECK(near(r.at(80, 50), 0, 0, 0, 3));
}

namespace {

int darkPixels(const Rendered& r) {
    int n = 0;
    for (uint32_t p : r.px) n += R(p) < 128;
    return n;
}

int rightmostInk(const Rendered& r) {
    int x1 = -1;
    for (int y = 0; y < r.h; ++y)
        for (int x = 0; x < r.w; ++x)
            if (R(r.at(x, y)) < 128) x1 = std::max(x1, x);
    return x1;
}

}  // namespace

namespace {

// A bare CFF font of two glyphs, .notdef and a square named Asmall, with the predefined Expert encoding (code
// 0x61 is Asmall there).
// A CFF font with the predefined Expert encoding, its glyph 1 (Asmall, code 'a') being 'glyph' (charstring; default an
// 800-unit square), with the global subroutines 'gsubrs' (an INDEX; default none).
std::string expertCff(std::string glyph = std::string("\xef\x8b\x15\xf9\xb4\x06\xf9\xb4\x07\xfd\xb4\x06\x0e", 13),
                      const std::string& gsubrs = std::string(2, '\0')) {
    auto index = [](const std::vector<std::string>& items) {
        std::string s{'\0', char(items.size()), '\x01', '\x01'};
        size_t off = 1;
        for (const std::string& i : items) s += char(off += i.size());
        for (const std::string& i : items) s += i;
        return s;
    };
    auto i32 = [](size_t v) { return std::string{'\x1d', '\0', '\0', char(v >> 8), char(v & 0xff)}; };
    const std::string& box = glyph;
    const std::string head("\x01\x00\x04\x01", 4), name = index({"Exp"}), strings(2, '\0');
    const std::string charset("\x00\x01\x12", 3);  // format 0: glyph 1 is SID 274, Asmall
    const std::string charstrings = index({"\x0e", box});
    const size_t topLen = 5 + 25, charsetAt = head.size() + name.size() + topLen + strings.size() + gsubrs.size();
    const size_t charstringsAt = charsetAt + charset.size(), privateAt = charstringsAt + charstrings.size();
    const std::string top = i32(charsetAt) + "\x0f" + "\x8c\x10" + i32(charstringsAt) + "\x11" + i32(0) + i32(privateAt) + "\x12";
    return head + name + index({top}) + strings + gsubrs + charset + charstrings;
}

}  // namespace

TEST_CASE("render: an embedded CFF font's built-in Expert encoding") {
    // An encoding dictionary with neither a base encoding nor differences: the font's own encoding decides, here
    // the predefined Expert encoding, where 'a' is the small capital A.
    const std::string cff = expertCff();
    const std::string pdf = onePage(
        "BT /F1 50 Tf 20 30 Td (a) Tj ET", "/Font << /F1 5 0 R >>", "",
        {"<< /Type /Font /Subtype /Type1 /BaseFont /Exp /FirstChar 97 /LastChar 97 /Widths [1000] "
         "/Encoding << /Type /Encoding /Differences [] >> /FontDescriptor 6 0 R >>",
         "<< /Type /FontDescriptor /FontName /Exp /Flags 4 /FontBBox [0 0 1000 1000] /ItalicAngle 0 /Ascent 1000 "
         "/Descent 0 /CapHeight 1000 /StemV 80 /FontFile3 7 0 R >>",
         streamObj("/Subtype /Type1C", cff)});
    Rendered r = render(pdf);
    CHECK(r.ok);
    CHECK(near(r.at(45, 50), 0, 0, 0, 3));
}

TEST_CASE("render: a glyph name holding a '#', escaped in the differences, finds its glyph") {
    // A CFF font whose only glyph besides .notdef, a square, is named "a#b", with the Standard encoding built in
    // (code 'a' is "a", which the font lacks). The differences name it with '#' escaped as 7.3.5 requires.
    auto index = [](const std::vector<std::string>& items) {
        std::string s{'\0', char(items.size()), '\x01', '\x01'};
        size_t off = 1;
        for (const std::string& i : items) s += char(off += i.size());
        for (const std::string& i : items) s += i;
        return s;
    };
    auto i32 = [](size_t v) { return std::string{'\x1d', '\0', '\0', char(v >> 8), char(v & 0xff)}; };
    const std::string head("\x01\x00\x04\x01", 4), name = index({"Hash"}), strings = index({"a#b"});
    const std::string gsubrs(2, '\0'), charset("\x00\x01\x87", 3);  // format 0: glyph 1 is SID 391, "a#b"
    const std::string charstrings = index({"\x0e", std::string("\xef\x8b\x15\xf9\xb4\x06\xf9\xb4\x07\xfd\xb4\x06\x0e", 13)});
    const size_t topLen = 5 + 23, charsetAt = head.size() + name.size() + topLen + strings.size() + gsubrs.size();
    const size_t charstringsAt = charsetAt + charset.size(), privateAt = charstringsAt + charstrings.size();
    const std::string top = i32(charsetAt) + "\x0f" + i32(charstringsAt) + "\x11" + i32(0) + i32(privateAt) + "\x12";
    const std::string cff = head + name + index({top}) + strings + gsubrs + charset + charstrings;
    const std::string pdf = onePage(
        "BT /F1 50 Tf 20 30 Td (a) Tj ET", "/Font << /F1 5 0 R >>", "",
        {"<< /Type /Font /Subtype /Type1 /BaseFont /Hash /FirstChar 97 /LastChar 97 /Widths [1000] "
         "/Encoding << /Type /Encoding /Differences [97 /a#" "23b] >> /FontDescriptor 6 0 R >>",
         "<< /Type /FontDescriptor /FontName /Hash /Flags 4 /FontBBox [0 0 1000 1000] /ItalicAngle 0 /Ascent 1000 "
         "/Descent 0 /CapHeight 1000 /StemV 80 /FontFile3 7 0 R >>",
         streamObj("/Subtype /Type1C", cff)});
    Rendered r = render(pdf);
    CHECK(r.ok);
    CHECK(near(r.at(45, 50), 0, 0, 0, 3));
}

TEST_CASE("render: a CFF glyph that runs hundreds of thousands of operations is not drawn") {
    // Global subroutines 4 to 1 each call the one below ten times; subroutine 0 pushes and drops a number ten
    // times. The square that calls subroutine 4 runs some two hundred thousand numbers and operators that draw
    // nothing: past the limit it is left out. The same square without the call is drawn.
    auto index = [](const std::vector<std::string>& items) {
        std::string s{'\0', char(items.size()), '\x01', '\x01'};
        size_t off = 1;
        for (const std::string& i : items) s += char(off += i.size());
        for (const std::string& i : items) s += i;
        return s;
    };
    std::vector<std::string> subrs;
    std::string noop;
    for (int k = 0; k < 10; ++k) noop += "\x8c\x0c\x12";  // 1 drop
    subrs.push_back(noop + "\x0b");
    for (int i = 1; i <= 4; ++i) {
        std::string calls;
        for (int k = 0; k < 10; ++k) calls += std::string{char(i - 1 - 107 + 139), '\x1d'};  // (i - 1) callgsubr
        subrs.push_back(calls + "\x0b");
    }
    const std::string square("\xef\x8b\x15\xf9\xb4\x06\xf9\xb4\x07\xfd\xb4\x06", 12);
    auto page = [&](const std::string& glyph) {
        return onePage("BT /F1 50 Tf 20 30 Td (a) Tj ET", "/Font << /F1 5 0 R >>", "",
                       {"<< /Type /Font /Subtype /Type1 /BaseFont /Exp /FirstChar 97 /LastChar 97 /Widths [1000] "
                        "/Encoding << /Type /Encoding /Differences [] >> /FontDescriptor 6 0 R >>",
                        "<< /Type /FontDescriptor /FontName /Exp /Flags 4 /FontBBox [0 0 1000 1000] /ItalicAngle 0 "
                        "/Ascent 1000 /Descent 0 /CapHeight 1000 /StemV 80 /FontFile3 7 0 R >>",
                        streamObj("/Subtype /Type1C", expertCff(glyph, index(subrs)))});
    };
    Rendered plain = render(page(square + "\x0e"));
    Rendered heavy = render(page(square + "\x24\x1d\x0e"));  // 4 callgsubr, then endchar
    CHECK(plain.ok);
    CHECK(heavy.ok);
    CHECK(near(plain.at(45, 50), 0, 0, 0, 3));
    CHECK(near(heavy.at(45, 50), 255, 255, 255, 3));
}

TEST_CASE("render: a non-embedded Type 1 font without an encoding uses StandardEncoding") {
    // Code 0xC1 is the grave accent in StandardEncoding (WinAnsi's capital A acute would ink far more); 0x9B is
    // unused and draws nothing.
    const std::string font = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>";
    Rendered grave = render(onePage("BT /F1 60 Tf 20 30 Td (\\301) Tj ET", font));
    Rendered a = render(onePage("BT /F1 60 Tf 20 30 Td (A) Tj ET", font));
    Rendered none = render(onePage("BT /F1 60 Tf 20 30 Td (\\233) Tj ET", font));
    CHECK(grave.ok && a.ok && none.ok);
    CHECK(darkPixels(grave) > 0);
    CHECK(darkPixels(grave) * 4 < darkPixels(a));
    CHECK_EQ(darkPixels(none), 0);
}

TEST_CASE("render: a space mapped to .notdef in a non-embedded font still spaces") {
    // Differences give code 32 the name .notdef: the base encoding's glyph (space) is drawn, so the line is as
    // long as without the Differences.
    auto line = [](const std::string& enc) {
        return render(onePage("BT /F1 20 Tf 5 40 Td (A A A) Tj ET",
                              "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Times-Roman " + enc + " >> >>"));
    };
    Rendered plain = line("");
    Rendered notdef = line("/Encoding << /Type /Encoding /Differences [32 /.notdef] >>");
    CHECK(plain.ok && notdef.ok);
    CHECK(rightmostInk(plain) > 40);
    CHECK_EQ(rightmostInk(notdef), rightmostInk(plain));
}

TEST_CASE("render: a non-embedded font with heavy stems gets a bold substitute") {
    // The same name and a regular weight; only StemV differs (204, as heavy faces declare, against 80).
    auto line = [](int stem) {
        return render(onePage("BT /F1 40 Tf 5 30 Td (Hmm) Tj ET", "/Font << /F1 5 0 R >>", "",
                              {"<< /Type /Font /Subtype /TrueType /BaseFont /Frutiger /FirstChar 72 /LastChar 109 "
                               "/Widths [722 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 833] "
                               "/Encoding /WinAnsiEncoding /FontDescriptor 6 0 R >>",
                               "<< /Type /FontDescriptor /FontName /Frutiger /Flags 32 /FontBBox [0 -200 1000 900] "
                               "/ItalicAngle 0 /Ascent 900 /Descent -200 /CapHeight 700 /FontWeight 400 /StemV " +
                                   std::to_string(stem) + " >>"}));
    };
    Rendered heavy = line(204), plain = line(80);
    CHECK(heavy.ok && plain.ok);
    CHECK(darkPixels(plain) > 0);
    CHECK(darkPixels(heavy) * 10 > darkPixels(plain) * 12);  // a fifth more ink at least
}

TEST_CASE("fonts: substitutes shaped like Times and Helvetica, narrow ones condensed") {
    CHECK_EQ(FontStore::substituteName("Times-Roman", 0), std::string("texgyretermes-regular"));
    CHECK_EQ(FontStore::substituteName("Helvetica-BoldOblique", 0), std::string("texgyreheros-bolditalic"));
    CHECK_EQ(FontStore::substituteName("ArialNarrow-Bold", 0), std::string("texgyreheroscn-bold"));
    CHECK_EQ(FontStore::substituteName("Courier", 0), std::string("LiberationMono-Regular"));
    // Heavy faces: Impact (condensed), the descriptor's ForceBold flag, or heavy stems.
    CHECK_EQ(FontStore::substituteName("Impact", 32), std::string("texgyreheroscn-bold"));
    CHECK_EQ(FontStore::substituteName("Frutiger", 32 | 1 << 18), std::string("texgyreheros-bold"));
    CHECK_EQ(FontStore::substituteName("Frutiger", 32, true), std::string("texgyreheros-bold"));
    // A font folder holding only the Liberation fonts still serves every style.
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "leyenda-liberation-only";
    fs::create_directories(dir);
    fs::copy_file(fs::path(LEYENDA_TEST_FONT_DIR) / "LiberationSerif-Regular.ttf", dir / "LiberationSerif-Regular.ttf",
                  fs::copy_options::overwrite_existing);
    FontStore fonts(dir.string());
    CHECK(fonts.hasSubstitute("texgyretermes-regular"));
    fs::remove_all(dir);
}

TEST_CASE("render: text in a clipping render mode clips what follows until Q") {
    // A tall "I" in mode 7 (clip only): the blue page fill after it shows only inside the letter's stem, and
    // not at all after Q. Mode 4 also fills the letter itself.
    const std::string font = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>";
    Rendered plain = render(onePage("BT /F1 90 Tf 40 10 Td (I) Tj ET", font));
    int sx0 = -1, sx1 = -1;  // the stem's columns, from the ink of a plain "I"
    for (int x = 0; x < plain.w; ++x)
        if (R(plain.at(x, 50)) < 128) { if (sx0 < 0) sx0 = x; sx1 = x; }
    CHECK(sx0 > 0);
    const int mid = (sx0 + sx1) / 2;
    Rendered r = render(onePage("q BT /F1 90 Tf 7 Tr 40 10 Td (I) Tj ET 0 0 1 rg 0 0 100 100 re f Q 1 0 0 rg 0 0 10 10 re f", font));
    CHECK(r.ok);
    CHECK(near(r.at(mid, 50), 0, 0, 255, 3));     // inside the letter
    CHECK(near(r.at(80, 50), 255, 255, 255, 3));  // outside it
    CHECK(near(r.at(5, 95), 255, 0, 0, 3));       // after Q: no clip
    Rendered m4 = render(onePage("q 0 1 0 rg BT /F1 90 Tf 4 Tr 40 10 Td (I) Tj ET 0 0 1 rg 0 0 100 50 re f Q", font));
    CHECK(near(m4.at(mid, 30), 0, 255, 0, 3));   // the letter, filled green, above the blue
    CHECK(near(m4.at(mid, 75), 0, 0, 255, 3));   // the blue, inside the letter
    CHECK(near(m4.at(80, 75), 255, 255, 255, 3));
    // A text object in clip mode that shows no glyph, or only spaces, does not clip; a space with a letter adds nothing.
    for (const char* show : {"()", "(   )", "[(  ) -200 ( )]"}) {
        const std::string op = show[0] == '[' ? " TJ" : " Tj";
        Rendered none = render(onePage("q BT /F1 90 Tf 7 Tr 40 10 Td " + (show + op) + " ET 0 0 1 rg 0 0 100 100 re f Q", font));
        CHECK(near(none.at(50, 50), 0, 0, 255, 0) && near(none.at(3, 3), 0, 0, 255, 0));
    }
    // A letter whose glyph is missing its outline still clips: to nothing, as does one beside spaces.
    std::string cmap, post;
    be16(cmap, 0); be16(cmap, 1); be16(cmap, 3); be16(cmap, 1); be32(cmap, 12);
    cmap += cmapFormat4({{0x20, 0}, {0x41, 0}, {0x42, 1}});
    be32(post, 0x30000); be32(post, 0); be16(post, 0); be16(post, 0); be32(post, 0);
    for (int i = 0; i < 4; ++i) be32(post, 0);
    const std::string ttf = squareTrueType(2, 1, cmap, post);
    for (const bool letter : {false, true}) {
        Rendered lost = render(onePage(std::string("q BT /F1 90 Tf 7 Tr 40 10 Td (") + (letter ? " A " : "  ") + ") Tj ET 0 0 1 rg 0 0 100 100 re f Q",
                                       "/Font << /F1 5 0 R >>", "",
                                       {"<< /Type /Font /Subtype /TrueType /BaseFont /AAAAAA+Sq /FirstChar 32 /LastChar 32 /Widths [1000] "
                                        "/Encoding /WinAnsiEncoding /FontDescriptor 6 0 R >>",
                                        "<< /Type /FontDescriptor /FontName /AAAAAA+Sq /Flags 32 /FontBBox [0 0 1000 900] /ItalicAngle 0 "
                                        "/Ascent 900 /Descent 0 /CapHeight 900 /StemV 80 /FontFile2 7 0 R >>",
                                        streamObj("/Length1 " + std::to_string(ttf.size()), ttf)}));
        CHECK(near(lost.at(50, 50), letter ? 255 : 0, letter ? 255 : 0, 255, 0));
    }
    Rendered both = render(onePage("q BT /F1 90 Tf 7 Tr 40 10 Td (I ) Tj ET 0 0 1 rg 0 0 100 100 re f Q", font));
    CHECK(near(both.at(mid, 50), 0, 0, 255, 3) && near(both.at(80, 50), 255, 255, 255, 3));
}

TEST_CASE("render: a page box with no area is ignored") {
    // MediaBox [0 0 0 0] on the page: the inherited one (here the default, US Letter) is used, and the crop box,
    // as empty, with it.
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 0 0] /CropBox [0 0 0 0] /Contents 4 0 R >>");
    b.add(streamObj("", "0 0 1 rg 0 0 612 792 re f"));
    RenderSetup rs;
    rs.width = 612;
    Rendered r = render(b.build(), rs);
    CHECK(r.ok);
    CHECK_EQ(r.w, 612);
    CHECK_EQ(r.h, 792);
    CHECK(near(r.at(300, 400), 0, 0, 255, 3));
}

TEST_CASE("render: outside its group's box an alpha soft mask is its transfer function of 0") {
    // The mask group covers 10..20 only; /TR maps alpha 0 to 0.5, so the blue page fill shows at half strength
    // everywhere else, and fully over the group.
    const std::string pdf = onePage(
        "q /GS gs 0 0 1 rg 0 0 100 100 re f Q", "/ExtGState << /GS 5 0 R >>", "",
        {"<< /Type /ExtGState /SMask << /Type /Mask /S /Alpha /G 6 0 R /TR << /FunctionType 2 /Domain [0 1] "
         "/C0 [0.5] /C1 [1] /N 1 >> >> >>",
         streamObj("/Type /XObject /Subtype /Form /BBox [10 10 20 20] /Group << /S /Transparency >>",
                   "10 10 10 10 re f")});
    Rendered r = render(pdf);
    CHECK(r.ok);
    CHECK(near(r.at(15, 85), 0, 0, 255, 3));
    CHECK(near(r.at(60, 40), 127, 127, 255, 3));
}

TEST_CASE("render: a function of more outputs than any colour space takes is read as far as they go") {
    // C0 and C1 may hold any number of values; the first three are the colour, from red to blue.
    std::string more;
    for (int i = 0; i < 400; ++i) more += " 0.5";
    const std::string fn = "<< /FunctionType 2 /Domain [0 1] /N 1 /C0 [1 0 0" + more + "] /C1 [0 0 1" + more + "] >>";
    const std::string joined = "<< /FunctionType 3 /Domain [0 1] /Bounds [] /Encode [0 1] /Functions [" + fn + "] >>";
    for (const std::string& f : {fn, joined}) {
        const Rendered r = render(onePage("/S sh", "/Shading << /S << /ShadingType 2 /ColorSpace /DeviceRGB "
                                          "/Coords [0 0 100 0] /Function " + f + " >> >>"));
        CHECK(r.ok);
        CHECK(near(r.at(5, 50), 241, 0, 14, 6));
        CHECK(near(r.at(95, 50), 11, 0, 244, 6));
    }
    // As a tint transform.
    const Rendered t = render(onePage("/C cs 1 scn 0 0 100 100 re f", "/ColorSpace << /C [/Separation /T /DeviceRGB " + fn + "] >>"));
    CHECK(t.ok);
    CHECK(near(t.at(50, 50), 0, 0, 255, 3));
}

TEST_CASE("render: a soft mask whose transfer function has many outputs goes by the first") {
    std::string more;
    for (int i = 0; i < 31; ++i) more += " 0";
    const Rendered r = render(onePage(
        "q /GS gs 0 0 1 rg 0 0 100 100 re f Q", "/ExtGState << /GS 5 0 R >>", "",
        {"<< /Type /ExtGState /SMask << /Type /Mask /S /Alpha /G 6 0 R /TR << /FunctionType 2 /Domain [0 1] "
         "/C0 [0.5" + more + "] /C1 [1" + more + "] /N 1 >> >> >>",
         streamObj("/Type /XObject /Subtype /Form /BBox [10 10 20 20] /Group << /S /Transparency >>",
                   "10 10 10 10 re f")}));
    CHECK(r.ok);
    CHECK(near(r.at(15, 85), 0, 0, 255, 3));
    CHECK(near(r.at(60, 40), 127, 127, 255, 3));
}

TEST_CASE("render: the background of a shading pattern in a space of many inks") {
    // Twelve inks, of which the last is blue; the gradient covers the left half and the background the rest.
    std::string names, domain, zeros;
    for (int i = 0; i < 12; ++i) names += " /I" + std::to_string(i), domain += " 0 1";
    for (int i = 0; i < 11; ++i) zeros += " 0";
    std::string drop = "{ 12 1 roll";
    for (int i = 0; i < 11; ++i) drop += " pop";
    const Rendered r = render(onePage(
        "/Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "",
        {"<< /PatternType 2 /Shading << /ShadingType 2 /ColorSpace [/DeviceN [" + names + "] /DeviceRGB 6 0 R] "
         "/Coords [0 0 50 0] /Background [" + zeros + " 1] /Function << /FunctionType 2 /Domain [0 1] /N 1 "
         "/C0 [" + zeros + " 0] /C1 [" + zeros + " 0] >> >> >>",
         streamObj("/FunctionType 4 /Domain [" + domain + "] /Range [0 1 0 1 0 1]", drop + " 1 exch sub dup 1 }")}));
    CHECK(r.ok);
    CHECK(near(r.at(25, 50), 255, 255, 255, 3));
    CHECK(near(r.at(75, 50), 0, 0, 255, 3));
}

TEST_CASE("render: a list of functions takes as many inputs as the one that takes most") {
    // The tint of a single ink through a function of two inputs is not a tint transform: drawn as grey.
    const std::string one = "<< /FunctionType 2 /Domain [0 1] /N 1 /C0 [0] /C1 [1] >>";
    const Rendered r = render(onePage("100 0 0 100 0 0 cm /I Do", "/XObject << /I 5 0 R >>", "",
        {streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /BitsPerComponent 8 "
                   "/ColorSpace [/Separation /T /DeviceRGB [6 0 R " + one + " " + one + "]]", "\xff"),
         streamObj("/FunctionType 4 /Domain [0 1 0 1] /Range [0 1]", "{ add }")}));
    CHECK(r.ok);
    CHECK(near(r.at(50, 50), 0, 0, 0, 3));
}

// A DeviceN space of n inks through the function 'fn', and that function: the last ink alone counts, white to blue.
static std::string lastInkSpace(int n, const std::string& fn) {
    std::string s = "[/DeviceN [";
    for (int i = 0; i < n; ++i) s += "/I" + std::to_string(i) + " ";
    return s + "] /DeviceRGB " + fn + "]";
}
static std::string lastInkFunction(int n) {
    std::string domain, code = "{ " + std::to_string(n) + " 1 roll";
    for (int i = 0; i < n; ++i) domain += "0 1 ";
    for (int i = 1; i < n; ++i) code += " pop";
    return streamObj("/FunctionType 4 /Domain [" + domain + "] /Range [0 1 0 1 0 1]", code + " 1 exch sub dup 1 }");
}

TEST_CASE("render: fills and images of up to thirty-two inks") {
    for (int n : {16, 17, 20, 32}) {
        const std::string cs = lastInkSpace(n, "5 0 R");
        std::string ops, px = std::string(size_t(n - 1), '\0') + '\xff';
        for (int i = 1; i < n; ++i) ops += "0 ";
        // Two rows with a predictor: the first from the pixel on the left, the second from the one above.
        const std::string rows = '\x01' + px + std::string(size_t(n), '\0') + '\x02' + std::string(size_t(2 * n), '\0');
        const std::string head = "/Type /XObject /Subtype /Image /Width 2 /Height 2 /BitsPerComponent 8 /ColorSpace " + cs;
        const Rendered r = render(onePage(
            "/C cs " + ops + "1 scn 0 0 30 100 re f q 30 0 0 100 30 0 cm /I Do Q q 40 0 0 100 60 0 cm /J Do Q",
            "/ColorSpace << /C " + cs + " >> /XObject << /I 6 0 R /J 7 0 R >>", "",
            {lastInkFunction(n), streamObj(head, px + px + px + px),
             streamObj(head + " /Filter /FlateDecode /DecodeParms << /Predictor 15 /Colors " + std::to_string(n) + " /Columns 2 >>",
                       zlibCompress(rows))}));
        CHECK(r.ok);
        for (int x : {15, 45, 70, 90})
            for (int y : {20, 80}) CHECK(near(r.at(x, y), 0, 0, 255, 3));
    }
}

TEST_CASE("render: meshes of many inks") {
    for (int n : {8, 9, 20, 32}) {
        const std::string blue = std::string(size_t(n - 1), '\0') + '\xff';
        std::string dec = "/Decode [0 100 0 100";
        for (int i = 0; i < n; ++i) dec += " 0 1";
        const std::string head = "/ColorSpace " + lastInkSpace(n, "5 0 R") + " /BitsPerCoordinate 8 /BitsPerComponent 8 /BitsPerFlag 8 " + dec + "]";
        auto at = [](int x, int y) { return std::string{char(x), char(y)}; };
        std::string tri, lattice, coons(1, '\0');
        for (const std::string& p : {at(0, 0), at(255, 0), at(0, 255), at(255, 0), at(0, 255), at(255, 255)}) tri += '\0' + p + blue;
        for (const std::string& p : {at(0, 0), at(255, 0), at(0, 255), at(255, 255)}) lattice += p + blue;
        for (const std::string& p : {at(0, 0), at(0, 85), at(0, 170), at(0, 255), at(85, 255), at(170, 255), at(255, 255),
                                     at(255, 170), at(255, 85), at(255, 0), at(170, 0), at(85, 0)}) coons += p;
        coons += blue + blue + blue + blue;
        for (const std::string& sh : {streamObj("/ShadingType 4 " + head, tri), streamObj("/ShadingType 5 /VerticesPerRow 2 " + head, lattice),
                                      streamObj("/ShadingType 6 " + head, coons)}) {
            const Rendered r = render(onePage("/S sh", "/Shading << /S 6 0 R >>", "", {lastInkFunction(n), sh}));
            CHECK(r.ok);
            for (int x : {10, 50, 90})
                for (int y : {12, 52, 92}) CHECK(near(r.at(x, y), 0, 0, 255, 3));
        }
    }
}

TEST_CASE("render: a gradient whose function asks for very many inputs is not drawn") {
    std::string domain, size;
    for (int i = 0; i < 18; ++i) domain += "0 1 ", size += "1 ";
    const Rendered r = render(onePage("/S sh", "/Shading << /S << /ShadingType 2 /ColorSpace /DeviceGray /Coords [0 0 100 0] "
                                      "/Function 5 0 R >> >>", "",
        {streamObj("/FunctionType 0 /Domain [" + domain + "] /Range [0 1] /Size [" + size + "] /BitsPerSample 8", "0")}));
    CHECK(r.ok);
    CHECK(near(r.at(50, 50), 255, 255, 255, 1));
}

TEST_CASE("render: a TrueType glyph name nothing defines falls back to the code's ToUnicode text") {
    // Code 0x41 is named "g9999" (neither a standard name nor in the font) and its ToUnicode text is "B": the
    // font's Unicode cmap gives the B, as plain text "B" draws it.
    const std::string ttf = fileBytes(std::string(LEYENDA_TEST_FONT_DIR) + "/LiberationSans-Regular.ttf");
    CHECK(!ttf.empty());
    const std::string cmap =
        "/CIDInit /ProcSet findresource begin 12 dict begin begincmap /CMapName /T def /CMapType 2 def "
        "1 begincodespacerange <00> <FF> endcodespacerange 1 beginbfchar <41> <0042> endbfchar endcmap "
        "CMapName currentdict /CMap defineresource pop end end";
    auto page = [&](const std::string& text, const std::string& extra) {
        return render(onePage("BT /F1 60 Tf 20 30 Td (" + text + ") Tj ET", "/Font << /F1 5 0 R >>", "",
                              {"<< /Type /Font /Subtype /TrueType /BaseFont /Sans /FirstChar 65 /LastChar 66 "
                               "/Widths [667 667] /FontDescriptor 6 0 R " + extra + " >>",
                               "<< /Type /FontDescriptor /FontName /Sans /Flags 32 /FontBBox [0 -200 1000 900] "
                               "/ItalicAngle 0 /Ascent 900 /Descent -200 /CapHeight 700 /StemV 80 /FontFile2 7 0 R >>",
                               streamObj("/Length1 " + std::to_string(ttf.size()), ttf), streamObj("", cmap)}));
    };
    Rendered named = page("A", "/Encoding << /Type /Encoding /BaseEncoding /WinAnsiEncoding /Differences [65 /g9999] >> "
                               "/ToUnicode 8 0 R");
    Rendered b = page("B", "/Encoding /WinAnsiEncoding");
    CHECK(named.ok && b.ok);
    CHECK(darkPixels(b) > 0);
    CHECK(named.px == b.px);
}

TEST_CASE("render: a non-embedded ZapfDingbats draws its dingbats at its standard widths") {
    const std::string zd = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /ZapfDingbats >> /F2 << /Type /Font "
                           "/Subtype /Type1 /BaseFont /ZapfDingbats /Encoding << /Differences [65 /a20] >> >> >>";
    // The check mark (code 4) and the black circle (code l) advance by their standard widths, 846 and 791.
    Rendered both = render(onePage("BT /F1 40 Tf 5 30 Td (4l) Tj ET", zd));
    Rendered apart = render(onePage("BT /F1 40 Tf 5 30 Td (4) Tj 33.84 0 Td (l) Tj ET", zd));
    CHECK(both.ok && apart.ok);
    CHECK(darkPixels(both) > 100);
    CHECK(both.px == apart.px);
    // The glyph is the dingbat, not the letter of a text font: the circle fills its centre.
    Rendered circle = render(onePage("BT /F1 60 Tf 20 20 Td (l) Tj ET", zd));
    Rendered letter = render(onePage("BT /F1 60 Tf 20 20 Td (l) Tj ET",
                                     "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>"));
    CHECK(darkPixels(circle) > 2 * darkPixels(letter));
    // A glyph name of the font's own selects the same glyph as its code.
    Rendered byName = render(onePage("BT /F2 40 Tf 5 30 Td (A) Tj ET", zd));
    Rendered byCode = render(onePage("BT /F1 40 Tf 5 30 Td (4) Tj ET", zd));
    CHECK(byName.px == byCode.px);
    // The circled digits (codes AC-B5, B6-D3) come from the second symbol font.
    Rendered one = render(onePage("BT /F1 60 Tf 20 20 Td <AC> Tj ET", zd));
    Rendered neg = render(onePage("BT /F1 60 Tf 20 20 Td <B6> Tj ET", zd));
    CHECK(darkPixels(one) > 50);
    CHECK(darkPixels(neg) > 2 * darkPixels(one));
}

TEST_CASE("render: a non-embedded ZapfDingbats draws the check mark in the box of its standard glyph") {
    // a20 (code 4) at 80 points from (5, 20): its standard box, 35 -14 811 705 thousandths, from x 7.8 to 69.9 and
    // y 18.9 to 76.4 (page 100 high: rows 23.6 to 81.1 from the top).
    const std::string zd = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /ZapfDingbats >> >>";
    Rendered r = render(onePage("BT /F1 80 Tf 5 20 Td (4) Tj ET", zd));
    CHECK(r.ok);
    int x0 = r.w, y0 = r.h, x1 = -1, y1 = -1;
    for (int y = 0; y < r.h; ++y)
        for (int x = 0; x < r.w; ++x)
            if (G(r.at(x, y)) < 128) x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
    CHECK_MSG(std::abs(x0 - 8) <= 2, "left " + std::to_string(x0));
    CHECK_MSG(std::abs(x1 - 69) <= 2, "right " + std::to_string(x1));
    CHECK_MSG(std::abs(y0 - 24) <= 2, "top " + std::to_string(y0));
    CHECK_MSG(std::abs(y1 - 80) <= 2, "bottom " + std::to_string(y1));
}

TEST_CASE("render: a code a standard font has no glyph for advances by .notdef, as wide as its space") {
    // Code 1 has no glyph in Helvetica, Times-Roman or Courier: it moves the next glyph by 278, 250 or 600.
    const struct {
        const char* font;
        const char* by;
    } fonts[] = {{"Helvetica", "11.12"}, {"Times-Roman", "10"}, {"Courier", "24"}};
    for (const auto& f : fonts) {
        const std::string res = std::string("/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /") + f.font + " >> >>";
        Rendered after = render(onePage("BT /F1 40 Tf 5 30 Td (\\001H) Tj ET", res));
        Rendered moved = render(onePage(std::string("BT /F1 40 Tf 5 30 Td ") + f.by + " 0 Td (H) Tj ET", res));
        CHECK(after.ok && moved.ok);
        CHECK(darkPixels(after) > 50);
        CHECK(after.px == moved.px);
    }
}

TEST_CASE("render: a glyph the substitute font lacks draws nothing") {
    // An ideograph named in a non-embedded ZapfDingbats: its substitute has none, and draws no box for it.
    Rendered r = render(onePage("BT /F1 60 Tf 20 20 Td (A) Tj ET",
                                "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /ZapfDingbats "
                                "/Encoding << /Differences [65 /uni4E00] >> >> >>"));
    CHECK(r.ok);
    CHECK_EQ(darkPixels(r), 0);
}

TEST_CASE("render: a non-embedded Symbol font draws its own characters at its standard widths") {
    const std::string sym = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Symbol >> >>";
    const std::string times = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Times-Roman >> >>";
    // alpha (code a) advances by its standard width, 631; it is not the Latin a.
    Rendered both = render(onePage("BT /F1 40 Tf 5 30 Td (ab) Tj ET", sym));
    Rendered apart = render(onePage("BT /F1 40 Tf 5 30 Td (a) Tj 25.24 0 Td (b) Tj ET", sym));
    Rendered latin = render(onePage("BT /F1 40 Tf 5 30 Td (ab) Tj ET", times));
    CHECK(both.ok && apart.ok);
    CHECK(darkPixels(both) > 100);
    CHECK(both.px == apart.px);
    CHECK(both.px != latin.px);
    // A mathematical symbol the serif substitute lacks (for all, code 22) comes from the second one.
    Rendered forall = render(onePage("BT /F1 60 Tf 20 20 Td <22> Tj ET", sym));
    CHECK(darkPixels(forall) > 50);
    // A code the font does not use draws nothing (not the WinAnsi character).
    Rendered unused = render(onePage("BT /F1 60 Tf 20 20 Td <86> Tj ET", sym));
    CHECK_EQ(darkPixels(unused), 0);
}

TEST_CASE("render: a Symbol bracket piece spans its standard extent, so that stacked pieces join") {
    // The left parenthesis extender (code E7) spans -0.079 to 0.925 em: at 50 pt on the baseline y = 20, from
    // y = 16 to 66 (rows 84 down to 34 of the 100-pixel page).
    const std::string sym = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Symbol >> >>";
    Rendered r = render(onePage("BT /F1 50 Tf 30 20 Td <E7> Tj ET", sym));
    CHECK(r.ok);
    int top = -1, bottom = -1;
    for (int y = 0; y < r.h; ++y)
        for (int x = 0; x < r.w; ++x)
            if (R(r.at(x, y)) < 128) {
                if (top < 0) top = y;
                bottom = y;
            }
    CHECK(std::abs(top - 34) <= 1);
    CHECK(std::abs(bottom - 83) <= 1);
}

TEST_CASE("render: a large run-length coded indexed image, reduced, with a colour key") {
    // 1600 x 800 samples (over the size from which reduced images stream their rows), Flate over RunLength:
    // the left half index 0 (black), the right half index 1 (white), keyed out over a red page.
    const int w = 1600, h = 800;
    std::string runs;
    auto run = [&](uint8_t v, int n) {
        for (; n > 0; n -= 128) {
            const int k = std::min(n, 128);
            runs += char(257 - k);
            runs += char(v);
        }
    };
    for (int y = 0; y < h; ++y) {
        run(0, w / 2);
        run(1, w / 2);
    }
    runs += '\x80';
    Rendered r = render(onePage(
        "1 0 0 rg 0 0 100 100 re f q 100 0 0 100 0 0 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
        {streamObj("/Type /XObject /Subtype /Image /Width " + std::to_string(w) + " /Height " + std::to_string(h) +
                       " /ColorSpace [/Indexed /DeviceRGB 1 <000000FFFFFF>] /BitsPerComponent 8 /Mask [1 1] "
                       "/Filter [/FlateDecode /RunLengthDecode]",
                   zlibCompress(runs))}));
    CHECK(r.ok);
    CHECK(near(r.at(25, 50), 0, 0, 0, 3));
    CHECK(near(r.at(75, 50), 255, 0, 0, 3));
}

TEST_CASE("render: overprint is simulated only when it can change the page") {
    auto page = [](const std::string& content, const std::string& extra = "") {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << /ExtGState << "
              "/O << /OP true /op true /OPM 1 >> /O0 << /OP true /OPM 0 >> >> /ColorSpace << /Gold [/Separation /Gold /DeviceCMYK 5 0 R] >> "
              ">> >>");
        b.add(streamObj("", content + extra));
        b.add("<< /FunctionType 2 /Domain [0 1] /C0 [0 0 0 0] /C1 [0 0.2 0.9 0.1] /N 1 >>");
        return separate(b.build());
    };
    // Black overprinted (mode 1) over white, grey and black: the inks it leaves (C, M, Y) are marked nowhere.
    const std::string black = "0 0 0 0 k 0 0 100 100 re f 0.5 g 10 10 40 40 re f 0 G 4 w 2 2 96 96 re S "
                              "/O gs 0 0 0 1 k 20 20 60 60 re f 0 0 0 1 K 50 50 m 90 90 l S ";
    CHECK(!page(black).overprint);
    CHECK(!page("1 0 0 0 k 0 0 50 50 re f /O0 gs 0 0 0 1 k 20 20 60 60 re f").overprint);  // mode 0: all four
    CHECK(page(black, "q 1 0 0 0 k 0 0 0 RG 0 0 30 30 re f Q").overprint);  // cyan marked somewhere
    CHECK(page("0.2 0.6 0.3 rg 0 0 50 50 re f /O gs 0 0 0 1 k 20 20 60 60 re f").overprint);  // RGB colour
    CHECK(page("/Gold cs 1 scn 0 0 50 50 re f /O gs 0 g 20 20 60 60 re f").overprint);  // a spot ink below
    CHECK(!page("/O gs 0 0 0 1 k 0 0 100 100 re f 0 0 0 0 k 0 0 1 0 k").overprint);   // nothing marks C, M, Y
}

TEST_CASE("render: a Type 3 glyph is drawn whole beyond its font's FontBBox") {
    // FontBBox [0 0 1000 1000] (type3Page), the glyph 0 -1000 to 1000 2000: drawn whole at any band height.
    for (int band : {8, 64}) {
        RenderSetup rs;
        rs.bandH = band;
        Rendered r = render(type3Page("BT /F1 20 Tf 10 40 Td (a) Tj ET", "1000 0 d0 1 0 0 rg 0 -1000 1000 3000 re f"), rs);
        CHECK(r.ok);
        CHECK(near(r.at(20, 50), 255, 0, 0));    // inside FontBBox
        CHECK(near(r.at(20, 75), 255, 0, 0));    // below it
        CHECK(near(r.at(20, 25), 255, 0, 0));    // above it
        CHECK(near(r.at(20, 10), 255, 255, 255));
        CHECK(near(r.at(40, 50), 255, 255, 255));
    }
}

TEST_CASE("render: a glyph reaching far beyond an em from its origin is drawn whole in short bands") {
    // An embedded CFF glyph 800 wide from y -1000 to 3000 units (4 em tall), at 10 units on a 100 unit page.
    const std::string tall("\xef\xfe\x7c\x15\xf9\xb4\x06\x1c\x0f\xa0\x07\xfd\xb4\x06\x0e", 15);
    const std::string pdf = onePage(
        "BT /F1 10 Tf 20 40 Td (a) Tj ET", "/Font << /F1 5 0 R >>", "",
        {"<< /Type /Font /Subtype /Type1 /BaseFont /Exp /FirstChar 97 /LastChar 97 /Widths [1000] "
         "/Encoding << /Type /Encoding /Differences [] >> /FontDescriptor 6 0 R >>",
         "<< /Type /FontDescriptor /FontName /Exp /Flags 4 /FontBBox [0 -1000 1000 3000] /ItalicAngle 0 "
         "/Ascent 1000 /Descent 0 /CapHeight 1000 /StemV 80 /FontFile3 7 0 R >>",
         streamObj("/Subtype /Type1C", expertCff(tall))});
    for (int band : {8, 64}) {
        RenderSetup rs;
        rs.bandH = band;
        Rendered r = render(pdf, rs);
        CHECK(r.ok);
        CHECK(near(r.at(25, 33), 0, 0, 0, 3));   // 2.7 em above the baseline
        CHECK(near(r.at(25, 55), 0, 0, 0, 3));
        CHECK(near(r.at(25, 68), 0, 0, 0, 3));   // 0.8 em below it
        CHECK(near(r.at(25, 25), 255, 255, 255, 3));
    }
}

TEST_CASE("render: malformed operands skip their operator") {
    // c with two numbers is skipped (no curve to the origin); m with four uses the last two; "0.5.9" is one
    // malformed token, not two operands for the next operator: the g it precedes is skipped.
    Rendered r = render(onePage("0.5 g 0.5.9 g 7 7 10 60 m 90 60 l 5 6 c 90 90 l 10 90 l h f "
                                "0 1 0 rg 0 0 1 RG 20 20 m 1 2 3 4 5 6 7 8 30 30 l 40 x 20 l S"));
    CHECK(r.ok);
    CHECK(near(r.at(50, 25), 128, 128, 128, 3));   // the grey rectangle
    CHECK(near(r.at(5, 95), 255, 255, 255, 3));    // nothing drawn towards the origin
    CHECK(near(r.at(50, 50), 255, 255, 255, 3));
}

TEST_CASE("render: a Type 3 glyph made again in a wider frame keeps its images") {
    // An image glyph far outside FontBBox [0 0 1000 1000], drawn twice: the glyph is made again in a frame that
    // holds it, and the image's matrix is looked up afresh.
    const std::string glyph = "1000 0 d0 q 1000 0 0 3000 0 -1000 cm BI /W 1 /H 1 /BPC 8 /CS /G ID \x40 EI Q";
    Rendered r = render(type3Page("BT /F1 20 Tf 10 40 Td (aa) Tj ET", glyph));
    CHECK(r.ok);
    CHECK(near(r.at(20, 75), 0x40, 0x40, 0x40, 3));  // below FontBBox
    CHECK(near(r.at(40, 25), 0x40, 0x40, 0x40, 3));  // the second glyph, above it
    CHECK(near(r.at(80, 50), 255, 255, 255, 3));
}

TEST_CASE("render: an inline image in ASCII base-85 ends at its end-of-data marker") {
    // The data holds a line break, then "EI(((" (base-85 digits: bytes 71 7a 45 d5), which looks like the end of
    // the image followed by content; the image really ends at "~>". A red square follows it.
    Rendered r = render(onePage("q 100 0 0 50 0 50 cm BI /W 4 /H 1 /BPC 8 /CS /G /F /A85 ID\nEI(((~> EI Q "
                                "1 0 0 rg 0 0 50 50 re f"));
    CHECK(r.ok);
    CHECK(near(r.at(25, 75), 255, 0, 0, 3));  // the square
    CHECK(near(r.at(12, 25), 0x71, 0x71, 0x71, 8));  // the samples' centres
    CHECK(near(r.at(62, 25), 0x45, 0x45, 0x45, 8));
    CHECK(near(r.at(87, 25), 0xd5, 0xd5, 0xd5, 8));
}

TEST_CASE("render: an LZW inline image ends at its end-of-data code") {
    // A red LZW image over the page, then a comment holding a byte outside ASCII after its EI, then a blue
    // square: the square is drawn. Both code-width changes, with abbreviated and full key names.
    std::string red;
    for (int k = 0; k < 64; ++k) red += std::string("\xff\0\0", 3);
    const struct {
        int early;
        const char* keys;
    } cases[] = {{1, "/F /LZW"}, {1, "/F [/LZW] /DP [<< /EarlyChange 1 >>]"},
                 {0, "/F /LZW /DP << /EarlyChange 0 >>"}, {0, "/Filter /LZWDecode /DecodeParms << /EarlyChange 0 >>"}};
    for (const auto& k : cases) {
        const std::string ops = std::string("q 100 0 0 100 0 0 cm BI /W 8 /H 8 /BPC 8 /CS /RGB ") + k.keys + " ID " +
                                leyenda::test::lzwEncode(red, k.early) + " EI %\xf1\n Q\n0 0 1 rg 20 20 60 60 re f";
        Rendered r = render(onePage(ops));
        CHECK_MSG(r.ok, k.keys);
        CHECK_MSG(near(r.at(50, 50), 0, 0, 255, 3), k.keys);  // the square
        CHECK_MSG(near(r.at(5, 5), 255, 0, 0, 3), k.keys);    // the image
    }
}

TEST_CASE("render: small round dots cover the area of their discs") {
    // 400 zero-length round-capped strokes 1.6 units wide (1.6 px), 2 units apart: each a disc of 2.01 px, half
    // of the 40 x 40 px they sit in. A disc this small is drawn as a polygon of few vertices (a diamond covers
    // 36% less); its vertices are pushed out so that it covers the disc's area. Both thin-line modes alike, as
    // the dots are wider than a pixel.
    std::string ops = "0 G 1.6 w 1 J\n";
    for (int i = 0; i < 20; ++i)
        for (int j = 0; j < 20; ++j) {
            const std::string x = std::to_string(11 + 2 * i), y = std::to_string(11 + 2 * j);
            ops += x + " " + y + " m " + x + " " + y + " l S\n";
        }
    for (bool full : {true, false}) {
        RenderSetup rs;
        rs.thinFull = full;
        Rendered r = render(onePage(ops), rs);
        CHECK(r.ok);
        double sum = 0;
        for (int y = 50; y < 90; ++y)
            for (int x = 10; x < 50; ++x) sum += R(r.at(x, y));
        const double mean = sum / 1600;
        CHECK_MSG(std::fabs(mean - 255 * (1 - 0.50265)) <= 3, std::to_string(mean));
    }
}

TEST_CASE("render: dotted lines of tiny round-capped dashes on thin strokes") {
    // 0.5 wide (half a pixel at 100 px), round caps, dashes of 0 / 0.001 / 0.1 every 1.77: the caps are the dots,
    // so the dots are there whatever the dashes' length.
    auto ink = [](const std::string& dash, bool thinFull) {
        RenderSetup rs;
        rs.width = 200;
        rs.thinFull = thinFull;
        Rendered r = render(onePage("0.5 w 1 J [" + dash + " 1.77] 0 d 10 10 80 80 re S"), rs);
        double sum = 0;
        for (uint32_t p : r.px) sum += 255 - double(p & 0xff);
        return sum;
    };
    for (bool full : {false, true}) {
        const double dots = ink("0", full);
        CHECK(dots > 0);
        CHECK(std::fabs(ink("0.001", full) - dots) < 0.05 * dots);
        const double longer = ink("0.1", full);  // dots plus bodies of 0.2 px: about a quarter more
        CHECK(longer > dots);
        CHECK(longer < 1.45 * dots);
    }
}

TEST_CASE("render: a JPEG image's Decode array maps its samples") {
    auto draw = [](const std::string& decode) {
        return render(onePage("q 50 0 0 50 25 25 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
                              {streamObj("/Type /XObject /Subtype /Image /Width 16 /Height 16 /ColorSpace /DeviceGray "
                                         "/BitsPerComponent 8 /Filter /DCTDecode /Decode " + decode, kGradJpeg)}));
    };
    checkGradient(draw("[0 1]"));
    Rendered flat = draw("[.2 .3]");  // dark and flat: 51 to 77
    CHECK(flat.ok);
    for (int x : {30, 50, 70}) {
        CHECK(R(flat.at(x, 50)) >= 49);
        CHECK(R(flat.at(x, 50)) <= 79);
    }
    Rendered inv = draw("[1 0]");
    CHECK(R(inv.at(30, 50)) > 160);
    CHECK(R(inv.at(70, 50)) < 90);
}

TEST_CASE("render: a rotated glyph whose corner reaches beyond an em is drawn whole in short bands") {
    // The default expert glyph, a square 800 units wide, turned 45 degrees at 80 units: its top corner lies
    // 1.13 em above the origin (y 5), at y 95.5.
    const std::string pdf = onePage(
        "BT /F1 80 Tf 0.7071 0.7071 -0.7071 0.7071 50 5 Tm (a) Tj ET", "/Font << /F1 5 0 R >>", "",
        {"<< /Type /Font /Subtype /Type1 /BaseFont /Exp /FirstChar 97 /LastChar 97 /Widths [1000] "
         "/Encoding << /Type /Encoding /Differences [] >> /FontDescriptor 6 0 R >>",
         "<< /Type /FontDescriptor /FontName /Exp /Flags 4 /FontBBox [0 0 1000 1000] /ItalicAngle 0 "
         "/Ascent 1000 /Descent 0 /CapHeight 1000 /StemV 80 /FontFile3 7 0 R >>",
         streamObj("/Subtype /Type1C", expertCff())});
    for (int band : {8, 64}) {
        RenderSetup rs;
        rs.bandH = band;
        Rendered r = render(pdf, rs);
        CHECK(r.ok);
        CHECK(near(r.at(50, 7), 0, 0, 0, 3));   // near the top corner
        CHECK(near(r.at(50, 50), 0, 0, 0, 3));
        CHECK(near(r.at(50, 2), 255, 255, 255, 3));
    }
}

TEST_CASE("render: stores sharing JPEG 2000 samples convert them as stores decoding alone") {
    const std::string pdf = onePage("q 100 0 0 100 0 0 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
                                    {streamObj("/Type /XObject /Subtype /Image /Width 8 /Height 8 /BitsPerComponent 8 "
                                               "/Filter /JPXDecode /ColorSpace /DeviceGray", kHalfJ2k)});
    std::string err;
    auto doc = Document::open(std::make_unique<OwnedBytes>(pdf), err, "");
    CHECK(doc);
    if (!doc) return;
    const Stream* s = nullptr;
    {
        const Page pg = doc->page(0);
        const Dict* res = doc->dictOf(*pg.dict->get("Resources"));
        const Dict* xo = res ? doc->dictOf(*res->get("XObject")) : nullptr;
        const Obj im = xo ? doc->resolve(*xo->get("Im1")) : Obj();
        if (im.t == ObjType::Strm) s = im.s;
    }
    CHECK(s);
    if (!s) return;
    // Two colour stores (the second is the cyan-magenta-yellow plane, where grey is black ink only: no ink
    // there), each with a store of its own and with stores sharing one decode; then a third decode after both
    // took the shared samples.
    ColorStore plain(*doc);
    auto ink = ColorStore::plane(*doc, plain, std::make_shared<std::vector<std::string>>(), 0);
    auto pixels = [&](ImageStore& st) {
        const ImageLevel* l = st.get(*doc, s)->level(1.f);
        return l ? l->px : std::vector<uint32_t>();
    };
    ImageStore alone0, alone1, shared0, shared1, late;
    alone0.color = &plain; alone1.color = ink.get();
    shared0.color = &plain; shared1.color = ink.get(); late.color = ink.get();
    shared0.jpxShare = shared1.jpxShare = late.jpxShare = ImageStore::makeJpxShare(2);
    const auto a0 = pixels(alone0), a1 = pixels(alone1);
    CHECK(!a0.empty() && a0 != a1);
    CHECK(pixels(shared0) == a0);
    CHECK(pixels(shared1) == a1);
    CHECK(pixels(late) == a1);
}

TEST_CASE("render: a JPEG 2000 image applies its Decode array when it gives its colour space") {
    auto pdfWith = [](const std::string& dict) {
        return onePage("q 100 0 0 100 0 0 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
                       {streamObj("/Type /XObject /Subtype /Image /Width 8 /Height 8 /BitsPerComponent 8 "
                                  "/Filter /JPXDecode " + dict, kHalfJ2k)});
    };
    // One page drawn by default, to the letter of the standard, and by default again (the same image entry).
    std::string err;
    auto doc = Document::open(std::make_unique<OwnedBytes>(pdfWith("/ColorSpace /DeviceGray /Decode [1 0]")), err, "");
    CHECK(doc);
    if (!doc) return;
    FontStore fonts(LEYENDA_TEST_FONT_DIR);
    ColorStore color(*doc);
    ImageStore images;
    images.color = &color;
    InterpOptions io;
    io.fonts = &fonts;
    io.images = &images;
    io.color = &color;
    PageDL pd;
    interpretPage(*doc, doc->page(0), pd, io);
    Viewport vp = fitViewport(pd, 0, 100, 0);
    auto draw = [&](bool strict) {
        std::vector<uint32_t> px(size_t(vp.w) * vp.h, 0xffffffffu);
        RasterOptions ro;
        ro.strictJpx = strict;
        rasterize(pd, vp, px.data(), ro, nullptr, nullptr);
        return px;
    };
    auto at = [&](const std::vector<uint32_t>& px, int x, int y) { return px[size_t(y) * vp.w + x] & 0xff; };
    const auto inv = draw(false), strict = draw(true), again = draw(false);
    CHECK(at(inv, 20, 50) > 250);
    CHECK(at(inv, 80, 50) < 5);
    CHECK(at(strict, 20, 50) < 5);
    CHECK(at(strict, 80, 50) > 250);
    CHECK(again == inv);
    // Without /ColorSpace the codestream's colours are used as they are.
    Rendered own = render(pdfWith("/Decode [1 0]"));
    CHECK(near(own.at(20, 50), 0, 0, 0, 3));
    CHECK(near(own.at(80, 50), 255, 255, 255, 3));
}

TEST_CASE("render: an inline image in ASCII base-85 whose end-of-data marker lacks its '>'") {
    // "~" then white space and EI: the image ends there, and the content after it is drawn (a later "~>" in
    // the content does not count).
    Rendered r = render(onePage("q 100 0 0 50 0 50 cm BI /W 4 /H 1 /BPC 8 /CS /G /F /A85 ID\nEI(((~ \nEI Q "
                                "1 0 0 rg 0 0 50 50 re f (~>) pop"));
    CHECK(r.ok);
    CHECK(near(r.at(25, 75), 255, 0, 0, 3));  // the square
    CHECK(near(r.at(12, 25), 0x71, 0x71, 0x71, 8));
}

TEST_CASE("render: inline images in ASCII base-85 without their end-of-data marker, one after another") {
    // Base 85 holds EI and most of the content after it, so the data of each image runs on to the end of the
    // content: each image ends at its EI all the same, and every one is drawn as with its marker.
    auto page = [](const char* eod) {
        std::string content;
        for (int i = 0; i < 400; ++i)
            content += "q 4 0 0 4 " + std::to_string(i % 20 * 5) + " " + std::to_string(i / 20 * 5) +
                       " cm BI /W 2 /H 2 /BPC 8 /CS /G /F /A85 ID\n" + (i % 2 ? "8Ps5;" : "!!!!!") + eod + "\nEI Q\n";
        return onePage(content);
    };
    Rendered a = render(page("")), b = render(page("~>"));
    CHECK((a.ok && b.ok));
    CHECK(a.px == b.px);
    int dark = 0;
    for (uint32_t v : a.px) dark += R(v) < 128;
    CHECK(dark > 1000);
}

TEST_CASE("render: an embedded encoding CMap written with bfchar or bfrange maps codes to CIDs") {
    const std::string ttf = fileBytes(std::string(LEYENDA_TEST_FONT_DIR) + "/LiberationSans-Regular.ttf");
    CHECK(ttf.size() > 1000);
    if (ttf.size() <= 1000) return;
    // Code 0x0041 drawn through an embedded CMap, against glyph 43 drawn through Identity-H.
    auto page = [&](const std::string& encoding, const std::string& text, const std::string& cmap) {
        std::vector<std::string> objs = {
            "<< /Type /Font /Subtype /Type0 /BaseFont /Sans /Encoding " + encoding + " /DescendantFonts [6 0 R] >>",
            "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /Sans /CIDSystemInfo << /Registry (Adobe) /Ordering "
            "(Identity) /Supplement 0 >> /FontDescriptor 7 0 R /DW 1000 /CIDToGIDMap /Identity >>",
            "<< /Type /FontDescriptor /FontName /Sans /Flags 32 /FontBBox [0 -200 1000 900] /ItalicAngle 0 "
            "/Ascent 900 /Descent -200 /CapHeight 700 /StemV 80 /FontFile2 8 0 R >>",
            streamObj("/Length1 " + std::to_string(ttf.size()), ttf)};
        if (!cmap.empty())
            objs.push_back(streamObj("/Type /CMap /CMapName /CM1 /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) "
                                     "/Supplement 0 >>",
                                     "/CIDInit /ProcSet findresource begin 12 dict begin begincmap /CMapName /CM1 def "
                                     "1 begincodespacerange <0000> <FFFF> endcodespacerange " + cmap +
                                     " endcmap CMapName currentdict /CMap defineresource pop end end"));
        return render(onePage("BT /F1 60 Tf 20 30 Td " + text + " Tj ET", "/Font << /F1 5 0 R >>", "", objs));
    };
    Rendered ref = page("/Identity-H", "<002B>", "");
    size_t ink = 0;
    for (uint32_t p : ref.px) ink += R(p) < 128;
    CHECK(ink > 50);
    for (const std::string& cmap : {std::string("1 beginbfchar <0041> <002B> endbfchar"),
                                    std::string("1 beginbfrange <0040> <0042> <002A> endbfrange"),
                                    std::string("1 begincidrange <0041> <0041> 43 endcidrange")}) {
        Rendered r = page("9 0 R", "<0041>", cmap);
        CHECK(r.ok);
        CHECK(r.px == ref.px);
    }
    // A CID past 65535 (43 + 65536) names no glyph: drawn as glyph 0, as is a CID the font lacks.
    Rendered none = page("/Identity-H", "<0000>", "");
    Rendered far = page("9 0 R", "<0041>", "1 begincidrange <0041> <0041> 65579 endcidrange");
    CHECK(far.ok);
    CHECK(far.px == none.px);
}

TEST_CASE("render: a pattern drawn in itself through a matrix that enlarges it is cut at its first re-entry") {
    // Its cell fills with the pattern itself, each level larger than the last: the use within the cell is cut, as
    // if the cell had no such pattern, so nothing is nested and nothing dropped. The red squares of the outer level
    // are drawn.
    const std::string pat = "/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 100 100] /XStep 20 "
                            "/YStep 20 /Resources 6 0 R /Matrix [1.4 1 -5 0.7 0 0]";
    Rendered r = render(onePage("/Pattern cs /P1 scn 0 0 100 100 re f", "/Pattern << /P1 5 0 R >>", "",
                                {streamObj(pat, "1 0 0 rg 0 0 10 10 re f /Pattern cs /P1 scn 0 0 100 100 re f"),
                                 "<< /Pattern << /P1 5 0 R >> >>"}));
    CHECK(r.ok);
    CHECK((r.st.dropped & kDropPatternDepth) == 0);
    size_t red = 0;
    for (uint32_t p : r.px) red += R(p) > 200 && G(p) < 60;
    CHECK(red > 0);
}

TEST_CASE("render: names written with escapes are the names they spell") {
    // The same page written with plain names and with #xx escapes in content operands (Do, Tf, gs, cs), in
    // resource keys and in an image's filter and colour space.
    const std::string data("\x78\x9c\x73\x70\x70\x70\x00\x00\x02\x84\x01\x01", 12);  // zlib of 4 x 0x40
    auto page = [&](bool esc) {
        auto n = [esc](const char* plain, const char* escaped) { return std::string(esc ? escaped : plain); };
        const std::string img = "<< /Type /XObject /Subtype /Image /Width 2 /Height 2 /BitsPerComponent 8 /ColorSpace " +
                                n("/DeviceGray", "/DeviceGr#61y") + " /Filter " + n("/FlateDecode", "/Fl#61teDecode") +
                                " /Length " + std::to_string(data.size()) + " >>\nstream\n" + data + "\nendstream";
        return render(onePage("q 60 0 0 60 10 10 cm " + n("/Im1", "/I#6d1") + " Do Q " + n("/GS", "/G#53") +
                                  " gs " + n("/DeviceRGB", "/Devic#65RGB") +
                                  " cs 0 0 1 sc 70 10 20 20 re f BT " + n("/F1", "/#461") + " 20 Tf 10 75 Td (Ab) Tj ET",
                              "/XObject << " + n("/Im1", "/#49m1") + " 5 0 R >> /ExtGState << /GS << /ca 0.5 >> >> "
                              "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>",
                              "", {img}));
    };
    Rendered plain = page(false), esc = page(true);
    CHECK(plain.ok);
    CHECK(esc.ok);
    CHECK(near(plain.at(40, 60), 0x40, 0x40, 0x40, 2));  // the image
    CHECK(near(plain.at(80, 80), 0x80, 0x80, 255, 3));   // the square at half opacity
    CHECK(esc.px == plain.px);
}

TEST_CASE("render: an image whose colour space is named by no device space is not drawn") {
    // A made-up name, and a name the page has as a colour space resource: an image XObject cannot name one. The
    // same image as DeviceGray is drawn.
    auto page = [](const std::string& cs) {
        return render(onePage("q 80 0 0 80 10 10 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >> /ColorSpace << /CS0 /DeviceRGB >>", "",
                              {streamObj("/Type /XObject /Subtype /Image /Width 2 /Height 2 /BitsPerComponent 8 /ColorSpace " + cs,
                                         std::string(12, '\x40'))}));
    };
    Rendered gray = page("/DeviceGray");
    CHECK(near(gray.at(50, 50), 0x40, 0x40, 0x40, 2));
    for (const char* cs : {"/XeviceGray", "/CS0"}) {
        Rendered r = page(cs);
        CHECK(r.ok);
        CHECK(near(r.at(50, 50), 255, 255, 255, 0));
    }
}

TEST_CASE("render: a membership dictionary written directly in an /OC entry") {
    // A form XObject whose /OC is a direct OCMD over a group that is off: hidden. One over a group that is
    // on: drawn.
    for (const char* state : {"/OFF", "/ON"}) {
        PdfBuilder b;
        b.add(std::string("<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [5 0 R] /D << ") + state +
              " [5 0 R] >> >> >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R "
              "/Resources << /XObject << /X 6 0 R >> >> >>");
        b.add(streamObj("", "/X Do"));
        b.add("<< /Type /OCG /Name (Layer) >>");
        b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /OC << /Type /OCMD /OCGs [5 0 R] >>",
                        "0 0 1 rg 0 0 100 100 re f"));
        Rendered r = render(b.build());
        CHECK(r.ok);
        if (std::string(state) == "/OFF") CHECK(near(r.at(50, 50), 255, 255, 255, 0));
        else CHECK(near(r.at(50, 50), 0, 0, 255, 0));
    }
}

TEST_CASE("render: a caret without an appearance needs its colour") {
    // Without /C there is nothing to draw it in (as for other markups): the page stays blank, even when its
    // Rect is the whole page. With /C it is drawn.
    auto ink = [](const std::string& annot) {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Annots [5 0 R] >>");
        b.add(streamObj("", ""));
        b.add(annot);
        const Rendered r = render(b.build());
        int n = 0;
        for (uint32_t p : r.px) n += R(p) < 200 || G(p) < 200 || B(p) < 200;
        return n;
    };
    CHECK(ink("<< /Type /Annot /Subtype /Caret /Rect [0 0 100 100] >>") == 0);
    CHECK(ink("<< /Type /Annot /Subtype /Caret /Rect [40 40 60 60] /C [0 0 1] >>") > 20);
}

TEST_CASE("render: enlarged images and masks keep sharp sample edges unless they interpolate") {
    // A 4 x 4 checkerboard (rows 0xA0 / 0x50) drawn 25 px per sample, as a mask, as a 1-bit image, and turned
    // a little: within the samples, more than a pixel from their edges, only black or white.
    const std::string bits("\xA0\x50\xA0\x50", 4);
    auto draw = [&](const std::string& ctm, const std::string& dict) {
        return render(onePage("q " + ctm + " cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
                              {streamObj("/Type /XObject /Subtype /Image /Width 4 /Height 4 " + dict, bits)}));
    };
    auto midTones = [](const Rendered& r, bool aligned) {
        int n = 0;
        for (int y = 0; y < r.h; ++y)
            for (int x = 0; x < r.w; ++x) {
                const int ex = x % 25, ey = y % 25;
                if (aligned && (ex < 2 || ex > 22 || ey < 2 || ey > 22)) continue;  // near a sample edge
                const uint32_t v = R(r.at(x, y));
                n += v > 8 && v < 247;
            }
        return n;
    };
    CHECK(midTones(draw("100 0 0 100 0 0", "/ImageMask true"), true) == 0);
    CHECK(midTones(draw("100 0 0 100 0 0", "/ColorSpace /DeviceGray /BitsPerComponent 1"), true) == 0);
    CHECK(midTones(draw("100 0 0 100 0 0", "/ImageMask true /Interpolate true"), true) > 1000);
    // The same checkerboard in 8-bit grey and in RGB: smoothed only when told to.
    std::string grey, rgb;
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) {
            const char v = (x + y) % 2 ? '\x01' : '\xfe';
            grey += v;
            rgb += std::string(3, v);
        }
    auto drawData = [&](const std::string& dict, const std::string& data) {
        return render(onePage("q 100 0 0 100 0 0 cm /Im1 Do Q", "/XObject << /Im1 5 0 R >>", "",
                              {streamObj("/Type /XObject /Subtype /Image /Width 4 /Height 4 /BitsPerComponent 8 " + dict, data)}));
    };
    CHECK(midTones(drawData("/ColorSpace /DeviceGray", grey), true) == 0);
    CHECK(midTones(drawData("/ColorSpace /DeviceRGB /Interpolate false", rgb), true) == 0);
    CHECK(midTones(drawData("/ColorSpace /DeviceGray /Interpolate true", grey), true) > 1000);
    // Turned: edges are no longer on the pixel grid, but the blend still spans about one pixel per edge.
    const Rendered turned = draw("99.5 10 -10 99.5 5 -5", "/ImageMask true");
    CHECK(midTones(turned, false) < 900);
    CHECK(midTones(draw("99.5 10 -10 99.5 5 -5", "/ImageMask true /Interpolate true"), false) > 2 * midTones(turned, false));
}

TEST_CASE("render: a non-knockout group inside a knockout group composites its own objects") {
    // Outer group /K true holds one inner group /K false with a red and a blue rectangle at 50%, overlapping in
    // the middle. The inner objects mix where they overlap (blue over red over white), instead of blue
    // knocking red out.
    const std::string pdf = onePage(
        "/Outer Do", "/XObject << /Outer 5 0 R >>", "",
        {streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /K true >> "
                   "/Resources << /XObject << /Inner 6 0 R >> >>",
                   "/Inner Do"),
         streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /K false >> "
                   "/Resources << /ExtGState << /H << /ca 0.5 >> >> >>",
                   "/H gs 1 0 0 rg 0 0 60 100 re f 0 0 1 rg 40 0 60 100 re f")});
    Rendered r = render(pdf);
    CHECK(r.ok);
    CHECK(near(r.at(20, 50), 255, 128, 128, 3));  // red alone
    CHECK(near(r.at(80, 50), 128, 128, 255, 3));  // blue alone
    CHECK(near(r.at(50, 50), 128, 64, 191, 4));   // blue over red over white
}

TEST_CASE("render: a group inside a knockout group composites with that group's initial backdrop") {
    // Yellow page; a knockout group paints cyan, then an inner group paints purple at 45 % or with Multiply. The
    // inner group is one element of the knockout group, so it composites with the yellow (11.4.6), not the cyan.
    auto draw = [](const std::string& innerGroup, const std::string& gs) {
        return render(onePage(
            "1 0.85 0.2 rg 0 0 100 100 re f /Outer Do", "/XObject << /Outer 5 0 R >>", "",
            {streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /K true >> "
                       "/Resources << /XObject << /Inner 6 0 R >> >>",
                       "0.15 0.7 0.82 rg 0 0 100 100 re f /Inner Do"),
             streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency " + innerGroup +
                           " >> /Resources << /ExtGState << /H << " + gs + " >> >> >>",
                       "/H gs 0.9 0.4 0.9 rg 0 0 100 100 re f")}));
    };
    CHECK(near(draw("", "/ca 0.45").at(50, 50), 244, 165, 132, 3));
    CHECK(near(draw("/I true", "/ca 0.45").at(50, 50), 244, 165, 132, 3));
    CHECK(near(draw("", "/BM /Multiply").at(50, 50), 230, 87, 46, 3));  // yellow times purple
    // The same after a member at opacity 0, which knocks out the cyan: the inner group still composites with yellow.
    Rendered z = render(onePage(
        "1 0.85 0.2 rg 0 0 100 100 re f /Outer Do", "/XObject << /Outer 5 0 R >>", "",
        {streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /K true >> "
                   "/Resources << /XObject << /Inner 6 0 R >> /ExtGState << /Z << /ca 0 >> >> >>",
                   "0.15 0.7 0.82 rg 0 0 100 100 re f q /Z gs 0 0 0 rg 0 0 100 50 re f Q /Inner Do"),
         streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency >> "
                   "/Resources << /ExtGState << /H << /ca 0.45 >> >> >>",
                   "/H gs 0.9 0.4 0.9 rg 0 0 100 100 re f")}));
    CHECK(near(z.at(50, 25), 244, 165, 132, 3));
    CHECK(near(z.at(50, 75), 244, 165, 132, 3));
}

TEST_CASE("render: a small form drawn twice inside a knockout group composites with the group's initial backdrop") {
    // Yellow page; a knockout group paints cyan, then two 20 pt copies of a form that paints purple at 45 % in two
    // halves. Copies this small are drawn from one cached drawing; inside the knockout group each copy must still
    // composite with the yellow (11.4.6), as a single large copy does.
    for (const std::string inner : {"/Group << /S /Transparency /I true >> ", "/Group << /S /Transparency >> "}) {
        Rendered r = render(onePage(
            "1 0.85 0.2 rg 0 0 100 100 re f /Outer Do", "/XObject << /Outer 5 0 R >>", "",
            {streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /K true >> "
                       "/Resources << /XObject << /Inner 6 0 R >> >>",
                       "0.15 0.7 0.82 rg 0 0 100 100 re f q 0.2 0 0 0.2 10 10 cm /Inner Do Q "
                       "q 0.2 0 0 0.2 60 60 cm /Inner Do Q"),
             streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] " + inner +
                           "/Resources << /ExtGState << /H << /ca 0.45 >> >> >>",
                       "/H gs 0.9 0.4 0.9 rg 0 0 100 50 re f 0 50 100 50 re f")}));
        CHECK(near(r.at(20, 80), 244, 165, 132, 3));
        CHECK(near(r.at(70, 30), 244, 165, 132, 3));
        CHECK(near(r.at(50, 50), 38, 179, 209, 3));  // the cyan member between them
    }
}

TEST_CASE("render: a small group blends a fine shading with its complement point by point") {
    // A 40 pt group, drawn twice, paints a shading of stripes finer than a pixel (0 or 1, half a unit wide), then the
    // complementary stripes with Difference: at every point |s - (1 - s)| = 1, so the group is white. Blending the
    // stripes' mean grey with itself would give black.
    const std::string fn = "/FunctionType 4 /Domain [0 100 0 100] /Range [0 1 0 1 0 1]";
    Rendered r = render(onePage(
        "0.5 g 0 0 100 100 re f q 0.4 0 0 0.4 5 5 cm /G Do Q q 0.4 0 0 0.4 55 55 cm /G Do Q", "/XObject << /G 5 0 R >>", "",
        {streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /I true >> "
                   "/Resources << /XObject << /L 6 0 R /M 7 0 R >> /ExtGState << /D << /BM /Difference >> >> >>",
                   "/L Do /D gs /M Do"),
         streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /Shading << /S 8 0 R >> >>", "/S sh"),
         streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /Shading << /S 9 0 R >> >>", "/S sh"),
         "<< /ShadingType 1 /ColorSpace /DeviceRGB /Domain [0 100 0 100] /Function 10 0 R >>",
         "<< /ShadingType 1 /ColorSpace /DeviceRGB /Domain [0 100 0 100] /Function 11 0 R >>",
         streamObj(fn, "{ pop 720 mul sin 0 gt { 1 } { 0 } ifelse dup dup }"),
         streamObj(fn, "{ pop 720 mul sin 0 gt { 0 } { 1 } ifelse dup dup }")}));
    CHECK(near(r.at(25, 75), 255, 255, 255, 40));
    CHECK(near(r.at(75, 25), 255, 255, 255, 40));
    CHECK(near(r.at(50, 50), 128, 128, 128, 2));  // the page between the copies
}

TEST_CASE("render kernels: an opaque image row gives what the general row gives, on every CPU level") {
    // Random opaque samples, some pixels outside the image, every fraction; the result must match the portable
    // general path byte for byte on each build this CPU runs.
    uint32_t seed = 12345;
    auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    const int lw = 29, n = 77;
    std::vector<uint32_t> r0(lw), r1(lw);
    for (int i = 0; i < lw; ++i) r0[size_t(i)] = rnd() | 0xff000000u, r1[size_t(i)] = rnd() | 0xff000000u;
    std::vector<int32_t> cx0(n), cx1(n);
    std::vector<uint16_t> cfx(n);
    for (int i = 0; i < n; ++i) {
        const int c = int(rnd() % lw);
        cx0[size_t(i)] = (i % 11 == 5) ? -1 : c;
        cx1[size_t(i)] = std::min(c + 1, lw - 1);
        cfx[size_t(i)] = uint16_t(rnd() % 256);
    }
    std::vector<uint32_t> base(n);
    for (int i = 0; i < n; ++i) base[size_t(i)] = rnd() | 0xff000000u;
    for (uint32_t fy : {0u, 1u, 100u, 255u}) {
        rk::ImageRow s{r0.data(), r1.data(), cx0.data(), cx1.data(), cfx.data(), fy, 256, nullptr, false, 0};
        std::vector<uint32_t> want = base;
        rk::portable().imageRow(want.data(), n, s);
        s.opaque = true;
        for (int l = cpu::kScalar; l <= cpu::kTop; ++l) {
            const rk::Kernels* k = l == cpu::kScalar ? &rk::portable() : rk::kernels(cpu::Level(l));
            if (!k || !cpu::supports(cpu::Level(l))) continue;
            std::vector<uint32_t> got = base;
            k->imageRow(got.data(), n, s);
            CHECK(got == want);
        }
    }
}

TEST_CASE("render: images turned or sheared give the portable result at every CPU level") {
    // Noise images under transforms that are not axis-aligned: enlarged (crisp, and interpolated), reduced, with a
    // soft mask, at constant alpha, under a clip mask, as a stencil, and a large one turned by a few degrees as a
    // scan is. Every kernel build must draw what the portable code draws.
    uint32_t seed = 4321;
    auto noise = [&](size_t n) {
        std::string s(n, '\0');
        for (char& c : s) {
            seed = seed * 1664525u + 1013904223u;
            c = char(seed >> 24);
        }
        return s;
    };
    const std::string rgb = noise(37 * 23 * 3), alpha = noise(37 * 23), big = noise(301 * 203 * 3), bits = noise(5 * 40);
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 37 /Height 23 /ColorSpace /DeviceRGB "
                                      "/BitsPerComponent 8", rgb);
    const std::string smask = streamObj("/Type /XObject /Subtype /Image /Width 37 /Height 23 /ColorSpace /DeviceGray "
                                        "/BitsPerComponent 8", alpha);
    const std::string soft = streamObj("/Type /XObject /Subtype /Image /Width 37 /Height 23 /ColorSpace /DeviceRGB "
                                       "/BitsPerComponent 8 /SMask 6 0 R", rgb);
    const std::string large = streamObj("/Type /XObject /Subtype /Image /Width 301 /Height 203 /ColorSpace /DeviceRGB "
                                        "/BitsPerComponent 8", big);
    const std::string stencil = streamObj("/Type /XObject /Subtype /Image /Width 40 /Height 40 /ImageMask true "
                                          "/BitsPerComponent 1", bits);
    const std::string smooth = streamObj("/Type /XObject /Subtype /Image /Width 37 /Height 23 /ColorSpace /DeviceRGB "
                                         "/BitsPerComponent 8 /Interpolate true", rgb);
    const std::string res =
        "/XObject << /A 5 0 R /B 7 0 R /M 8 0 R /S 9 0 R /I 10 0 R >> /ExtGState << /H << /ca 0.6 >> >>";
    const std::string content =
        "0.2 0.5 0.8 rg 0 0 100 100 re f 1 1 0 rg 20 20 60 30 re f "
        "q 52.1 13.3 -9.7 38.2 12.5 4.1 cm /A Do Q "                      // turned, enlarged, crisp
        "q 40.2 -11.1 12.3 31.7 50.5 55.25 cm /B Do Q "                   // soft mask: partial alpha
        "q /H gs 44 9 -7 35 30 30 cm /A Do Q "                            // constant alpha
        "q 48 7 0 33 3 52 cm /I Do Q "                                    // sheared, interpolated
        "q 99.6 6.9 -6.9 99.6 1.3 -2.2 cm /M Do Q "                       // a large one turned by a few degrees
        "q 9.7 1.2 -0.8 6.3 70 10 cm /M Do Q "                            // reduced
        "q 50 50 m 90 60 l 60 95 l 20 70 l h W n 70 21 -15 66 15 12 cm /B Do Q "  // under a clip mask
        "q 0.8 0.1 0.1 rg 30 11 -9 31 8 61 cm /S Do Q "                   // stencil
        "q 0.1 0.6 0.3 rg 20.5 5.5 -4 21.5 62.2 32.7 cm /S Do Q";        // stencil, reduced (at 100 px wide)
    for (cpu::Level l : rasterLevels())
        for (int width : {100, 333, 1000}) {
            RenderSetup vec, ref;
            vec.width = ref.width = width;
            ref.simd = false;
            cpu::setLimit(l);
            Rendered a = render(onePage(content, res, "", {img, smask, soft, large, stencil, smooth}), vec);
            cpu::setLimit(cpu::kTop);
            Rendered b = render(onePage(content, res, "", {img, smask, soft, large, stencil, smooth}), ref);
            CHECK(a.ok);
            CHECK(a.st.imagesDrawn >= 9);
            CHECK_MSG(a.px == b.px, "level " + std::to_string(int(l)) + " width " + std::to_string(width));
        }
}

TEST_CASE("render kernels: axial and radial rows give what the portable row gives, on every CPU level") {
    // Random gradients under random device transforms: axial, radial (circles apart, nested, touching, and the
    // degenerate case where dc.dc = dr^2), with and without a BBox and each extension. Rows of odd lengths at odd
    // starts cover the tails; every build this CPU runs must match the portable row byte for byte.
    uint32_t seed = 4242;
    auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    auto uni = [&](float lo, float hi) { return lo + (hi - lo) * float(rnd() % 65536) / 65535.f; };
    std::vector<uint32_t> lut(512);
    for (size_t i = 0; i < lut.size(); ++i) lut[i] = uint32_t(i * 0x010203u) & 0xffffffu;
    int checked = 0, painted = 0, background = 0;
    for (int trial = 0; trial < 600; ++trial) {
        rk::Gradient g{};
        g.type = trial % 3 == 0 ? 2 : 3;
        const double sc = uni(0.05f, 3.f), rot = uni(0.f, 6.28f);
        g.ia = sc * std::cos(rot); g.ib = sc * std::sin(rot);
        g.ic = -sc * std::sin(rot) * uni(0.5f, 1.5f); g.id = sc * std::cos(rot);
        g.ie = uni(-300.f, 300.f); g.ifn = uni(-300.f, 300.f);
        for (float& c : g.c) c = uni(-200.f, 200.f);
        if (g.type == 2) {
            g.dx = g.c[2] - g.c[0]; g.dy = g.c[3] - g.c[1];
            g.il2 = 1.f / (g.dx * g.dx + g.dy * g.dy);
        } else {
            g.c[2] = uni(0.f, 80.f); g.c[5] = uni(0.f, 200.f);
            switch (trial % 4) {
                case 1: g.c[3] = g.c[0] + uni(-5.f, 5.f); g.c[4] = g.c[1] + uni(-5.f, 5.f); break;  // nested
                case 2: g.c[3] = g.c[0]; g.c[4] = g.c[1]; break;                                   // concentric
                case 3: g.c[3] = g.c[0] + (g.c[5] - g.c[2]); g.c[4] = g.c[1]; break;               // dc.dc = dr^2
                default: break;
            }
            const float dcx = g.c[3] - g.c[0], dcy = g.c[4] - g.c[1], dr = g.c[5] - g.c[2];
            g.ra = dcx * dcx + dcy * dcy - dr * dr;
        }
        g.hasBBox = trial % 5 == 1;
        g.bbox[0] = uni(-200.f, 0.f); g.bbox[1] = uni(-200.f, 0.f); g.bbox[2] = uni(0.f, 200.f); g.bbox[3] = uni(0.f, 200.f);
        g.extend0 = (trial / 2) % 2 == 0; g.extend1 = (trial / 4) % 2 == 0;
        g.lut = lut.data();
        g.bg = 0xff00ff00u;
        const int x0 = int(rnd() % 600) - 300, n = 1 + int(rnd() % 203);
        const float y = float(int(rnd() % 600) - 300) + 0.5f;
        std::vector<uint32_t> want(static_cast<size_t>(n));
        rk::portable().gradRow(want.data(), x0, n, y, g);
        for (uint32_t c : want) painted += (c >> 24) && c != g.bg, background += c == g.bg;
        for (int l = cpu::kScalar; l <= cpu::kTop; ++l) {
            const rk::Kernels* k = l == cpu::kScalar ? &rk::portable() : rk::kernels(cpu::Level(l));
            if (!k || !cpu::supports(cpu::Level(l))) continue;
            std::vector<uint32_t> got(size_t(n), 1u);
            k->gradRow(got.data(), x0, n, y, g);
            CHECK(got == want);
            ++checked;
        }
    }
    CHECK(checked >= 600);
    CHECK(painted > 10000);  // the trials reach the colours, the background and the outside alike
    CHECK(background > 1000);
}

TEST_CASE("render kernels: image rows under any transform give what the portable row gives, on every CPU level") {
    // Random levels (alpha varied, some fully opaque) sampled along rows that start and end inside, outside and
    // across them at random steps, crisp (enlarged, reduced) or not, under a mask or not, as a stencil or not,
    // at full or partial alpha. Rows of odd lengths cover the tails; every build this CPU runs must give the
    // portable row's colours and alphas bit for bit.
    uint32_t seed = 777;
    auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    auto uni = [&](double lo, double hi) { return lo + (hi - lo) * double(rnd() % 1000003) / 1000003.0; };
    int checked = 0, painted = 0, partial = 0, skipped = 0;
    for (int trial = 0; trial < 800; ++trial) {
        const int lw = 1 + int(rnd() % 61), lh = 1 + int(rnd() % 47);
        std::vector<uint32_t> level(size_t(lw) * size_t(lh));
        const bool opaque = trial % 3 == 0;
        for (uint32_t& q : level) q = rnd() | (opaque ? 0xff000000u : (rnd() % 4 == 0 ? 0u : rnd() << 24));
        const int n = 1 + int(rnd() % 203);
        std::vector<uint8_t> mask(static_cast<size_t>(n));
        for (uint8_t& b : mask) b = uint8_t(rnd() % 3 == 0 ? 255 : rnd());
        rk::ImageSample sm{};
        sm.src = level.data();
        sm.lw = lw;
        sm.lh = lh;
        sm.u = uni(-0.1, 1.05);
        sm.v = uni(-0.1, 1.05);
        const double scale = trial % 4 == 0 ? uni(0.02, 0.2) : uni(0.0005, 0.008);
        const double turn = uni(0, 6.2832);
        sm.du = scale * std::cos(turn);
        sm.dv = scale * std::sin(turn);
        sm.crisp = trial % 5 != 0;
        sm.magU = trial % 7 == 0 ? 1.0 : uni(0.3, 9.0);
        sm.magV = trial % 11 == 0 ? 0.5 : uni(0.3, 9.0);
        sm.alpha = trial % 2 ? 1.f : float(uni(0.01, 1.0));
        sm.m = trial % 3 == 1 ? mask.data() : nullptr;
        sm.stencil = trial % 6 == 5;
        sm.fill = 0x123456u;
        std::vector<uint32_t> want(static_cast<size_t>(n));
        std::vector<float> wantA(static_cast<size_t>(n));
        rk::portable().sampleRow(want.data(), wantA.data(), n, sm);
        for (float a : wantA) painted += a > 0, partial += a > 0 && a < 1, skipped += a == 0;
        for (int l = cpu::kScalar; l <= cpu::kTop; ++l) {
            const rk::Kernels* k = l == cpu::kScalar ? &rk::portable() : rk::kernels(cpu::Level(l));
            if (!k || !cpu::supports(cpu::Level(l))) continue;
            std::vector<uint32_t> got(size_t(n), 1u);
            std::vector<float> gotA(size_t(n), -1.f);
            k->sampleRow(got.data(), gotA.data(), n, sm);
            CHECK(got == want);
            CHECK(std::memcmp(gotA.data(), wantA.data(), sizeof(float) * size_t(n)) == 0);
            ++checked;
        }
    }
    CHECK(checked >= 800);
    CHECK(painted > 10000);  // the trials reach opaque and partial pixels and the outside alike
    CHECK(partial > 5000);
    CHECK(skipped > 5000);
    // Sharpening fused or not differs by a double step, which shows in its float only next to a float's half
    // step: random trials hardly meet one. Fractions and magnifications where the two round to different floats,
    // found here, drawn at exact fractions both ways (a 2 x 2 level, 9 pixels at one point): a build that fuses
    // where the portable code does not, or the other way, gives other alphas.
    int apart = 0;
    for (int i = 1; i < 32; ++i)
        for (int j = 1; j < 32; ++j) {
            const float f = 0.5f + float(j) / 64.f;
            const double t = double(f) - 0.5, target = i / 32.0 + 0x1p-25;
            if (target <= t) continue;
            double mag = target / t;
            for (int step = 0; step < 8; ++step) mag = std::nextafter(mag, 0.0);
            for (int step = 0; step < 16; ++step, mag = std::nextafter(mag, 10.0)) {
                volatile double product = t * mag;
                const double fused = std::clamp(std::fma(t, mag, 0.5), 0.0, 1.0);
                const double apartSum = std::clamp(product + 0.5, 0.0, 1.0);
                if (float(fused) == float(apartSum)) continue;
                ++apart;
                const uint32_t level[4] = {0x00000000u, 0xffffffffu, 0xff808080u, 0x00ffffffu};
                rk::ImageSample sm{};
                sm.src = level;
                sm.lw = sm.lh = 2;
                sm.u = (double(f) + 0.5) / 2;  // u * 2 - 0.5 = f
                sm.v = (1.5 - double(f)) / 2;  // (1 - v) * 2 - 0.5 = f
                sm.crisp = true;
                sm.magU = sm.magV = mag;
                sm.alpha = 1;
                uint32_t want[9];
                float wantA[9];
                rk::portable().sampleRow(want, wantA, 9, sm);
                for (int l = cpu::kScalar; l <= cpu::kTop; ++l) {
                    const rk::Kernels* k = l == cpu::kScalar ? &rk::portable() : rk::kernels(cpu::Level(l));
                    if (!k || !cpu::supports(cpu::Level(l))) continue;
                    uint32_t got[9];
                    float gotA[9];
                    k->sampleRow(got, gotA, 9, sm);
                    CHECK(std::memcmp(got, want, sizeof want) == 0);
                    CHECK(std::memcmp(gotA, wantA, sizeof wantA) == 0);
                }
            }
        }
    CHECK(apart >= 20);
}

TEST_CASE("render: grey images of 1, 2 and 4 bits a sample, rows not ending on a byte") {
    // One row of 5 samples at each depth: codes 0, max, 1, max - 1, 0 (Decode as default). Each sample is drawn
    // 20 px wide; its centre shows its grey.
    for (int bpc : {1, 2, 4}) {
        const int mx = (1 << bpc) - 1;
        const int codes[5] = {0, mx, 1, mx - 1, 0};
        std::string bits(size_t((5 * bpc + 7) / 8), '\0');
        for (int i = 0; i < 5; ++i)
            bits[size_t(i * bpc / 8)] = char(uint8_t(bits[size_t(i * bpc / 8)]) | (codes[i] << (8 - bpc - (i * bpc) % 8)));
        const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 5 /Height 1 /ColorSpace /DeviceGray "
                                          "/BitsPerComponent " + std::to_string(bpc), bits);
        Rendered r = render(onePage("q 100 0 0 100 0 0 cm /Im0 Do Q", "/XObject << /Im0 5 0 R >>", "", {img}));
        CHECK(r.ok);
        for (int i = 0; i < 5; ++i) {
            const int g = codes[i] * 255 / mx;
            CHECK(near(r.at(10 + 20 * i, 50), g, g, g, 8));  // the centre takes 1/40 of its neighbour
        }
    }
}

namespace {
// A clip of many short edges (a star of 6000 points about the centre), so dense that its sweep is kept.
std::string denseClip() {
    std::string s;
    char buf[64];
    for (int i = 0; i < 6000; ++i) {
        const double a = 6.283185307179586 * i / 6000, r = i % 2 ? 40.0 : 28.0;
        snprintf(buf, sizeof buf, "%.3f %.3f %s ", 50 + r * std::cos(a), 50 + r * std::sin(a), i ? "l" : "m");
        s += buf;
    }
    return s + "h W n ";
}
}  // namespace

TEST_CASE("render: a large clip pushed again over another mask draws as when pushed the first time") {
    // The same dense clip over two different path clips: the second push takes the first one's sweep, combined
    // with its own parent. Each half must come out as the page that draws only that half.
    const std::string clip = denseClip();
    const std::string left = "q 10 10 m 90 10 l 50 90 l h W n " + clip + "1 0 0 rg 0 0 50 100 re f Q ";
    const std::string right = "q 10 90 m 90 90 l 50 10 l h W n " + clip + "0 0 1 rg 50 0 50 100 re f Q ";
    for (int threads : {1, 2}) {
        RenderSetup rs;
        rs.threads = threads;
        rs.bandH = 16;
        Rendered both = render(onePage(left + right), rs), l = render(onePage(left), rs), r = render(onePage(right), rs);
        CHECK((both.ok && l.ok && r.ok));
        if (!(both.ok && l.ok && r.ok)) continue;
        CHECK(both.st.clipsReplayed > 0);
        int bad = 0;
        for (int y = 0; y < both.h; ++y)
            for (int x = 0; x < both.w; ++x) bad += both.at(x, y) != (x < 50 ? l.at(x, y) : r.at(x, y));
        CHECK(bad == 0);
    }
}

TEST_CASE("render: soft masks replaced under a large clip draw as set over it") {
    // The masks are replaced under the clip (each one pushed again over it) and, on the other page, set
    // after the same clip in a fresh state: the same stack, so the same pixels.
    auto mask = [](const char* gray) {
        return streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceGray >>",
                         std::string(gray) + " g 0 0 100 100 re f 1 g 0 0 30 100 re f");
    };
    const std::string res = "/ExtGState << /A << /SMask << /S /Luminosity /G 5 0 R >> >> "
                            "/B << /SMask << /S /Luminosity /G 6 0 R >> >> /C << /SMask << /S /Luminosity /G 7 0 R >> >> >>";
    const std::vector<std::string> masks = {mask("0.8"), mask("0.5"), mask("0.2")};
    const std::string clip = denseClip();
    std::string replaced = "/A gs " + clip, fresh;
    for (int i = 0; i < 6; ++i) {
        const char* g = i % 2 ? "/C" : "/B";
        const std::string fill = std::string(i % 3 ? "1 0 0" : "0 0 1") + " rg " + std::to_string(10 + 12 * i) + " 5 14 90 re f ";
        replaced += "q " + std::string(g) + " gs " + fill + "Q ";
        fresh += "q " + clip + g + " gs " + fill + "Q ";
    }
    for (bool live : {false, true}) {  // compacted at the end, or in batches while interpreting
        RenderSetup rs;
        rs.bandH = 16;
        rs.compactLive = live;
        rs.compactBatch = 4096;
        Rendered a = render(onePage(replaced, res, "", masks), rs), b = render(onePage(fresh, res, "", masks), rs);
        CHECK((a.ok && b.ok));
        if (!(a.ok && b.ok)) continue;
        CHECK(a.st.clipsReplayed > 0);
        CHECK(a.px == b.px);
    }
}

TEST_CASE("render: soft masks replaced under a large clip in a form share the clip's points") {
    // In a form's list too, which is compacted only at the end: the clip pushed again at each Q refers to the
    // points it was written with, so the raw geometry does not grow with the number of changes.
    auto mask = [](const char* gray) {
        return streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceGray >>",
                         std::string(gray) + " g 0 0 100 100 re f 1 g 0 0 30 100 re f");
    };
    const std::string gs = "/ExtGState << /A << /SMask << /S /Luminosity /G 5 0 R >> >> "
                           "/B << /SMask << /S /Luminosity /G 6 0 R >> >> /C << /SMask << /S /Luminosity /G 7 0 R >> >> >>";
    const std::string clip = denseClip();
    auto page = [&](int changes, bool fresh) {
        std::string body = fresh ? "" : "/A gs " + clip;
        for (int i = 0; i < changes; ++i) {
            const char* g = i % 2 ? "/C" : "/B";
            const std::string fill = std::string(i % 3 ? "1 0 0" : "0 0 1") + " rg " + std::to_string(10 + (12 * i) % 80) +
                                     " 5 14 90 re f ";
            body += fresh ? "q " + clip + g + " gs " + fill + "Q " : "q " + std::string(g) + " gs " + fill + "Q ";
        }
        std::vector<std::string> objs = {mask("0.8"), mask("0.5"), mask("0.2")};
        objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << " + gs + " >>", body));
        return onePage("/F Do", "/XObject << /F 8 0 R >>", "", objs);
    };
    auto rawPoints = [](const PageDL& pd) {
        size_t n = 0;
        for (const DL& d : pd.dls) n += d.pts.size();
        return n;
    };
    RenderSetup rs;
    rs.bandH = 16;
    rs.compact = false;  // raw geometry kept to be counted
    Rendered few = render(page(4, false), rs), many = render(page(40, false), rs);
    CHECK((few.ok && many.ok));
    if (!(few.ok && many.ok)) return;
    CHECK(many.st.clipsReplayed > 0);
    // 36 more changes: their rectangles and soft-mask clips, not 36 more copies of the 6,000-point clip
    CHECK_MSG(rawPoints(many.pd) < rawPoints(few.pd) + 6000, std::to_string(rawPoints(few.pd)) + " " + std::to_string(rawPoints(many.pd)));
    for (bool compact : {false, true}) {
        rs.compact = compact;
        Rendered a = render(page(12, false), rs), b = render(page(12, true), rs);
        CHECK((a.ok && b.ok));
        if (a.ok && b.ok) CHECK(a.px == b.px);
    }
}

TEST_CASE("render: an image in a pattern cell larger than the view draws as the image drawn directly") {
    // An opaque 8 x 6 RGB image enlarged into a cell of 1000 px, so the copies are drawn over the device pixels:
    // every pixel equals the same image drawn on the page, with and without the CPU's kernels.
    std::string rgb;
    for (int i = 0; i < 8 * 6 * 3; ++i) rgb += char(uint8_t((i * 37 + 11) % 256));
    const std::string dict = "/Type /XObject /Subtype /Image /Width 8 /Height 6 /ColorSpace /DeviceRGB /BitsPerComponent 8";
    const std::string viaPattern =
        onePage("/Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "",
                {streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 100 100] /XStep 100 "
                           "/YStep 100 /Resources << /XObject << /Im0 6 0 R >> >>",
                           "q 80 0 0 60 10 20 cm /Im0 Do Q"),
                 streamObj(dict, rgb)});
    const std::string direct = onePage("q 80 0 0 60 10 20 cm /Im0 Do Q", "/XObject << /Im0 5 0 R >>", "", {streamObj(dict, rgb)});
    for (bool simd : {true, false}) {
        RenderSetup s;
        s.width = 1000;
        s.simd = simd;
        const Rendered a = render(viaPattern, s), b = render(direct, s);
        CHECK((a.ok && b.ok && a.w == b.w && a.h == b.h));
        CHECK(a.px == b.px);
        CHECK(!near(a.at(500, 500), 255, 255, 255));  // the image is there
    }
}

TEST_CASE("render: CalRGB spaces written again in each form convert alike, images too") {
    // Two forms, each with its own direct CalRGB array of the same numbers (gamma 1.8, not sRGB's curve), and an
    // image in the same space: the fills match, the image matches them, and none is the uncorrected 128.
    const std::string cal = "[/CalRGB << /Gamma [1.8 1.8 1.8] /Matrix [0.412399 0.212601 0.0193024 "
                            "0.357605 0.715195 0.119202 0.180496 0.0722046 0.9505] /WhitePoint [0.9505 1 1.089] >>]";
    auto form = [&](const char* rect) {
        return streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /ColorSpace << /C " + cal + " >> >>",
                         std::string("/C cs 0.50196 0.50196 0.50196 sc ") + rect + " re f");
    };
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 2 /Height 2 /BitsPerComponent 8 /ColorSpace " + cal,
                                      std::string(12, '\x80'));
    Rendered r = render(onePage("q /F0 Do Q q /F1 Do Q q 100 0 0 50 0 50 cm /Im0 Do Q",
                                "/XObject << /F0 5 0 R /F1 6 0 R /Im0 7 0 R >>", "",
                                {form("0 0 50 50"), form("50 0 50 50"), img}));
    CHECK(r.ok);
    const uint32_t a = r.at(25, 75), b = r.at(75, 75), c = r.at(50, 25);
    CHECK(a == b);
    CHECK(std::abs(int(R(a)) - 128) > 2);
    CHECK(std::abs(int(R(c)) - int(R(a))) <= 2);
    CHECK(std::abs(int(G(c)) - int(G(a))) <= 2);
}

namespace {
// A zlib stream of stored (uncompressed) blocks: the data's bytes appear in it as they are.
std::string zlibStored(const std::string& data) {
    std::string z = "\x78\x01";
    size_t k = 0;
    do {
        const size_t n = std::min<size_t>(65535, data.size() - k);
        const bool last = k + n == data.size();
        z += char(last ? 1 : 0);
        z += char(n & 0xff); z += char(n >> 8);
        z += char(~n & 0xff); z += char((~n >> 8) & 0xff);
        z.append(data, k, n);
        k += n;
    } while (k < data.size());
    uint32_t a = 1, b = 0;
    for (unsigned char ch : data) { a = (a + ch) % 65521; b = (b + a) % 65521; }
    const uint32_t ad = b << 16 | a;
    for (int s = 24; s >= 0; s -= 8) z += char((ad >> s) & 0xff);
    return z;
}
}  // namespace

TEST_CASE("render: inline Flate image data holding EI and content-like text ends where its zlib stream does") {
    // 8 x 8 black RGB samples whose stored block starts with " EI Q q 1 0 0 rg 0 0 100 100 re f ": cut there, the
    // rest would paint the page red. The zlib stream ends before the real EI. With /L (PDF 2.0) as well.
    std::string px = " EI Q q 1 0 0 rg 0 0 100 100 re f ";
    px.resize(8 * 8 * 3, '\0');
    const std::string z = zlibStored(px);
    for (bool withL : {false, true}) {
        const std::string dict =
            "/W 8 /H 8 /BPC 8 /CS /RGB /F /Fl" + (withL ? " /L " + std::to_string(z.size()) : std::string());
        Rendered r = render(onePage("q 100 0 0 100 0 0 cm BI " + dict + " ID " + z + " EI Q"));
        CHECK(r.ok);
        CHECK(near(r.at(50, 50), 0, 0, 0));
        CHECK(near(r.at(5, 95), 0, 0, 0));
    }
    // Many " EI" in the data: the same, and quickly.
    std::string many;
    for (int i = 0; i < 20000; ++i) many += " EI";
    many.resize(200 * 300 * 3, '\0');
    Rendered r = render(onePage("q 100 0 0 100 0 0 cm BI /W 200 /H 300 /BPC 8 /CS /RGB /F /Fl ID " + zlibStored(many) +
                                " EI Q 1 0 0 rg 0 0 10 10 re f"));
    CHECK(r.ok);
    CHECK(near(r.at(50, 50), 0, 0, 0));
    CHECK(near(r.at(5, 95), 255, 0, 0));  // the content after the image still runs
}

TEST_CASE("fonts: a TrueType program followed by megabytes of padding draws as the program alone") {
    std::string ttf;
    {
        std::ifstream f(std::string(LEYENDA_TEST_FONT_DIR) + "/LiberationSans-Regular.ttf", std::ios::binary);
        CHECK(f.good());
        if (!f) return;
        ttf.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    auto page = [&](const std::string& program) {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << /Font << /F1 5 0 R "
              ">> >> >>");
        b.add(streamObj("", "BT /F1 40 Tf 10 30 Td (Hg) Tj ET"));
        b.add("<< /Type /Font /Subtype /TrueType /BaseFont /Sans /FirstChar 32 /LastChar 126 "
              "/Encoding /WinAnsiEncoding /FontDescriptor 6 0 R >>");
        b.add("<< /Type /FontDescriptor /FontName /Sans /Flags 32 /FontBBox [0 -200 1000 900] /ItalicAngle 0 "
              "/Ascent 900 /Descent -200 /CapHeight 700 /StemV 80 /FontFile2 7 0 R >>");
        b.add(streamObj("/Filter /FlateDecode", zlibCompress(program)));
        return render(b.build());
    };
    const Rendered a = page(ttf), b = page(ttf + std::string(size_t(24) << 20, '\0'));
    CHECK(a.ok);
    CHECK(b.ok);
    CHECK(a.px == b.px);
    size_t ink = 0;
    for (uint32_t p : a.px) ink += (p & 0xff) < 128;
    CHECK(ink > 50);
}

TEST_CASE("render: a transparency group under a soft mask is masked as a whole") {
    // Green, then blue over it, in one group under a mask of luminosity 0.5 over red: the group's result is
    // blue, and half of it shows (11.6.4.3). Masked object by object, green would show through the blue. A form
    // that is not a group paints its objects one by one, each masked on its own.
    const std::string mask = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceGray >>",
                                       ".5 g 0 0 100 100 re f");
    auto form = [](const char* group) {
        return streamObj(std::string("/Type /XObject /Subtype /Form /BBox [0 0 100 100] ") + group,
                         "0 1 0 rg 0 0 100 100 re f 0 0 1 rg 0 0 100 100 re f");
    };
    const std::string res = "/ExtGState << /M << /SMask << /S /Luminosity /G 5 0 R >> >> >> /XObject << /F 6 0 R >>";
    const std::string content = "1 0 0 rg 0 0 100 100 re f /M gs /F Do";
    auto near = [](uint32_t p, int r, int g, int b) {
        return std::abs(int(p & 0xff) - r) <= 3 && std::abs(int((p >> 8) & 0xff) - g) <= 3 && std::abs(int((p >> 16) & 0xff) - b) <= 3;
    };
    for (bool full : {true, false}) {
        RenderSetup rs;
        rs.thinFull = full;
        Rendered grouped = render(onePage(content, res, "", {mask, form("/Group << /S /Transparency >>")}), rs);
        Rendered plain = render(onePage(content, res, "", {mask, form("")}), rs);
        CHECK((grouped.ok && plain.ok));
        if (!(grouped.ok && plain.ok)) continue;
        CHECK(near(grouped.at(50, 50), 128, 0, 128));
        CHECK(near(plain.at(50, 50), 64, 64, 128));
    }
}

TEST_CASE("render: an embedded CMap uses another embedded CMap named by /UseCMap in its dictionary") {
    const std::string ttf = fileBytes(std::string(LEYENDA_TEST_FONT_DIR) + "/LiberationSans-Regular.ttf");
    CHECK(ttf.size() > 1000);
    if (ttf.size() <= 1000) return;
    auto cmap = [](const std::string& name, const std::string& use, const std::string& body) {
        return "/CIDInit /ProcSet findresource begin 12 dict begin begincmap " + use + "/CMapName /" + name +
               " def 1 begincodespacerange <0000> <FFFF> endcodespacerange " + body +
               " endcmap CMapName currentdict /CMap defineresource pop end end";
    };
    const std::string info = "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >>";
    // Code 0x0041 is mapped only by the parent (to glyph 43, 'H'); code 0x0042 by the child.
    auto page = [&](const std::string& encoding, const std::string& text) {
        std::vector<std::string> objs = {
            "<< /Type /Font /Subtype /Type0 /BaseFont /Sans /Encoding " + encoding + " /DescendantFonts [6 0 R] >>",
            "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /Sans " + info +
                " /FontDescriptor 7 0 R /DW 1000 /CIDToGIDMap /Identity >>",
            "<< /Type /FontDescriptor /FontName /Sans /Flags 32 /FontBBox [0 -200 1000 900] /ItalicAngle 0 "
            "/Ascent 900 /Descent -200 /CapHeight 700 /StemV 80 /FontFile2 8 0 R >>",
            streamObj("/Length1 " + std::to_string(ttf.size()), ttf),
            streamObj("/Type /CMap /CMapName /Child " + info + " /UseCMap 10 0 R",
                      cmap("Child", "/Parent usecmap ", "1 begincidrange <0042> <0042> 44 endcidrange")),
            streamObj("/Type /CMap /CMapName /Parent " + info,
                      cmap("Parent", "", "1 begincidrange <0041> <0041> 43 endcidrange"))};
        return render(onePage("BT /F1 60 Tf 20 30 Td " + text + " Tj ET", "/Font << /F1 5 0 R >>", "", objs));
    };
    const Rendered refH = page("/Identity-H", "<002B>"), refI = page("/Identity-H", "<002C>");
    size_t ink = 0;
    for (uint32_t p : refH.px) ink += R(p) < 128;
    CHECK(ink > 50);
    const Rendered h = page("9 0 R", "<0041>"), i = page("9 0 R", "<0042>");
    CHECK((h.ok && i.ok));
    CHECK(h.px == refH.px);
    CHECK(i.px == refI.px);
}

TEST_CASE("render: embedded CMaps that use one another, any number deep") {
    const std::string ttf = fileBytes(std::string(LEYENDA_TEST_FONT_DIR) + "/LiberationSans-Regular.ttf");
    CHECK(ttf.size() > 1000);
    if (ttf.size() <= 1000) return;
    const std::string info = "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >>";
    // CMaps 9 .. 8 + n, each using the next; CMap i maps code 0x2000 + i, to glyph 43 ('H') in the last one only.
    // 'loop': the last uses the first again.
    auto page = [&](const std::string& encoding, int n, bool loop, const std::string& text) {
        std::vector<std::string> objs = {
            "<< /Type /Font /Subtype /Type0 /BaseFont /Sans /Encoding " + encoding + " /DescendantFonts [6 0 R] >>",
            "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /Sans " + info +
                " /FontDescriptor 7 0 R /DW 1000 /CIDToGIDMap /Identity >>",
            "<< /Type /FontDescriptor /FontName /Sans /Flags 32 /FontBBox [0 -200 1000 900] /ItalicAngle 0 "
            "/Ascent 900 /Descent -200 /CapHeight 700 /StemV 80 /FontFile2 8 0 R >>",
            streamObj("/Length1 " + std::to_string(ttf.size()), ttf)};
        for (int i = 0; i < n; ++i) {
            const int up = i + 1 < n ? 10 + i : loop ? 9 : 0;
            char code[16];
            std::snprintf(code, sizeof code, "%04X", 0x2000 + i);
            const std::string name = "/P" + std::to_string(i);
            const std::string use = up ? "/P" + std::to_string(up - 9) + " usecmap " : "";
            objs.push_back(streamObj(
                "/Type /CMap /CMapName " + name + " " + info + (up ? " /UseCMap " + std::to_string(up) + " 0 R" : ""),
                "/CIDInit /ProcSet findresource begin 12 dict begin begincmap " + use + "/CMapName " + name +
                    " def 1 begincodespacerange <0000> <FFFF> endcodespacerange 1 begincidrange <" + code + "> <" +
                    code + "> " + (i + 1 == n ? "43" : "0") + " endcidrange endcmap CMapName currentdict /CMap "
                    "defineresource pop end end"));
        }
        return render(onePage("BT /F1 60 Tf 20 30 Td " + text + " Tj ET", "/Font << /F1 5 0 R >>", "", objs));
    };
    const Rendered ref = page("/Identity-H", 0, false, "<002B>"), none = page("/Identity-H", 0, false, "<0000>");
    CHECK(ref.px != none.px);
    for (int n : {5, 20, 300, 1024})
        for (bool loop : {false, true}) {
            char last[16];
            std::snprintf(last, sizeof last, "<%04X>", 0x2000 + n - 1);
            const Rendered r = page("9 0 R", n, loop, last);
            CHECK_MSG(r.ok, std::to_string(n));
            CHECK_MSG(r.px == ref.px, std::to_string(n) + (loop ? " looped" : ""));
        }
}

TEST_CASE("render: a closed subpath that comes back to its start joins there as at its other corners") {
    // A square whose last lineto returns to the start before closepath, as glyph outlines do: the corner at the
    // start is a miter like the others, not a join with the zero-length closing segment.
    auto page = [](const std::string& path) { return render(onePage("8 w 0 j 0 0 1 RG " + path + " S")); };
    const Rendered plain = page("20 20 m 20 80 l 80 80 l 80 20 l h"), back = page("20 20 m 20 80 l 80 80 l 80 20 l 20 20 l h");
    CHECK((plain.ok && back.ok));
    CHECK(back.px == plain.px);
}

TEST_CASE("render: stroked text takes the line join and cap of the graphics state") {
    const std::string ttf = fileBytes(std::string(LEYENDA_TEST_FONT_DIR) + "/LiberationSans-Regular.ttf");
    CHECK(ttf.size() > 1000);
    if (ttf.size() <= 1000) return;
    auto page = [&](const std::string& join) {
        std::vector<std::string> objs = {
            "<< /Type /Font /Subtype /TrueType /BaseFont /Sans /FirstChar 32 /LastChar 126 "
            "/Encoding /WinAnsiEncoding /FontDescriptor 6 0 R >>",
            "<< /Type /FontDescriptor /FontName /Sans /Flags 32 /FontBBox [0 -200 1000 900] /ItalicAngle 0 "
            "/Ascent 900 /Descent -200 /CapHeight 700 /StemV 80 /FontFile2 7 0 R >>",
            streamObj("/Length1 " + std::to_string(ttf.size()), ttf)};
        return render(onePage("0 0 1 RG 1 Tr 6 w " + join + " j BT /F1 90 Tf 10 20 Td (H) Tj ET", "/Font << /F1 5 0 R >>",
                              "", objs));
    };
    auto ink = [](const Rendered& r) {
        size_t n = 0;
        for (uint32_t p : r.px) n += R(p) < 128;
        return n;
    };
    // The square corners of an H: mitered they reach past the bevels, rounded they lie between.
    const Rendered miter = page("0"), round = page("1"), bevel = page("2");
    CHECK((miter.ok && round.ok && bevel.ok));
    const size_t m = ink(miter), r = ink(round), b = ink(bevel);
    CHECK(m > r);
    CHECK(r > b);
}

TEST_CASE("render: stroked text follows the dash pattern") {
    const std::string ttf = fileBytes(std::string(LEYENDA_TEST_FONT_DIR) + "/LiberationSans-Regular.ttf");
    CHECK(ttf.size() > 1000);
    if (ttf.size() <= 1000) return;
    auto page = [&](const std::string& dash) {
        std::vector<std::string> objs = {
            "<< /Type /Font /Subtype /TrueType /BaseFont /Sans /FirstChar 32 /LastChar 126 "
            "/Encoding /WinAnsiEncoding /FontDescriptor 6 0 R >>",
            "<< /Type /FontDescriptor /FontName /Sans /Flags 32 /FontBBox [0 -200 1000 900] /ItalicAngle 0 "
            "/Ascent 900 /Descent -200 /CapHeight 700 /StemV 80 /FontFile2 7 0 R >>",
            streamObj("/Length1 " + std::to_string(ttf.size()), ttf)};
        return render(onePage("0 0 1 RG 1 Tr 2 w " + dash + " BT /F1 90 Tf 10 20 Td (H) Tj ET", "/Font << /F1 5 0 R >>",
                              "", objs));
    };
    auto ink = [](const Rendered& r) {
        size_t n = 0;
        for (uint32_t p : r.px) n += R(p) < 128;
        return n;
    };
    const Rendered solid = page(""), dashed = page("[4 4] 0 d"), fine = page("[.01 .01] 0 d");
    CHECK((solid.ok && dashed.ok && fine.ok));
    const size_t s = ink(solid), d = ink(dashed);
    CHECK(s > 200);
    CHECK(d > s * 3 / 10);
    CHECK(d < s * 7 / 10);
    // Dashes far finer than a pixel: the outline at about half its ink, not solid.
    double sumS = 0, sumF = 0;
    for (size_t k = 0; k < solid.px.size(); ++k) sumS += 255 - R(solid.px[k]), sumF += 255 - R(fine.px[k]);
    CHECK(sumF > sumS * 0.35);
    CHECK(sumF < sumS * 0.65);
}

TEST_CASE("render: a pattern cell small one way only keeps its marks the other way") {
    // A cell 50 units wide and 0.2 high (a fifth of a pixel) painted blue on its left half, over yellow: the
    // columns stay blue and yellow, averaged over the cell's height only, not into one colour. The same cell turned
    // a quarter (narrow and tall) gives the same rows.
    auto page = [](bool narrow) {
        const std::string pat = streamObj(
            std::string("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /Resources << >> ") +
                (narrow ? "/BBox [0 0 .2 50] /XStep .2 /YStep 50" : "/BBox [0 0 50 .2] /XStep 50 /YStep .2"),
            narrow ? "0 0 1 rg 0 0 .2 25 re f" : "0 0 1 rg 0 0 25 .2 re f");
        return onePage("1 1 0 rg 0 0 100 100 re f /Pattern cs /P scn 0 0 100 100 re f", "/Pattern << /P 5 0 R >>", "", {pat});
    };
    auto near = [](uint32_t p, int r, int g, int b) {
        return std::abs(int(p & 0xff) - r) <= 3 && std::abs(int((p >> 8) & 0xff) - g) <= 3 && std::abs(int((p >> 16) & 0xff) - b) <= 3;
    };
    for (bool full : {true, false})
        for (bool narrow : {false, true}) {
            RenderSetup rs;
            rs.thinFull = full;
            Rendered r = render(page(narrow), rs);
            CHECK(r.ok);
            if (!r.ok) continue;
            for (int i : {5, 20, 55, 70}) {  // device px along the long side: inside a blue mark
                CHECK(near(narrow ? r.at(40, 99 - i) : r.at(i, 40), 0, 0, 255));
                CHECK(near(narrow ? r.at(40, 99 - (i + 25)) : r.at(i + 25, 40), 255, 255, 0));
            }
        }
}

TEST_CASE("render: a mesh in a single tint interpolates the tint, then converts it") {
    // Two triangles over the page, tint 0 on the left and 1 on the right, in a Separation whose tint transform
    // is red under .2, blue over .8 and green between: the middle of the page is green. Converting each vertex
    // first and then interpolating would give a mix of red and blue there.
    std::string v;
    auto put16 = [&](int x) { v += char(x >> 8), v += char(x & 0xff); };
    for (auto [x, y] : {std::pair{0, 0}, {65535, 0}, {0, 65535}, {65535, 0}, {0, 65535}, {65535, 65535}}) {
        v += char(0);
        put16(x), put16(y);
        v += char(x ? 255 : 0);
    }
    const std::string fn = "{ dup .2 lt { pop 1 0 0 } { .8 gt { 0 0 1 } { 0 1 0 } ifelse } ifelse }";
    const std::string pdf = onePage(
        "/M sh", "/Shading << /M 5 0 R >>", "",
        {streamObj("/ShadingType 4 /ColorSpace [/Separation /T /DeviceRGB 6 0 R] /BitsPerCoordinate 16 /BitsPerComponent 8 "
                   "/BitsPerFlag 8 /Decode [0 100 0 100 0 1]", v),
         streamObj("/FunctionType 4 /Domain [0 1] /Range [0 1 0 1 0 1]", fn)});
    for (bool full : {true, false}) {
        RenderSetup rs;
        rs.thinFull = full;
        Rendered r = render(pdf, rs);
        CHECK(r.ok);
        if (!r.ok) continue;
        const uint32_t p = r.at(50, 50);
        CHECK((p & 0xff) < 8);
        CHECK(((p >> 8) & 0xff) > 247);
        CHECK(((p >> 16) & 0xff) < 8);
    }
}

namespace {
// n forms, each drawing the next (distinct objects, so not a cycle), the last a blue square over red.
std::string nestedForms(int n, const char* group) {
    std::vector<std::string> forms;
    for (int k = 0; k < n; ++k)
        forms.push_back(streamObj(std::string("/Type /XObject /Subtype /Form /BBox [0 0 100 100] ") + group +
                                      " /Resources << /XObject << /F " + std::to_string(6 + k) + " 0 R >> >>",
                                  k == n - 1 ? "0 0 1 rg 20 20 60 60 re f" : "/F Do"));
    return onePage("1 0 0 rg 0 0 100 100 re f /F Do", "/XObject << /F 5 0 R >>", "", forms);
}
}  // namespace

TEST_CASE("render: forty forms with groups nested in each other draw the innermost one") {
    for (const char* group : {"", "/Group << /S /Transparency /I true >>"})
        for (bool full : {true, false}) {
            RenderSetup rs;
            rs.thinFull = full;
            Rendered r = render(nestedForms(40, group), rs);
            CHECK(r.ok);
            if (!r.ok) continue;
            CHECK(r.at(50, 50) == 0xffff0000u);  // blue
            CHECK(r.at(5, 5) == 0xff0000ffu);    // red
            CHECK(r.pd.dropped == 0);
        }
}

namespace {
// n negations around a reference to object 'group': [/Not [/Not ... g 0 R]].
std::string notChain(int n, int group) {
    std::string s;
    for (int k = 0; k < n; ++k) s += "[/Not ";
    s += std::to_string(group) + " 0 R";
    s += std::string(size_t(n), ']');
    return s;
}

// A page with groups 5 (on) and 6 (off), and a membership dictionary (7) with the given visibility expression,
// marking a blue square over red.
std::string veOnePage(const std::string& ve) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [5 0 R 6 0 R] /D << /OFF [6 0 R] >> >> >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R "
          "/Resources << /Properties << /M 7 0 R >> >> >>");
    b.add(streamObj("", "1 0 0 rg 0 0 100 100 re f /OC /M BDC 0 0 1 rg 20 20 60 60 re f EMC"));
    b.add("<< /Type /OCG /Name (On) >>");
    b.add("<< /Type /OCG /Name (Off) >>");
    b.add("<< /Type /OCMD /OCGs [6 0 R] /VE " + ve + " >>");
    return b.build();
}
}  // namespace

TEST_CASE("render: a visibility expression decides instead of the groups it lists") {
    const struct {
        const char* ve;
        bool shown;
    } cases[] = {
        {"5 0 R", true},
        {"[/Not 5 0 R]", false},
        {"[/And 5 0 R 6 0 R]", false},
        {"[/Or 5 0 R 6 0 R]", true},
        {"[/And 5 0 R [/Not 6 0 R]]", true},
        {"[/Or [/Not 5 0 R] 6 0 R]", false},
        {"[/And [/Or 6 0 R 5 0 R] [/Not [/And 5 0 R 6 0 R]] 5 0 R]", true},
    };
    for (const auto& k : cases) {
        Rendered r = render(veOnePage(k.ve));
        CHECK_MSG(r.ok, k.ve);
        CHECK_MSG(r.at(50, 50) == (k.shown ? 0xffff0000u : 0xff0000ffu), k.ve);  // blue or red
    }
}

TEST_CASE("render: a visibility expression nested hundreds of levels deep") {
    // No nesting limit in the expression: an even number of negations over a group that is on shows the
    // content, an odd one hides it, and over the group that is off the other way round.
    for (int n : {33, 64, 65, 66, 200, 253, 254}) {
        const bool even = n % 2 == 0;
        const std::string about = std::to_string(n) + " negations";
        Rendered on = render(veOnePage(notChain(n, 5)));
        CHECK_MSG(on.ok, about);
        CHECK_MSG(on.at(50, 50) == (even ? 0xffff0000u : 0xff0000ffu), about + " over the group that is on");
        Rendered off = render(veOnePage(notChain(n, 6)));
        CHECK_MSG(off.ok, about);
        CHECK_MSG(off.at(50, 50) == (even ? 0xff0000ffu : 0xffff0000u), about + " over the group that is off");
    }
}

#if __has_include(<pthread.h>)
#include <pthread.h>
TEST_CASE("render: objects nested to the depth limit are read at the deepest form on a 512 KB thread") {
    // 64 forms, each drawing the next; each marks a green fill with a membership dictionary of its own, read
    // only when that form is drawn, whose expression is 255 negations deep over a group that is on: hidden.
    // The innermost form draws a blue square. The objects are read with the stack the forms have taken.
    constexpr int kForms = 64, kNots = 255;
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [5 0 R] >> >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R "
          "/Resources << /XObject << /F 6 0 R >> >> >>");
    b.add(streamObj("", "1 0 0 rg 0 0 100 100 re f /F Do"));
    b.add("<< /Type /OCG /Name (On) >>");
    for (int k = 0; k < kForms; ++k) {  // form k is object 6 + 2k, its membership dictionary 7 + 2k
        const bool last = k == kForms - 1;
        std::string res = "/Properties << /M " + std::to_string(7 + 2 * k) + " 0 R >>";
        if (!last) res += " /XObject << /F " + std::to_string(8 + 2 * k) + " 0 R >>";
        b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << " + res + " >>",
                        std::string("/OC /M BDC 0 1 0 rg 0 0 100 100 re f EMC ") +
                            (last ? "0 0 1 rg 20 20 60 60 re f" : "/F Do")));
        b.add("<< /Type /OCMD /VE " + notChain(kNots, 5) + " >>");
    }
    struct Job {
        std::string pdf;
        Rendered r;
    } job{b.build(), {}};
    pthread_attr_t at;
    pthread_attr_init(&at);
    CHECK(pthread_attr_setstacksize(&at, 512 * 1024) == 0);
    pthread_t th;
    auto body = [](void* p) -> void* {
        Job& j = *static_cast<Job*>(p);
        RenderSetup rs;
        rs.threads = 1;
        j.r = render(j.pdf, rs);
        return nullptr;
    };
    const bool started = pthread_create(&th, &at, body, &job) == 0;
    CHECK(started);
    if (started) pthread_join(th, nullptr);
    pthread_attr_destroy(&at);
    if (!started) return;
    CHECK(job.r.ok);
    // Instrumented or unoptimised builds take several times the stack per level: there the forms or the
    // objects may be cut sooner, and only surviving is checked.
    if (kFrameGrowth > 1) return;
    CHECK(job.r.pd.dropped == 0);
    CHECK(job.r.at(5, 5) == 0xff0000ffu);    // red: no green anywhere
    CHECK(job.r.at(50, 50) == 0xffff0000u);  // the innermost form's blue
}

TEST_CASE("render: three hundred nested forms are drawn from a 512 KB thread without running out of stack") {
    // The interpreter's stack guard stops the first reading before a small thread's stack ends; the page is then
    // read again on a large one.
    struct Job {
        std::string pdf;
        Rendered r;
    } job{nestedForms(300, ""), {}};
    pthread_attr_t at;
    pthread_attr_init(&at);
    CHECK(pthread_attr_setstacksize(&at, 512 * 1024) == 0);
    pthread_t th;
    auto body = [](void* p) -> void* {
        Job& j = *static_cast<Job*>(p);
        RenderSetup rs;
        rs.threads = 1;
        j.r = render(j.pdf, rs);
        return nullptr;
    };
    const bool started = pthread_create(&th, &at, body, &job) == 0;
    CHECK(started);
    if (started) pthread_join(th, nullptr);
    pthread_attr_destroy(&at);
    if (!started) return;
    CHECK(job.r.ok);
    CHECK(job.r.pd.dropped == 0);
    CHECK(job.r.at(5, 5) == 0xff0000ffu);
    CHECK(job.r.at(50, 50) == 0xffff0000u);  // the innermost form
}

TEST_CASE("render: sixty-four nested forms are drawn whole on a 512 KB thread") {
    // The depth limit, not the stack guard, decides: a level of nesting takes little enough stack for the guard's
    // budget to hold all of them. Instrumented or unoptimised builds take far more stack per level: there the
    // guard may cut sooner, and the cut must then be reported.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__) || !defined(__OPTIMIZE__)
    constexpr bool heavyFrames = true;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
    constexpr bool heavyFrames = true;
#else
    constexpr bool heavyFrames = false;
#endif
#else
    constexpr bool heavyFrames = false;
#endif
    for (const char* group : {"", "/Group << /S /Transparency /I true >>"}) {
        struct Job {
            std::string pdf;
            Rendered r;
        } job{nestedForms(64, group), {}};
        pthread_attr_t at;
        pthread_attr_init(&at);
        CHECK(pthread_attr_setstacksize(&at, 512 * 1024) == 0);
        pthread_t th;
        auto body = [](void* p) -> void* {
            Job& j = *static_cast<Job*>(p);
            RenderSetup rs;
            rs.threads = 1;
            j.r = render(j.pdf, rs);
            return nullptr;
        };
        const bool started = pthread_create(&th, &at, body, &job) == 0;
        CHECK(started);
        if (started) pthread_join(th, nullptr);
        pthread_attr_destroy(&at);
        if (!started) return;
        CHECK(job.r.ok);
        CHECK(job.r.at(5, 5) == 0xff0000ffu);
        if (heavyFrames && job.r.pd.dropped != 0) {
            CHECK(job.r.pd.dropped == kDropFormDepth);
            continue;
        }
        CHECK(job.r.pd.dropped == 0);
        CHECK(job.r.at(50, 50) == 0xffff0000u);  // the innermost form's blue
    }
}
#endif

TEST_CASE("render: a band takes only the clips around what it draws, with the same pixels") {
    // Fifty columns as tall as the page, each clipping one small fill in a different band, inside an outer clip;
    // a round clip with a fill crossing many bands; clips around nothing; a pop with no clip open.
    std::string c = "Q q 5 5 90 90 re W n ";
    for (int k = 0; k < 50; ++k) {
        const int x = 5 + (k % 9) * 10, y = 95 - k * 9 / 5;
        c += "q " + std::to_string(x) + " 0 6 100 re W n " + std::to_string(k % 3 == 0) + " " +
             std::to_string(k % 3 == 1) + " 0.6 rg " + std::to_string(x - 2) + " " + std::to_string(y - 3) +
             " 9 2.5 re f Q ";
    }
    c += "q 50 50 m 80 50 l 80 80 50 80 50 50 c h W n 0 0 1 rg 30 10 60 80 re f Q ";
    c += "q 10 10 20 20 re W n q 0 0 5 5 re W n Q Q Q";
    const std::string pdf = onePage(c);
    RenderSetup one;
    one.bandH = 100;  // the whole page in one band
    Rendered ref = render(pdf, one);
    CHECK(ref.ok);
    for (bool index : {false, true})
        for (int threads : {1, 4}) {
            RenderSetup rs;
            rs.bandH = 4;
            rs.index = index;
            rs.threads = threads;
            Rendered r = render(pdf, rs);
            CHECK(r.ok);
            CHECK(r.px == ref.px);
            // Every column clip is pushed in the bands its fill is drawn in, not in all twenty-five.
            CHECK(r.st.clipsRect < 50 * 4);
        }
}

TEST_CASE("render: a band's pixels do not depend on the bands drawn before it") {
    // At 10 px per unit, in bands of 16 rows. The bands above hold rows of more than two thousand edges that
    // cancel out (summed in doubles, then put back in floats) just left of a 16-px block; the last band, drawn
    // after them by the same thread, has thousands of pixels partly covered on the same rows. They must be
    // what they are without the others.
    std::string deep;
    for (int i = 0; i < 1500; ++i) {
        char b[160];
        const double l = 10.37 + i * 0.01313, r = 46.205 + (i % 11) * 0.0077;  // right edges in px 462
        snprintf(b, sizeof b, "%.5f 10 m %.5f 10 l %.5f 100 l %.5f 100 l h ", l, r, r, l + 0.291);
        deep += b;
    }
    std::string ramps = "0 g ";  // in each row of the last band, a ramp of coverage from 5 % to 95 %
    for (int r = 992; r < 1000; ++r) {
        const double y = 100 - r * 0.1;  // the row's top
        char b[160];
        snprintf(b, sizeof b, "46.4 %.3f m 99 %.3f l 99 %.3f l 46.4 %.3f l h ", y - 0.1, y - 0.1, y - 0.005, y - 0.095);
        ramps += b;
    }
    ramps += "f";
    RenderSetup rs;
    rs.width = 1000;
    rs.threads = 1;
    rs.bandH = 16;
    const Rendered both = render(onePage("0 g " + deep + "f " + ramps), rs), alone = render(onePage(ramps), rs);
    CHECK((both.ok && alone.ok));
    int diff = 0;
    for (int y = 992; y < 1000; ++y)
        for (int x = 0; x < 1000; ++x) diff += both.at(x, y) != alone.at(x, y);
    CHECK(diff == 0);
}

TEST_CASE("render: a filled circle covers its area") {
    // Discs drawn with four Bezier quarters, which stay within 0.03 % of the true circle: the ink they leave must
    // be the circle's area, large or a few pixels wide. Chords through points of the curve all fall inside it.
    auto disc = [](double cx, double cy, double r) {
        const double k = 0.5523 * r;
        char b[512];
        snprintf(b, sizeof b,
                 "%.4f %.4f m %.4f %.4f %.4f %.4f %.4f %.4f c %.4f %.4f %.4f %.4f %.4f %.4f c "
                 "%.4f %.4f %.4f %.4f %.4f %.4f c %.4f %.4f %.4f %.4f %.4f %.4f c h ",
                 cx + r, cy, cx + r, cy + k, cx + k, cy + r, cx, cy + r, cx - k, cy + r, cx - r, cy + k, cx - r, cy,
                 cx - r, cy - k, cx - k, cy - r, cx, cy - r, cx + k, cy - r, cx + r, cy - k, cx + r, cy);
        return std::string(b);
    };
    auto ink = [](const Rendered& r) {
        double s = 0;
        for (uint32_t p : r.px) s += (255 - R(p)) / 255.0;
        return s;
    };
    const double pi = 3.14159265358979;
    const Rendered big = render(onePage("0 g " + disc(50.3, 49.6, 40) + "f"));
    CHECK(big.ok);
    CHECK(std::fabs(ink(big) / (pi * 40 * 40) - 1) < 0.002);
    std::string small;
    for (int i = 0; i < 25; ++i) small += disc(10.17 + (i % 5) * 20, 10.41 + (i / 5) * 20, 2.5);
    const Rendered few = render(onePage("0 g " + small + "f"));
    CHECK(few.ok);
    CHECK(std::fabs(ink(few) / (25 * pi * 2.5 * 2.5) - 1) < 0.02);
}

TEST_CASE("render: a pattern in a knockout group knocks out by its cell's shape, not its opacity") {
    // A knockout group fills a square in green, then the whole page with a pattern whose cell is covered in
    // blue at /ca .5. The pattern replaces the square: blue at half over the white page, everywhere (11.4.6.2:
    // the cell's opacity is opacity, its shape is where it paints). Upright cells, and cells turned (a filtered
    // tile). Outside a knockout group the same fill stays a half blue over the square.
    auto page = [](bool knockout, const std::string& matrix) {
        const std::vector<std::string> objs = {
            streamObj(std::string("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /Pattern << /P 6 0 R >> >> "
                                  "/Group << /S /Transparency /K ") + (knockout ? "true" : "false") + " >>",
                      "0 1 0 rg 10 10 80 80 re f /Pattern cs /P scn 0 0 100 100 re f"),
            streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 2 2] /XStep 2 /YStep 2 " + matrix +
                          " /Resources << /ExtGState << /A << /ca .5 >> >> >>",
                      "/A gs 0 0 1 rg 0 0 2 2 re f")};
        return onePage("/K Do", "/XObject << /K 5 0 R >>", "", objs);
    };
    for (const char* m : {"", "/Matrix [0.8 0.6 -0.6 0.8 0 0]"})
        for (bool thin : {true, false}) {
            RenderSetup rs;
            rs.thinFull = thin;
            const Rendered ko = render(page(true, m), rs), plain = render(page(false, m), rs);
            CHECK((ko.ok && plain.ok));
            const uint32_t in = ko.at(50, 50), out = ko.at(5, 5), over = plain.at(50, 50);
            // blue at half over white: (127, 127, 255)
            CHECK(std::abs(int(R(in)) - 128) <= 2);
            CHECK(std::abs(int(G(in)) - 128) <= 2);
            CHECK(B(in) >= 253);
            CHECK(in == out);
            // over the green square, not knocked out: (0, 127, 128)
            CHECK(R(over) <= 2);
            CHECK(std::abs(int(G(over)) - 128) <= 2);
        }
}

TEST_CASE("render: a disc made of many short arcs covers its area") {
    // Outlines made of many short curves, as glyphs are: each curve flattens to a few chords, and the two at its
    // ends count as much as the inner ones. A disc of 16 arcs (each within 1e-6 of the circle) must leave the
    // circle's area, as one of four arcs does.
    auto disc = [](double cx, double cy, double r, int arcs) {
        const double pi = 3.14159265358979, th = 2 * pi / arcs, k = 4.0 / 3.0 * std::tan(th / 4) * r;
        std::string s;
        char b[256];
        snprintf(b, sizeof b, "%.5f %.5f m ", cx + r, cy);
        s += b;
        for (int i = 0; i < arcs; ++i) {
            const double a0 = i * th, a1 = a0 + th;
            snprintf(b, sizeof b, "%.5f %.5f %.5f %.5f %.5f %.5f c ", cx + r * std::cos(a0) - k * std::sin(a0),
                     cy + r * std::sin(a0) + k * std::cos(a0), cx + r * std::cos(a1) + k * std::sin(a1),
                     cy + r * std::sin(a1) - k * std::cos(a1), cx + r * std::cos(a1), cy + r * std::sin(a1));
            s += b;
        }
        return s + "h ";
    };
    auto ink = [](const Rendered& r) {
        double s = 0;
        for (uint32_t p : r.px) s += (255 - R(p)) / 255.0;
        return s;
    };
    const double pi = 3.14159265358979;
    for (double r : {40.0, 12.0}) {
        const Rendered img = render(onePage("0 g " + disc(50.3, 49.6, r, 16) + "f"));
        CHECK(img.ok);
        CHECK(std::fabs(ink(img) / (pi * r * r) - 1) < 0.0005);
    }
}

TEST_CASE("render: a Normal group blends the nonlinear groups inside it point by point") {
    // An isolated group drawn with the Normal blend holds a group of strips finer than a pixel (white and black,
    // 0.01 units wide each), then the same group with Difference. At every point a strip meets itself: white less
    // white and black less black are both black. Blended over the first group's pixel means (grey) instead, the
    // strips would come out grey 128.
    std::string strips;
    for (int i = 0; i < 50; ++i) {
        char seg[96];
        snprintf(seg, sizeof seg, "1 1 1 RG 0.01 w %.3f 0 m %.3f 1 l S 0 0 0 RG %.3f 0 m %.3f 1 l S ", 0.005 + 0.02 * i,
                 0.005 + 0.02 * i, 0.015 + 0.02 * i, 0.015 + 0.02 * i);
        strips += seg;
    }
    std::string grid;
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 20; ++x) grid += "q 1 0 0 1 " + std::to_string(x) + " " + std::to_string(y) + " cm /L Do Q ";
    const std::vector<std::string> objs = {
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 1 1]", strips),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 20 16] /Resources << /XObject << /L 5 0 R >> >>", grid),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 20 16] /Group << /S /Transparency /I true >> /Resources << /XObject << /M 6 0 R >> >>", "/M Do"),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 20 16] /Group << /S /Transparency /I true >> "
                  "/Resources << /XObject << /G 7 0 R >> /ExtGState << /D << /BM /Difference >> >> >>",
                  "/G Do /D gs /G Do"),
    };
    const std::string page = onePage("0.5 g 0 0 100 100 re f q 1 0 0 1 40 40 cm /P Do Q", "/XObject << /P 8 0 R >>", "", objs);
    for (bool thinFull : {false, true}) {
        RenderSetup rs;
        rs.width = 700;
        rs.thinFull = thinFull;
        const Rendered r = render(page, rs);
        CHECK(r.ok);
        double sum = 0;
        int n = 0;
        for (int y = 330; y < 400; ++y)
            for (int x = 300; x < 400; ++x) sum += R(r.at(x, y)), ++n;
        CHECK_MSG(sum / n < 8, "thinFull " + std::to_string(thinFull) + ": " + std::to_string(sum / n));
    }
}

// ---- fast paths beside ordinary content -----------------------------------------------------------------------
// Every shortcut for extreme input must still draw the ordinary content that shares its page: text, boxes, lines
// and translucent boxes at seeded positions, under, over and between the extreme content. Where the shortcut can
// be turned off, both ways must agree; where it cannot, the page must equal the ordinary content alone outside
// the extreme content's footprint, and the solid inside of opaque content drawn over it must keep its colour.
namespace {
struct MixRng {
    uint64_t s;
    uint32_t next() { s = s * 6364136223846793005ull + 1442695040888963407ull; return uint32_t(s >> 33); }
    float uni(float a, float b) { return a + (b - a) * float(next() % 100000u) / 100000.f; }
    int pick(int n) { return int(next() % uint32_t(n)); }
};
const char* const kMixFont = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >> ";
const char* const kMixHalf = "/Half << /ca 0.5 /CA 0.5 >> ";
// Resources: the font, /Half and the graphics states in gs, and the rest.
std::string mixRes(const std::string& gs = "", const std::string& rest = "") {
    return std::string(kMixFont) + "/ExtGState << " + kMixHalf + gs + " >> " + rest;
}
// n ordinary items on a 100 x 100 page; opaque only when asked (for the solid-colour check).
std::string ordinary(MixRng& r, int n, bool translucent = true) {
    static const char* const kWords[] = {"Ledger", "quiet ink", "Mg 42", "fox & dog", "Wy", "edge"};
    std::string s;
    char b[256];
    for (int i = 0; i < n; ++i) {
        const float x = r.uni(2, 90), y = r.uni(2, 95);
        float cr = float(r.pick(4)) / 3, cg = float(r.pick(4)) / 3, cb = float(r.pick(4)) / 3;
        if (cr == 1 && cg == 1 && cb == 1) cb = 0;  // never white: what is drawn must be seen
        switch (r.pick(translucent ? 4 : 3)) {
            case 0:
                snprintf(b, sizeof b, "q %.3f %.3f %.3f rg BT /F1 %.2f Tf %.3f %.3f Td (%s) Tj ET Q ", cr, cg, cb,
                         r.uni(4, 12), x, y, kWords[r.pick(6)]);
                break;
            case 1:
                snprintf(b, sizeof b, "q %.3f %.3f %.3f rg %.3f %.3f %.3f %.3f re f Q ", cr, cg, cb, x, y, r.uni(2, 25),
                         r.uni(2, 25));
                break;
            case 2:
                snprintf(b, sizeof b, "q %.3f %.3f %.3f RG %.3f w %d J %.3f %.3f m %.3f %.3f l S Q ", cr, cg, cb,
                         r.uni(0.2f, 4), r.pick(3), x, y, x + r.uni(-30, 30), y + r.uni(-30, 30));
                break;
            default:
                snprintf(b, sizeof b, "q /Half gs %.3f %.3f %.3f rg %.3f %.3f %.3f %.3f re f Q ", cr, cg, cb, x, y,
                         r.uni(5, 30), r.uni(5, 30));
        }
        s += b;
    }
    return s;
}
// Pixels of r not white, grown by d pixels: where content drawn there may reach.
std::vector<uint8_t> footprint(const Rendered& r, int d) {
    std::vector<uint8_t> m(r.px.size(), 0);
    for (int y = 0; y < r.h; ++y)
        for (int x = 0; x < r.w; ++x) {
            if ((r.at(x, y) & 0xffffff) == 0xffffff) continue;
            for (int j = std::max(0, y - d); j <= std::min(r.h - 1, y + d); ++j)
                for (int i = std::max(0, x - d); i <= std::min(r.w - 1, x + d); ++i) m[size_t(j) * r.w + i] = 1;
        }
    return m;
}
// Pixels outside mask (null: everywhere) where a and b differ by more than tol in a channel.
size_t differing(const Rendered& a, const Rendered& b, const std::vector<uint8_t>* mask, int tol = 0) {
    if (a.px.size() != b.px.size()) return SIZE_MAX;
    size_t n = 0;
    for (size_t i = 0; i < a.px.size(); ++i)
        if ((!mask || !(*mask)[i]) && !near(a.px[i], b.px[i], tol)) ++n;
    return n;
}
// The solid inside of 'over' (opaque content drawn last), drawn alone: pixels whose 3 x 3 neighbourhood is one
// colour, not white. 'page' must show that colour there.
size_t solidLost(const Rendered& over, const Rendered& page) {
    if (over.px.size() != page.px.size()) return SIZE_MAX;
    size_t n = 0;
    for (int y = 1; y + 1 < over.h; ++y)
        for (int x = 1; x + 1 < over.w; ++x) {
            const uint32_t v = over.at(x, y);
            if ((v & 0xffffff) == 0xffffff) continue;
            bool solid = true;
            for (int j = -1; j <= 1 && solid; ++j)
                for (int i = -1; i <= 1; ++i) solid = solid && over.at(x + i, y + j) == v;
            if (solid && !near(page.at(x, y), v, 1)) ++n;
        }
    return n;
}
std::string mixPage(const std::string& content, const std::string& rest = "", const std::vector<std::string>& extra = {},
                    const std::string& gs = "") {
    return onePage(content, mixRes(gs, rest), "", extra);
}
}  // namespace

TEST_CASE("mixed: a backdrop painted by the bands as they draw is the one painted beforehand") {
    // Translucent content and a blend mode read the backdrop. Every band paints its own rows before drawing them,
    // in any band height and number of threads, white or another colour; cancelled, they still paint them.
    for (uint64_t seed = 31; seed <= 33; ++seed) {
        MixRng r{seed};
        const std::string content = ordinary(r, 40) + "q /Mul gs 0 0.6 1 rg 20 15 55 60 re f Q " + ordinary(r, 15);
        const std::string pdf = mixPage(content, "", {}, "/Mul << /BM /Multiply /ca 0.7 >> ");
        for (uint32_t paper : {0xffffffffu, 0xff2080c0u}) {
            RenderSetup before;
            before.width = 173, before.paper = paper;
            const Rendered want = render(pdf, before);
            for (int bandH : {3, 16, 64, 300})
                for (int threads : {1, 3}) {
                    RenderSetup rs = before;
                    rs.bandPaper = true, rs.bandH = bandH, rs.threads = threads;
                    const Rendered got = render(pdf, rs);
                    CHECK_MSG(got.ok && differing(want, got, nullptr) == 0,
                              "seed " + std::to_string(seed) + " bandH " + std::to_string(bandH) + " threads " +
                                  std::to_string(threads) + ": " + std::to_string(differing(want, got, nullptr)));
                }
        }
        std::atomic<bool> cancelled{true};
        RenderSetup rs;
        rs.width = 173, rs.bandPaper = true, rs.paper = 0xff2080c0u, rs.cancel = &cancelled, rs.bandH = 16;
        const Rendered got = render(pdf, rs);
        size_t other = 0;
        for (uint32_t v : got.px) other += v != 0xff2080c0u;
        CHECK_MSG(other == 0, "cancelled: " + std::to_string(other) + " pixels not the backdrop");
    }
}

TEST_CASE("mixed: ordinary content draws the same in any band height and number of threads") {
    // Band height decides which commands share a band, and so which are alone for shared edges, and whether a
    // band holds more commands than the lone test looks at; none of it may show. A row of 5000 tiny marks puts
    // more than that in the bands it crosses.
    for (uint64_t seed = 1; seed <= 6; ++seed) {
        MixRng r{seed};
        std::string marks;
        if (seed % 2 == 0) {
            char b[96];
            marks = "q 0.1 0.4 0.2 rg ";
            for (int i = 0; i < 5000; ++i) {
                snprintf(b, sizeof b, "%.3f %.3f 0.07 0.07 re f ", 5 + (i % 500) * 0.18f, 40 + (i / 500) * 0.31f);
                marks += b;
            }
            marks += "Q ";
        }
        const std::string text2 = "0 g BT /F1 9 Tf 10.3 60.7 Td (twice here) Tj ET BT /F1 9 Tf 10.3 60.7 Td (twice here) Tj ET ";
        const std::string pdf = mixPage(ordinary(r, 25) + marks + ordinary(r, 25) + text2 + ordinary(r, 10));
        RenderSetup base;
        base.width = 331;
        base.threads = 1;
        const Rendered ref = render(pdf, base);
        CHECK(ref.ok);
        for (int bandH : {5, 17, 64, 300})
            for (int threads : {1, 3}) {
                RenderSetup rs = base;
                rs.bandH = bandH;
                rs.threads = threads;
                const Rendered got = render(pdf, rs);
                CHECK_MSG(differing(ref, got, nullptr) == 0, "seed " + std::to_string(seed) + " bandH " +
                                                                std::to_string(bandH) + " threads " + std::to_string(threads) +
                                                                ": " + std::to_string(differing(ref, got, nullptr)) + " px");
            }
    }
}

TEST_CASE("mixed: forms reused at a few pixels beside ordinary content") {
    // A small form (a star and a word) drawn 150 times at 2 to 20 px, between ordinary content: drawn from a tile
    // or inlined, the ordinary content is the same outside the forms and its solid inside on top of them.
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 10 10] /Resources << " + mixRes() + " >>",
                                       "0.8 0.1 0.1 rg 5 10 m 6.2 6.5 l 10 6.5 l 7 4 l 8 0 l 5 2.5 l 2 0 l 3 4 l 0 6.5 l "
                                       "3.8 6.5 l f 0 0 1 rg BT /F1 3 Tf 1 1 Td (ok) Tj ET");
    for (uint64_t seed = 11; seed <= 14; ++seed) {
        MixRng r{seed};
        std::string forms, under = ordinary(r, 20), between = ordinary(r, 10, false), over = ordinary(r, 15, false);
        char b[160];
        for (int i = 0; i < 150; ++i) {
            const float s = r.uni(0.05f, 0.6f);
            snprintf(b, sizeof b, "q %.4f 0 0 %.4f %.3f %.3f cm /Fm0 Do Q ", s, s, r.uni(0, 95), r.uni(0, 95));
            forms += b;
        }
        const size_t half = forms.size() / 2, cut = forms.find(" Q ", half) + 3;
        const std::string page = mixPage(under + forms.substr(0, cut) + between + forms.substr(cut) + over, "/XObject << /Fm0 5 0 R >>", {form});
        const std::string res = "/XObject << /Fm0 5 0 R >>";
        RenderSetup tiled, inlined;
        tiled.width = inlined.width = 300;
        inlined.instanceForms = false;
        const Rendered a = render(page, tiled), b2 = render(page, inlined);
        const Rendered fa = render(mixPage(forms, res, {form}), tiled), fb = render(mixPage(forms, res, {form}), inlined);
        const Rendered alone = render(mixPage(under + between + over, res, {form}), tiled);
        const Rendered overAlone = render(mixPage(over, res, {form}), tiled);
        std::vector<uint8_t> fp = footprint(fa, 2), fp2 = footprint(fb, 2);
        for (size_t i = 0; i < fp.size(); ++i) fp[i] |= fp2[i];
        const std::string tag = "seed " + std::to_string(seed);
        CHECK_MSG(differing(a, alone, &fp) == 0, tag + " tiled, outside the forms: " + std::to_string(differing(a, alone, &fp)));
        CHECK_MSG(differing(b2, alone, &fp) == 0, tag + " inlined, outside: " + std::to_string(differing(b2, alone, &fp)));
        CHECK_MSG(solidLost(overAlone, a) == 0, tag + " tiled, over the forms: " + std::to_string(solidLost(overAlone, a)));
        CHECK_MSG(solidLost(overAlone, b2) == 0, tag + " inlined, over: " + std::to_string(solidLost(overAlone, b2)));
    }
}

// ---- thin strokes of lattice cell outlines (fast path kFastStrokeLattice) --------------------------------------
namespace {
struct LatticeSpec {
    int n = 30;                // cells per side, before holes
    double side = 1.4;         // cell side, page units (one pixel each at width 100)
    double width = 0.1;        // line width
    double angle = 23;         // degrees
    int join = 0;
    bool holes = true;         // cells left out on a pattern, and a notch
    double cx = 50, cy = 50;   // the lattice's centre on the page
    std::string cm;            // instead of the rotation about the centre, when set
    std::string before;        // operators before the path (a dash, a colour)
    std::string paint = "S";
    int shift = -1, open = -1, curve = -1;  // the cell (by order) moved by a third of a side, left open, curved
    int count = -1;            // at most this many cells
};
std::vector<std::pair<int, int>> latticeCells(const LatticeSpec& l) {
    std::vector<std::pair<int, int>> c;
    for (int i = 0; i < l.n; ++i)
        for (int j = 0; j < l.n; ++j) {
            const bool notch = i > l.n / 2 && j > l.n / 2 && i + j < l.n + l.n / 3;
            if (l.holes && ((i * 7 + j * 13) % 11 == 0 || notch)) continue;
            if (l.count >= 0 && int(c.size()) == l.count) return c;
            c.push_back({i, j});
        }
    return c;
}
std::string latticeContent(const LatticeSpec& l) {
    char b[320];
    const double a = l.angle * 3.14159265358979323846 / 180, co = std::cos(a), si = std::sin(a);
    std::string s = "q ";
    if (l.cm.empty()) snprintf(b, sizeof b, "%.8f %.8f %.8f %.8f %.4f %.4f cm ", co, si, -si, co, l.cx, l.cy);
    else snprintf(b, sizeof b, "%s cm ", l.cm.c_str());
    s += b;
    snprintf(b, sizeof b, "0 0 0 RG %.5f w %d j 0 J 10 M %s ", l.width, l.join, l.before.c_str());
    s += b;
    const double o = -l.n * l.side / 2, d = l.side;
    int k = 0;
    for (auto [i, j] : latticeCells(l)) {
        double x = o + i * d, y = o + j * d;
        if (k == l.shift) x += d / 3;
        if (k == l.curve)
            snprintf(b, sizeof b, "%.6f %.6f m %.6f %.6f %.6f %.6f %.6f %.6f c %.6f %.6f l %.6f %.6f l h ", x, y,
                     x + d / 3, y - d / 9, x + 2 * d / 3, y - d / 9, x + d, y, x + d, y + d, x, y + d);
        else
            snprintf(b, sizeof b, "%.6f %.6f m %.6f %.6f l %.6f %.6f l %.6f %.6f l %s", x, y, x + d, y, x + d, y + d, x,
                     y + d, k == l.open ? "" : "h ");
        s += b;
        ++k;
    }
    return s + l.paint + " Q ";
}
// The exact area, in page units, of the stroke of a lattice's cell outlines with mitred joins: the sides once
// each, as strips lengthened by the half width at each end of a run, less the squares where two runs cross.
double latticeArea(const LatticeSpec& l) {
    std::set<std::pair<int, int>> sa, sb;  // sides along a: (line j, i); along b: (line i, j)
    for (auto [i, j] : latticeCells(l)) {
        sa.insert({j, i}), sa.insert({j + 1, i});
        sb.insert({i, j}), sb.insert({i + 1, j});
    }
    const double h = l.width / 2, d = l.side;
    double area = 0;
    for (const auto* s : {&sa, &sb})
        for (auto [line, at] : *s) {
            area += d * 2 * h;
            if (!s->count({line, at - 1})) area += 2 * h * 2 * h;  // a run starts here: both its ends lengthened
        }
    std::set<std::pair<int, int>> points;
    for (auto [j, i] : sa) points.insert({i, j}), points.insert({i + 1, j});
    for (auto [i, j] : points) {
        const bool onA = sa.count({j, i - 1}) || sa.count({j, i}), onB = sb.count({i, j - 1}) || sb.count({i, j});
        if (onA && onB) area -= 4 * h * h;
    }
    return area;
}
double inkOf(const Rendered& r) {
    double s = 0;
    for (uint32_t v : r.px) s += 1 - (R(v) + G(v) + B(v)) / (3 * 255.0);
    return s;
}
}  // namespace

TEST_CASE("render: thin strokes of lattice cell outlines by coverage take the exact area of the stroke") {
    RenderSetup on, off;
    on.thinFull = off.thinFull = false;
    off.fastPaths = 0;
    // Upright cells of 4 px whose sides run along pixel centres, 0.5 px wide: half a pixel on a side, three
    // quarters where two cross, nothing between (rows and columns counted from the top-left of the page).
    for (int join : {0, 1, 2}) {
        LatticeSpec l;
        l.n = 20, l.side = 4, l.width = 0.5, l.angle = 0, l.join = join, l.holes = false, l.cx = 50.5, l.cy = 49.5;
        const Rendered r = render(onePage(latticeContent(l)), on);
        const std::string tag = "join " + std::to_string(join);
        CHECK_MSG(near(r.at(12, 30), 128, 128, 128, 1), tag + ": side " + std::to_string(R(r.at(12, 30))));
        CHECK_MSG(near(r.at(32, 14), 128, 128, 128, 1), tag + ": side " + std::to_string(R(r.at(32, 14))));
        CHECK_MSG(near(r.at(14, 30), 64, 64, 64, 1), tag + ": crossing " + std::to_string(R(r.at(14, 30))));
        CHECK_MSG(near(r.at(13, 31), 255, 255, 255, 0), tag + ": between " + std::to_string(R(r.at(13, 31))));
    }
    // Rotated, with holes and a notch, at three widths and cell sizes: the ink drawn is the stroke's area, within
    // half a level per pixel touched (each pixel's coverage is rounded to a byte) and half a percent.
    for (double side : {0.7, 1.4, 3.0})
        for (double w : {0.01, 0.1, 0.5}) {
            LatticeSpec l;
            l.side = side, l.width = w, l.n = int(60 / side);
            const std::string pdf = onePage(latticeContent(l));
            const Rendered a = render(pdf, on), b = render(pdf, off);
            const double want = latticeArea(l), got = inkOf(a);
            size_t touched = 0;
            for (uint32_t v : a.px) touched += (v & 0xffffff) != 0xffffff;
            const std::string tag = "side " + std::to_string(side) + " width " + std::to_string(w);
            CHECK_MSG(std::fabs(got - want) < 0.005 * want + 0.5 / 255 * double(touched),
                      tag + ": ink " + std::to_string(got) + " area " + std::to_string(want));
            CHECK_MSG(differing(a, b, nullptr) > 0, tag + ": the fast path did not draw it");
        }
}

TEST_CASE("render: lattices the stroke fast path refuses come out as with no fast path") {
    RenderSetup on, off;
    on.thinFull = off.thinFull = false;
    off.fastPaths = 0;
    std::vector<std::pair<std::string, LatticeSpec>> cases;
    auto add = [&](const std::string& tag, auto&& edit) {
        LatticeSpec l;
        edit(l);
        cases.push_back({tag, l});
    };
    add("dashed", [](LatticeSpec& l) { l.before = "[0.3 0.2] 0 d"; });
    add("a cell moved", [](LatticeSpec& l) { l.shift = 100; });
    add("a cell left open", [](LatticeSpec& l) { l.open = 100; });
    add("a curved cell", [](LatticeSpec& l) { l.curve = 100; });
    add("a pixel wide", [](LatticeSpec& l) { l.width = 1.0; });
    add("sheared", [](LatticeSpec& l) { l.cm = "1 0 0.4 1 50 50"; });
    add("63 cells", [](LatticeSpec& l) { l.count = 63; l.holes = false; });
    add("filled too", [](LatticeSpec& l) { l.paint = "B"; l.before = "0.9 0.6 0.2 rg"; });
    add("mitre limit near sqrt 2", [](LatticeSpec& l) { l.before = "1.414214 M"; });
    for (const auto& [tag, l] : cases) {
        const std::string pdf = onePage(latticeContent(l));
        const Rendered a = render(pdf, on), b = render(pdf, off);
        CHECK_MSG(a.ok && differing(a, b, nullptr) == 0, tag + ": " + std::to_string(differing(a, b, nullptr)) + " px");
    }
    // Thin lines drawn a pixel wide (opaque, balanced): the general path's policy, untouched.
    LatticeSpec l;
    const std::string pdf = onePage(latticeContent(l));
    for (bool density : {false, true}) {
        RenderSetup a = on, b = off;
        a.thinFull = b.thinFull = true;
        a.thinDensity = b.thinDensity = density;
        CHECK_MSG(differing(render(pdf, a), render(pdf, b), nullptr) == 0, "density " + std::to_string(density));
    }
}

TEST_CASE("render: lattice strokes by the fast path draw the same in any band height and number of threads") {
    LatticeSpec l;
    l.n = 80, l.side = 1.1, l.width = 0.2, l.angle = -110.8, l.join = 1;
    const std::string pdf = onePage(latticeContent(l));
    RenderSetup base;
    base.thinFull = false;
    base.width = 413;
    base.threads = 1;
    const Rendered ref = render(pdf, base);
    for (int bandH : {3, 16, 64, 500})
        for (int threads : {1, 3}) {
            RenderSetup rs = base;
            rs.bandH = bandH, rs.threads = threads;
            const Rendered got = render(pdf, rs);
            CHECK_MSG(differing(ref, got, nullptr) == 0, "bandH " + std::to_string(bandH) + " threads " +
                                                            std::to_string(threads) + ": " +
                                                            std::to_string(differing(ref, got, nullptr)) + " px");
        }
}

TEST_CASE("mixed: a lattice of thin cell outlines beside ordinary content") {
    // By coverage, with the fast path and without: the ordinary content is the same outside the lattice and its
    // solid inside drawn over it keeps its colour.
    for (uint64_t seed = 21; seed <= 23; ++seed) {
        MixRng r{seed};
        const std::string under = ordinary(r, 20), between = ordinary(r, 10, false), over = ordinary(r, 12, false);
        LatticeSpec l;
        l.join = int(seed % 3), l.width = 0.05 + 0.1 * double(seed % 3);
        const std::string lat = latticeContent(l);
        RenderSetup on, off;
        on.thinFull = off.thinFull = false;
        on.width = off.width = 250;
        off.fastPaths = 0;
        const Rendered a = render(mixPage(under + lat + between + lat + over), on);
        const Rendered alone = render(mixPage(under + between + over), on);
        const Rendered overAlone = render(mixPage(over), on);
        const Rendered latOn = render(mixPage(lat), on), latOff = render(mixPage(lat), off);
        std::vector<uint8_t> fp = footprint(latOn, 2), fp2 = footprint(latOff, 2);
        for (size_t i = 0; i < fp.size(); ++i) fp[i] |= fp2[i];
        const std::string tag = "seed " + std::to_string(seed);
        CHECK_MSG(differing(a, alone, &fp) == 0,
                  tag + " outside the lattice: " + std::to_string(differing(a, alone, &fp)));
        CHECK_MSG(solidLost(overAlone, a) == 0, tag + " over the lattice: " + std::to_string(solidLost(overAlone, a)));
        CHECK_MSG(differing(latOn, latOff, nullptr) > 0, tag + ": the fast path did not draw it");
    }
}

TEST_CASE("mixed: a huge image reduced while inflated beside ordinary content") {
    // 3000 x 2000 samples (a smooth ramp, small once compressed) drawn 60 x 40 pt: box-filtered and streamed while
    // inflated. Content under it shows only outside it; content over it keeps its solid inside.
    const int W = 3000, H = 2000;
    std::string raw(size_t(W) * H * 3, '\0');
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const size_t i = (size_t(y) * W + x) * 3;
            raw[i] = char(x * 255 / W), raw[i + 1] = char(y * 255 / H), raw[i + 2] = '\x80';
        }
    const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 3000 /Height 2000 /ColorSpace /DeviceRGB "
                                      "/BitsPerComponent 8 /Filter /FlateDecode",
                                      zlibCompress(raw));
    const std::string res = "/XObject << /Im0 5 0 R >>";
    for (uint64_t seed = 21; seed <= 23; ++seed) {
        MixRng r{seed};
        const std::string under = ordinary(r, 25), mid = ordinary(r, 8, false), over = ordinary(r, 15, false);
        const std::string draw = "q 60 0 0 40 20.3 30.6 cm /Im0 Do Q ";
        RenderSetup rs;
        rs.width = 250;
        const Rendered page = render(mixPage(under + draw + mid + over, res, {img}), rs);
        const Rendered imgAlone = render(mixPage(draw, res, {img}), rs);
        const Rendered alone = render(mixPage(under + mid + over, res, {img}), rs);
        const Rendered midOver = render(mixPage(mid + over, res, {img}), rs);
        const std::vector<uint8_t> fp = footprint(imgAlone, 2);
        const std::string tag = "seed " + std::to_string(seed);
        CHECK(page.ok);
        CHECK_MSG(differing(page, alone, &fp) == 0, tag + " outside the image: " + std::to_string(differing(page, alone, &fp)));
        CHECK_MSG(solidLost(midOver, page) == 0, tag + " over the image: " + std::to_string(solidLost(midOver, page)));
    }
}

TEST_CASE("mixed: far pages of a large tree, found by counts, hold their own content") {
    // 60 000 pages in a tree of 40 kids per node, each with its own content (ordinary items seeded by its number):
    // a far page found by the nodes' counts draws what the same page draws once every page is walked.
    const int n = 60000, fan = 40;
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("");
    b.add("<< " + mixRes() + " >>");  // 3: shared resources
    std::vector<int> level;
    const int probes[] = {59999, 48001, 23456, 15000};
    for (int i = 0; i < n; ++i) {
        std::string content;
        if (std::find(std::begin(probes), std::end(probes), i) != std::end(probes)) {
            MixRng r{uint64_t(i) * 7919};
            content = ordinary(r, 20);
        } else {
            content = "0 g " + std::to_string(i % 90) + " 10 5 5 re f";
        }
        const int c = b.add(streamObj("", content));
        level.push_back(b.add("<< /Type /Page /MediaBox [0 0 100 100] /Resources 3 0 R /Contents " + std::to_string(c) +
                              " 0 R >>"));
    }
    while (level.size() > size_t(fan)) {
        std::vector<int> up;
        for (size_t i = 0; i < level.size(); i += size_t(fan)) {
            std::string kids;
            for (size_t k = i; k < std::min(level.size(), i + size_t(fan)); ++k) kids += std::to_string(level[k]) + " 0 R ";
            up.push_back(b.add("<< /Type /Pages /Kids [" + kids + "] /Count 0 >>"));
        }
        level = up;
    }
    // counts, written now that the tree is known
    std::function<int(int)> count = [&](int obj) -> int {
        std::string& o = b.objects[size_t(obj - 1)];
        if (o.find("/Type /Page ") != std::string::npos) return 1;
        int c = 0;
        size_t at = o.find("/Kids [") + 7;
        while (true) {
            size_t sp = o.find(" 0 R", at);
            if (sp == std::string::npos || sp > o.find(']', at)) break;
            c += count(std::stoi(o.substr(at, sp - at)));
            at = sp + 5;
        }
        const size_t z = o.find("/Count 0");
        if (z != std::string::npos) o.replace(z, 8, "/Count " + std::to_string(c));
        return c;
    };
    std::string kids;
    for (int k : level) kids += std::to_string(k) + " 0 R ";
    b.objects[1] = "<< /Type /Pages /Kids [" + kids + "] /Count 0 >>";
    CHECK_EQ(count(2), n);
    const std::string pdf = b.build();
    std::string err;
    for (int p : probes) {
        auto jumped = Document::open(std::make_unique<OwnedBytes>(pdf), err, "");
        auto walked = Document::open(std::make_unique<OwnedBytes>(pdf), err, "");
        CHECK(jumped && walked);
        if (!jumped || !walked) return;
        walked->completePages();
        RenderSetup a, w;
        a.page = w.page = size_t(p);
        a.doc = jumped.get();
        w.doc = walked.get();
        a.width = w.width = 200;
        const Rendered ra = render("", a), rw = render("", w);
        CHECK(ra.ok && rw.ok);
        CHECK_MSG(differing(ra, rw, nullptr) == 0, "page " + std::to_string(p) + ": " + std::to_string(differing(ra, rw, nullptr)));
        size_t ink = 0;
        for (uint32_t v : ra.px) ink += (v & 0xffffff) != 0xffffff;
        CHECK(ink > 500);  // its own content, not the filler of another page
    }
}

TEST_CASE("mixed: point-sampled groups and their budgets beside ordinary content") {
    // A Difference group over stripes finer than a pixel: point-sampled, under a budget too small for its
    // textures, or from each pixel's mean; the ordinary content around and over it is the same every way.
    std::string stripes = "0 0 0 rg ";
    for (int i = 0; i < 120; ++i) stripes += std::to_string(30 + i * 0.25) + " 30 0.12 40 re ";
    stripes += "f";
    // isolated, so that the page itself does not blend (a page layer is the subject of another test)
    const std::string grp = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /I true >> "
                                      "/Resources << /ExtGState << /GS0 << /BM /Difference >> >> >>",
                                      "0.9 0.85 0.2 rg 25 25 50 50 re f /GS0 gs " + stripes);
    for (uint64_t seed = 31; seed <= 33; ++seed) {
        MixRng r{seed};
        const std::string under = ordinary(r, 20), over = ordinary(r, 15, false);
        auto page = [&](const std::string& c) { return mixPage(c, "/XObject << /Fm0 5 0 R >>", {grp}); };
        const std::string full = page(under + "/Fm0 Do " + over);
        const std::string tag = "seed " + std::to_string(seed);
        RenderSetup on, tight, off;
        on.width = tight.width = off.width = 200;
        tight.pointBytes = 1;
        off.pointGroups = false;
        const Rendered alone = render(page(under + over), on), overAlone = render(page(over), on);
        for (const RenderSetup* rs : {&on, &tight, &off}) {
            const Rendered got = render(full, *rs), g = render(page("/Fm0 Do"), *rs);
            const std::vector<uint8_t> fp = footprint(g, 2);
            CHECK_MSG(differing(got, alone, &fp) == 0, tag + " outside: " + std::to_string(differing(got, alone, &fp)));
            CHECK_MSG(solidLost(overAlone, got) == 0, tag + " over: " + std::to_string(solidLost(overAlone, got)));
        }
    }
}

TEST_CASE("mixed: patterns of cells too small to draw beside ordinary content") {
    // Cells of 0.4 pt drawn as their average colour, and cells of 6 pt drawn as tiles, filling a box between
    // ordinary content.
    for (const char* cell : {"0.4", "6"}) {
        const std::string pat = streamObj(std::string("/PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 ") + cell + " " +
                                              cell + "] /XStep " + cell + " /YStep " + cell + " /Resources << >>",
                                          std::string("0 0 1 rg 0 0 ") + cell + " " + cell + " re f 1 1 0 rg 0 0 " +
                                              std::to_string(std::atof(cell) / 2) + " " + std::to_string(std::atof(cell) / 2) +
                                              " re f");
        for (uint64_t seed = 41; seed <= 42; ++seed) {
            MixRng r{seed};
            const std::string under = ordinary(r, 20), over = ordinary(r, 15, false);
            const std::string fill = "q /Pattern cs /P0 scn 15.3 20.7 55 50 re f Q ";
            const std::string res = "/Pattern << /P0 5 0 R >>";
            RenderSetup rs;
            rs.width = 220;
            const Rendered got = render(mixPage(under + fill + over, res, {pat}), rs);
            const Rendered p = render(mixPage(fill, res, {pat}), rs), alone = render(mixPage(under + over, res, {pat}), rs);
            const Rendered overAlone = render(mixPage(over, res, {pat}), rs);
            const std::vector<uint8_t> fp = footprint(p, 2);
            const std::string tag = std::string("cell ") + cell + " seed " + std::to_string(seed);
            CHECK_MSG(differing(got, alone, &fp) == 0, tag + " outside: " + std::to_string(differing(got, alone, &fp)));
            CHECK_MSG(solidLost(overAlone, got) == 0, tag + " over: " + std::to_string(solidLost(overAlone, got)));
        }
    }
}

TEST_CASE("mixed: separations beside ordinary content") {
    // A Multiply group in a CMYK blending space sends the page to separations; the ordinary content must be where
    // it is drawn plainly, and simulating overprint (with nothing overprinted) must change nothing.
    const std::string grp = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceCMYK >> "
                                      "/Resources << /ExtGState << /GS0 << /BM /Multiply >> >> >>",
                                      "/GS0 gs 0 0.5 0.5 0 k 30 30 30 30 re f");
    const std::string res = mixRes("", "/XObject << /Fm0 5 0 R >>");
    for (uint64_t seed = 51; seed <= 54; ++seed) {
        MixRng r{seed};
        const std::string under = ordinary(r, 20), over = ordinary(r, 15);
        const std::string pdf = onePage(under + "/Fm0 Do " + over, res, "", {grp});
        const Separated op = separate(pdf, true), plain = separate(pdf, false);
        const std::string tag = "seed " + std::to_string(seed);
        CHECK_MSG(op.px == plain.px, tag + ": overprint simulation changed the page");
        // Where the content alone is ink and the group is not, the separated page has ink; where neither has,
        // it is white.
        RenderSetup rs;
        const Rendered content = render(onePage(under + over, res, "", {grp}), rs), g = render(onePage("/Fm0 Do", res, "", {grp}), rs);
        CHECK(content.w == 100 && content.h == 100);
        if (content.w != 100 || content.h != 100) continue;
        const std::vector<uint8_t> fp = footprint(g, 2), ink = footprint(content, 0), near1 = footprint(content, 1);
        size_t lost = 0, stray = 0;
        for (size_t i = 0; i < fp.size(); ++i) {
            if (fp[i]) continue;
            const bool has = (plain.px[i] & 0xffffff) != 0xffffff;
            lost += ink[i] && !has && !near(content.px[i], 0xffffffffu, 8);
            stray += !near1[i] && has;
        }
        CHECK_MSG(lost == 0, tag + ": content missing in " + std::to_string(lost) + " px");
        CHECK_MSG(stray == 0, tag + ": ink where nothing is drawn in " + std::to_string(stray) + " px");
    }
}

TEST_CASE("mixed: page layer and opaque groups beside ordinary content") {
    // A blend mode on the page draws the page in a layer and copies its opaque pixels onto the paper; Normal
    // groups at full opacity copy theirs onto what is under them. A Multiply of white changes no colour, so the
    // page must match the same page without it; groups drawn as groups or as their content alike.
    const std::string grp = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency >> /Resources << " +
                                          mixRes() + " >>",
                                      "0.2 0.6 0.3 rg 40.4 35.2 30 20 re f 0 g BT /F1 7 Tf 42 40 Td (grouped) Tj ET");
    const std::string flat = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << " + mixRes() + " >>",
                                       "0.2 0.6 0.3 rg 40.4 35.2 30 20 re f 0 g BT /F1 7 Tf 42 40 Td (grouped) Tj ET");
    const std::string res = "/XObject << /Fm0 5 0 R >>", mulGs = "/Mul << /BM /Multiply >>";
    for (uint64_t seed = 61; seed <= 64; ++seed) {
        MixRng r{seed};
        const std::string under = ordinary(r, 20), mid = ordinary(r, 10), over = ordinary(r, 15);
        const std::string mul = "q /Mul gs 1 1 1 rg 0 0 100 100 re f Q ";
        RenderSetup rs;
        rs.width = 240;
        const std::string tag = "seed " + std::to_string(seed);
        const Rendered layered = render(mixPage(under + mul + "/Fm0 Do " + mid + over, res, {grp}, mulGs), rs);
        const Rendered plainG = render(mixPage(under + "/Fm0 Do " + mid + over, res, {grp}, mulGs), rs);
        const Rendered plainF = render(mixPage(under + "/Fm0 Do " + mid + over, res, {flat}, mulGs), rs);
        // A layer combines shared edges only within itself and rounds translucent colour once more: edges may
        // differ a little, nothing may be missing or moved.
        CHECK_MSG(differing(layered, plainG, nullptr, 96) == 0, tag + " page layer, far off: " + std::to_string(differing(layered, plainG, nullptr, 96)) + " px");
        CHECK_MSG(differing(layered, plainG, nullptr, 16) * 200 < layered.px.size(),
                  tag + " page layer, off by more than 16: " + std::to_string(differing(layered, plainG, nullptr, 16)) + " px");
        CHECK_MSG(differing(plainG, plainF, nullptr, 1) == 0, tag + " group vs content: " + std::to_string(differing(plainG, plainF, nullptr, 1)) + " px");
    }
}

TEST_CASE("mixed: content painted over by a clipped fill beside ordinary content") {
    // A path followed by a clip and an opaque fill of the whole page through it is not painted where the clip
    // shows all of the fill: ordinary content right before such fills, across nested clips and shapes, must look
    // the same as when everything is painted.
    for (uint64_t seed = 71; seed <= 78; ++seed) {
        MixRng r{seed};
        std::string c = ordinary(r, 15);
        char b[320];
        for (int i = 0; i < 8; ++i) {
            // a path right before: a stroke or a box
            const float x = r.uni(5, 80), y = r.uni(5, 80);
            if (r.pick(2))
                snprintf(b, sizeof b, "0.1 0.2 0.7 RG %.3f w %.3f %.3f m %.3f %.3f l S ", r.uni(0.3f, 5), x, y, x + r.uni(-20, 20), y + r.uni(-20, 20));
            else
                snprintf(b, sizeof b, "0.7 0.2 0.1 rg %.3f %.3f %.3f %.3f re f ", x, y, r.uni(1, 20), r.uni(1, 20));
            c += b;
            const float cx = r.uni(0, 85), cy = r.uni(0, 85), w = r.uni(0.4f, 20), h = r.uni(0.4f, 20);
            std::string clip;
            switch (r.pick(3)) {
                case 0: snprintf(b, sizeof b, "%.3f %.3f %.3f %.3f re W n ", cx, cy, w, h); break;
                case 1: snprintf(b, sizeof b, "%.3f %.3f m %.3f %.3f l %.3f %.3f l h W n ", cx, cy, cx + w, cy, cx, cy + h); break;
                default:
                    snprintf(b, sizeof b, "%.3f %.3f %.3f %.3f re W n %.3f %.3f %.3f %.3f re W n ", cx - 3, cy - 3, w + 6, h + 6,
                             cx + 0.5f, cy + 0.5f, w, h);
            }
            clip = b;
            const bool outer = r.pick(3) == 0;  // inside an outer clip, filled to that clip's box only
            snprintf(b, sizeof b, "q %s%s%.3f %.3f %.3f rg %s Q ", outer ? "2 2 96 96 re W n " : "", clip.c_str(),
                     float(r.pick(4)) / 3, float(r.pick(4)) / 3, 0.5f, outer ? "2 2 96 96 re f" : "-5 -5 110 110 re f");
            c += b;
            if (r.pick(2)) c += ordinary(r, 2);
        }
        c += ordinary(r, 10);
        const std::string pdf = mixPage(c);
        for (int width : {173, 400}) {
            RenderSetup on, off;
            on.width = off.width = width;
            off.simd = false;
            const Rendered a = render(pdf, on), z = render(pdf, off);
            CHECK(a.ok && z.ok);
            CHECK_MSG(differing(a, z, nullptr) == 0, "seed " + std::to_string(seed) + " width " + std::to_string(width) + ": " +
                                                         std::to_string(differing(a, z, nullptr)) + " px");
        }
    }
}

TEST_CASE("render: a stroke's caps are drawn whole in every band") {
    // A cap reaches past its end more than half the width: a round one's fan pushes its middle vertices out
    // (to keep the half disc's area), a square one's corners go hw sqrt 2 out at 45 degrees. A band that only the
    // tip of a cap reaches must still draw it: the page must not depend on where bands end.
    std::string c = "q 1 0.667 0.333 RG 3.278 w 1 J 41.401 2.364 m 31.057 11.946 l S Q ";  // its tip just over a row
    for (int i = 0; i < 12; ++i) {
        char b[160];
        const double t = i * 0.5236 + 0.1, x = 15 + (i % 4) * 22, y = 15 + (i / 4) * 30;
        snprintf(b, sizeof b, "q 0.2 0.3 0.8 RG %.3f w %d J %.3f %.3f m %.3f %.3f l S Q ", 1.5 + i * 0.7, 1 + i % 2, x, y,
                 x + 9 * std::cos(t), y + 9 * std::sin(t));
        c += b;
    }
    const std::string pdf = onePage(c, "");
    RenderSetup base;
    base.width = 331;
    base.threads = 1;
    const Rendered ref = render(pdf, base);
    for (int bandH = 1; bandH <= 40; ++bandH) {
        RenderSetup rs = base;
        rs.bandH = bandH;
        const Rendered got = render(pdf, rs);
        size_t n = 0;
        for (size_t i = 0; i < got.px.size(); ++i) n += got.px[i] != ref.px[i];
        CHECK_MSG(n == 0, "bandH " + std::to_string(bandH) + ": " + std::to_string(n) + " px");
    }
}

TEST_CASE("render: a closed stroke of two points covers its line once") {
    // m l h S goes out and back along the same line: the closing segment covers the line a second time, but the
    // stroke is the union of its pieces. Its ink is that of the open line with the same ends (miter or bevel
    // joins turning back: butt ends; round joins: round ends), and its edge rows are not darkened twice.
    auto ink = [](const Rendered& r) {
        double s = 0;
        for (int y = 0; y < r.h; ++y)
            for (int x = 0; x < r.w; ++x) s += (255 - R(r.at(x, y))) / 255.0;
        return s;
    };
    const double pi = 3.14159265358979;
    for (bool thinFull : {true, false}) {
        RenderSetup rs;
        rs.thinFull = thinFull;
        for (double w : {1.5, 2.8, 6.0}) {
            char buf[160];
            for (int join : {0, 1, 2}) {
                snprintf(buf, sizeof buf, "0 G %.1f w %d j 20.3 50.4 m 80.3 50.4 l h S", w, join);
                const double closed = ink(render(onePage(buf), rs));
                const double expect = w * 60 + (join == 1 ? pi * w * w / 4 : 0);
                CHECK_MSG(std::fabs(closed - expect) < 0.01 * expect + 0.5,
                          std::string(buf) + " thinFull " + std::to_string(thinFull) + ": " + std::to_string(closed) + " vs " + std::to_string(expect));
            }
        }
    }
}

TEST_CASE("render: a blend mode between abutting shapes keeps their shared edges") {
    // A Multiply of opaque white over the whole page changes no colour: drawn between two shapes that share an
    // edge, it must leave the edge as it is without it, instead of compositing the second shape's edge by
    // coverage over the first (a seam).
    const std::string res = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >> "
                            "/ExtGState << /Mul << /BM /Multiply >> /Half << /ca 0.5 >> >>";
    const std::string mul = "q /Mul gs 1 1 1 rg 0 0 100 100 re f Q ";
    const std::string red = "1 0 0 rg 10.3 10.3 40.2 40.2 re f ", green = "0 0.6 0 rg 50.5 10.3 40.2 40.2 re f ";
    RenderSetup rs;
    rs.width = 240;
    const Rendered plain = render(onePage(red + green, res), rs);
    for (const std::string& page : {mul + red + green, red + mul + green, red + green + mul}) {
        const Rendered got = render(onePage(page, res), rs);
        CHECK(got.ok);
        size_t off = 0;
        for (size_t i = 0; i < got.px.size(); ++i) off += !near(got.px[i], plain.px[i], 1);
        CHECK_MSG(off == 0, std::to_string(off) + " px off");
    }
    // Pages of boxes, strokes, text and translucent boxes with the Multiply after the first half: the layer
    // rounds translucent colour once more (a level), nothing more.
    for (uint32_t seed = 1; seed <= 4; ++seed) {
        uint32_t s = seed * 2654435761u;
        auto rnd = [&](float a, float b) { s = s * 1664525u + 1013904223u; return a + (b - a) * float(s >> 8) / 16777216.f; };
        std::string first, second;
        char b[200];
        for (int i = 0; i < 40; ++i) {
            const float x = rnd(2, 85), y = rnd(2, 90), cr = rnd(0, 1), cg = rnd(0, 1), cb = rnd(0, 1);
            switch (i % 4) {
                case 0: snprintf(b, sizeof b, "%.2f %.2f %.2f rg %.3f %.3f %.3f %.3f re f ", cr, cg, cb, x, y, rnd(2, 20), rnd(2, 20)); break;
                case 1: snprintf(b, sizeof b, "%.2f %.2f %.2f RG %.2f w %.3f %.3f m %.3f %.3f l S ", cr, cg, cb, rnd(0.3f, 3), x, y, x + rnd(-20, 20), y + rnd(-20, 20)); break;
                case 2: snprintf(b, sizeof b, "%.2f %.2f %.2f rg BT /F1 %.1f Tf %.3f %.3f Td (Mg edge) Tj ET ", cr, cg, cb, rnd(5, 12), x, y); break;
                default: snprintf(b, sizeof b, "q /Half gs %.2f %.2f %.2f rg %.3f %.3f %.3f %.3f re f Q ", cr, cg, cb, x, y, rnd(5, 25), rnd(5, 25));
            }
            (i < 20 ? first : second) += b;
        }
        const Rendered without = render(onePage(first + second, res), rs), with = render(onePage(first + mul + second, res), rs);
        size_t far = 0, off = 0;
        for (size_t i = 0; i < with.px.size(); ++i) far += !near(with.px[i], without.px[i], 16), off += !near(with.px[i], without.px[i], 1);
        CHECK_MSG(far == 0, "seed " + std::to_string(seed) + ": " + std::to_string(far) + " px off by more than 16");
        CHECK_MSG(off * 1000 < with.px.size(), "seed " + std::to_string(seed) + ": " + std::to_string(off) + " px off by more than 1");
    }
}

TEST_CASE("render: lines between one and two pixels wide have their caps and joins") {
    // A 10 px line 1.9 px wide: square caps add 0.95 at each end, round caps a disc of radius 0.95 in all.
    auto ink = [](const Rendered& r) {
        double s = 0;
        for (int y = 0; y < r.h; ++y)
            for (int x = 0; x < r.w; ++x) s += (255 - R(r.at(x, y))) / 255.0;
        return s;
    };
    const double kPi = 3.14159265358979;
    const struct { const char* content; double area; } cases[] = {
        {"0 G 1.9 w 2 J 20.3 50.4 m 30.3 50.4 l S", 10 * 1.9 + 2 * 0.95 * 1.9},
        {"0 G 1.9 w 1 J 20.3 50.4 m 30.3 50.4 l S", 10 * 1.9 + kPi * 0.95 * 0.95},
        {"0 G 1.7 w 1 J 20 80 m 20 20 l S", 60 * 1.7 + kPi * 0.85 * 0.85},
    };
    for (bool thinFull : {true, false})
        for (const auto& c : cases) {
            RenderSetup rs;
            rs.thinFull = thinFull;
            const double got = ink(render(onePage(c.content), rs));
            CHECK_MSG(std::fabs(got - c.area) < 0.02 * c.area, std::string(c.content) + ": " + std::to_string(got) + " vs " + std::to_string(c.area));
        }
    // A polyline turning at right angles with round joins: each join adds a quarter disc beyond the corner
    RenderSetup rs;
    const std::string u = "0 G 1.7 w 1 j 1 J 20 80 m 20 20 l 30 20 l 30 80 l S";
    const double area = (60 + 10 + 60) * 1.7 + kPi * 0.85 * 0.85 + 2 * kPi * 0.85 * 0.85 / 4;
    const double got = ink(render(onePage(u), rs));
    CHECK_MSG(std::fabs(got - area) < 0.01 * area, std::to_string(got) + " vs " + std::to_string(area));
}

TEST_CASE("render: exact overlaps give crossing strokes the area of their union") {
    // Two 6 px strokes of one path cross at sin 0.96: each covers 100 x 6, together 1200 less their overlap,
    // a parallelogram of 36 / 0.96. Area accumulation adds the two where their outlines cross inside a pixel.
    const char* x = "0 G 6 w 0 J 10 20 m 90 80 l 10 80 m 90 20 l S";
    auto ink = [](const Rendered& r) {
        double s = 0;
        for (int y = 0; y < r.h; ++y)
            for (int xx = 0; xx < r.w; ++xx) s += (255 - R(r.at(xx, y))) / 255.0;
        return s;
    };
    const double expect = 1200 - 36 / 0.96;
    for (bool thinFull : {true, false}) {
        RenderSetup off, on;
        off.thinFull = on.thinFull = thinFull;
        on.exactOverlaps = true;
        const Rendered a = render(onePage(x), off), b = render(onePage(x), on);
        const double ia = ink(a), ib = ink(b);
        CHECK_MSG(std::fabs(ib - expect) < 0.25, "exact: " + std::to_string(ib) + " vs " + std::to_string(expect));
        CHECK_MSG(std::fabs(ib - expect) < std::fabs(ia - expect), "off " + std::to_string(ia) + ", exact " + std::to_string(ib));
        // The correction is written as a difference at the pixel and its negation at the next: every pixel away
        // from the overlap (its centre at 50, 50, a few pixels across) is as accumulated.
        int changed = 0, outside = 0;
        for (int y = 0; y < a.h; ++y)
            for (int xx = 0; xx < a.w; ++xx)
                if (a.at(xx, y) != b.at(xx, y)) {
                    ++changed;
                    if (std::abs(xx - 50) > 6 || std::abs(y - 50) > 6) ++outside;
                }
        CHECK(changed > 0);
        CHECK_MSG(outside == 0, std::to_string(outside) + " pixels changed away from the overlap");
        // and it does not depend on the band height
        on.bandH = 8;
        const Rendered c = render(onePage(x), on);
        CHECK(c.px == b.px);
    }
}

TEST_CASE("render: exact overlaps do not depend on where on the page a stroke lies") {
    // Thin curves crossing each other and themselves: pixels where several pairs of their pieces overlap, three,
    // four, five pieces or more. Drawn near the top left corner and 800 px further right and down, where page
    // coordinates are near a thousand.
    const std::string curves = "0 G 0.3 w 1 5 m 1 9.5 9 0.5 9 5 c 9 9.5 1 0.5 1 5 c 1 2 m 9 9 9 1 1 8 c S";
    for (bool thinFull : {true, false}) {
        RenderSetup on;
        on.width = 1000;
        on.thinFull = thinFull;
        on.exactOverlaps = true;
        const Rendered a = render(onePage("q 1 0 0 1 0 80 cm " + curves + " Q"), on);
        const Rendered b = render(onePage("q 1 0 0 1 80 0 cm " + curves + " Q"), on);
        int worst = 0;
        for (int y = 100; y < 200; ++y)
            for (int x = 0; x < 100; ++x) worst = std::max(worst, std::abs(int(R(a.at(x, y))) - int(R(b.at(x + 800, y + 800)))));
        CHECK_MSG(worst <= 2, "largest difference " + std::to_string(worst) + " levels");
    }
}

TEST_CASE("render: exact overlaps leave strokes without overlapping pieces as they are") {
    // collinear segments share only the edges between them; separate strokes are separate paths
    for (const char* x : {"0 G 6 w 10 50.3 m 30 50.3 l 50 50.3 l 70 50.3 l 90 50.3 l S",
                          "0 G 6 w 10 20 m 90 80 l S 10 80 m 90 20 l S"}) {
        RenderSetup on;
        on.exactOverlaps = true;
        CHECK_MSG(render(onePage(x), on).px == render(onePage(x)).px, x);
    }
}

TEST_CASE("render: hostile numbers and an empty DeviceN name list leave the rest of the page drawn") {
    // A DeviceN space with no names, a text render mode, image depth and field flags far beyond any integer: none
    // of them may stop the page, and the plain fills around them draw as usual.
    Rendered r = render(onePage("/N cs 0.5 scn 0 0 50 100 re f 1e61 Tr -1e61 Tr /I Do 1 0 0 rg 50 0 50 100 re f",
                                "/ColorSpace << /N [/DeviceN [] /DeviceGray 5 0 R] >> /XObject << /I 6 0 R >>",
                                "/Annots [7 0 R 8 0 R]",
                                {"<< /FunctionType 2 /Domain [0 1] /C0 [0] /C1 [1] /N 1 >>",
                                 streamObj("/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceGray "
                                           "/BitsPerComponent 1e20",
                                           std::string(4, '\x55')),
                                 "<< /Type /Annot /Subtype /Widget /FT /Tx /Ff 1e30 /T (a) /Rect [0 0 10 10] >>",
                                 "<< /Type /Annot /Subtype /Widget /FT /Btn /Ff -1e30 /T (b) /Rect [0 0 10 10] >>"}));
    CHECK(r.w > 0);
    CHECK(near(r.at(25, 50), 128, 128, 128, 2));
    CHECK(near(r.at(75, 50), 255, 0, 0));
}

TEST_CASE("render: contents through ASCII filters before Flate are inflated in pieces, as plain Flate ones") {
    // 9 MB of Flate data (incompressible comments around a drawing), as hex and as base 85: past the size from
    // which contents are piped on every platform. Each reads as the plain Flate stream does.
    std::string content = "0 0.5 1 rg 10 10 50 30 re f\n";
    uint32_t x = 12345;
    for (int line = 0; line < 9 * 1024; ++line) {
        content += '%';
        for (int i = 0; i < 1024; ++i) {
            x = x * 1664525u + 1013904223u;
            const char c = char(x >> 24);
            content += c == '\n' || c == '\r' ? 'x' : c;
        }
        content += '\n';
    }
    content += "1 0 0 RG 4 w 20 80 m 90 20 l S\n";
    const std::string z = zlibCompress(content);
    std::string hex;
    static const char* d = "0123456789abcdef";
    for (unsigned char c : z) hex += d[c >> 4], hex += d[c & 15];
    hex += '>';
    std::string a85;
    for (size_t i = 0; i < z.size(); i += 4) {
        uint32_t v = 0;
        const size_t n = std::min<size_t>(4, z.size() - i);
        for (size_t k = 0; k < 4; ++k) v = v << 8 | (k < n ? uint8_t(z[i + k]) : 0);
        if (n == 4 && v == 0) {
            a85 += 'z';
            continue;
        }
        char g[5];
        for (int k = 4; k >= 0; --k) g[k] = char('!' + v % 85), v /= 85;
        a85.append(g, n + 1);
    }
    a85 += "~>";
    auto page = [&](const std::string& filter, const std::string& data) {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R >>");
        b.add(streamObj("/Filter " + filter, data));
        return b.build();
    };
    Rendered flate = render(page("/FlateDecode", z));
    CHECK(flate.ok);
    CHECK((flate.at(30, 75) & 0xffffff) == 0xff8000);  // the fill, blue (ABGR)
    for (const auto& [filter, data] : {std::pair<std::string, std::string>{"[/ASCIIHexDecode /FlateDecode]", hex},
                                       {"[/AHx /Fl]", hex},
                                       {"[/ASCII85Decode /FlateDecode]", a85}}) {
        Rendered r = render(page(filter, data));
        CHECK_MSG(r.ok && r.px == flate.px, filter);
    }
}

TEST_CASE("render: a tiling pattern drawn within its own cell is cut there, under any matrix") {
    // The cell fills with the pattern itself: through its own resources, or the page's when it has none. Each
    // copy is cut at the first re-entry, as if the cell had no such pattern, under a matrix that enlarges the
    // cell (a cycle not cut would draw it ever larger) and under the identity.
    const std::string cell = "1 0 0 RG 1 4.75 m 1 6.8 2.7 8.5 4.75 8.5 c 6.8 8.5 8.5 6.8 8.5 4.75 c S "
                             "/Pattern cs /P1 scn 10 10 m 90 10 l 50 90 l b";
    for (const char* matrix : {"[7.4 1 0.5 0.7 0 0]", "[1 0 0 1 0 0]"}) {
        auto pageWith = [&](const std::string& resources) {
            return onePage("1 1 0 rg 25 25 175 150 re f /Pattern cs /P1 scn 20 20 m 200 20 l 110 200 l b",
                           "/Pattern << /P1 5 0 R >>", "",
                           {streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 100 100] "
                                      "/XStep 20 /YStep 20 /Matrix " + std::string(matrix) + " " + resources,
                                      cell)});
        };
        RenderSetup rs;
        rs.width = 225;
        Rendered none = render(pageWith("/Resources << >>"), rs);
        Rendered own = render(pageWith("/Resources << /Pattern << /P1 5 0 R >> >>"), rs);
        Rendered inherited = render(pageWith(""), rs);
        CHECK(none.ok);
        CHECK_MSG(own.ok && own.px == none.px, matrix);
        CHECK_MSG(inherited.ok && inherited.px == none.px, matrix);
        // Through another pattern: P1's cell fills with P2, whose cell fills with P1. P1 is cut within P2's cell,
        // which then draws as P2 with no P1 in its resources.
        auto pair = [&](const std::string& p2res) {
            return onePage("1 1 0 rg 25 25 175 150 re f /Pattern cs /P1 scn 20 20 m 200 20 l 110 200 l b",
                           "/Pattern << /P1 5 0 R >>", "",
                           {streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 100 100] "
                                      "/XStep 20 /YStep 20 /Matrix " + std::string(matrix) +
                                      " /Resources << /Pattern << /P1 6 0 R >> >>", cell),
                            streamObj("/Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 100 100] "
                                      "/XStep 20 /YStep 20 /Matrix " + std::string(matrix) + " " + p2res, cell)});
        };
        Rendered cycle = render(pair("/Resources << /Pattern << /P1 5 0 R >> >>"), rs);
        Rendered ends = render(pair("/Resources << >>"), rs);
        CHECK(ends.ok);
        CHECK_MSG(cycle.ok && cycle.px == ends.px, matrix);
        CHECK((cycle.st.dropped & kDropPatternDepth) == 0);
    }
}

namespace {
RenderSetup strictSetup(uint32_t bits) {
    RenderSetup rs;
    rs.strict = bits;
    return rs;
}
int darkest(const Rendered& r) {  // the lowest red of any pixel
    int m = 255;
    for (uint32_t p : r.px) m = std::min(m, R(p));
    return m;
}
}  // namespace

TEST_CASE("render: text knockout keeps overlapping glyphs of one text object from adding up") {
    const std::string font = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>";
    const std::string gs = " /ExtGState << /GS0 << /ca 0.5 >> /GS1 << /ca 0.5 /TK false >> >>";
    // The same glyph twice in one place (the kern takes back its advance), black at half opacity.
    const std::string twice = "/GS0 gs 0 g BT /F1 60 Tf 10 20 Td [(H) 722 (H)] TJ ET";
    const std::string pdf = onePage(twice, font + gs);
    const Rendered plain = render(pdf);
    CHECK(plain.ok);
    CHECK(darkest(plain) > 115);  // 50 %: one glyph's worth, not 75 % where they overlap
    CHECK(darkest(plain) < 140);
    CHECK(plain.pd.groups.size() == 1);
    // The strict bit that asked for it changes nothing.
    CHECK(render(pdf, strictSetup(kStrictTextKnockout)).px == plain.px);
    // Two text objects are two elements: they add up, as does a text object under TK false.
    const std::string two = "/GS0 gs 0 g BT /F1 60 Tf 10 20 Td (H) Tj ET BT /F1 60 Tf 10 20 Td (H) Tj ET";
    CHECK(darkest(render(onePage(two, font + gs))) < 80);
    const std::string off = "/GS1 gs 0 g BT /F1 60 Tf 10 20 Td [(H) 722 (H)] TJ ET";
    CHECK(darkest(render(onePage(off, font + gs))) < 80);
    // Opaque text makes no group.
    CHECK(render(onePage("0 g BT /F1 60 Tf 10 20 Td [(H) 722 (H)] TJ ET", font)).pd.groups.empty());
}

TEST_CASE("render: text knockout takes in the glyphs shown before the first translucent one") {
    // An opaque square glyph, then a gs that makes the same glyph translucent over it, in one text object: the
    // second knocks the first out and shows over the page, 50 % black (9.3.8). With an opaque gs, or in two text
    // objects, no group starts early and the opaque square stays black.
    const std::vector<std::string> objs = {
        "<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] /FontMatrix [0.001 0 0 0.001 0 0] "
        "/CharProcs << /a 6 0 R >> /Encoding << /Differences [97 /a] >> /FirstChar 97 /LastChar 97 /Widths [1000] >>",
        streamObj("", "1000 0 0 0 1000 1000 d1 0 0 1000 1000 re f")};
    const std::string res = "/Font << /F1 5 0 R >> /ExtGState << /GS0 << /ca 0.5 >> /GS1 << /ca 1 >> "
                            "/GS2 << /ca 0.5 /BM /Multiply >> >>";
    auto centre = [&](const std::string& content) {
        const Rendered r = render(onePage(content, res, "", objs));
        CHECK(r.ok);
        return int(R(r.at(50, 50)));
    };
    auto near128 = [](int v) { return std::abs(v - 128) <= 4; };
    for (const char* g : {"/GS0", "/GS2"}) {
        const int v = centre(std::string("0 g BT /F1 40 Tf 30 30 Td (a) Tj ") + g + " gs 0 0 Td (a) Tj ET");
        CHECK_MSG(near128(v), std::string(g) + ": " + std::to_string(v));
    }
    // Operands with strings, arrays and names on the way, and a marked-content dictionary.
    const int busy = centre("0 g BT /F1 40 Tf 30 30 Td [(a\\)\\() 0] TJ /P <</MCID 0>> BDC (\\(>) Tj EMC "
                            "0 0 Td /GS0 gs (a) Tj ET");
    CHECK_MSG(near128(busy), std::to_string(busy));
    // The gs named with an escape: the same resource key (7.3.5).
    const int escaped = centre("0 g BT /F1 40 Tf 30 30 Td (a) Tj /GS#30 gs 0 0 Td (a) Tj ET");
    CHECK_MSG(near128(escaped), std::to_string(escaped));
    CHECK(centre("0 g BT /F1 40 Tf 30 30 Td (a) Tj /GS1 gs 0 0 Td (a) Tj ET") < 10);
    CHECK(centre("0 g BT /F1 40 Tf 30 30 Td (a) Tj ET /GS0 gs BT /F1 40 Tf 30 30 Td (a) Tj ET") < 10);
}

TEST_CASE("render: text knockout looks ahead across the pieces of large contents") {
    // Contents read in pieces: 36 text objects of two Type 3 squares in one place, the first opaque, the second at
    // half opacity after 150 KB of white space, between long runs of white space. Each square is 50 % black.
    std::string block;
    uint32_t x = 12345;
    const char kWs[] = {'\t', '\n', '\f', '\r', ' ', '\0'};
    for (size_t i = 0; i < (size_t(1) << 20); ++i) {
        x = x * 1103515245u + 12345u;
        block += kWs[(x >> 16) % 6];
    }
    std::string content;
    content.reserve(size_t(32) << 20);
    for (int k = 0; k < 36; ++k) {
        const int px = 4 + 16 * (k % 6), py = 4 + 16 * (k / 6);
        content += block.substr(0, size_t(700) * 1024 + size_t(k) * 7919);
        content += "/GS1 gs 0 g BT /F1 8 Tf " + std::to_string(px) + " " + std::to_string(py) + " Td (a) Tj";
        content += block.substr(size_t(k) * 1013, size_t(150) * 1024);
        content += " /GS0 gs 0 0 Td (a) Tj ET\n";
    }
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << /Font << /F1 5 0 R >> "
          "/ExtGState << /GS0 << /ca 0.5 >> /GS1 << /ca 1 >> >> >> >>");
    b.add(streamObj("/Filter /FlateDecode", zlibCompress(content)));
    b.add("<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] /FontMatrix [0.001 0 0 0.001 0 0] "
          "/CharProcs << /a 6 0 R >> /Encoding << /Differences [97 /a] >> /FirstChar 97 /LastChar 97 /Widths [1000] >>");
    b.add(streamObj("", "1000 0 0 0 1000 1000 d1 0 0 1000 1000 re f"));
    const std::string pdf = b.build();
    CHECK(pdf.size() > (size_t(8) << 20));  // read in pieces on every system
    // Read by this thread alone, lexed in parallel, and interpreted in segments on other threads.
    const struct {
        int lex, interp;
        uint32_t ops;
    } modes[] = {{0, 0, 0}, {2, 0, 0}, {1, 2, 0}, {1, 1, 8}, {1, 1, 64}};
    for (const auto& m : modes) {
        leyenda::g_parLexMode = m.lex;
        leyenda::g_parInterpMode = m.interp;
        leyenda::g_parInterpOps = m.ops;
        const Rendered r = render(pdf);
        const std::string mode = std::to_string(m.lex) + "/" + std::to_string(m.interp) + "/" + std::to_string(m.ops);
        CHECK_MSG(r.ok, mode);
        for (int k = 0; k < 36; ++k) {
            const int cx = 8 + 16 * (k % 6), cy = 100 - (8 + 16 * (k / 6));
            CHECK_MSG(near(r.at(cx, cy), 128, 128, 128, 4), mode + ", square " + std::to_string(k));
        }
    }
    leyenda::g_parLexMode = leyenda::g_parInterpMode = 0;
    leyenda::g_parInterpOps = 0;
}

TEST_CASE("render: text knockout with Type 3 glyphs and a blend mode") {
    // Two square glyphs 40 wide overlapping by 20 (character spacing -20), in one text object.
    const std::string glyph = "1000 0 0 0 1000 1000 d1 0 0 1000 1000 re f";
    auto page = [&](const std::string& gs) {
        return onePage("/G gs 0 g BT /F1 40 Tf -20 Tc 10 10 Td (aa) Tj ET",
                       "/Font << /F1 5 0 R >> /ExtGState << /G << " + gs + " >> >>", "",
                       {"<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] /FontMatrix [0.001 0 0 0.001 0 0] "
                        "/CharProcs << /a 6 0 R >> /Encoding << /Differences [97 /a] >> /FirstChar 97 /LastChar 97 "
                        "/Widths [1000] >>",
                        streamObj("", glyph)});
    };
    for (const char* gs : {"/ca 0.5", "/ca 0.5 /BM /Multiply"}) {
        const Rendered r = render(page(gs));
        CHECK(r.ok);
        CHECK(near(r.at(20, 70), 128, 128, 128, 4));
        CHECK(near(r.at(40, 70), 128, 128, 128, 4));  // the second knocks the first out
        CHECK(near(r.at(60, 70), 128, 128, 128, 4));
    }
    // Under TK false they add up.
    const Rendered off = render(page("/ca 0.5 /TK false"));
    CHECK(near(off.at(20, 70), 128, 128, 128, 4));
    CHECK(near(off.at(40, 70), 64, 64, 64, 4));
}

namespace {
// Default colour spaces for the tests: gray 0 as red and 1 as blue (DefaultGray), RGB components turned
// (r, g, b) -> (b, r, g) (DefaultRGB), any CMYK as green (DefaultCMYK).
const std::string kDefaults =
    "/DefaultGray [/Separation /X /DeviceRGB << /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0 1] /N 1 >>] "
    "/DefaultRGB [/DeviceN [/R /G /B] /DeviceRGB 9 0 R] "
    "/DefaultCMYK [/DeviceN [/C /M /Y /K] /DeviceRGB 10 0 R]";
const std::string kTurn = streamObj("/FunctionType 4 /Domain [0 1 0 1 0 1] /Range [0 1 0 1 0 1]", "{ 3 1 roll }");
const std::string kGreen =
    streamObj("/FunctionType 4 /Domain [0 1 0 1 0 1 0 1] /Range [0 1 0 1 0 1]", "{ pop pop pop pop 0 1 0 }");
}  // namespace

TEST_CASE("render: default colour spaces replace the device spaces, unless turned off") {
    // Objects 5-8: a form and a pattern with their own defaults, a form without resources, a shading. 9, 10: the
    // functions of the defaults.
    const std::string form = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /ColorSpace << " +
                                           kDefaults + " >> >>",
                                       "1 0 0 rg 0 60 20 20 re f");
    const std::string pattern = streamObj("/PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] /XStep 10 /YStep 10 "
                                          "/Resources << /ColorSpace << " + kDefaults + " >> >>",
                                          "1 0 0 rg 0 0 10 10 re f");
    const std::string bare = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100]", "1 0 0 rg 40 60 20 20 re f");
    const std::string shading = "<< /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 1 0] /Function << /FunctionType 2 "
                                "/Domain [0 1] /C0 [1 0 0] /C1 [1 0 0] /N 1 >> /Extend [true true] >>";
    // The page: gray, RGB and CMYK by operator and by cs, an inline image, a shading; then the forms and the
    // pattern. The page's own defaults are in a form of their own (object 6 holds none), so that the rest
    // shows the defaults of forms and patterns alone.
    const std::string page =
        "q /D Do Q "
        "/F Do /Pattern cs /P scn 60 60 20 20 re f "
        "1 0 0 rg 80 60 20 20 re f";
    const std::string inner =
        "0 g 0 0 20 20 re f 1 0 0 rg 20 0 20 20 re f 0 0 0 1 k 40 0 20 20 re f "
        "/DeviceRGB cs 1 0 0 sc 60 0 20 20 re f "
        "q 20 0 0 20 0 20 cm BI /W 1 /H 1 /BPC 8 /CS /RGB /F /AHx ID ff0000> EI Q "
        "q 20 20 20 20 re W n /S sh Q "
        "/B Do";
    const std::string d = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /ColorSpace << " +
                                        kDefaults + " >> /Shading << /S 8 0 R >> /XObject << /B 7 0 R >> >>",
                                    inner);
    // Objects: 5 form F, 6 pattern P, 7 bare form B, 8 shading, 9 turn, 10 green, 11 form D.
    const std::string pdf = onePage(page, "/XObject << /F 5 0 R /D 11 0 R >> /Pattern << /P 6 0 R >>", "",
                                    {form, pattern, bare, shading, kTurn, kGreen, d});
    RenderSetup off;
    off.defaultColorSpaces = false;
    const Rendered plain = render(pdf, off), strict = render(pdf);
    CHECK(plain.ok);
    CHECK(strict.ok);
    // Rows: page y 10 -> device row 90, 30 -> 70, 70 -> 30.
    CHECK(near(plain.at(10, 90), 0, 0, 0));       // 0 g
    CHECK(near(plain.at(30, 90), 255, 0, 0));     // 1 0 0 rg
    CHECK(near(plain.at(70, 90), 255, 0, 0));     // DeviceRGB cs
    CHECK(near(plain.at(10, 70), 255, 0, 0));     // inline image
    CHECK(near(plain.at(30, 70), 255, 0, 0));     // shading
    CHECK(near(plain.at(50, 30), 255, 0, 0));     // form without resources, inside D
    CHECK(near(plain.at(10, 30), 255, 0, 0));     // form F
    CHECK(near(plain.at(70, 30), 255, 0, 0));     // pattern P
    CHECK(near(plain.at(90, 30), 255, 0, 0));     // page
    CHECK(near(strict.at(10, 90), 255, 0, 0));    // DefaultGray: 0 is red
    CHECK(near(strict.at(30, 90), 0, 255, 0));    // DefaultRGB: red turned to green
    CHECK(near(strict.at(50, 90), 0, 255, 0));    // DefaultCMYK: green
    CHECK(near(strict.at(70, 90), 0, 255, 0));
    CHECK(near(strict.at(10, 70), 0, 255, 0));
    CHECK(near(strict.at(30, 70), 0, 255, 0));
    CHECK(near(strict.at(50, 30), 0, 255, 0));    // inherits D's resources
    CHECK(near(strict.at(10, 30), 0, 255, 0));    // F's own defaults
    CHECK(near(strict.at(70, 30), 0, 255, 0));    // P's own defaults
    CHECK(near(strict.at(90, 30), 255, 0, 0));    // the page has none
    // The strict bit applies them even when they are turned off; the other strict behaviours change nothing here.
    RenderSetup forced = off;
    forced.strict = kStrictDefaultColorSpaces;
    CHECK(render(pdf, forced).px == strict.px);
    CHECK(render(pdf, strictSetup(kStrictDefaultColorSpaces)).px == strict.px);
    CHECK(render(pdf, strictSetup(kStrictAll & ~kStrictDefaultColorSpaces)).px == strict.px);
    off.strict = kStrictAll & ~kStrictDefaultColorSpaces;
    CHECK(render(pdf, off).px == plain.px);
    // A default with the wrong number of components is not used.
    const std::string wrong = onePage("1 0 0 rg 0 0 100 100 re f", "/ColorSpace << /DefaultRGB /DeviceGray >>");
    CHECK(near(render(wrong).at(50, 50), 255, 0, 0));
}

TEST_CASE("render: a default colour space also replaces the base of a palette and the alternate of an ink") {
    // DefaultRGB turns (r,g,b) into (b,r,g): red asked for under it is drawn green. Left to right: a palette colour,
    // a Separation tint, an image with a palette, each on DeviceRGB. Objects: 5 the turn, 6 the image.
    const std::string image = streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /BitsPerComponent 8 "
                                        "/ColorSpace [/Indexed /DeviceRGB 0 <ff0000>]",
                                        std::string(1, '\0'));
    const std::string pdf = onePage(
        "/X cs 0 sc 0 0 30 100 re f /T cs 1 scn 30 0 30 100 re f q 40 0 0 100 60 0 cm /I Do Q",
        "/ColorSpace << /DefaultRGB [/DeviceN [/R /G /B] /DeviceRGB 5 0 R] /X [/Indexed /DeviceRGB 0 <ff0000>] "
        "/T [/Separation /T /DeviceRGB << /FunctionType 2 /Domain [0 1] /C0 [1 1 1] /C1 [1 0 0] /N 1 >>] >> "
        "/XObject << /I 6 0 R >>",
        "", {kTurn, image});
    const Rendered on = render(pdf);
    CHECK(on.ok);
    CHECK(near(on.at(15, 50), 0, 255, 0));  // palette
    CHECK(near(on.at(45, 50), 0, 255, 0));  // ink alternate
    CHECK(near(on.at(80, 50), 0, 255, 0));  // image palette
    RenderSetup off;
    off.defaultColorSpaces = false;
    const Rendered plain = render(pdf, off);
    CHECK(near(plain.at(15, 50), 255, 0, 0));
    CHECK(near(plain.at(45, 50), 255, 0, 0));
    CHECK(near(plain.at(80, 50), 255, 0, 0));
    // On CalRGB, which is no device space, nothing is replaced.
    const std::string cal = onePage("/X cs 0 sc 0 0 100 100 re f",
                                    "/ColorSpace << /DefaultRGB [/DeviceN [/R /G /B] /DeviceRGB 5 0 R] "
                                    "/X [/Indexed [/CalRGB << /WhitePoint [0.9505 1 1.089] >>] 0 <ff0000>] >>",
                                    "", {kTurn});
    CHECK(render(cal).px == render(cal, off).px);
}

namespace {
// ICC profiles unlike the device conversions, for the default colour spaces: a linear grey (D50), an RGB with the
// Adobe RGB (1998) primaries and gamma 2.2, and a CMYK profile.
std::string iccOf(cmsHPROFILE p) {
    cmsUInt32Number n = 0;
    cmsSaveProfileToMem(p, nullptr, &n);
    std::string icc(n, '\0');
    cmsSaveProfileToMem(p, icc.data(), &n);
    cmsCloseProfile(p);
    return icc;
}
std::string grayIcc() {
    cmsToneCurve* c = cmsBuildGamma(nullptr, 1.0);
    const std::string icc = iccOf(cmsCreateGrayProfile(cmsD50_xyY(), c));
    cmsFreeToneCurve(c);
    return icc;
}
std::string wideRgbIcc() {
    cmsCIExyY white = {0.3127, 0.3290, 1.0};
    cmsCIExyYTRIPLE prim = {{0.64, 0.33, 1}, {0.21, 0.71, 1}, {0.15, 0.06, 1}};
    cmsToneCurve* c = cmsBuildGamma(nullptr, 2.2);
    cmsToneCurve* tc[3] = {c, c, c};
    const std::string icc = iccOf(cmsCreateRGBProfile(&white, &prim, tc));
    cmsFreeToneCurve(c);
    return icc;
}
std::string cmykIcc() {
    const std::vector<uint8_t> p = test::cmykProfile(96, 70);
    return std::string(p.begin(), p.end());
}
int maxDiff(uint32_t a, uint32_t b) {
    int m = 0;
    for (int k = 0; k < 24; k += 8) m = std::max(m, std::abs(int(a >> k & 0xff) - int(b >> k & 0xff)));
    return m;
}
}  // namespace

TEST_CASE("render: an ICC-based default colour space colours device colours and images as that space does") {
    // For each device space: a colour set by operator and a one-sample image, under Default<X> = [/ICCBased];
    // the same drawn in that ICC space by name must give the same pixels, and the device colour others.
    struct Case {
        const char* key;
        int n;
        std::string icc, op, sc, sample, device;
    };
    const Case cases[] = {
        {"DefaultGray", 1, grayIcc(), "0.5 g", "0.5", std::string("\x80", 1), "DeviceGray"},
        {"DefaultRGB", 3, wideRgbIcc(), "0.2 0.7 0.3 rg", "0.2 0.7 0.3", "\x33\xb3\x4d", "DeviceRGB"},
        {"DefaultCMYK", 4, cmykIcc(), "0.6 0.1 0.5 0.1 k", "0.6 0.1 0.5 0.1", "\x99\x1a\x80\x1a", "DeviceCMYK"},
    };
    for (const Case& k : cases) {
        const std::string icc = streamObj("/N " + std::to_string(k.n), k.icc);
        for (const bool image : {false, true}) {
            const std::string what = std::string(k.key) + (image ? " image" : " colour");
            // Objects: 5 the profile, 6 the image (its colour space named, or the device one).
            auto page = [&](bool named) {
                const std::string img = streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /BitsPerComponent 8 "
                                                  "/ColorSpace " + std::string(named ? "[/ICCBased 5 0 R]" : "/" + std::string(k.device)),
                                                  k.sample);
                const std::string content = image ? "q 100 0 0 100 0 0 cm /Im Do Q"
                                          : named ? "/CS0 cs " + k.sc + " sc 0 0 100 100 re f" : k.op + " 0 0 100 100 re f";
                const std::string res = "/XObject << /Im 6 0 R >> /ColorSpace << " +
                                        std::string(named ? "/CS0" : "/" + std::string(k.key)) + " [/ICCBased 5 0 R] >>";
                return onePage(content, res, "", {icc, img});
            };
            const Rendered def = render(page(false)), named = render(page(true));
            RenderSetup off;
            off.defaultColorSpaces = false;
            const Rendered dev = render(page(false), off);
            CHECK_MSG(def.ok && named.ok && dev.ok, what);
            CHECK_MSG(def.px == named.px, what);
            CHECK_MSG(maxDiff(def.at(50, 50), dev.at(50, 50)) > 10, what);  // the profile is not the device conversion
        }
    }
}

TEST_CASE("render: a DeviceRGB JPEG under an ICC-based DefaultRGB is drawn in that profile") {
    // A scanned page: a DeviceRGB JPEG filling the page under /DefaultRGB in a wide-gamut profile. Its green
    // must come out as the profile's, as if the image named the profile itself; turned off, as device RGB.
    const std::string icc = streamObj("/N 3", wideRgbIcc());
    const std::string jpeg = jpegOf(16, 16, 3, {40, 170, 60}, JCS_RGB, JCS_YCbCr);
    auto page = [&](const std::string& cs) {
        return onePage("q 100 0 0 100 0 0 cm /Im Do Q", "/XObject << /Im 6 0 R >> /ColorSpace << /DefaultRGB [/ICCBased 5 0 R] >>", "",
                       {icc, streamObj("/Type /XObject /Subtype /Image /Width 16 /Height 16 /BitsPerComponent 8 /ColorSpace " +
                                           cs + " /Filter /DCTDecode",
                                       jpeg)});
    };
    const Rendered def = render(page("/DeviceRGB")), named = render(page("[/ICCBased 5 0 R]"));
    RenderSetup off;
    off.defaultColorSpaces = false;
    const Rendered dev = render(page("/DeviceRGB"), off);
    CHECK(def.ok);
    CHECK(def.px == named.px);
    CHECK(maxDiff(def.at(50, 50), dev.at(50, 50)) > 20);
    CHECK(maxDiff(dev.at(50, 50), 0xff3caa28u) <= 3);  // device RGB: the samples as they are
}

TEST_CASE("render: default colour spaces give the same page read in parallel as read at once") {
    // Colours by operator, by cs and images under all three defaults (kDefaults), over many segments; fills before
    // any colour is set, and colours set once and used in later segments.
    std::string s = "0 0 5 5 re f 5 0 5 5 re f 0 1 0 rg ";
    for (int i = 0; i < 60; ++i) s += std::to_string(i % 20 * 5) + " 95 5 5 re f ";
    for (int i = 0; i < 400; ++i) {
        const std::string x = std::to_string(i % 10 * 10), y = std::to_string(i / 10 % 10 * 10);
        switch (i % 5) {
            case 0: s += "0." + std::to_string(i % 9) + " g "; break;
            case 1: s += "1 0." + std::to_string(i % 7) + " 0 rg "; break;
            case 2: s += "0 0 0." + std::to_string(i % 8) + " 0 k "; break;
            case 3: s += "/DeviceRGB cs 0 1 0." + std::to_string(i % 6) + " sc "; break;
            default: s += "q 10 0 0 10 " + x + " " + y + " cm BI /W 1 /H 1 /BPC 8 /CS /RGB /F /AHx ID 00ff80> EI Q "; break;
        }
        s += x + " " + y + " 10 10 re f\n";
    }
    const std::string pdf = onePage(s, "/ColorSpace << " + kDefaults + " >>", "", {"<< >>", "<< >>", "<< >>", "<< >>", kTurn, kGreen});
    leyenda::g_parLexMode = 2;
    const Rendered one = render(pdf);
    leyenda::g_parLexMode = 1;
    leyenda::g_parInterpMode = 1;
    for (const uint32_t ops : {3u, 17u, 200u}) {
        leyenda::g_parInterpOps = ops;
        const Rendered par = render(pdf);
        CHECK_MSG(par.ok && par.px == one.px, std::to_string(ops) + " operators a segment");
    }
    leyenda::g_parLexMode = leyenda::g_parInterpMode = 0;
    leyenda::g_parInterpOps = 0;
    RenderSetup off;
    off.defaultColorSpaces = false;
    CHECK(render(pdf, off).px != one.px);  // the defaults change this page
}

TEST_CASE("render: ICC-based default colour spaces resolved by many segments at once give the page read at once") {
    // Every segment meets the three ICC-based defaults first, with no transform made yet: each render has its own
    // colour store, so the segments' threads make and share them at the same time.
    std::string s;
    for (int i = 0; i < 600; ++i) {
        const std::string x = std::to_string(i % 20 * 5), y = std::to_string(i / 20 % 20 * 5);
        switch (i % 4) {
            case 0: s += "0." + std::to_string(i % 9) + " g "; break;
            case 1: s += "0.2 0." + std::to_string(i % 7) + " 0.6 rg "; break;
            case 2: s += "0.1 0.5 0." + std::to_string(i % 8) + " 0.2 k "; break;
            default: s += "q 5 0 0 5 " + x + " " + y + " cm /Im Do Q "; break;
        }
        s += x + " " + y + " 5 5 re f\n";
    }
    // Objects: 5-7 the profiles, 8 the image.
    const std::string pdf = onePage(s, "/XObject << /Im 8 0 R >> /ColorSpace << /DefaultGray [/ICCBased 5 0 R] "
                                       "/DefaultRGB [/ICCBased 6 0 R] /DefaultCMYK [/ICCBased 7 0 R] >>", "",
                                    {streamObj("/N 1", grayIcc()), streamObj("/N 3", wideRgbIcc()),
                                     streamObj("/N 4", cmykIcc()),
                                     streamObj("/Type /XObject /Subtype /Image /Width 2 /Height 1 /BitsPerComponent 8 "
                                               "/ColorSpace /DeviceRGB", std::string("\x20\xc0\x40\xe0\x30\x90", 6))});
    leyenda::g_parLexMode = 2;
    const Rendered one = render(pdf);
    CHECK(one.ok);
    leyenda::g_parLexMode = 1;
    leyenda::g_parInterpMode = 1;
    for (int round = 0; round < 4; ++round)
        for (const uint32_t ops : {2u, 9u, 50u}) {
            leyenda::g_parInterpOps = ops;
            const Rendered par = render(pdf);
            CHECK_MSG(par.ok && par.px == one.px, std::to_string(ops) + " operators a segment");
        }
    leyenda::g_parLexMode = leyenda::g_parInterpMode = 0;
    leyenda::g_parInterpOps = 0;
}

TEST_CASE("render: Type 3 glyphs follow the invisible text rendering mode only") {
    // 9.3.6: only mode 3 applies to Type 3 glyphs. In every other mode the glyph is painted as its content
    // stream says, and the clipping modes do not clip: a square drawn after ET shows. The retired strict bit
    // changes nothing.
    const std::string glyph = "1000 0 0 0 1000 1000 d1 0 0 1000 1000 re f";
    for (int mode = 0; mode < 8; ++mode) {
        const std::string pdf = type3Page(std::to_string(mode) + " Tr 1 0 0 rg 2 w BT /F1 40 Tf 10 10 Td (a) Tj ET "
                                          "0 1 0 rg 60 60 30 30 re f", glyph);
        const std::string about = std::to_string(mode) + " Tr";
        const Rendered plain = render(pdf);
        CHECK_MSG(plain.ok, about);
        if (mode == 3) CHECK_MSG(near(plain.at(30, 70), 255, 255, 255), about);  // invisible
        else CHECK_MSG(near(plain.at(30, 70), 255, 0, 0), about);                 // the glyph's own fill
        CHECK_MSG(near(plain.at(75, 25), 0, 255, 0), about);                       // not clipped
        CHECK_MSG(render(pdf, strictSetup(kStrictType3RenderModes)).px == plain.px, about);
    }
    // Other fonts keep mode 3 invisible.
    const std::string font = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>";
    CHECK(darkest(render(onePage("3 Tr 0 g BT /F1 60 Tf 10 20 Td (H) Tj ET", font))) == 255);
}

TEST_CASE("render: three hundred nested forms are drawn whole, strict deep nesting or not") {
    for (int n : {300, 1000}) {
        const std::string pdf = nestedForms(n, "");
        const Rendered plain = render(pdf), strict = render(pdf, strictSetup(kStrictDeepNesting));
        CHECK(plain.ok);
        CHECK(strict.ok);
        CHECK(plain.pd.dropped == 0);
        CHECK(plain.px == strict.px);
        CHECK(strict.pd.dropped == 0);
        CHECK(strict.at(50, 50) == 0xffff0000u);  // the innermost form's blue
        CHECK(strict.at(5, 5) == 0xff0000ffu);
        CHECK(render(pdf, strictSetup(kStrictAll & ~kStrictDeepNesting)).px == plain.px);
    }
    // Groups drawn whole at opacity 1 nest as deep.
    const std::string groups = nestedForms(300, "/Group << /S /Transparency /I true >>");
    const Rendered g0 = render(groups), g1 = render(groups, strictSetup(kStrictDeepNesting));
    CHECK(g0.px == g1.px);
    CHECK(g1.pd.dropped == 0);
    CHECK(g1.at(50, 50) == 0xffff0000u);
    // Within the limit, the same pixels either way.
    const std::string pdf = nestedForms(40, "/Group << /S /Transparency /I true >>");
    CHECK(render(pdf).px == render(pdf, strictSetup(kStrictDeepNesting)).px);
}

TEST_CASE("render: Type 3 glyphs nested in a hundred forms are drawn, strict deep nesting or not") {
    std::vector<std::string> objs;
    const int n = 100;
    for (int k = 0; k < n; ++k)
        objs.push_back(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /XObject << /F " +
                                     std::to_string(6 + k) + " 0 R >> /Font << /T " + std::to_string(5 + n) + " 0 R >> >>",
                                 k == n - 1 ? "0 0 1 rg BT /T 40 Tf 30 30 Td (a) Tj ET" : "/F Do"));
    objs.push_back("<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] /FontMatrix [0.001 0 0 0.001 0 0] "
                   "/CharProcs << /a " + std::to_string(6 + n) + " 0 R >> /Encoding << /Differences [97 /a] >> "
                   "/FirstChar 97 /LastChar 97 /Widths [1000] >>");
    objs.push_back(streamObj("", "1000 0 0 0 1000 1000 d1 0 0 1000 1000 re f"));
    const std::string pdf = onePage("1 0 0 rg 0 0 100 100 re f /F Do", "/XObject << /F 5 0 R >>", "", objs);
    // Objects: the forms 5 .. 4 + n, each naming the next; the font 5 + n; its glyph 6 + n.
    const Rendered plain = render(pdf), strict = render(pdf, strictSetup(kStrictDeepNesting));
    CHECK(plain.pd.dropped == 0);
    CHECK(plain.px == strict.px);
    CHECK(strict.pd.dropped == 0);
    CHECK(strict.at(50, 50) == 0xffff0000u);
}

namespace {

// Contents read on several threads for as long as it lives, in segments of 'ops' operators.
struct ParallelContents {
    explicit ParallelContents(uint32_t ops) {
        leyenda::g_parLexMode = leyenda::g_parInterpMode = 1;
        leyenda::g_parInterpOps = ops;
    }
    ~ParallelContents() {
        leyenda::g_parLexMode = leyenda::g_parInterpMode = 0;
        leyenda::g_parInterpOps = 0;
    }
};

// n shapes scattered over a page of 100 units, more to a band than the raster's lists of lone shapes hold. 'shape'
// writes one from its position (in tenths of a unit) and its number.
template <class F>
std::string cloud(int n, F&& shape) {
    std::string s;
    uint32_t seed = 4242;
    for (int i = 0; i < n; ++i) {
        seed = seed * 1664525u + 1013904223u;
        s += shape(20 + int((seed >> 8) % 950), 20 + int((seed >> 18) % 950), i);
    }
    return s;
}
std::string at(int x, int y) { return std::to_string(x) + " " + std::to_string(y); }

bool sameList(const PageDL& a, const PageDL& b) {
    if (a.dls.size() != b.dls.size() || a.paints.size() != b.paints.size()) return false;
    for (size_t i = 0; i < a.dls.size(); ++i) {
        const DL &p = a.dls[i], &q = b.dls[i];
        if (p.cmds.size() != q.cmds.size() || p.geom.size() != q.geom.size() || p.gq != q.gq || p.gox != q.gox ||
            p.goy != q.goy || p.gExactF != q.gExactF)
            return false;
        for (size_t k = 0; k < p.cmds.size(); ++k) {
            const Cmd &c = p.cmds[k], &d = q.cmds[k];
            if (c.op != d.op || c.flags != d.flags || c.ocg != d.ocg || c.paint != d.paint || c.a != d.a ||
                c.b != d.b || c.c != d.c || !std::equal(c.bb, c.bb + 4, d.bb))
                return false;
        }
        if (!std::equal(p.geom.begin(), p.geom.end(), q.geom.begin())) return false;
    }
    return a.st.paths == b.st.paths && a.st.segments == b.st.segments && a.st.ops == b.st.ops &&
           a.problems == b.problems && a.dropped == b.dropped;
}

constexpr const char* kTenth = "0.1 0 0 0.1 0 0 cm 1 J 1 j 3 w 0.2 0.4 0.7 rg 0.7 0.1 0.3 RG\n";

}  // namespace

namespace {

// Paths, curves, text, clips and state saved and restored, in every order: at least 'bytes' of contents.
std::string mixedContents(size_t bytes) {
    uint32_t seed = 5;
    auto rnd = [&](uint32_t k) { seed = seed * 1664525u + 1013904223u; return std::to_string(int((seed >> 12) % k)); };
    std::string c;
    int open = 0;
    while (c.size() < bytes) {
        switch ((seed >> 20) % 7) {
            case 0: c += rnd(100) + " " + rnd(100) + " m " + rnd(100) + " " + rnd(100) + " l " + rnd(100) + " " + rnd(100) + " l f\n"; break;
            case 1: c += rnd(100) + " " + rnd(100) + " m " + rnd(100) + " " + rnd(100) + " " + rnd(100) + " " + rnd(100) + " " + rnd(100) + " " + rnd(100) + " c S\n"; break;
            case 2: c += "0." + rnd(10) + " 0." + rnd(10) + " 0." + rnd(10) + " rg " + rnd(3) + " w\n"; break;
            case 3: c += "BT /F1 " + rnd(9) + " Tf " + rnd(90) + " " + rnd(90) + " Td (a\\)b" + rnd(99) + ") Tj ET\n"; break;
            case 4: if (open < 6) { c += "q 1 0 0 1 " + rnd(3) + " 0 cm\n"; ++open; } else rnd(2); break;
            case 5: if (open > 0) { c += "Q\n"; --open; } else rnd(2); break;
            default: c += rnd(100) + " " + rnd(100) + " 9 5 re f*\n"; if (open) c += "0 0 90 9" + rnd(9) + " re W n\n"; break;
        }
    }
    for (; open > 0; --open) c += "Q ";
    return c;
}

// The same lists but for the numbers of the paints: a segment brings its own, equal ones among them.
bool sameButPaints(const PageDL& x, PageDL y) {
    if (x.dls.size() != y.dls.size()) return false;
    for (size_t l = 0; l < x.dls.size(); ++l) {
        if (x.dls[l].cmds.size() != y.dls[l].cmds.size()) return false;
        for (size_t i = 0; i < x.dls[l].cmds.size(); ++i) {
            const Cmd& c = x.dls[l].cmds[i];
            Cmd& d = y.dls[l].cmds[i];
            if (c.op == Op::Path || c.op == Op::Glyphs) {
                const Paint &p = x.paints[c.paint], &q = y.paints[d.paint];
                if (p.fill != q.fill || p.stroke != q.stroke || p.width != q.width || p.cap != q.cap || p.join != q.join || p.dash != q.dash || p.pen != q.pen)
                    return false;
                d.paint = c.paint;
            }
        }
        for (int k = 0; k < 4; ++k)
            if (x.dls[l].ext[k] != y.dls[l].ext[k] && l > 0) return false;
    }
    y.paints.resize(x.paints.size());  // compared above
    return sameList(x, y);
}

}  // namespace

TEST_CASE("render: contents of a few hundred KB read on several threads make the same page") {
    // From 256 KB as stored: paths, curves, text, clips and state saved and restored, in every order. The list and
    // the pixels are those of one thread; a little under that size, and with fewer than four threads, one thread
    // reads it.
    const std::string res = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>";
    const bool four = ThreadLimit::threads(4) >= 4;
    struct Case { size_t bytes; bool split; };
    for (const Case& k : {Case{200 << 10, false}, Case{400 << 10, true}, Case{(kSlowBuild ? 600 : 1500) << 10, true}}) {
        const std::string pdf = onePage(mixedContents(k.bytes), res);
        g_parLexMode = 2;
        const Rendered one = render(pdf);
        g_parLexMode = 0;
        const Rendered a = render(pdf);
        const std::string what = std::to_string(k.bytes >> 10) + " KB, segments " + std::to_string(a.pd.st.contentSegs);
        CHECK_EQ(one.pd.st.contentSegs, uint64_t(0));
        CHECK_MSG((a.pd.st.contentSegs > 0) == (k.split && four), what);
        CHECK_MSG(a.px == one.px, what);
        CHECK_MSG(sameButPaints(a.pd, one.pd), what);
        const ThreadLimit few(3);
        CHECK_EQ(render(pdf).pd.st.contentSegs, uint64_t(0));
    }
}

TEST_CASE("render: large forms read on several threads make the same page, each read once") {
    // A form of 600 KB drawn three times under the same state, and then with another font size, line width or dash set
    // before it, on which its glyphs and strokes depend: read once for each state, as on one thread. Inside
    // a second form too, and with a small one, which one thread reads. The lists and the pixels are the same.
    const std::string font = "/Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >>";
    const std::string leaf = "/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << " + font + " >>";
    const std::string inherits = "BT 5 5 Td (abc) Tj ET 10 10 m 90 20 l S ";
    auto late = [](const std::string& what) {  // what it inherits is used only in the middle, by a segment
        std::string c;
        for (int i = 0; i < 60000; ++i) c += (i == 30000 ? what : std::string()) + std::to_string(i % 97) + " " + std::to_string(i % 89) + " 3 2 re f\n";
        return c;
    };
    const std::vector<std::string> objs = {
        streamObj(leaf, inherits + mixedContents(600 << 10)), streamObj(leaf, inherits + mixedContents(20 << 10)),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /I true >> /Resources << /XObject << /B 5 0 R >> >>",
                  "0.5 0 0 0.5 20 20 cm /B Do"),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /K true >> /Resources << /XObject << /B 5 0 R >> >>",
                  "1 0 0 1 3 0 cm /B Do"),
        streamObj(leaf, late("BT 5 5 Td (abc) Tj ET ")),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << " + font + " /XObject << /B 5 0 R >> >>",
                  mixedContents(300 << 10) + " /B Do " + mixedContents(300 << 10)),
        streamObj(leaf, late("10 10 m 90 20 l S "))};
    const std::string res = font + " /XObject << /B 5 0 R /S 6 0 R /N 7 0 R /K 8 0 R /L 9 0 R /BB 10 0 R /S2 11 0 R >>";
    const bool four = ThreadLimit::threads(4) >= 4;
    struct Case { const char* name; std::string page; uint64_t split; };
    const std::vector<Case> cases = {
        {"three times", "/F1 9 Tf q 0.3 0 0 0.3 0 0 cm /B Do Q q 0.3 0 0 0.3 40 0 cm /B Do Q q 0.3 0 0 0.3 0 40 cm /B Do Q", 1},
        {"other states", "/F1 9 Tf q 0.3 0 0 0.3 0 0 cm /B Do Q /F1 20 Tf q 0.3 0 0 0.3 40 0 cm /B Do Q 8 w q 0.3 0 0 0.3 0 40 cm /B Do Q", 3},
        {"text used late", "/F1 9 Tf /L Do /F1 20 Tf /L Do /L Do", 2},
        {"stroke used late", "5 w /S2 Do [9 4] 0 d /S2 Do /S2 Do", 2},
        {"large in large", "/F1 9 Tf /BB Do", 1},
        {"small", "/F1 9 Tf /S Do", 0},
        {"nested", "/F1 9 Tf /N Do 0.5 0 0 0.5 50 50 cm /B Do", 1},
        {"knockout", "/F1 9 Tf /K Do", 0}};
    for (const Case& k : cases) {
        const std::string pdf = onePage(k.page, res, "", objs);
        RenderSetup off;
        off.fastPaths = kFastAll & ~uint32_t(kFastFormThreads);
        const Rendered one = render(pdf, off), a = render(pdf);
        const std::string what = std::string(k.name) + ": split " + std::to_string(a.pd.st.splitForms) + ", lists " + std::to_string(a.pd.dls.size()) +
                                 " and " + std::to_string(one.pd.dls.size());
        CHECK_EQ(one.pd.st.splitForms, uint64_t(0));
        CHECK_MSG(a.pd.st.splitForms == (four ? k.split : 0), what);
        CHECK_MSG(a.px == one.px, what);
        CHECK_MSG(sameButPaints(a.pd, one.pd), what);
    }
}

TEST_CASE("render: clouds of tiny shapes draw the same with and without their fast path") {
    const auto dot = [](int x, int y, int) { return at(x, y) + " m " + at(x, y) + " l S\n"; };
    const auto rect = [](int x, int y, int i) { return at(x, y) + " " + at(3 + i % 9, 2 + i % 7) + " re f\n"; };
    const auto quad = [](int x, int y, int i) {
        return at(x, y) + " m " + at(x + 9, y + i % 5) + " l " + at(x + 7, y + 8) + " l " + at(x - i % 4, y + 6) +
               (i % 2 ? " l f\n" : " l h f*\n");
    };
    const auto mixed = [&](int x, int y, int i) {
        return i % 3 == 0 ? dot(x, y, i) : i % 3 == 1 ? rect(x, y, i) : quad(x, y, i);
    };
    struct Case {
        const char* name;
        std::string content, resources;
    };
    const std::vector<Case> cases = {
        {"dots", kTenth + cloud(24000, dot), ""},
        {"rectangles", kTenth + cloud(24000, rect), ""},
        {"quadrilaterals", kTenth + cloud(24000, quad), ""},
        {"mixed", kTenth + cloud(24000, mixed), ""},
        {"mirrored axes", "q -1 0 0 1 100 0 cm " + (kTenth + cloud(24000, mixed)) + " Q", ""},
        {"unequal axes", "q 1 0.2 0 0.7 0 5 cm " + (kTenth + cloud(24000, mixed)) + " Q", ""},
        {"translucent", "/G gs " + (kTenth + cloud(24000, mixed)), "/ExtGState << /G << /ca 0.4 /CA 0.3 >> >>"},
        {"in a slanted clip", "10 5 m 95 20 l 80 97 l 3 70 l h W n " + (kTenth + cloud(40000, mixed)), ""},
        {"over a blend mode", "/M gs 1 1 0 rg 0 0 60 60 re f /N gs " + (kTenth + cloud(24000, mixed)),
         "/ExtGState << /M << /BM /Multiply >> /N << /BM /Normal >> >>"},
        {"partly off the page", "q 1 0 0 1 -30 60 cm " + (kTenth + cloud(40000, mixed)) + " Q", ""},
    };
    for (const Case& c : cases) {
        const std::string pdf = onePage(c.content, c.resources);
        for (const bool full : {true, false})
            for (const uint32_t ops : {23u, 1000u}) {
                const ParallelContents par(ops);
                RenderSetup on, off;
                on.width = off.width = 120;
                on.thinFull = off.thinFull = full;
                on.compactLive = off.compactLive = ops > 100;
                off.fastPaths = 0;
                if (!full) on.fastPaths = kFastAll & ~kFastMarkUnion;  // judged by coverage: see its own tests
                const Rendered a = render(pdf, on), b = render(pdf, off);
                const std::string where = std::string(c.name) + (full ? ", full" : ", coverage") + ", " + std::to_string(ops);
                CHECK_MSG(a.ok && b.ok && a.px == b.px, where);
                CHECK_MSG(sameList(a.pd, b.pd), where);
                CHECK_MSG(a.pd.st.tinyShapes > 1000, where + ": read " + std::to_string(a.pd.st.tinyShapes));
                CHECK_MSG(a.st.tinyShapes > 1000, where + ": drawn " + std::to_string(a.st.tinyShapes));
                CHECK(b.pd.st.tinyShapes == 0 && b.st.tinyShapes == 0);
            }
    }
}

TEST_CASE("render: a run of tiny marks of one colour is drawn as the area they cover together") {
    // A square of 20.3 x 20.3 pixels covered by dots 0.24 wide every 0.08 (and, between them, squares of 0.2): about
    // 160 marks a pixel. Composited one by one, each by its own share, they add up: the square's partial columns
    // and rows came out nearly opaque. Drawn as their union, the edge columns show the share they really cover.
    std::string content = "0.8 0 0 RG 0.8 0 0 rg 0.24 w 1 J ";
    char buf[96];
    const double x0 = 40, y0 = 40, step = 0.08;
    const int n = int(20.3 / step);
    for (int j = 0; j <= n; ++j)
        for (int i = 0; i <= n; ++i) {
            const double x = x0 + i * step, y = y0 + j * step;
            if ((i + j) % 3 == 0) std::snprintf(buf, sizeof buf, "%.3f %.3f 0.2 0.2 re f ", x - 0.1, y - 0.1);
            else std::snprintf(buf, sizeof buf, "%.3f %.3f m %.3f %.3f l S ", x, y, x, y);
            content += buf;
        }
    const std::string pdf = onePage(content);
    // the union: [x0 - 0.12, x0 + n step + 0.12] on each axis, near enough (dots round, squares 0.1 out)
    const double lo = x0 - 0.12, hi = x0 + n * step + 0.12;
    for (const uint32_t bits : {uint32_t(kFastAll), uint32_t(kFastAll & ~kFastMarkUnion)}) {
        RenderSetup cov;
        cov.thinFull = false;
        cov.fastPaths = bits;
        const Rendered r = render(pdf, cov);
        CHECK(r.ok);
        if (!r.ok) return;
        // the page is 100 x 100 pt drawn 100 px wide: a pixel a point, rows from the top
        double inside = 0, left = 0, right = 0;
        for (int y = 45; y < 55; ++y) {
            inside += 255 - G(r.at(50, 99 - y));
            left += 255 - G(r.at(int(lo), 99 - y));
            right += 255 - G(r.at(int(hi), 99 - y));
        }
        const double shareL = left / inside, shareR = right / inside;  // of a covered pixel's ink
        const double exactL = 1 - (lo - std::floor(lo)), exactR = hi - std::floor(hi);
        const bool judged = bits & kFastMarkUnion;
        const std::string where = std::string(judged ? "union" : "one by one") + ": left " + std::to_string(shareL) +
                                  " of " + std::to_string(exactL) + ", right " + std::to_string(shareR) + " of " + std::to_string(exactR);
        if (judged) {
            CHECK_MSG(std::fabs(shareL - exactL) < 0.06 && std::fabs(shareR - exactR) < 0.06, where);
            CHECK_MSG(r.st.tinyShapes > 30000, where);
        } else {
            CHECK_MSG(std::fabs(shareL - exactL) > 0.1 || std::fabs(shareR - exactR) > 0.1, where);  // what it mends
        }
    }
}

TEST_CASE("render: a run of tiny thin marks apart from each other is left to the other paths") {
    // A trace drawn as 3000 separate segments 0.05 wide, and a hatch of short strokes: the marks touch each other only
    // at their ends, covering little of the pixels they cross. Sampled 8 x 8, lines that thin would break into dots:
    // such runs keep what the other paths draw.
    std::string content = "0 0 0.6 RG 0.05 w 1 J ";
    char buf[96];
    for (int i = 0; i < 3000; ++i) {
        const double x = 5 + i * 0.03, y = 50 + 20 * std::sin(i * 0.02), xn = x + 0.03, yn = 50 + 20 * std::sin((i + 1) * 0.02);
        std::snprintf(buf, sizeof buf, "%.4f %.4f m %.4f %.4f l S ", x, y, xn, yn);
        content += buf;
    }
    for (int i = 0; i < 2000; ++i) {
        const double x = 5 + (i % 100) * 0.9, y = 75 + (i / 100) * 1.1;
        std::snprintf(buf, sizeof buf, "%.4f %.4f m %.4f %.4f l S ", x, y, x + 0.6, y + 0.6);
        content += buf;
    }
    const std::string pdf = onePage(content);
    RenderSetup on, off;
    on.thinFull = off.thinFull = false;
    off.fastPaths = kFastAll & ~kFastMarkUnion;
    const Rendered a = render(pdf, on), b = render(pdf, off);
    CHECK(a.ok && b.ok && a.px == b.px);
}

TEST_CASE("render: contents close to a cloud of tiny shapes are left to the general path") {
    struct Case {
        const char* name;
        std::string content, resources;
        bool read, drawn;  // whether each half of the fast path may take them
    };
    const auto shape = [](const char* before, const char* tail) {
        return [=](int x, int y, int) { return before + at(x, y) + " m " + at(x, y) + tail; };
    };
    const std::string res = "/ExtGState << /M << /BM /Multiply >> >>";
    const int n = 12000;
    const std::vector<Case> cases = {
        // read by the interpreter as usual
        {"a colour between shapes", kTenth + cloud(n, shape("0.5 0 0 RG ", " l S\n")), "", false, true},
        {"saved states", kTenth + cloud(n, shape("q ", " l S Q\n")), "", false, true},
        {"one operand too many", kTenth + cloud(n, shape("9 ", " l S\n")), "", false, true},
        {"stray delimiters", kTenth + cloud(n, shape("", " l ) S\n")), "", false, true},
        {"an operand to the painting", kTenth + cloud(n, shape("", " l 1 S\n")), "", false, true},
        {"a missing operand", kTenth + cloud(n, shape("", " l 5 l S\n")), "", false, true},
        {"filled and stroked", kTenth + cloud(n, [](int x, int y, int) { return at(x, y) + " 4 4 re B\n"; }), "", false, false},
        {"discarded", kTenth + cloud(n, shape("", " l n\n")), "", false, false},
        {"two subpaths", kTenth + cloud(n, [](int x, int y, int) {
             return at(x, y) + " 4 4 re " + at(x + 5, y) + " 4 4 re f\n"; }), "", false, false},
        {"five corners", kTenth + cloud(n, [](int x, int y, int) {
             return at(x, y) + " m " + at(x + 6, y) + " l " + at(x + 8, y + 4) + " l " + at(x + 3, y + 8) + " l " +
                    at(x - 1, y + 4) + " l f\n"; }), "", false, false},
        {"curves", kTenth + cloud(n, [](int x, int y, int) {
             return at(x, y) + " m " + at(x + 6, y) + " " + at(x + 6, y + 6) + " " + at(x, y + 6) + " c f\n"; }), "", false, false},
        // drawn by the raster as usual
        {"a blend mode", "/M gs " + (kTenth + cloud(n, shape("", " l S\n"))), res, true, false},
        {"dashes", kTenth + ("[2 1] 0 d " + cloud(n, shape("", " l S\n"))), "", true, false},
        {"square caps", kTenth + ("2 J " + cloud(n, shape("", " l S\n"))), "", true, false},
        {"lines wider than a pixel", kTenth + ("20 w " + cloud(n, shape("", " l S\n"))), "", true, false},
        {"long lines", kTenth + cloud(n, [](int x, int y, int) { return at(x, y) + " m " + at(x + 60, y + 9) + " l S\n"; }),
         "", true, false},
        {"large rectangles", kTenth + cloud(n, [](int x, int y, int) { return at(x, y) + " 60 50 re f\n"; }), "", true, false},
        {"triangles", kTenth + cloud(n, [](int x, int y, int) {
             return at(x, y) + " m " + at(x + 6, y) + " l " + at(x + 3, y + 8) + " l f\n"; }), "", true, false},
        {"a pattern", "/Pattern cs /P1 scn " + cloud(n, [](int x, int y, int) {
             return at(x / 10, y / 10) + " 1 1 re f\n"; }),
         "/Pattern << /P1 << /PatternType 2 /Shading << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0] "
         "/Function << /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0 1] /N 1 >> >> >> >>", true, false},
    };
    for (const Case& c : cases) {
        const std::string pdf = onePage(c.content, c.resources);
        for (const bool full : {true, false}) {
            const ParallelContents par(500);
            RenderSetup on, off;
            on.width = off.width = 120;
            on.thinFull = off.thinFull = full;
            off.fastPaths = 0;
            if (!full) on.fastPaths = kFastAll & ~kFastMarkUnion;  // judged by coverage: see its own tests
            const Rendered a = render(pdf, on), b = render(pdf, off);
            const std::string where = std::string(c.name) + (full ? ", full" : ", coverage");
            CHECK_MSG(a.ok && b.ok && a.px == b.px, where);
            CHECK_MSG(sameList(a.pd, b.pd), where);
            CHECK_MSG((a.pd.st.tinyShapes > 0) == c.read, where + ": read " + std::to_string(a.pd.st.tinyShapes));
            CHECK_MSG((a.st.tinyShapes > 0) == c.drawn, where + ": drawn " + std::to_string(a.st.tinyShapes));
        }
    }
}

TEST_CASE("render: few tiny shapes, and shapes of a single kind of odd numbers, keep the general path's result") {
    // Values no box holds, repeated signs, a run cut by the end of the contents.
    const std::string odd = kTenth + cloud(9000, [](int x, int y, int i) {
        return i % 50 == 7   ? "1e9 99999999999 m 0 0 l S\n"
               : i % 50 == 9 ? at(x, y) + " -400000 3 re f\n"
               : i % 50 == 11 ? "--" + at(x, y) + " m +3 .5 l S\n"
                              : at(x, y) + " -3 4 re f\n";
    }) + "10 10 m 20 20 l";
    for (const std::string& content : {odd, kTenth + cloud(30, [](int x, int y, int) { return at(x, y) + " 4 4 re f\n"; })}) {
        const std::string pdf = onePage(content);
        const ParallelContents par(300);
        RenderSetup on, off;
        off.fastPaths = 0;
        const Rendered a = render(pdf, on), b = render(pdf, off);
        CHECK(a.ok && b.ok && a.px == b.px);
        CHECK(sameList(a.pd, b.pd));
    }
}

TEST_CASE("render: each fast path of large contents alone gives the general path's display list") {
    // Paths of 1 to 12 verbs with curves, closed or not, some repeated, one with coordinates out of any range.
    const std::string content = kTenth + cloud(6000, [](int x, int y, int i) {
        const int k = i % 7 ? i : 7;  // every seventh is the same path again
        if (i % 7 == 0) x = 300, y = 400;
        std::string s = at(x, y) + " m ";
        for (int j = 0; j < k % 11; ++j)
            s += (j % 4 == 3) ? at(x + j, y) + " " + at(x, y + 2 * j) + " " + at(x + 5, y + j) + " c "
                              : at(x + 3 * j, y + (j * j) % 13) + ".25 l ";
        if (i % 1000 == 999) s += "-9999999 1e3 l 88888888888 3 l ";
        return s + (k % 3 ? "h " : "") + (k % 2 ? "S\n" : "f\n");
    });
    const std::string pdf = onePage(content);
    const ParallelContents par(400);
    for (const bool live : {true, false}) {
        RenderSetup off;
        off.compactLive = live;
        off.fastPaths = 0;
        const Rendered b = render(pdf, off);
        CHECK(b.ok && b.pd.st.paths > 5000);
        for (const uint32_t bits : {uint32_t(kFastNumbers), uint32_t(kFastShortPaths), uint32_t(kFastDotCloud), uint32_t(kFastAll)}) {
            RenderSetup on = off;
            on.fastPaths = bits;
            const Rendered a = render(pdf, on);
            CHECK_MSG(a.px == b.px && sameList(a.pd, b.pd), std::to_string(bits));
        }
    }
}

TEST_CASE("render: fills of very many needles draw their union") {
    // Needles (triangles far thinner than a pixel) in one nonzero fill, written as the general path would meet
    // them: many per subpath, joined by bridges walked there and back, some sides as straight curves, some needles
    // repeated. A grating of needles side by side covers its box once; two gratings of half cover crossing each
    // other cover three quarters. Near misses go to the general path untouched.
    struct Tri { double x[3], y[3]; };
    auto grating = [](double x0, double x1, double y0, double y1, double cell, double share, bool vertical) {
        std::vector<Tri> t;
        const double w = cell * share;
        for (double a = x0; a + cell <= x1 + 1e-9; a += cell) {
            Tri up{{a, a + w, a + w / 2}, {y0, y0, y1}};
            Tri down{{a + w / 2, a + w, a + 1.5 * w}, {y1, y0, y1}};
            if (share < 1) down = Tri{{a + w, a + 1.5 * w, a + 2 * w}, {y1, y0, y1}};
            for (Tri* q : {&up, &down}) {
                if (!vertical)
                    for (int i = 0; i < 3; ++i) std::swap(q->x[i], q->y[i]);
                t.push_back(*q);
            }
        }
        return t;
    };
    auto pathOf = [](const std::vector<Tri>& tris, bool reverseOne, const char* paint) {
        std::string s;
        char buf[160];
        size_t i = 0;
        int k = 0;
        while (i < tris.size()) {
            const size_t n = std::min<size_t>(tris.size() - i, 300);
            std::vector<std::pair<double, double>> starts;
            for (size_t j = i; j < i + n; ++j, ++k) {
                Tri t = tris[j];
                if (reverseOne && j == tris.size() / 2) std::swap(t.x[1], t.x[2]), std::swap(t.y[1], t.y[2]);
                const bool flip = (t.x[1] - t.x[0]) * (t.y[2] - t.y[0]) - (t.x[2] - t.x[0]) * (t.y[1] - t.y[0]) < 0;
                if (flip && !(reverseOne && j == tris.size() / 2)) std::swap(t.x[1], t.x[2]), std::swap(t.y[1], t.y[2]);  // all one way
                std::snprintf(buf, sizeof buf, "%.4f %.4f %s\n", t.x[0], t.y[0], starts.empty() ? "m" : "l");
                s += buf;
                starts.push_back({t.x[0], t.y[0]});
                for (int q = 1; q <= 3; ++q) {
                    const int e = q % 3, b = q - 1;
                    if (k % 7 == 3)  // a straight curve: control points on its ends
                        std::snprintf(buf, sizeof buf, "%.4f %.4f %.4f %.4f %.4f %.4f c\n", t.x[b], t.y[b], t.x[e], t.y[e], t.x[e], t.y[e]);
                    else
                        std::snprintf(buf, sizeof buf, "%.4f %.4f l\n", t.x[e], t.y[e]);
                    s += buf;
                }
                if (k % 11 == 5) {  // a repeat, back at its start
                    for (int q = 1; q <= 3; ++q) {
                        std::snprintf(buf, sizeof buf, "%.4f %.4f l\n", t.x[q % 3], t.y[q % 3]);
                        s += buf;
                    }
                }
            }
            for (size_t j = starts.size() - 1; j-- > 0;) {  // the bridges back
                std::snprintf(buf, sizeof buf, "%.4f %.4f l\n", starts[j].first, starts[j].second);
                s += buf;
            }
            s += "h\n";
            i += n;
        }
        return std::string("0 g\n") + s + paint + "\n";
    };
    auto gray = [](uint32_t p) { return int((p >> 8) & 255); };
    auto draw = [&](const std::string& content, bool fast, int threads = 2) {
        RenderSetup rs;
        rs.width = 100;
        rs.thinFull = false;
        rs.threads = threads;
        rs.fastPaths = fast ? uint32_t(kFastAll) : 0u;
        return render(onePage(content), rs);
    };

    {  // a grating side by side covers its box
        const std::string c = pathOf(grating(20, 80, 20, 80, 0.1, 1, true), false, "f");
        for (int threads : {1, 3}) {
            const Rendered a = draw(c, true, threads);
            CHECK(a.st.needleFills > 0);
            int worst = 0;
            for (int y = 22; y < 78; ++y)
                for (int x = 22; x < 78; ++x) worst = std::max(worst, gray(a.at(x, y)));
            CHECK(worst <= 2);
            CHECK(gray(a.at(10, 50)) == 255);
            CHECK(gray(a.at(50, 90)) == 255);
        }
    }
    {  // two crossing gratings of half cover three quarters
        std::vector<Tri> t = grating(20, 80, 20, 80, 0.1, 0.5, true);
        const std::vector<Tri> h = grating(20, 80, 20, 80, 0.1, 0.5, false);
        t.insert(t.end(), h.begin(), h.end());
        const std::string c = pathOf(t, false, "f");
        const Rendered a = draw(c, true), b = draw(c, false);
        CHECK(a.st.needleFills > 0);
        double errA = 0, errB = 0;
        int worst = 0, n = 0;
        for (int y = 24; y < 76; ++y)
            for (int x = 24; x < 76; ++x) {
                const int ga = gray(a.at(x, y)), gb = gray(b.at(x, y));
                errA += std::abs(ga - 64);
                errB += std::abs(gb - 64);
                worst = std::max(worst, std::abs(ga - 64));
                ++n;
            }
        errA /= n;
        errB /= n;
        CHECK_MSG(errA <= 3, "mean error " + std::to_string(errA));
        CHECK(worst <= 12);
        CHECK_MSG(errA <= errB + 0.5, "fast " + std::to_string(errA) + " general " + std::to_string(errB));
    }
    {  // near misses draw as the general path does
        const std::vector<Tri> g = grating(20, 80, 20, 80, 0.1, 1, true);
        const std::vector<Tri> few(g.begin(), g.begin() + 900);
        for (const std::string& c : {pathOf(g, true, "f"), pathOf(g, false, "f*"), pathOf(few, false, "f")}) {
            const Rendered a = draw(c, true), b = draw(c, false);
            CHECK(a.st.needleFills == 0);
            CHECK(a.px == b.px);
        }
    }
    {  // a fan folding over itself along its envelope (a caustic), judged against the general path at 8 times
        std::vector<Tri> t;
        const int n = 2000;
        for (int k = 0; k < n; ++k) {
            const double th = 1.5707963 * k / n, c = std::cos(th), s = std::sin(th);
            const double tx = 50 + 20 * c, ty = 50 + 20 * s, dx = -s, dy = c, w = 0.03;
            const double ax = tx - 25 * dx, ay = ty - 25 * dy;
            t.push_back(Tri{{ax - w * dy, ax + w * dy, tx + 25 * dx}, {ay + w * dx, ay - w * dx, ty + 25 * dy}});
        }
        const std::string c = pathOf(t, false, "f");
        const Rendered a = draw(c, true), b = draw(c, false);
        CHECK(a.st.needleFills > 0);
        RenderSetup big;
        big.width = 800;
        big.thinFull = false;
        big.fastPaths = 0;
        const Rendered r = render(onePage(c), big);
        double errA = 0, errB = 0;
        int n2 = 0;
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 100; ++x) {
                double ref = 0;
                for (int j = 0; j < 8; ++j)
                    for (int i = 0; i < 8; ++i) ref += gray(r.at(8 * x + i, 8 * y + j));
                ref /= 64;
                if (ref > 250 && gray(a.at(x, y)) > 250) continue;
                errA += std::abs(gray(a.at(x, y)) - ref);
                errB += std::abs(gray(b.at(x, y)) - ref);
                ++n2;
            }
        errA /= std::max(1, n2);
        errB /= std::max(1, n2);
        CHECK_MSG(errA <= errB + 0.25, "fast " + std::to_string(errA) + " general " + std::to_string(errB));
    }
    {  // a figure with a hole among the needles
        const std::string fig = "30 30 m 50 30 l 50 50 l 30 50 l h 36 36 m 36 44 l 44 44 l 44 36 l h\n";
        std::string c = pathOf(grating(20, 80, 20, 80, 0.1, 0.5, true), false, "");
        c = c.substr(0, c.size() - 1) + fig + "f\n";
        const Rendered a = draw(c, true), b = draw(c, false);
        CHECK(a.st.needleFills > 0);
        CHECK(gray(a.at(32, 100 - 32)) <= 2);           // the figure: covered
        CHECK(std::abs(gray(a.at(40, 60)) - 128) <= 12);  // its hole: the grating's half
        CHECK(std::abs(gray(a.at(60, 40)) - 128) <= 12);  // outside it
        CHECK(std::abs(gray(a.at(40, 60)) - gray(b.at(40, 60))) <= 12);
    }
}

namespace leyenda {
extern int g_parLexMode;
extern int g_parInterpMode;
extern uint32_t g_parInterpOps;
}  // namespace leyenda

TEST_CASE("render: clips above a soft mask pushed by the segments' threads give the page they give without them") {
    // Masks set, replaced and ended under one to three clips, painted with and without a fill, with q ... Q and
    // plain shapes between them, and long paths as clips: segments may start and end anywhere.
    std::string s;
    unsigned seed = 7;
    const auto r = [&seed](unsigned n) { return (seed = seed * 1103515245u + 12345u) / 65536u % n; };
    const auto num = [&](unsigned n) { return std::to_string(r(n)) + " "; };
    const auto fills = [&](unsigned n) {
        std::string f = "0." + num(9) + "0." + num(9) + "0." + num(9) + "rg\n";
        for (unsigned k = r(n); k > 0; --k) f += num(95) + num(95) + "6 6 re f\n";
        // Translucent, filled and stroked at once: its segment is run again by the page's thread.
        if (r(24) == 0) f += "q /T gs 2 w " + num(60) + num(60) + "35 35 re B Q\n";
        return f;
    };
    const auto clip = [&]() -> std::string {
        switch (r(4)) {
            case 0: return num(50) + num(50) + "60 45 re W n\n";
            case 1: return num(50) + num(50) + "45 60 re W* f\n";
            case 2: return num(60) + num(60) + "m 95 " + num(99) + "l " + num(99) + "98 l h W n\n";
            default: {
                std::string p = "0 0 m\n";
                for (int k = 0; k < 40; ++k) p += std::to_string(k * 2) + " " + std::to_string(60 + int(r(40))) + " l\n";
                return p + "100 0 l h W n\n";
            }
        }
    };
    for (int i = 0; i < 150; ++i) {
        s += "q /M gs\n";
        for (unsigned k = 1 + r(3); k > 0; --k) s += clip() + fills(6);
        if (r(2)) s += "q " + clip() + fills(5) + "Q\n";
        if (r(2)) s += clip() + fills(3);  // in the place of the one just ended
        if (r(3) == 0) s += "q /L gs " + clip() + fills(9) + "0 0 100 100 re f Q\n" + fills(4);
        if (r(2)) s += "/L gs " + fills(7) + "0 0 100 100 re f\n";
        s += r(3) ? "/N gs " : "BT /N gs ET ";  // inside a text object no segment can end
        s += fills(8) + "0 0 100 100 re f Q\n" + fills(12);
    }
    const auto mask = [](const char* gray) {
        const std::string g = std::string(gray) + " g 0 0 100 100 re f";
        return "<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] /Group << /S /Transparency /CS /DeviceGray >> /Length " +
               std::to_string(g.size()) + " >>\nstream\n" + g + "\nendstream";
    };
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << /ExtGState << /M << /SMask << /S "
          "/Luminosity /G 5 0 R >> >> /L << /SMask << /S /Luminosity /G 6 0 R >> >> /N << /SMask /None >> /T << /ca 0.6 /CA 0.7 >> "
          ">> >> >>");
    b.add("<< /Length " + std::to_string(s.size()) + " >>\nstream\n" + s + "\nendstream");
    b.add(mask("0.7"));
    b.add(mask("0.4"));
    const std::string pdf = b.build();
    // What the page's list draws, whatever the places its geometry is kept at.
    const auto listOf = [](const Rendered& x) {
        std::string t;
        const DL& d = x.pd.dls[0];
        for (const Cmd& c : d.cmds) {
            t += char(c.op), t += char(c.flags);
            t.append(reinterpret_cast<const char*>(c.bb), sizeof c.bb);
            if (c.op != Op::Path && c.op != Op::ClipPush) continue;
            t.append(reinterpret_cast<const char*>(d.verbs.data()) + c.a, c.b);
            size_t np = 0;
            for (uint32_t k = 0; k < c.b; ++k) {
                const Verb v = Verb(d.verbs[c.a + k]);
                np += v == Verb::Close ? 0 : v == Verb::Cubic ? 3 : 1;
            }
            t.append(reinterpret_cast<const char*>(d.pts.data() + 2 * size_t(c.c)), np * 2 * sizeof(float));
        }
        return t;
    };
    leyenda::g_parLexMode = 1;
    for (const bool live : {false, true}) {
        RenderSetup rs;
        rs.compactLive = rs.compact = live;  // the lists compared below hold their geometry as interpreted
        if (live) rs.compactBatch = 256;
        leyenda::g_parInterpMode = 2;
        const Rendered one = render(pdf, rs);
        CHECK(one.ok);
        leyenda::g_parInterpMode = 1;
        for (const uint32_t ops : {1u, 3u, 11u, 40u, 150u, 600u}) {
            leyenda::g_parInterpOps = ops;
            for (const uint32_t bits : {uint32_t(kFastAll), uint32_t(kFastMaskClips), 0u, uint32_t(kFastAll & ~kFastMaskClips)}) {
                rs.fastPaths = bits;
                const Rendered x = render(pdf, rs);
                const std::string what = std::to_string(ops) + " operators, bits " + std::to_string(bits);
                CHECK_MSG(x.px == one.px, what);
                if (!live) CHECK_MSG(listOf(x) == listOf(one), what);
                CHECK_MSG((x.pd.st.maskClips > 0) == ((bits & kFastMaskClips) != 0), what);
                CHECK_MSG(x.pd.st.clips == one.pd.st.clips, what);
            }
        }
    }
    leyenda::g_parLexMode = leyenda::g_parInterpMode = 0;
    leyenda::g_parInterpOps = 0;
}

TEST_CASE("render: runs of coloured polygons and labels read in one loop give the page they give one by one") {
    // Polygons of 2 to 20 points, some crossing themselves, each with its colour set in one of the ways there are,
    // labels in changing sizes, and now and then what ends a run: clips, strokes, states, operands that do not fit.
    std::string s = "BT /F 5 Tf ET\n";
    unsigned seed = 11;
    const auto r = [&seed](unsigned n) { return (seed = seed * 1103515245u + 12345u) / 65536u % n; };
    const auto num = [&](unsigned n) { return std::to_string(r(n)) + "." + std::to_string(r(10)) + " "; };
    const auto unit = [&] { return "0." + std::to_string(r(10)) + " "; };
    const auto colour = [&]() -> std::string {
        switch (r(12)) {
            case 0: return unit() + "g\n";
            case 1: return unit() + unit() + unit() + unit() + "k\n";
            case 2: return "/DeviceRGB cs " + unit() + unit() + unit() + "sc\n";
            case 3: return "/DeviceGray cs " + unit() + "scn\n";
            case 4: return "/DeviceCMYK cs " + unit() + unit() + unit() + unit() + "scn\n";
            case 5: return "/DeviceRGB cs\n";
            case 6: return "/DeviceRGB cs " + unit() + unit() + "sc\n";  // short of a component
            case 7: return unit() + unit() + "rg\n";                      // short of an operand: skipped
            case 8: return unit() + unit() + unit() + unit() + "rg\n";    // one too many
            case 9: return "";
            default: return unit() + unit() + unit() + "rg\n";
        }
    };
    const auto polygon = [&] {
        std::string p = num(95) + num(95) + "m ";
        for (unsigned k = 1 + r(r(6) ? 7 : 19); k > 0; --k) p += num(95) + num(95) + "l ";
        if (r(9) == 0) p += "h " + num(95) + num(95) + "l ";
        if (r(2)) p += "h ";
        const unsigned k = r(20);
        return p + (k == 0 ? "S" : k == 1 ? "B" : k == 2 ? "n" : k < 7 ? "f*" : k < 9 ? "F" : "f") + "\n";
    };
    const auto label = [&] {
        std::string t = "BT ";
        if (r(3)) t += "/F " + std::to_string(3 + r(9)) + " Tf ";
        t += r(2) ? num(80) + num(90) + "Td " : "1 0 0 1 " + num(80) + num(90) + "Tm ";
        if (r(5) == 0) t += colour();
        return t + (r(2) ? "(Ab-1) Tj" : "[(A) -120 (b)] TJ") + " ET\n";
    };
    for (int i = 0; i < 500; ++i) {
        for (unsigned k = r(7); k > 0; --k) s += colour() + polygon();
        for (unsigned k = r(4); k > 0; --k) s += label();
        switch (r(12)) {
            case 0: s += "q 0.9 0 0 0.8 3 4 cm " + colour() + polygon() + "Q\n"; break;
            case 1: s += "q 5 5 80 80 re W n " + colour() + polygon() + polygon() + "Q\n"; break;
            case 2: s += "q /T gs " + colour() + polygon() + polygon() + "Q\n"; break;
            case 3: s += num(90) + num(90) + "7 6 re f\n" + num(50) + num(50) + "l f\n"; break;
            case 4: s += "5 5 m 40 8 l " + colour() + "20 60 l f\n"; break;  // a colour inside a path
            case 5: s += "BT 10 10 Td (Ab) Tj ET\n" + polygon(); break;     // the size set last
            case 6: {  // a long path whose curves start at the current point, or at the subpath's after h
                s += num(90) + num(90) + "m ";
                for (unsigned k = 5 + r(60); k > 0; --k) {
                    if (r(5) == 0) s += "h ";
                    if (r(4) == 0) s += colour();
                    s += r(3) ? num(95) + num(95) + "l " : num(95) + num(95) + num(95) + num(95) + "v ";
                }
                s += "f\n";
                break;
            }
            default: break;
        }
    }
    const auto listOf = [](const Rendered& x) {
        std::string t;
        const DL& d = x.pd.dls[0];
        const auto put = [&t](const auto& v) { t.append(reinterpret_cast<const char*>(&v), sizeof v); };
        for (const Cmd& c : d.cmds) {
            t += char(c.op), t += char(c.flags);
            put(c.bb);
            if (c.op == Op::Path || c.op == Op::Glyphs) {
                const Paint& p = x.pd.paints[c.paint];
                put(p.fill), put(p.stroke), put(p.width), put(p.miter), put(p.cap), put(p.join), put(p.fillShade), put(p.dash), put(p.pen);
            }
            if (c.op == Op::Glyphs) {
                t.append(reinterpret_cast<const char*>(d.glyphs.data() + c.a), (c.b & 0xffff) * sizeof d.glyphs[0]);
                continue;
            }
            if (c.op != Op::Path && c.op != Op::ClipPush) continue;
            t.append(reinterpret_cast<const char*>(d.verbs.data()) + c.a, c.b);
            size_t np = 0;
            for (uint32_t k = 0; k < c.b; ++k) {
                const Verb v = Verb(d.verbs[c.a + k]);
                np += v == Verb::Close ? 0 : v == Verb::Cubic ? 3 : 1;
            }
            t.append(reinterpret_cast<const char*>(d.pts.data() + 2 * size_t(c.c)), np * 2 * sizeof(float));
        }
        return t;
    };
    leyenda::g_parLexMode = 1;
    for (const bool defaults : {false, true}) {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add(std::string("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << /ExtGState << /T << "
                          "/ca 0.5 >> >> /Font << /F 5 0 R >> ") +
              (defaults ? "/ColorSpace << /DefaultRGB [/CalRGB << /WhitePoint [0.95 1 1.09] /Gamma [1.8 1.8 1.8] >>] >> " : "") + ">> >>");
        b.add("<< /Length " + std::to_string(s.size()) + " >>\nstream\n" + s + "\nendstream");
        b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
        const std::string pdf = b.build();
        for (const bool live : {false, true}) {
            RenderSetup rs;
            rs.compactLive = rs.compact = live;
            if (live) rs.compactBatch = 256;
            leyenda::g_parInterpMode = 2;
            const Rendered one = render(pdf, rs);
            CHECK(one.ok);
            leyenda::g_parInterpMode = 1;
            for (const uint32_t ops : {2u, 7u, 40u, 333u, 5000u}) {
                leyenda::g_parInterpOps = ops;
                for (const uint32_t bits : {uint32_t(kFastAll), uint32_t(kFastScanRuns), 0u, uint32_t(kFastAll & ~kFastScanRuns)}) {
                    rs.fastPaths = bits;
                    const Rendered x = render(pdf, rs);
                    const std::string what = std::to_string(ops) + " operators, bits " + std::to_string(bits) +
                                             (defaults ? ", default spaces" : "") + (live ? ", compact" : "");
                    const bool on = bits & kFastScanRuns;
                    CHECK_MSG(x.px == one.px, what);
                    if (!live) CHECK_MSG(listOf(x) == listOf(one), what);
                    CHECK_MSG((x.pd.st.scanRuns > 0) == on, what);
                    CHECK_MSG(on ? defaults || ops < 40 || x.pd.st.fillRuns > 100 : x.pd.st.fillRuns == 0, what);
                    CHECK_MSG(x.pd.st.ops == one.pd.st.ops && x.pd.st.paths == one.pd.st.paths &&
                                  x.pd.st.segments == one.pd.st.segments && x.pd.problems == one.pd.problems, what);
                }
            }
        }
    }
    leyenda::g_parLexMode = leyenda::g_parInterpMode = 0;
    leyenda::g_parInterpOps = 0;
}
