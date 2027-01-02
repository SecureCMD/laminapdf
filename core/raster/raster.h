// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CPU rasterizer for display lists: band-parallel, signed-area coverage.
#pragma once
#include "fastpath/fast_paths.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "displaylist/display_list.h"

namespace leyenda {

struct Recolor;

struct Viewport {
    int w = 0, h = 0;
    Mat m;  // page space -> device pixels (y down)
};

// Fit the (rotated) page to 'width' pixels; zoom > 1 shows the page centre at zoom x fit.
Viewport fitViewport(const PageDL& pd, int rotate, int width, double zoom);

// Filled glyphs drawn once and reused (GlyphPhase::kQuarter), by every band, thread and call given the same
// cache; any thread.
// Bounded: past its budget a part of it is forgotten and filled again.
class GlyphCache {
public:
    explicit GlyphCache(size_t budgetBytes = size_t(32) << 20);
    ~GlyphCache();
    GlyphCache(const GlyphCache&) = delete;
    GlyphCache& operator=(const GlyphCache&) = delete;
    void clear();
    size_t bytes() const;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Where glyphs are drawn: kExact at their exact position, each drawn anew; kQuarter with their origin rounded
// to a quarter pixel each way (up to 1/8 px off), so that a glyph is drawn at most 16 ways at one size and
// the glyph cache serves nearly all of them.
enum class GlyphPhase : uint8_t { kExact, kQuarter };

struct RasterOptions {
    int threads = 1;
    int bandH = 64;  // rows per band: taller bands repeat less per-path work, shorter ones fit caches better
    int bandPixels = 65536;  // at most this many pixels per band (but at least 8 rows); 0: bandH rows always
    float tolerance = 0.1f;  // curve flattening, device pixels
    // Strokes thinner than 1 device px: true = 1 px fully opaque (default, as mainstream viewers draw them),
    // false = 1 px with width-proportional alpha.
    bool thinFull = true;
    // With thinFull: where many thin strokes pack a region (hatches drawn line by line), they fade towards their
    // own ink instead of merging into a solid area; isolated ones stay 1 px opaque.
    bool thinDensity = false;
    // Lines of width 0 ("the thinnest line the device can draw") in coverage mode: this many device pixels wide,
    // drawn as thinner lines are when under one (0: one device pixel). For bitmaps shown enlarged, such as a
    // viewer's page previews, where one of their pixels stands for several on the screen.
    float hairline = 0.f;
    bool strictJpx = false;  // JPX images ignore their Decode array (ImageEntry::strictJpx)
    uint32_t fastPaths = kFastAll;  // FastPath bits: which fast paths may draw what fits them (0: general path only)
    // Shapes meeting or repeated inside a pixel are combined by where each lies in it, so abutting shapes
    // leave no seam (false: each shape blended on its own by its coverage, a little faster).
    bool sharedEdges = true;
    // Where pieces of one wide stroke (segments, joins, caps) overlap inside a pixel that none of them covers,
    // the pixel gets the exact area of their union instead of the sum of their areas (off: the sum, clamped).
    bool exactOverlaps = false;
    // Groups composited with a nonlinear blend mode over detail finer than a pixel are blended point by point
    // (strict profile, kStrictPointBlend). Off by default: they are blended from each pixel's mean colour, as
    // other readers do.
    bool pointGroups = false;
    // Bytes the textures of a page's point-sampled groups may take (0: the default, 128 MB). When they would take
    // more, the page decides before its bands which of them are made (Band::pointThreshold).
    size_t pointBytes = 0;
    // The most the levels of images reduced straight to the page's pixels (kFastImageBox) may take when made for the
    // whole page; the images past it are reduced again by each band, for its own rows. 0: the default (the same
    // pixels either way).
    size_t imageBoxBytes = 0;
    // Use the SIMD kernels available on this CPU (developer override: false forces the portable scalar
    // reference; the output is identical either way).
    bool simd = true;
    int stride = 0;  // pixels per row of the output (0: the viewport width)
    // With its alpha byte set, the colour (as stored) each band paints its rows with before it draws into them:
    // the backdrop painted by the threads that draw, a band at a time, instead of all of it beforehand. 0: the
    // output's pixels are the backdrop as they are.
    uint32_t background = 0;
    // Checked before each band and each image decode: once set, the call returns early, leaving the output
    // partly drawn, and reports it in RasterStats::cancelled.
    const std::atomic<bool>* cancel = nullptr;
    // Optional content visibility per OCG index - 1 (PageDL::ocgState); null: the default configuration.
    const std::vector<uint8_t>* ocgHidden = nullptr;
    // Paints, shadings and group blend modes recoloured for a look (looks.h); null: the page's own.
    const Recolor* recolor = nullptr;
    GlyphCache* glyphCache = nullptr;  // optional, for GlyphPhase::kQuarter
    GlyphPhase glyphPhase = GlyphPhase::kExact;
};

struct RasterStats {
    uint64_t decDirect = 0, decHit = 0, decMiss = 0;  // compact path points decoded (diagnostic)
    double binMs = 0, rasterMs = 0;
    uint64_t pathsDrawn = 0, edges = 0, clipsMask = 0, clipsRect = 0, clipsReplayed = 0, glyphsDrawn = 0, imagesDrawn = 0;
    uint64_t imagePasses = 0;  // times the samples of an image were decoded to reduce it straight to the page's pixels
    uint64_t glyphHits = 0, glyphMisses = 0;  // glyphs found in / added to the glyph cache
    uint64_t tinyShapes = 0;  // paths drawn by the fast path for clouds of tiny shapes (per band)
    uint64_t denseFills = 0;  // fills whose overlapping pieces were resolved by sampling (per band)
    uint64_t rowsDeferred = 0;  // fast path for clip chains: band rows a fill left pending
    uint64_t coverRows = 0;     // fast path kFastCoverRows: band rows drawn without the edges of the shape covering them
    uint64_t ringRows = 0;  // fast path for chains of star-shaped clips: band rows copied from the settled page
    uint64_t needleFills = 0;  // fills drawn by the fast path for needles (kFastCrossingPath; per band)
    int firstBand = 0;         // the band taken first, from the top: the one with the most to draw
    uint64_t mergedFills = 0;  // fills and clips drawn from their merged edges (kFastRepeatedEdges; per band and pass)
    uint64_t fastPointGroups = 0;  // point-sampled groups (per band) drawn by fast path kFastPointQuadrature
    // RasterOptions::exactOverlaps: pixels given the union of the stroke pieces in them. [0]: one overlapping pair
    // of pieces; then several pairs, by the number of pieces partly covering the pixel: 3, 4, 5, more (the last
    // measured on sample lines, the others exact)
    uint64_t exactCells[5] = {};
    uint64_t exactSkipped = 0;  // strokes (per band) with too many overlaps to resolve: they keep the sum
    uint32_t dropped = 0;  // Dropped bits for limits reached while rasterizing
    uint32_t problems = 0;  // Problem bits for damage found while rasterizing (images that cannot be decoded)
    bool cancelled = false;
};

// Spatial index over the top-level commands of a page, built once per page (the real engine keeps one per
// DL chunk). Lets deep-zoom frames touch only the visible commands, and skip whole clip groups.
struct PageIndex {
    int g = 64;
    double x0 = 0, y0 = 0, cw = 1, ch = 1;
    struct Lists {
        // The commands touching each cell, in order: those of cell k are items[from[k]] .. items[from[k + 1] - 1].
        std::vector<size_t> from;
        std::vector<uint32_t> items;
        std::vector<uint32_t> always;   // commands without a usable bbox
        std::vector<uint32_t> clips;    // ClipPush/ClipPop, in order
        std::vector<uint32_t> popOf;    // for each command: matching ClipPop index if it is a ClipPush
    };
    // The lists, made the first time they are asked for (a frame showing most of the page never does); by any
    // number of threads at once. 'pd' is the page given to buildIndex, unchanged since.
    const Lists& lists(const PageDL& pd) const;

private:
    struct Lazy {
        std::once_flag once;
        Lists l;
    };
    std::unique_ptr<Lazy> lazy_ = std::make_unique<Lazy>();
    void fill(const PageDL& pd, Lists& l) const;
    friend void buildIndex(const PageDL& pd, PageIndex& ix);
};
// Sets the index up for a page; its lists are made when first needed.
void buildIndex(const PageDL& pd, PageIndex& ix);

// pixels: h rows of opt.stride (or w) RGBA8 pixels (R in the low byte), cleared by the caller. The page is
// drawn opaque: alpha is 255 wherever the caller's background was.
void rasterize(const PageDL& pd, const Viewport& vp, uint32_t* pixels, const RasterOptions& opt, RasterStats* st,
               const PageIndex* ix = nullptr);

}  // namespace leyenda
