// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// leyenda-render: renders one page of a PDF to PNG and reports timings.
//
//   leyenda-render file.pdf [--page N] [--width W] [--zoom Z] [--threads N] [--repeat N] [--out page.png]
//                          [--password P] [--fonts DIR] [--thin full|coverage|balanced] [--cmyk reference|naive|PROFILE.icc]
//                          [--no-annotations] [--no-compact] [--no-simd] [--band ROWS] [--overprint] [--strict-jpx] [--no-system-fonts]
//                          [--cpu scalar|neon|sse41|avx2|avx512] [--no-gpu] [--max-pixels N] [--no-fast-paths] [--fast-paths MASK]
//                          [--strict all|none|knockout,defaults,type3,nesting,pointblend] [--compat ignore-defaults,point-blend-mean]
//
// A page whose bitmap would hold more than --max-pixels pixels (default 2^28, 1 GiB of RGBA; 0: no limit) is not
// drawn: the tool says so and exits with status 1.
#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "color/color.h"
#include "content/interpreter.h"
#include "cpu/cpu.h"
#include "gpu/gpu.h"
#include "displaylist/display_list.h"
#include "font/font.h"
#include "image/image.h"
#include "raster/raster.h"
#include "raster/separations.h"
#include "syntax/document.h"

#ifndef LEYENDA_DEFAULT_FONT_DIR
#define LEYENDA_DEFAULT_FONT_DIR "fonts"
#endif

namespace {

using clk = std::chrono::steady_clock;
double msSince(clk::time_point t) { return std::chrono::duration<double, std::milli>(clk::now() - t).count(); }

void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s));
}

void chunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data) {
    put32(out, uint32_t(data.size()));
    const size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    put32(out, uint32_t(crc32(0, out.data() + start, uInt(out.size() - start))));
}

// Pixels are RGBA8 with R in the low byte; written as 8-bit RGB.
bool writePng(const char* path, const uint32_t* px, int w, int h) {
    std::vector<uint8_t> raw;
    raw.reserve((size_t(w) * 3 + 1) * h);
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);
        for (int x = 0; x < w; ++x) {
            const uint32_t p = px[size_t(y) * w + x];
            raw.push_back(uint8_t(p));
            raw.push_back(uint8_t(p >> 8));
            raw.push_back(uint8_t(p >> 16));
        }
    }
    uLongf zn = compressBound(uLong(raw.size()));
    std::vector<uint8_t> z(zn);
    if (compress2(z.data(), &zn, raw.data(), uLong(raw.size()), 6) != Z_OK) return false;
    z.resize(zn);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    std::vector<uint8_t> ihdr;
    put32(ihdr, uint32_t(w));
    put32(ihdr, uint32_t(h));
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    chunk(out, "IHDR", ihdr);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", {});
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
    f.close();
    return bool(f);
}

int usage() {
    fprintf(stderr,
            "usage: leyenda-render file.pdf [--page N] [--width W] [--zoom Z] [--threads N] [--repeat N] [--out page.png]\n"
            "                     [--password P] [--fonts DIR] [--thin full|coverage|balanced] [--cmyk reference|naive|PROFILE.icc]\n"
            "                     [--no-annotations] [--no-compact] [--no-simd] [--band ROWS] [--overprint] [--strict-jpx] [--no-system-fonts]\n"
            "                     [--cpu scalar|neon|sse41|avx2|avx512] [--no-gpu] [--glyphs exact|fast] [--no-glyph-cache] [--cold-glyph-cache]\n"
            "                     [--max-pixels N] [--no-fast-paths] [--fast-paths MASK]\n"
            "                     [--strict all|none|knockout,defaults,type3,nesting,pointblend] [--compat ignore-defaults,point-blend-mean]\n");
    return 2;
}

// --strict: all, none, or a comma-separated list of knockout, defaults, type3, nesting, pointblend.
bool strictBits(const std::string& v, uint32_t& bits) {
    bits = 0;
    if (v == "none") return true;
    if (v == "all") {
        bits = leyenda::kStrictAll;
        return true;
    }
    size_t at = 0;
    while (at <= v.size()) {
        const size_t e = std::min(v.find(',', at), v.size());
        const std::string w = v.substr(at, e - at);
        if (w == "knockout") bits |= leyenda::kStrictTextKnockout;
        else if (w == "defaults") bits |= leyenda::kStrictDefaultColorSpaces;
        else if (w == "type3") bits |= leyenda::kStrictType3RenderModes;
        else if (w == "nesting") bits |= leyenda::kStrictDeepNesting;
        else if (w == "pointblend") bits |= leyenda::kStrictPointBlend;
        else return false;
        at = e + 1;
    }
    return true;
}

}  // namespace

static int run(int argc, char** argv);

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
    } catch (...) {
        std::fprintf(stderr, "error: unexpected failure\n");
    }
    return 1;
}

static int run(int argc, char** argv) {
    using namespace leyenda;
    if (argc < 2) return usage();
    const char* file = argv[1];
    int page = 1, width = 1240, repeat = 1;
    uint64_t maxPixels = uint64_t(1) << 28;
    double zoom = 0;
    const char* out = nullptr;
    std::string password, fontDir = LEYENDA_DEFAULT_FONT_DIR;
    bool compact = true, overprint = false, systemFonts = true, coldGlyphs = false, pointMean = false;
    RasterOptions ropt;
    ropt.threads = 4;
    GlyphCache glyphCache;
    ropt.glyphCache = &glyphCache;
    ColorOptions copt;
    InterpOptions iopt;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--no-annotations") { iopt.annotations = false; continue; }
        if (a == "--no-compact") { compact = false; continue; }
        if (a == "--overprint") { overprint = true; continue; }
        if (a == "--system-fonts" || a == "--no-system-fonts") { systemFonts = a == "--system-fonts"; continue; }
        if (a == "--strict-jpx") { ropt.strictJpx = true; continue; }
        if (a == "--no-fast-paths") { ropt.fastPaths = iopt.fastPaths = 0; continue; }
        if (a == "--no-simd") { ropt.simd = false; continue; }
        if (a == "--exact-overlaps") { ropt.exactOverlaps = true; continue; }
        if (a == "--no-glyph-cache") { ropt.glyphCache = nullptr; continue; }
        if (a == "--cold-glyph-cache") { coldGlyphs = true; continue; }
        if (a == "--glyphs" && i + 1 < argc) {
            const std::string v = argv[++i];
            if (v == "fast") ropt.glyphPhase = GlyphPhase::kQuarter;
            else if (v != "exact") return usage();
            continue;
        }
        if (a == "--no-gpu") {
            leyenda::gpu::setEnabled(false);
            continue;
        }
        if (a == "--cpu" && i + 1 < argc) {  // the highest kernel level to use
            const std::string l = argv[++i];
            leyenda::cpu::setLimit(l == "scalar" ? leyenda::cpu::kScalar : l == "neon" ? leyenda::cpu::kNeon
                                  : l == "sse41" ? leyenda::cpu::kSse41 : l == "avx2" ? leyenda::cpu::kAvx2 : leyenda::cpu::kTop);
            continue;
        }
        if (i + 1 >= argc) return usage();
        const char* v = argv[++i];
        if (a == "--page") page = atoi(v);
        else if (a == "--width") width = std::clamp(atoi(v), 1, 32768);
        else if (a == "--zoom") zoom = atof(v);
        else if (a == "--threads") ropt.threads = std::clamp(atoi(v), 1, 256);
        else if (a == "--band") ropt.bandH = std::clamp(atoi(v), 4, 4096), ropt.bandPixels = 0;
        else if (a == "--repeat") repeat = std::clamp(atoi(v), 1, 1000);
        else if (a == "--max-pixels") maxPixels = strtoull(v, nullptr, 10);
        else if (a == "--fast-paths") ropt.fastPaths = iopt.fastPaths = uint32_t(strtoul(v, nullptr, 0));
        else if (a == "--compat") {
            iopt.defaultColorSpaces = true;
            pointMean = false;
            const std::string list = v;
            size_t at = 0;
            while (at <= list.size()) {
                const size_t e = std::min(list.find(',', at), list.size());
                const std::string w = list.substr(at, e - at);
                if (w == "ignore-defaults") iopt.defaultColorSpaces = false;
                else if (w == "point-blend-mean") pointMean = true;
                else if (w != "none") return usage();
                at = e + 1;
            }
        } else if (a == "--strict") {
            if (!strictBits(v, iopt.strict)) return usage();
        }
        else if (a == "--out") out = v;
        else if (a == "--password") password = v;
        else if (a == "--fonts") fontDir = v;
        else if (a == "--thin") ropt.thinFull = std::string(v) != "coverage", ropt.thinDensity = std::string(v) == "balanced";
        else if (a == "--cmyk") {
            const std::string c = v;
            if (c == "naive") copt.cmyk = ColorOptions::Cmyk::Naive;
            else if (c != "reference") {
                std::ifstream in(c, std::ios::binary);
                if (!in) { fprintf(stderr, "cannot read %s\n", v); return 1; }
                copt.cmykProfile.assign(std::istreambuf_iterator<char>(in), {});
                copt.cmyk = ColorOptions::Cmyk::Profile;
            }
        } else return usage();
    }
    ropt.pointGroups = (iopt.strict & leyenda::kStrictPointBlend) != 0 || !pointMean;

    std::string err;
    auto t0 = clk::now();
    std::unique_ptr<Document> doc = Document::openFile(file, err, password);
    if (!doc) { fprintf(stderr, "open failed: %s\n", err.c_str()); return 1; }
    if (doc->pageCount() == 0) { fprintf(stderr, "document has no pages\n"); return 1; }
    const double openMs = msSince(t0);
    if (page < 1 || size_t(page) > doc->pageCount()) {
        fprintf(stderr, "page %d out of range (document has %zu pages)\n", page, doc->pageCount());
        return 1;
    }
    const Page pg = doc->page(size_t(page - 1));

    FontStore fonts(fontDir);
    if (systemFonts) fonts.setSystemFonts(platformFontSource());
    ColorStore color(*doc, copt);
    ImageStore images;
    images.color = &color;
    iopt.fonts = &fonts;
    iopt.images = &images;
    iopt.color = &color;
    iopt.compact = compact;  // compacted while interpreting (the compact column is then ~0)

    auto t1 = clk::now();
    PageDL pd;
    interpretPage(*doc, pg, pd, iopt);
    const double interpMs = msSince(t1);
    auto t2 = clk::now();
    std::pair<size_t, size_t> dlBytes{pd.bytes(), pd.bytes()};
    if (compact) dlBytes = compactDL(pd);
    const double compactMs = msSince(t2);

    const Viewport vp = fitViewport(pd, pg.rotate, width, zoom);
    if (maxPixels && uint64_t(vp.w) * uint64_t(vp.h) > maxPixels) {
        std::fprintf(stderr, "error: page %d is %d x %d px at this size, over the limit of %llu px (--max-pixels)\n",
                     page, vp.w, vp.h, (unsigned long long)maxPixels);
        return 1;
    }
    PageIndex index;
    auto ti = clk::now();
    buildIndex(pd, index);
    const double indexMs = msSince(ti);
    std::vector<uint32_t> px(size_t(vp.w) * vp.h);
    std::vector<double> runs, bins;
    RasterStats st;
    Separations seps;
    const bool simulate = (overprint && pd.overprint) || (pd.cmykBlend && !pd.rgbBlend);
    if (simulate) {
        auto ts = clk::now();
        InterpOptions so = iopt;
        so.compact = true;
        so.overprint = overprint && pd.overprint;
        buildSeparations(*doc, pg, pd, so, seps);
        printf("separations: %zu planes (%zu spots)  interpret %.1f ms\n", seps.planes.size(), pd.spots.size(), msSince(ts));
    }
    for (int r = 0; r < repeat; ++r) {
        if (coldGlyphs) glyphCache.clear();
        auto ts = clk::now();
        // White paper: painted by the bands as they draw (under separations, the colour under their inks), and
        // timed with them.
        RasterOptions ro = ropt;
        ro.background = 0xffffffffu;
        if (simulate) drawSeparations(seps, seps.toRGB ? *seps.toRGB : color.deviceCmyk(), vp, px.data(), ro, &st);
        else rasterize(pd, vp, px.data(), ro, &st, &index);
        runs.push_back(msSince(ts));
        bins.push_back(st.binMs);
    }
    std::sort(runs.begin(), runs.end());
    std::sort(bins.begin(), bins.end());

    printf("page %d/%zu  %dx%d px  open %.1f ms  interpret %.1f ms  compact %.1f ms  index %.1f ms  raster min %.2f "
           "median %.2f ms (binning %.2f)\n",
           page, doc->pageCount(), vp.w, vp.h, openMs, interpMs, compactMs, indexMs, runs.front(), runs[runs.size() / 2],
           bins[bins.size() / 2]);
    printf("display list %.2f MB -> %.2f MB  paths %llu  glyphs %llu  images %llu  (%.1f MB decoded)\n",
           dlBytes.first / 1048576.0, dlBytes.second / 1048576.0, (unsigned long long)st.pathsDrawn,
           (unsigned long long)st.glyphsDrawn, (unsigned long long)st.imagesDrawn, images.bytes() / 1048576.0);
    if (st.tinyShapes) printf("tiny shapes: %llu drawn at once\n", (unsigned long long)st.tinyShapes);
    printf("glyph cache: %llu found, %llu added\n", (unsigned long long)st.glyphHits,
           (unsigned long long)st.glyphMisses);
    if (ropt.exactOverlaps)
        printf("exact overlap cells: %llu with one pair; several pairs: %llu with 3 pieces, %llu with 4, %llu with 5, %llu with more\n",
               (unsigned long long)st.exactCells[0], (unsigned long long)st.exactCells[1], (unsigned long long)st.exactCells[2],
               (unsigned long long)st.exactCells[3], (unsigned long long)st.exactCells[4]);
    if (ropt.exactOverlaps) printf("exact overlaps: %llu strokes kept the sum\n", (unsigned long long)st.exactSkipped);
    if (const uint32_t dropped = pd.dropped | st.dropped)
        fprintf(stderr, "warning: content left out at engine limits: %s\n", droppedNames(dropped).c_str());
    if (out && !writePng(out, px.data(), vp.w, vp.h)) { fprintf(stderr, "cannot write %s\n", out); return 1; }
    return 0;
}
