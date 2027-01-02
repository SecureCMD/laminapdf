// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CPU rasterizer.
//
// Design:
//  * The viewport is split into horizontal bands; bands are rasterized in parallel, each one walking the
//    commands that touch it in painter's order (commands are binned per band beforehand).
//  * Coverage by signed-area accumulation (the technique popularised by font-rs): every edge adds its
//    signed area contribution into a dense float buffer of the band; a prefix sum along each row yields
//    the winding/coverage. A bitmap of touched 16-px blocks per row lets the sweep skip untouched runs
//    and fill interior runs as constant spans, so large thin outlines cost what they touch.
//  * Rectangular clips become a scissor; other clips rasterize into an 8-bit mask for the band.
//  * Strokes become one quad per segment (plus bevel joins for wide strokes), unioned with nonzero.
//    Zero-width strokes are 1 px; thinner positive widths are 1 px with proportionally reduced alpha.
#if defined(_MSC_VER) && !defined(__clang__)
#include <array>
#include <intrin.h>
#endif
#include "raster/raster.h"
#include "fastpath/fast_clip_chain.h"
#include "fastpath/fast_clip_rings.h"
#include "fastpath/fast_dot_cloud.h"
#include "fastpath/fast_edges.h"
#include "fastpath/fast_mark_union.h"
#include "fastpath/fast_needles.h"
#include "fastpath/fast_paths.h"
#include "fastpath/fast_point_quadrature.h"
#include "fastpath/stroke_lattice.h"
#include "fastpath/strip_runs.h"
#include "cpu/big_stack.h"
#include "cpu/per_thread.h"
#include "cpu/thread_limit.h"
#include "cpu/whole.h"
#include "gpu/gpu.h"
#include "raster/looks.h"
#include "raster/rkernels.h"

#include "font/font.h"
#include "image/image.h"

#include <algorithm>
#include <type_traits>
#include <bit>
#include <climits>
#include <limits>
#include <map>
#include <set>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>
#include <mutex>
#include <functional>
#include <deque>
#include <exception>
#include <condition_variable>
#include <tuple>
#include <future>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(_MSC_VER)
#define LEYENDA_NOINLINE __declspec(noinline)
#define LEYENDA_ALWAYS_INLINE __forceinline
#else
#define LEYENDA_NOINLINE __attribute__((noinline))
#define LEYENDA_ALWAYS_INLINE inline __attribute__((always_inline))
#endif

namespace leyenda {

namespace {

// Device-space float to int, saturating: coordinates of hostile content can be huge.
inline int ifloor(double v) { return floorIntSat(v); }
inline int iceil(double v) { return ceilIntSat(v); }

struct Pt {
    float x, y;
};

inline Pt xf(const Mat& m, float x, float y) {
    return {float(m.a * x + m.c * y + m.e), float(m.b * x + m.d * y + m.f)};
}

struct DevBox {
    float x0, y0, x1, y1;
};

DevBox xfBox(const Mat& m, const float* b) {
    Pt p[4] = {xf(m, b[0], b[1]), xf(m, b[2], b[1]), xf(m, b[0], b[3]), xf(m, b[2], b[3])};
    DevBox r{p[0].x, p[0].y, p[0].x, p[0].y};
    for (int i = 1; i < 4; ++i) {
        r.x0 = std::min(r.x0, p[i].x); r.y0 = std::min(r.y0, p[i].y);
        r.x1 = std::max(r.x1, p[i].x); r.y1 = std::max(r.y1, p[i].y);
    }
    return r;
}

inline bool validBox(const float* b) { return b[0] <= b[2] && b[1] <= b[3]; }
// Forms drawn inside forms: as deep as the interpreter nests them (its stack guard cuts runaway nesting first).
constexpr int kRasterListDepth = 64;

// Tile range [tx0, tx1] x [ty0, ty1] of image 'ie' at 'denom' covering device rect r, for unit->device IM.
// Samples per device pixel along an image's columns and its rows, each extent at least a pixel (one sample is all
// a narrower one takes, whether or not it is widened): what ImageEntry::level reduces each way to.
void axisNeeds(const Mat& IM, const ImageEntry& ie, float& needU, float& needV) {
    needU = float(std::max(std::hypot(IM.a, IM.b), 1.0) / std::max(1, ie.w));
    needV = float(std::max(std::hypot(IM.c, IM.d), 1.0) / std::max(1, ie.h));
}

bool visibleTiles(const ImageEntry& ie, int denom, const Mat& IM, const float r[4], int out[4]) {
    double det = IM.a * IM.d - IM.b * IM.c;
    if (std::fabs(det) < 1e-12) return false;
    Mat inv{IM.d / det, -IM.b / det, -IM.c / det, IM.a / det, (IM.c * IM.f - IM.d * IM.e) / det, (IM.b * IM.e - IM.a * IM.f) / det};
    DevBox u = xfBox(inv, r);  // device rect in unit space
    float u0 = std::clamp(u.x0, 0.f, 1.f), u1 = std::clamp(u.x1, 0.f, 1.f);
    float v0 = std::clamp(u.y0, 0.f, 1.f), v1 = std::clamp(u.y1, 0.f, 1.f);
    if (u0 >= u1 || v0 >= v1) return false;
    int sw = ie.scaledW(denom), sh = ie.scaledH(denom), T = ImageEntry::kTile;
    out[0] = std::clamp(int(u0 * sw - 1) / T, 0, (sw - 1) / T);
    out[2] = std::clamp(int(u1 * sw + 1) / T, 0, (sw - 1) / T);
    out[1] = std::clamp(int((1 - v1) * sh - 1) / T, 0, (sh - 1) / T);  // sample rows grow downwards
    out[3] = std::clamp(int((1 - v0) * sh + 1) / T, 0, (sh - 1) / T);
    return true;
}

#include "raster/rkernels_scalar.inc"

// 255 * 65536 / a, rounded, for a = 1 .. 255 (0 at 0): x * 255 / a as (x * kRecip255[a] + 32768) >> 16.
constexpr auto kRecip255 = [] {
    std::array<uint32_t, 256> r{};
    for (uint32_t a = 1; a < 256; ++a) r[a] = (255u * 65536u + a / 2) / a;
    return r;
}();



// ---- blend modes (PDF 11.3.5) ------------------------------------------------------------------
inline float blendSep(int mode, float cb, float cs) {
    switch (mode) {
        case kBlendMultiply: return cb * cs;
        case kBlendScreen: return cb + cs - cb * cs;
        case kBlendOverlay: return cb <= 0.5f ? 2 * cb * cs : 1 - 2 * (1 - cb) * (1 - cs);  // HardLight(cs, cb)
        case kBlendDarken: return std::min(cb, cs);
        case kBlendLighten: return std::max(cb, cs);
        case kBlendColorDodge: return cb <= 0 ? 0.f : cs >= 1 ? 1.f : std::min(1.f, cb / (1 - cs));
        case kBlendColorBurn: return cb >= 1 ? 1.f : cs <= 0 ? 0.f : 1 - std::min(1.f, (1 - cb) / cs);
        case kBlendHardLight: return cs <= 0.5f ? 2 * cb * cs : 1 - 2 * (1 - cb) * (1 - cs);
        case kBlendSoftLight: {
            if (cs <= 0.5f) return cb - (1 - 2 * cs) * cb * (1 - cb);
            float d = cb <= 0.25f ? ((16 * cb - 12) * cb + 4) * cb : std::sqrt(cb);
            return cb + (2 * cs - 1) * (d - cb);
        }
        case kBlendDifference: return std::fabs(cb - cs);
        case kBlendExclusion: return cb + cs - 2 * cb * cs;
        default: return cs;
    }
}

inline float lumOf(const float* c) { return 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2]; }
inline void clipColor(float* c) {
    float l = lumOf(c), n = std::min({c[0], c[1], c[2]}), x = std::max({c[0], c[1], c[2]});
    for (int i = 0; i < 3; ++i) {
        if (n < 0 && l - n > 1e-6f) c[i] = l + (c[i] - l) * l / (l - n);
        if (x > 1 && x - l > 1e-6f) c[i] = l + (c[i] - l) * (1 - l) / (x - l);
    }
}
inline void setLum(float* c, float l) {
    float d = l - lumOf(c);
    for (int i = 0; i < 3; ++i) c[i] += d;
    clipColor(c);
}
inline float satOf(const float* c) { return std::max({c[0], c[1], c[2]}) - std::min({c[0], c[1], c[2]}); }
inline void setSat(float* c, float s) {
    int mx = 0, mn = 0;
    for (int i = 1; i < 3; ++i) { if (c[i] > c[mx]) mx = i; if (c[i] < c[mn]) mn = i; }
    if (mx == mn) { c[0] = c[1] = c[2] = 0; return; }
    int md = 3 - mx - mn;
    c[md] = (c[md] - c[mn]) * s / (c[mx] - c[mn]);
    c[mx] = s;
    c[mn] = 0;
}

// A separable blend mode (kMode below kBlendHue) as blendMode does it, the mode a constant: the same arithmetic,
// without choosing the mode for each channel.
template <int kMode>
inline void blendModeSep(uint32_t& d, uint32_t c, float a) {
    if (a <= 0) return;
    float da = (d >> 24) / 255.f;
    float cb[3], cs[3], r[3];
    for (int i = 0; i < 3; ++i) {
        cb[i] = da > 0 ? std::min(1.f, ((d >> (8 * i)) & 0xff) / (255.f * da)) : 0.f;
        cs[i] = ((c >> (8 * i)) & 0xff) / 255.f;
    }
    for (int i = 0; i < 3; ++i) r[i] = blendSep(kMode, cb[i], cs[i]);
    a = std::min(a, 1.f);
    uint32_t out = 0;
    for (int i = 0; i < 3; ++i) {
        float cr = (1 - da) * cs[i] + da * r[i];
        float v = ((d >> (8 * i)) & 0xff) * (1 - a) + 255.f * cr * a;
        out |= uint32_t(std::clamp(v + 0.5f, 0.f, 255.f)) << (8 * i);
    }
    float al = (d >> 24) * (1 - a) + 255.f * a;
    d = out | uint32_t(std::clamp(al + 0.5f, 0.f, 255.f)) << 24;
}

// Composites straight colour c with alpha a onto premultiplied d using blend mode 'mode'.
inline void blendMode(uint32_t& d, uint32_t c, float a, int mode) {
    // Nothing below (d clear): with a backdrop alpha of 0 every mode gives the source colour, cr = cs (11.3.6),
    // so only that is worked out, with the same arithmetic as below.
    if (d == 0) {
        if (a <= 0) return;
        a = std::min(a, 1.f);
        uint32_t out = 0;
        for (int i = 0; i < 3; ++i) {
            const float cs = ((c >> (8 * i)) & 0xff) / 255.f;
            const float v = 255.f * cs * a;
            out |= uint32_t(std::clamp(v + 0.5f, 0.f, 255.f)) << (8 * i);
        }
        const float al = 255.f * a;
        d = out | uint32_t(std::clamp(al + 0.5f, 0.f, 255.f)) << 24;
        return;
    }
    switch (mode) {
        case kBlendMultiply: return blendModeSep<kBlendMultiply>(d, c, a);
        case kBlendScreen: return blendModeSep<kBlendScreen>(d, c, a);
        case kBlendOverlay: return blendModeSep<kBlendOverlay>(d, c, a);
        case kBlendDarken: return blendModeSep<kBlendDarken>(d, c, a);
        case kBlendLighten: return blendModeSep<kBlendLighten>(d, c, a);
        case kBlendColorDodge: return blendModeSep<kBlendColorDodge>(d, c, a);
        case kBlendColorBurn: return blendModeSep<kBlendColorBurn>(d, c, a);
        case kBlendHardLight: return blendModeSep<kBlendHardLight>(d, c, a);
        case kBlendSoftLight: return blendModeSep<kBlendSoftLight>(d, c, a);
        case kBlendDifference: return blendModeSep<kBlendDifference>(d, c, a);
        case kBlendExclusion: return blendModeSep<kBlendExclusion>(d, c, a);
        default: break;
    }
    if (a <= 0) return;
    float da = (d >> 24) / 255.f;
    float cb[3], cs[3], r[3];
    for (int i = 0; i < 3; ++i) {
        cb[i] = da > 0 ? std::min(1.f, ((d >> (8 * i)) & 0xff) / (255.f * da)) : 0.f;
        cs[i] = ((c >> (8 * i)) & 0xff) / 255.f;
    }
    if (mode < kBlendHue) {
        for (int i = 0; i < 3; ++i) r[i] = blendSep(mode, cb[i], cs[i]);
    } else {
        float t[3];
        switch (mode) {
            case kBlendHue: std::copy(cs, cs + 3, t); setSat(t, satOf(cb)); setLum(t, lumOf(cb)); break;
            case kBlendSaturation: std::copy(cb, cb + 3, t); setSat(t, satOf(cs)); setLum(t, lumOf(cb)); break;
            case kBlendColor: std::copy(cs, cs + 3, t); setLum(t, lumOf(cb)); break;
            default: std::copy(cb, cb + 3, t); setLum(t, lumOf(cs)); break;  // Luminosity
        }
        std::copy(t, t + 3, r);
    }
    a = std::min(a, 1.f);
    uint32_t out = 0;
    for (int i = 0; i < 3; ++i) {
        float cr = (1 - da) * cs[i] + da * r[i];
        float v = ((d >> (8 * i)) & 0xff) * (1 - a) + 255.f * cr * a;
        out |= uint32_t(std::clamp(v + 0.5f, 0.f, 255.f)) << (8 * i);
    }
    float al = (d >> 24) * (1 - a) + 255.f * a;
    d = out | uint32_t(std::clamp(al + 0.5f, 0.f, 255.f)) << 24;
}

struct Clip {
    int x0, y0, x1, y1;   // scissor, device pixels (y absolute)
    int mask = -1;        // index into the band's mask pool (-1: pure rectangle, no mask)
    int soft = -1;        // soft mask: index into PageDL::softMasks
    int chain = 0;        // first clip of the run removed together with this one
    int from = -1;        // the mask this one's was made from
    // Lazy mask: rasterized only when something is actually drawn under it.
    bool pending = false;
    const DL* d = nullptr;
    const Cmd* c = nullptr;
    Mat M{};
    // The clip's box in device pixels from the boxes of the clip commands alone, whatever the band (for
    // Band::pointWork, whose estimate must not depend on the band).
    float pb[4] = {-1e30f, -1e30f, 1e30f, 1e30f};
};


struct StrokeStyle {
    uint8_t cap = 0, join = 2;  // PDF cap (0 butt, 1 round, 2 square) / join (0 miter, 1 round, 2 bevel)
    float miter = 10;
    // How far the outline of a stroke of half width hw reaches from its centre line (joins, caps), plus a margin.
    float reach(float hw) const { return hw * std::max(1.4143f, join == 0 ? std::max(1.f, miter) : 1.f) + 2; }
};

// The current position in the machine stack (not a local's address, which a sanitizer may keep elsewhere).
#if defined(_MSC_VER) && !defined(__clang__)
inline const char* stackHere() { return static_cast<const char*>(_AddressOfReturnAddress()); }
#else
inline const char* stackHere() { return static_cast<const char*>(__builtin_frame_address(0)); }
#endif

// Accumulator buffers kept per thread between frames: allocating and faulting in fresh ones for every band
// worker of every frame costs more than drawing a small page.

// A type 1 shading's colours over device pixels x0..x1-1, y0..y1-1, for one shading-to-device matrix, made
// on the GPU block by block (kRows page rows) while the bands run. A band reaching a row uses it when its
// block is done, and otherwise computes the row itself (taking the block from the GPU when still free).
struct ShadePlane {
    enum : uint8_t { kFree, kGpu, kDone, kCpu };
    static constexpr int kRows = 8;
    uint16_t ref = 0;
    Mat dev;
    Mat page;            // page -> device, for the bands' ShadeSampler::ratio
    double box[4] = {0, 0, 1, 1};
    int W = 1;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    std::vector<uint32_t> px;
    std::unique_ptr<std::atomic<uint8_t>[]> block;  // state of block y / kRows - y0 / kRows
    std::atomic<uint8_t>& at(int y) const { return block[size_t(y / kRows - y0 / kRows)]; }
    // Whether row y (within the plane) is done; its block is taken for the CPU when still free.
    bool take(int y) const {
        std::atomic<uint8_t>& b = at(y);
        uint8_t s = b.load(std::memory_order_acquire);
        if (s == kFree) b.compare_exchange_strong(s, kCpu, std::memory_order_acq_rel);
        return s == kDone;
    }
};

}  // namespace

// A filled glyph's signed areas around its whole-pixel origin (Band::localGlyph), being made.
struct GlyphMask {
    int c0 = 0, r0 = 0, w = 0, h = 0;  // the areas of columns c0 .. c0 + w - 1 and rows r0 .. r0 + h - 1
    std::vector<float> a;              // h rows of w
    std::vector<int> lohi;             // per row: the first and last columns written, from c0 (lo > hi: none)
};
// A mask to add: one made, or one in the glyph cache (header c0 r0 w h, then lohi, then a, packed).
struct MaskView {
    int c0, r0, w, h;
    const int* lohi;
    const float* a;
    static MaskView of(const GlyphMask& m) { return {m.c0, m.r0, m.w, m.h, m.lohi.data(), m.a.data()}; }
    static MaskView of(const int32_t* p) {
        return {p[0], p[1], p[2], p[3], p + 4, reinterpret_cast<const float*>(p + 4 + 2 * p[3])};
    }
    static size_t words(const GlyphMask& m) { return 4 + 2 * size_t(m.h) + size_t(m.w) * size_t(m.h); }
};

// What gives a glyph's mask: the font program, the glyph, its 2x2 matrix, its origin's phase and the
// flattening tolerance (bit patterns, so that a hit is exact).
struct GlyphKey {
    uint64_t font, m[4];  // m: the matrix's doubles, every bit
    uint32_t px, py, tol, glyph;
    bool operator==(const GlyphKey& o) const {
        return font == o.font && glyph == o.glyph && px == o.px && py == o.py && tol == o.tol && m[0] == o.m[0] &&
               m[1] == o.m[1] && m[2] == o.m[2] && m[3] == o.m[3];
    }
};
struct GlyphKeyHash {
    size_t operator()(const GlyphKey& k) const {
        uint64_t h = k.font * 0x9e3779b97f4a7c15ull;
        for (uint64_t v : {k.m[0], k.m[1], k.m[2], k.m[3], uint64_t(k.px), uint64_t(k.py), uint64_t(k.tol), uint64_t(k.glyph)})
            h = (h ^ v) * 0x100000001b3ull, h ^= h >> 29;
        return size_t(h);
    }
};

// Masks live packed in large blocks per shard, never moved; a shard past its share of the budget forgets its
// masks, and their blocks are freed once no call that may still read them runs (users).
struct GlyphCache::Impl {
    static constexpr size_t kShards = 16, kBlockWords = 64 * 1024;
    struct Shard {
        std::mutex mu;
        std::unordered_map<GlyphKey, const int32_t*, GlyphKeyHash> map;
        std::vector<std::unique_ptr<int32_t[]>> blocks;
        size_t used = kBlockWords, bytes = 0;  // words used in the last block
    };
    Shard shards[kShards];
    size_t budget;  // per shard
    std::mutex usersMu;
    int users = 0;
    std::vector<std::unique_ptr<int32_t[]>> retired;
    explicit Impl(size_t b) : budget(std::max<size_t>(b / kShards, kBlockWords * 8)) {}
    Shard& of(const GlyphKey& k) { return shards[(GlyphKeyHash{}(k) >> 20) % kShards]; }
    void enter() {
        std::lock_guard<std::mutex> lk(usersMu);
        ++users;
    }
    void leave() {
        std::vector<std::unique_ptr<int32_t[]>> drop;
        {
            std::lock_guard<std::mutex> lk(usersMu);
            if (--users == 0) drop.swap(retired);
        }
    }
    const int32_t* find(const GlyphKey& k) {
        Shard& s = of(k);
        std::lock_guard<std::mutex> lk(s.mu);
        auto it = s.map.find(k);
        return it == s.map.end() ? nullptr : it->second;
    }
    // The packed copy of m (nullptr when too large to keep).
    const int32_t* add(const GlyphKey& k, const GlyphMask& m) {
        const size_t n = MaskView::words(m);
        if (n > kBlockWords) return nullptr;
        Shard& s = of(k);
        std::lock_guard<std::mutex> lk(s.mu);
        if (auto it = s.map.find(k); it != s.map.end()) return it->second;  // another band made it meanwhile
        if (s.used + n > kBlockWords) {
            if (s.bytes + kBlockWords * 4 > budget) forget(s);
            s.blocks.push_back(std::make_unique<int32_t[]>(kBlockWords));
            s.used = 0;
            s.bytes += kBlockWords * 4;
        }
        int32_t* p = s.blocks.back().get() + s.used;
        s.used += n;
        p[0] = m.c0, p[1] = m.r0, p[2] = m.w, p[3] = m.h;
        memcpy(p + 4, m.lohi.data(), size_t(2 * m.h) * 4);
        memcpy(p + 4 + 2 * m.h, m.a.data(), m.a.size() * 4);
        s.map.emplace(k, p);
        return p;
    }
    void forget(Shard& s) {  // s.mu held
        s.map.clear();
        std::lock_guard<std::mutex> lk(usersMu);
        for (auto& b : s.blocks)
            if (users > 0) retired.push_back(std::move(b));
        s.blocks.clear();
        s.used = kBlockWords;
        s.bytes = 0;
    }
};
GlyphCache::GlyphCache(size_t budgetBytes) : impl_(std::make_unique<Impl>(budgetBytes)) {}
GlyphCache::~GlyphCache() = default;
void GlyphCache::clear() {
    for (auto& s : impl_->shards) {
        std::lock_guard<std::mutex> lk(s.mu);
        impl_->forget(s);
    }
}
size_t GlyphCache::bytes() const {
    size_t n = 0;
    for (auto& s : impl_->shards) {
        std::lock_guard<std::mutex> lk(s.mu);
        n += s.bytes;
    }
    return n;
}

namespace {

struct BandScratch {
    std::vector<std::vector<float>> acc;
    std::vector<std::vector<uint64_t>> bits;
    static BandScratch& mine() {
        return perThread<BandScratch>([] {});
    }
    static constexpr size_t kKeep = 2, kMaxBytes = size_t(16) << 20;
};

// The density of a page's thin strokes per cell (Band::markThinDensity), worked out once for all its bands.
struct ThinDenShare {
    static constexpr int kCell = 16;
    std::vector<float> den;
    int cols = 0, rows = 0;
};

// Needles of crossing-path fills (fast path kFastCrossingPath), cut once for all the bands of a page.
struct NeedleShare {
    static constexpr size_t kMax = 4;
    struct Entry {
        const DL* d;
        const Cmd* c;
        Mat m;
        std::shared_ptr<const NeedleSet> s;  // null: the path does not fit
    };
    std::mutex mu;
    std::vector<Entry> entries;
};

// Edges of paths that go over the same few (fast path kFastRepeatedEdges), merged once for all the bands of a page.
struct EdgeShare {
    static constexpr size_t kMax = 4;
    struct Entry {
        const DL* d;
        const Cmd* c;
        std::shared_ptr<const std::vector<MergedEdge>> e;  // null: the path does not fit
    };
    std::mutex mu;
    std::vector<Entry> entries;
};

// Fast path kFastImageBox: for an image drawn upright with unit square -> device IM on a page of pw x ph pixels,
// at least kImageBoxMin times smaller than its w x h samples each way, the device pixels it touches and where each
// falls in its samples. False when the path does not apply.
constexpr double kImageBoxMin = 8;
inline bool imageBoxGrid(const Mat& IM, int w, int h, int pw, int ph, BoxGrid& g) {
    if (IM.b != 0 || IM.c != 0 || !(std::fabs(IM.a) >= 1 && std::fabs(IM.d) >= 1)) return false;
    if (!(w / std::fabs(IM.a) >= kImageBoxMin && h / std::fabs(IM.d) >= kImageBoxMin)) return false;
    const double xa = std::min(IM.e, IM.e + IM.a), xb = std::max(IM.e, IM.e + IM.a);
    const double ya = std::min(IM.f, IM.f + IM.d), yb = std::max(IM.f, IM.f + IM.d);
    if (!(std::isfinite(xa + xb + ya + yb) && xb - xa < 1e7 && yb - ya < 1e7)) return false;
    const int x0 = std::max(0, int(std::floor(xa))), x1 = std::min(pw, int(std::ceil(xb)));
    const int y0 = std::max(0, int(std::floor(ya))), y1 = std::min(ph, int(std::ceil(yb)));
    if (x0 >= x1 || y0 >= y1) return false;
    g.x0 = x0, g.y0 = y0, g.nx = x1 - x0, g.ny = y1 - y0;
    // u = (X - e) / a in the unit square, w of them across; v = (Y - f) / d, rows from v = 1 down
    g.ua = w / IM.a, g.ue = -IM.e * w / IM.a;
    g.va = -h / IM.d, g.ve = h + IM.f * h / IM.d;
    return true;
}

// The images a page draws that way and every grid it draws each on, listed before its bands: the samples of an image
// are decoded once for all its grids, however many times it is drawn.
struct BoxPlan {
    struct Image {
        std::vector<BoxGrid> grids;  // in the order they are first drawn
        std::unordered_map<BoxGrid, size_t, BoxGridHash> at;
        bool page = false;  // the page draws it itself, not only the lists on it
        bool whole = true;  // all its levels fit in the page's budget: made together, by the first that needs one
        std::once_flag once;
        std::vector<std::shared_ptr<const ImageLevel>> levels;
    };
    static constexpr size_t kPageBytes = size_t(64) << 20;
    static constexpr size_t kRowBytes = size_t(2) << 20;
    size_t bandBytes = 0;  // the levels a band makes at a time of the other images
    size_t pageRows = kRowBytes;  // the sums of rows a pass for the page holds
    size_t bandRows = 0;   // and the sums of rows it holds meanwhile
    static size_t cost(const BoxGrid& g) {  // a level's pixels, and what it takes to make them
        return size_t(g.nx) * size_t(g.ny) * 4 + size_t(g.nx) * 160 + size_t(g.ny) * 24 + 256;
    }
    std::unordered_map<ImageEntry*, Image> images;
    std::vector<ImageEntry*> order;  // as first drawn
    std::atomic<uint64_t> passes{0};

    void add(ImageEntry* ie, const BoxGrid& g) {
        auto [it, fresh] = images.try_emplace(ie);
        if (fresh) order.push_back(ie);
        if (it->second.at.emplace(g, it->second.grids.size()).second) it->second.grids.push_back(g);
    }
    // Once all are in: what is made for the page, and what each of the 'threads' drawing bands may hold at a time, so
    // that together they stay within 'budget' bytes.
    void share(size_t budget, int threads) {
        const size_t n = size_t(std::max(1, threads));
        std::vector<size_t> need;
        size_t all = 0;
        for (ImageEntry* ie : order) {
            size_t k = 0;
            for (const BoxGrid& g : images.at(ie).grids) k += cost(g);
            if (images.at(ie).grids.size() <= ImageEntry::kBoxKeep) k = 0;  // the image keeps as many itself
            need.push_back(k);
            all += k;
        }
        size_t rows = std::min(budget / 4, std::min(n, order.size()) * kRowBytes);
        size_t left = budget - rows;
        pageRows = rows / std::max<size_t>(1, std::min(n, order.size()));
        if (all > left) left /= 2;  // some are left to the bands: the other half is theirs
        size_t used = 0;
        for (size_t i = 0; i < order.size(); ++i) {
            const bool whole = need[i] <= left - used;
            images.at(order[i]).whole = whole;
            if (whole) used += need[i];
        }
        const size_t each = (budget - used) / n;
        bandBytes = each * 3 / 8;
        bandRows = each / 8;  // (the other half: the decoder each has open, and what the allocator keeps)
    }
    void make(ImageEntry* ie, Image& im, uint32_t fast) {
        std::call_once(im.once, [&] { passes += uint64_t(ie->boxLevels(im.grids, im.levels, fast, true, pageRows)); });
    }
};

struct LatData {
    std::vector<float> dev, rowY;
    StripRuns strips;  // fast path kFastLatticeMesh: cells (or free triangles) by strip of device rows
};
struct LatShare {
    static constexpr size_t kMax = 4;  // entries kept (bands holding one keep it alive regardless)
    struct Entry {
        const Shading* s;
        size_t lv;
        Mat m;
        std::shared_ptr<const LatData> d;
    };
    std::mutex mu;
    std::vector<Entry> entries;
};

// Whether a thin stroke of many verbs is dense (Band::measureWhole), decided once for the page by the first band
// that draws it, at the matrix and width it is drawn with.
struct DenseShare {
    struct Key {
        const void* cmd;
        double m[6];
        float hw;
        bool operator==(const Key&) const = default;
    };
    struct Hash {
        size_t operator()(const Key& k) const {
            size_t h = std::hash<const void*>()(k.cmd);
            for (double v : k.m) h = h * 1000003u ^ std::hash<double>()(v);
            return h * 1000003u ^ std::hash<float>()(k.hw);
        }
    };
    std::mutex mu;
    std::unordered_map<Key, std::shared_future<bool>, Hash> dense;  // the first band to ask decides, the others wait
};

// Fast path kFastStrokeLattice: the lattice of each stroked path, found once for all the bands of a page.
struct StrokeLatShare {
    std::mutex mu;
    std::unordered_map<const Cmd*, std::shared_ptr<const StrokeLattice>> map;
};

// Textures of point-sampled groups (Band::pointGroup), shared by the bands of a page. Each is immutable once
// made; group textures are evaluated a block at a time on first use, and a block is published once.
struct PointOp {
    int mode;
    std::vector<uint32_t> px;
    // Of a path or text painted in one flat colour: the 8 x 8 samples it covers in each partial texel (bit 8 * row
    // + column, 0 where not known), so that a point takes the sample nearest to it instead of the texel's mean;
    // its paint's opacity. Empty for other commands, or over the memory budget.
    std::vector<uint64_t> mk;
    float alpha = 1;
};
struct PointLeaf {  // the textures of each painting command of a form, n x n texels
    std::once_flag once;
    int n = 0;
    bool ok = false;  // made within the budget
    double k = 0, ox = 0, oy = 0;
    float box[4]{};
    std::vector<PointOp> ops;
};
struct PointMask {  // a soft mask's values, n x n texels (n -1: nothing drawn, 'outside' everywhere)
    std::once_flag once;
    int n = 0;
    double k = 0, ox = 0, oy = 0;
    float box[4]{};
    uint8_t outside = 0;
    std::vector<uint8_t> v;
};
struct PtTex {  // a group evaluated point by point at the centre of each texel, premultiplied
    static constexpr int kBlock = 64;
    uint32_t dl = 0;
    int depth = 0, w = 0, h = 0, bw = 0;
    double res = 0;
    float box[4]{};
    size_t nblk = 0;
    std::unique_ptr<std::atomic<uint32_t*>[]> blk;  // kBlock x kBlock texels each, null until evaluated
    ~PtTex() {
        for (size_t i = 0; i < nblk; ++i) delete[] blk[i].load();
    }
};
// The small forms a page draws through a tile (Band::tinyInstance), settled before its bands: per form and scale
// (eighths of an octave), the key of its tile.
struct InstancePlan {
    std::unordered_set<uint64_t> tiles;
    std::vector<double> thin;  // per DL, Band::thinImages
};
struct PtShare {
    std::mutex mu;  // guards the maps; entries never move
    std::map<std::pair<uint32_t, int>, PointLeaf> leaf;
    std::map<uint32_t, PointMask> mask;
    std::map<std::pair<uint32_t, int>, PtTex> tex;
    std::atomic<size_t> bytes{0};
    double limit = -1;  // work at most of a point-sampled group on this page (Band::pointLimit; < 0: not set)
    // Decided before the bands (Band::planBudget), so that every thread count and band height draws the same page.
    // When the textures the groups ask for exceed the budget, how they are drawn instead: the textures made then
    // take no more than the budget, and none is refused.
    bool over = false;
    std::map<std::pair<uint32_t, int>, int> leafWant;  // a leaf texture's side -> the side it is made at
    std::set<std::pair<uint32_t, int>> texDirect;      // group textures not made: evaluated at the points
    // The scale each leaf texture is drawn for, when copies at several scales share it (the largest): its thin
    // lines are widened to that scale's points, whichever copy a band meets first.
    std::map<std::pair<uint32_t, int>, double> leafScale;
};

// A clip mask (one byte per pixel of a band) and, per row, what is known of its bytes: outside [z0, z1)
// every byte is 0, inside [f0, f1) every byte is 255.
struct MaskRow {
    int z0 = 0, z1 = 0, f0 = 0, f1 = 0;
};
struct MaskBuf {
    std::vector<uint8_t> px;
    std::vector<MaskRow> rows;
    std::vector<uint64_t> smp;  // with shared edges: the 8x8 samples of each partial byte (0: unknown)
    bool samples = false;
    const uint8_t* data() const { return px.data(); }
};

class Band {
public:
    // Decisions that depend on a path's surroundings are taken per block of kDecideRows page rows, so that
    // every band height gives the same picture: bands never cross a block boundary.
    static constexpr int kDecideRows = 64;
    // The end of the band starting at row y: bandH rows, cut at the next block boundary and at h.
    static int bandEnd(int y, int bandH, int h) {
        return std::min({h, y + std::max(4, bandH), (y / kDecideRows + 1) * kDecideRows});
    }
    Band(const PageDL& pd, int W, int stride, uint32_t* pixels, const RasterOptions& opt)
        : pd_(pd), W_(W), S_((W + 2 + 15) & ~15), tol_(opt.tolerance), thinFull_(opt.thinFull), simd_(opt.simd), k_(opt.simd ? &rk::best() : &rk::portable()), opt_(opt) {
        base_ = pixels; baseY_ = 0; rowStride_ = stride;
        if (opt.recolor) {
            paints_ = &opt.recolor->paints;
            glyphPaints_ = opt.recolor->glyphPaints.empty() ? paints_ : &opt.recolor->glyphPaints;
            shadings_ = &opt.recolor->shadings;
            groups_ = &opt.recolor->groups;
        }
        nw_ = ((W + 2 + 15) / 16 + 63) / 64;
        maxH_ = std::max(4, opt.bandH);
        sharedOpt_ = opt.sharedEdges;
        BandScratch& sc = BandScratch::mine();
        if (!sc.acc.empty()) { acc_ = std::move(sc.acc.back()); sc.acc.pop_back(); }
        if (!sc.bits.empty()) { bits_ = std::move(sc.bits.back()); sc.bits.pop_back(); }
        acc_.assign(size_t(S_) * maxH_, 0.f);   // kept zero by the sweep: never cleared per band
        rowPieces_.assign(size_t(maxH_), 0);    // likewise
        deep_.resize(size_t(maxH_));
        bits_.assign(size_t(nw_) * maxH_, 0);
    }
    ~Band() {
        BandScratch& sc = BandScratch::mine();
        if (sc.acc.size() < BandScratch::kKeep && acc_.capacity() * sizeof(float) <= BandScratch::kMaxBytes)
            sc.acc.push_back(std::move(acc_));
        if (sc.bits.size() < BandScratch::kKeep && bits_.capacity() * sizeof(uint64_t) <= BandScratch::kMaxBytes)
            sc.bits.push_back(std::move(bits_));
    }
    Band(const Band&) = delete;
    Band& operator=(const Band&) = delete;

    void begin(int y0, int y1) {
        nestedPx_ = 0;
        shared_ = sharedOpt_ && tileDepth_ == 0;
        if (shared_ || maskSink_) startShared(y1 - y0);
        Y0_ = y0; Y1_ = y1; H_ = y1 - y0;
        clips_.clear();
        pending_.reset(H_);
        clips_.push_back(Clip{0, y0, W_, y1});
        clips_.back().pb[0] = 0, clips_.back().pb[1] = 0, clips_.back().pb[2] = float(W_), clips_.back().pb[3] = float(pageH_);
        pendingFrom_ = 1;
        rmin_ = H_; rmax_ = -1;
    }

    void runTop(const std::vector<uint32_t>& bin, const Mat& M) {
        // The page is an isolated group that starts transparent; the paper goes under it at the end (ISO 32000
        // 11.4.7). Only blend modes painted onto the page itself can tell: then the page is drawn in a layer.
        // Annotations are not part of that group: they go over the page on its paper (a Difference over a
        // blank page shows), as mature readers draw them.
        if (!pageBlends() || nest_ >= maxNest()) {
            runTopIn(bin, M);
            return;
        }
        std::vector<uint32_t> page, annots;
        for (uint32_t k : bin) (k < pd_.annotFrom ? page : annots).push_back(k);
        uint32_t* L = beginLayer(0, Y0_, W_, Y1_);
        runTopIn(page, M);
        endLayer();
        // Source-over at alpha 1 stores the colour itself: an opaque layer pixel is the page pixel as it is.
        const bool over = simple_ || (!grp_ && mode_ == kBlendNormal);
        const uint8_t* const un = unpremultiplyTable();
        for (int y = Y0_; y < Y1_; ++y) {
            const uint32_t* src = L + size_t(y - Y0_) * W_;
            uint32_t* dst = rowAt(y);
            for (int x = 0; x < W_; ++x) {
                const uint32_t sv = src[x], sa = sv >> 24;
                if (sa == 0) continue;
                if (sa == 255 && over) {
                    dst[x] = sv;
                    continue;
                }
                const uint8_t* const u = un + size_t(sa) * 256;
                const uint32_t c = uint32_t(u[sv & 0xff]) | uint32_t(u[(sv >> 8) & 0xff]) << 8 | uint32_t(u[(sv >> 16) & 0xff]) << 16;
                put(dst[x], c, sa / 255.f);
            }
        }
        if (!annots.empty()) runTopIn(annots, M);
    }

    // Does the page's own content blend with what is under it (a blend mode outside isolated groups)?
    bool pageBlends() {
        if (pageBlends_ < 0) {
            pageBlends_ = 0;
            const auto& cmds = pd_.dls[0].cmds;
            for (size_t i = 0, n = std::min<size_t>(cmds.size(), pd_.annotFrom); i < n; ++i) {
                const Cmd& c = cmds[i];
                if ((c.op == Op::Path || c.op == Op::Glyphs || c.op == Op::Image || c.op == Op::Shading) &&
                    c.paint < (*paints_).size() && (*paints_)[c.paint].blend != kBlendNormal) {
                    pageBlends_ = 1;
                    break;
                }
                if (c.op != Op::Instance) continue;
                const GroupInfo* gi =
                    (c.flags & kGroup) && c.paint > 0 && c.paint <= (*groups_).size() ? &(*groups_)[c.paint - 1] : nullptr;
                if (gi ? gi->blend != kBlendNormal || (!gi->isolated && blendInside(c.b)) : blendInside(c.b)) {
                    pageBlends_ = 1;
                    break;
                }
            }
        }
        return pageBlends_ != 0;
    }

    void runTopIn(const std::vector<uint32_t>& bin, const Mat& M) {
        const DL& d = pd_.dls[0];
        float sc = float(M.scale());
        markLone(d, bin, M, sc);
        markThinDensity();
        // Fast path for clouds of tiny shapes, in lists so long that no command is looked at for being alone.
        const bool clouds = (opt_.fastPaths & kFastDotCloud) && bin.size() > kLoneMaxCmds;
        // Fast path for chains of nested clips: the detector looks at a clip push, at most once per command.
        const bool chains = (opt_.fastPaths & kFastClipChain) && tileDepth_ == 0 && !maskSink_ && planes_ == nullptr;
        size_t chainEnd = 0, chainStop = 0;
        bool ringsDrawn = false, ringsGeneral = false;
        for (size_t k = 0; k < bin.size(); ++k) {
            const Cmd& c = d.cmds[bin[k]];
            if (tiny_.on && !tinyJoins(d, c, M)) flushTiny();  // before the fast paths and the state set for c
            if (rings_ && !ringsGeneral && bin[k] >= rings_->first() && bin[k] < rings_->end()) {  // settled before the bands
                if (!ringsDrawn) {
                    for (size_t i = 1; i < clips_.size(); ++i) ringsGeneral = ringsGeneral || clips_[i].soft >= 0;
                    if (ringsGeneral) {  // a soft mask in force: drawn the general way
                        --k;
                        continue;
                    }
                    flushPending();
                    drawRings();
                    ringsDrawn = true;
                }
                continue;
            }
            if (chains && k >= chainEnd && k >= chainStop && c.op == Op::ClipPush)
                chainEnd = fastpath::clipChainEnd(pd_, bin, k, &chainStop);
            inChain_ = k < chainEnd;
            if (!inChain_) flushPending();
            if (clouds && !inChain_ && c.op == Op::Path) {
                loneNow_ = false;
                glyphLateNow_ = nullptr;
                if (opt_.fastPaths & kFastMarkUnion)
                    if (const size_t n = fastpath::MarkUnion::draw(*this, d, bin, k, M, sc, marks_)) {
                        k += n - 1;
                        continue;
                    }
                if (const size_t n = fastpath::DotCloud::draw(*this, d, bin, k, M, sc)) {
                    k += n - 1;
                    continue;
                }
            }
            loneNow_ = lone_[k] != 0;
            glyphLateNow_ = lateOf(k);
            loneSubBase_ = k < loneSubOf_.size() && loneSubOf_[k] >= 0 && size_t(loneSubOf_[k]) >= bin.size()
                               ? int32_t(size_t(loneSubOf_[k]) - bin.size())
                               : -1;
            loneSubDL_ = loneSubBase_ >= 0 ? &pd_.dls[c.b] : nullptr;
            if (k + 2 < bin.size() && c.op == Op::Path && coversNext(d, d.cmds[bin[k + 1]], d.cmds[bin[k + 2]], M)) {
                // The next clip is pushed first: where it leaves the page fully visible, the fill after it
                // paints over everything this one paints.
                pushClip(d, d.cmds[bin[k + 1]], M);
                ensureMask(int(clips_.size()) - 1);
                const Clip next = clips_.back();
                clips_.pop_back();
                if (next.x0 < next.x1 && next.y0 < next.y1)
                    hide_ = Hide{true, next.x0, next.y0, next.x1, next.y1, next.mask >= 0 ? &pool_[size_t(next.mask)] : nullptr};
                cmd(d, c, M, sc, 0, false);
                hide_.on = false;
                clips_.push_back(next);
                ++k;
                loneNow_ = false;
                glyphLateNow_ = nullptr;
                continue;
            }
            cmd(d, c, M, sc, 0, false);
        }
        flushTiny();
        flushPending();
        inChain_ = false;
        loneNow_ = false;
        glyphLateNow_ = nullptr;
        loneSubBase_ = -1;
    }

    RasterStats st;

private:
    friend struct fastpath::DotCloud;
    friend struct fastpath::MarkUnion;
    fastpath::MarkUnion::Scratch marks_;  // kFastMarkUnion: samples of the run being drawn
    using Point = Pt;
    static constexpr float kLeast = kMinCov;
    static Pt toDevice(const Mat& m, float x, float y) { return xf(m, x, y); }
    int pageBlends_ = -1;
    // ---- command dispatch -------------------------------------------------------------------
    void cmd(const DL& d, const Cmd& c, const Mat& M, float sc, int depth, bool test) {
        if (tiny_.on && !tinyJoins(d, c, M)) flushTiny();
        if (c.op != Op::ClipPush && c.op != Op::ClipPop && pd_.hidden(c, opt_.ocgHidden)) return;  // clips keep the stack balanced
        chainFillNow_ = inChain_ && depth == 0 && fastpath::chainFill(pd_, c);
        if (pending_.any() && !chainFillNow_ && !(inChain_ && depth == 0 && c.op == Op::ClipPush)) flushPending();
        if (c.op == Op::Path || c.op == Op::Glyphs || c.op == Op::Image || c.op == Op::Shading) {
            mode_ = c.paint < (*paints_).size() && !normalOnly_ ? (*paints_)[c.paint].blend : 0;
            updateSimple();
        }
        switch (c.op) {
            case Op::Path: {
                if (test && validBox(d.box(c))) {
                    const Paint& p = (*paints_)[c.paint];
                    float pad = (c.flags & kStroke) ? std::max(p.width * sc, 1.f) * 0.5f + 1 : 1;
                    DevBox b = xfBox(M, d.box(c));
                    if (b.y1 + pad <= Y0_ || b.y0 - pad >= Y1_ || b.x1 + pad <= 0 || b.x0 - pad >= W_) return;
                }
                path(d, c, M, sc);
                break;
            }
            case Op::ClipPush: pushClip(d, c, M); break;
            case Op::ClipPop:
                if (clips_.size() > 1) clips_.pop_back();
                pendingFrom_ = std::min(pendingFrom_, int(clips_.size()));
                break;
            case Op::Instance: {
                if (c.b >= pd_.dls.size()) return;
                if (depth > kListDepth) {  // lists nested past what is drawn: reported, as the interpreter's limits are
                    st.dropped |= groupOf(c) ? kDropGroupDepth : kDropFormDepth;
                    return;
                }
                if (depth >= copyDepth_ && firstCopy_) {  // past the page's budget of work: the first copy only
                    const size_t di = size_t(&d - pd_.dls.data());
                    if (di < firstCopy_->size() && (*firstCopy_)[di] != int32_t(&c - d.cmds.data())) {
                        st.dropped |= kDropFormDepth;
                        return;
                    }
                }
                if (test && validBox(d.box(c))) {
                    DevBox b = xfBox(M, d.box(c));
                    if (b.y1 + 2 <= Y0_ || b.y0 - 2 >= Y1_ || b.x1 + 2 <= 0 || b.x0 - 2 >= W_) return;
                }
                Mat M2 = d.mats[c.a].mul(M);
                float sc2 = float(M2.scale());
                const DL& sub = pd_.dls[c.b];
                const GroupInfo* gi = (c.flags & kGroup) && c.paint > 0 && c.paint <= (*groups_).size() ? &(*groups_)[c.paint - 1] : nullptr;
                if (!grp_ && pointGated(d, c, gi, M, M2, pointLimit())) {
                    DevBox fb{-1e30f, -1e30f, 1e30f, 1e30f};
                    if (validBox(d.box(c))) fb = xfBox(M, d.box(c));
                    if (pointGroup(c.b, M2, *gi, fb)) break;
                }
                if (tinyInstance(c.b, M2, gi)) break;
                // A group inside a knockout group is one element of it: drawn on its own first, so that only the
                // group as a whole knocks out what is below it (11.4.6). Under a soft mask, the group's result is
                // what is masked, not each object in it (11.6.4.3): objects drawn over each other would show
                // through by the mask's value.
                const bool needsLayer =
                    gi && (gi->alpha < 0.999f || gi->blend != kBlendNormal || gi->knockout || (gi->isolated && blendInside(c.b)) ||
                           (grp_ && grp_->knockout) || (softMasked() && paintsSeveral(c.b)));
                if (needsLayer && nest_ >= maxNest()) st.dropped |= kDropGroupDepth;
                if (needsLayer && nest_ < maxNest()) {
                    if (gi->alpha <= 0 && !(grp_ && grp_->knockout)) return;  // in a knockout group it still knocks out
                    DevBox fb{0, 0, float(W_), float(Y1_)};
                    if (validBox(d.box(c))) fb = xfBox(M, d.box(c));
                    groupLayer(sub, c.b, M2, sc2, depth, *gi, fb);
                    break;
                }
                size_t depthClips = clips_.size();
                if (depth == 0 && &sub == loneSubDL_ && loneSubBase_ >= 0 &&
                    size_t(loneSubBase_) + sub.cmds.size() <= loneSub_.size()) {
                    const bool own = loneNow_;
                    const uint8_t* ownLate = glyphLateNow_;
                    const size_t base = size_t(loneSubBase_);
                    loneSubBase_ = -1, loneSubDL_ = nullptr;  // for this form only, not for what it draws
                    for (size_t i = 0; i < sub.cmds.size(); ++i) {
                        loneNow_ = loneSub_[base + i] != 0;
                        glyphLateNow_ = lateOf(lone_.size() + base + i);
                        cmd(sub, sub.cmds[i], M2, sc2, depth + 1, true);
                    }
                    flushTiny();
                    loneNow_ = own;
                    glyphLateNow_ = ownLate;
                } else {
                    drawList(sub, M2, sc2, depth + 1);
                }
                clips_.resize(std::max<size_t>(1, std::min(clips_.size(), depthClips)));
                pendingFrom_ = std::min(pendingFrom_, int(clips_.size()));
                break;
            }
            case Op::Glyphs: {
                if (test && validBox(d.box(c))) {
                    DevBox b = xfBox(M, d.box(c));
                    if (b.y1 + 2 <= Y0_ || b.y0 - 2 >= Y1_ || b.x1 + 2 <= 0 || b.x0 - 2 >= W_) return;
                }
                glyphs(d, c, M);
                break;
            }
            case Op::Image: {
                if (test && validBox(d.box(c))) {
                    DevBox b = xfBox(M, d.box(c));
                    if (b.y1 <= Y0_ || b.y0 >= Y1_ || b.x1 <= 0 || b.x0 >= W_) return;
                }
                image(d, c, M);
                break;
            }
            case Op::Shading: {
                if (test && validBox(d.box(c))) {
                    DevBox b = xfBox(M, d.box(c));
                    if (b.y1 <= Y0_ || b.y0 >= Y1_ || b.x1 <= 0 || b.x0 >= W_) return;
                }
                shadeFill(d, c, M);
                break;
            }
            default: break;
        }
    }

    // The commands of a form, one by one; runs of repeats go to their fast path.
    void drawList(const DL& sub, const Mat& M, float sc, int depth) {
        if (opt_.fastPaths & kFastRepeatedInstance) drawRepeats(sub, M, sc, depth);
        else
            for (const Cmd& s : sub.cmds) cmd(sub, s, M, sc, depth, true);
        flushTiny();  // the form's runs end with it
    }
#include "raster/fast_repeated_instance.inc"

    // ---- path geometry ------------------------------------------------------------------------
    template <bool kBand = true, class F>
    void flatten(Pt p0, Pt p1, Pt p2, Pt p3, float pad, F&& lineTo) {
        float ymin = std::min(std::min(p0.y, p1.y), std::min(p2.y, p3.y)) - pad;
        float ymax = std::max(std::max(p0.y, p1.y), std::max(p2.y, p3.y)) + pad;
        float xmin = std::min(std::min(p0.x, p1.x), std::min(p2.x, p3.x)) - pad;
        float xmax = std::max(std::max(p0.x, p1.x), std::max(p2.x, p3.x)) + pad;
        // Outside the band vertically, or entirely left/right of it: the chord has the same effect.
        if constexpr (kBand)
            if (ymax <= Y0_ || ymin >= Y1_ || xmax <= 0 || xmin >= W_) { lineTo(p3); return; }
        float ax = p0.x - 2 * p1.x + p2.x, ay = p0.y - 2 * p1.y + p2.y;
        float bx = p1.x - 2 * p2.x + p3.x, by = p1.y - 2 * p2.y + p3.y;
        float dd = std::sqrt(std::max(ax * ax + ay * ay, bx * bx + by * by));
        int n = std::clamp(iceil(std::sqrt(0.75f * dd / tol_)), 1, 512);
        float dt = 1.f / n;
        // Chords through points of the curve all lie on its inner side: every convex outline would lose about
        // two thirds of the chords' sagitta along its length (1 % of a 25 px disc at 0.25 px). Each of the n chords
        // leaves out B''(t) dt^3 / 12 of area, and an inner vertex moved out by h adds h dt: the n - 1 inner vertices
        // go out by n / (n - 1) times B''(t) dt^2 / 12, and the polygon keeps the curve's area, its ends included
        // (the end points stay on the curve). Outlines made of many short curves of a few chords each, as glyphs
        // are, would otherwise keep the loss of the two end chords of every curve.
        const float k = n > 1 ? 0.5f * dt * dt * float(n) / float(n - 1) : 0.f;
        for (int i = 1; i < n; ++i) {
            float t = i * dt, u = 1 - t;
            float w0 = u * u * u, w1 = 3 * u * u * t, w2 = 3 * u * t * t, w3 = t * t * t;
            lineTo(Pt{w0 * p0.x + w1 * p1.x + w2 * p2.x + w3 * p3.x - k * (u * ax + t * bx),
                      w0 * p0.y + w1 * p1.y + w2 * p2.y + w3 * p3.y - k * (u * ay + t * by)});
        }
        lineTo(p3);
    }

    // Walks a path in device space. onMove(p) starts a subpath, onLine(p) extends it, onClose() closes it.
    // pad: how far the outline reaches from the path; curves farther than flatPad from the band become chords.
    template <class MoveF, class LineF, class CloseF>
    void walk(const DL& d, const Cmd& c, const Mat& M, float pad, float flatPad, MoveF&& onMove, LineF&& onLine,
              CloseF&& onClose) {
        PathData pd = pathOf(d, c, M, pad);
        walkRaw(pd.verbs, pd.nv, pd.pts, M, flatPad, onMove, onLine, onClose);
    }

    template <class MoveF, class LineF, class CloseF>
    void walkRaw(const uint8_t* verbs, uint32_t nv, const float* p, const Mat& M, float pad, MoveF&& onMove,
                 LineF&& onLine, CloseF&& onClose) {
        Pt cur{0, 0}, start{0, 0};
        for (uint32_t i = 0; i < nv; ++i) {
            switch (Verb(verbs[i])) {
                case Verb::Move: start = cur = xf(M, p[0], p[1]); onMove(cur); p += 2; break;
                case Verb::Line: cur = xf(M, p[0], p[1]); onLine(cur); p += 2; break;
                case Verb::Cubic: {
                    Pt a = xf(M, p[0], p[1]), b = xf(M, p[2], p[3]), e = xf(M, p[4], p[5]);
                    flatten(cur, a, b, e, pad, onLine);
                    cur = e;
                    p += 6;
                    break;
                }
                case Verb::Close: onClose(); cur = start; break;  // the next segment starts where the subpath did
            }
        }
    }

    // Fast path kFastRepeatedEdges (fast_edges.h): the edges of a path that repeats them; null when it does not.
    std::shared_ptr<const std::vector<MergedEdge>> mergedEdges(const DL& d, const Cmd& c, const Mat& M) {
        if (!(opt_.fastPaths & kFastRepeatedEdges) || !edgeShare_ || c.b < edges::kMinVerbs || sampling_) return nullptr;
        std::lock_guard<std::mutex> lk(edgeShare_->mu);
        for (const EdgeShare::Entry& e : edgeShare_->entries)
            if (e.d == &d && e.c == &c) return e.e;
        const PathData pd = pathOf(d, c, M, -1.f);  // the whole path
        auto v = std::make_shared<std::vector<MergedEdge>>();
        std::shared_ptr<const std::vector<MergedEdge>> r;
        if (edges::merge(pd.verbs, pd.nv, pd.pts, (c.flags & kChunked) != 0, *v)) r = std::move(v);
        if (edgeShare_->entries.size() >= EdgeShare::kMax) edgeShare_->entries.erase(edgeShare_->entries.begin());
        edgeShare_->entries.push_back({&d, &c, r});
        return r;
    }
    // Each edge once, with its weight: lineRaw() takes it for as many edges as it stands for.
    void emitMerged(const std::shared_ptr<const std::vector<MergedEdge>>& v, const Mat& M) {
        if (capture_) dMerged_ = v;
        st.mergedFills++;
        for (const MergedEdge& e : *v) {
            place_ = uint32_t(&e - v->data());
            const Pt a = xf(M, e.ax, e.ay), b = xf(M, e.bx, e.by);
            net_ = e.net;
            uses_ = e.uses;
            line(a.x, a.y, b.x, b.y);
        }
        net_ = 1;
        uses_ = 0;
    }
    uint32_t place_ = 0;  // of the merged edge at hand
    int32_t net_ = 1;     // the edge at hand counts as this many (fewer than none: the other way)
    uint32_t uses_ = 0;   // and was run this many times either way; 0: an edge like any other

    void emitFill(const DL& d, const Cmd& c, const Mat& M) {
        if (const auto v = mergedEdges(d, c, M)) return emitMerged(v, M);
        PathData pd = pathOf(d, c, M, 1.f);
        if (thinFull_ && thinFill(pd, M)) return;
        // The box holds every point, control points too (so every flattened one), unless it was clamped.
        const bool clamped = c.bb[0] == -32768 || c.bb[1] == -32768 || c.bb[2] == 32767 || c.bb[3] == 32767;
        emitFillRaw(pd.verbs, pd.nv, pd.pts, M, !clamped && validBox(d.box(c)) && insideWidth(xfBox(M, d.box(c))));
    }

    // A device box well inside the band's width, where line() would clip nothing.
    bool insideWidth(const DevBox& b) const {
        return b.x0 >= 1.f && b.x1 <= float(W_) - 1.f && std::isfinite(b.y0) && std::isfinite(b.y1);
    }

    // A fill of a few straight edges, thinner than a pixel across one of the pixel axes and a few pixels long
    // along the other: drawn as its box, one pixel across and opaque there.
    static constexpr uint32_t kThinFillMaxPoints = 8;
    static constexpr float kThinFillMinLength = 4.f;  // device pixels
    bool thinFill(const PathData& pd, const Mat& M) {
        if (pd.nv < 3 || pd.nv > kThinFillMaxPoints + 1 || Verb(pd.verbs[0]) != Verb::Move) return false;
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
        const float* p = pd.pts;
        for (uint32_t i = 0; i < pd.nv; ++i) {
            const Verb v = Verb(pd.verbs[i]);
            if (v == Verb::Close) {
                if (i + 1 != pd.nv) return false;
                break;
            }
            if ((v == Verb::Move) != (i == 0) || v == Verb::Cubic) return false;
            const Pt q = xf(M, p[0], p[1]);
            p += 2;
            x0 = std::min(x0, q.x), x1 = std::max(x1, q.x);
            y0 = std::min(y0, q.y), y1 = std::max(y1, q.y);
        }
        const float thin = std::min(x1 - x0, y1 - y0), lng = std::max(x1 - x0, y1 - y0);
        if (!(thin < vpx_) || !(lng >= kThinFillMinLength * vpx_) || !std::isfinite(x0 + x1 + y0 + y1)) return false;
        auto snap = [&](float& a, float& b) {
            if (b - a >= vpx_) return;
            a = std::floor((a + b) * 0.5f / vpx_) * vpx_;  // the pixel under the middle
            b = a + vpx_;
        };
        snap(x0, x1);
        snap(y0, y1);
        line(x0, y0, x1, y0);
        line(x1, y0, x1, y1);
        line(x1, y1, x0, y1);
        line(x0, y1, x0, y0);
        return true;
    }

    // ---- dense outlines -------------------------------------------------------------------------
    // Signed-area accumulation integrates the winding number over each pixel. Where pieces of one fill or
    // stroke overlap inside a pixel (thousands of hairline triangles or lines crossing each other), that sums
    // their areas instead of taking their union, and the pixel comes out too dark; opposite windings side by
    // side cancel. For outlines with many edge crossings per pixel, the fill rule is applied exactly along
    // kDenseLines sample lines per pixel row; pixels where pieces overlap scale their area by the share the
    // lines found covered. Others keep the accumulated area.
    static constexpr uint32_t kDenseMinVerbs = 4096;
    static constexpr float kDenseCrossings = 4;   // edge crossings per pixel, on average, to sample the union
    // A fill's pieces may overlap at any density, and the fill rule asks for their union. Below this, few pixels hold
    // more than one piece. With less than kDenseCrossings a pixel holds so few that each line counts for much: more
    // lines are sampled, and an overlap under kLeastOverlap of the area, which they would measure badly, stays added.
    static constexpr float kFillCrossings = 0.25f;
    static constexpr float kLeastOverlap = 0.25f;
    static constexpr int kDenseLines = 2, kSparseLines = 8;
    int dLines_ = kDenseLines;  // lines sampled per pixel row in this capture
    static constexpr float kWideOverlap = 1;  // device length per pixel of a thin stroke's span that makes it dense
    // An edge as the sample lines see it: s0, the first line it crosses in the band (lines numbered from the
    // band's top, dLines_ per row), n of them; x on its first line in the band's block and the step per
    // line, and 'skip', its lines in the block above the band. Edges between two lines are not kept.
    struct DEdge {
        float x, dx;
        uint32_t s0 : 10, skip : 10, n : 11, up : 1;
    };
    struct MEdge : DEdge {  // a merged edge
        uint32_t place;  // among them
    };
    static constexpr int kDenseMaxRows = kDecideRows;  // a band within one block
    static_assert(kDecideRows * kSparseLines + 2 < 1024 && sizeof(DEdge) == 12);
    std::vector<DEdge> dEdges_;
    std::vector<MEdge> mEdges_;  // these instead, when they are merged edges
    std::shared_ptr<const std::vector<MergedEdge>> dMerged_;  // what those stand for
    struct Cross {
        uint32_t x, down, up;  // the edges there that wind each way
    };
    std::vector<Cross> dCross_;  // where merged edges cross a sample line
    std::vector<float> dV_;
    std::vector<uint32_t> dU_, dK_, dKs_, dCnt_;
    std::vector<uint8_t> dFlag_;
    static constexpr int kDenseShift = 11;  // crossings in fixed point: 1/2048 px
    std::vector<uint64_t> dP_;
    size_t dRow_ = 0;  // offset of the row being sampled in dU_, dP_, dFlag_ (one row of W + 1 per band row)

    // A fill whose pieces wind both ways side by side (kOpposite, as a checkerboard written square by square):
    // where opposite windings meet inside a pixel, area accumulation cancels them and leaves a seam through the
    // fill, whatever its density. Such fills always get the exact pass (densify), which changes only the pixels
    // where both signs met.
    bool opposite_ = false;
    int dExtra_ = 0;  // sample lines kept beyond each side of the band (1 for opposite_: see densify)
    // A span [a, b) of winding |w| = aw over several pixels (see densify).
    void coverSpan(uint32_t a, uint32_t b, uint32_t in, uint32_t aw, uint8_t f) {
        const uint32_t pa = a >> kDenseShift, pb = (b - 1) >> kDenseShift;
        uint32_t* U = &dU_[dRow_];
        uint64_t* P = &dP_[dRow_];
        uint8_t* F = &dFlag_[dRow_];
        auto add = [&](uint32_t px, uint32_t len) {
            U[px] += len & in;
            P[px] += uint64_t(len) * aw;
            F[px] |= f;
        };
        add(pa, ((pa + 1) << kDenseShift) - a);
        for (uint32_t x = pa + 1; x < pb; ++x) add(x, 1u << kDenseShift);
        add(pb, b - (pb << kDenseShift));
    }

    // Paths with at least kDenseMinVerbs verbs are measured as their outline (fill, stroke quads, joins, caps)
    // reaches lineRaw: kCount totals the crossings. Only a dense one is emitted again to keep its edges:
    // kStore also accumulates them, kStoreOnly does not (they were accumulated by the first pass). kMeasure
    // totals them without accumulating (see measure()).
    enum Capture : uint8_t { kNoCapture, kCount, kStore, kStoreOnly, kMeasure };
    Capture capture_ = kNoCapture;
    double capLo_ = 0, capHi_ = 0, capDy_ = 0;
    void dropEdges() {
        dEdges_.clear();
        mEdges_.clear();
        dMerged_.reset();
    }
    void startCapture(uint32_t verbs, Capture mode = kCount) {
        capture_ = (verbs >= kDenseMinVerbs || opposite_ || forceDense_) && W_ < (1 << (30 - kDenseShift)) ? mode : kNoCapture;
        dExtra_ = opposite_ ? 1 : 0;
        dropEdges();
        capLo_ = 1e30; capHi_ = -1e30; capDy_ = 0;
    }
    // Whether the captured edges cross pixel rows often enough for overlaps to matter.
    double capMean_ = 0;  // edge crossings per pixel, as captureDense last found them
    bool captureDense(float least = kDenseCrossings) {
        if (!capture_ || capDy_ <= 0 || rmax_ < rmin_ || H_ > kDenseMaxRows) return false;
        capMean_ = kDenseCrossings;
        if (opposite_ || forceDense_) return true;
        const int r0 = std::max(rmin_, 0), r1 = std::min(rmax_, H_ - 1);
        const double width = std::clamp(capHi_, 0.0, double(W_)) - std::clamp(capLo_, 0.0, double(W_));
        capMean_ = r1 >= r0 ? capDy_ / (std::max(1.0, width) * double(r1 - r0 + 1)) : 0;
        return capMean_ >= least;
    }

    // Orders dEdges_ by first line, in place (a counting sort over the band's lines, by cycles).
    template <class Edge>
    void sortByLine(std::vector<Edge>& edges) {
        const size_t nb = size_t(H_) * size_t(dLines_) + 2 * size_t(dExtra_) + 1;
        dCnt_.assign(nb + 1, 0u);
        for (const Edge& e : edges) dCnt_[size_t(e.s0) + 1]++;
        for (size_t i = 1; i <= nb; ++i) dCnt_[i] += dCnt_[i - 1];
        dK_.assign(dCnt_.begin(), dCnt_.begin() + ptrdiff_t(nb));  // next free slot of each line
        Edge* E = edges.data();
        for (size_t b = 0; b < nb; ++b) {
            const uint32_t end = dCnt_[b + 1];
            for (uint32_t& i = dK_[b]; i < end;) {
                Edge e = E[i];
                if (e.s0 == b) { ++i; continue; }
                do {  // carry e to its line's next slot, picking up what was there
                    std::swap(e, E[dK_[e.s0]++]);
                } while (e.s0 != b);
                E[i++] = e;
            }
        }
    }

    // Applies the fill rule exactly where captured pieces overlap (see above); ends the capture.
    void densify(bool eo) {
        const bool store = capture_ == kStore || capture_ == kStoreOnly;
        const bool dense = store && (denseKnown_ >= 0 ? denseKnown_ == 1 : captureDense());
        denseKnown_ = -1;
        capture_ = kNoCapture;
        if (!dense) { dropEdges(); dExtra_ = 0; return; }
        const int r0 = std::max(rmin_, 0), r1 = std::min(rmax_, H_ - 1);
        if (r1 < r0) { dropEdges(); dExtra_ = 0; return; }  // the block's decision, nothing in this band
        st.denseFills++;
        // Rows sampled: the touched ones, and with dExtra_ the line nearest the band in the rows beyond it.
        const int ra = r0 == 0 ? -dExtra_ : r0, rb = r1 == H_ - 1 ? r1 + dExtra_ : r1;

        if (dMerged_) sortByLine(mEdges_);
        else sortByLine(dEdges_);
        const int W = W_;
        const size_t rowLen = size_t(W) + 1, nrows = size_t(rb - ra + 1);
        dU_.assign(rowLen * nrows, 0u);
        dP_.assign(rowLen * nrows, 0u);
        dV_.resize(rowLen);
        dFlag_.assign(rowLen * nrows, 0);
        size_t nlive = 0;  // live edges are kept in place, in the front of dEdges_ already read
        // Keys: x in fixed point (kDenseShift fraction bits), shifted left by one with the direction in bit 0.
        const int keyBits = int(std::bit_width(uint32_t(W) << (kDenseShift + 1) | 1u));
        const int passes = (keyBits + 11) / 12, digit = (keyBits + passes - 1) / passes;
        const uint32_t dmask = (1u << digit) - 1;
        dCnt_.resize(size_t(passes) << digit);
        size_t next = 0;
        const float fix = float(1 << kDenseShift), xmax = float(W);
        for (int r = ra; r <= rb; ++r) {
            dRow_ = size_t(r - ra) * rowLen;
            uint32_t* U = &dU_[dRow_];
            uint64_t* P = &dP_[dRow_];
            uint8_t* F = &dFlag_[dRow_];
            const int k0 = r < 0 ? dLines_ - 1 : 0, k1 = r >= H_ ? 1 : dLines_;
            for (int k = k0; k < k1; ++k) {
                const int sl = r * dLines_ + k + dExtra_;
                // Live edges stay in place, in order; their crossings become keys, counted for every radix digit.
                std::fill(dCnt_.begin(), dCnt_.end(), 0u);
                uint32_t* cnt = dCnt_.data();
                size_t live = 0;
                auto scan = [&](auto& edges, auto&& start, auto&& put) {
                    auto* E = edges.data();
                    while (next < edges.size() && int(E[next].s0) <= sl) E[nlive++] = E[next++];
                    start();
                    for (size_t i = 0; i < nlive; ++i) {
                        const auto e = E[i];
                        const int ds = sl - int(e.s0);
                        if (ds >= int(e.n)) continue;
                        E[live] = e;
                        put(uint32_t(std::clamp(e.x + float(ds + int(e.skip)) * e.dx, 0.f, xmax) * fix), e, live++);
                    }
                };
                if (dMerged_) {
                    scan(mEdges_, [&] { dCross_.clear(); }, [&](uint32_t x, const MEdge& e, size_t) {
                        const MergedEdge& m = (*dMerged_)[e.place];
                        const uint32_t with = uint32_t((int64_t(m.uses) + m.net) / 2), against = m.uses - with;
                        dCross_.push_back(e.up ? Cross{x, against, with} : Cross{x, with, against});
                    });
                } else {
                    uint32_t* keys = nullptr;
                    scan(dEdges_, [&] { dK_.resize(nlive); keys = dK_.data(); }, [&](uint32_t x, const DEdge& e, size_t at) {
                        const uint32_t key = x << 1 | uint32_t(e.up);
                        keys[at] = key;
                        for (int p = 0; p < passes; ++p) cnt[(size_t(p) << digit) + ((key >> (p * digit)) & dmask)]++;
                    });
                }
                nlive = live;
                dK_.resize(live);
                if (!live) continue;
                dKs_.resize(live);
                if (dMerged_) std::sort(dCross_.begin(), dCross_.end(), [](const Cross& a, const Cross& b) { return a.x < b.x; });
                for (int p = 0; p < passes && !dMerged_; ++p) {  // LSD radix sort; the result ends in dK_
                    uint32_t* c = cnt + (size_t(p) << digit);
                    uint32_t sum = 0;
                    for (uint32_t i = 0; i <= dmask; ++i) { const uint32_t t = c[i]; c[i] = sum; sum += t; }
                    const int sh = p * digit;
                    uint32_t* out = dKs_.data();
                    for (uint32_t key : dK_) out[c[(key >> sh) & dmask]++] = key;
                    dK_.swap(dKs_);
                }
                // Per pixel, in fixed point: U, the length where the fill rule holds; P, the length weighted by
                // |winding| (what area accumulation integrates); flags of the windings seen.
                int w = 0;
                uint32_t pos = 0;
                uint8_t f = 0;
                uint32_t in = 0, aw = 0;  // in: all ones where the rule holds
                auto cross = [&](uint32_t x, int by) {
                    const uint32_t pa = pos >> kDenseShift, pb = x > pos ? (x - 1) >> kDenseShift : pa;
                    if (pa == pb) {  // the usual case: no branch on the winding
                        const uint32_t len = x - pos;
                        U[pa] += len & in;
                        P[pa] += uint64_t(len) * aw;
                        F[pa] |= f;
                    } else if (w != 0) {
                        coverSpan(pos, x, in, aw, f);
                    }
                    pos = x;
                    w += by;
                    aw = uint32_t(w < 0 ? -w : w);
                    f = uint8_t((w > 0 ? 1 : 0) | (w < 0 ? 2 : 0) | (aw >= 2 ? 4 : 0));
                    in = (eo ? (w & 1) != 0 : w != 0) ? ~0u : 0u;
                };
                if (dMerged_) {
                    for (size_t i = 0; i < dCross_.size();) {
                        // Edges at one place cross one by one, those that wind down first: the pixel is flagged with
                        // every winding on the way, as when each edge is there itself.
                        const uint32_t x = dCross_[i].x;
                        int64_t down = 0, up = 0;
                        for (; i < dCross_.size() && dCross_[i].x == x; ++i) down += dCross_[i].down, up += dCross_[i].up;
                        const int64_t before = w, low = before - down, after = low + up;
                        cross(x, int(up - down));
                        // On the way: before - 1 .. low, then low + 1 .. after - 1 (what it ends at shows by itself).
                        if (down + up > 1) {
                            const int64_t hi = std::max(down ? before - 1 : low + 1, up > 1 || !down ? after - 1 : low);
                            const int64_t lo = down ? low : low + 1;
                            F[x >> kDenseShift] |= uint8_t((hi > 0 ? 1 : 0) | (lo < 0 ? 2 : 0) | (hi >= 2 || lo <= -2 ? 4 : 0));
                        }
                    }
                } else
                    for (uint32_t key : dK_) cross(key >> 1, (key & 1) ? 1 : -1);
                const uint32_t end = uint32_t(W) << kDenseShift;
                if (w != 0 && pos < end) coverSpan(pos, end, in, aw, f);
            }
        }
        // Where pieces overlapped (|winding| > 1), the accumulated area integrates |winding|: scale it by the share
        // of that the sample lines found covered, U / P. Sampling only measures the overlap; edges keep their exact
        // coverage. Where both signs met, area accumulation cancelled them: U is used directly. Both signs also
        // meet in a pixel whose row saw one sign and the row above or below the other in that column: the
        // boundary between them can fall between two rows' sample lines.
        const float unit = 1.f / float(dLines_ << kDenseShift);
        const bool sparse = dLines_ != kDenseLines;
        settleDeep();
        for (int r = r0; r <= r1; ++r) {
            const size_t base = size_t(r - ra) * rowLen;
            const uint8_t* F = &dFlag_[base];
            const uint8_t* Fa = r > ra ? F - rowLen : nullptr;
            const uint8_t* Fb = r < rb ? F + rowLen : nullptr;
            float* row = &acc_[size_t(r) * S_];
            float v = 0;
            for (int x = 0; x < W; ++x) { v += row[x]; dV_[size_t(x)] = v; }
            for (int x = 0; x < W; ++x) {
                const uint8_t fl = F[x];
                if (!fl) continue;
                const bool both = (fl & 3) == 3 || (!sparse && Fa && ((fl | Fa[x]) & 3) == 3) || (!sparse && Fb && ((fl | Fb[x]) & 3) == 3);
                if ((fl & 4) || both) {
                    const float vx = dV_[size_t(x)];
                    const uint32_t ux = dU_[base + size_t(x)];
                    const uint64_t px = dP_[base + size_t(x)];
                    if (sparse && !both && double(px) < double(ux) * (1 + kLeastOverlap)) continue;
                    float u;
                    if (both || px == 0) u = float(ux) * unit;
                    else u = std::min(1.f, std::fabs(vx) * float(double(ux) / double(px)));
                    if (std::fabs(std::min(1.f, u) - coverage(vx, eo)) >= kMinCov) {
                        const float delta = u - vx;
                        row[x] += delta;
                        row[x + 1] -= delta;
                        mark(r, x, x + 1);
                    }
                }
            }
        }
        dExtra_ = 0;
    }

    // 'inside': every point lies inside the band's width (insideWidth), so edges skip line()'s clipping.
    // 'chords': flatten() would make one piece of every curve, its chord (see glyphCell).
    void emitFillRaw(const uint8_t* verbs, uint32_t nv, const float* pts, const Mat& M, bool inside = false,
                     bool chords = false) {
        if (chords && inside) return emitChords(verbs, nv, pts, M);
        if (inside) emitFillEdges<true>(verbs, nv, pts, M);
        else emitFillEdges<false>(verbs, nv, pts, M);
    }
    void emitChords(const uint8_t* verbs, uint32_t nv, const float* p, const Mat& M) {
        Pt start{0, 0}, cur{0, 0};
        bool open = false;
        auto closeSub = [&] {
            if (open && (cur.x != start.x || cur.y != start.y)) lineRaw(cur.x, cur.y, start.x, start.y);
            cur = start;
        };
        for (uint32_t i = 0; i < nv; ++i) {
            switch (Verb(verbs[i])) {
                case Verb::Move: closeSub(); start = cur = xf(M, p[0], p[1]); open = true; p += 2; break;
                case Verb::Line: { const Pt q = xf(M, p[0], p[1]); lineRaw(cur.x, cur.y, q.x, q.y); cur = q; p += 2; break; }
                case Verb::Cubic: { const Pt q = xf(M, p[4], p[5]); lineRaw(cur.x, cur.y, q.x, q.y); cur = q; p += 6; break; }
                case Verb::Close: closeSub(); break;
            }
        }
        closeSub();
    }
    template <bool kInside>
    void emitFillEdges(const uint8_t* verbs, uint32_t nv, const float* pts, const Mat& M) {
        Pt start{0, 0}, cur{0, 0};
        bool open = false;
        auto edge = [this](float x0, float y0, float x1, float y1) {
            if constexpr (kInside) lineRaw(x0, y0, x1, y1);
            else line(x0, y0, x1, y1);
        };
        auto closeSub = [&] {
            if (open && (cur.x != start.x || cur.y != start.y)) edge(cur.x, cur.y, start.x, start.y);
            cur = start;
        };
        walkRaw(
            verbs, nv, pts, M, 0,
            [&](Pt p) { closeSub(); start = cur = p; open = true; },
            [&](Pt p) { edge(cur.x, cur.y, p.x, p.y); cur = p; },
            [&] { closeSub(); });
        closeSub();
    }

    void quadSeg(Pt a, Pt b, float hw) {
        float dx = b.x - a.x, dy = b.y - a.y;
        float len = std::sqrt(dx * dx + dy * dy);
        if (len < 1e-6f) return;
        if (pen_) {  // pen space: the outline goes to the device through the pen's map
            piecesBad_ = true;
            float nx = -dy / len * hw, ny = dx / len * hw;
            penLine({a.x + nx, a.y + ny}, {a.x - nx, a.y - ny}); penLine({a.x - nx, a.y - ny}, {b.x - nx, b.y - ny});
            penLine({b.x - nx, b.y - ny}, {b.x + nx, b.y + ny}); penLine({b.x + nx, b.y + ny}, {a.x + nx, a.y + ny});
            return;
        }
        if (std::max(a.y, b.y) + hw <= Y0_ || std::min(a.y, b.y) - hw >= Y1_) return;
        if (std::max(a.x, b.x) + hw <= 0 || std::min(a.x, b.x) - hw >= W_) return;
        float nx = -dy / len * hw, ny = dx / len * hw;
        Pt A{a.x + nx, a.y + ny}, B{a.x - nx, a.y - ny}, C{b.x - nx, b.y - ny}, D{b.x + nx, b.y + ny};
        if (recPieces_) { const Pt q[4] = {A, B, C, D}; recordPiece(q, 4); }
        const float qx0 = std::min(std::min(A.x, B.x), std::min(C.x, D.x));
        const float qx1 = std::max(std::max(A.x, B.x), std::max(C.x, D.x));
        if (qx0 >= 0 && qx1 < float(W_) && std::isfinite(A.y + B.y + C.y + D.y)) {
            // inside the band's width: line() would clip nothing (lineRaw skips what is above or below the band)
            lineRaw(A.x, A.y, B.x, B.y); lineRaw(B.x, B.y, C.x, C.y);
            lineRaw(C.x, C.y, D.x, D.y); lineRaw(D.x, D.y, A.x, A.y);
            return;
        }
        line(A.x, A.y, B.x, B.y); line(B.x, B.y, C.x, C.y);
        line(C.x, C.y, D.x, D.y); line(D.x, D.y, A.x, A.y);
    }

    // Convex polygon with the orientation of the segment quads (positive shoelace sum), or nonzero union fails.
    LEYENDA_NOINLINE void polyPos(Pt* q, int n) {
        float area = 0, ymin = q[0].y, ymax = q[0].y;
        for (int i = 0; i < n; ++i) {
            const Pt &a = q[i], &b = q[(i + 1) % n];
            area += a.x * b.y - b.x * a.y;
            ymin = std::min(ymin, a.y); ymax = std::max(ymax, a.y);
        }
        if (area < 0) std::reverse(q, q + n);
        if (pen_) {
            piecesBad_ = true;
            for (int i = 0; i < n; ++i) penLine(q[i], q[(i + 1) % n]);
            return;
        }
        if (ymax <= Y0_ || ymin >= Y1_) return;
        if (recPieces_) recordPiece(q, n);
        for (int i = 0; i < n; ++i) line(q[i].x, q[i].y, q[(i + 1) % n].x, q[(i + 1) % n].y);
    }

    LEYENDA_NOINLINE void disc(Pt c, float r) {
        if (!pen_ && (c.y + r <= Y0_ || c.y - r >= Y1_ || c.x + r <= 0 || c.x - r >= W_)) return;
        Pt q[64];
        int n = r < 40.f ? std::clamp(int(std::max(r, 0.f) * 1.5f) + 4, 8, 64) : 64;
        // The polygon's vertices pushed out so that it covers the disc's area, pi r^2 (an inscribed n-gon covers
        // n/2 sin(2 pi / n) r^2: an octagon 10% less): small dots are mostly what they cover.
        static const auto kAreaFix = [] {
            std::array<float, 65> tab{};
            for (int k = 3; k <= 64; ++k) tab[size_t(k)] = float(std::sqrt(3.14159265358979 / (k / 2.0 * std::sin(6.28318530717959 / k))));
            return tab;
        }();
        const float rv = r * kAreaFix[size_t(n)];
        for (int i = 0; i < n; ++i) {
            float t = 6.2831853f * i / n;
            q[i] = {c.x + rv * std::cos(t), c.y + rv * std::sin(t)};
        }
        polyPos(q, n);
    }

    LEYENDA_NOINLINE void join(Pt p, Pt a, Pt b, float hw, const StrokeStyle& ss) {  // a -> p -> b
        float d1x = p.x - a.x, d1y = p.y - a.y, d2x = b.x - p.x, d2y = b.y - p.y;
        float l1 = std::sqrt(d1x * d1x + d1y * d1y), l2 = std::sqrt(d2x * d2x + d2y * d2y);
        if (l1 < 1e-6f || l2 < 1e-6f) return;
        if (!pen_ && (p.y + hw * ss.miter <= Y0_ || p.y - hw * ss.miter >= Y1_)) return;
        d1x /= l1; d1y /= l1; d2x /= l2; d2y /= l2;
        float cr = d1x * d2y - d1y * d2x;
        const float dot = d1x * d2x + d1y * d2y;
        // nearly straight on (flattened curves): the outer gap between the quads is < 0.2 px
        if (dot > 0 && hw * std::fabs(cr) < 0.2f) return;
        // Turning exactly back (the outer side is undefined): a round join is the half disc beyond the vertex;
        // a miter that long always passes the limit, and a bevel there has no area.
        if (dot < 0 && std::fabs(cr) < 1e-6f) {
            if (ss.join == 1) capAt(p, a, hw, 1);
            return;
        }
        float side = cr > 0 ? -1.f : 1.f;   // outer side
        float n1x = -d1y * side, n1y = d1x * side, n2x = -d2y * side, n2y = d2x * side;
        Pt q[4] = {p, {p.x + n1x * hw, p.y + n1y * hw}, {0, 0}, {p.x + n2x * hw, p.y + n2y * hw}};
        if (ss.join == 1) {  // fan on the outer side, segments by angle (flattened curves: a bevel)
            float a0 = std::atan2(n1y, n1x), a1 = std::atan2(n2y, n2x);
            float da = a1 - a0;
            while (da > 3.14159265f) da -= 6.2831853f;
            while (da < -3.14159265f) da += 6.2831853f;
            int segs = int(std::min(32.f, std::fabs(da) * std::sqrt(hw) * 0.8f));  // NaN and huge widths: 32
            if (segs >= 2) {
                Pt f[34];
                f[0] = p;
                for (int k = 0; k <= segs; ++k) {
                    float t = a0 + da * k / segs;
                    f[k + 1] = {p.x + hw * std::cos(t), p.y + hw * std::sin(t)};
                }
                polyPos(f, segs + 2);
                return;
            }
            Pt t[3] = {q[0], q[1], q[3]};
            polyPos(t, 3);
            return;
        }
        if (ss.join == 0) {
            // 1 + cos of the angle between the directions (and between the normals), as |d1 + d2|^2 / 2: exact
            // for the sharpest turns, whose miters are long. Miter length / line width = sqrt(2 / (1 + c)).
            const float sx = d1x + d2x, sy = d1y + d2y, c1 = 0.5f * (sx * sx + sy * sy);
            if (c1 > 0.f && 2.f <= ss.miter * ss.miter * c1) {
                float k = hw / c1;
                q[2] = {p.x + (n1x + n2x) * k, p.y + (n1y + n2y) * k};
                polyPos(q, 4);
                return;
            }
        }
        Pt t[3] = {q[0], q[1], q[3]};  // bevel
        polyPos(t, 3);
    }

    LEYENDA_NOINLINE void capAt(Pt e, Pt from, float hw, uint8_t cap) {  // end point e of a segment coming from 'from'
        float dx = e.x - from.x, dy = e.y - from.y, l = std::sqrt(dx * dx + dy * dy);
        if (l < 1e-6f || cap == 0) return;
        dx /= l; dy /= l;
        const int segs = std::clamp(int(2.5f * std::sqrt(hw)), 4, 32);  // round: hw 4: 5, 16: 10
        // The vertices between the two ends pushed out to R so that the fan covers the half disc's area,
        // pi/2 hw^2, as disc() does (the ends stay on the stroke's edges): with s = sin(pi / segs), the fan
        // covers s/2 (2 hw R + (segs - 2) R^2).
        static const auto kCapFix = [] {
            std::array<float, 33> tab{};
            for (int k = 2; k <= 32; ++k) {
                const double sn = std::sin(3.14159265358979 / k), a = (k - 2) * sn / 2, b = sn, c = -3.14159265358979 / 2;
                tab[size_t(k)] = float(a == 0 ? -c / b : (-b + std::sqrt(b * b - 4 * a * c)) / (2 * a));
            }
            return tab;
        }();
        const float R = hw * kCapFix[size_t(segs)];
        // How far the cap reaches from its end: a square's corners hw sqrt 2, a round fan's middle vertices R.
        const float reach = cap == 2 ? hw * 1.4143f : R;
        if (!pen_ && (e.y + reach <= Y0_ || e.y - reach >= Y1_ || e.x + reach <= 0 || e.x - reach >= W_)) return;
        if (cap == 2) { quadSeg(e, {e.x + dx * hw, e.y + dy * hw}, hw); return; }
        Pt f[34];  // round: half disc beyond the end
        float a0 = std::atan2(-dx, dy);  // from one normal through the direction (dx, dy) to the other
        for (int k = 0; k <= segs; ++k) {
            float t = a0 + 3.14159265f * k / segs;
            const float rk = k == 0 || k == segs ? hw : R;
            f[k] = {e.x + rk * std::cos(t), e.y + rk * std::sin(t)};
        }
        polyPos(f, segs + 1);
    }

    // dash: v is one dash of a dashed stroke rather than a whole subpath.
    void strokePoly(const std::vector<Pt>& v, bool closed, float hw, const StrokeStyle& ss = StrokeStyle{},
                    bool dash = false) {
        size_t n = v.size();
        if (n == 0) return;
        bool degenerate = true;
        for (size_t i = 1; i < n && degenerate; ++i) degenerate = v[i].x == v[0].x && v[i].y == v[0].y;
        // A zero-length subpath paints a disc with round caps and nothing with butt or square caps, whose
        // direction is undefined (ISO 32000 8.5.3.2). A zero-length dash is a dot of dotted lines with round and
        // square caps.
        if (degenerate) {
            if (hw == 0.5f * vpx_) hw *= dotScale_;  // widened to a pixel: the dot's own area (dotScale_)
            if (ss.cap == 1) disc(v[0], hw);
            else if (ss.cap == 2 && dash) { Pt q[4] = {{v[0].x - hw, v[0].y - hw}, {v[0].x + hw, v[0].y - hw}, {v[0].x + hw, v[0].y + hw}, {v[0].x - hw, v[0].y + hw}}; polyPos(q, 4); }
            return;
        }
        // Joins and caps at every width drawn as it is (ISO 32000 8.5.3.2); a line thinner than a pixel, drawn a
        // pixel wide, has none: what it paints is set by the thin-line policy. Even a 2 px line's caps are a
        // sixth of its ink on a 10 px tick, and a polyline of short segments loses its joins' area at every vertex.
        const bool wide = hw > 0.5f * vpx_;
        bool joins = wide;
        // a dash shorter than the line is wide is mostly its caps (dots of dotted lines), whatever its width
        bool caps = wide;
        if (!caps && dash && !closed) {
            float len = 0;
            for (size_t i = 0; i + 1 < n && len <= hw; ++i) len += std::hypot(v[i + 1].x - v[i].x, v[i + 1].y - v[i].y);
            caps = len <= hw;
        }
        // square caps: lengthen the first and last segment by hw (no extra geometry)
        Pt s0 = v[0], s1 = v[n - 1];
        bool square = !closed && ss.cap == 2 && caps;
        if (square) {
            auto ext = [&](Pt e, Pt from) {
                float dx = e.x - from.x, dy = e.y - from.y, l = std::sqrt(dx * dx + dy * dy);
                return l < 1e-6f ? e : Pt{e.x + dx / l * hw, e.y + dy / l * hw};
            };
            s0 = ext(v[0], v[1]);
            s1 = ext(v[n - 1], v[n - 2]);
        }
        for (size_t i = 0; i + 1 < n; ++i) {
            quadSeg(i == 0 ? s0 : v[i], i + 2 == n ? s1 : v[i + 1], hw);
            if (joins && i + 2 < n) join(v[i + 1], v[i], v[i + 2], hw, ss);
        }
        if (closed) {
            // A closing segment that goes back along the last one (a subpath of two points, m l h) would cover
            // the line a second time: area accumulation adds the two, and every edge pixel would count twice.
            size_t l = n - 2;
            while (l > 0 && v[l].x == v[n - 1].x && v[l].y == v[n - 1].y) --l;
            const bool retrace = v[l].x == v[0].x && v[l].y == v[0].y;
            if (!retrace) quadSeg(v[n - 1], v[0], hw);
            if (joins && n > 2) {
                join(v[n - 1], v[n - 2], v[0], hw, ss);
                join(v[0], v[n - 1], v[1], hw, ss);
            } else if (joins) {  // closed over two points: it turns back at both (joins there, not caps)
                join(v[1], v[0], v[0], hw, ss);
                join(v[0], v[1], v[1], hw, ss);
            }
        } else if (ss.cap == 1 && caps) {  // round caps
            size_t f = 1, l = n - 2;  // first/last distinct neighbours
            while (f + 1 < n && v[f].x == v[0].x && v[f].y == v[0].y) ++f;
            while (l > 0 && v[l].x == v[n - 1].x && v[l].y == v[n - 1].y) --l;
            capAt(v[0], v[f], hw, ss.cap);
            capAt(v[n - 1], v[l], hw, ss.cap);
        }
    }

    // A dash pattern at a scale: its lengths in device space, and where every subpath starts in it. The last few are
    // kept, since many strokes in a row share one and it may have thousands of lengths.
    struct DashDev {
        uint32_t dash = 0;
        float sc = 0;
        std::vector<float> len;
        float period = 0;  // the sum of len
        int first = 0;     // the dash or gap the phase falls in, and what is left of it
        float rem = 0;
    };
    std::array<DashDev, 4> dashDevs_;
    size_t dashNext_ = 0;
    const DashDev& dashDev(uint32_t dash, float sc) {
        for (const DashDev& e : dashDevs_)
            if (e.dash == dash && e.sc == sc) return e;
        DashDev& e = dashDevs_[dashNext_++ % dashDevs_.size()];
        const DashPattern& dp = pd_.dashes[dash - 1];
        const int n = int(dp.len.size());
        e.dash = dash;
        e.sc = sc;
        e.len.resize(dp.len.size());
        e.period = 0;
        for (size_t k = 0; k < dp.len.size(); ++k) e.period += e.len[k] = dp.len[k] * sc;
        e.first = 0;
        e.rem = 0;
        if (n == 0 || !(e.period > 0)) return e;
        float phase = std::fmod(dp.phase * sc, e.period);
        if (phase < 0) phase += e.period;
        int i = 0;
        float rem = e.len[0];
        // '>' keeps a zero-length first dash (a dot at the start of dotted lines)
        for (int g = 0; phase > rem && g < 4 * n; ++g) { phase -= rem; i = (i + 1) % n; rem = e.len[size_t(i)]; }
        e.first = i;
        e.rem = rem - phase;
        return e;
    }

    // Dashes along one polyline (device space; lengths already scaled). The pattern runs on across
    // vertices and restarts with each subpath; segments outside the band only advance the pattern.
    LEYENDA_NOINLINE void dashPoly(const std::vector<Pt>& v, bool closed, float hw, const StrokeStyle& ss, const DashDev& dd) {
        const std::vector<float>& len = dd.len;
        const float period = dd.period;
        const int n = int(len.size());
        if (v.size() < 2 || n == 0 || !(period > 0)) return;
        int i = dd.first;
        float rem = dd.rem;
        bool on = (i & 1) == 0;
        dash_.clear();
        if (on) dash_.push_back(v[0]);
        const float m = ss.reach(hw);
        float bx0 = 0, bx1 = float(W_), by0 = float(Y0_), by1 = float(Y1_);
        if (pen_) {  // the band's rectangle in pen space: the box of its corners
            const Pt k[4] = {penInv({0, float(Y0_)}), penInv({float(W_), float(Y0_)}), penInv({0, float(Y1_)}), penInv({float(W_), float(Y1_)})};
            bx0 = bx1 = k[0].x; by0 = by1 = k[0].y;
            for (const Pt& q : k) { bx0 = std::min(bx0, q.x); bx1 = std::max(bx1, q.x); by0 = std::min(by0, q.y); by1 = std::max(by1, q.y); }
        }
        // Along a segment of length L the pattern changes at e(q, j) = rem + q * period + pre[j] (j < n): pre[j]
        // sums the j elements after element i. Every position comes from that formula, whatever part of the
        // segment is visible, so that each band (and band height) cuts the same dashes; dash ends are those
        // points or the polyline's vertices, never the band's edges. A change at exactly L happens in the next
        // segment.
        dashPre_.resize(size_t(n));
        float* const pre = dashPre_.data();
        int known = 0;  // pre[0 .. known] are set: a segment shorter than the pattern needs few of them
        auto at = [&](int q, int j) {
            for (; known < j; ++known) pre[known + 1] = pre[known] + len[size_t((i + known + 1) % n)];
            return rem + float(q) * period + pre[j];
        };
        auto first = [&](float x, int& q, int& j) {  // the first change at or after x
            q = 0;
            if (x > rem) q = int(std::clamp(std::floor((x - rem) / period) - 1.f, 0.f, 1e9f));
            j = 0;
            for (int g = 0; at(q, j) < x && g < 4 * n + 8; ++g) if (++j == n) { j = 0; ++q; }
        };
        // Every dash is stroked as its whole polyline, from its own start to its own end (a change or a vertex),
        // however much of it is visible: cut at the band, its end segments would point a hair differently.
        auto seg = [&](Pt a, Pt b, float c0, float c1) {  // [c0, c1]: the part that may be visible (c0 > c1: none)
            float dx = b.x - a.x, dy = b.y - a.y, L = std::sqrt(dx * dx + dy * dy);
            if (!(L > rem)) {  // no change before b: the dash or gap goes on
                rem -= L;
                if (on) dash_.push_back(b);
                return;
            }
            pre[0] = 0;
            known = 0;
            const bool on0 = on;
            auto onAfter = [&](int j) { return on0 != ((j & 1) == 0); };  // n is even: q does not matter
            auto pt = [&](float e) { return Pt{a.x + dx * (e / L), a.y + dy * (e / L)}; };
            auto endOpen = [&] {  // the dash open at a ends at the first change
                if (on0 && !dash_.empty()) {
                    dash_.push_back(pt(at(0, 0)));
                    strokePoly(dash_, false, hw, ss, true);
                }
                dash_.clear();
            };
            int q = 0, j = 0;
            if (c0 <= c1) {
                first(c0, q, j);
                if (q > 0 || j > 0) {  // changes before the visible part
                    const int pq = j > 0 ? q : q - 1, pj = j > 0 ? j - 1 : n - 1;
                    endOpen();
                    on = onAfter(pj);
                    if (on) dash_.push_back(pt(at(pq, pj)));
                }
                for (int g = 0; g < (1 << 20); ++g) {
                    const float e = at(q, j);
                    if (!(e < L)) break;
                    const Pt pe = pt(e);
                    if (on) { dash_.push_back(pe); strokePoly(dash_, false, hw, ss, true); dash_.clear(); }
                    else { dash_.clear(); dash_.push_back(pe); }
                    on = onAfter(j);
                    if (e > c1) break;  // past the visible part
                    if (++j == n) { j = 0; ++q; }
                }
            }
            int q2, j2;
            first(L, q2, j2);  // the state at b, from the formula alone
            const int pq2 = j2 > 0 ? q2 : q2 - 1, pj2 = j2 > 0 ? j2 - 1 : n - 1;
            const bool skipped = c0 > c1 || (at(q, j) < L && !(q == pq2 && j == pj2));
            if (skipped) {  // changes not drawn (unseen): the dash open at b starts at the last of them
                if (c0 > c1) endOpen();
                dash_.clear();
                if (onAfter(pj2)) dash_.push_back(pt(at(pq2, pj2)));
            }
            on = onAfter(pj2);
            rem = at(q2, j2) - L;
            i = (i + 1 + pj2) % n;
            if (on) dash_.push_back(b);
        };
        // Clip each segment to the band rectangle (Liang-Barsky), grown by the reach of joins: only changes
        // near the visible part are drawn, so a huge segment with a fine pattern costs dashes there only.
        auto clipped = [&](Pt a, Pt b) {
            float t0 = 0, t1 = 1, dx = b.x - a.x, dy = b.y - a.y;
            auto edge = [&](float p, float q) {  // p * t <= q
                if (p == 0) return q >= 0;
                float r = q / p;
                if (p < 0) { if (r > t1) return false; t0 = std::max(t0, r); }
                else { if (r < t0) return false; t1 = std::min(t1, r); }
                return true;
            };
            const float L = std::sqrt(dx * dx + dy * dy);
            if (!edge(-dx, a.x - (bx0 - m)) || !edge(dx, bx1 + m - a.x) || !edge(-dy, a.y - (by0 - m)) || !edge(dy, by1 + m - a.y))
                seg(a, b, 1.f, 0.f);  // fully outside: advance only
            else
                seg(a, b, t0 > 0 ? t0 * L : 0.f, t1 < 1 ? t1 * L : L);
        };
        for (size_t k = 0; k + 1 < v.size(); ++k) clipped(v[k], v[k + 1]);
        if (closed) clipped(v.back(), v[0]);
        if (on && !dash_.empty()) strokePoly(dash_, false, hw, ss, true);
        dash_.clear();
    }

    std::vector<float> dashPre_;

    // Elliptical pen (a stroke under a non-uniform transform): the stroke is built in pen space, where the pen
    // is round, and its outline mapped to the device by pen_ (determinant > 0, so outlines keep their
    // orientation). penMax_: the map's largest stretch.
    bool pen_ = false;
    float pnA_ = 1, pnB_ = 0, pnC_ = 0, pnD_ = 1, ia_ = 1, ib_ = 0, ic_ = 0, id_ = 1, penMax_ = 1;
    Pt penInv(Pt q) const { return {ia_ * q.x + ic_ * q.y, ib_ * q.x + id_ * q.y}; }
    void penLine(Pt a, Pt b) {
        line(pnA_ * a.x + pnC_ * a.y, pnB_ * a.x + pnD_ * a.y, pnA_ * b.x + pnC_ * b.y, pnB_ * b.x + pnD_ * b.y);
    }
    // Sets the pen for a paint's stroke drawn through M (the paint's own pen, and M's when M itself is not
    // uniform, as in a pattern cell under a skewed pattern matrix); false when the pen is near round.
    bool setPen(const Paint& p, const Mat& M) {
        pen_ = false;
        static constexpr std::array<float, 4> kRound{1, 0, 0, 1};
        const std::array<float, 4>& n = p.pen && p.pen <= pd_.pens.size() ? pd_.pens[p.pen - 1] : kRound;
        const double m = M.scale();
        if (!(m > 0)) return false;
        // device = M (linear) . pen, over M's own scale: a pure rotation and scale of M leave it unchanged
        double a = (M.a * n[0] + M.c * n[1]) / m, b = (M.b * n[0] + M.d * n[1]) / m;
        double c = (M.a * n[2] + M.c * n[3]) / m, d = (M.b * n[2] + M.d * n[3]) / m;
        if (a * d - b * c < 0) { c = -c; d = -d; }  // mirrored: the round pen does not mind a reflection first
        const double det = a * d - b * c;
        if (!(det > 1e-9) || !std::isfinite(det)) return false;
        const double s2 = a * a + b * b + c * c + d * d, r = std::sqrt(std::max(0.0, s2 * s2 - 4 * det * det));
        const double hi = std::sqrt((s2 + r) / 2), lo = std::sqrt(std::max(0.0, (s2 - r) / 2));
        if (!(hi > lo * 1.02)) return false;  // as round as makes no difference
        penMax_ = float(hi);
        pnA_ = float(a); pnB_ = float(b); pnC_ = float(c); pnD_ = float(d);
        ia_ = float(d / det); ib_ = float(-b / det); ic_ = float(-c / det); id_ = float(a / det);
        pen_ = true;
        return true;
    }

    void emitStroke(const DL& d, const Cmd& c, const Mat& M, float hw, const StrokeStyle& ss = StrokeStyle{},
                    const DashDev* dash = nullptr) {
        poly_.clear();
        strokeLen_ = 0;
        bool seg = false;  // the subpath has a segment (a lone moveto, or the point left by closepath, draws nothing)
        auto flush = [&](bool closed) {
            if (seg) {
                if (pen_)
                    for (Pt& q : poly_) q = penInv(q);
                if (dash) dashPoly(poly_, closed, hw, ss, *dash);
                else strokePoly(poly_, closed, hw, ss);
                if (perSub_ && capture_ != kMeasure) composite(false, subColor_, subAlpha_);
            }
            poly_.clear();
            seg = false;
        };
        // A chord would change where the joins at its ends point and, under a dash pattern, the length along
        // the path, hence where every later dash falls: dashed curves are always flattened.
        const float reach = ss.reach(hw) * (pen_ ? penMax_ : 1.f);
        walk(
            d, c, M, reach, dash ? std::numeric_limits<float>::infinity() : reach,
            [&](Pt p) { flush(false); poly_.push_back(p); },
            [&](Pt p) {
                seg = true;
                // micro-segments (< 1/64 px) carry no direction, only noise for the joins: skip them
                if (poly_.empty() || std::fabs(p.x - poly_.back().x) + std::fabs(p.y - poly_.back().y) >= 1.f / 64) {
                    if (!poly_.empty()) {
                        const Pt q = poly_.back();
                        if (std::max(p.y, q.y) >= Y0_ - 2 && std::min(p.y, q.y) <= Y1_ + 2)  // segments in this band
                            strokeLen_ += std::hypot(p.x - q.x, p.y - q.y);
                    }
                    poly_.push_back(p);
                }
            },
            [&] {
                Pt s = poly_.empty() ? Pt{0, 0} : poly_.front();
                seg = seg || !poly_.empty();  // closepath is a segment back to the start (a closed point is a dot)
                // A subpath that already came back to its start (glyph outlines do) closes with no segment: the
                // join there is between its last real segment and its first, not with a zero-length one.
                if (poly_.size() > 2 && std::fabs(poly_.back().x - s.x) + std::fabs(poly_.back().y - s.y) < 1.f / 64)
                    poly_.pop_back();
                flush(true);
                poly_.push_back(s);
            });
        flush(false);
    }

    // Decisions that look at how a path covers its surroundings (dense outlines, thin-line opacity) are taken
    // over blocks of kDecideRows page rows (see bandEnd), and a band smaller than its block measures over the
    // whole block.
    int denseKnown_ = -1;  // -1: densify decides from the capture; else the block's decision
    int blockY0() const { return Y0_ - Y0_ % kDecideRows; }
    int blockY1() const { return std::min(blockY0() + kDecideRows, pageH_); }
    bool wholeBlock() const { return Y0_ == blockY0() && Y1_ == blockY1(); }
    // Emits through 'emit' over the band's whole block, totalling crossings and stroke length without
    // accumulating; returns whether the outline is dense there (meaningful for kDenseMinVerbs verbs or more).

    // A guess (it only orders the passes): more verbs than twice the device pixels of the path's box.
    bool likelyDense(const DL& d, const Cmd& c, const Mat& M) const {
        if (!validBox(d.box(c))) return false;
        const DevBox b = xfBox(M, d.box(c));
        const double area = std::max(1.0, double(b.x1 - b.x0)) * std::max(1.0, double(b.y1 - b.y0));
        return double(c.b) >= 2.0 * area;
    }

    template <class F>
    bool measure(float least, F&& emit) {
        const int y0 = Y0_, y1 = Y1_, h = H_, r0 = rmin_, r1 = rmax_;
        Y0_ = blockY0(); Y1_ = blockY1(); H_ = Y1_ - Y0_;
        rmin_ = H_; rmax_ = -1;
        capture_ = kMeasure;
        dropEdges();
        capLo_ = 1e30; capHi_ = -1e30; capDy_ = 0;
        emit();
        const bool dense = captureDense(least);
        Y0_ = y0; Y1_ = y1; H_ = h; rmin_ = r0; rmax_ = r1;
        capture_ = kNoCapture;
        return dense;
    }

    // Fast path kFastCrossingPath (fast_needles.h): a nonzero fill of very many needles, drawn as their union, with
    // its other loops drawn here by the general path. False, having drawn nothing, when it does not fit.
    NeedleRowScratch needleScratch_;
    std::shared_ptr<const NeedleSet> needleSet(const DL& d, const Cmd& c, const Mat& M) {
        std::lock_guard<std::mutex> lk(needleShare_->mu);
        for (const NeedleShare::Entry& e : needleShare_->entries)
            if (e.d == &d && e.c == &c && std::memcmp(&e.m, &M, sizeof(Mat)) == 0) return e.s;
        const PathData pd = pathOf(d, c, M, -1.f);  // the whole path
        auto s = std::make_shared<NeedleSet>();
        std::shared_ptr<const NeedleSet> r;
        if (buildNeedles(pd.verbs, pd.nv, pd.pts, M, *s)) r = std::move(s);
        needleShare_->entries.push_back({&d, &c, M, r});
        if (needleShare_->entries.size() > NeedleShare::kMax) needleShare_->entries.erase(needleShare_->entries.begin());
        return r;
    }
    bool needleFill(const DL& d, const Cmd& c, const Mat& M) {
        if (!(opt_.fastPaths & kFastCrossingPath) || !needleShare_ || c.b < kDenseMinVerbs || (c.flags & kEvenOdd) ||
            vpx_ != 1.f || pen_ || sampling_ || maskOut_ || opposite_ || forceDense_)
            return false;
        const std::shared_ptr<const NeedleSet> set = needleSet(d, c, M);
        if (!set) return false;
        if (!set->restVerbs.empty()) {
            const uint32_t n = uint32_t(set->restVerbs.size());
            startCapture(n);
            emitFillRaw(set->restVerbs.data(), n, set->restPts.data(), M);
            if (captureDense()) {
                startCapture(n, kStoreOnly);
                emitFillRaw(set->restVerbs.data(), n, set->restPts.data(), M);
            }
            densify(false);
        }
        settleDeep();
        st.needleFills++;
        needleRows(*set, Y0_, Y1_, W_, needleScratch_, [&](int y, const float* open, int x0, int x1) {
            const int r = y - Y0_;
            x1 = std::min(x1, W_ - 1);
            if (x0 > x1) return;
            float* row = &acc_[size_t(r) * S_];
            float v = 0;
            for (int x = 0; x < x0; ++x) v += row[x];
            float prev = 0;
            for (int x = x0; x <= x1; ++x) {
                const float orig = row[x];
                v += orig;
                // the coverage the rest leaves (either sign: its outlines may turn either way) and the needles'
                const float av = std::fabs(v);
                const float dlt = av >= 1.f ? 0.f : std::copysign(1.f - open[x] * (1.f - av), v) - v;
                row[x] = orig + (dlt - prev);
                prev = dlt;
            }
            row[x1 + 1] -= prev;
            mark(r, x0, x1 + 1);
            rmin_ = std::min(rmin_, r);
            rmax_ = std::max(rmax_, r);
        });
        return true;
    }

    // As measure, over every page row the path's box reaches instead of the band's block: one decision for the
    // whole path, the same in every band (decided block by block, a stroke near the threshold was drawn one way
    // in one block and the other way in the next, with a seam between them).
    template <class F>
    bool measureWhole(const DL& d, const Cmd& c, const Mat& M, float pad, F&& emit) {
        if (!validBox(d.box(c))) return false;
        const DevBox b = xfBox(M, d.box(c));
        const int y0 = Y0_, y1 = Y1_, h = H_, r0 = rmin_, r1 = rmax_;
        Y0_ = std::max(0, int(std::floor(b.y0 - pad)));
        Y1_ = std::max(Y0_ + 1, int(std::min(double(pageH_), std::ceil(double(b.y1) + pad))));
        H_ = Y1_ - Y0_;
        rmin_ = H_; rmax_ = -1;
        capture_ = kMeasure;
        dropEdges();
        capLo_ = 1e30; capHi_ = -1e30; capDy_ = 0;
        emit();
        bool dense = false;
        if (capDy_ > 0 && rmax_ >= rmin_) {
            const int a = std::max(rmin_, 0), z = std::min(rmax_, H_ - 1);
            const double width = std::clamp(capHi_, 0.0, double(W_)) - std::clamp(capLo_, 0.0, double(W_));
            dense = z >= a && capDy_ >= kDenseCrossings * std::max(1.0, width) * double(z - a + 1);
            // Or, widened to a pixel, its lines would cover the area it spans once over: they would overlap and
            // their union would lose the ink the lines add up to. At its true width the union is the geometry's.
            dense = dense || (z >= a && strokeLen_ >= kWideOverlap * std::max(1.0, width) * double(z - a + 1));
        }
        Y0_ = y0; Y1_ = y1; H_ = h; rmin_ = r0; rmax_ = r1;
        capture_ = kNoCapture;
        return dense;
    }

    void path(const DL& d, const Cmd& c, const Mat& M, float sc) {
        const Paint& p = (*paints_)[c.paint];
        if (clips_.back().x0 >= clips_.back().x1 || clips_.back().y0 >= clips_.back().y1) return;
        ensureMask(int(clips_.size()) - 1);
        st.pathsDrawn++;
        if ((c.flags & kFill) && ((p.fill >> 24) || knocking())) {
            combining_ = wantSamples(p.fillShade != 0) && !(loneNow_ && clips_.back().mask < 0);  // alone: the plain blend
            sampling_ = ((combining_ && !loneNow_) || maskOut_) && c.b < kDenseMinVerbs;  // outlines of thousands of pieces: costly, gain little
            opposite_ = (c.flags & kOpposite) != 0;
            if (needleFill(d, c, M)) {
            } else if (!p.fillShade && coverFill(d, c, M)) {  // fast path kFastCoverRows: composite() draws the rows covered whole
            } else if (wholeBlock() || c.b < kDenseMinVerbs) {
                startCapture(c.b);
                emitFill(d, c, M);
                if (captureDense(kFillCrossings)) {
                    dLines_ = capMean_ < kDenseCrossings ? kSparseLines : kDenseLines;
                    startCapture(c.b, kStoreOnly);
                    emitFill(d, c, M);
                    denseKnown_ = 1;
                }
                densify((c.flags & kEvenOdd) != 0);
            } else {
                const bool dense = measure(kFillCrossings, [&] { emitFill(d, c, M); });
                dLines_ = dense && capMean_ < kDenseCrossings ? kSparseLines : kDenseLines;
                startCapture(c.b, dense ? kStore : kNoCapture);
                denseKnown_ = dense;
                emitFill(d, c, M);
                densify((c.flags & kEvenOdd) != 0);
            }
            dLines_ = kDenseLines;
            opposite_ = false;
            if (p.fillShade) { shade_ = prepShade(p.fillShade, M); if (!shade_) { discard(); return; } }
            composite((c.flags & kEvenOdd) != 0, p.fill, 1.f);
            sampling_ = combining_ = false;
            shade_ = nullptr;
        }
        if ((c.flags & kStroke) && ((p.stroke >> 24) || knocking())) {
            // wdev in device pixels; vpx_ band pixels make one (more than one in a tile standing for a few pixels)
            float wdev = p.width * sc / vpx_, hw = 0.5f * vpx_, alpha = 1.f;
            if (!(p.width > 0.f) && opt_.hairline > 0.f && !thinFull_) wdev = opt_.hairline;
            // In a texture whose samples are kept, a line at least a texel wide is drawn as it is, as a wide one:
            // a point takes its samples, which widened to a point it would not have.
            const float wtrue = wdev;
            if (maskOut_ && wdev < 1.f && p.width * sc >= 1.f) wdev = 1.f;
            combining_ = wantSamples(p.strokeShade != 0) && !(loneNow_ && clips_.back().mask < 0);  // alone: the plain blend
            sampling_ = ((combining_ && !loneNow_) || maskOut_) && wdev >= 1.f && c.b < kDenseMinVerbs;  // drawn wider: samples of no use
            if (wdev >= 1.f) hw = wtrue * 0.5f * vpx_;
            else if (wdev > 0.f && !thinFull_) alpha = wdev;
            // A dot widened to a pixel at that opacity would carry wdev times its ink, not wdev squared (an area,
            // where a line's is a length): its disc shrinks to keep the dot's own area.
            dotScale_ = wdev > 0.f && wdev < 1.f && !thinFull_ ? std::sqrt(wdev) : 1.f;
            StrokeStyle ss{p.cap, p.join, p.miter};
            if ((opt_.fastPaths & kFastStrokeLattice) && strokeLattice(d, c, M, p, wdev)) {
                sampling_ = combining_ = false;
                return;
            }
            if (wdev >= 1.f) setPen(p, M);  // thinner lines keep the round pen: their shape does not show
            const DashDev* dash = nullptr;
            if (p.dash && p.dash <= pd_.dashes.size()) {
                const DashPattern& dp = pd_.dashes[p.dash - 1];
                const float period = dp.period;
                // dashes visible: generate them in device space (a period of 2 px computed from units and the scale
                // may come out a rounding error short of it)
                if (period * sc >= 2.f * vpx_ * (1.f - 1e-4f)) {
                    dash = &dashDev(p.dash, sc);
                } else if (period > 0) {  // sub-2-px period: solid at the coverage of the dashes with their caps
                    alpha *= fineDashCoverage(d, c, M, dp, sc, p.width, p.cap, meanCoverage(p));
                }
            }
            if (!dash && wdev >= 1.f && !pen_ && !p.strokeShade && coverStroke(d, c, M, hw, p.cap)) {
                // fast path kFastCoverRows: one segment whose outline covers the clip's rows whole
                composite(false, p.stroke, 1.f, alpha);
                dotScale_ = 1.f;
                sampling_ = combining_ = false;
                return;
            }
            const bool thin = wdev < 1.f && thinFull_ && validBox(d.box(c));
            recPieces_ = opt_.exactOverlaps && wdev >= 1.f && c.b < kDenseMinVerbs;
            piecesBad_ = false;
            // Lines thinner than a pixel drawn by their coverage are widened to a pixel at that opacity: as one
            // union, lines packed side by side (thick rules made of hairlines, hatching) would keep the opacity of
            // one. Each subpath is composited on its own instead, so that they add up as their areas do; a
            // subpath keeps its union (its joins overlap its segments). Not where shapes replace each other.
            perSub_ = !thinFull_ && wdev > 0.f && wdev < 1.f && c.b < kDenseMinVerbs && !p.strokeShade &&
                      mode_ == kBlendNormal && !knocking();
            if (perSub_) {
                subColor_ = p.stroke;
                subAlpha_ = alpha;
                wideOp_ = true;
            }
            // Widened to a pixel, a subpath that comes back over its own pixels (a wavy or tiny closed line) would
            // count those pixels once, and drawn at its true width its overlapping pieces would add up: such a
            // stroke is drawn as one union at its true width, as a dense one is, whatever its number of verbs.
            // Only where the page asks for coverage: tiles drawn by coverage under the 1 px policy keep their lines.
            // A single segment (two verbs) never comes back.
            if ((!opt_.thinFull || pointTex_) && wdev > 0.f && wdev < 1.f && c.b > 2 && c.b < kDenseMinVerbs && !(c.flags & kChunked) && !dash &&
                comesBack(d, c, M)) {
                forceDense_ = true;
                if (perSub_) { perSub_ = false; wideOp_ = false; }
            }
            // Whether a thin stroke of many verbs is dense is decided once, over the whole stroke (a pass that
            // accumulates nothing), the same in every band and block.
            // By coverage only: both ways give the stroke's own ink there, so the choice changes no look. Under the
            // 1 px policy the two ways look different, and which a stroke takes is the policy's (block by block).
            const bool thinMany = !thinFull_ && wdev > 0.f && wdev < 1.f && c.b >= kDenseMinVerbs &&
                                  W_ < (1 << (30 - kDenseShift)) && !forceDense_;
            bool strokeDense = false;
            if (thinMany) {
                auto decide = [&] { return measureWhole(d, c, M, hw + 2.f, [&] { emitStroke(d, c, M, hw, ss, dash); }); };
                if (denseShare_ && tileDepth_ == 0) {  // once for the page
                    const DenseShare::Key key{&c, {M.a, M.b, M.c, M.d, M.e, M.f}, hw};
                    std::promise<bool> mine;
                    std::shared_future<bool> f;
                    bool first = false;
                    {
                        std::lock_guard<std::mutex> lk(denseShare_->mu);
                        auto [it, added] = denseShare_->dense.try_emplace(key);
                        if (added) it->second = mine.get_future().share(), first = true;
                        f = it->second;
                    }
                    if (first) mine.set_value(decide());
                    strokeDense = f.get();
                } else {
                    strokeDense = decide();
                }
            }
            // Otherwise a line likely dense is measured first over the block (a pass that accumulates nothing), so
            // that a dense one is not also drawn widened only to be thrown away; the decision is the same either way.
            const bool tryDense = wholeBlock() &&
                                  (thinMany ? strokeDense
                                            : wdev > 0.f && wdev < 1.f && c.b >= kDenseMinVerbs &&
                                                  W_ < (1 << (30 - kDenseShift)) && !forceDense_ && likelyDense(d, c, M) &&
                                                  measure(kDenseCrossings, [&] { emitStroke(d, c, M, hw, ss, dash); }));
            if (forceDense_) {  // known before drawing: drawn once, at its true width, and unioned
                hw = wdev * 0.5f * vpx_;
                sampling_ = (combining_ && !loneNow_) || maskOut_;
                alpha /= wdev;
                startCapture(c.b, kStore);
                denseKnown_ = 1;
                emitStroke(d, c, M, hw, ss, dash);
            } else if (tryDense) {  // measured dense: the decision stands for the edges at the true width too
                discard();
                startCapture(c.b, kStore);
                denseKnown_ = 1;
                hw = wdev * 0.5f * vpx_;
                sampling_ = ((combining_ && !loneNow_) || maskOut_) && c.b < kDenseMinVerbs;
                if (!thinFull_) alpha /= wdev;
                emitStroke(d, c, M, hw, ss, dash);
            } else if (wholeBlock()) {
                startCapture(c.b);
                emitStroke(d, c, M, hw, ss, dash);
                if (wdev > 0.f && wdev < 1.f && !thinMany && captureDense()) {
                    // Lines this packed are drawn at their true width and unioned: widened to a pixel, they would
                    // merge into a solid area. Unioned whatever the edges at that width measure: thinner, they
                    // cross fewer rows, and left to area accumulation, lines over each other would add up.
                    discard();
                    startCapture(c.b, kStore);
                    denseKnown_ = 1;
                    hw = wdev * 0.5f * vpx_;
                    sampling_ = ((combining_ && !loneNow_) || maskOut_) && c.b < kDenseMinVerbs;
                    if (!thinFull_) alpha /= wdev;  // the width is in the geometry now, not in the opacity
                    emitStroke(d, c, M, hw, ss, dash);
                } else if (!thinMany && captureDense()) {  // a thin one: decided above, for the whole stroke
                    startCapture(c.b, kStoreOnly);
                    emitStroke(d, c, M, hw, ss, dash);
                } else if (thin) {
                    const DevBox bb = xfBox(M, d.box(c));
                    alpha *= std::min(thinBoost(strokeLen_, bb, wdev), denBoost(bb, wdev));
                }
            } else {  // the same decisions, measured over the block
                const bool many = (c.b >= kDenseMinVerbs || forceDense_) && W_ < (1 << (30 - kDenseShift));
                bool dense = false;
                float len = 0;
                if (many || (thin && thinArea(xfBox(M, d.box(c))) >= kThinMinArea)) {
                    dense = measure(kDenseCrossings, [&] { emitStroke(d, c, M, hw, ss, dash); }) && many;
                    len = strokeLen_;
                }
                if (thinMany) dense = strokeDense;
                if (dense && wdev > 0.f && wdev < 1.f) {
                    hw = wdev * 0.5f * vpx_;
                    sampling_ = ((combining_ && !loneNow_) || maskOut_) && c.b < kDenseMinVerbs;
                    if (!thinFull_) alpha /= wdev;
                    if (!thinMany) dense = measure(kDenseCrossings, [&] { emitStroke(d, c, M, hw, ss, dash); });
                    startCapture(c.b, kStore);
                } else {
                    startCapture(c.b, dense ? kStore : kNoCapture);
                    if (!dense && thin) {
                        const DevBox bb = xfBox(M, d.box(c));
                        alpha *= std::min(thinBoost(len, bb, wdev), denBoost(bb, wdev));
                    }
                }
                denseKnown_ = dense;
                emitStroke(d, c, M, hw, ss, dash);
            }
            pen_ = false;
            dotScale_ = 1.f;
            densify(false);
            if (recPieces_) exactCells();
            forceDense_ = false;
            if (perSub_) {  // composited subpath by subpath
                perSub_ = false;
                wideOp_ = false;
                sampling_ = combining_ = false;
                return;
            }
            if (p.strokeShade) { shade_ = prepShade(p.strokeShade, M); if (!shade_) { discard(); return; } }
            wideOp_ = wdev < 1.f && hw >= 0.5f * vpx_ - 1e-6f;  // drawn wider than it is: its samples are not its shape
            composite(false, p.stroke, 1.f, alpha);
            wideOp_ = false;
            sampling_ = combining_ = false;
            shade_ = nullptr;
        }
    }

    // Whether some subpath of a stroke thinner than a pixel comes back over its own pixels once widened to a
    // pixel: its control polygon is more than kComesBack times as long as its device box is wide plus high (a
    // single pass is at most as long as that: a straight line or a large circle stays as it is), or it turns
    // back inside a box narrower than two pixels across. Measured on the whole path, so every band decides alike.
    static constexpr float kComesBack = 4.f, kComesBackNarrow = 2.f;
    bool comesBack(const DL& d, const Cmd& c, const Mat& M) {
        const PathData pd = pathOf(d, c, M, -1.f);
        const float* q = pd.pts;
        Pt cur{0, 0}, start{0, 0};
        float len = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        bool seg = false, any = false, open = false;
        auto add = [&](Pt a) { x0 = std::min(x0, a.x); y0 = std::min(y0, a.y); x1 = std::max(x1, a.x); y1 = std::max(y1, a.y); };
        auto begin = [&](Pt a) { len = 0; x0 = x1 = a.x; y0 = y1 = a.y; seg = false; open = true; };
        auto flush = [&] {
            if (seg) {
                const float span = (x1 - x0) + (y1 - y0), narrow = std::min(x1 - x0, y1 - y0) / vpx_;
                const bool back = len > kComesBack * span || (len > 1.05f * span && narrow < kComesBackNarrow);
                any = any || back;
            }
            seg = false;
        };
        for (uint32_t i = 0; i < pd.nv; ++i) {
            switch (Verb(pd.verbs[i])) {
                case Verb::Move: flush(); start = cur = xf(M, q[0], q[1]); begin(cur); q += 2; break;
                case Verb::Line: {
                    const Pt e = xf(M, q[0], q[1]);
                    if (!open) begin(cur);
                    len += std::hypot(e.x - cur.x, e.y - cur.y); add(e); seg = true; cur = e; q += 2;
                    break;
                }
                case Verb::Cubic: {
                    const Pt a = xf(M, q[0], q[1]), b = xf(M, q[2], q[3]), e = xf(M, q[4], q[5]);
                    if (!open) begin(cur);
                    len += std::hypot(a.x - cur.x, a.y - cur.y) + std::hypot(b.x - a.x, b.y - a.y) + std::hypot(e.x - b.x, e.y - b.y);
                    add(a); add(b); add(e); seg = true; cur = e; q += 6;
                    break;
                }
                case Verb::Close:
                    if (open) seg = true;  // closepath is a segment back to the start (a closed point is a dot)
                    flush();
                    cur = start; begin(cur);
                    break;
            }
        }
        flush();
        return any;
    }

    // Strokes thinner than a pixel are drawn one pixel wide and opaque, as other viewers do, so that fine lines
    // of drawings stay visible. When a path packs its lines closer than about a pixel, that would cover its
    // whole area with the line colour and hide everything below; there the opacity falls back towards the
    // true coverage. 'len' is the stroked length in pixels, 'b' the path's device box.
    static constexpr float kThinSparse = 0.6f, kThinDense = 2.f, kThinMinArea = 4096.f;
    // The box's area within the band's block, in device pixels.
    float thinArea(const DevBox& b) const {
        const float x0 = std::max(b.x0 - 2.f, 0.f), x1 = std::min(b.x1 + 2.f, float(W_));
        const float y0 = std::max(b.y0 - 2.f, float(blockY0())), y1 = std::min(b.y1 + 2.f, float(blockY1()));
        return std::max(x1 - x0, 1.f) * std::max(y1 - y0, 1.f) / (vpx_ * vpx_);
    }
    float thinBoost(float len, const DevBox& b, float wdev) const {
        // len counts the segments that reach the band's block: measure the area there too
        const float area = thinArea(b);
        if (area < kThinMinArea) return 1.f;  // symbols, hatches and stroked text keep their weight
        const float density = len / vpx_ / area;  // share of the box a 1-px line would cover
        if (density <= kThinSparse) return 1.f;
        const float floor = std::max(wdev, 0.15f);
        if (density >= kThinDense) return floor;
        const float t = (density - kThinSparse) / (kThinDense - kThinSparse);
        return 1.f + (floor - 1.f) * t;
    }

    // thinBoost sees one path at a time; thin strokes that are each their own command (hatches drawn line by
    // line) and pack a region merge into a solid area just as well. The length of the page's thin strokes is
    // summed per kDenCell-px cell, once for the page (buildThinDensity), and smoothed over 3 x 3 cells: the
    // density, the share of a cell its 1-px lines would cover. Past kDenCap a thin stroke under it is drawn at
    // kDenCap / density, never below its own width: such a pack of lines stays about that dark, and what lies
    // under or over it shows. Lines whose own widths cover the cells that much (a solid area drawn as lines)
    // are left as they are, and so are zero-width lines, one pixel wide by definition.
    static constexpr int kDenCell = ThinDenShare::kCell;
    static constexpr float kDenCap = 0.6f;
    const float* den_ = nullptr;
    int denCols_ = 0, denRows_ = 0;
    void markThinDensity() {
        denRows_ = 0;
        if (!thinFull_ || tileDepth_ != 0 || vpx_ != 1.f || !thinDen_ || thinDen_->den.empty()) return;
        den_ = thinDen_->den.data(), denCols_ = thinDen_->cols, denRows_ = thinDen_->rows;
    }
    float denBoost(const DevBox& b, float wdev) const {
        if (!denRows_) return 1.f;
        const int cx0 = std::clamp(int(std::floor(b.x0)) / kDenCell, 0, denCols_ - 1);
        const int cx1 = std::clamp(int(std::floor(b.x1)) / kDenCell, 0, denCols_ - 1);
        const int cy0 = std::clamp(int(std::floor(std::max(b.y0, 0.f))) / kDenCell, 0, denRows_ - 1);
        const int cy1 = std::clamp(int(std::floor(std::max(b.y1, 0.f))) / kDenCell, 0, denRows_ - 1);
        double sum = 0;
        for (int y = cy0; y <= cy1; ++y)
            for (int x = cx0; x <= cx1; ++x) sum += den_[size_t(y) * size_t(denCols_) + size_t(x)];
        const float density = float(sum / ((cx1 - cx0 + 1) * (cy1 - cy0 + 1)));
        if (density <= kDenCap || wdev <= 0.f || wdev * density >= kDenCap) return 1.f;
        return std::max(kDenCap / density, wdev);
    }

    // ---- text ---------------------------------------------------------------------------------
    // Runs of glyphs smaller than a pixel, one after the other in a list: their areas add up in acc_ and are
    // composited once, where one at a time each would add less than a pixel's rounding (a glyph's area, and a
    // run's, can be far below 1/255 of a pixel). Only runs next to one another in the same list join, with the
    // same matrix, colour and clips, whatever reaches the band: every band height groups them the same. They
    // are filled with a plain colour, never sampled; anything else between them composites them first.
    struct TinyRun {
        bool on = false;
        const DL* dl = nullptr;
        size_t idx = 0;  // the last run in
        Mat M{};
        uint32_t color = 0;
        size_t clips = 0;
    };
    TinyRun tiny_;
    bool tinyRun(const Paint& p, bool fill, bool stroke, float em) const {
        return fill && !stroke && em < 1.f && !p.fillShade && p.blend == 0 && mode_ == kBlendNormal && !grp_ &&
               !knocking() && capture_ == kNoCapture && !maskOut_ && !maskSink_ && !planes_;  // not a texture drawn per command, nor a separation
    }
    // Whether command c, at M, is the run after the pending ones.
    bool tinyJoins(const DL& d, const Cmd& c, const Mat& M) const {
        const Mat& T = tiny_.M;
        return c.op == Op::Glyphs && tiny_.dl == &d && &c > d.cmds.data() && size_t(&c - d.cmds.data()) == tiny_.idx + 1 &&
               M.a == T.a && M.b == T.b && M.c == T.c && M.d == T.d && M.e == T.e && M.f == T.f;
    }
    void startTiny(bool tiny, const DL& d, const Mat& M, const Paint& p) {
        if (!tiny || tiny_.on) return;
        tiny_.on = true;
        tiny_.dl = &d;
        tiny_.M = M;
        tiny_.color = p.fill;
        tiny_.clips = clips_.size();
    }
    void flushTiny() {
        if (!tiny_.on) return;
        tiny_.on = false;
        const bool smp = sampling_, comb = combining_, chain = chainFillNow_, hid = hide_.on;
        const ShadeSampler* sh = shade_;
        const int mode = mode_;
        sampling_ = combining_ = chainFillNow_ = hide_.on = false;
        shade_ = nullptr;
        mode_ = kBlendNormal;
        updateSimple();
        composite(false, tiny_.color, 1.f);
        sampling_ = smp, combining_ = comb, chainFillNow_ = chain, hide_.on = hid;
        shade_ = sh;
        mode_ = mode;
        updateSimple();
    }

    // Glyph outlines (1 em = 1 unit) are placed with the run's 2x2 matrix at each glyph origin and
    // accumulated together; the whole run is composited with one sweep.
    void glyphs(const DL& d, const Cmd& c, const Mat& M) {
        uint32_t fi = c.b >> 16, n = c.b & 0xffff;
        const bool font = fi < pd_.fonts.size() && pd_.fonts[fi] && pd_.fonts[fi]->valid();
        const Paint& p = (*glyphPaints_)[c.paint];
        bool fill = (c.flags & kFill) && ((p.fill >> 24) || knocking()),
             stroke = (c.flags & kStroke) && ((p.stroke >> 24) || knocking());
        uint32_t mi = ~0u;
        memcpy(&mi, &d.glyphPos[c.c], sizeof mi);
        const bool placed = font && (fill || stroke) && mi < d.mats.size();
        const Mat R = placed ? d.mats[mi] : Mat{};
        Mat RM{R.a * M.a + R.b * M.c, R.a * M.b + R.b * M.d, R.c * M.a + R.d * M.c, R.c * M.b + R.d * M.d, 0, 0};
        float em = float(std::max(std::hypot(RM.a, RM.b), std::hypot(RM.c, RM.d)));  // device px per em
        // Glyphs smaller than a pixel (see TinyRun): decided from the page alone, before anything of the band.
        const bool tiny = placed && tinyRun(p, fill, stroke, em);
        if (tiny_.on && !(tiny && tiny_.color == p.fill && tiny_.clips == clips_.size())) flushTiny();
        if (tiny) tiny_.idx = size_t(&c - d.cmds.data());  // joined, or the first: the next may join it
        if (!placed) return;
        const FontProgram& fp = *pd_.fonts[fi];
        if (clips_.back().x0 >= clips_.back().x1 || clips_.back().y0 >= clips_.back().y1) return startTiny(tiny, d, M, p);
        ensureMask(int(clips_.size()) - 1);
        const float* gp = d.glyphPos.data() + c.c + 1;
        const bool oneBaseline = c.flags & kOneBaseline;
        // However small, glyphs keep their ink: each one inside a pixel adds its area there (glyphCell), and
        // many tiny glyphs together cover the pixel as far as their areas reach.
        if (!(em > 0.f)) return startTiny(tiny, d, M, p);
        const float frob = std::sqrt(RM.a * RM.a + RM.b * RM.b + RM.c * RM.c + RM.d * RM.d);  // bounds |RM v| / |v|
        const bool quarter = opt_.glyphPhase == GlyphPhase::kQuarter;  // glyphs from their masks (localGlyph)
        auto pass = [&](bool isStroke) {
            sampling_ = combining_ = !tiny && wantSamples((isStroke ? p.strokeShade : p.fillShade) != 0);
            // Alone in the band and not clipped by a mask: no other shape meets its pixels, so the plain blend
            // is what combining would give.
            if (loneNow_) sampling_ = false, combining_ = combining_ && clips_.back().mask >= 0;
            if (maskOut_) sampling_ = true;  // a texture's samples (see maskOut_)
            const bool runSampling = sampling_;
            // Not alone, its glyphs known: only the glyphs that need them are sampled (see sampledGlyphs).
            const bool perGlyph = sampling_ && !isStroke && !maskOut_ && glyphLateNow_ && capture_ == kNoCapture;
            if (perGlyph) sampledGlyphs(d, c, M, RM, fp, n, gp, oneBaseline);
            float hw = 0.5f * vpx_, thinAlpha = 1.f;
            const DashDev* dashed = nullptr;
            // The text's own caps, joins and miter limit, as for paths (bevels by default would cut every corner).
            const StrokeStyle ss{p.cap, p.join, p.miter};
            if (isStroke) {
                // Outlines stroked thinner than a pixel: one pixel with alpha in proportion to the width (none
                // for width 0), as glyphs are small enough that an opaque pixel would eat their shapes.
                float wdev = p.width * float(M.scale());
                if (wdev >= vpx_) hw = wdev * 0.5f;
                else thinAlpha = std::max(wdev, 0.f) / vpx_;
                // Dashed outlines: dashes generated in device space as for paths; a period under 2 px is drawn
                // solid at the dashes' coverage.
                if (p.dash && p.dash <= pd_.dashes.size()) {
                    const DashPattern& dp = pd_.dashes[p.dash - 1];
                    const float sc = float(M.scale());
                    const float period = dp.period;
                    if (period * sc >= 2.f * vpx_ * (1.f - 1e-4f)) {
                        dashed = &dashDev(p.dash, sc);
                    } else if (period > 0) {
                        thinAlpha *= meanCoverage(p);
                    }
                }
                if (thinAlpha <= 0.f) {
                    sampling_ = combining_ = false;
                    return;
                }
            }
            for (uint32_t i = 0; i < n; ++i) {
                float x = oneBaseline ? gp[1 + i] : gp[2 * i], y = oneBaseline ? gp[0] : gp[2 * i + 1];
                Pt o = xf(M, x, y);
                const GlyphOutline& g = fp.outline(d.glyphs[c.a + i]);
                if (g.verbs.empty()) continue;
                // within 1.5 em of the origin, or as far as the outline's box reaches
                const float reach = std::max({std::fabs(g.bbox[0]), std::fabs(g.bbox[1]), std::fabs(g.bbox[2]), std::fabs(g.bbox[3])});
                float r = std::max(em * 1.5f, frob * reach * 1.4143f) + (isStroke ? ss.reach(hw) : hw);
                if (o.y + r <= Y0_ || o.y - r >= Y1_ || o.x + r <= 0 || o.x - r >= W_) continue;
                Mat G{RM.a, RM.b, RM.c, RM.d, o.x, o.y};
                if (!isStroke) {
                    const bool chords = g.chordKnown && 0.75f * g.curveBend * frob < 0.99f * tol_;
                    const DevBox gb = xfBox(G, g.bbox);
                    // Its box (its points' box: curves keep inside it) misses the band's rows, with a pixel to
                    // spare for rounding: its edges, cells and samples would all land outside the band.
                    if (capture_ == kNoCapture && (gb.y1 + 1.f <= float(Y0_) || gb.y0 - 1.f >= float(Y1_))) {
                        st.glyphsDrawn++;
                        continue;
                    }
                    const bool inside = insideWidth(gb);
                    if (perGlyph) sampling_ = glyphSampled_[i] != 0;
                    if (!glyphCell(g, gb, G, chords) &&
                        !(quarter && inside && !runSampling && capture_ == kNoCapture && !tiny &&
                          localGlyph(g, fp, d.glyphs[c.a + i], RM, o, chords)))
                        emitFillRaw(g.verbs.data(), uint32_t(g.verbs.size()), g.pts.data(), G, inside, chords);
                } else {
                    poly_.clear();
                    auto flush = [&](bool closed) {
                        if (dashed) dashPoly(poly_, closed, hw, ss, *dashed);
                        else strokePoly(poly_, closed, hw, ss);
                        poly_.clear();
                    };
                    // As for paths (emitStroke): micro-segments carry no direction, and an outline that comes
                    // back to its start closes there with no zero-length segment for the join to turn on.
                    walkRaw(
                        g.verbs.data(), uint32_t(g.verbs.size()), g.pts.data(), G, ss.reach(hw),
                        [&](Pt q) { flush(false); poly_.push_back(q); },
                        [&](Pt q) {
                            if (poly_.empty() || std::fabs(q.x - poly_.back().x) + std::fabs(q.y - poly_.back().y) >= 1.f / 64)
                                poly_.push_back(q);
                        },
                        [&] {
                            Pt s0 = poly_.empty() ? Pt{0, 0} : poly_.front();
                            if (poly_.size() > 2 && std::fabs(poly_.back().x - s0.x) + std::fabs(poly_.back().y - s0.y) < 1.f / 64)
                                poly_.pop_back();
                            flush(true);
                            poly_.push_back(s0);
                        });
                    flush(false);
                }
                st.glyphsDrawn++;
            }
            sampling_ = runSampling;
            if (tiny) {  // composited with the runs after it (flushTiny)
                startTiny(true, d, M, p);
                return;
            }
            uint16_t sref = isStroke ? p.strokeShade : p.fillShade;
            if (sref) { shade_ = prepShade(sref, M); if (!shade_) { discard(); return; } }
            composite(false, isStroke ? p.stroke : p.fill, 1.f, thinAlpha);
            sampling_ = combining_ = false;
            shade_ = nullptr;
        };
        if (fill) pass(false);
        if (stroke) pass(true);
    }

    // The glyphs of a run that is not alone which need their samples (glyphSampled_). Samples matter at a pixel
    // only through regions: where it holds none when the run is drawn, the run's composite gives the plain blend
    // there with or without masks, and the regions it leaves are read only by a command drawn later that reaches
    // it. So a glyph is sampled when its pixel rectangle holds regions, or meets the box of a command drawn
    // later (glyphLateNow_); every glyph over a pixel where samples matter is then sampled, and the windings
    // of a glyph that is not add up to nothing past its rectangle, so the masks of those pixels are the same.
    std::vector<uint8_t> glyphSampled_;
    struct GlyphRect { int x0, r0, x1, r1; };
    void sampledGlyphs(const DL& d, const Cmd& c, const Mat& M, const Mat& RM, const FontProgram& fp, uint32_t n,
                       const float* gp, bool oneBaseline) {
        glyphSampled_.assign(n, 0);
        auto regionsIn = [&](const GlyphRect& q) {
            if (!shared_) return false;
            for (int r = q.r0; r < q.r1; ++r) {
                if (rowRegions_[size_t(r)] == 0) continue;
                const int32_t* br = &blockRegions_[size_t(r) * size_t(cellBlocks_)];
                for (int b = q.x0 >> 4; b <= (q.x1 - 1) >> 4; ++b)
                    if (br[b] != 0) return true;
            }
            return false;
        };
        for (uint32_t i = 0; i < n; ++i) {
            const float x = oneBaseline ? gp[1 + i] : gp[2 * i], y = oneBaseline ? gp[0] : gp[2 * i + 1];
            const Pt o = xf(M, x, y);
            const GlyphOutline& g = fp.outline(d.glyphs[c.a + i]);
            if (g.verbs.empty()) continue;
            const DevBox gb = xfBox(Mat{RM.a, RM.b, RM.c, RM.d, o.x, o.y}, g.bbox);
            if (!(gb.x0 == gb.x0 && gb.x1 == gb.x1 && gb.y0 == gb.y0 && gb.y1 == gb.y1) ||
                !(gb.x0 > -1e8f && gb.x1 < 1e8f && gb.y0 > -1e8f && gb.y1 < 1e8f)) {
                glyphSampled_[i] = 1;  // nowhere known: sampled
                continue;
            }
            const int fx = int(std::floor(gb.x0)), fy = int(std::floor(gb.y0));
            GlyphRect q{std::max(0, fx), std::max(0, fy - Y0_), std::min(W_, std::max(int(std::ceil(gb.x1)), fx + 1)),
                        std::min(H_, std::max(int(std::ceil(gb.y1)), fy + 1) - Y0_)};
            if (q.x0 < q.x1 && q.r0 < q.r1) glyphSampled_[i] = glyphLateNow_[i] || regionsIn(q);  // else no pixel here
        }
    }

    // With GlyphPhase::kQuarter: a filled glyph worked out around its own whole-pixel origin, its phase rounded
    // to a quarter pixel. Its signed areas depend only on the glyph, its matrix and that phase, so the same
    // glyph gives the same pixels wherever it lies and whatever band holds it, and the glyph cache can keep
    // them. Glyphs larger than kLocalGlyphMax px are left to the band.
    static constexpr float kLocalGlyphMax = 64.f;
    GlyphMask gm_;
    bool localGlyph(const GlyphOutline& g, const FontProgram& fp, uint16_t slot, const Mat& RM, Pt o, bool chords) {
        float ox = std::floor(o.x), oy = std::floor(o.y);
        float px = std::round((o.x - ox) * 4.f) * 0.25f, py = std::round((o.y - oy) * 4.f) * 0.25f;  // o - ox exact
        if (px >= 1.f) px = 0.f, ox += 1.f;
        if (py >= 1.f) py = 0.f, oy += 1.f;
        const Mat L{RM.a, RM.b, RM.c, RM.d, px, py};
        const DevBox lb = xfBox(L, g.bbox);
        if (!(lb.x1 - lb.x0 < kLocalGlyphMax && lb.y1 - lb.y0 < kLocalGlyphMax && lb.x0 > -1e6f && lb.y0 > -1e6f &&
              lb.x1 < 1e6f && lb.y1 < 1e6f))
            return false;
        if (oy + lb.y1 + 1.f <= float(Y0_) || oy + lb.y0 - 1.f >= float(Y1_)) return true;  // no row of the band
        if (!opt_.glyphCache) {  // only the band's rows: each row's areas are the same however many are made
            glyphMask(g, L, lb, chords, gm_, float(Y0_) - oy, float(Y1_) - oy);
            return addMask(MaskView::of(gm_), int(ox), int(oy));
        }
        GlyphKey k{fp.serial(), {}, 0, 0, 0, slot};
        static_assert(sizeof RM.a == sizeof k.m[0]);
        memcpy(k.m, &RM.a, 8), memcpy(k.m + 1, &RM.b, 8), memcpy(k.m + 2, &RM.c, 8), memcpy(k.m + 3, &RM.d, 8);
        memcpy(&k.px, &px, 4), memcpy(&k.py, &py, 4), memcpy(&k.tol, &tol_, 4);
        GlyphCache::Impl& C = *opt_.glyphCache->impl_;
        if (const int32_t* m = C.find(k)) {
            st.glyphHits++;
            return addMask(MaskView::of(m), int(ox), int(oy));
        }
        st.glyphMisses++;
        glyphMask(g, L, lb, chords, gm_);
        const int32_t* m = C.add(k, gm_);
        return addMask(m ? MaskView::of(m) : MaskView::of(gm_), int(ox), int(oy));
    }
    // Rows outside [rowLo, rowHi) are left empty.
    void glyphMask(const GlyphOutline& g, const Mat& L, const DevBox& lb, bool chords, GlyphMask& m,
                   float rowLo = -1e30f, float rowHi = 1e30f) {
        m.c0 = int(std::floor(lb.x0)) - 1, m.r0 = int(std::floor(lb.y0)) - 1;
        m.w = int(std::ceil(lb.x1)) - m.c0 + 3, m.h = int(std::ceil(lb.y1)) - m.r0 + 2;
        m.a.assign(size_t(m.w) * size_t(m.h), 0.f);
        m.lohi.resize(2 * size_t(m.h));
        for (int r = 0; r < m.h; ++r) m.lohi[2 * size_t(r)] = INT_MAX, m.lohi[2 * size_t(r) + 1] = INT_MIN;
        const float X0 = float(m.c0), X1 = float(m.c0 + m.w - 2);
        auto edge = [&](float x0, float y0, float x1, float y1) {
            if (y0 == y1) return;
            float dir = 1.f;
            if (y0 > y1) { std::swap(x0, x1); std::swap(y0, y1); dir = -1.f; }
            const float ys = std::max({y0, float(m.r0), rowLo}), ye = std::min({y1, float(m.r0 + m.h), rowHi});
            if (ys >= ye) return;
            eachRow(x0, y0, x1, y1, ys, ye, [&](int iy, float x, float xn, float h) {
                const size_t r = size_t(iy - m.r0);
                int a, b;
                pieceInto(&m.a[r * size_t(m.w)], m.c0, X0, X1, x, xn, h * dir, a, b);
                m.lohi[2 * r] = std::min(m.lohi[2 * r], a - m.c0);
                m.lohi[2 * r + 1] = std::max(m.lohi[2 * r + 1], b - m.c0);
            });
        };
        Pt start{0, 0}, cur{0, 0};
        bool open = false;
        auto closeSub = [&] {
            if (open && (cur.x != start.x || cur.y != start.y)) edge(cur.x, cur.y, start.x, start.y);
            cur = start;
        };
        const float* p = g.pts.data();
        for (const uint8_t v : g.verbs) {
            switch (Verb(v)) {
                case Verb::Move: closeSub(); start = cur = xf(L, p[0], p[1]); open = true; p += 2; break;
                case Verb::Line: { const Pt q = xf(L, p[0], p[1]); edge(cur.x, cur.y, q.x, q.y); cur = q; p += 2; break; }
                case Verb::Cubic: {
                    const Pt a = xf(L, p[0], p[1]), b = xf(L, p[2], p[3]), e = xf(L, p[4], p[5]);
                    if (chords) {
                        edge(cur.x, cur.y, e.x, e.y);
                    } else {
                        Pt q0 = cur;
                        flatten<false>(cur, a, b, e, 0.f, [&](Pt q) { edge(q0.x, q0.y, q.x, q.y); q0 = q; });
                    }
                    cur = e;
                    p += 6;
                    break;
                }
                case Verb::Close: closeSub(); break;
            }
        }
        closeSub();
    }
    // Adds a glyph's areas with its whole-pixel origin at (ox, oy); false (nothing added) if they would reach
    // past the band's row width.
    bool addMask(const MaskView& m, int ox, int oy) {
        const int x0 = ox + m.c0;
        for (int r = 0; r < m.h; ++r)
            if (m.lohi[2 * r] <= m.lohi[2 * r + 1] && (x0 + m.lohi[2 * r] < 0 || x0 + m.lohi[2 * r + 1] >= S_))
                return false;
        for (int r = 0; r < m.h; ++r) {
            const int lo = m.lohi[2 * r], hi = m.lohi[2 * r + 1];
            const int br = oy + m.r0 + r - Y0_;
            if (lo > hi || br < 0 || br >= H_) continue;
            float* row = &acc_[size_t(br) * S_ + size_t(x0)];
            const float* src = &m.a[size_t(r) * size_t(m.w)];
            for (int c = lo; c <= hi; ++c) row[c] += src[c];
            mark(br, x0 + lo, x0 + hi);
            rmin_ = std::min(rmin_, br);
            rmax_ = std::max(rmax_, br);
        }
        return true;
    }

    // A glyph inside one pixel whose curves flatten to their chords: the edges would add the integral of x dy
    // around the outline to the cell right of where they are and take it from the cell itself (each edge adds
    // its height times where it lies across the cell, and the heights of a closed outline cancel); the
    // integral is the glyph's, scaled by the determinant.
    // 'b': the outline's box in the device; 'chords': its curves flatten to their chords (else flatten() would
    // split one).
    bool glyphCell(const GlyphOutline& g, const DevBox& b, const Mat& G, bool chords) {
        if (!chords || capture_ != kNoCapture) return false;
        const float x0 = b.x0, y0 = b.y0, x1 = b.x1, y1 = b.y1;
        constexpr float m = 1.f / 64;
        const float cx = std::floor(x0 - m), cy = std::floor(y0 - m);
        if (!(cx == std::floor(x1 + m) && cy == std::floor(y1 + m) && cx >= 0.f && cx + 1.f <= float(W_) &&
              cy >= float(Y0_) && cy + 1.f <= float(Y1_)))
            return false;
        const float area = float(double(g.chordArea) * (double(G.a) * G.d - double(G.b) * G.c));
        if (area == 0.f) return true;
        const int xi = int(cx), r = int(cy) - Y0_;
        float* row = &acc_[size_t(r) * S_];
        row[xi] -= area;
        row[xi + 1] += area;
        rmin_ = std::min(rmin_, r);
        rmax_ = std::max(rmax_, r);
        uint64_t* bw = &bits_[size_t(r) * nw_];
        const int b0 = xi >> 4, b1 = (xi + 1) >> 4;
        bw[b0 >> 6] |= 1ull << (b0 & 63);
        bw[b1 >> 6] |= 1ull << (b1 & 63);
        return true;
    }

    // The share of a stroke's area that dashes too fine to draw cover: one minus what each gap leaves
    // uncovered once the caps of the dashes on either side reach into it (square: half the width each, round:
    // half discs; ISO 32000-1 8.4.3.3). Dashes as fine as a hairline with square caps make a solid line.
    static float dashCoverage(const std::vector<float>& len, float period, float width, int cap) {
        const size_t n = len.size();
        if (n == 0 || !(period > 0)) return 1.f;
        const float w = std::max(width, 0.f), r = 0.5f * w;
        float open = 0;  // uncovered gap length, as a share of the stroke's width
        for (size_t k = 1; k < (n % 2 ? 2 * n : n); k += 2) {  // the gaps (an odd array repeats)
            const float g = std::max(len[k % n], 0.f);
            if (cap == 2) {
                open += std::max(0.f, g - w);
            } else if (cap == 1 && r > 0) {
                // Mean over the width of the gap left between two half discs: g - 2 sqrt(r^2 - y^2).
                constexpr int kN = 16;
                float sum = 0;
                for (int i = 0; i < kN; ++i) {
                    const float y = r * (2.f * (i + 0.5f) / kN - 1.f);
                    sum += std::max(0.f, g - 2.f * std::sqrt(std::max(0.f, r * r - y * y)));
                }
                open += sum / kN;
            } else {
                open += g;
            }
        }
        if (n % 2) open *= 0.5f;  // the doubled array spans two periods
        return std::clamp(1.f - open / period, 0.f, 1.f);
    }

    // dashCoverage for a paint's pattern; the last one is kept, as strokes in a row share it.
    float meanCoverage(const Paint& p) {
        if (meanDash_ != p.dash || meanWidth_ != p.width || meanCap_ != p.cap) {
            const DashPattern& dp = pd_.dashes[p.dash - 1];
            mean_ = dashCoverage(dp.len, dp.period, p.width, p.cap);
            meanDash_ = p.dash;
            meanWidth_ = p.width;
            meanCap_ = p.cap;
        }
        return mean_;
    }
    uint32_t meanDash_ = 0;
    int meanCap_ = 0;
    float meanWidth_ = 0, mean_ = 1;

    // Dashes too fine to draw over a path: the pattern starts again at its phase in every subpath (8.4.3.6), so a
    // subpath shorter than a few periods covers what its own stretch of the pattern covers, not the mean. When every
    // subpath is short, the path gets their shares weighed by length; with one long subpath or more, 'whole'
    // (dashCoverage, the share of a long one): one opacity for the path cannot serve both. Patterns of many lengths
    // take 'whole' too: reading them for each subpath, all under a few pixels long, would cost more than it shows.
    float fineDashCoverage(const DL& d, const Cmd& c, const Mat& M, const DashPattern& dp, float sc, float width, int cap,
                           float whole) {
        const size_t n = dp.len.size();
        if (n > 128) return whole;
        const size_t m = n % 2 ? 2 * n : n;  // one cycle of dash and gap
        auto len = [&](size_t k) { return std::max(dp.len[k % n], 0.f) * sc; };
        float cyc = 0;
        for (size_t k = 0; k < m; ++k) cyc += len(k);
        if (n == 0 || !(cyc > 0) || !std::isfinite(cyc)) return whole;
        // how far a cap reaches into the gap past its dash's end, on average over the width (round: pi r / 4)
        const float w = std::max(width, 0.f) * sc;
        const float reach = cap == 2 ? 0.5f * w : cap == 1 ? 0.39269908f * w : 0.f;
        const float ph = std::fmod(std::max(dp.phase, 0.f) * sc, cyc);
        size_t k0 = 0;
        float left0 = len(0), acc = 0;
        for (size_t k = 0; k < m; ++k) {  // the dash or gap the phase falls in, and what is left of it
            if (acc + len(k) > ph) { k0 = k; left0 = acc + len(k) - ph; break; }
            acc += len(k);
        }
        double total = 0, covered = 0;
        bool anyLong = false;
        auto subpath = [&](float L) {
            if (!(L > 0) || !std::isfinite(L)) return;
            total += L;
            if (L >= 8.f * cyc) { anyLong = true; return; }
            float t = 0, open = 0, left = left0;
            for (size_t k = k0; t < L; k = (k + 1) % m) {
                const float l = std::min(left, L - t);
                if (k % 2) {  // a gap, less what the caps of the dashes beside it in this subpath cover
                    const int sides = (t > 0) + (t + l < L);
                    open += std::max(0.f, l - reach * float(sides));
                }
                t += l;
                left = len(k + 1);
            }
            covered += double(L) - double(std::min(open, L));
        };
        const PathData pd = pathOf(d, c, M, -1.f);
        const float* q = pd.pts;
        Pt cur{0, 0}, start{0, 0};
        float L = 0;
        auto dist = [](Pt a, Pt b) { return std::hypot(b.x - a.x, b.y - a.y); };
        for (uint32_t i = 0; i < pd.nv; ++i) {
            switch (Verb(pd.verbs[i])) {
                case Verb::Move: subpath(L); L = 0; start = cur = xf(M, q[0], q[1]); q += 2; break;
                case Verb::Line: { const Pt e = xf(M, q[0], q[1]); L += dist(cur, e); cur = e; q += 2; break; }
                case Verb::Cubic: {  // between the chord and the control polygon
                    const Pt a = xf(M, q[0], q[1]), b = xf(M, q[2], q[3]), e = xf(M, q[4], q[5]);
                    L += 0.5f * (dist(cur, e) + dist(cur, a) + dist(a, b) + dist(b, e));
                    cur = e;
                    q += 6;
                    break;
                }
                case Verb::Close: subpath(L + dist(cur, start)); L = 0; cur = start; break;  // what follows is a new one
            }
        }
        subpath(L);
        if (anyLong || !(total > 0)) return whole;
        return std::clamp(float(covered / total), 0.f, 1.f);
    }

    // ---- images -------------------------------------------------------------------------------
    // Inverse-mapped, bilinear sampling from the mip level that matches the device resolution.
    void image(const DL& d, const Cmd& c, const Mat& M) {
        if (c.b >= pd_.images.size() || !pd_.images[c.b]) return;
        if (pd_.images[c.b]->unsupported) {
            st.problems |= kProblemImage;
            return;
        }
        ImageEntry& ie = opt_.strictJpx ? *pd_.images[c.b]->strictJpx() : *pd_.images[c.b];
        const Clip& cl0 = clips_.back();
        if (cl0.x0 >= cl0.x1 || cl0.y0 >= cl0.y1) return;
        ensureMask(int(clips_.size()) - 1);
        const Clip& cl = clips_.back();
        Mat IM = d.mats[c.a].mul(M);  // unit square -> device
        // Upright and under a pixel across (a rule drawn as a 1 x 1 stencil): one pixel about its centre, as thin
        // strokes are (opaque, or with alpha in proportion when thin strokes are drawn so). Drawn by coverage, only
        // when no pixel centre falls inside: images cut into abutting strips under a pixel high are sampled as they
        // are, as each strip widened at its own alpha would wash the others out.
        float thinAlpha = 1.f;
        auto widen = [&](double& s, double& o) {
            if (s == 0 || std::fabs(s) >= 1) return;
            if (!thinFull_) {
                // a centre k + 0.5 the sampling takes: (k + 0.5 - o) / s in [0, 1), as it is worked out there
                // (which end is open depends on the sign of s)
                const double lo = std::min(o, o + s);
                for (double k = std::floor(lo - 0.5) - 1, k1 = k + 3; k <= k1; ++k) {
                    const double t = (k + 0.5 - o) / s;
                    if (t >= 0 && t < 1) return;
                }
                thinAlpha *= float(std::fabs(s));
            }
            const double mid = o + s / 2;
            s = std::copysign(1.0, s);
            o = mid - s / 2;
        };
        // Fast path kFastImageBox: reduced to the device pixels at once, each the exact mean of its samples, and drawn
        // one sample a pixel.
        std::shared_ptr<const ImageLevel> box;
        BoxGrid bg;
        if ((opt_.fastPaths & kFastImageBox) && tileDepth_ == 0 && vpx_ == 1.f && pageH_ > 0 && pageH_ != INT_MAX &&
            ie.boxable() && imageBoxGrid(IM, ie.w, ie.h, W_, pageH_, bg)) {
            if (std::max({bg.y0, Y0_, cl.y0}) >= std::min({bg.y0 + bg.ny, Y1_, cl.y1})) return;  // none of its rows here
            box = boxLevel(ie, bg);
        }
        if (!box && IM.b == 0 && IM.c == 0) widen(IM.a, IM.e), widen(IM.d, IM.f);
        else if (!box && IM.a == 0 && IM.d == 0) widen(IM.c, IM.e), widen(IM.b, IM.f);
        float need = float(std::max(std::hypot(IM.a, IM.b) / ie.w, std::hypot(IM.c, IM.d) / ie.h));
        int denom = ie.denomFor(need);
        bool tiled = !box && ie.tiledAt(denom);
        float needU, needV;
        axisNeeds(IM, ie, needU, needV);
        const ImageLevel* L = box ? box.get() : tiled ? nullptr : ie.level(need, needU, needV, opt_.fastPaths);
        if (!tiled && (!L || L->w <= 0 || L->h <= 0)) {
            if (!L) st.problems |= kProblemImage;
            return;
        }
        // Tiled: grid of tile pointers covering this band's part of the image.
        int tr[4] = {0, 0, -1, -1};
        std::vector<const ImageLevel*> tg;
        int sw = 0, sh = 0;
        if (tiled) {
            float rb[4] = {float(std::max(0, cl.x0)), float(std::max(Y0_, cl.y0)), float(std::min(W_, cl.x1)), float(std::min(Y1_, cl.y1))};
            if (!visibleTiles(ie, denom, IM, rb, tr)) return;
            for (int ty = tr[1]; ty <= tr[3]; ++ty)
                for (int tx = tr[0]; tx <= tr[2]; ++tx) tg.push_back(ie.tile(denom, tx, ty, true));
            sw = ie.scaledW(denom); sh = ie.scaledH(denom);
        }
        const int TS = ImageEntry::kTile, tgw = tr[2] - tr[0] + 1;
        auto fetchTiled = [&](int x, int y) -> uint32_t {  // x, y in the scaled sample grid
            x = std::clamp(x, tr[0] * TS, std::min(sw, (tr[2] + 1) * TS) - 1);
            y = std::clamp(y, tr[1] * TS, std::min(sh, (tr[3] + 1) * TS) - 1);
            const ImageLevel* t = tg[size_t(y / TS - tr[1]) * tgw + (x / TS - tr[0])];
            if (!t) return 0;
            int lx = std::min(x % TS, t->w - 1), ly = std::min(y % TS, t->h - 1);
            return t->px[size_t(ly) * t->w + lx];
        };
        double det = IM.a * IM.d - IM.b * IM.c;
        if (std::fabs(det) < 1e-12) return;
        float unit[4] = {0, 0, 1, 1};
        DevBox b = xfBox(IM, unit);
        int x0 = std::max({0, cl.x0, ifloor(b.x0)}), x1 = std::min({W_, cl.x1, iceil(b.x1)});
        int y0 = std::max({Y0_, cl.y0, ifloor(b.y0)}), y1 = std::min({Y1_, cl.y1, iceil(b.y1)});
        if (x0 >= x1 || y0 >= y1) return;
        const Paint& p = (*paints_)[c.paint];
        bool stencil = (c.flags & kStencil) != 0;
        float galpha = c.paint < (*paints_).size() ? (p.fill >> 24) / 255.f : 1.f;
        if (galpha <= 0 && !(grp_ && grp_->knockout)) return;
        galpha = elementAlpha(galpha) * thinAlpha;
        const uint8_t* mk = cl.mask >= 0 ? pool_[size_t(cl.mask)].data() : nullptr;
        // u = (d*(x-e) - c*(y-f))/det, v = (-b*(x-e) + a*(y-f))/det
        double ia = IM.d / det, ic = -IM.c / det, ib = -IM.b / det, id = IM.a / det;
        const int lw = tiled ? sw : L->w, lh = tiled ? sh : L->h;
        const uint32_t* src = tiled ? nullptr : L->px.data();
        // A stencil painted with a shading: the shading's colour at each pixel.
        const ShadeSampler* shade = stencil && p.fillShade ? prepShade(p.fillShade, M) : nullptr;
        if (stencil && p.fillShade && (!shade || !ensureTile())) return;
        if (box) {
            imageBox(*box, bg, IM, x0, y0, x1, y1, galpha, mk);
            st.imagesDrawn++;
            return;
        }
        if (src && !shade && ((IM.b == 0 && IM.c == 0) || (IM.a == 0 && IM.d == 0))) {  // axis-aligned / 90° (scans)
            imageAxisAligned(IM, src, lw, lh, x0, y0, x1, y1, stencil, p.fill, galpha, mk, !tiled && L->opaque, ie.crisp);
            st.imagesDrawn++;
            return;
        }
        const double crispU = std::hypot(IM.a, IM.b) / lw, crispV = std::hypot(IM.c, IM.d) / lh;
        if (src && !shade) {
            const int n = x1 - x0;
            std::vector<uint32_t> cols(static_cast<size_t>(n));
            std::vector<float> as(static_cast<size_t>(n));
            rk::ImageSample s{src, lw, lh, 0, 0, ia, ib, ie.crisp, crispU, crispV, galpha, nullptr, stencil, p.fill};
            for (int y = y0; y < y1; ++y) {
                uint32_t* row = rowAt(y);
                const double dy = y + 0.5 - IM.f;
                s.u = ia * (x0 + 0.5 - IM.e) + ic * dy, s.v = ib * (x0 + 0.5 - IM.e) + id * dy;
                s.m = mk ? mk + size_t(y - Y0_) * W_ + x0 : nullptr;
                k_->sampleRow(cols.data(), as.data(), n, s);
                for (int i = 0; i < n; ++i)
                    if (as[size_t(i)] > kMinCov) put(row[x0 + i], cols[size_t(i)], as[size_t(i)]);
            }
            st.imagesDrawn++;
            return;
        }
        auto fetch = [&](int x, int y) { return src ? src[size_t(y) * lw + x] : fetchTiled(x, y); };
        for (int y = y0; y < y1; ++y) {
            uint32_t* row = rowAt(y);
            double dy = y + 0.5 - IM.f;
            double u = ia * (x0 + 0.5 - IM.e) + ic * dy, v = ib * (x0 + 0.5 - IM.e) + id * dy;
            for (int x = x0; x < x1; ++x, u += ia, v += ib) {
                float ch[4];
                if (!imageChannels(u, v, lw, lh, ie.crisp, crispU, crispV, fetch, ch)) continue;
                float a = ch[3] / 255.f * galpha;
                if (mk) a *= mk[size_t(y - Y0_) * W_ + x] / 255.f;
                if (a <= kMinCov) continue;
                uint32_t col = stencil ? p.fill
                                       : uint32_t(ch[0] + .5f) | uint32_t(ch[1] + .5f) << 8 | uint32_t(ch[2] + .5f) << 16;
                if (shade) {
                    col = shade->at(x + 0.5f, y + 0.5f, x, y - Y0_);
                    a *= float(col >> 24) * (1.f / 255.f);
                    if (a <= kMinCov) continue;
                }
                put(row[x], col, a);
            }
        }
        st.imagesDrawn++;
    }

    // sharpenFraction, for the image code below.
    static double sharpen(double f, double mag) { return sharpenFraction(f, mag); }

    // Fast path kFastImageBox: image ie reduced to grid g, from the page's plan. Where the plan leaves it to the bands,
    // the rows of this one only, and then g is cut to them: made together with those of the draws that follow.
    std::shared_ptr<const ImageLevel> boxLevel(ImageEntry& ie, BoxGrid& g) {
        const auto im = boxPlan_ ? boxPlan_->images.find(&ie) : decltype(boxPlan_->images.find(&ie)){};
        if (!boxPlan_ || im == boxPlan_->images.end()) return ie.boxLevel(g, opt_.fastPaths);
        BoxPlan::Image& pi = im->second;
        const auto at = pi.at.find(g);
        if (at == pi.at.end()) return ie.boxLevel(g, opt_.fastPaths);
        if (pi.whole) {
            boxPlan_->make(&ie, pi, opt_.fastPaths);
            return at->second < pi.levels.size() ? pi.levels[at->second] : nullptr;
        }
        auto cut = [&](const BoxGrid& q) {  // its rows in this band
            BoxGrid r = q;
            r.y0 = std::max(q.y0, Y0_), r.ny = std::min(q.y0 + q.ny, Y1_) - r.y0;
            return r;
        };
        if (boxOf_ != &ie || boxY0_ != Y0_ || boxY1_ != Y1_ || !boxAt_.contains(at->second)) {
            boxAt_.clear();
            boxGrids_.clear();
            boxLevels_.clear();
            size_t bytes = 0;
            for (size_t k = at->second; k < pi.grids.size(); ++k) {
                const BoxGrid r = cut(pi.grids[k]);
                if (r.ny <= 0) continue;
                bytes += BoxPlan::cost(r);
                if (!boxGrids_.empty() && bytes > boxPlan_->bandBytes) break;
                boxAt_.emplace(k, boxGrids_.size());
                boxGrids_.push_back(r);
            }
            if (boxGrids_.empty()) return nullptr;
            const ThreadLimit alone(1);  // the other bands do as much
            st.imagePasses += uint64_t(ie.boxLevels(boxGrids_, boxLevels_, opt_.fastPaths, false, boxPlan_->bandRows));
            boxOf_ = &ie, boxY0_ = Y0_, boxY1_ = Y1_;
        }
        const auto k = boxAt_.find(at->second);
        if (k == boxAt_.end()) return nullptr;
        g = boxGrids_[k->second];
        return boxLevels_[k->second];
    }
    const ImageEntry* boxOf_ = nullptr;  // what boxLevel made last for a band of an image left to them
    int boxY0_ = 0, boxY1_ = 0;
    std::unordered_map<size_t, size_t> boxAt_;  // a grid of the plan's image -> its place in the next two
    std::vector<BoxGrid> boxGrids_;
    std::vector<std::shared_ptr<const ImageLevel>> boxLevels_;

    // Fast path kFastImageBox: level L of grid g (one sample a device pixel) drawn for the image whose unit square
    // goes to device rect IM. A pixel inside the image takes its sample whole; one on its edge, the share of it
    // the image covers, on the samples it covers (through the shared pixels: images that abut fill a pixel
    // between them with no gap).
    void imageBox(const ImageLevel& L, const BoxGrid& g, const Mat& IM, int x0, int y0, int x1, int y1, float galpha,
                  const uint8_t* mk) {
        const double xa = std::min(IM.e, IM.e + IM.a), xb = std::max(IM.e, IM.e + IM.a);
        const double ya = std::min(IM.f, IM.f + IM.d), yb = std::max(IM.f, IM.f + IM.d);
        x0 = std::max(x0, g.x0), x1 = std::min(x1, g.x0 + g.nx);
        y0 = std::max(y0, g.y0), y1 = std::min(y1, g.y0 + g.ny);
        // the share of pixel k inside [lo, hi), and the 8 sample columns (or rows) whose centres are inside
        auto share = [](int k, double lo, double hi, uint32_t& bits) {
            bits = 0;
            for (int s = 0; s < 8; ++s) {
                const double c = k + (s + 0.5) / 8;
                if (c >= lo && c < hi) bits |= 1u << s;
            }
            return std::clamp(std::min(hi, k + 1.0) - std::max(lo, double(k)), 0.0, 1.0);
        };
        std::vector<float>& cx = boxShare_;
        std::vector<uint32_t>& cb = boxBits_;
        cx.resize(size_t(std::max(0, x1 - x0)));
        cb.resize(cx.size());
        for (int x = x0; x < x1; ++x) cx[size_t(x - x0)] = float(share(x, xa, xb, cb[size_t(x - x0)]));
        for (int y = y0; y < y1; ++y) {
            uint32_t rbits;
            const float cy = float(share(y, ya, yb, rbits));
            if (cy <= 0) continue;
            uint64_t rows = 0;  // the sample rows inside, as the mask's bytes
            for (int k = 0; k < 8; ++k)
                if (rbits >> k & 1) rows |= uint64_t(0xff) << (8 * k);
            const int r = y - Y0_;
            uint32_t* row = rowAt(y);
            const uint32_t* src = &L.px[size_t(y - g.y0) * size_t(L.w) + size_t(x0 - g.x0)];
            for (int x = x0; x < x1; ++x) {
                float a = galpha;
                if (mk) a *= mk[size_t(r) * W_ + x] / 255.f;
                if (a <= kMinCov) continue;
                const uint32_t col = src[x - x0] & 0x00ffffffu;
                const float cv = cy * cx[size_t(x - x0)];
                if (cv >= 1.f) {
                    put(row[x], col, a);
                    continue;
                }
                if (cv <= 0.f) continue;
                if (shared_ && !mk) {
                    uint64_t m = 0;
                    const uint32_t cbits = cb[size_t(x - x0)];
                    for (int k = 0; k < 8; ++k) m |= uint64_t(cbits) << (8 * k);
                    m &= rows;
                    sharedPut(r, x, cv, &m, col | 0xff000000u, a);
                } else {
                    put(row[x], col, a * cv);
                }
            }
        }
    }
    std::vector<float> boxShare_;
    std::vector<uint32_t> boxBits_;

    // Axis-aligned or 90-degree-rotated image: the source address of a device pixel is
    // rowPart(y) + colPart(x), each with its own fraction, so both are tabulated once.
    void imageAxisAligned(const Mat& IM, const uint32_t* src, int lw, int lh, int x0, int y0, int x1, int y1,
                          bool stencil, uint32_t fill, float galpha, const uint8_t* mk, bool opaque, bool crisp = false) {
        const bool swap = IM.a == 0 && IM.d == 0;  // x drives v (source rows), y drives u (source columns)
        // non-swap: u = (x + .5 - e) / a, v = (y + .5 - f) / d;  swap: v = (x + .5 - e) / c, u = (y + .5 - f) / b
        {
            // drawn smaller than the level along both axes: each device pixel averages the area it covers
            const double kx = swap ? lh / std::fabs(IM.c) : lw / std::fabs(IM.a);
            const double ky = swap ? lw / std::fabs(IM.b) : lh / std::fabs(IM.d);
            if (kx > 1.0001 && ky > 1.0001) {
                if (!(kx < 2 && ky < 2 &&
                      imageAreaFast(IM, src, lw, lh, x0, y0, x1, y1, swap, opaque && !stencil, stencil, fill, galpha, mk)))
                    imageAreaAligned(IM, src, lw, lh, x0, y0, x1, y1, swap, stencil, fill, galpha, mk);
                return;
            }
        }
        // Device pixels per sample along the columns (u) and the rows (v): enlarged crisp images keep sharp
        // sample edges, the blend between two samples squeezed into the pixel their edge crosses.
        const double magU = swap ? std::fabs(IM.b) / lw : std::fabs(IM.a) / lw;
        const double magV = swap ? std::fabs(IM.c) / lh : std::fabs(IM.d) / lh;
        // sample grid: sx = u*lw - .5 (columns), sy = (1 - v)*lh - .5 (rows)
        auto axis = [&](double t, bool isV, int32_t& o0, int32_t& o1, uint32_t& f) -> bool {
            if (t < 0 || t >= 1) return false;
            double sc = isV ? (1 - t) * lh - 0.5 : t * lw - 0.5;
            int i = ifloor(sc);
            double fr = sc - i;
            if (crisp) fr = sharpen(fr, isV ? magV : magU);
            f = uint32_t(fr * 256.0);
            int lim = isV ? lh - 1 : lw - 1, mul = isV ? lw : 1;
            o0 = std::clamp(i, 0, lim) * mul;
            o1 = std::clamp(i + 1, 0, lim) * mul;
            return true;
        };
        std::vector<int32_t>& cx0 = cx0_, &cx1 = cx1_;
        std::vector<uint16_t>& cfx = cfx_;
        int n = x1 - x0;
        cx0.resize(size_t(n)); cx1.resize(size_t(n)); cfx.resize(size_t(n));
        int xa = x1, xb = x0;
        for (int i = 0; i < n; ++i) {
            double t = swap ? (x0 + i + 0.5 - IM.e) / IM.c : (x0 + i + 0.5 - IM.e) / IM.a;
            uint32_t f;
            if (!axis(t, swap, cx0[size_t(i)], cx1[size_t(i)], f)) { cx0[size_t(i)] = -1; continue; }
            cfx[size_t(i)] = uint16_t(f);
            xa = std::min(xa, x0 + i); xb = std::max(xb, x0 + i + 1);
        }
        if (xa >= xb) return;
        const int ga = int(galpha * 256.f + .5f);
        // On a layer that is not opaque (Normal blend, no group), opaque samples drawn whole replace the pixels
        // as they do on an opaque page.
        const bool replaces = opaque && !stencil && ga >= 256 && !mk && !grp_ && mode_ == kBlendNormal;
        if (simple_ || replaces) axisRows<true>(IM, src, lw, lh, x0, y0, y1, xa, xb, swap, stencil, fill, ga, mk, axis, opaque);
        else axisRows<false>(IM, src, lw, lh, x0, y0, y1, xa, xb, swap, stencil, fill, ga, mk, axis, opaque);
    }

    // The level samples a device pixel's footprint covers along one axis, each with the share of the footprint it
    // takes. Image edges follow pixel centres, as when sampling (no seams between images that touch): a pixel
    // whose centre is inside is drawn whole, from the part of its footprint inside; shares add up to 1. t0, t1:
    // the pixel's edges in the image's unit square; isV: the axis runs along the source rows (v, flipped). False
    // when the footprint misses the image.
    static bool areaTaps(double t0, double t1, bool isV, int lw, int lh, int& first, std::vector<float>& w) {
        double a = isV ? (1 - t0) * lh : t0 * lw, b = isV ? (1 - t1) * lh : t1 * lw;
        if (a > b) std::swap(a, b);
        const double lim = isV ? lh : lw;
        w.clear();
        const double mid = (a + b) * 0.5;
        if (!(b - a > 0) || !(mid >= 0 && mid < lim)) return false;  // the pixel's centre outside the image
        a = std::max(a, 0.0);
        b = std::min(b, lim);
        if (b <= a) return false;
        const double len = b - a;  // edge pixels: the mean of the part inside
        first = int(std::floor(a));
        const int last = std::min(int(lim) - 1, std::max(first, int(std::ceil(b)) - 1));
        for (int i = first; i <= last; ++i) w.push_back(float((std::min(b, double(i + 1)) - std::max(a, double(i))) / len));
        return true;
    }

    // areaTaps in 1/256ths for imageAreaFast, without allocating: three weights from t.first, the cumulative
    // shares rounded (they sum to 256), shifted back to keep the three inside. 1: done (t.first -1 when the
    // pixel is outside), 0: more than three samples, or fewer than three in all.
    static int areaTap3(double t0, double t1, bool isV, int lw, int lh, rk::AreaTap& t) {
        t = rk::AreaTap{-1, {0, 0, 0}, 0};  // (the table is reused: nothing left from an earlier image)
        double a = isV ? (1 - t0) * lh : t0 * lw, b = isV ? (1 - t1) * lh : t1 * lw;
        if (a > b) std::swap(a, b);
        const int lim = isV ? lh : lw;
        const double mid = (a + b) * 0.5;
        if (!(b - a > 0) || !(mid >= 0 && mid < lim)) return 1;  // the pixel's centre outside the image
        a = std::max(a, 0.0);
        b = std::min(b, double(lim));
        if (b <= a) return 1;
        const double len = b - a;
        int first = int(std::floor(a));
        const int last = std::min(lim - 1, std::max(first, int(std::ceil(b)) - 1));
        if (last - first >= 3) return 0;
        uint16_t q[3] = {0, 0, 0};
        float cum = 0;
        int prev = 0;
        for (int i = first; i <= last; ++i) {
            cum += float((std::min(b, double(i + 1)) - std::max(a, double(i))) / len);
            const int r = int(std::lround(cum * 256.f));
            q[i - first] = uint16_t(std::max(0, r - prev));
            prev = std::max(prev, r);
        }
        if (first + 3 > lim) {  // keep the three samples inside the line: shift the weights right
            const int sh = first + 3 - lim;
            for (int k = 2; k >= 0; --k) q[k] = k - sh >= 0 ? q[k - sh] : 0;
            first -= sh;
            if (first < 0) return 0;
        }
        t.w[0] = q[0]; t.w[1] = q[1]; t.w[2] = q[2];
        t.sum = uint16_t(q[0] + q[1] + q[2]);
        if (t.sum != 0) t.first = first;
        return 1;
    }

    // imageAreaAligned for a level drawn at most twice smaller than it along each axis: every footprint touches
    // at most three samples per axis, so each pixel sums three weighted samples (a zero weight where it touches
    // fewer), in 1/256ths. Opaque levels: no alpha weighting, only the pixels on the image's edge (covered in
    // part) divide by their coverage. Stencils: the alpha alone, painted with 'fill'. Others: colours
    // premultiplied by alpha. False when a footprint is wider (imageAreaAligned then draws it).
    bool imageAreaFast(const Mat& IM, const uint32_t* src, int lw, int lh, int x0, int y0, int x1, int y1, bool swap,
                       bool opaque, bool stencil, uint32_t fill, float galpha, const uint8_t* mk) {
        if (swap && !opaque) return false;  // turned images with transparency: imageAreaAligned
        const bool premul = !opaque && !stencil;
        const int n = x1 - x0;
        using Tap = rk::AreaTap;
        std::vector<Tap>& xt = areaTaps_;
        xt.resize(size_t(n));
        const double den = swap ? IM.c : IM.a;
        for (int i = 0; i < n; ++i)
            if (!areaTap3((x0 + i - IM.e) / den, (x0 + i + 1 - IM.e) / den, swap, lw, lh, xt[size_t(i)])) return false;
        int fullA = 0, fullB = 0;  // the columns covered whole: one run
        while (fullA < n && xt[size_t(fullA)].sum != 256) ++fullA;
        fullB = fullA;
        while (fullB < n && xt[size_t(fullB)].sum == 256) ++fullB;
        for (int i = fullB; i < n; ++i)
            if (xt[size_t(i)].sum == 256) fullA = fullB = 0;
        // lines reduced along x: r, g, b, - sums (at most 255 * 256), by level line
        AreaLine* lines = areaLines_;
        for (int k = 0; k < 4; ++k) lines[k].idx = -1, lines[k].used = 0;
        uint64_t clock = 0;
        auto line = [&](int idx) -> const uint16_t* {
            AreaLine* l = nullptr;
            for (int k = 0; k < 4; ++k) {
                AreaLine& c = lines[k];
                if (c.idx == idx) { c.used = ++clock; return c.v.data(); }
                if (!l || c.used < l->used) l = &c;  // the least recently used: not one this row fetched (3 at most)
            }
            l->idx = idx;
            l->used = ++clock;
            l->v.resize(size_t(n) * 4 + 8);  // the kernels may read a few lanes past the last pixel's
            if (!swap) {
                k_->areaLine(l->v.data(), n, xt.data(), src + size_t(idx) * lw, premul);
                return l->v.data();
            }
            const uint32_t* base = src + idx;
            const size_t step = size_t(lw);
            uint16_t* o = l->v.data();
            for (int i = 0; i < n; ++i, o += 4) {
                const Tap& t = xt[size_t(i)];
                if (t.first < 0) { o[0] = o[1] = o[2] = o[3] = 0; continue; }
                const uint8_t* p0 = reinterpret_cast<const uint8_t*>(base + size_t(t.first) * step);
                const uint8_t* p1 = reinterpret_cast<const uint8_t*>(base + size_t(t.first + 1) * step);
                const uint8_t* p2 = reinterpret_cast<const uint8_t*>(base + size_t(t.first + 2) * step);
                for (int c = 0; c < 4; ++c)
                    o[c] = uint16_t(t.w[0] * p0[c] + t.w[1] * p1[c] + t.w[2] * p2[c]);
            }
            return l->v.data();
        };
        std::vector<uint32_t>& cols = areaCols_;
        const bool plain = galpha >= 1.f && !mk;
        const double yden = swap ? IM.b : IM.d;
        for (int y = y0; y < y1; ++y) {
            rk::AreaTap ty;
            if (!areaTap3((y - IM.f) / yden, (y + 1 - IM.f) / yden, !swap, lw, lh, ty)) return false;  // (before any row)
            if (ty.first < 0) continue;
            const int first = ty.first;
            const uint32_t w0 = ty.w[0], w1 = ty.w[1], w2 = ty.w[2], ySum = ty.sum;
            const uint16_t* r0 = line(first);
            const uint16_t* r1 = line(first + 1);
            const uint16_t* r2 = line(first + 2);
            uint32_t* row = rowAt(y);
            const uint8_t* mrow = mk ? mk + size_t(y - Y0_) * W_ : nullptr;
            cols.resize(size_t(n));
            k_->areaRow(cols.data(), n, r0, r1, r2, w0, w1, w2);
            auto pixel = [&](int i) {
                const Tap& t = xt[size_t(i)];
                if (t.first < 0) return;
                const uint32_t v = cols[size_t(i)];
                if (!opaque) {  // the alpha sum is the coverage, edges included (outside counts as clear)
                    const uint32_t al = v >> 24;
                    if (al == 0) return;
                    if (al == 255 && plain && simple_) {
                        row[x0 + i] = stencil ? fill | 0xff000000u : v;
                        return;
                    }
                    float cov = float(al) * (1.f / 255.f) * galpha;
                    if (mrow) cov *= mrow[x0 + i] * (1.f / 255.f);
                    if (cov <= kMinCov) return;
                    uint32_t col = fill;
                    if (!stencil) {  // un-premultiplied: c * 255 / alpha, rounded
                        const uint32_t k = kRecip255[al];
                        col = 0;
                        for (int c = 0; c < 3; ++c)
                            col |= std::min(255u, (((v >> (8 * c)) & 0xff) * k + 32768u) >> 16) << (8 * c);
                    }
                    put(row[x0 + i], col, std::min(1.f, cov));
                    return;
                }
                const uint32_t area = uint32_t(t.sum) * ySum;  // 65536: the whole pixel
                if (area == 65536u) {
                    if (plain) {
                        if (simple_) row[x0 + i] = v | 0xff000000u;
                        else put(row[x0 + i], v & 0xffffffu, 1.f);
                        return;
                    }
                    float cov = galpha;
                    if (mrow) cov *= mrow[x0 + i] * (1.f / 255.f);
                    if (cov > kMinCov) put(row[x0 + i], v & 0xffffffu, std::min(1.f, cov));
                    return;
                }
                // on the image's edge: the sums divided by the part covered
                const size_t o = size_t(i) * 4;
                uint32_t col = 0;
                for (int c = 0; c < 3; ++c) {
                    const uint32_t sum = w0 * r0[o + size_t(c)] + w1 * r1[o + size_t(c)] + w2 * r2[o + size_t(c)];
                    col |= uint32_t((sum + area / 2) / area) << (8 * c);
                }
                float cov = float(area) * (1.f / 65536.f) * galpha;
                if (mrow) cov *= mrow[x0 + i] * (1.f / 255.f);
                if (cov <= kMinCov) return;
                put(row[x0 + i], col, std::min(1.f, cov));
            };
            if (plain && simple_ && opaque && ySum == 256 && fullA < fullB) {  // whole pixels: the sums
                std::memcpy(row + x0 + fullA, cols.data() + fullA, size_t(fullB - fullA) * 4);
                for (int i = 0; i < fullA; ++i) pixel(i);
                for (int i = fullB; i < n; ++i) pixel(i);
            } else if (plain && simple_ && !opaque) {  // clear pixels skipped, opaque ones written
                const uint32_t* cv = cols.data();
                for (int i = 0; i < n; ++i) {
                    const uint32_t v = cv[i], al = v >> 24;
                    if (al == 0) continue;
                    if (al == 255) row[x0 + i] = stencil ? fill | 0xff000000u : v;
                    else pixel(i);
                }
            } else {
                for (int i = 0; i < n; ++i) pixel(i);
            }
        }
        return true;
    }

    // Axis-aligned or 90-degree image drawn smaller than its level: box-filtered, each device pixel the
    // alpha-weighted mean of the samples under it, partly covered samples by the part covered. Separable: lines
    // reduced along x are kept while the rows of the pixels below still use them.
    void imageAreaAligned(const Mat& IM, const uint32_t* src, int lw, int lh, int x0, int y0, int x1, int y1,
                          bool swap, bool stencil, uint32_t fill, float galpha, const uint8_t* mk) {
        const int n = x1 - x0;
        std::vector<int> xFirst(size_t(n), -1), xOff(size_t(n) + 1, 0);
        std::vector<float> xw, tmp;
        for (int i = 0; i < n; ++i) {
            const double den = swap ? IM.c : IM.a;
            xOff[size_t(i) + 1] = xOff[size_t(i)];
            int first;
            if (!areaTaps((x0 + i - IM.e) / den, (x0 + i + 1 - IM.e) / den, swap, lw, lh, first, tmp)) continue;
            xFirst[size_t(i)] = first;
            xw.insert(xw.end(), tmp.begin(), tmp.end());
            xOff[size_t(i) + 1] = int(xw.size());
        }
        // Lines reduced along x, by the index of the level line along y they come from: premultiplied
        // (r, g, b) * a and a, each weighted.
        struct Line { int idx = -1; uint64_t used = 0; std::vector<float> v; };
        std::vector<Line> lines;
        uint64_t clock = 0;
        auto line = [&](int idx) -> const float* {
            for (Line& l : lines)
                if (l.idx == idx) { l.used = ++clock; return l.v.data(); }
            Line* l = nullptr;  // the least recently used: never one this row has fetched (enough slots)
            for (Line& c : lines)
                if (!l || c.used < l->used) l = &c;
            l->idx = idx;
            l->used = ++clock;
            l->v.assign(size_t(n) * 4, 0.f);
            // the level line this reduction reads: x steps one sample along it (by lw when the image is turned)
            const uint32_t* base = swap ? src + idx : src + size_t(idx) * lw;
            const size_t step = swap ? size_t(lw) : 1;
            for (int i = 0; i < n; ++i) {
                const int first = xFirst[size_t(i)];
                if (first < 0) continue;
                float acc[4] = {0, 0, 0, 0};
                const uint32_t* q = base + size_t(first) * step;
                for (int k = xOff[size_t(i)]; k < xOff[size_t(i) + 1]; ++k, q += step) {
                    const uint32_t v = *q;
                    const float wa = xw[size_t(k)] * float(v >> 24);
                    acc[0] += wa * float(v & 0xff);
                    acc[1] += wa * float((v >> 8) & 0xff);
                    acc[2] += wa * float((v >> 16) & 0xff);
                    acc[3] += wa;
                }
                float* o = &l->v[size_t(i) * 4];
                for (int c = 0; c < 4; ++c) o[c] = acc[c];
            }
            return l->v.data();
        };
        std::vector<float> yw;
        std::vector<const float*> rows;
        for (int y = y0; y < y1; ++y) {
            const double den = swap ? IM.b : IM.d;
            int first;
            if (!areaTaps((y - IM.f) / den, (y + 1 - IM.f) / den, !swap, lw, lh, first, yw)) continue;
            // as many slots as this row's lines (grown before any is fetched: no pointer moves after)
            while (lines.size() < std::max<size_t>(4, yw.size())) lines.emplace_back();
            rows.assign(yw.size(), nullptr);
            for (size_t k = 0; k < yw.size(); ++k) rows[k] = line(first + int(k));
            uint32_t* row = rowAt(y);
            const uint8_t* mrow = mk ? mk + size_t(y - Y0_) * W_ : nullptr;
            const size_t ny = yw.size();
            for (int i = 0; i < n; ++i) {
                if (xFirst[size_t(i)] < 0) continue;
                float acc[4] = {0, 0, 0, 0};
                for (size_t k = 0; k < ny; ++k) {
                    const float* p = rows[k] + size_t(i) * 4;
                    const float w = yw[k];
                    for (int c = 0; c < 4; ++c) acc[c] += w * p[c];
                }
                const float a = acc[3];
                if (a <= 0) continue;
                float cov = a * (1.f / 255.f) * galpha;
                if (mrow) cov *= mrow[x0 + i] * (1.f / 255.f);
                if (cov <= kMinCov) continue;
                const float ia = 1.f / a;
                const uint32_t col = stencil ? fill
                                             : uint32_t(std::min(255.f, acc[0] * ia + .5f)) |
                                                   uint32_t(std::min(255.f, acc[1] * ia + .5f)) << 8 |
                                                   uint32_t(std::min(255.f, acc[2] * ia + .5f)) << 16;
                put(row[x0 + i], col, std::min(1.f, cov));
            }
        }
    }

    template <bool Simple, class Axis>
    void axisRows(const Mat& IM, const uint32_t* src, int lw, int lh, int x0, int y0, int y1, int xa, int xb, bool swap,
                  bool stencil, uint32_t fill, int ga, const uint8_t* mk, Axis& axis, bool opaque) {
        (void)lw; (void)lh;
        // raw restrict pointers: pixel stores (uint32_t) may otherwise alias the int32 tables
        const int32_t* __restrict cx0 = cx0_.data();
        const int32_t* __restrict cx1 = cx1_.data();
        const uint16_t* __restrict cfx = cfx_.data();
        for (int y = y0; y < y1; ++y) {
            double t = swap ? (y + 0.5 - IM.f) / IM.b : (y + 0.5 - IM.f) / IM.d;
            int32_t b0, b1;
            uint32_t fy;
            if (!axis(t, !swap, b0, b1, fy)) continue;
            const uint32_t* r0 = src + b0;
            const uint32_t* r1 = src + b1;
            uint32_t* row = rowAt(y);
            const uint8_t* mrow = mk ? mk + size_t(y - Y0_) * W_ : nullptr;
            if constexpr (Simple) {
                const size_t o = size_t(xa - x0);
                const rk::ImageRow s{r0, r1, cx0 + o, cx1 + o, cfx + o, fy, uint32_t(ga), mrow ? mrow + xa : nullptr,
                                     stencil, fill, opaque && !stencil && ga >= 256 && !mrow};
                k_->imageRow(row + xa, xb - xa, s);
                continue;
            }
            for (int x = xa; x < xb; ++x) {
                const size_t i = size_t(x - x0);
                const int32_t i0 = cx0[i];
                if (i0 < 0) continue;
                const int32_t i1 = cx1[i];
                const uint32_t q00 = r0[i0], q10 = r0[i1], q01 = r1[i0], q11 = r1[i1];
                if (((q00 | q10 | q01 | q11) >> 24) == 0) continue;  // fully transparent (sparse stencil masks)
                const uint32_t fx = cfx[i];
                auto lerp2 = [&](int k) -> uint32_t {  // 0 .. 255 * 65536
                    uint32_t t0 = ((q00 >> k) & 0xff) * (256 - fx) + ((q10 >> k) & 0xff) * fx;
                    uint32_t t1 = ((q01 >> k) & 0xff) * (256 - fx) + ((q11 >> k) & 0xff) * fx;
                    return t0 * (256 - fy) + t1 * fy;
                };
                uint32_t a16 = ((q00 & q10 & q01 & q11) >> 24) == 255 ? 255u << 16 : lerp2(24);
                uint32_t a = uint32_t((uint64_t(a16) * uint32_t(ga)) >> 8);
                if (mrow) a = uint32_t((uint64_t(a) * mrow[x]) / 255);
                if (a <= (255u << 16) / 256) continue;  // kMinCov
                uint32_t col = stencil ? fill
                                       : ((lerp2(0) + 32768) >> 16) | ((lerp2(8) + 32768) >> 16) << 8 |
                                             ((lerp2(16) + 32768) >> 16) << 16;
                put(row[x], col, float(a) * (1.f / (255.f * 65536.f)));
            }
        }
    }

    // ---- clips --------------------------------------------------------------------------------
    bool rectClip(const DL& d, const Cmd& c, const Mat& M, int r[4]) {
        float b[4];
        if (!rectBox(d, c, M, b)) return false;
        r[0] = int(std::lround(std::clamp(b[0], -1e6f, 1e6f))); r[1] = int(std::lround(std::clamp(b[1], -1e6f, 1e6f)));
        r[2] = int(std::lround(std::clamp(b[2], -1e6f, 1e6f))); r[3] = int(std::lround(std::clamp(b[3], -1e6f, 1e6f)));
        // A rectangle thinner than a pixel across a pixel edge rounds to nothing: it clips by its mask.
        return (r[0] < r[2] || !(b[0] < b[2])) && (r[1] < r[3] || !(b[1] < b[3]));
    }

    // A plain clip, then an opaque solid fill, normal blend, of a rectangle that contains the clip's box, drawn
    // straight on the page: every pixel that clip leaves fully visible gets the fill's colour, whatever was there.
    bool coversNext(const DL& d, const Cmd& clip, const Cmd& fill, const Mat& M) {
        if (clip.op != Op::ClipPush || (clip.flags & kSoftMask) || fill.op != Op::Path) return false;
        if (!simd_ || nest_ != 0 || transparent_ || grp_ || pd_.hidden(fill, opt_.ocgHidden)) return false;
        if (!(fill.flags & kFill) || fill.paint >= (*paints_).size()) return false;
        const Paint& p = (*paints_)[fill.paint];
        if ((p.fill >> 24) != 255 || p.fillShade || p.blend != kBlendNormal) return false;
        float r[4];
        if (!rectBox(d, fill, M, r) || !(std::min(r[2] - r[0], r[3] - r[1]) >= vpx_)) return false;  // not a thin fill
        const Clip& cur = clips_.back();  // the next clip's box lies within it
        return r[0] <= float(cur.x0) && r[1] <= float(cur.y0) && r[2] >= float(cur.x1) && r[3] >= float(cur.y1);
    }
    struct Hide {
        bool on = false;
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        const MaskBuf* mb = nullptr;  // nullptr: the whole box is fully visible
    };
    Hide hide_;

    // The device box of a path that is one axis-aligned rectangle.
    // A stroke of straight pieces (each a move and a line) along device axes with butt or square caps, solid,
    // at least two pixels wide: each piece fills a rectangle, as rectBox gives one. Up to kStrokeRects pieces.
    static constexpr int kStrokeRects = 16;
    int strokeRects(const DL& d, const Cmd& c, const Mat& M, float sc, const Paint& p, float r[][4]) {
        if (c.b < 2 || c.b % 2 || c.b > 2 * kStrokeRects || p.dash || p.pen || p.cap == 1 || !(p.width * sc >= 2.f)) return 0;
        PathData pd = pathOf(d, c, M, -1.f);
        const float hw = p.width * sc * 0.5f, ext = p.cap == 2 ? hw : 0.f;
        int n = 0;
        for (uint32_t i = 0; i < c.b; i += 2, ++n) {
            if (Verb(pd.verbs[i]) != Verb::Move || Verb(pd.verbs[i + 1]) != Verb::Line) return 0;
            const Pt a = xf(M, pd.pts[2 * i], pd.pts[2 * i + 1]), b = xf(M, pd.pts[2 * i + 2], pd.pts[2 * i + 3]);
            float* q = r[n];
            if (std::fabs(a.x - b.x) <= 1e-3f && std::fabs(a.y - b.y) > 1e-3f) {
                q[0] = a.x - hw; q[2] = a.x + hw;
                q[1] = std::min(a.y, b.y) - ext; q[3] = std::max(a.y, b.y) + ext;
            } else if (std::fabs(a.y - b.y) <= 1e-3f && std::fabs(a.x - b.x) > 1e-3f) {
                q[1] = a.y - hw; q[3] = a.y + hw;
                q[0] = std::min(a.x, b.x) - ext; q[2] = std::max(a.x, b.x) + ext;
            } else {
                return 0;
            }
            if (!std::isfinite(q[0] + q[1] + q[2] + q[3])) return 0;
        }
        return n;
    }

    bool rectBox(const DL& d, const Cmd& c, const Mat& M, float r[4]) {
        if (c.b < 4 || c.b > 6) return false;
        PathData pd = pathOf(d, c, M, -1.f);
        const float* p = pd.pts;
        Pt q[5];
        int n = 0;
        for (uint32_t i = 0; i < c.b; ++i) {
            Verb v = Verb(pd.verbs[i]);
            if (v == Verb::Cubic) return false;
            if (v == Verb::Close) continue;
            if (n >= 5 || (v == Verb::Move && i != 0)) return false;
            q[n++] = xf(M, p[0], p[1]);
            p += 2;
        }
        if (n == 5) {
            if (std::fabs(q[4].x - q[0].x) > 1e-3f || std::fabs(q[4].y - q[0].y) > 1e-3f) return false;
            n = 4;
        }
        if (n != 4) return false;
        for (int i = 0; i < 4; ++i) {
            Pt a = q[i], b = q[(i + 1) % 4];
            if (std::fabs(a.x - b.x) > 1e-3f && std::fabs(a.y - b.y) > 1e-3f) return false;
        }
        float x0 = q[0].x, x1 = q[0].x, y0 = q[0].y, y1 = q[0].y;
        for (int i = 1; i < 4; ++i) {
            x0 = std::min(x0, q[i].x); x1 = std::max(x1, q[i].x);
            y0 = std::min(y0, q[i].y); y1 = std::max(y1, q[i].y);
        }
        r[0] = x0; r[1] = y0; r[2] = x1; r[3] = y1;
        return true;
    }

    void pushClip(const DL& d, const Cmd& c, const Mat& M) {
        const Clip& parent = clips_.back();
        Clip nc{parent.x0, parent.y0, parent.x1, parent.y1};
        nc.mask = parent.mask;
        std::copy(parent.pb, parent.pb + 4, nc.pb);
        if (validBox(d.box(c))) {
            const DevBox b = xfBox(M, d.box(c));
            nc.pb[0] = std::max(nc.pb[0], b.x0), nc.pb[1] = std::max(nc.pb[1], b.y0);
            nc.pb[2] = std::min(nc.pb[2], b.x1), nc.pb[3] = std::min(nc.pb[3], b.y1);
        }
        const int at = int(clips_.size());
        nc.chain = (c.flags & kClipJoin) && !(c.flags & kSoftMask) && at > 1 && parent.soft < 0 ? parent.chain : at;
        if ((c.flags & kSoftMask) && c.paint < pd_.softMasks.size()) {
            if (validBox(d.box(c))) {
                DevBox b = xfBox(M, d.box(c));
                nc.x0 = std::max(nc.x0, ifloor(b.x0)); nc.y0 = std::max(nc.y0, ifloor(b.y0));
                nc.x1 = std::min(nc.x1, iceil(b.x1)); nc.y1 = std::min(nc.y1, iceil(b.y1));
            }
            if (nc.x0 < nc.x1 && nc.y0 < nc.y1) {
                nc.pending = true;
                nc.soft = int(c.paint);
                nc.d = &d; nc.c = &c; nc.M = M;
                pendingFrom_ = std::min(pendingFrom_, at);
            }
            clips_.push_back(nc);
            return;
        }
        if (validBox(d.box(c))) {
            DevBox b = xfBox(M, d.box(c));
            nc.x0 = std::max(nc.x0, ifloor(b.x0)); nc.y0 = std::max(nc.y0, ifloor(b.y0));
            nc.x1 = std::min(nc.x1, iceil(b.x1)); nc.y1 = std::min(nc.y1, iceil(b.y1));
        }
        int r[4];
        if (nc.x0 < nc.x1 && nc.y0 < nc.y1) {
            if (rectClip(d, c, M, r)) {
                st.clipsRect++;
                nc.x0 = std::max(nc.x0, r[0]); nc.y0 = std::max(nc.y0, r[1]);
                nc.x1 = std::min(nc.x1, r[2]); nc.y1 = std::min(nc.y1, r[3]);
                nc.pending = false;  // shares the parent's mask (resolved in ensureMask)
            } else {
                nc.pending = true;
                nc.d = &d; nc.c = &c; nc.M = M;
                pendingFrom_ = std::min(pendingFrom_, at);
            }
        }
        clips_.push_back(nc);
    }

    // A mask slot for clip i made from parentMask: one of its run's that nothing reads any more, or its own.
    int maskSlot(int i, int parentMask) const {
        const Clip& cl = clips_[size_t(i)];
        if (cl.soft >= 0 || cl.chain >= i || parentMask < 0) return i;
        for (int j = i - 1; j >= cl.chain; --j) {
            const Clip& w = clips_[size_t(j)];
            if (w.mask != parentMask) return i;
            if (w.d == nullptr) continue;  // a rectangle sharing it
            return w.soft < 0 && w.from >= cl.chain && w.from != parentMask ? w.from : i;
        }
        return i;
    }

    // Sweeps of large clip paths, kept to be replayed when the same path is pushed again over another mask. A
    // sweep refers to its clip command (the display lists stand while the page is drawn) instead of keeping a copy
    // of the path.
    struct ClipLog {
        uint64_t hash = 0, used = 0;
        bool ok = false;
        const DL* d = nullptr;
        const Cmd* c = nullptr;
        uint32_t nv = 0;
        double m[6] = {};
        int key[8] = {};
        std::vector<float> ev;  // 0 row x0 x1 cov (span) | 1 row x cov (pixel) | 2 row x0 sums[16] (block)
    };
    static constexpr size_t kClipLogs = 4;
    static constexpr size_t kClipLogMaxFloats = size_t(1) << 20;  // 4 MB
    static uint32_t pointCount(const PathData& pd) {
        uint32_t np = 0;
        for (uint32_t i = 0; i < pd.nv; ++i) {
            const Verb v = Verb(pd.verbs[i]);
            np += v == Verb::Cubic ? 3 : v == Verb::Close ? 0 : 1;
        }
        return np;
    }
    // The kept sweep of clip cl over [sx0, sx1) x [sr0, sr1), if its path, matrix and box are those of one swept
    // before (*hit); otherwise a slot to record this sweep in (*rec).
    void clipLog(const Clip& cl, int sx0, int sx1, int sr0, int sr1, ClipLog** hit, ClipLog** rec) {
        *hit = *rec = nullptr;
        const bool clamped = cl.c->bb[0] == -32768 || cl.c->bb[1] == -32768 || cl.c->bb[2] == 32767 || cl.c->bb[3] == 32767;
        const bool inside = !clamped && validBox(cl.d->box(*cl.c)) && insideWidth(xfBox(cl.M, cl.d->box(*cl.c)));
        const int key[8] = {sx0, sx1, sr0, sr1, Y0_, W_, int(cl.c->flags & (kClipEvenOdd | kChunked)) | (inside ? 2 : 0), 0};
        const double m[6] = {cl.M.a, cl.M.b, cl.M.c, cl.M.d, cl.M.e, cl.M.f};
        auto same = [&](const ClipLog& L) { return L.ok && !memcmp(L.key, key, sizeof key) && !memcmp(L.m, m, sizeof m); };
        // The same geometry of the same list: the same path, without reading it.
        for (ClipLog& L : clipLogs_)
            if (same(L) && L.d == cl.d && L.c->a == cl.c->a && L.c->b == cl.c->b && L.c->c == cl.c->c) {
                L.used = ++clipLogTick_;
                *hit = &L;
                return;
            }
        const PathData pd = pathOf(*cl.d, *cl.c, cl.M, 1.f);
        const uint32_t np = pointCount(pd);
        uint64_t h = 1469598103934665603ull;
        auto mix = [&](const void* p, size_t n) {
            const uint8_t* b = static_cast<const uint8_t*>(p);
            for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
        };
        mix(pd.verbs, pd.nv);
        mix(pd.pts, size_t(np) * 2 * sizeof(float));
        // A copy of the path elsewhere: compared point by point with the one swept.
        for (ClipLog& L : clipLogs_)
            if (same(L) && L.hash == h && L.nv == pd.nv) {
                const std::vector<uint8_t> verbs(pd.verbs, pd.verbs + pd.nv);
                const std::vector<float> pts(pd.pts, pd.pts + size_t(np) * 2);
                const PathData q = pathOf(*L.d, *L.c, cl.M, 1.f);
                if (q.nv == pd.nv && !memcmp(q.verbs, verbs.data(), q.nv) &&
                    !memcmp(q.pts, pts.data(), pts.size() * sizeof(float))) {
                    L.used = ++clipLogTick_;
                    *hit = &L;
                    return;
                }
            }
        ClipLog* oldest = &clipLogs_[0];
        for (ClipLog& L : clipLogs_)
            if (!L.ok || L.used < oldest->used) oldest = &L;
        ClipLog& L = *oldest;
        L.ok = false;
        L.hash = h;
        L.used = ++clipLogTick_;
        L.d = cl.d;
        L.c = cl.c;
        L.nv = pd.nv;
        memcpy(L.key, key, sizeof key);
        memcpy(L.m, m, sizeof m);
        L.ev.clear();
        *rec = &L;
    }

    // Materializes, bottom-up, every pending clip in the stack up to 'top'. A clip's effective mask is
    // its own coverage times its parent's effective mask; rectangle clips share their parent's mask.
    void ensureMask(int top) {
        if (tiny_.on)  // a clip made here uses acc_
            for (int i = std::max(1, pendingFrom_); i <= top; ++i)
                if (clips_[size_t(i)].pending) {
                    flushTiny();
                    break;
                }
        for (int i = std::max(1, pendingFrom_); i <= top; ++i) {
            Clip& cl = clips_[size_t(i)];
            int parentMask = clips_[size_t(i - 1)].mask;
            if (!cl.pending) {
                if (cl.d == nullptr) cl.mask = parentMask;  // rectangle: inherit (parent may have just materialized)
                continue;
            }
            const int slot = maskSlot(i, parentMask);
            cl.from = parentMask;
            if (pool_.size() <= size_t(slot)) pool_.resize(size_t(slot) + 1);
            MaskBuf& mb = pool_[size_t(slot)];
            if (mb.px.size() < size_t(W_) * maxH_) {
                mb.px.assign(size_t(W_) * maxH_, 0);
                mb.rows.assign(size_t(maxH_), MaskRow{});
            }
            int sx0 = cl.x0, sx1 = cl.x1, sr0 = std::max(cl.y0 - Y0_, 0), sr1 = std::min(cl.y1 - Y0_, H_);
            const MaskBuf* pb = parentMask >= 0 ? &pool_[size_t(parentMask)] : nullptr;
            const uint8_t* pm = pb ? pb->px.data() : nullptr;
            st.clipsMask++;
            if (cl.soft >= 0) {
                mb.samples = false;
                for (int rr = sr0; rr < sr1; ++rr) memset(&mb.px[size_t(rr) * W_ + sx0], 0, size_t(sx1 - sx0));
                for (MaskRow& mr : mb.rows) mr = MaskRow{0, W_, 0, 0};  // written by a layer: nothing known
                cl.pending = false;  // before rendering: the layer swaps the clip stack out
                std::vector<uint8_t> mm = std::move(mb.px);  // the pool moves with the layer
                renderSoftMask(cl, mm, pm, sr0, sr1);
                pool_[size_t(slot)].px = std::move(mm);
                Clip& cl2 = clips_[size_t(i)];
                cl2.mask = slot;
                continue;
            }
            // With shared edges the clip keeps, per partial byte, the samples it covers (within its parent's),
            // whatever draws first through it in this band: a later shape that combines needs them, and every
            // band height must give it the same.
            const bool smp = shared_ && cl.c->b < kDenseMinVerbs;
            mb.samples = smp;
            uint64_t* sm = nullptr;
            const uint64_t* psm = pb && pb->samples ? pb->smp.data() : nullptr;
            if (smp) {
                if (mb.smp.size() < mb.px.size()) mb.smp.assign(mb.px.size(), 0);
                sm = mb.smp.data();
            }
            const uint8_t* pm0 = pm;
            auto parS = [&](size_t k) -> uint64_t {
                if (!pm0 || pm0[k] == 255) return ~0ull;
                return psm ? psm[k] : 0;
            };
            const bool samplingWas = sampling_;
            sampling_ = smp;
            ClipLog *hit = nullptr, *rec = nullptr;
            if (!smp && cl.c->b >= kDenseMinVerbs && !mergedEdges(*cl.d, *cl.c, cl.M)) clipLog(cl, sx0, sx1, sr0, sr1, &hit, &rec);
            bool eo = (cl.c->flags & kClipEvenOdd) != 0;
            if (!hit && (cl.c->flags & kClipOpposite)) {  // the seams between its pieces closed as in a fill
                opposite_ = true;
                startCapture(cl.c->b, kStore);
                emitFill(*cl.d, *cl.c, cl.M);
                densify(eo);
                opposite_ = false;
            } else if (!hit) {
                emitFill(*cl.d, *cl.c, cl.M);
            }
            uint8_t* m = mb.px.data();
            // Rows are written in order and, within a row, left to right: the bytes between writes are
            // cleared as the cursor passes them, and only where the row's old bytes may be non-zero.
            int cr = -1, cx = 0, next = sr0;
            MaskRow old{}, nr{};
            auto clear = [&](int row, int a, int b) {
                a = std::max(a, old.z0); b = std::min(b, old.z1);
                if (a < b) memset(m + size_t(row) * W_ + a, 0, size_t(b - a));
            };
            auto endRow = [&]() {
                if (cr < 0) return;
                clear(cr, cx, sx1);
                MaskRow& mr = mb.rows[size_t(cr)];
                if (pm) {  // bytes where the parent is 0 are 0
                    const MaskRow& pr = pb->rows[size_t(cr)];
                    nr.z0 = std::max(nr.z0, pr.z0); nr.z1 = std::min(nr.z1, pr.z1);
                    if (nr.z0 >= nr.z1) nr.z0 = nr.z1 = 0;
                }
                if (old.z0 < old.z1 && (old.z0 < sx0 || old.z1 > sx1)) {  // old bytes outside the box are kept
                    if (nr.z0 < nr.z1) { nr.z0 = std::min(nr.z0, old.z0); nr.z1 = std::max(nr.z1, old.z1); }
                    else { nr.z0 = old.z0; nr.z1 = old.z1; }
                }
                mr = nr;
                cr = -1;
            };
            auto toRow = [&](int row) {  // row >= every row seen so far
                if (row == cr) return;
                endRow();
                for (; next < row; ++next) {  // rows nothing touches: cleared over the box
                    old = mb.rows[size_t(next)];
                    clear(next, sx0, sx1);
                    nr = MaskRow{};
                    cr = next; cx = sx1;
                    endRow();
                }
                old = mb.rows[size_t(row)];
                nr = MaskRow{};
                cr = row; cx = sx0; next = row + 1;
            };
            auto wrote = [&](int a, int b) {  // [a, b) written in row cr
                if (nr.z0 >= nr.z1) { nr.z0 = a; nr.z1 = b; }
                else nr.z1 = b;
                cx = b;
            };
            auto full = [&](int a, int b) {  // [a, b) of row cr is 255: keep the longest such run
                if (b - a > nr.f1 - nr.f0) { nr.f0 = a; nr.f1 = b; }
            };
            auto put = [&](int row, int x, float cv) {
                if (row < sr0 || row >= sr1 || x < sx0 || x >= sx1) return;
                toRow(row);
                clear(row, cx, x);
                size_t k = size_t(row) * W_ + x;
                float par = pm ? pm[k] / 255.f : 1.f;
                m[k] = uint8_t(std::min(1.f, cv) * par * 255.f + 0.5f);
                if (sm) {
                    const uint64_t o = ownSamples(pixMask_, cv), q = parS(k);
                    sm[k] = o & q;
                    if (pm) m[k] = clipBoth(cv, o, pm[k], q);
                }
                wrote(x, x + 1);
            };
            auto span = [&](int row, int x0, int x1, float cv) {  // same values as put() pixel by pixel
                if (row < sr0 || row >= sr1) return;
                x0 = std::max(x0, sx0); x1 = std::min(x1, sx1);
                if (x0 >= x1) return;
                toRow(row);
                clear(row, cx, x0);
                uint8_t* o = m + size_t(row) * W_;
                const float v = std::min(1.f, cv);
                if (sm && v >= 1.f - kMinCov && pm) {  // the parent's bytes: its samples where they are partial
                    const MaskRow& pr = pb->rows[size_t(row)];
                    const size_t rk = size_t(row) * W_;
                    const int a0 = std::min(x1, std::max(x0, pr.f0)), a1 = std::max(a0, std::min(x1, pr.f1));
                    for (int x = x0; x < a0; ++x) sm[rk + x] = parS(rk + x);
                    for (int x = a1; x < x1; ++x) sm[rk + x] = parS(rk + x);
                } else if (sm) {  // partial all along
                    const uint64_t own = ownSamples(spanMask_, v);
                    for (int x = x0; x < x1; ++x) sm[size_t(row) * W_ + x] = own & parS(size_t(row) * W_ + x);
                    if (pm) {  // both partial somewhere: by their samples
                        wrote(x0, x1);
                        const uint8_t* q = pm + size_t(row) * W_;
                        for (int x = x0; x < x1; ++x) o[x] = clipBoth(v, own, q[x], parS(size_t(row) * W_ + x));
                        return;
                    }
                }
                wrote(x0, x1);
                const uint8_t whole = uint8_t(v * 1.f * 255.f + 0.5f);  // the value where the parent is 255
                if (whole < 255) {
                    if (!pm) { memset(o + x0, whole, size_t(x1 - x0)); return; }
                    const uint8_t* q = pm + size_t(row) * W_;
                    for (int x = x0; x < x1; ++x) o[x] = uint8_t(v * (q[x] / 255.f) * 255.f + 0.5f);
                    return;
                }
                // 255 where the parent is 255 (or there is none); bytes already 255 are skipped
                int f0 = x0, f1 = x1;
                if (pm) {
                    const MaskRow& pr = pb->rows[size_t(row)];
                    f0 = std::max(x0, pr.f0); f1 = std::min(x1, pr.f1);
                }
                if (f0 >= f1) { f0 = f1 = x0; }
                else full(f0, f1);
                int k0 = std::max(f0, old.f0), k1 = std::min(f1, old.f1);
                if (k0 >= k1) k0 = k1 = f0;
                const uint8_t* q = pm ? pm + size_t(row) * W_ : nullptr;
                auto fill = [&](int a, int b) {
                    if (a >= b) return;
                    if (!q) memset(o + a, 255, size_t(b - a));
                    else if (v >= 1.f) memcpy(o + a, q + a, size_t(b - a));  // the same values
                    else for (int x = a; x < b; ++x) o[x] = uint8_t(v * (q[x] / 255.f) * 255.f + 0.5f);
                };
                fill(x0, k0);
                fill(k1, x1);
            };
            auto block = [&](int row, int bx0, const float* sums) {
                if (!simd_) return false;
                const int a = std::max(bx0, sx0), b = std::min(bx0 + 16, sx1);
                if (row < sr0 || row >= sr1 || a >= b) return true;  // put() writes nothing there
                const size_t k = size_t(row) * W_ + size_t(bx0);
                uint8_t tmp[16];
                uint8_t* o = (a == bx0 && b == bx0 + 16) ? m + k : tmp;
                if (!k_->maskBlock(o, pm ? pm + k : nullptr, sums, eo)) return false;
                toRow(row);
                clear(row, cx, a);
                if (o == tmp) memcpy(m + size_t(row) * W_ + a, tmp + (a - bx0), size_t(b - a));
                if (sm)
                    for (int x = a; x < b; ++x) {
                        const size_t kx = k + size_t(x - bx0);
                        const float cvx = coverage(sums[x - bx0], eo);
                        const uint64_t ow = ownSamples(sampling_ ? blockMasks_ + (x - bx0) : nullptr, cvx), q = parS(kx);
                        sm[kx] = ow & q;
                        if (pm && pm[kx] != 255 && pm[kx] != 0 && cvx > kMinCov)  // as put() writes it
                            m[kx] = clipBoth(cvx, ow, pm[kx], q);
                    }
                wrote(a, b);
                return true;
            };
            if (hit) {  // the same calls the sweep made, over this clip's parent
                st.clipsReplayed++;
                const float* e = hit->ev.data();
                const float* end = e + hit->ev.size();
                while (e < end) {
                    if (e[0] == 0) span(int(e[1]), int(e[2]), int(e[3]), e[4]), e += 5;
                    else if (e[0] == 1) put(int(e[1]), int(e[2]), e[3]), e += 4;
                    else block(int(e[1]), int(e[2]), e + 3), e += 19;
                }
            } else if (rec) {
                std::vector<float>& ev = rec->ev;
                bool over = false;
                auto room = [&](size_t n) { return !over && !(over = ev.size() + n > kClipLogMaxFloats); };
                sweepAll(
                    eo,
                    [&](int row, int x0, int x1, float cv) {
                        if (room(5)) ev.insert(ev.end(), {0.f, float(row), float(x0), float(x1), cv});
                        span(row, x0, x1, cv);
                    },
                    [&](int row, int x, float cv) {
                        if (room(4)) ev.insert(ev.end(), {1.f, float(row), float(x), cv});
                        put(row, x, cv);
                    },
                    [&](int row, int bx0, const float* sums) {
                        const bool took = block(row, bx0, sums);
                        if (took && room(19)) {
                            ev.insert(ev.end(), {2.f, float(row), float(bx0)});
                            ev.insert(ev.end(), sums, sums + 16);
                        }
                        return took;
                    },
                    sx0, sx1);
                rec->ok = !over;
                if (over) std::vector<float>().swap(ev);
            } else {
                sweepAll(eo, span, put, block, sx0, sx1);
            }
            sampling_ = samplingWas;
            endRow();
            for (; next < sr1; ++next) {
                old = mb.rows[size_t(next)];
                clear(next, sx0, sx1);
                nr = MaskRow{};
                cr = next; cx = sx1;
                endRow();
            }
            cl.pending = false;
            cl.mask = slot;
            shrinkToMask(cl, mb, sr0, sr1);
        }
        pendingFrom_ = std::max(pendingFrom_, top + 1);
    }

    // Narrows a clip's box to the pixels its mask leaves visible in this band.
    void shrinkToMask(Clip& cl, const MaskBuf& mb, int sr0, int sr1) {
        int r0 = -1, r1 = -1, x0 = cl.x1, x1 = cl.x0;
        for (int r = sr0; r < sr1; ++r) {
            const uint8_t* row = mb.px.data() + size_t(r) * W_;
            const MaskRow& mr = mb.rows[size_t(r)];
            int a = std::max(cl.x0, mr.z0), b = std::min(cl.x1, mr.z1);
            uint64_t w;
            while (b - a >= 8 && (memcpy(&w, row + a, 8), w == 0)) a += 8;
            while (a < b && !row[a]) ++a;
            if (a >= b) continue;
            while (b - a >= 8 && (memcpy(&w, row + b - 8, 8), w == 0)) b -= 8;
            while (!row[b - 1]) --b;
            if (r0 < 0) r0 = r;
            r1 = r + 1;
            x0 = std::min(x0, a);
            x1 = std::max(x1, b);
        }
        if (r0 < 0) { cl.x1 = cl.x0; return; }
        cl.x0 = x0; cl.x1 = x1;
        cl.y0 = std::max(cl.y0, Y0_ + r0);
        cl.y1 = std::min(cl.y1, Y0_ + r1);
    }

    // ---- exact overlaps (RasterOptions::exactOverlaps) ------------------------------------------
    // A wide stroke is emitted as convex pieces (segment quads, joins, caps) and area accumulation adds them
    // up: where two overlap inside a pixel that neither covers, the pixel gets the sum of their areas rather than
    // the area of their union. With the option, the pieces are kept as they are emitted; after the stroke, every
    // pixel touched by the intersection of two pieces gets the area of the union of the pieces in it (each
    // clipped to the pixel, then inclusion-exclusion over their intersections; with more than five, sample
    // lines). The change is written as a difference at that pixel and its negation at the next, so the row's
    // sums beyond the pixel, and every other pixel, stay as accumulated.
    struct Piece { uint32_t off; uint32_t n; float x0, y0, x1, y1; };
    static constexpr size_t kMaxPieces = 1 << 16;  // per stroke and band; beyond, the stroke keeps the sum
    static constexpr int kPieceBin = 16;              // pixels per side of the bins pairing pieces
    static constexpr size_t kMaxOverlapsPerPiece = 2;  // beyond, the stroke keeps the sum (see exactCells)
    static constexpr size_t kMaxBoxPairsPerPiece = 3;  // pairs of pieces whose boxes meet: the same, found sooner
    static constexpr double kMaxPieceDensity = 4;      // pieces' box area over the stroke's: the same, sooner still
    static constexpr int kMaxPieceVerts = 160;     // a clipped piece: at most its own vertices plus four
    std::vector<Piece> pieces_;
    std::vector<Pt> piecePts_;
    bool recPieces_ = false, piecesBad_ = false;
    std::vector<uint32_t> pieceBins_;   // the pieces of each bin, from binStart_
    std::vector<uint32_t> binStart_;
    struct OverlapAt { uint64_t key; uint32_t pair; float area; };  // key: row << 32 | x
    std::vector<OverlapAt> ovAt_;  // the overlaps at pixels where several pairs overlap
    // Per pixel of the band: the pair overlapping there plus one (0 none, kSeveral several) and its area; and the
    // pixels set, to clear them
    static constexpr uint32_t kSeveral = ~0u;
    std::vector<uint32_t> ovFirst_;
    std::vector<float> ovArea_;
    std::vector<uint32_t> ovTouched_;
    void clearOverlaps() {
        for (uint32_t i : ovTouched_) ovFirst_[i] = 0;
        ovTouched_.clear();
        ovAt_.clear();
        pieces_.clear(); piecePts_.clear();
    }
    std::vector<float> pairAcc_;
    std::vector<std::pair<uint32_t, uint32_t>> pairPieces_;
    std::vector<uint32_t> cellPieces_;
    std::vector<uint32_t> binFill_;
    std::vector<std::pair<float, uint32_t>> byLeft_;
    std::vector<std::pair<uint32_t, uint32_t>> boxPairs_;  // pairs of pieces whose boxes meet, each once
    std::vector<std::pair<uint32_t, uint32_t>> pairPoly_;  // offset and size in pairPts_ of each pair's intersection
    std::vector<Pt> pairPts_;  // the area of one intersection, accumulated over its box

    // Accumulates the edge a-b of a polygon into pairAcc_ (rows py0..py1, columns from px0, lw per row): summed
    // along each row, the values give the polygon's area in each pixel (with x beyond the right edge clamped).
    void areaLine(Pt a, Pt b, int px0, int py0, int py1, int lw) {
        if (a.y == b.y) return;
        float dir = 1.f;
        if (a.y > b.y) { std::swap(a, b); dir = -1.f; }
        const float dxdy = (b.x - a.x) / (b.y - a.y);
        const float ys = std::max(a.y, float(py0)), ye = std::min(b.y, float(py1));
        if (ys >= ye) return;
        float x = a.x + (ys - a.y) * dxdy;
        const float xmax = float(lw - 2);
        for (int y = int(std::floor(ys)); float(y) < ye; ++y) {
            const float y0 = std::max(float(y), ys), y1 = std::min(float(y + 1), ye), dy = y1 - y0;
            const float xn = x + dxdy * dy, d = dy * dir;
            float* row = &pairAcc_[size_t(y - py0) * size_t(lw)];
            float l = std::clamp(std::min(x, xn) - float(px0), 0.f, xmax), r = std::clamp(std::max(x, xn) - float(px0), 0.f, xmax);
            const int li = int(l), ri = int(std::ceil(r));
            if (ri <= li + 1) {  // within one pixel
                const float m = 0.5f * (l + r) - float(li);
                row[li] += d * (1.f - m);
                row[li + 1] += d * m;
            } else {
                const float sinv = 1.f / (r - l), lf = l - float(li), rf = r - float(ri) + 1.f;
                const float a0 = 0.5f * sinv * (1.f - lf) * (1.f - lf), am = 0.5f * sinv * rf * rf;
                row[li] += d * a0;
                if (ri == li + 2) row[li + 1] += d * (1.f - a0 - am);
                else {
                    const float a1 = sinv * (1.5f - lf);
                    row[li + 1] += d * (a1 - a0);
                    for (int xi = li + 2; xi < ri - 1; ++xi) row[xi] += d * sinv;
                    const float a2 = a1 + float(ri - li - 3) * sinv;
                    row[ri - 1] += d * (1.f - a2 - am);
                }
                row[ri] += d * am;
            }
            x = xn;
        }
    }

    void recordPiece(const Pt* q, int n) {
        if (capture_ == kMeasure || capture_ == kStoreOnly || piecesBad_) return;
        const float area = polyArea(q, n);
        float x0 = q[0].x, x1 = q[0].x, y0 = q[0].y, y1 = q[0].y;
        for (int i = 1; i < n; ++i) { x0 = std::min(x0, q[i].x); x1 = std::max(x1, q[i].x); y0 = std::min(y0, q[i].y); y1 = std::max(y1, q[i].y); }
        if (!std::isfinite(area + x0 + x1 + y0 + y1) || n + 4 > kMaxPieceVerts) { piecesBad_ = true; return; }
        if (!(std::fabs(area) > 1e-9f) || y1 <= float(Y0_) || y0 >= float(Y1_) || x1 <= 0 || x0 >= float(W_)) return;
        if (pieces_.size() >= kMaxPieces) { piecesBad_ = true; return; }
        pieces_.push_back({uint32_t(piecePts_.size()), uint32_t(n), x0, y0, x1, y1});
        if (area > 0) piecePts_.insert(piecePts_.end(), q, q + n);
        else for (int i = n - 1; i >= 0; --i) piecePts_.push_back(q[i]);
    }

    // a (na vertices) clipped by the convex polygon b (positive orientation, nb vertices) into out; returns its
    // vertex count. tmp holds kMaxPieceVerts points.
    static int clipConvex(const Pt* a, int na, const Pt* b, int nb, Pt* out, Pt* tmp) {
        Pt* const bufs[2] = {out, tmp};
        const Pt* src = a;
        int n = na;
        for (int e = 0; e < nb && n > 0; ++e) {
            Pt* dst = bufs[(nb - 1 - e) & 1];  // the last edge writes into out
            const Pt e0 = b[e], e1 = b[(e + 1) % nb];
            const float ex = e1.x - e0.x, ey = e1.y - e0.y;
            int m = 0;
            for (int i = 0; i < n && m < kMaxPieceVerts - 1; ++i) {
                const Pt p = src[i], q = src[(i + 1) % n];
                const float sp = ex * (p.y - e0.y) - ey * (p.x - e0.x), sq = ex * (q.y - e0.y) - ey * (q.x - e0.x);
                if (sp >= 0) dst[m++] = p;
                if ((sp >= 0) != (sq >= 0)) {
                    const float t = sp / (sp - sq);
                    dst[m++] = {p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t};
                }
            }
            src = dst;
            n = m;
        }
        if (src != out) std::copy(src, src + n, out);
        return n;
    }
    // Whether an edge of the convex polygon a (positive orientation) has all of b on its outside, or on it within
    // a hair: then the two share no area. Pieces next to each other along a line touch along one such edge.
    static bool separated(const Pt* a, int na, const Pt* b, int nb) {
        for (int e = 0; e < na; ++e) {
            const Pt e0 = a[e], e1 = a[(e + 1) % na];
            const float ex = e1.x - e0.x, ey = e1.y - e0.y, tol = 1e-4f * (std::fabs(ex) + std::fabs(ey));
            bool out = true;
            for (int i = 0; i < nb && out; ++i) out = ex * (b[i].y - e0.y) - ey * (b[i].x - e0.x) <= tol;
            if (out) return true;
        }
        return false;
    }
    // Signed area, from the first vertex: from the origin, the products of page coordinates would lose to rounding
    // what a piece of a pixel measures
    static float polyArea(const Pt* q, int n) {
        float a = 0;
        for (int i = 1; i + 1 < n; ++i)
            a += (q[i].x - q[0].x) * (q[i + 1].y - q[0].y) - (q[i + 1].x - q[0].x) * (q[i].y - q[0].y);
        return 0.5f * a;
    }

    void exactCells() {
        recPieces_ = false;
        const bool bad = piecesBad_;
        piecesBad_ = false;
        if (bad || pieces_.size() < 2) { pieces_.clear(); piecePts_.clear(); return; }
        // bins over the box of the stroke's pieces only
        float sx0 = pieces_[0].x0, sy0 = pieces_[0].y0, sx1 = pieces_[0].x1, sy1 = pieces_[0].y1;
        double pieceArea = 0;
        for (const Piece& pc : pieces_) {
            sx0 = std::min(sx0, pc.x0); sy0 = std::min(sy0, pc.y0); sx1 = std::max(sx1, pc.x1); sy1 = std::max(sy1, pc.y1);
            pieceArea += double(pc.x1 - pc.x0) * double(pc.y1 - pc.y0);
        }
        // Pieces whose boxes cover the stroke's box several times over: a stroke that overlaps itself everywhere,
        // which keeps the sum (see below), found before any pairing
        if (pieceArea > kMaxPieceDensity * std::max(1.0, double(sx1 - sx0) * double(sy1 - sy0))) {
            st.exactSkipped++;
            pieces_.clear(); piecePts_.clear();
            return;
        }
        const float binSide = float(kPieceBin);
        const float ox = std::floor(std::max(sx0, 0.f)), oy = std::floor(std::max(sy0, float(Y0_)));
        const int gw = std::max(1, int((std::min(sx1, float(W_)) - ox) / binSide) + 1);
        const int gh = std::max(1, int((std::min(sy1, float(Y0_ + H_)) - oy) / binSide) + 1);
        auto binX = [&](float x) { return std::clamp(int(std::floor((x - ox) / binSide)), 0, gw - 1); };
        auto binY = [&](float y) { return std::clamp(int(std::floor((y - oy) / binSide)), 0, gh - 1); };
        // the pieces of each bin, in order (a counting sort)
        binStart_.assign(size_t(gw) * gh + 1, 0);
        for (const Piece& pc : pieces_)
            for (int by = binY(pc.y0), by1 = binY(pc.y1); by <= by1; ++by)
                for (int bx = binX(pc.x0), bx1 = binX(pc.x1); bx <= bx1; ++bx) binStart_[size_t(by * gw + bx) + 1]++;
        for (size_t i = 1; i < binStart_.size(); ++i) binStart_[i] += binStart_[i - 1];
        pieceBins_.resize(binStart_.back());
        binFill_.assign(binStart_.begin(), binStart_.end() - 1);
        // placed by their left edges, so each bin's pieces are in that order: a piece meets only those that follow
        // it in its bin until one starts past it
        byLeft_.resize(pieces_.size());
        for (uint32_t k = 0; k < pieces_.size(); ++k) byLeft_[k] = {pieces_[k].x0, k};
        std::sort(byLeft_.begin(), byLeft_.end(), [](const auto& u, const auto& v) { return u.first < v.first; });
        for (const auto& [left, k] : byLeft_) {
            const Piece& pc = pieces_[k];
            for (int by = binY(pc.y0), by1 = binY(pc.y1); by <= by1; ++by)
                for (int bx = binX(pc.x0), bx1 = binX(pc.x1); bx <= bx1; ++bx) pieceBins_[binFill_[size_t(by * gw + bx)]++] = k;
        }
        const Pt* P = piecePts_.data();
        Pt I[kMaxPieceVerts], T[kMaxPieceVerts];
        // Each pair of pieces once (in the bin of the top left corner of their boxes' intersection): where they
        // overlap, the area of their intersection in each pixel its outline passes through. Inside it, a pixel is
        // covered by both pieces, so the clamp already gives it the union.
        ovAt_.clear();
        ovTouched_.clear();
        if (ovFirst_.size() < size_t(S_) * size_t(H_)) { ovFirst_.assign(size_t(S_) * size_t(H_), 0); ovArea_.resize(ovFirst_.size()); }
        pairPieces_.clear();
        pairPoly_.clear();
        pairPts_.clear();
        uint32_t pairs = 0;
        {  // first the pairs whose boxes meet, which costs little: too many, and the stroke keeps the sum (below)
            boxPairs_.clear();
            const size_t most = kMaxBoxPairsPerPiece * pieces_.size() + 64;
            for (int bin = 0; bin < gw * gh && boxPairs_.size() <= most; ++bin) {
                const uint32_t s0 = binStart_[size_t(bin)], s1 = binStart_[size_t(bin) + 1];
                for (uint32_t i = s0; i < s1 && boxPairs_.size() <= most; ++i) {
                    const Piece& A = pieces_[pieceBins_[i]];
                    for (uint32_t j = i + 1; j < s1; ++j) {
                        const Piece& B = pieces_[pieceBins_[j]];
                        if (B.x0 >= A.x1) break;
                        const float ix0 = std::max(A.x0, B.x0), iy0 = std::max(A.y0, B.y0);
                        if (ix0 < std::min(A.x1, B.x1) && iy0 < std::min(A.y1, B.y1) && binY(iy0) * gw + binX(ix0) == bin)
                            boxPairs_.push_back(std::minmax(pieceBins_[i], pieceBins_[j]));
                    }
                }
            }
            if (boxPairs_.size() > most) {
                st.exactSkipped++;
                pieces_.clear(); piecePts_.clear();
                return;
            }
        }
        for (const auto& [pi, pj] : boxPairs_) {
            const Piece &A = pieces_[pi], &B = pieces_[pj];
            if (separated(P + A.off, int(A.n), P + B.off, int(B.n)) || separated(P + B.off, int(B.n), P + A.off, int(A.n))) continue;
            const int ni = clipConvex(P + A.off, int(A.n), P + B.off, int(B.n), I, T);
            // an overlap smaller than this in all can put no pixel half a level off
            if (ni < 3 || !(polyArea(I, ni) > 1.f / 512)) continue;
            const uint32_t pair = pairs++;
            pairPieces_.push_back({pi, pj});
            pairPoly_.push_back({uint32_t(pairPts_.size()), uint32_t(ni)});
            pairPts_.insert(pairPts_.end(), I, I + ni);
            // A stroke that comes back over itself again and again (scribbles, strokes used as fills) has
            // overlaps everywhere, nearly all inside what it covers anyway: it keeps the sum.
            if (pairs > kMaxOverlapsPerPiece * pieces_.size() + 16) {
                st.exactSkipped++;
                clearOverlaps();
                return;
            }
            // its area in each pixel, from one pass of area accumulation over its box
            float bx0 = I[0].x, bx1 = I[0].x, by0 = I[0].y, by1 = I[0].y;
            for (int k = 1; k < ni; ++k) bx0 = std::min(bx0, I[k].x), bx1 = std::max(bx1, I[k].x), by0 = std::min(by0, I[k].y), by1 = std::max(by1, I[k].y);
            const int px0 = std::max(0, int(std::floor(bx0))), px1 = std::min(W_, int(std::ceil(bx1)));
            const int py0 = std::max(Y0_, int(std::floor(by0))), py1 = std::min(Y1_, int(std::ceil(by1)));
            if (px0 >= px1 || py0 >= py1) continue;
            const int lw = px1 - px0 + 2;
            pairAcc_.assign(size_t(lw) * size_t(py1 - py0), 0.f);
            for (int k = 0; k < ni; ++k) areaLine(I[k], I[(k + 1) % ni], px0, py0, py1, lw);
            for (int y = py0; y < py1; ++y) {
                float acc = 0;
                const float* a = &pairAcc_[size_t(y - py0) * size_t(lw)];
                for (int x = px0; x < px1; ++x) {
                    acc += a[x - px0];
                    const float ar = std::fabs(acc);
                    if (!(ar > 1e-7f && ar < 1.f - 1e-6f)) continue;
                    const size_t idx = size_t(y - Y0_) * size_t(S_) + size_t(x);
                    const uint32_t f = ovFirst_[idx];
                    if (f == 0) { ovFirst_[idx] = pair + 1; ovArea_[idx] = ar; ovTouched_.push_back(uint32_t(idx)); continue; }
                    const uint64_t key = uint64_t(y - Y0_) << 32 | uint32_t(x);
                    if (f != kSeveral) { ovAt_.push_back({key, f - 1, ovArea_[idx]}); ovFirst_[idx] = kSeveral; }
                    ovAt_.push_back({key, pair, ar});
                }
            }
        }
        if (ovTouched_.empty()) { clearOverlaps(); return; }
        settleDeep();
        // Left of the stroke's leftmost piece the stroke accumulated nothing (what lies left of the band is
        // accumulated at its column 0): the value at a pixel is the sum from there.
        float minX = float(W_);
        for (const Piece& pc : pieces_) minX = std::min(minX, pc.x0);
        const int xStart = std::clamp(int(std::floor(minX)), 0, W_);
        // A pixel where one pair overlaps: the union is the sum less their intersection, against the sign the
        // stroke accumulates with (its pieces all turn the same way), which one pixel tells
        float sign = 0;
        for (uint32_t idx : ovTouched_) {
            if (ovFirst_[idx] == kSeveral) continue;
            const float* row = &acc_[size_t(idx / uint32_t(S_)) * S_];
            float v = 0;
            for (int x = xStart; x <= int(idx % uint32_t(S_)); ++x) v += row[x];
            sign = v < 0 ? -1.f : 1.f;
            break;
        }
        // written after the pixels where several pairs overlap, which read the accumulated value: a correction
        // is a step at its pixel and its negation at the next, which a sum along the row would take in
        auto singles = [&] {
            for (uint32_t idx : ovTouched_) {
                if (ovFirst_[idx] == kSeveral) continue;
                const int r = int(idx / uint32_t(S_)), x = int(idx % uint32_t(S_));
                float* row = &acc_[size_t(r) * S_];
                st.exactCells[0]++;
                const float delta = -sign * ovArea_[idx];
                row[x] += delta;
                row[x + 1] -= delta;
                mark(r, x, x + 1);
            }
        };
        if (ovAt_.empty()) { singles(); clearOverlaps(); return; }
        std::sort(ovAt_.begin(), ovAt_.end(), [](const OverlapAt& a, const OverlapAt& b) { return a.key != b.key ? a.key < b.key : a.pair < b.pair; });
        Pt C[6][kMaxPieceVerts];
        Pt X[kMaxPieceVerts], Y[kMaxPieceVerts];
        int cn[6];
        std::vector<std::pair<float, float>> spans;
        int rowNow = -1, xNow = 0;
        float vNow = 0;
        for (size_t at = 0; at < ovAt_.size();) {
            const size_t at0 = at;
            const uint64_t cell = ovAt_[at].key;
            while (at < ovAt_.size() && ovAt_[at].key == cell) ++at;
            const int r = int(cell >> 32), x = int(uint32_t(cell));
            float* row = &acc_[size_t(r) * S_];
            if (r != rowNow) { rowNow = r; xNow = xStart; vNow = 0; }
            for (; xNow <= x; ++xNow) vNow += row[xNow];  // the accumulated value at x (later changes keep it)
            const float v = vNow;
            const int y = r + Y0_;
            const Pt sq[4] = {{float(x), float(y)}, {float(x + 1), float(y)}, {float(x + 1), float(y + 1)}, {float(x), float(y + 1)}};
            // The pieces of the pairs overlapping here. Any other piece in the pixel overlaps none of them (by
            // more than the least overlap kept), so it adds its area to both the sum and the union.
            cellPieces_.clear();
            for (size_t k = at0; k < at; ++k) {
                const auto [pa, pb] = pairPieces_[ovAt_[k].pair];
                cellPieces_.push_back(pa); cellPieces_.push_back(pb);
            }
            std::sort(cellPieces_.begin(), cellPieces_.end());
            cellPieces_.erase(std::unique(cellPieces_.begin(), cellPieces_.end()), cellPieces_.end());
            if (cellPieces_.size() == 3) {
                // Three pieces: the union is their sum, less the pairs' intersections (each pair's area in the pixel is
                // known), plus the intersection of all three, the intersection of one pair clipped by the third piece.
                float pairSum = 0;
                for (size_t k = at0; k < at; ++k) pairSum += ovAt_[k].area;
                float triple = 0;
                if (at - at0 == 3) {
                    const auto [o, n] = pairPoly_[ovAt_[at0].pair];
                    const auto [pa, pb] = pairPieces_[ovAt_[at0].pair];
                    const uint32_t third = cellPieces_[0] != pa && cellPieces_[0] != pb ? cellPieces_[0] : cellPieces_[1] != pa && cellPieces_[1] != pb ? cellPieces_[1] : cellPieces_[2];
                    const Piece& pc = pieces_[third];
                    int k = clipConvex(pairPts_.data() + o, int(n), sq, 4, X, T);
                    if (k >= 3) k = clipConvex(X, k, P + pc.off, int(pc.n), Y, T);
                    triple = k >= 3 ? polyArea(Y, k) : 0.f;
                }
                st.exactCells[1]++;
                const float delta = (v < 0 ? 1.f : -1.f) * (pairSum - triple);
                if (std::fabs(delta) < 1e-6f) continue;
                row[x] += delta;
                row[x + 1] -= delta;
                vNow += delta;  // what the sum takes in at the next pixel
                mark(r, x, x + 1);
                continue;
            }
            float sum = 0;
            int m = 0;
            bool full = false;
            // the pieces partly covering the pixel: the first five kept, clipped; the rest only counted
            static thread_local std::vector<std::array<Pt, kMaxPieceVerts>> more;
            static thread_local std::vector<int> moreN;
            more.clear(); moreN.clear();
            for (size_t i = 0; i < cellPieces_.size() && !full; ++i) {
                const Piece& pc = pieces_[cellPieces_[i]];
                if (pc.x1 <= float(x) || pc.x0 >= float(x + 1) || pc.y1 <= float(y) || pc.y0 >= float(y + 1)) continue;
                if (pc.x0 <= float(x) && pc.x1 >= float(x + 1) && pc.y0 <= float(y) && pc.y1 >= float(y + 1)) {
                    // the pixel's corners all inside the (convex) piece: covered
                    bool in = true;
                    const Pt* q = P + pc.off;
                    for (uint32_t e = 0; e < pc.n && in; ++e) {
                        const Pt e0 = q[e], e1 = q[(e + 1) % pc.n];
                        const float ex = e1.x - e0.x, ey = e1.y - e0.y;
                        for (const Pt& c : sq) in = in && ex * (c.y - e0.y) - ey * (c.x - e0.x) >= 0;
                    }
                    if (in) { full = true; break; }
                }
                Pt* dst = m < 6 ? C[m] : X;
                const int n = clipConvex(P + pc.off, int(pc.n), sq, 4, dst, T);
                if (n < 3) continue;
                const float a = polyArea(dst, n);
                if (!(a > 1e-7f)) continue;
                if (a >= 1.f - 1e-6f) { full = true; break; }
                sum += a;
                if (m < 6) cn[m] = n;
                else { more.emplace_back(); std::copy(X, X + n, more.back().begin()); moreN.push_back(n); }
                ++m;
            }
            if (full || m < 2) continue;
            float u;
            if (m <= 5) {
                // inclusion-exclusion over the intersections of the clipped pieces, depth first: each intersection
                // is its parent's clipped by one more piece, and an empty one has only empty ones below it
                u = sum;
                Pt D[5][kMaxPieceVerts];
                auto dfs = [&](auto&& self, const Pt* poly, int n, int from, int depth, float sgn) -> void {
                    for (int k = from; k < m; ++k) {
                        const int nk = clipConvex(poly, n, C[k], cn[k], D[depth], T);
                        if (nk < 3) continue;
                        const float a = polyArea(D[depth], nk);
                        if (!(a > 1e-7f)) continue;
                        u += sgn * a;
                        if (k + 1 < m) self(self, D[depth], nk, k + 1, depth + 1, -sgn);
                    }
                };
                for (int k = 0; k + 1 < m; ++k) dfs(dfs, C[k], cn[k], k + 1, 0, -1.f);
            } else {  // sample lines: on each, the union of the pieces' spans
                constexpr int kLines = 64;
                double len = 0;
                for (int l = 0; l < kLines; ++l) {
                    const float yl = float(y) + (float(l) + 0.5f) / kLines;
                    spans.clear();
                    auto span = [&](const Pt* q, int n) {
                        float lo = 1e30f, hi = -1e30f;
                        for (int i = 0; i < n; ++i) {
                            const Pt a = q[i], b = q[(i + 1) % n];
                            if ((a.y <= yl) == (b.y <= yl)) continue;
                            const float xc = a.x + (b.x - a.x) * (yl - a.y) / (b.y - a.y);
                            lo = std::min(lo, xc); hi = std::max(hi, xc);
                        }
                        if (hi > lo) spans.push_back({lo, hi});
                    };
                    for (int k = 0; k < 6; ++k) span(C[k], cn[k]);
                    for (size_t k = 0; k < more.size(); ++k) span(more[k].data(), moreN[k]);
                    std::sort(spans.begin(), spans.end());
                    float end = -1e30f;
                    for (const auto& sp : spans) {
                        const float a = std::max(sp.first, end);
                        if (sp.second > a) len += sp.second - a;
                        end = std::max(end, sp.second);
                    }
                }
                u = float(len / kLines);
            }
            st.exactCells[std::clamp(m, 2, 6) - 2 + (m == 2)]++;
            const float delta = (v < 0 ? -1.f : 1.f) * (std::clamp(u, 0.f, 1.f) - sum);
            if (std::fabs(delta) < 1e-6f) continue;
            row[x] += delta;
            row[x + 1] -= delta;
            vNow += delta;  // what the sum takes in at the next pixel
            mark(r, x, x + 1);
        }
        singles();
        clearOverlaps();
    }

    // ---- accumulation -------------------------------------------------------------------------
    inline void mark(int r, int x0, int x1) {
        uint64_t* b = &bits_[size_t(r) * nw_];
        for (int blk = x0 >> 4, e = x1 >> 4; blk <= e; ++blk) b[blk >> 6] |= 1ull << (blk & 63);
    }

    void line(float x0, float y0, float x1, float y1) {
        if (y0 == y1) return;
        const float ext = capture_ ? float(dExtra_) : 0.f;  // densify's lines beyond the band (see lineRaw)
        float by0 = float(Y0_) - ext, by1 = float(Y1_) + ext, w = float(W_);
        if ((y0 <= by0 && y1 <= by0) || (y0 >= by1 && y1 >= by1)) return;
        if (!(std::isfinite(x0) && std::isfinite(x1) && std::isfinite(y0) && std::isfinite(y1))) return;
        if (x0 >= w && x1 >= w) return;
        if (x0 <= 0 && x1 <= 0) { lineRaw(0, y0, 0, y1); return; }
        if ((x0 < 0) != (x1 < 0)) {  // split at x = 0; the left part becomes vertical at x = 0
            float ym = y0 + (0 - x0) / (x1 - x0) * (y1 - y0);
            if (x0 < 0) { lineRaw(0, y0, 0, ym); x0 = 0; y0 = ym; }
            else {
                if (x0 > w) {  // it also starts right of the band: drop that part as below
                    y0 = y0 + (w - x0) / (x1 - x0) * (y1 - y0);
                    x0 = w;
                }
                lineRaw(x0, y0, 0, ym);
                lineRaw(0, ym, 0, y1);
                return;
            }
        }
        if ((x0 > w) != (x1 > w)) {  // drop the part right of the band: it cannot affect visible pixels
            float ym = y0 + (w - x0) / (x1 - x0) * (y1 - y0);
            if (x0 > w) { x0 = w; y0 = ym; } else { x1 = w; y1 = ym; }
        }
        lineRaw(x0, y0, x1, y1);
    }

    // A row that takes everything added to it a number of times over (see pieceInto).
    struct Times {
        double* row;
        double n;
        struct Cell {
            double& v;
            double n;
            void operator+=(float d) const { v += n * double(d); }
        };
        Cell operator[](int i) const { return {row[i], n}; }
        void operator-=(int off) { row -= off; }
    };

    // Signed-area contribution of an edge piece crossing one row from x to xn, with d = signed height, into
    // row (x clamped to [lo, hi]; column x is row[x - off]); a..b: the columns written. The increments are
    // floats whatever the row holds (a double row: see rowPiece).
    template <class Row>
    static LEYENDA_ALWAYS_INLINE void pieceInto(Row row, int off, float lo, float hi, float x, float xn, float d,
                                                int& a, int& b) {
        float xa = std::clamp(std::min(x, xn), lo, hi), xb = std::clamp(std::max(x, xn), lo, hi);
        const int xai = floorInt(xa), xbi = ceilInt(xb);
        const float xaf = float(xai), xbc = float(xbi);
        row -= off;
        if (xbi <= xai + 1) {
            float xmf = std::clamp(0.5f * (x + xn) - xaf, 0.f, 1.f);
            row[xai] += d - d * xmf;
            row[xai + 1] += d * xmf;
            a = xai, b = xai + 1;
            return;
        }
        float s = 1.f / (xb - xa);
        float xf0 = xa - xaf;
        float a0 = 0.5f * s * (1 - xf0) * (1 - xf0);
        float xf1 = xb - xbc + 1.f;
        float am = 0.5f * s * xf1 * xf1;
        row[xai] += d * a0;
        if (xbi == xai + 2) {
            row[xai + 1] += d * (1 - a0 - am);
        } else {
            float a1 = s * (1.5f - xf0);
            row[xai + 1] += d * (a1 - a0);
            for (int xi = xai + 2; xi < xbi - 1; ++xi) row[xi] += d * s;
            float a2 = a1 + float(xbi - xai - 3) * s;
            row[xbi - 1] += d * (1 - a2 - am);
        }
        row[xbi] += d * am;
        a = xai, b = xbi;
    }

    // Signed-area contribution of an edge piece crossing band row r from x to xn, with d = signed height.
    // A row that takes kDeepRow pieces from one path (a path that goes over itself thousands of times) goes on
    // in doubles: in floats the windings in its cells, thousands deep, leave a residue that the running sum
    // carries to the end of the row. settleDeep() puts it back in floats before the row is read.
    LEYENDA_ALWAYS_INLINE void rowPiece(int r, float x, float xn, float d) {
        int a, b;
        if (++rowPieces_[size_t(r)] < kDeepRow) [[likely]]
            pieceInto(&acc_[size_t(r) * S_], 0, 0.f, float(W_), x, xn, d, a, b);
        else
            pieceInto(deepRow(r), 0, 0.f, float(W_), x, xn, d, a, b);
        if (b == a + 1) {
            uint64_t* bw = &bits_[size_t(r) * nw_];  // the one or two 16-px blocks of a, a + 1
            const int b0 = a >> 4, b1 = b >> 4;
            bw[b0 >> 6] |= 1ull << (b0 & 63);
            if (b1 != b0) bw[b1 >> 6] |= 1ull << (b1 & 63);
        } else {
            mark(r, a, b);
        }
    }

    double* deepRow(int r) {
        std::vector<double>& v = deep_[size_t(r)];
        if (v.empty()) {  // what the row holds so far, moved over
            float* f = &acc_[size_t(r) * S_];
            v.assign(f, f + S_);
            std::fill(f, f + S_, 0.f);
            deepRows_.push_back(r);
        }
        return v.data();
    }

    // The rows kept in doubles, back in floats: each cell the step of the running sum, taken so that a float
    // running sum lands on the double one, rounded, at every cell (none of the residue left at the row's end).
    void settleDeep() {
        for (int r : deepRows_) {
            std::vector<double>& v = deep_[size_t(r)];
            float* f = &acc_[size_t(r) * S_];
            double S = 0;
            float s = 0;
            // A cell given a step is marked: the sweep reads only marked blocks and clears what it reads, so a
            // step in a block nothing else marked (what is left of cancelled windings) would stay in the
            // accumulator for whichever band next draws on this row, which depends on how threads take bands.
            for (int x = 0; x < S_; ++x) {
                S += v[size_t(x)];
                const float step = float(S) - s;
                if (step != 0.f) {
                    f[x] += step;
                    mark(r, x, x);
                }
                s += step;
            }
            v.clear();
        }
        deepRows_.clear();
    }

    // The pieces of an edge from y0 < y1 kept between ys and ye, row by row: f(row, x, xn, height).
    // x at each row boundary comes from the edge's start, not from the row before: the band's top row
    // gets the value every other band height gives it.
    template <class F>
    static LEYENDA_ALWAYS_INLINE void eachRow(float x0, float y0, float x1, float y1, float ys, float ye, F&& f) {
        const int iy0 = ifloor(ys), iy1 = iceil(ye);
        if (iy1 - iy0 == 1 && ys == y0 && ye == y1) {  // the whole edge inside one pixel row: no slope needed
            f(iy0, x0, x1, y1 - y0);
            return;
        }
        const float dxdy = (x1 - x0) / (y1 - y0);
        const auto xAt = [&](float y) { return y == y0 ? x0 : y == y1 ? x1 : x0 + (y - y0) * dxdy; };
        float ya = std::max(float(iy0), y0), x = xAt(ya);
        for (int iy = iy0; iy < iy1; ++iy) {
            const float yb = std::min(float(iy + 1), y1);
            const float xn = xAt(yb);
            f(iy, x, xn, yb - ya);
            x = xn;
            ya = yb;
        }
    }

    void lineRaw(float x0, float y0, float x1, float y1) {
        if (y0 == y1) return;
        st.edges++;
        float dir = 1.f;
        if (y0 > y1) { std::swap(x0, x1); std::swap(y0, y1); dir = -1.f; }
        float ys = std::max(y0, float(Y0_)), ye = std::min(y1, float(Y1_));
        if (capture_ == kStore || capture_ == kStoreOnly) {
            // Page line g lies at (g + 0.5) / dLines_; the edge holds for y0 <= y < y1. Its lines are found
            // from the page and its x from the first of them in the band's block, not from the band, so that
            // every band height gives the same values. dExtra_ more lines are kept beyond each side of the band.
            const float L = float(dLines_);
            const auto line = [L](float y) { return int(std::clamp(std::ceil(y * L - 0.5f), -1e9f, 1e9f)); };
            const int top = Y0_ * dLines_ - dExtra_;
            const int g0 = std::max(line(y0), blockY0() * dLines_ - dExtra_);
            const int s0 = std::max(0, g0 - top);
            const int s1 = std::min(H_ * dLines_ + 2 * dExtra_, line(y1) - top);
            if (s1 > s0) {
                const float dxdy = (x1 - x0) / (y1 - y0);
                const float yl = (float(g0) + 0.5f) / L;
                DEdge e;
                e.x = x0 + (yl - y0) * dxdy;
                e.dx = dxdy / L;
                e.s0 = uint32_t(s0) & 1023u;
                e.skip = uint32_t(s0 + top - g0) & 1023u;
                e.n = uint32_t(s1 - s0) & 2047u;
                e.up = dir > 0 ? 1u : 0u;
                if (uses_) mEdges_.push_back({e, place_});
                else dEdges_.push_back(e);
            }
        }
        if (ys >= ye) return;
        if (capture_) {
            capDy_ += uses_ ? double(ye - ys) * uses_ : double(ye - ys);
            capLo_ = std::min<double>(capLo_, std::min(x0, x1));
            capHi_ = std::max<double>(capHi_, std::max(x0, x1));
            if (capture_ == kStoreOnly) return;
        }
        int iy0 = ifloor(ys), iy1 = iceil(ye);
        int r0 = iy0 - Y0_, r1 = iy1 - 1 - Y0_;
        rmin_ = std::min(rmin_, r0);
        rmax_ = std::max(rmax_, r1);
        if (capture_ == kMeasure) return;
        if (sampling_) sampleEdge(x0, y0, x1, y1, ys, ye, dir);
        if (uses_) [[unlikely]] {
            if (net_ == 0) return;
            // What the edge adds to each cell, times its count, in doubles: what adding it that often comes to there.
            eachRow(x0, y0, x1, y1, ys, ye, [&](int iy, float x, float xn, float h) {
                int a, b;
                pieceInto(Times{deepRow(iy - Y0_), double(net_)}, 0, 0.f, float(W_), x, xn, h * dir, a, b);
                mark(iy - Y0_, a, b);
            });
            return;
        }
        eachRow(x0, y0, x1, y1, ys, ye, [&](int iy, float x, float xn, float h) { rowPiece(iy - Y0_, x, xn, h * dir); });
    }

    static inline float coverage(float s, bool eo) {
        float a = std::fabs(s);
        if (!eo) return std::min(1.f, a);
        a -= 2.f * std::floor(a * 0.5f);
        return a > 1.f ? 2.f - a : a;
    }

    // Sweeps every touched row: span(row, x0, x1, cov) for constant runs, pix(row, x, cov) inside
    // touched blocks. Clears the accumulation state as it goes.
    template <class SpanF, class PixF>
    void sweepAll(bool eo, SpanF&& span, PixF&& pix) {
        sweepAll(eo, span, pix, [](int, int, const float*) { return false; });
    }

    // As above; block(row, x0, sums) may take over a whole 16-px block inside the band width: sums[i] is the
    // running winding sum at x0 + i. Returns false to fall back to pix(), which is called only for x in
    // [lo, hi) (pix() must ignore every other x).
    template <class SpanF, class PixF, class BlockF>
    void sweepAll(bool eo, SpanF&& span, PixF&& pix, BlockF&& block, int lo = 0, int hi = INT_MAX) {
        hi = std::min(hi, W_);
        settleDeep();
        float sums[16];
        for (int r = std::max(rmin_, 0); r <= std::min(rmax_, H_ - 1); ++r) {
            float* row = &acc_[size_t(r) * S_];
            uint64_t* b = &bits_[size_t(r) * nw_];
            rowPieces_[size_t(r)] = 0;
            float s = 0;
            int cur = 0;
            int run[8] = {};  // winding along each sample row of the pixel row, left of the block
            uint64_t masks[16];
            for (int wi = 0; wi < nw_; ++wi) {
                uint64_t m = b[wi];
                b[wi] = 0;
                while (m) {
                    int blk = wi * 64 + std::countr_zero(m);
                    m &= m - 1;
                    const int bx0 = blk * 16, bx1 = bx0 + 16;  // rows are padded to whole blocks
                    if (bx0 > cur && cur < W_) {
                        float cv = coverage(s, eo);
                        const uint64_t sm = runMask(run, eo);  // no edge in between: the same samples all along
                        spanMask_ = sampling_ ? &sm : nullptr;
                        if (cv > kMinCov) span(r, cur, std::min(bx0, W_), cv);
                        spanMask_ = nullptr;
                    }
                    s = k_->prefix16(row + bx0, s, sums);
                    if (sampling_) {
                        blockMasks(r, blk, bx0, sums, eo, run, masks);
                        blockMasks_ = masks;
                    }
                    if (!(bx1 <= W_ && block(r, bx0, sums))) {
                        for (int i = std::max(0, lo - bx0), e = std::min(16, hi - bx0); i < e; ++i) {
                            float cv = coverage(sums[i], eo);
                            pixMask_ = sampling_ ? &masks[i] : nullptr;
                            if (cv > kMinCov) pix(r, bx0 + i, cv);
                        }
                        pixMask_ = nullptr;
                    }
                    cur = bx1;
                }
            }
            if (cur < W_) {
                float cv = coverage(s, eo);
                const uint64_t sm = runMask(run, eo);
                spanMask_ = sampling_ ? &sm : nullptr;
                if (cv > kMinCov) span(r, cur, W_, cv);
                spanMask_ = nullptr;
            }
        }
        rmin_ = H_;
        rmax_ = -1;
    }

    // ---- fast path kFastCoverRows --------------------------------------------------------------------------
    // An outline that holds every pixel of the clip's rows in this band, with no clip mask, gives the sweep the
    // same rows every time: line() turns what lies left of the band into vertical edges at x = 0 and drops what
    // lies right of it, so each of those rows holds one winding step in column 0 (the sum of the pieces there, an
    // exact +-1) and nothing else. coverSweep() makes the calls sweepAll() makes for such a row, without the edges
    // that would put it there; where the rows are not covered whole, or anything else could differ, the general
    // path draws the shape.
    struct Cover {
        bool on = false;
        int r0 = 0, r1 = 0;  // band rows [r0, r1): the clip's rows
    } cover_;
    static constexpr float kCoverMargin = 1.f;  // device px between a stroke's outline and the rows it must hold

    // The clip's band rows, if the fast path may replace the sweep for this shape at all.
    bool coverRowsOf(int& r0, int& r1) const {
        const Clip& cl = clips_.back();
        if (!(opt_.fastPaths & kFastCoverRows) || tileDepth_ != 0 || vpx_ != 1.f || cl.mask >= 0 || maskOut_ ||
            grp_ || !simple_ || transparent_ || mode_ != kBlendNormal || W_ < 32 || opt_.exactOverlaps)
            return false;
        r0 = std::max(cl.y0 - Y0_, 0);
        r1 = std::min(cl.y1 - Y0_, H_);
        return r0 < r1 && cl.x0 < cl.x1;
    }

    // A fill of one rectangle, upright in device space, that holds [0, W] x the clip's rows: its points are the
    // ones emitFill() draws (xf() of the same values), so the comparisons are exact.
    bool coverFill(const DL& d, const Cmd& c, const Mat& M) {
        int r0, r1;
        if ((c.flags & kChunked) || c.b < 4 || c.b > 6 || !coverRowsOf(r0, r1)) return false;
        const PathData pd = pathOf(d, c, M, 1.f);
        if (pd.nv < 4 || pd.nv > 6 || Verb(pd.verbs[0]) != Verb::Move) return false;
        Pt q[6];
        int n = 0;
        const float* pt = pd.pts;
        for (uint32_t i = 0; i < pd.nv; ++i) {
            const Verb v = Verb(pd.verbs[i]);
            if (v == Verb::Close) {
                if (i + 1 != pd.nv) return false;
                break;
            }
            if (v == Verb::Cubic || (v == Verb::Move) != (i == 0)) return false;
            q[n++] = xf(M, pt[0], pt[1]);
            pt += 2;
        }
        if (n == 5 && q[4].x == q[0].x && q[4].y == q[0].y) n = 4;  // drawn back to its start
        if (n != 4) return false;
        for (int i = 0; i < 4; ++i) {  // each side upright or level
            const Pt a = q[i], b = q[(i + 1) & 3];
            if (!(a.x == b.x) == !(a.y == b.y)) return false;
        }
        const float x0 = std::min(q[0].x, q[2].x), x1 = std::max(q[0].x, q[2].x);
        const float y0 = std::min(q[0].y, q[2].y), y1 = std::max(q[0].y, q[2].y);
        if (!(x0 <= 0.f && x1 >= float(W_) && y0 <= float(Y0_ + r0) && y1 >= float(Y0_ + r1))) return false;
        cover_ = {true, r0, r1};
        return true;
    }

    // A stroke of one segment (no joins), hw px to each side, whose quadrilateral holds [0, W] x the clip's rows
    // kCoverMargin px in from its sides: the caps lie beyond its ends, away from those rows (square caps lengthen
    // it by hw at both ends, as strokePoly() draws them).
    bool coverStroke(const DL& d, const Cmd& c, const Mat& M, float hw, uint8_t cap) {
        int r0, r1;
        if ((c.flags & kChunked) || c.b != 2 || !coverRowsOf(r0, r1)) return false;
        const PathData pd = pathOf(d, c, M, 1.f);
        if (pd.nv != 2 || Verb(pd.verbs[0]) != Verb::Move || Verb(pd.verbs[1]) != Verb::Line) return false;
        const Pt a = xf(M, pd.pts[0], pd.pts[1]), b = xf(M, pd.pts[2], pd.pts[3]);
        const double dx = double(b.x) - a.x, dy = double(b.y) - a.y, len = std::sqrt(dx * dx + dy * dy);
        if (!(len > 0) || !std::isfinite(len) || !(hw > 0) || !std::isfinite(hw)) return false;
        const double ux = dx / len, uy = dy / len;
        const double ya = double(Y0_ + r0) - kCoverMargin, yb = double(Y0_ + r1) + kCoverMargin;
        const double xs[2] = {-kCoverMargin, double(W_) + kCoverMargin}, ys[2] = {ya, yb};
        const double ext = cap == 2 ? double(hw) : 0.0;  // a square cap: the rectangle carried on by hw
        // A round cap is drawn as a fan of 'segs' pieces (capAt) whose vertices lie hw or more from the end: it
        // holds the disc of radius hw cos(pi / 2 segs) about it, on the side away from the segment.
        const int segs = std::clamp(int(2.5f * std::sqrt(hw)), 4, 32);
        const double round = double(hw) * std::cos(3.14159265358979 / (2 * segs)) - kCoverMargin;
        for (double x : xs)
            for (double y : ys) {
                const double along = (x - a.x) * ux + (y - a.y) * uy;  // from a towards b
                const double across = -(x - a.x) * uy + (y - a.y) * ux;
                if (along >= -ext && along <= len + ext && std::fabs(across) <= double(hw)) continue;
                if (cap == 1 && (along < 0 || along > len)) {
                    const double o = along < 0 ? along : along - len;  // past the end it is nearest to
                    if (std::sqrt(o * o + across * across) <= round) continue;
                }
                return false;
            }
        cover_ = {true, r0, r1};
        return true;
    }

    // What sweepAll() calls for the rows of cover_ (see above): column 0 holds the row's winding step, so block 0
    // has the sums +-1 (the kernels and coverage() take their magnitude) and its pixels whole (no partial pixel,
    // so no masks); the rest of the row is one span at coverage 1, over samples the step fills on all eight rows.
    template <class SpanF, class PixF, class BlockF>
    void coverSweep(bool eo, SpanF&& span, PixF&& pix, BlockF&& block, int lo, int hi) {
        hi = std::min(hi, W_);
        float sums[16];
        std::fill(sums, sums + 16, 1.f);
        uint64_t masks[16] = {};
        const uint64_t all = ~0ull;
        const float cv = coverage(1.f, eo);
        st.coverRows += uint64_t(cover_.r1 - cover_.r0);
        for (int r = cover_.r0; r < cover_.r1; ++r) {
            rowPieces_[size_t(r)] = 0;
            if (sampling_) blockMasks_ = masks;
            if (!(16 <= W_ && block(r, 0, sums))) {
                for (int i = std::max(0, lo), e = std::min(16, hi); i < e; ++i) {
                    pixMask_ = sampling_ ? &masks[i] : nullptr;
                    pix(r, i, cv);
                }
                pixMask_ = nullptr;
            }
            spanMask_ = sampling_ ? &all : nullptr;
            span(r, 16, W_, cv);
            spanMask_ = nullptr;
        }
        rmin_ = H_;
        rmax_ = -1;
    }

    // alpha: the element's opacity besides its colour's; cov: coverage that thins it without being opacity (a line
    // narrower than a pixel, fine dashes drawn solid at their mean). In a knockout group coverage is shape: the
    // element replaces what is below in proportion to it, where opacity only changes what it replaces it with.
    void composite(bool eo, uint32_t color, float alpha, float cov = 1.f) {
        const Clip& cl = clips_.back();
        alpha *= (color >> 24) / 255.f;
        const uint8_t* mk = cl.mask >= 0 ? pool_[size_t(cl.mask)].data() : nullptr;
        int cx0 = cl.x0, cx1 = cl.x1, cy0 = cl.y0 - Y0_, cy1 = cl.y1 - Y0_;
        auto rowPtr = [&](int r) { return rowAt(Y0_ + r); };
        const bool plain = mode_ == kBlendNormal && !grp_;
        alpha = elementAlpha(alpha) * cov;
        const bool sink = sinking();
        // A fill of a clip chain (fast path): where it covers pixels whole and the clip is whole, it writes its
        // colour whatever was there (as Normal at alpha 1 does, on the page or in the page's own layer), so they
        // become the pending span. Anything else writes the pending spans first.
        const bool chainFill = chainFillNow_ && !shade_ && plain && !transparent_ && !sink && !knocking() && alpha == 1.f &&
                               !maskOut_ && !wideOp_;
        if (!chainFill) flushPending();
        if (shade_) {  // per-pixel colour from a shading
            cover_.on = false;  // never set with a shading
            const ShadeSampler& sh = *shade_;
            // a pattern in a knockout group: the element's opacity per pixel, from the cell's shape (knockShape)
            const float q0 = grp_ ? grp_->q : 1.f;
            auto knock = [&] { return sh.shape && grp_ && grp_->knockout && q0 > 0.f; };
            sweepAll(
                eo,
                [&](int r, int x0, int x1, float cv) {
                    if (r < cy0 || r >= cy1) return;
                    x0 = std::max(x0, cx0); x1 = std::min(x1, cx1);
                    if (x0 >= x1 || !ensureTile()) return;
                    if (sink)
                        for (int x = x0; x < x1; ++x) sinkMask(r, x, cv, spanMask_);
                    uint32_t* p = rowPtr(r);
                    const uint8_t* m = mk ? mk + size_t(r) * W_ : nullptr;
                    float yc = float(Y0_ + r) + 0.5f;
                    if (sh.S->type == 1 && x1 > x0) {  // the function evaluated for the whole run
                        rowCols_.resize(size_t(x1 - x0));
                        sh.type1Row(x0, x1, yc, rowCols_.data());
                        for (int x = x0; x < x1; ++x) {
                            float a = cv * alpha * (m ? m[x] / 255.f : 1.f);
                            uint32_t col = rowCols_[size_t(x - x0)];
                            if (a > kMinCov && (col >> 24)) put(p[x], col, a * float(col >> 24) * (1.f / 255.f));
                        }
                        return;
                    }
                    if (sh.S->type == Shading::kTiling && sh.tile->direct) {  // the copies drawn in device space
                        const Tile& t = *sh.tile;
                        const int iy = Y0_ + r - t.dy0;
                        if (iy < 0 || iy >= t.th) return;
                        const uint32_t* tp = t.px.data() + size_t(iy) * size_t(t.tw) - t.dx0;
                        const int lo = std::max(x0, t.dx0), hi = std::min(x1, t.dx0 + t.tw);
                        const float ca = cv * alpha;
                        auto run = [&](auto blendFn) {
                            for (int x = lo; x < hi; ++x) {
                                const float a = ca * (m ? m[x] / 255.f : 1.f);
                                if (a <= kMinCov) continue;
                                const uint32_t col = tp[x];
                                if (col >> 24) blendFn(p[x], col, a * float(col >> 24) * (1.f / 255.f));
                            }
                        };
                        if (simple_) run([](uint32_t& d, uint32_t c, float a) { blendOpaque(d, c, a); });
                        else if (knock()) {
                            const float yc0 = float(Y0_ + r) + 0.5f;
                            run([&](uint32_t& d, uint32_t c, float a) {
                                const int x = int(&d - p);
                                knockShape(sh, q0, c, float(x) + 0.5f, yc0, x);
                                put(d, c, a);
                            });
                        } else run([this](uint32_t& d, uint32_t c, float a) { put(d, c, a); });
                        return;
                    }
                    if (sh.S->type == 2 || sh.S->type == 3) {  // the span at once, by the CPU's kernel
                        rowCols_.resize(size_t(x1 - x0));
                        k_->gradRow(rowCols_.data(), x0, x1 - x0, yc, sh.grad);
                        for (int x = x0; x < x1; ++x) {
                            float a = cv * alpha * (m ? m[x] / 255.f : 1.f);
                            if (a <= kMinCov) continue;
                            uint32_t col = rowCols_[size_t(x - x0)];
                            if (col >> 24) put(p[x], col, a * float(col >> 24) * (1.f / 255.f));
                        }
                        return;
                    }
                    for (int x = x0; x < x1; ++x) {
                        float a = cv * alpha * (m ? m[x] / 255.f : 1.f);
                        if (a <= kMinCov) continue;
                        uint32_t col = sh.at(float(x) + 0.5f, yc, x, r);
                        if (!(col >> 24)) continue;
                        if (knock()) knockShape(sh, q0, col, float(x) + 0.5f, yc, x);
                        put(p[x], col, a * float(col >> 24) * (1.f / 255.f));
                    }
                },
                [&](int r, int x, float cv) {
                    if (r < cy0 || r >= cy1 || x < cx0 || x >= cx1) return;
                    if (sink) sinkMask(r, x, cv, pixMask_);
                    float a = cv * alpha;
                    if (mk) a *= mk[size_t(r) * W_ + x] / 255.f;
                    if (a <= kMinCov || !ensureTile()) return;
                    uint32_t col = sh.at(float(x) + 0.5f, float(Y0_ + r) + 0.5f, x, r);
                    if (!(col >> 24)) return;
                    if (knock()) knockShape(sh, q0, col, float(x) + 0.5f, float(Y0_ + r) + 0.5f, x);
                    put(rowPtr(r)[x], col, a * float(col >> 24) * (1.f / 255.f));
                });
            return;
        }
        const bool fast = simd_ && simple_;  // opaque page, Normal blend
        const bool sh = combining_ && plain && (!mk || pool_[size_t(cl.mask)].samples);  // partial pixels combined
        const uint64_t* csm = sh && mk ? pool_[size_t(cl.mask)].smp.data() : nullptr;  // by where each shape lies
        // A shape inside a clip with samples: its coverage times the clip's, on the samples both cover.
        auto clipPut = [&](int r, int x, float cv, uint64_t s) {
            const size_t k = size_t(r) * size_t(W_) + size_t(x);
            const uint8_t mv = mk[k];
            if (!mv) return;
            const float ce = mv == 255 ? cv : cv * float(mv) * (1.f / 255.f);  // a clip covering the pixel leaves cv exact
            if (ce <= kMinCov) return;
            const uint64_t e = s & (mv == 255 ? ~0ull : csm[k]);
            sharedPut(r, x, ce, e ? &e : nullptr, color, alpha);
        };
        auto runAt = [&](int r, int x0, int x1, float cv) {
            uint32_t* p = rowPtr(r);
            float a = cv * alpha;
            if (mk && fast && x1 > x0) {
                const MaskRow& mr = pool_[size_t(cl.mask)].rows[size_t(r)];
                x0 = std::max(x0, mr.z0); x1 = std::min(x1, mr.z1);  // zero outside
                const uint8_t* m = mk + size_t(r) * W_;
                int f0 = std::max(x0, mr.f0), f1 = std::min(x1, mr.f1);
                if (a >= 0.9961f && f0 < f1) {  // 255 inside: what the masked blend writes there
                    if (f0 > x0) k_->spanMasked(p + x0, m + x0, f0 - x0, color, a);
                    std::fill(p + f0, p + f1, color | 0xff000000u);
                    if (x1 > f1) k_->spanMasked(p + f1, m + f1, x1 - f1, color, a);
                } else if (x1 > x0) {
                    k_->spanMasked(p + x0, m + x0, x1 - x0, color, a);
                }
            } else if (mk) {
                const uint8_t* m = mk + size_t(r) * W_;
                for (int x = x0; x < x1; ++x) if (m[x]) put(p[x], color, a * m[x] / 255.f);
            } else if (a >= 0.996f && plain) {
                uint32_t c = color | 0xff000000u;
                for (int x = x0; x < x1; ++x) p[x] = c;
            } else if (fast && x1 > x0) {
                k_->spanOpaque(p + x0, x1 - x0, color, a);
            } else {
                for (int x = x0; x < x1; ++x) put(p[x], color, a);
            }
        };
        auto sharedSpan = [&](int r, int x0, int x1, float cv) {
            if ((cv >= 1.f - kMinCov && cv < 1.f) || (spanMask_ && cv < 1.f - kMinCov)) {
                for (int x = x0; x < x1; ++x) sharedPut(r, x, cv, spanMask_, color, alpha);  // partial: masks too
                return;
            }
            if (rowRegions_[size_t(r)] == 0) return runAt(r, x0, x1, cv);
            // Pixels with regions are combined with them; runs of blocks without any take the plain way.
            const int32_t* br = &blockRegions_[size_t(r) * size_t(cellBlocks_)];
            for (int x = x0; x < x1;) {
                int e = std::min(x1, (x | 15) + 1);
                if (br[x >> 4] != 0) {
                    if (cv >= 1.f && alpha >= 0.996f && (color >> 24) == 255) {  // opaque: the plain write where
                        const int32_t* ro = &regionOf_[size_t(r) * size_t(W_)];  // nothing is kept
                        uint32_t* p = rowPtr(r);
                        const uint32_t c = color | 0xff000000u;
                        for (; x < e; ++x)
                            if (ro[x] < 0) p[x] = c;
                            else sharedPut(r, x, cv, spanMask_, color, alpha);
                    } else {
                        for (; x < e; ++x) sharedPut(r, x, cv, spanMask_, color, alpha);
                    }
                    continue;
                }
                while (e < x1 && br[e >> 4] == 0) e = std::min(x1, e + 16);
                runAt(r, x, e, cv);
                x = e;
            }
        };
        // A shape not combined that covers pixels with regions whole: the same colour at every point of them, so
        // its composite over each region, mixed by their areas, is the pixel exactly (for any blend mode); the
        // regions stay for the shapes after it. Where it covers a pixel in part they are dropped, as before.
        const bool keep = shared_ && !grp_ && !sink && !sh;
        auto keptSpan = [&](int r, int x0, int x1) {
            const int32_t* br = &blockRegions_[size_t(r) * size_t(cellBlocks_)];
            const uint8_t* m = mk ? mk + size_t(r) * W_ : nullptr;
            uint32_t* p = rowPtr(r);
            for (int x = x0; x < x1;) {
                int e = std::min(x1, (x | 15) + 1);
                if (br[x >> 4] == 0) {
                    while (e < x1 && br[e >> 4] == 0) e = std::min(x1, e + 16);
                    runAt(r, x, e, 1.f);
                    x = e;
                    continue;
                }
                for (; x < e; ++x) {
                    const int32_t gi = regionOf_[size_t(r) * size_t(W_) + size_t(x)];
                    if (m && m[x] != 255) {
                        if (m[x]) put(p[x], color, alpha * m[x] / 255.f);
                    } else if (gi >= 0 && p[x] == regions_[size_t(gi)].last) {
                        Regions& G = regions_[size_t(gi)];
                        for (int i = 0; i < G.n; ++i) put(G.g[i].c, color, alpha);
                        p[x] = G.last = mixRegions(G.g, G.n);
                    } else {
                        put(p[x], color, alpha);
                    }
                }
            }
        };
        auto spanAt = [&](int r, int x0, int x1, float cv) {
            if (sink)
                for (int x = x0; x < x1; ++x) sinkMask(r, x, cv, spanMask_);
            if (keep && cv >= 1.f && rowRegions_[size_t(r)] != 0) return keptSpan(r, x0, x1);
            if (!sh) return runAt(r, x0, x1, cv);
            if (!mk) return sharedSpan(r, x0, x1, cv);
            // The clip's partial bytes pixel by pixel; runs where it is whole, as without it.
            const MaskRow& mr = pool_[size_t(cl.mask)].rows[size_t(r)];
            x0 = std::max(x0, mr.z0); x1 = std::min(x1, mr.z1);
            const uint64_t s = ownSamples(spanMask_, cv);
            const uint8_t* m = mk + size_t(r) * W_;
            for (int x = x0; x < x1;) {
                if (m[x] != 255) {
                    clipPut(r, x, cv, s);
                    ++x;
                    continue;
                }
                int e = x + 1;
                if (x >= mr.f0 && x < mr.f1) e = std::min(x1, mr.f1);
                while (e < x1 && m[e] == 255) ++e;
                sharedSpan(r, x, e, cv);
                x = e;
            }
        };
        auto drawSpan = [&](int r, int x0, int x1, float cv) {
            if (hide_.on && Y0_ + r >= hide_.y0 && Y0_ + r < hide_.y1) {  // painted over next: skipped
                int h0 = hide_.x0, h1 = hide_.x1;
                if (hide_.mb) {
                    const MaskRow& hr = hide_.mb->rows[size_t(r)];
                    h0 = std::max(h0, hr.f0); h1 = std::min(h1, hr.f1);
                }
                h0 = std::max(h0, x0); h1 = std::min(h1, x1);
                if (h0 < h1) {
                    if (x0 < h0) spanAt(r, x0, h0, cv);
                    if (h1 < x1) spanAt(r, h1, x1, cv);
                    return;
                }
            }
                spanAt(r, x0, x1, cv);
        };
        // Pixels of a run covered whole where the clip is whole (and no shared-edge regions to combine with): the
        // fill's pending span. The rest of the run is drawn the general way.
        auto takeSpan = [&](int r, int x0, int x1) {
            int k0 = x0, k1 = x1;
            if (mk) {
                const MaskRow& mr = pool_[size_t(cl.mask)].rows[size_t(r)];
                k0 = std::max(k0, mr.f0), k1 = std::min(k1, mr.f1);
            }
            if (k0 >= k1) return false;
            if (shared_ && rowRegions_[size_t(r)] != 0) {
                const int32_t* br = &blockRegions_[size_t(r) * size_t(cellBlocks_)];
                auto any = [&](int a, int b) {
                    for (int x = a; x < b; x = (x | 15) + 1)
                        if (br[x >> 4] != 0) return true;
                    return false;
                };
                // pending pixels were drawn by nothing since: only the others can hold regions
                const int q0 = pending_.x0(r), q1 = pending_.x1(r);
                if (q0 < q1 ? any(k0, std::min(k1, q0)) || any(std::max(k0, q1), k1) : any(k0, k1)) return false;
            }
            pending_.take(r, k0, k1, color | 0xff000000u, [this](int r2, int a, int b, uint32_t c) { putPending(r2, a, b, c); });
            st.rowsDeferred++;
            if (x0 < k0) drawSpan(r, x0, k0, 1.f);
            if (k1 < x1) drawSpan(r, k1, x1, 1.f);
            return true;
        };
        auto sweep = [&](auto&& span, auto&& pix, auto&& block) {
            if (cover_.on) coverSweep(eo, span, pix, block, cx0, cx1);
            else sweepAll(eo, span, pix, block, cx0, cx1);
        };
        sweep(
            [&](int r, int x0, int x1, float cv) {
                if (r < cy0 || r >= cy1) return;
                x0 = std::max(x0, cx0); x1 = std::min(x1, cx1);
                if (chainFill && cv >= 1.f && x0 < x1 && takeSpan(r, x0, x1)) return;
                touchPending(r, x0, x1);
                drawSpan(r, x0, x1, cv);
            },
            [&](int r, int x, float cv) {
                if (r < cy0 || r >= cy1 || x < cx0 || x >= cx1) return;
                touchPending(r, x, x + 1);
                if (sh) {
                    if (mk) clipPut(r, x, cv, ownSamples(pixMask_, cv));
                    else sharedPut(r, x, cv, pixMask_, color, alpha);
                    return;
                }
                if (sink) sinkMask(r, x, cv, pixMask_);
                float a = cv * alpha;
                if (mk) a *= mk[size_t(r) * W_ + x] / 255.f;
                put(rowPtr(r)[x], color, a);
            },
            [&](int r, int x0, const float* sums) {
                if (!fast || sink || r < cy0 || r >= cy1 || x0 < cx0 || x0 + 16 > cx1) return false;
                if (sh && mk) return false;
                touchPending(r, x0, x0 + 16);
                if (sh) {  // the kernel for the block, then its partial pixels again from what was there
                    const size_t p0 = size_t(r) * size_t(W_) + size_t(x0);
                    for (int i = 0; i < 16; ++i)
                        if (regionOf_[p0 + size_t(i)] >= 0) return false;
                    uint32_t* p = rowPtr(r) + x0;
                    uint32_t before[16];
                    std::memcpy(before, p, sizeof before);
                    if (!k_->blockOpaque(p, sums, eo, color, alpha)) return false;
                    for (int i = 0; i < 16; ++i) {
                        const float cvi = coverage(sums[i], eo);
                        if (cvi > kMinCov && cvi < 1.f) {
                            p[i] = before[i];
                            sharedPut(r, x0 + i, cvi, sampling_ ? blockMasks_ + i : nullptr, color, alpha);
                        }
                    }
                    return true;
                }
                if (mk) return k_->blockMasked(rowPtr(r) + x0, mk + size_t(r) * W_ + x0, sums, eo, color, alpha);
                return k_->blockOpaque(rowPtr(r) + x0, sums, eo, color, alpha);
            });
        cover_.on = false;
    }

    // ---- shadings --------------------------------------------------------------------------------
    // Colour of a shading at a device pixel (alpha 0 = not painted). Meshes are rendered per band into a
    // buffer first (Gouraud, pixel-centre rule: shared edges leave no seams).
    // A tiling pattern rendered once per thread and frame at device resolution: one period of the
    // lattice (or several cells when a cell is tiny), straight colour + alpha.
    struct Tile {
        int tw = 0, th = 0;
        float ox = 0, oy = 0, spanX = 1, spanY = 1;
        bool smooth = false;          // rotated / sheared: filtered, on premultiplied px
        int ss = 1;                   // smooth: tile px per device px as drawn (finer, then filtered; see areaFilter)
        bool direct = false;          // cells far larger than the view: the pattern drawn over device px
        int dx0 = 0, dy0 = 0;         // direct: device position of px[0]
        std::vector<uint32_t> px;     // straight colour (nearest), or premultiplied (smooth)
    };

    struct ShadeSampler {
        const Shading* S = nullptr;
        Mat inv;   // device -> shading space
        Mat inv2;  // type 1: device -> function domain
        // type 1: a device point goes to shading space (inv), then to the domain as /Matrix's inverse is written,
        // (point - translation) times the inverse of its linear part, rather than through one composed matrix with
        // a translation of its own. Both are as exact; an iterated function answers differently an ulp away, and
        // this way a pixel's point follows from /Matrix as written.
        double fa = 1, fb = 0, fc = 0, fd = 1, fe = 0, ff = 0;
        // type 1 on a page fitted to the device unrotated and unzoomed: a pixel centre's page point is
        // (x0 + px * pw / W, y1 - py * pw / W), one rounding each instead of a product with an inverted scale, and
        // then goes to shading space through sinv (the inverse of the shading's own matrix).
        bool ratio = false;
        double rx0 = 0, ry1 = 0, rpw = 1, rW = 1;
        Mat sinv;
        // LEYENDA_SHADING_MATRIX_AS_WRITTEN=OFF at build time: through the composed matrix inv2 instead.
        void domainAt(double px, double py, double& u, double& v) const {
#if defined(LEYENDA_SHADING_COMPOSED_MATRIX)
            u = inv2.a * px + inv2.c * py + inv2.e;
            v = inv2.b * px + inv2.d * py + inv2.f;
#else
            double x, y;
            if (ratio) {
                const double qx = rx0 + px * rpw / rW, qy = ry1 - py * rpw / rW;
                x = sinv.a * qx + sinv.c * qy + sinv.e - fe, y = sinv.b * qx + sinv.d * qy + sinv.f - ff;
            } else {
                x = inv.a * px + inv.c * py + inv.e - fe, y = inv.b * px + inv.d * py + inv.f - ff;
            }
            u = fa * x + fc * y;
            v = fb * x + fd * y;
#endif
        }
        float dx = 0, dy = 0, il2 = 0;            // axial
        float ra = 0;                             // radial: dc.dc - dr^2
        const uint32_t* mesh = nullptr;           // band buffer (types 4-7), row r = band row
        const Tile* tile = nullptr;               // tiling pattern, drawn on first use (Band::ensureTile)
        uint16_t tileRef = 0;
        Mat tileDev;                              // pattern space -> device
        bool tileTried = false;
        // The same pattern drawn for its shape alone (every colour opaque), read where the tile is read: inside a
        // knockout group a cell's opacity is opacity, not shape (Band::knockShape).
        const Tile* shape = nullptr;
        uint32_t tileDirect(int ix, int iy) const { return tileDirect(tile, ix, iy); }
        static uint32_t tileDirect(const Tile* t, int ix, int iy) {
            ix -= t->dx0; iy -= t->dy0;
            if (ix < 0 || iy < 0 || ix >= t->tw || iy >= t->th) return 0;
            return t->px[size_t(iy) * t->tw + ix];
        }
        uint32_t tileAt(float sx, float sy) const { return tileAt(tile, sx, sy); }
        static uint32_t tileAt(const Tile* t, float sx, float sy) {
            float u = (sx - t->ox) / t->spanX, v = (sy - t->oy) / t->spanY;
            u -= std::floor(u); v -= std::floor(v);
            if (t->smooth) return tileSmooth(t, u, v);
            int ix = std::min(int(u * t->tw), t->tw - 1), iy = std::min(int(v * t->th), t->th - 1);
            return t->px[size_t(std::max(iy, 0)) * t->tw + std::max(ix, 0)];
        }
        // The shape's alpha at device pixel (x, y) (its centre), 0..255.
        uint32_t shapeAt(float x, float y, int ix) const {
            if (shape->direct) return tileDirect(shape, ix, ifloor(y)) >> 24;
            const float sx = float(inv.a * x + inv.c * y + inv.e), sy = float(inv.b * x + inv.d * y + inv.f);
            return tileAt(shape, sx, sy) >> 24;
        }
        static uint32_t tileSmooth(const Tile* tile, float u, float v) {
            const int tw = tile->tw, th = tile->th;
            float fx = u * tw - 0.5f, fy = v * th - 0.5f;
            int x0 = ifloor(fx), y0 = ifloor(fy);
            float ax = fx - x0, ay = fy - y0;
            auto P = [&](int x, int y) { x = (x % tw + tw) % tw; y = (y % th + th) % th; return tile->px[size_t(y) * tw + x]; };
            uint32_t q00 = P(x0, y0), q10 = P(x0 + 1, y0), q01 = P(x0, y0 + 1), q11 = P(x0 + 1, y0 + 1);
            float w00 = (1 - ax) * (1 - ay), w10 = ax * (1 - ay), w01 = (1 - ax) * ay, w11 = ax * ay;
            float ch[4];
            for (int k = 0; k < 4; ++k)
                ch[k] = w00 * ((q00 >> (8 * k)) & 0xff) + w10 * ((q10 >> (8 * k)) & 0xff) + w01 * ((q01 >> (8 * k)) & 0xff) + w11 * ((q11 >> (8 * k)) & 0xff);
            if (ch[3] < 0.5f) return 0;
            uint32_t o = uint32_t(ch[3] + 0.5f) << 24;
            for (int k = 0; k < 3; ++k) o |= uint32_t(std::min(255.f, ch[k] * 255.f / ch[3] + 0.5f)) << (8 * k);
            return o;
        }
        bool useGrid = false;  // type 1: the domain covers so few pixels that the sampled grid is as fine
        // The cells under the pixel's footprint (gfx x gfy cells about it, set by setupType1), averaged.
        float gfx = 1, gfy = 1;
        uint32_t gridAt(double u, double v) const {
            const Shading& s = *S;
            constexpr int G = Shading::kGrid;
            const uint32_t* g = s.func->grid(s.domain);
            const double fx = (u - s.domain[0]) / (s.domain[1] - s.domain[0]) * G;
            const double fy = (v - s.domain[2]) / (s.domain[3] - s.domain[2]) * G;
            if (gfx <= 1 && gfy <= 1) {
                const int gx = std::clamp(int(fx), 0, G - 1), gy = std::clamp(int(fy), 0, G - 1);
                return g[size_t(gy) * G + gx] | 0xff000000u;
            }
            const int gx0 = std::clamp(int(std::floor(fx - gfx * 0.5 + 0.5)), 0, G - 1);
            const int gy0 = std::clamp(int(std::floor(fy - gfy * 0.5 + 0.5)), 0, G - 1);
            const int gx1 = std::clamp(gx0 + std::max(1, int(gfx + 0.5)), gx0 + 1, G);
            const int gy1 = std::clamp(gy0 + std::max(1, int(gfy + 0.5)), gy0 + 1, G);
            return s.func->gridMean(gx0, gy0, gx1, gy1);
        }
        // Type 1, pixel x of the row at device y (its centre): true when the colour is the function's at
        // in[0..1], false with the colour in *out.
        bool type1Point(int x, float y, double* in, uint32_t* out) const {
            const Shading& s = *S;
            const double px = x + 0.5;
            double u, v;
            domainAt(px, y, u, v);
            if (s.hasBBox) {
                float sx = float(inv.a * px + inv.c * y + inv.e), sy = float(inv.b * px + inv.d * y + inv.f);
                if (sx < s.bbox[0] || sx > s.bbox[2] || sy < s.bbox[1] || sy > s.bbox[3]) { *out = 0; return false; }
            }
            if (!(u >= s.domain[0] && u <= s.domain[1] && v >= s.domain[2] && v <= s.domain[3])) { *out = bg; return false; }
            if (useGrid) { *out = gridAt(u, v); return false; }
            in[0] = u;
            in[1] = v;
            return true;
        }
        // Type 1 colours of pixels x0..x1-1 of a row at device y (pixel centres): the function is evaluated
        // for the whole run at once.
        void type1Row(int x0, int x1, float y, uint32_t* out) const {
            if (plane) {  // rows the GPU has made
                const int iy = int(std::floor(y));
                if (float(iy) + 0.5f == y && iy >= plane->y0 && iy < plane->y1 && x0 >= plane->x0 && x1 <= plane->x1 &&
                    plane->take(iy)) {
                    memcpy(out, plane->px.data() + size_t(iy - plane->y0) * size_t(plane->x1 - plane->x0) + (x0 - plane->x0),
                           size_t(x1 - x0) * sizeof(uint32_t));
                    return;
                }
            }
            const Shading& s = *S;
            constexpr int kChunk = 256;
            double in[2 * kChunk];
            int idx[kChunk];
            uint32_t got[kChunk];
            for (int xb = x0; xb < x1; xb += kChunk) {
                const int xe = std::min(x1, xb + kChunk);
                int n = 0;
                for (int x = xb; x < xe; ++x)
                    if (type1Point(x, y, in + 2 * n, out + (x - x0))) idx[n++] = x - x0;
                if (n) s.func->colors(in, n, got);
                for (int i = 0; i < n; ++i) out[idx[i]] = got[i] | 0xff000000u;
            }
        }
        const ShadePlane* plane = nullptr;
        int W = 0;
        uint32_t bg = 0;
        uint32_t lutAt(float t) const { return S->lut[lutIndex(t)]; }
        rk::Gradient grad{};  // types 2 and 3
        void setGradient() {
            const Shading& s = *S;
            grad = rk::Gradient{inv.a, inv.b, inv.c, inv.d, inv.e, inv.f, {}, {}, dx, dy, il2, ra, s.lut.data(), bg,
                                int(s.type), s.hasBBox != 0, s.extend0 != 0, s.extend1 != 0};
            std::copy(s.bbox, s.bbox + 4, grad.bbox);
            std::copy(s.coords, s.coords + 6, grad.c);
        }
        uint32_t at(float x, float y, int ix, int r) const {
            if (S->type == 2 || S->type == 3) return gradPoint(grad, x, y);
            float sx = float(inv.a * x + inv.c * y + inv.e), sy = float(inv.b * x + inv.d * y + inv.f);
            const Shading& s = *S;
            if (s.type == Shading::kTiling) return tile->direct ? tileDirect(ix, ifloor(y)) : tileAt(sx, sy);
            if (s.hasBBox && (sx < s.bbox[0] || sx > s.bbox[2] || sy < s.bbox[1] || sy > s.bbox[3])) return 0;
            switch (s.type) {
                case 1: {
                    double u, v;
                    domainAt(x, y, u, v);
                    if (!(u >= s.domain[0] && u <= s.domain[1] && v >= s.domain[2] && v <= s.domain[3])) return bg;
                    if (useGrid) return gridAt(u, v);
                    const double in[2] = {u, v};
                    return s.func->color(in) | 0xff000000u;
                }
                default: {
                    uint32_t c = mesh[size_t(r) * W + ix];
                    return c >> 24 ? c : bg;
                }
            }
        }
    };

    static bool invert(const Mat& m, Mat& o) {
        double det = m.a * m.d - m.b * m.c;
        if (!(std::fabs(det) > 1e-18)) return false;
        // Scales and quarter turns: each term one reciprocal or quotient, the inverse as exact as it can be.
        if (m.b == 0 && m.c == 0) {
            o = {1 / m.a, 0, 0, 1 / m.d, -m.e / m.a, -m.f / m.d};
            return true;
        }
        if (m.a == 0 && m.d == 0) {
            o = {0, 1 / m.c, 1 / m.b, 0, -m.f / m.b, -m.e / m.c};
            return true;
        }
        o = {m.d / det, -m.b / det, -m.c / det, m.a / det, (m.c * m.f - m.d * m.e) / det, (m.b * m.e - m.a * m.f) / det};
        return true;
    }

    // Tiles and average colours are shared by a band and the bands it draws tiles with.
    Band& cacheOwner() { return root_ ? *root_ : *this; }

    // Room for a tile of 'px' pixels drawn two or more levels down (a pattern in a pattern in a pattern). Their
    // pixels, all levels together, are bounded per band: patterns nested in patterns whose cells do not get smaller
    // (a pattern drawn in itself through a matrix that enlarges it) never reach an average colour, and would
    // multiply until the depth limit.
    bool nestedRoom(int64_t px) {
        if (tileDepth_ < 2) return true;
        Band& owner = cacheOwner();
        if (owner.nestedPx_ + px > kNestedPx) {
            owner.st.dropped |= kDropPatternDepth;
            return false;
        }
        owner.nestedPx_ += px;
        return true;
    }

    // The tile of the tiling pattern being painted, drawn the first time a pixel needs it.
    bool ensureTile() {
        ShadeSampler& o = sampler_;
        if (!o.S || o.S->type != Shading::kTiling || o.tile) return true;
        if (o.tileTried) return false;
        o.tileTried = true;
        o.tile = tileFor(*o.S, o.tileRef, o.tileDev);
        if (o.tile && knocking() && !shapeOnly_) {  // its shape as well (see knockShape)
            shapeOnly_ = true;
            o.shape = tileFor(*o.S, o.tileRef, o.tileDev);
            shapeOnly_ = false;
        }
        return o.tile != nullptr;
    }

    // Inside a knockout group, an element replaces what earlier members painted in proportion to its shape
    // (11.4.6.2, 11.6.6). A pattern cell's opacity (a /ca inside the cell, a translucent group in it) is
    // opacity: the cell's shape is where it paints at all, the same tile drawn with every colour opaque. The
    // tile's alpha a over that shape s is then the element's opacity at the pixel, alpha times a / s, and
    // put() gets coverage times alpha times a as always, so that the group takes coverage times s as shape.
    // 'q' is the element's own opacity (elementAlpha); false: nothing to change.
    LEYENDA_ALWAYS_INLINE void knockShape(const ShadeSampler& sh, float q, uint32_t col, float x, float y, int ix) {
        const uint32_t sa = sh.shapeAt(x, y, ix);
        grp_->q = sa ? std::min(1.f, q * float(col >> 24) / float(sa)) : q;
    }

    const Tile* tileFor(const Shading& S, uint16_t ref, const Mat& dev) {
        if (tileDepth_ >= kMaxTileDepth || S.cell >= pd_.dls.size()) return nullptr;
        const double kx = std::hypot(dev.a, dev.b), ky = std::hypot(dev.c, dev.d);  // device px per pattern unit
        const double ax = std::fabs(S.xstep), ay = std::fabs(S.ystep);
        if (!(kx > 0) || !(ky > 0)) return nullptr;
        if (stackSpent()) {  // tiles in tiles in tiles...: on a large stack well before the thread's ends
            struct Deep {
                Band* band;
                const Shading& S;
                uint16_t ref;
                const Mat& dev;
                const Tile* tile = nullptr;
                std::exception_ptr err = nullptr;
            } deep{this, S, ref, dev};
            const char* const top = stackTop_;
            const ptrdiff_t budget = stackBudget_;
            const bool ran = budget == kStackBudget && runOnLargeStack(kDeepStack, [](void* arg) {
                Deep& w = *static_cast<Deep*>(arg);
                w.band->stackTop_ = stackHere();
                w.band->stackBudget_ = kDeepStack / 2;
                try { w.tile = w.band->tileFor(w.S, w.ref, w.dev); }
                catch (...) { w.err = std::current_exception(); }
            }, &deep);
            stackTop_ = top;
            stackBudget_ = budget;
            if (deep.err) std::rethrow_exception(deep.err);
            if (!ran) st.dropped |= kDropPatternDepth;
            return deep.tile;
        }
        if (std::max(ax * kx, ay * ky) > kDirectAbove && directFits(S, dev)) return directTile(S, ref, dev);
        Band& owner = cacheOwner();
        auto key = std::make_tuple(cacheRef(ref), dev.a, dev.b, dev.c, dev.d);
        if (auto it = owner.tiles_.find(key); it != owner.tiles_.end()) return it->second.tw ? &it->second : nullptr;
        Tile& t = owner.tiles_[key];
        t.ox = S.bbox[0]; t.oy = S.bbox[1];
        const double cellPx = std::min(ax * kx, ay * ky) / tileSS_;  // in device px, also inside a finer tile
        // A cell too small to show its period, only alias it, shows its average colour. This also ends patterns
        // nested in ever smaller patterns: the average is computed once per pattern. Small means under two
        // samples of the outermost filtered tile, which averages them over each device pixel: a cell of a pixel
        // or less still changes which colours a pixel's area holds (nested finer tiles add no samples that get
        // filtered). With LEYENDA_PATTERN_AREA_AVERAGE=OFF at build time, under two device pixels: no moire.
#if defined(LEYENDA_PATTERN_MEAN_TONE)
        const double cellSamples = cellPx;
#else
        const double cellSamples = cellPx * filterSS_;
#endif
        // A cell small one way only (very low and wide, or narrow and tall) still shows its period the other way:
        // averaged across its small side alone, a tile one pixel deep, whose marks stay where they are. In a turned
        // pattern that tile is drawn finer and filtered over each device pixel's area, as other turned ones are.
        const bool upright = std::fabs(dev.b) <= 1e-6 * kx && std::fabs(dev.c) <= 1e-6 * ky;
        if (!avgMode_ && cellSamples < kAverageBelow && tileSS_ == 1 &&
            std::max(ax * kx, ay * ky) * filterSS_ >= kAverageBelow) {
            const bool lowCell = ay * ky < ax * kx;  // averaged over its height (else over its width)
            const double c = std::round(lowCell ? ax * kx : ay * ky);
            const int n = int(std::clamp(std::ceil(64.0 / c), 1.0, 256.0));
            int f = upright ? 1 : kTileSSLarge;
            while (f > 1 && n * c * f * kAverageSide > kTileSSMaxPx) f /= 2;
            const int len = int(n * c) * f;
            if (lowCell) t.spanX = float(ax * n), t.spanY = float(ay), t.tw = len, t.th = kAverageSide;
            else t.spanX = float(ax), t.spanY = float(ay * n), t.tw = kAverageSide, t.th = len;
            if (!nestedRoom(int64_t(t.tw) * t.th)) {
                t.tw = t.th = 0;
                return nullptr;
            }
            paintCells(S, t, /*average=*/true);
            std::vector<uint32_t> line(static_cast<size_t>(len));
            for (int i = 0; i < len; ++i) {  // premultiplied mean across the small side, then straight
                uint32_t ch[4] = {0, 0, 0, 0};
                for (int j = 0; j < kAverageSide; ++j) {
                    const uint32_t q = lowCell ? t.px[size_t(j) * t.tw + i] : t.px[size_t(i) * t.tw + j];
                    for (int k = 0; k < 4; ++k) ch[k] += (q >> (8 * k)) & 0xff;
                }
                uint32_t a = (ch[3] + kAverageSide / 2) / kAverageSide, o = a << 24;
                for (int k = 0; k < 3; ++k) {
                    const uint32_t v = (ch[k] + kAverageSide / 2) / kAverageSide;
                    o |= (!upright ? v : a ? std::min(255u, (v * 255u + a / 2) / a) : 0u) << (8 * k);
                }
                line[size_t(i)] = o;
            }
            t.px = std::move(line);
            if (lowCell) t.th = 1;
            else t.tw = 1;
            if (!upright) {  // the same all along the small side: a pixel of it as long as the other side's are
                if (lowCell) t.spanY = float(t.spanX / len * kx / ky);
                else t.spanX = float(t.spanY / len * ky / kx);
                t.smooth = true;
                t.ss = f;
                areaFilter(t, dev);
            }
            return &t;
        }
        // In a cell drawn to average it, a pattern whose own cells are not small there is drawn as it is: the parts of
        // it that the cell shows need not average as the whole does. One with patterns of its own goes by its average.
        bool meanOnly = avgMode_;
        if (avgMode_ && cellSamples >= kAverageBelow) {
            std::vector<uint16_t> kids;
            tilingKids(S, kids);
            meanOnly = !kids.empty();
        }
        if (meanOnly || cellSamples < kAverageBelow) {
            t.tw = t.th = 1;
            t.spanX = float(ax); t.spanY = float(ay);
            t.px.assign(1, averageOf(S, ref));
            return &t;
        }
        // Each cell gets a whole number of tile pixels, so copies meet on pixel edges: copies meeting inside a
        // pixel would each antialias their side and leave a seam. Sampling maps the true period onto them.
        // At least ~64 px per tile side, so the tile is not drawn again for every few pixels.
        const double cx = std::round(ax * kx), cy = std::round(ay * ky);
        int nx = int(std::clamp(std::ceil(64.0 / cx), 1.0, 256.0)), ny = int(std::clamp(std::ceil(64.0 / cy), 1.0, 256.0));
        t.spanX = float(ax * nx); t.spanY = float(ay * ny);
        t.tw = int(nx * cx);
        t.th = int(ny * cy);
        // Axis-aligned patterns (hatches) keep crisp nearest sampling; others are filtered: drawn up to
        // kTileSS times finer, each device pixel the mean of the samples over its own area.
        const bool turned = std::fabs(dev.b) > 1e-6 * kx || std::fabs(dev.c) > 1e-6 * ky;
        t.smooth = turned || tileSS_ != 1;
        if (turned) {  // small cells are mostly edges, as are the finer patterns nested in larger ones
            bool nested = false;
            if (!(cellPx < kTextureBelow) && tileSS_ == 1) {
                std::vector<uint16_t> kids;
                tilingKids(S, kids);
                nested = !kids.empty();
            }
            int f = cellPx < kTextureBelow || nested ? kTileSS : kTileSSLarge;
            while (f > 1 && double(t.tw) * t.th * f * f > kTileSSMaxPx) f /= 2;
            t.ss = f;
            t.tw *= f;
            t.th *= f;
        }
        if (!nestedRoom(int64_t(t.tw) * t.th)) {
            t.tw = t.th = avgMode_ ? 1 : 0;
            if (!avgMode_) return nullptr;
            t.spanX = float(ax); t.spanY = float(ay);
            t.smooth = false;
            t.px.assign(1, averageOf(S, ref));
            return &t;
        }
        // Cells this small make a texture: thin lines in them keep their true coverage instead of being
        // drawn a pixel wide in every copy, which would darken the whole fill.
        paintCells(S, t, false, cellPx < kTextureBelow);
        // A tile nested in a finer tile is read at that tile's pixels, each of which stands for the mean over
        // its own area (the top tile then filters those over the device pixel): it is filtered over the footprint
        // of one of them. Read at single points instead, a nested tile drawn finer than the tile reading it would
        // only alias. The top tile keeps its means twice as dense as its px each way where that fits.
        if (t.ss > 1) {
            const int64_t px = int64_t(t.tw) * t.th;
            const int up = tileSS_ == 1 && double(px) * 4 <= kTileSSMaxPx && nestedRoom(3 * px) ? 2 : 1;
            areaFilter(t, dev, up);
        }
        if (!t.smooth) for (uint32_t& q : t.px) {  // premultiplied -> straight
            uint32_t a = q >> 24;
            if (a == 0 || a == 255) continue;
            uint32_t o = a << 24;
            for (int k = 0; k < 3; ++k) o |= std::min(255u, (((q >> (8 * k)) & 0xff) * 255u + a / 2) / a) << (8 * k);
            q = o;
        }
        return &t;
    }

    // A rotated or sheared pattern covers each device pixel with the same footprint, a turned square (a
    // parallelogram in tile px): the filtered tile holds the mean over that footprint at each of its pixel
    // centres, every tile pixel weighted by the part of its area inside the footprint (the tile being periodic),
    // so that a filtered read at a pixel's centre gives that pixel's own coverage. By area, not by whole tile px
    // under point samples: rounded to whole px, a turned square becomes a staircase that takes in or leaves out a
    // different sliver at each phase of the pattern. 'up' > 1: the means are taken up times as densely as the
    // tile's px (the tile grows by up each way), so that the bilinear read between them blurs by a smaller part of
    // a pixel on top of the footprint.
    void areaFilter(Tile& t, const Mat& dev, int up = 1) {
        Mat inv;
        if (!invert(Mat{dev.a, dev.b, dev.c, dev.d, 0, 0}, inv)) return;
        const int tw = t.tw, th = t.th;
        const double fx = tw / double(t.spanX), fy = th / double(t.spanY);  // tile px per pattern unit
        // The footprint's corners in tile px about a pixel's centre: device offsets (+-0.5, +-0.5).
        double qx[4], qy[4], ext = 0;
        for (int i = 0; i < 4; ++i) {
            const double dx = (i == 1 || i == 2) ? 0.5 : -0.5, dy = i >= 2 ? 0.5 : -0.5;
            qx[i] = fx * (inv.a * dx + inv.c * dy);
            qy[i] = fy * (inv.b * dx + inv.d * dy);
            ext = std::max({ext, std::fabs(qx[i]), std::fabs(qy[i])});
        }
        const int R = int(std::ceil(ext + 1));
        // Area of the footprint centred at (cx, cy) inside tile px (i, j) (the square i +- 0.5, j +- 0.5): the
        // parallelogram clipped against the square's four sides.
        auto overlap = [&](double cx, double cy, int i, int j) {
            double px[8], py[8], nx[8], ny[8];
            int n = 4;
            for (int k = 0; k < 4; ++k) px[k] = qx[k] + cx, py[k] = qy[k] + cy;
            for (int side = 0; side < 4 && n; ++side) {
                const bool alongX = side < 2;
                const double sgn = (side & 1) ? -1 : 1, lim = (alongX ? i : j) - 0.5 * sgn;  // inside: sgn (c - lim) >= 0
                int m = 0;
                for (int k = 0; k < n; ++k) {
                    const int l = k + 1 < n ? k + 1 : 0;
                    const double dk = sgn * ((alongX ? px[k] : py[k]) - lim), dl = sgn * ((alongX ? px[l] : py[l]) - lim);
                    if (dk >= 0) nx[m] = px[k], ny[m] = py[k], ++m;
                    if ((dk >= 0) != (dl >= 0)) {
                        const double r = dk / (dk - dl);
                        nx[m] = px[k] + r * (px[l] - px[k]), ny[m] = py[k] + r * (py[l] - py[k]), ++m;
                    }
                }
                n = m;
                std::copy(nx, nx + n, px);
                std::copy(ny, ny + n, py);
            }
            double area = 0;
            for (int k = 0; k < n; ++k) {
                const int l = k + 1 < n ? k + 1 : 0;
                area += px[k] * py[l] - px[l] * py[k];
            }
            return std::fabs(area) / 2;
        };
        // The taps of each phase (the means up x up per tile px, at offsets (p + 0.5) / up - 0.5 from its centre),
        // in 1/2^16, rounded so that they sum to exactly 2^16 (largest remainders): a flat tile stays flat, and
        // 255 times 2^16 fits 32 bits.
        constexpr uint32_t kOne = 1u << 16;
        struct Tap { int sx, sy; uint32_t w; };
        std::vector<std::vector<Tap>> taps(size_t(up) * up);
        for (int py = 0; py < up; ++py)
            for (int px = 0; px < up; ++px) {
                const double cx = (px + 0.5) / up - 0.5, cy = (py + 0.5) / up - 0.5;
                std::vector<std::pair<std::pair<int, int>, double>> w;
                double total = 0;
                for (int j = -R; j <= R; ++j)
                    for (int i = -R; i <= R; ++i)
                        if (const double a = overlap(cx, cy, i, j); a > 1e-12) w.push_back({{i, j}, a}), total += a;
                if (!(total > 0)) return;
                std::vector<Tap>& tp = taps[size_t(py) * up + px];
                std::vector<std::pair<double, size_t>> rest;
                uint32_t given = 0;
                for (size_t k = 0; k < w.size(); ++k) {
                    const double e = w[k].second / total * kOne;
                    const uint32_t q = uint32_t(e);
                    given += q;
                    rest.push_back({e - q, k});
                    tp.push_back({((w[k].first.first % tw) + tw) % tw, ((w[k].first.second % th) + th) % th, q});
                }
                std::stable_sort(rest.begin(), rest.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
                for (size_t k = 0; given < kOne; ++k, ++given) ++tp[rest[k % rest.size()].second].w;
                std::erase_if(tp, [](const Tap& q) { return q.w == 0; });
            }
        const int ow = tw * up;
        std::vector<uint32_t> out(size_t(ow) * th * up);
        static_assert(std::endian::native == std::endian::little, "channel c is byte c of a pixel");
        std::vector<uint32_t> acc(size_t(tw) * 4);
        auto add = [](uint32_t* __restrict a, const uint32_t* src, int count, uint32_t w) {
            const uint8_t* b = reinterpret_cast<const uint8_t*>(src);
            for (size_t i = 0; i < size_t(count) * 4; ++i) a[i] += w * b[i];
        };
        // Tap (sx, sy) of the mean at px (x, y) reads tile px (x + sx, y + sy): a row of means sums shifted rows of
        // the tile (in two runs where the shift wraps), channel by channel.
        for (int y = 0; y < th; ++y)
            for (int py = 0; py < up; ++py)
                for (int px = 0; px < up; ++px) {
                    std::fill(acc.begin(), acc.end(), 0u);
                    for (const Tap& k : taps[size_t(py) * up + px]) {
                        const uint32_t* row = t.px.data() + size_t((y + k.sy) % th) * tw;
                        add(acc.data(), row + k.sx, tw - k.sx, k.w);
                        add(acc.data() + size_t(tw - k.sx) * 4, row, k.sx, k.w);
                    }
                    uint32_t* o = out.data() + size_t(y * up + py) * ow + px;
                    for (int x = 0; x < tw; ++x) {
                        uint32_t v = 0;
                        for (int c = 0; c < 4; ++c) v |= ((acc[size_t(x) * 4 + c] + kOne / 2) >> 16) << (8 * c);
                        o[size_t(x) * up] = v;
                    }
                }
        t.px.swap(out);
        t.tw = ow;
        t.th = th * up;
    }

    // A pattern whose cells are far larger than the view (a deep zoom) cannot be drawn one period at a time:
    // the copies that meet the part of the band being painted are drawn there, in device space.
    // Whether the copies of the cell that the view (the clip's part of the band) can meet are few enough to draw
    // there, at most kDirectCopies along each axis, as directTile counts them. A cell large one way only and
    // repeated many times the other is drawn one period at a time instead.
    static constexpr double kDirectCopies = 64;
    bool directFits(const Shading& S, const Mat& dev) const {
        const Clip& cl = clips_.back();
        const int x0 = std::max(0, cl.x0), x1 = std::min(W_, cl.x1), y0 = std::max(Y0_, cl.y0), y1 = std::min(Y1_, cl.y1);
        Mat inv;
        if (x0 >= x1 || y0 >= y1 || !invert(dev.mul(Mat{1, 0, 0, 1, double(-x0), double(-y0)}), inv)) return true;
        double u0 = 1e300, v0 = 1e300, u1 = -1e300, v1 = -1e300;
        for (int i = 0; i < 4; ++i) {
            const double X = (i & 1) ? x1 - x0 : 0, Y = (i & 2) ? y1 - y0 : 0;
            const double u = inv.a * X + inv.c * Y + inv.e, v = inv.b * X + inv.d * Y + inv.f;
            u0 = std::min(u0, u); u1 = std::max(u1, u); v0 = std::min(v0, v); v1 = std::max(v1, v);
        }
        const double ax = std::fabs(S.xstep), ay = std::fabs(S.ystep);
        const double ka = std::floor((u0 - S.bbox[2]) / ax), kb = std::ceil((u1 - S.bbox[0]) / ax);
        const double la = std::floor((v0 - S.bbox[3]) / ay), lb = std::ceil((v1 - S.bbox[1]) / ay);
        return kb - ka <= kDirectCopies && lb - la <= kDirectCopies;
    }

    const Tile* directTile(const Shading& S, uint16_t ref, const Mat& dev) {
        const Clip& cl = clips_.back();
        const int x0 = std::max(0, cl.x0), x1 = std::min(W_, cl.x1), y0 = std::max(Y0_, cl.y0), y1 = std::min(Y1_, cl.y1);
        if (x0 >= x1 || y0 >= y1) return nullptr;
        Band& owner = cacheOwner();
        auto key = std::make_tuple(cacheRef(ref), dev.a, dev.b, dev.c, dev.d, dev.e, dev.f, x0, y0, x1, y1);
        if (auto it = owner.direct_.find(key); it != owner.direct_.end()) return it->second.tw ? &it->second : nullptr;
        Tile& t = owner.direct_[key];
        t.direct = true;
        t.dx0 = x0; t.dy0 = y0;
        const int tw = x1 - x0, th = y1 - y0;
        Mat D = dev.mul(Mat{1, 0, 0, 1, double(-x0), double(-y0)});  // pattern space -> tile px
        Mat inv;
        if (!invert(D, inv)) return nullptr;
        // The tile's corners in pattern space, and the copies whose BBox can meet them.
        double px[4], py[4], u0 = 1e300, v0 = 1e300, u1 = -1e300, v1 = -1e300;
        for (int i = 0; i < 4; ++i) {
            const double X = (i & 1) ? tw : 0, Y = (i & 2) ? th : 0;
            px[i] = inv.a * X + inv.c * Y + inv.e; py[i] = inv.b * X + inv.d * Y + inv.f;
            u0 = std::min(u0, px[i]); u1 = std::max(u1, px[i]); v0 = std::min(v0, py[i]); v1 = std::max(v1, py[i]);
        }
        const double ax = std::fabs(S.xstep), ay = std::fabs(S.ystep);
        const double bx0 = S.bbox[0], by0 = S.bbox[1], bx1 = S.bbox[2], by1 = S.bbox[3];
        const double ka = std::floor((u0 - bx1) / ax), kb = std::ceil((u1 - bx0) / ax);
        const double la = std::floor((v0 - by1) / ay), lb = std::ceil((v1 - by0) / ay);
        if (!(kb - ka <= kDirectCopies && lb - la <= kDirectCopies)) return nullptr;
        if (!nestedRoom(int64_t(tw) * th)) return nullptr;
        t.tw = tw; t.th = th;
        t.px.assign(size_t(tw) * th, 0);
        auto tb = std::make_unique<Band>(pd_, tw, tw, t.px.data(), opt_);
        if (shapeOnly_) drawShapes(*tb);
        tb->transparent_ = true;
        tb->tileDepth_ = tileDepth_ + 1;
        tb->root_ = &owner;
        tb->stackTop_ = stackTop_;
        tb->stackBudget_ = stackBudget_;
        tb->filterSS_ = filterSS_;
        if (tileSS_ != 1) {  // inside a finer tile
            tb->vpx_ = vpx_;
            tb->tileSS_ = tileSS_;
        }
        tb->pageH_ = th;  // one band (at most a block's height): its own block
        tb->updateSimple();
        tb->begin(0, th);
        // The BBox of a copy as a clip path (raw geometry, in pattern space).
        DL box;
        box.setFrame(bx0, by0, bx1, by1);
        box.verbs = {uint8_t(Verb::Move), uint8_t(Verb::Line), uint8_t(Verb::Line), uint8_t(Verb::Line), uint8_t(Verb::Close)};
        box.pts = {float(bx0), float(by0), float(bx1), float(by0), float(bx1), float(by1), float(bx0), float(by1)};
        Cmd clipCmd{};
        clipCmd.op = Op::ClipPush;
        clipCmd.b = 5;
        box.setBox(clipCmd, float(bx0), float(by0), float(bx1), float(by1));
        const DL& cell = pd_.dls[S.cell];
        for (double l = la; l <= lb; ++l)
            for (double k = ka; k <= kb; ++k) {
                const double dx = k * ax, dy = l * ay;  // the copies sit at every multiple of the steps
                bool inside = true, apart = u1 - dx < bx0 || u0 - dx > bx1 || v1 - dy < by0 || v0 - dy > by1;
                if (apart) continue;
                for (int i = 0; i < 4 && inside; ++i)
                    inside = px[i] - dx >= bx0 && px[i] - dx <= bx1 && py[i] - dy >= by0 && py[i] - dy <= by1;
                Mat Tk = Mat{1, 0, 0, 1, dx, dy}.mul(D);
                float sc = float(Tk.scale());
                tb->clips_.resize(1);
                tb->clips_[0] = Clip{0, 0, tw, th};
                tb->pendingFrom_ = 1;
                if (!inside) tb->pushClip(box, clipCmd, Tk);  // the view crosses the copy's edge
                {
                    for (const Cmd& cc : cell.cmds) tb->cmd(cell, cc, Tk, sc, 1, true);
                    tb->flushTiny();
                }
            }
        for (uint32_t& q : t.px) {  // premultiplied -> straight
            uint32_t a = q >> 24;
            if (a == 0 || a == 255) continue;
            uint32_t o = a << 24;
            for (int c = 0; c < 3; ++c) o |= std::min(255u, (((q >> (8 * c)) & 0xff) * 255u + a / 2) / a) << (8 * c);
            q = o;
        }
        return &t;
    }

    // Average colour of one period of a tiling pattern (straight colour + alpha). The patterns its cell uses
    // are averaged first, deepest first and without recursion, so patterns nested any number of levels deep
    // cost one small drawing each.
    uint32_t averageOf(const Shading& S, uint16_t ref) {
        Band& owner = cacheOwner();
        if (auto it = owner.avg_.find(cacheRef(ref)); it != owner.avg_.end()) return it->second;
        struct Item { uint16_t ref; bool expanded; };
        std::vector<Item> todo{{ref, false}};
        std::vector<uint16_t> kids;
        while (!todo.empty()) {
            Item& it = todo.back();
            const uint16_t r = it.ref;
            if (owner.avg_.count(cacheRef(r)) || r == 0 || r > (*shadings_).size()) { todo.pop_back(); continue; }
            if (!it.expanded) {
                it.expanded = true;
                tilingKids((*shadings_)[r - 1], kids);
                for (uint16_t k : kids) {
                    bool pending = false;  // already waiting below: a cycle
                    for (const Item& t : todo) pending |= t.ref == k;
                    if (!pending && !owner.avg_.count(cacheRef(k))) todo.push_back({k, false});
                }
                continue;
            }
            todo.pop_back();
            owner.avg_[cacheRef(r)] = 0;  // transparent to a cell that reaches itself while it is drawn
            owner.avg_[cacheRef(r)] = drawAverage((*shadings_)[r - 1]);
        }
        (void)S;
        return owner.avg_[cacheRef(ref)];
    }

    // The tiling patterns that the cell of S paints with (through its forms too).
    void tilingKids(const Shading& S, std::vector<uint16_t>& out) const {
        out.clear();
        if (S.type != Shading::kTiling || S.cell >= pd_.dls.size()) return;
        std::vector<uint32_t> dls{S.cell};
        for (size_t i = 0; i < dls.size() && i < 4096; ++i) {
            for (const Cmd& c : pd_.dls[dls[i]].cmds) {
                if (c.op == Op::Instance) {
                    if (c.b < pd_.dls.size() && std::find(dls.begin(), dls.end(), c.b) == dls.end()) dls.push_back(c.b);
                    continue;
                }
                if (c.op != Op::Path && c.op != Op::Glyphs) continue;
                if (c.paint >= (*paints_).size()) continue;
                const Paint& p = (*paints_)[c.paint];
                for (uint16_t r : {p.fillShade, p.strokeShade})
                    if (r && r <= (*shadings_).size() && (*shadings_)[r - 1].type == Shading::kTiling &&
                        std::find(out.begin(), out.end(), r) == out.end())
                        out.push_back(r);
            }
        }
    }

    // ---- small form instances --------------------------------------------------------------------
    // A form drawn more than once whose content spans less than kInstanceTileBelow px per side (and paints
    // several things, unless it is below kInstanceTextureBelow) is drawn once into a tile over its content
    // box, at kInstanceSuper tile px per device px or more (kInstanceTileMin to kInstanceTileMax px), and
    // every instance at that scale is composited from it, sampled through the instance's own transform, with
    // its opacity and blend mode. The tile is drawn as the form would be at that size (thin lines, small
    // symbols: see vpx_); forms nested in it that are small there come from tiles in turn. Thousands of
    // nested forms shrinking below a pixel (a fractal) then cost one small drawing each. Drawn finer than the
    // page, the shapes inside a tile overlap as their areas do: drawn directly, shapes sharing a pixel would
    // be composited each with its own coverage, as if they did not overlap, and a group of many small shapes
    // would come out lighter than it is. The threshold is Shading::kGrid: a function shading under that many
    // pixels takes its colours from the averaged grid, and blended in that state (Difference, Multiply...) it
    // gives the blend of the means, not the mean of the blend. Inside a tile it spans kInstanceSuper times more.
    static constexpr double kInstanceTileBelow = 64;
    static constexpr double kInstanceTextureBelow = 4;  // below this, copies make a texture (drawInstanceTile)
    static constexpr int kInstanceTileMin = 32, kInstanceTileMax = 256;
    // The side of the tile of copies smaller than kInstanceTextureBelow: what they hold is drawn into it once and
    // then only averaged, and each level of copies inside copies is drawn from the tiles of the level below, so
    // too few tile pixels would mix colours that the page keeps apart (as blend modes do) at every level.
    static constexpr int kInstanceTextureTile = 256;
    // The side of the tile of a form 'devPx' pixels across on the page.
    static int instanceTileSide(double devPx) {
        return devPx < kInstanceTextureBelow
                   ? kInstanceTextureTile
                   : std::clamp(int(std::ceil(devPx * kInstanceSuper / 16)) * 16, kInstanceTileMin, kInstanceTileMax);
    }
    static constexpr double kInstanceSuper = 8;
    struct InstanceTile {
        float box[4] = {0, 0, 0, 0};
        int n = kInstanceTileMin;      // tile side, px
        double k = 0, ox = 0, oy = 0;  // form units -> tile px: (u - box) * k + o
        std::vector<uint32_t> px;      // premultiplied
        std::vector<uint16_t> lit;     // (N + 1)^2 summed counts of pixels with alpha: lit[y][x] over [0, y) x [0, x)
        std::vector<std::vector<uint32_t>> half;  // px reduced 2, 4, 8... times each way: means of 2 x 2
        bool valid = false, busy = false;
    };
    // Per form and scale (eighths of an octave): the policies for thin lines depend on the size in pixels.
    std::unordered_map<uint64_t, InstanceTile> instTiles_;
    std::unordered_map<uint32_t, int> instBlend_;
    std::unordered_map<uint32_t, bool> instSeveral_;
    std::vector<uint32_t> instRefs_;                 // Instance commands naming each DL, counted on first need
    size_t instTileBytes_ = 0;
    static constexpr size_t kMaxInstanceTileBytes = size_t(8) << 20;  // per page (planInstanceTiles), so per thread

    // A soft mask is among the clips in effect, in this layer.
    bool softMasked() const {
        for (const Clip& k : clips_)
            if (k.soft >= 0) return true;
        return false;
    }

    // Whether a form paints more than one thing (or holds forms): only then can its shapes share pixels.
    bool paintsSeveral(uint32_t dl) {
        Band& owner = cacheOwner();
        if (auto it = owner.instSeveral_.find(dl); it != owner.instSeveral_.end()) return it->second;
        int n = 0;
        for (const Cmd& c : pd_.dls[dl].cmds) {
            if (c.op == Op::Instance) { n = 2; break; }
            if (c.op == Op::Path || c.op == Op::Glyphs || c.op == Op::Image || c.op == Op::Shading)
                if (++n > 1) break;
        }
        return owner.instSeveral_[dl] = n > 1;
    }

    // Only forms drawn more than once are worth a tile: a form used once is cheaper to draw.
    bool reused(uint32_t dl) {
        Band& owner = cacheOwner();
        if (owner.instRefs_.empty()) {
            owner.instRefs_.assign(pd_.dls.size(), 0);
            for (const DL& d : pd_.dls)
                for (const Cmd& c : d.cmds)
                    if (c.op == Op::Instance && c.b < pd_.dls.size() && owner.instRefs_[c.b] < 2) owner.instRefs_[c.b]++;
        }
        return owner.instRefs_[dl] >= 2;
    }

    // The blend mode a form's content is composited with when one holds for all of it (a group's own; for a
    // plain form, the one shared by everything it paints); -1 when they differ.
    int instanceBlend(uint32_t dl, const GroupInfo* gi, int depth = 0) {
        if (gi) return gi->blend;
        Band& owner = cacheOwner();
        if (auto it = owner.instBlend_.find(dl); it != owner.instBlend_.end()) return it->second;
        int mode = -2;  // nothing painted yet
        for (const Cmd& c : pd_.dls[dl].cmds) {
            int m;
            if (c.op == Op::Path || c.op == Op::Glyphs || c.op == Op::Image || c.op == Op::Shading) {
                m = c.paint < (*paints_).size() ? int((*paints_)[c.paint].blend) : int(kBlendNormal);
            } else if (c.op == Op::Instance && c.b < pd_.dls.size()) {
                const GroupInfo* g = (c.flags & kGroup) && c.paint > 0 && c.paint <= (*groups_).size() ? &(*groups_)[c.paint - 1] : nullptr;
                m = depth < 8 ? instanceBlend(c.b, g, depth + 1) : -1;
            } else {
                continue;
            }
            if (m == -2) continue;
            if (m == -1 || (mode != -2 && m != mode)) { mode = -1; break; }
            mode = m;
        }
        if (mode == -2) mode = kBlendNormal;
        owner.instBlend_[dl] = mode;
        return mode;
    }

    // The key of the tile of form 'dl' placed by M2 in a band of 'vpx' px per device px: the form and its scale,
    // in eighths of an octave. False: no scale.
    static bool instanceKey(uint32_t dl, const Mat& M2, double vpx, int& bin, uint64_t& key) {
        const double scale = M2.scale() / vpx;  // device px per form unit
        if (!(scale > 0) || !std::isfinite(scale)) return false;
        bin = int(std::lround(std::log2(scale) * 8));
        key = uint64_t(dl) << 32 | uint32_t(bin);
        return true;
    }
    // Whether a copy of form 'dl' (content box 'b', not empty) placed by M2, in a band of 'vpx' px per device px,
    // is drawn through its tile, as far as the form and the copy tell; q: the copy's box there. What is in force
    // around it (a knockout group) is for tinyInstance to see.
    bool instanceFits(uint32_t dl, const float* b, const Mat& M2, const GroupInfo* gi, double vpx, float* q) {
        const Pt p0 = xf(M2, b[0], b[1]), p1 = xf(M2, b[2], b[1]), p2 = xf(M2, b[2], b[3]), p3 = xf(M2, b[0], b[3]);
        q[0] = std::min({p0.x, p1.x, p2.x, p3.x}), q[2] = std::max({p0.x, p1.x, p2.x, p3.x});
        q[1] = std::min({p0.y, p1.y, p2.y, p3.y}), q[3] = std::max({p0.y, p1.y, p2.y, p3.y});
        const float extent = std::max(q[2] - q[0], q[3] - q[1]);
        if (!(extent < kInstanceTileBelow * vpx)) return false;
        // An upright image under a pixel is drawn a pixel across on a page that widens thin shapes: through a tile
        // it would be averaged down to its true coverage, light where the page draws it dark. Such copies are
        // drawn directly.
        if (opt_.thinFull && thinOf()[dl] * (M2.scale() / vpx) < 1) return false;
        if (!(extent < kInstanceTextureBelow * vpx)) {
            // One shape alone is drawn exactly as it is; through a tile it would only be resampled.
            if (!paintsSeveral(dl)) return false;
            // A tile is drawn over transparency: right for an isolated group, and for content that paints
            // with Normal only. Blend modes inside a non-isolated group or a plain form act on what is below
            // it, and a knockout group's shapes replace each other.
            if (gi && gi->knockout) return false;
            if (!(gi && gi->isolated) && instanceBlend(dl, nullptr) != kBlendNormal) return false;
        }
        return instanceBlend(dl, gi) >= 0;
    }
    // Per DL, the thinnest upright image it draws, in its units (the shorter side), directly or through the forms it
    // places upright (scaled by the shorter side of their placement); infinity when none. Worked out for all the
    // DLs in their order, so that every band and the page's plan see the same values.
    std::vector<double> thinImages() const {
        const double inf = std::numeric_limits<double>::infinity();
        std::vector<double> t(pd_.dls.size(), inf);
        std::vector<uint8_t> state(pd_.dls.size(), 0);  // 0 not yet, 1 in progress (a form inside itself), 2 done
        std::function<double(uint32_t, int)> thin = [&](uint32_t dl, int depth) -> double {
            if (state[dl] == 2) return t[dl];
            if (state[dl] == 1 || depth > kListDepth) return inf;
            state[dl] = 1;
            double m = inf;
            const DL& d = pd_.dls[dl];
            for (const Cmd& c : d.cmds) {
                if ((c.op != Op::Image && c.op != Op::Instance) || c.a >= d.mats.size() || pd_.hidden(c, opt_.ocgHidden)) continue;
                const Mat& x = d.mats[c.a];
                double side;
                if (x.b == 0 && x.c == 0) side = std::min(std::fabs(x.a), std::fabs(x.d));
                else if (x.a == 0 && x.d == 0) side = std::min(std::fabs(x.b), std::fabs(x.c));
                else continue;
                if (c.op == Op::Image) m = std::min(m, side);
                else if (c.b < pd_.dls.size()) m = std::min(m, side * thin(c.b, depth + 1));
            }
            state[dl] = 2;
            return t[dl] = m;
        };
        for (uint32_t dl = 0; dl < pd_.dls.size(); ++dl) thin(dl, 0);
        return t;
    }
    const std::vector<double>& thinOf() {
        Band& owner = cacheOwner();
        if (owner.instPlan_) return owner.instPlan_->thin;
        if (owner.instThin_.size() != pd_.dls.size()) owner.instThin_ = thinImages();
        return owner.instThin_;
    }
    std::vector<double> instThin_;  // thinImages, with no plan from rasterize

    // What a tile of side n takes, with its reductions (tinyInstance).
    static size_t instanceTileBytes(int n) {
        size_t bytes = size_t(n) * n * 6;
        for (int m = n; m >= 4 && m % 2 == 0; m /= 2) bytes += size_t(m / 2) * (m / 2) * 4;
        return bytes;
    }

    // The page's plan of tiles, before the bands: the copies of small forms met in the page's order, through
    // forms and into the tiles they are drawn from, as the bands would meet them, each form and scale once, until
    // their tiles take kMaxInstanceTileBytes. The forms past that are drawn directly. Which are is the page's,
    // whatever threads and band heights draw it, and no thread keeps more tiles than that. What the walk does not
    // follow (clips, knockout groups, groups drawn point by point) only makes it count tiles that are then not
    // made: it stays within the budget.
    void planInstanceTiles(const Mat& M, InstancePlan& plan) {
        if (pd_.dls.empty()) return;
        std::unordered_set<uint64_t> met, direct;  // forms and scales met; copies walked into, drawn directly
        size_t bytes = 0;
        int visits = 0;
        std::function<void(uint32_t, const Mat&, double, int)> walk = [&](uint32_t dl, const Mat& Mx, double f, int depth) {
            const DL& d = pd_.dls[dl];
            for (const Cmd& c : d.cmds) {
                if (c.op != Op::Instance || c.b >= pd_.dls.size() || pd_.hidden(c, opt_.ocgHidden)) continue;
                if (depth > kListDepth || ++visits > kPlanVisits) return;
                const Mat M2 = d.mats[c.a].mul(Mx);
                int bin = 0;
                uint64_t key = 0;
                if (!instanceKey(c.b, M2, f, bin, key)) continue;
                float box[4], cq[4];
                Mat inv;
                if (reused(c.b) && contentBox(c.b, box) && box[2] > box[0] && box[3] > box[1] &&
                    instanceFits(c.b, box, M2, groupOf(c), f, cq) && invert(M2, inv)) {
                    if (plan.tiles.count(key)) continue;
                    if (met.insert(key).second && bytes < kMaxInstanceTileBytes) {
                        // its tile, drawn as drawInstanceTile draws it
                        const double scale = std::exp2(bin / 8.0);
                        const double bw = box[2] - box[0], bh = box[3] - box[1];
                        const int N = instanceTileSide(std::max(bw, bh) * scale);
                        const double k = N / std::max(bw, bh);
                        const Mat T{k, 0, 0, k, -box[0] * k + (N - bw * k) / 2, -box[1] * k + (N - bh * k) / 2};
                        plan.tiles.insert(key);
                        bytes += instanceTileBytes(N);
                        walk(c.b, T, double(float(k / scale)), depth + 1);
                        continue;
                    }
                }
                // A copy drawn directly is walked once per placement that differs in more than its offset: copies of
                // one form and scale bin placed a little larger or turned hold their own copies at other bins.
                if (direct.insert(placementKey(c.b, M2, f)).second) walk(c.b, M2, f, depth + 1);
            }
        };
        walk(0, M, 1, 0);
    }
    static constexpr int kPlanVisits = 1 << 20;  // forms looked at by planInstanceTiles at most
    // A form placed by M in a band of f px per device px, but for where: what decides the copies it holds.
    static uint64_t placementKey(uint32_t dl, const Mat& M, double f) {
        uint64_t h = 1469598103934665603ull ^ dl;
        for (double v : {double(M.a), double(M.b), double(M.c), double(M.d), f}) {
            uint64_t bits;
            std::memcpy(&bits, &v, sizeof bits);
            h = (h ^ bits) * 1099511628211ull;
            h ^= h >> 29;
        }
        return h;
    }

    bool tinyInstance(uint32_t dl, const Mat& M2, const GroupInfo* gi) {
        Band& owner = cacheOwner();
        int bin = 0;
        uint64_t key = 0;
        if (!instanceKey(dl, M2, vpx_, bin, key)) return false;
        auto it = owner.instTiles_.find(key);
        if (it == owner.instTiles_.end()) {
            // the page's plan; with none, the tiles this thread has room for
            if (owner.instPlan_ ? !owner.instPlan_->tiles.count(key) : owner.instTileBytes_ >= kMaxInstanceTileBytes) return false;
            if (!reused(dl)) return false;
            InstanceTile t;
            if (!contentBox(dl, t.box)) t.box[0] = t.box[2] = 0;
            it = owner.instTiles_.emplace(key, std::move(t)).first;
        }
        InstanceTile& t = it->second;  // nodes stay put while drawing the tile adds entries
        const float* b = t.box;
        if (!(b[2] > b[0] && b[3] > b[1])) return false;
        float cq[4];  // the copy's box
        if (!instanceFits(dl, b, M2, gi, vpx_, cq)) return false;
        const float qx0 = cq[0], qy0 = cq[1], qx1 = cq[2], qy1 = cq[3];
        // Inside a knockout group each element replaces what earlier ones drew, and a group in it composites
        // with the knockout group's initial backdrop (groupLayer); a tile composited here would do neither.
        if (knocking()) return false;
        const int blend = instanceBlend(dl, gi);
        Mat inv;
        if (!invert(M2, inv)) return true;  // degenerate: nothing to see
        if (!t.valid) {
            if (t.busy) return true;  // a form that contains itself: transparent inside its own tile
            if (stackSpent()) return false;
            t.busy = true;
            drawInstanceTile(dl, t, std::exp2(bin / 8.0));
            t.busy = false;
            t.valid = true;
            const int n = t.n;
            owner.instTileBytes_ += size_t(n) * n * 6;
            for (int m = n; m >= 4 && m % 2 == 0;) {  // the reductions, for copies far smaller than the tile
                const std::vector<uint32_t>& from = t.half.empty() ? t.px : t.half.back();
                const int h = m / 2;
                std::vector<uint32_t> to(size_t(h) * h);
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < h; ++x) {
                        const uint32_t* p = &from[size_t(2 * y) * m + 2 * x];
                        uint32_t q = 0;
                        for (int ch = 0; ch < 32; ch += 8)
                            q |= ((((p[0] >> ch) & 0xff) + ((p[1] >> ch) & 0xff) + ((p[m] >> ch) & 0xff) +
                                   ((p[m + 1] >> ch) & 0xff) + 2) >> 2) << ch;
                        to[size_t(y) * h + x] = q;
                    }
                owner.instTileBytes_ += to.size() * 4;
                t.half.push_back(std::move(to));
                m = h;
            }
            t.lit.assign(size_t(n + 1) * (n + 1), 0);
            for (int y = 0; y < n; ++y)
                for (int x = 0; x < n; ++x)
                    t.lit[size_t(y + 1) * (n + 1) + x + 1] = uint16_t(
                        (t.px[size_t(y) * n + x] >> 24 ? 1 : 0) + t.lit[size_t(y) * (n + 1) + x + 1] +
                        t.lit[size_t(y + 1) * (n + 1) + x] - t.lit[size_t(y) * (n + 1) + x]);
        }
        const Clip& cl = clips_.back();
        const int x0 = std::max({0, cl.x0, ifloor(qx0)}), x1 = std::min({W_, cl.x1, iceil(qx1)});
        const int y0 = std::max({Y0_, cl.y0, ifloor(qy0)}), y1 = std::min({Y1_, cl.y1, iceil(qy1)});
        if (x0 >= x1 || y0 >= y1) return true;
        ensureMask(int(clips_.size()) - 1);
        const uint8_t* mk = cl.mask >= 0 ? pool_[size_t(cl.mask)].data() : nullptr;
        const int savedMode = mode_;
        mode_ = blend;
        updateSimple();
        const float alpha = elementAlpha(gi ? gi->alpha : 1.f);
        // Each pixel averages S x S points of the tile: about one per tile pixel it covers. A copy more than 8 tile
        // pixels across a pixel takes them from a reduction of the tile with no more than that: points of the tile
        // itself would leave most of what covers the pixel out.
        int lv = 0;
        while (lv < int(t.half.size()) && t.k / std::exp2(lv) > 8 * M2.scale()) ++lv;
        const uint32_t* tpx = lv ? t.half[size_t(lv - 1)].data() : t.px.data();
        const double tk = t.k / std::exp2(lv), tox = t.ox / std::exp2(lv), toy = t.oy / std::exp2(lv);
        const int S = std::clamp(int(std::ceil(tk / M2.scale())), 1, 8);
        const int N = t.n >> lv;
        const float inv2 = 1.f / float(S * S);
        double off[8];  // the sample offsets within a pixel
        for (int i = 0; i < S; ++i) off[i] = (i + 0.5) / S;
        for (int y = y0; y < y1; ++y) {
            uint32_t* row = rowAt(y);
            const uint8_t* mrow = mk ? mk + size_t(y - Y0_) * W_ : nullptr;
            for (int x = x0; x < x1; ++x) {
                float m = mrow ? mrow[x] / 255.f : 1.f;
                if (m <= 0) continue;
                if (S > 1 && clearUnder(t, inv, b, off, S, x, y)) continue;  // every sample transparent
                uint32_t sum[4] = {0, 0, 0, 0};
                for (int j = 0; j < S; ++j)
                    for (int i = 0; i < S; ++i) {
                        const double dx = x + off[i], dy = y + off[j];
                        const double u = inv.a * dx + inv.c * dy + inv.e, v = inv.b * dx + inv.d * dy + inv.f;
                        const double tx = (u - b[0]) * tk + tox, ty = (v - b[1]) * tk + toy;
                        if (!(tx >= 0 && ty >= 0 && tx < N && ty < N)) continue;
                        const uint32_t q = tpx[size_t(int(ty)) * N + size_t(int(tx))];
                        for (int ch = 0; ch < 4; ++ch) sum[ch] += (q >> (8 * ch)) & 0xff;
                    }
                if (!sum[3]) continue;
                const float a = float(sum[3]) * inv2 / 255.f;
                uint32_t col = 0;
                for (int ch = 0; ch < 3; ++ch) col |= std::min(255u, (sum[ch] * 255u + sum[3] / 2) / sum[3]) << (8 * ch);
                const float cov = a * alpha * m;
                if (cov > kMinCov) put(row[x], col, cov);
            }
        }
        mode_ = savedMode;
        updateSimple();
        return true;
    }

    // Blend modes whose result, over a pixel, is not the blend of the pixel's mean colours. Every mode but Normal:
    // Multiply, Screen, Overlay and Exclusion are linear in the source for a given backdrop, but the backdrop varies
    // within the pixel as well, and the mean of a product is not the product of the means.
    static bool nonlinearBlend(int mode) { return mode != kBlendNormal; }

    // Whether every sample of pixel (x, y) lands on a tile pixel without alpha (or off the tile). The samples
    // lie within the box of the four corner ones; a small margin covers rounding, and coordinates too large
    // for that margin to hold say no.
    static bool clearUnder(const InstanceTile& t, const Mat& inv, const float* b, const double* off, int S, int x,
                           int y) {
        const int N = t.n;
        double tx0 = 1e300, tx1 = -1e300, ty0 = 1e300, ty1 = -1e300;
        for (int j : {0, S - 1})
            for (int i : {0, S - 1}) {
                const double dx = x + off[i], dy = y + off[j];
                const double u = inv.a * dx + inv.c * dy + inv.e, v = inv.b * dx + inv.d * dy + inv.f;
                const double tx = (u - b[0]) * t.k + t.ox, ty = (v - b[1]) * t.k + t.oy;
                tx0 = std::min(tx0, tx); tx1 = std::max(tx1, tx);
                ty0 = std::min(ty0, ty); ty1 = std::max(ty1, ty);
            }
        const double mag = (std::fabs(inv.a) + std::fabs(inv.b) + std::fabs(inv.c) + std::fabs(inv.d)) * (double(x) + double(y) + 2) +
                           std::fabs(inv.e) + std::fabs(inv.f) + std::fabs(double(b[0])) + std::fabs(double(b[1]));
        if (!(mag * std::fabs(t.k) < 1e9) || !(std::fabs(t.ox) + std::fabs(t.oy) < 1e9)) return false;
        if (!(tx0 == tx0 && tx1 == tx1 && ty0 == ty0 && ty1 == ty1)) return false;
        constexpr double e = 1e-5;  // well above the rounding of values this size
        if (tx1 + e < 0 || ty1 + e < 0 || tx0 - e >= N || ty0 - e >= N) return true;  // off the tile
        const int c0 = std::max(0, int(std::floor(tx0 - e))), c1 = std::min(N - 1, int(std::floor(tx1 + e)));
        const int r0 = std::max(0, int(std::floor(ty0 - e))), r1 = std::min(N - 1, int(std::floor(ty1 + e)));
        if (c0 > c1 || r0 > r1) return true;
        const uint16_t* L = t.lit.data();
        const int w = N + 1;
        return L[(r1 + 1) * w + c1 + 1] - L[r0 * w + c1 + 1] - L[(r1 + 1) * w + c0] + L[r0 * w + c0] == 0;
    }

    // Draws a form's content box into t, as it would be drawn at 'scale' device pixels per unit: thin lines,
    // dashes and small symbols follow the policies of that size.
    void drawInstanceTile(uint32_t dl, InstanceTile& t, double scale) {
        const double bw = t.box[2] - t.box[0], bh = t.box[3] - t.box[1];
        const double devPx = std::max(bw, bh) * scale;  // the form's size on the page
        t.n = instanceTileSide(devPx);
        const int N = t.n;
        t.px.assign(size_t(N) * N, 0);
        t.k = N / std::max(bw, bh);  // the same along both axes
        t.ox = (N - bw * t.k) / 2;
        t.oy = (N - bh * t.k) / 2;
        const Mat T{t.k, 0, 0, t.k, -t.box[0] * t.k + t.ox, -t.box[1] * t.k + t.oy};
        auto tb = std::make_unique<Band>(pd_, N, N, t.px.data(), opt_);
        tb->transparent_ = true;
        tb->tileDepth_ = tileDepth_ + 1;
        tb->root_ = &cacheOwner();
        tb->stackTop_ = stackTop_;
        tb->stackBudget_ = stackBudget_;
        tb->vpx_ = float(t.k / scale);
        // Copies this small make a texture, as pattern cells do: a thin line widened to a pixel in each of
        // them would cover the whole area, so thin lines keep their true coverage. Larger ones are drawn as
        // they would be directly.
        if (devPx < kInstanceTextureBelow) tb->thinFull_ = false;
        tb->avgMode_ = avgMode_;
        tb->updateSimple();
        const DL& sub = pd_.dls[dl];
        const float sc = float(T.scale());
        tb->pageH_ = N;
        for (int y0 = 0, y1; y0 < N; y0 = y1) {
            y1 = bandEnd(y0, opt_.bandH, N);
            tb->begin(y0, y1);
            for (const Cmd& cc : sub.cmds) tb->cmd(sub, cc, T, sc, 1, true);
            tb->flushTiny();
        }
    }

    // Union of the boxes of a DL's commands, in its own coordinates.
    bool contentBox(uint32_t dl, float* out) const {
        const DL& d = pd_.dls[dl];
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
        std::vector<Box> clipsIn;  // boxes of the clips in force (an unbounded shading takes its clip's)
        for (const Cmd& c : d.cmds) {
            if (c.op == Op::ClipPush) {
                Box b = validBox(d.box(c)) ? d.box(c) : Box{{-1e30f, -1e30f, 1e30f, 1e30f}};
                if (!clipsIn.empty()) {
                    const Box& o = clipsIn.back();
                    b = Box{{std::max(b[0], o[0]), std::max(b[1], o[1]), std::min(b[2], o[2]), std::min(b[3], o[3])}};
                }
                clipsIn.push_back(b);
                continue;
            }
            if (c.op == Op::ClipPop) {
                if (!clipsIn.empty()) clipsIn.pop_back();
                continue;
            }
            Box bx;
            if (validBox(d.box(c))) bx = d.box(c);
            else if (!clipsIn.empty() && clipsIn.back()[2] < 1e29f && clipsIn.back()[0] > -1e29f) bx = clipsIn.back();
            else return false;  // unbounded content: no box
            x0 = std::min(x0, bx[0]); y0 = std::min(y0, bx[1]); x1 = std::max(x1, bx[2]); y1 = std::max(y1, bx[3]);
        }
        if (!(x1 > x0 && y1 > y0)) return false;
        out[0] = x0; out[1] = y0; out[2] = x1; out[3] = y1;
        return true;
    }

    uint32_t drawAverage(const Shading& S) {
        Tile t;
        t.tw = t.th = kAverageSide;
        t.spanX = std::fabs(S.xstep); t.spanY = std::fabs(S.ystep);
        t.ox = S.bbox[0]; t.oy = S.bbox[1];
        // True coverage of thin lines: drawing them a pixel wide keeps a lone line visible, but here it
        // would only darken the colour of the whole cell.
        paintCells(S, t, /*average=*/true);
        double sum[4] = {0, 0, 0, 0};
        for (uint32_t q : t.px)
            for (int k = 0; k < 4; ++k) sum[k] += (q >> (8 * k)) & 0xff;
        const double n = double(t.px.size()), a = sum[3] / n;
        uint32_t c = 0;
        if (a >= 0.5) {
            c = uint32_t(a + 0.5) << 24;
            for (int k = 0; k < 3; ++k) c |= uint32_t(std::min(255.0, sum[k] / n * 255.0 / a + 0.5)) << (8 * k);
        }
        return c;
    }

    // Draws the copies of a pattern cell that fall in tile t (t.tw x t.th px over spanX x spanY pattern units
    // from ox, oy), premultiplied, into t.px.
    // average: drawn to be averaged (true coverage of thin lines; nested patterns by their average colour).
    // exact: thin lines keep their true coverage.
    void paintCells(const Shading& S, Tile& t, bool average = false, bool exact = false) {
        double sx = t.tw / double(t.spanX), sy = t.th / double(t.spanY);
        Mat T{sx, 0, 0, sy, -t.ox * sx, -t.oy * sy};  // pattern space -> tile pixels
        t.px.assign(size_t(t.tw) * t.th, 0);
        auto tb = std::make_unique<Band>(pd_, t.tw, t.tw, t.px.data(), opt_);  // on the heap: tiles nest deep
        if (shapeOnly_) drawShapes(*tb);
        tb->transparent_ = true;
        tb->tileDepth_ = tileDepth_ + 1;
        tb->root_ = &cacheOwner();
        tb->stackTop_ = stackTop_;
        tb->stackBudget_ = stackBudget_;
        if (average || exact) tb->thinFull_ = false;
        tb->avgMode_ = average;
        // A finer tile: thin lines drawn a pixel wide keep the device pixel's width; with their true coverage
        // they are drawn at the tile's own pixel, nearer their true shape. An average does not depend on where it
        // was first asked for (it is cached per pattern).
        tb->filterSS_ = tileSS_ == 1 ? std::max(1, t.ss) : filterSS_;
        if (!average && (t.ss > 1 || tileSS_ != 1)) {
            tb->tileSS_ = tileSS_ * t.ss;
            if (tb->thinFull_) tb->vpx_ = float(tb->tileSS_);
        }
        tb->updateSimple();
        const DL& cell = pd_.dls[S.cell];
        const double ax = std::fabs(S.xstep), ay = std::fabs(S.ystep);
        float bw = S.bbox[2] - S.bbox[0], bh = S.bbox[3] - S.bbox[1];
        int K = int(std::min(320.0, std::ceil((bw + t.spanX) / ax) + 1)), L = int(std::min(320.0, std::ceil((bh + t.spanY) / ay) + 1));
        tb->pageH_ = t.th;
        for (int y0 = 0, y1; y0 < t.th; y0 = y1) {
            y1 = bandEnd(y0, opt_.bandH, t.th);
            tb->begin(y0, y1);
            for (int l = -L; l <= L; ++l)
                for (int k = -K; k <= K; ++k) {
                    float dx = k * S.xstep, dy = l * S.ystep;
                    if (S.bbox[2] + dx <= t.ox || S.bbox[0] + dx >= t.ox + t.spanX) continue;
                    if (S.bbox[3] + dy <= t.oy || S.bbox[1] + dy >= t.oy + t.spanY) continue;
                    Mat Tk = Mat{1, 0, 0, 1, dx, dy}.mul(T);
                    int rx0 = std::max(0, ifloor((S.bbox[0] + dx - t.ox) * sx)), rx1 = std::min(t.tw, iceil((S.bbox[2] + dx - t.ox) * sx));
                    int ry0 = std::max(y0, ifloor((S.bbox[1] + dy - t.oy) * sy)), ry1 = std::min(y1, iceil((S.bbox[3] + dy - t.oy) * sy));
                    if (rx0 >= rx1 || ry0 >= ry1) continue;
                    tb->clips_.resize(1);
                    tb->clips_[0] = Clip{rx0, ry0, rx1, ry1};
                    tb->pendingFrom_ = 1;
                    float sc = float(Tk.scale());
                    {
                    for (const Cmd& cc : cell.cmds) tb->cmd(cell, cc, Tk, sc, 1, true);
                    tb->flushTiny();
                }
                }
        }
    }

    // Whether M (page -> device) is fitViewport's unrotated, unzoomed fit of the page to W pixels; then type 1
    // pixel centres go to the page by the page's size over W (ShadeSampler::ratio).
    static void pageRatio(const Mat& M, const double* box, int W, const Shading& S, ShadeSampler& o) {
        const double pw = box[2] - box[0], s = W / pw;
        if (!(pw > 0) || M.a != s || M.b != 0 || M.c != 0 || M.d != -s || M.e != -box[0] * s || M.f != box[3] * s) return;
        if (!invert(S.m, o.sinv)) return;
        o.ratio = true, o.rx0 = box[0], o.ry1 = box[3], o.rpw = pw, o.rW = W;
    }
    static bool setupType1(const Shading& S, const Mat& dev, ShadeSampler& o) {
        const Mat F = S.fmat.mul(dev);  // domain -> device
        if (!invert(F, o.inv2) || !S.func) return false;
        const Mat& m = S.fmat;
        const double det = m.a * m.d - m.b * m.c;
        if (!(det != 0) || !std::isfinite(det)) return false;
        if (m.b == 0 && m.c == 0) o.fa = 1 / m.a, o.fb = 0, o.fc = 0, o.fd = 1 / m.d;
        else if (m.a == 0 && m.d == 0) o.fa = 0, o.fb = 1 / m.c, o.fc = 1 / m.b, o.fd = 0;
        else o.fa = m.d / det, o.fb = -m.b / det, o.fc = -m.c / det, o.fd = m.a / det;
        o.fe = m.e, o.ff = m.f;
        const double wpx = (S.domain[1] - S.domain[0]) * std::hypot(F.a, F.b);
        const double hpx = (S.domain[3] - S.domain[2]) * std::hypot(F.c, F.d);
        o.useGrid = wpx <= Shading::kGrid && hpx <= Shading::kGrid;
        if (o.useGrid) {  // a pixel's extent in cells, along each axis of the domain
            const double cw = (S.domain[1] - S.domain[0]) / Shading::kGrid, ch = (S.domain[3] - S.domain[2]) / Shading::kGrid;
            o.gfx = float((std::fabs(o.inv2.a) + std::fabs(o.inv2.c)) / cw);
            o.gfy = float((std::fabs(o.inv2.b) + std::fabs(o.inv2.d)) / ch);
        }
        return true;
    }

public:
    // Type 1 shadings whose function is costly enough, with the part of the page their top-level uses can
    // reach: fillPlanes makes their colours on the GPU (the same colours the bands would compute).
    static std::vector<ShadePlane> type1Planes(const PageDL& pd, const Shading* shadings, size_t nsh, const Viewport& vp,
                                               const std::vector<std::vector<uint32_t>>& bins, const RasterOptions& opt) {
        std::vector<ShadePlane> out;
        const DL& d = pd.dls[0];
        auto shadeOf = [&](uint32_t pi) -> uint16_t {
            if (opt.recolor) return pi < opt.recolor->paints.size() ? opt.recolor->paints[pi].fillShade : 0;
            return pi < pd.paints.size() ? pd.paints[pi].fillShade : 0;
        };
        struct Want { uint16_t ref; int x0, y0, x1, y1; };
        std::vector<Want> want;
        for (const auto& bin : bins)
            for (uint32_t i : bin) {
                const Cmd& c = d.cmds[i];
                uint16_t ref = 0;
                if (c.op == Op::Shading || (c.op == Op::Path && (c.flags & kFill) && !(c.flags & kStroke)))
                    ref = shadeOf(c.paint);
                if (!ref || ref > nsh || shadings[ref - 1].type != 1 || !validBox(d.box(c))) continue;
                const DevBox b = xfBox(vp.m, d.box(c));
                if (!(b.x0 < b.x1 && b.y0 < b.y1)) continue;
                Want w{ref, std::max(0, ifloor(std::max(b.x0, -1.f)) - 1), std::max(0, ifloor(std::max(b.y0, -1.f)) - 1),
                       std::min(vp.w, iceil(std::min(b.x1, float(vp.w) + 1)) + 1),
                       std::min(vp.h, iceil(std::min(b.y1, float(vp.h) + 1)) + 1)};
                if (w.x0 >= w.x1 || w.y0 >= w.y1) continue;
                bool merged = false;
                for (Want& o : want)
                    if (o.ref == ref) {
                        o.x0 = std::min(o.x0, w.x0), o.y0 = std::min(o.y0, w.y0);
                        o.x1 = std::max(o.x1, w.x1), o.y1 = std::max(o.y1, w.y1);
                        merged = true;
                    }
                if (!merged) want.push_back(w);
            }
        for (const Want& w : want) {
            const Shading& S = shadings[w.ref - 1];
            ShadeSampler o;
            o.S = &S;
            const Mat dev = S.m.mul(vp.m);
            if (!invert(dev, o.inv) || !setupType1(S, dev, o) || o.useGrid) continue;
            pageRatio(vp.m, pd.box, vp.w, S, o);
            const size_t pw = size_t(w.x1 - w.x0), ph = size_t(w.y1 - w.y0);
            // Worth the GPU only for long functions over many pixels.
            if (pw * ph > (size_t(1) << 24) || double(pw * ph) * S.func->cost() < 2e8 || !gpu::available()) continue;
            ShadePlane P;
            P.ref = w.ref, P.dev = dev, P.x0 = w.x0, P.y0 = w.y0, P.x1 = w.x1, P.y1 = w.y1;
            P.page = vp.m, P.W = vp.w;
            std::copy(pd.box, pd.box + 4, P.box);
            P.px.resize(pw * ph);
            const size_t nb = size_t((w.y1 - 1) / ShadePlane::kRows - w.y0 / ShadePlane::kRows + 1);
            P.block = std::make_unique<std::atomic<uint8_t>[]>(nb);
            for (size_t k = 0; k < nb; ++k) P.block[k].store(ShadePlane::kFree, std::memory_order_relaxed);
            out.push_back(std::move(P));
        }
        return out;
    }
    // Computes the planes' free blocks on the GPU until stop or a failure: the last block of every group of
    // kDecideRows rows first (bands go down their group from its first row), then the one before, and so on.
    static void fillPlanes(std::vector<ShadePlane>& planes, const Shading* shadings, const std::atomic<bool>& stop) {
        for (ShadePlane& P : planes) {
            const Shading& S = shadings[P.ref - 1];
            ShadeSampler o;
            o.S = &S;
            o.bg = S.hasBackground ? (S.background | 0xff000000u) : 0;
            if (!invert(P.dev, o.inv) || !setupType1(S, P.dev, o)) continue;
            pageRatio(P.page, P.box, P.W, S, o);
            const size_t pw = size_t(P.x1 - P.x0);
            std::vector<double> in;
            std::vector<uint32_t> at, got;
            constexpr int R = ShadePlane::kRows, per = kDecideRows / R;
            static_assert(kDecideRows % R == 0, "blocks within groups");
            std::vector<int> order;
            for (int j = per - 1; j >= 0; --j)
                for (int g = (P.y1 - 1) / kDecideRows; g >= P.y0 / kDecideRows; --g)
                    if (const int b = g * per + j; b * R < P.y1 && (b + 1) * R > P.y0) order.push_back(b);
            for (const int b : order) {
                if (stop.load(std::memory_order_relaxed)) return;
                std::atomic<uint8_t>& st = P.block[size_t(b - P.y0 / R)];
                uint8_t free = ShadePlane::kFree;
                if (!st.compare_exchange_strong(free, ShadePlane::kGpu, std::memory_order_acq_rel)) continue;
                const int r0 = std::max(P.y0, b * R), r1 = std::min(P.y1, (b + 1) * R);
                in.clear(), at.clear();
                for (int y = r0; y < r1; ++y)
                    for (int x = P.x0; x < P.x1; ++x) {
                        double uv[2];
                        const size_t k = size_t(y - P.y0) * pw + size_t(x - P.x0);
                        if (o.type1Point(x, float(y) + 0.5f, uv, &P.px[k])) {
                            in.push_back(uv[0]), in.push_back(uv[1]);
                            at.push_back(uint32_t(k));
                        }
                    }
                got.resize(at.size());
                if (!at.empty() && !S.func->colorsAccel(in.data(), int(at.size()), got.data())) {
                    st.store(ShadePlane::kCpu, std::memory_order_release);  // the bands compute it
                    break;                                                   // and the rest of this plane
                }
                for (size_t i = 0; i < at.size(); ++i) P.px[at[i]] = got[i] | 0xff000000u;
                st.store(ShadePlane::kDone, std::memory_order_release);
            }
        }
    }
    std::vector<ShadePlane>* planes_ = nullptr;

private:
    const ShadeSampler* prepShade(uint16_t ref, const Mat& M) {
        if (ref == 0 || ref > (*shadings_).size()) return nullptr;
        const Shading& S = (*shadings_)[ref - 1];
        ShadeSampler& o = sampler_;
        o = ShadeSampler{};
        o.S = &S;
        o.W = W_;
        o.bg = S.hasBackground ? (S.background | 0xff000000u) : 0;
        Mat dev = S.m.mul(M);
        if (!invert(dev, o.inv)) return nullptr;
        if (S.type == Shading::kTiling) {
            if (S.cell >= pd_.dls.size()) return nullptr;
            o.tileRef = ref;  // drawn when a pixel needs it: a fill whose box meets the band may still miss it
            o.tileDev = dev;
        } else if (S.type == 1) {
            if (!setupType1(S, dev, o)) return nullptr;
            pageRatio(M, pd_.box, W_, S, o);
            if (planes_)
                for (ShadePlane& P : *planes_)
                    if (P.ref == ref && P.dev.a == dev.a && P.dev.b == dev.b && P.dev.c == dev.c && P.dev.d == dev.d &&
                        P.dev.e == dev.e && P.dev.f == dev.f && Y0_ < P.y1 && Y1_ > P.y0) {
                        o.plane = &P;
                        break;
                    }
        } else if (S.type == 2) {
            o.dx = S.coords[2] - S.coords[0]; o.dy = S.coords[3] - S.coords[1];
            float l2 = o.dx * o.dx + o.dy * o.dy;
            if (!(l2 > 0) || S.lut.empty()) return nullptr;
            o.il2 = 1.f / l2;
            o.setGradient();
        } else if (S.type == 3) {
            float dcx = S.coords[3] - S.coords[0], dcy = S.coords[4] - S.coords[1], dr = S.coords[5] - S.coords[2];
            o.ra = dcx * dcx + dcy * dcy - dr * dr;
            if (S.lut.empty()) return nullptr;
            o.setGradient();
        } else {
            o.mesh = meshBuffer(S, ref, dev);
            if (!o.mesh) return nullptr;
        }
        return &o;
    }

    const uint32_t* meshBuffer(const Shading& S, uint16_t ref, const Mat& dev) {
        if (meshKey_ == ref && meshY0_ == Y0_ && meshM_.a == dev.a && meshM_.b == dev.b && meshM_.c == dev.c &&
            meshM_.d == dev.d && meshM_.e == dev.e && meshM_.f == dev.f)
            return meshBuf_.data();
        if (meshBuf_.size() < size_t(W_) * maxH_) meshBuf_.assign(size_t(W_) * maxH_, 0);
        else memset(meshBuf_.data(), 0, size_t(W_) * H_ * sizeof(uint32_t));
        meshKey_ = ref; meshY0_ = Y0_; meshM_ = dev;
        const bool lut = S.useT && S.lut.size() == 512;
        // One Gouraud triangle in device space into meshBuf_ (rows of this band).
        auto drawTri = [&](const float (&X)[3], const float (&Y)[3], const float (&C)[3][3], bool useT) {
            float ymin = std::min({Y[0], Y[1], Y[2]}), ymax = std::max({Y[0], Y[1], Y[2]});
            float xmin = std::min({X[0], X[1], X[2]}), xmax = std::max({X[0], X[1], X[2]});
            if (ymax <= Y0_ || ymin >= Y1_ || xmax <= 0 || xmin >= W_) return;
            float area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
            if (std::fabs(area) < 1e-12f) return;
            // colour as a plane: c = A x + B y + K
            float gA[3], gB[3], gK[3];
            int nch = useT ? 1 : 3;
            for (int ch = 0; ch < nch; ++ch) {
                float c0 = C[0][ch], c1 = C[1][ch], c2 = C[2][ch];
                gA[ch] = ((c1 - c0) * (Y[2] - Y[0]) - (c2 - c0) * (Y[1] - Y[0])) / area;
                gB[ch] = ((c2 - c0) * (X[1] - X[0]) - (c1 - c0) * (X[2] - X[0])) / area;
                gK[ch] = c0 - gA[ch] * X[0] - gB[ch] * Y[0];
            }
            int ry0 = std::max(Y0_, iceil(ymin - 0.5f)), ry1 = std::min(Y1_, iceil(ymax - 0.5f));
            for (int y = ry0; y < ry1; ++y) {
                float py = y + 0.5f, xl = 1e30f, xr = -1e30f;
                for (int e = 0; e < 3; ++e) {
                    float ax = X[e], ay = Y[e], bx = X[(e + 1) % 3], by = Y[(e + 1) % 3];
                    if ((py < ay) == (py < by)) continue;  // half-open crossing
                    float xx = ax + (py - ay) * (bx - ax) / (by - ay);
                    xl = std::min(xl, xx); xr = std::max(xr, xx);
                }
                if (xl > xr) continue;
                int x0 = std::max(0, iceil(xl - 0.5f)), x1 = std::min(W_, iceil(xr - 0.5f));
                uint32_t* row = meshBuf_.data() + size_t(y - Y0_) * W_;
                for (int x = x0; x < x1; ++x) {
                    float px = x + 0.5f;
                    if (useT) {
                        float t = gA[0] * px + gB[0] * py + gK[0];
                        row[x] = S.lut[lutIndex(t)] | 0xff000000u;
                    } else {
                        auto ch = [&](int k) { return uint32_t(std::clamp(gA[k] * px + gB[k] * py + gK[k] + 0.5f, 0.f, 255.f)); };
                        row[x] = 0xff000000u | ch(2) << 16 | ch(1) << 8 | ch(0);
                    }
                }
            }
        };
        // Fast path kFastLatticeMesh: the same triangle, its colour plane worked out only once a pixel centre is
        // found inside it (most cells of a lattice at its pixel-sized level hold none, or one), with the same
        // arithmetic, so it writes the same pixels.
        // Drawn from the last triangle back (rev), a pixel already written keeps its colour: the last triangle
        // over a pixel is the one that sets it either way. 'left' counts the pixels of each row not yet written,
        // and leftAll those of the band; once none are left, no earlier triangle can change anything.
        std::vector<int>& left = meshLeft_;
        size_t leftAll = 0;
        bool rev = false;
        auto drawTriLazy = [&](const float (&X)[3], const float (&Y)[3], const float (&C)[3][3], bool useT) {
            float ymin = std::min({Y[0], Y[1], Y[2]}), ymax = std::max({Y[0], Y[1], Y[2]});
            float xmin = std::min({X[0], X[1], X[2]}), xmax = std::max({X[0], X[1], X[2]});
            if (ymax <= Y0_ || ymin >= Y1_ || xmax <= 0 || xmin >= W_) return;
            int ry0 = std::max(Y0_, iceil(ymin - 0.5f)), ry1 = std::min(Y1_, iceil(ymax - 0.5f));
            if (rev) {  // rows already full at either end need no work
                while (ry0 < ry1 && left[size_t(ry0 - Y0_)] == 0) ++ry0;
                while (ry1 > ry0 && left[size_t(ry1 - 1 - Y0_)] == 0) --ry1;
            }
            if (ry0 >= ry1) return;
            float area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
            if (std::fabs(area) < 1e-12f) return;
            float gA[3], gB[3], gK[3];
            bool plane = false;
            const int nch = useT ? 1 : 3;
            for (int y = ry0; y < ry1; ++y) {
                if (rev && left[size_t(y - Y0_)] == 0) continue;
                float py = y + 0.5f, xl = 1e30f, xr = -1e30f;
                for (int e = 0; e < 3; ++e) {
                    float ax = X[e], ay = Y[e], bx = X[(e + 1) % 3], by = Y[(e + 1) % 3];
                    if ((py < ay) == (py < by)) continue;  // half-open crossing
                    float xx = ax + (py - ay) * (bx - ax) / (by - ay);
                    xl = std::min(xl, xx); xr = std::max(xr, xx);
                }
                if (xl > xr) continue;
                int x0 = std::max(0, iceil(xl - 0.5f)), x1 = std::min(W_, iceil(xr - 0.5f));
                if (x0 >= x1) continue;
                if (!plane) {
                    plane = true;
                    for (int ch = 0; ch < nch; ++ch) {
                        float c0 = C[0][ch], c1 = C[1][ch], c2 = C[2][ch];
                        gA[ch] = ((c1 - c0) * (Y[2] - Y[0]) - (c2 - c0) * (Y[1] - Y[0])) / area;
                        gB[ch] = ((c2 - c0) * (X[1] - X[0]) - (c1 - c0) * (X[2] - X[0])) / area;
                        gK[ch] = c0 - gA[ch] * X[0] - gB[ch] * Y[0];
                    }
                }
                uint32_t* row = meshBuf_.data() + size_t(y - Y0_) * W_;
                int wrote = 0;
                for (int x = x0; x < x1; ++x) {
                    if (rev && row[x]) continue;  // written pixels are opaque, never 0
                    ++wrote;
                    float px = x + 0.5f;
                    if (useT) {
                        float t = gA[0] * px + gB[0] * py + gK[0];
                        row[x] = S.lut[lutIndex(t)] | 0xff000000u;
                    } else {
                        auto ch = [&](int k) { return uint32_t(std::clamp(gA[k] * px + gB[k] * py + gK[k] + 0.5f, 0.f, 255.f)); };
                        row[x] = 0xff000000u | ch(2) << 16 | ch(1) << 8 | ch(0);
                    }
                }
                if (rev) {
                    left[size_t(y - Y0_)] -= wrote;
                    leftAll -= size_t(wrote);
                }
            }
        };
        const bool fastMesh = (opt_.fastPaths & kFastLatticeMesh) != 0;
        auto setC = [&](float* c, uint32_t v) { c[0] = float(v & 0xff); c[1] = float((v >> 8) & 0xff); c[2] = float((v >> 16) & 0xff); };
        if (!S.lattice.empty()) {
            // Pick the coarsest level whose average cell is at most about a pixel.
            DevBox bb = xfBox(dev, S.latBox);
            double area = std::max(1.0, double(bb.x1 - bb.x0) * double(bb.y1 - bb.y0));
            size_t lv = 0;
            while (lv + 1 < S.lattice.size()) {
                const Shading::Lattice& n = S.lattice[lv + 1];
                double cells = double(n.w - 1) * double(n.h - 1);
                if (area / cells > 1.0) break;
                ++lv;
            }
            const Shading::Lattice& L = S.lattice[lv];
            const bool useT = lut && L.t.size() == size_t(L.w) * size_t(L.h);
            if (!useT && L.c.size() != size_t(L.w) * size_t(L.h)) return nullptr;
            // Device-space vertices of the level, once per (shading, transform); bands reuse them.
            if (!lat_ || latKey_ != ref || latLevel_ != lv || memcmp(&latM_, &dev, sizeof(Mat)) != 0) {
                latKey_ = ref; latLevel_ = lv; latM_ = dev;
                lat_ = latticeDev(S, L, lv, dev);
            }
            const std::vector<float>& latDev = lat_->dev;
            const std::vector<float>& latRowY = lat_->rowY;
            auto vert = [&](size_t k, float& x, float& y, float* c) {
                x = latDev[2 * k]; y = latDev[2 * k + 1];
                if (useT) { c[0] = L.t[k]; c[1] = c[2] = 0; }
                else setC(c, L.c[k]);
            };
            auto cell = [&](size_t a) {
                size_t b = a + 1, c = a + size_t(L.w), e = c + 1;
                float X[3], Y[3], C[3][3];
                vert(a, X[0], Y[0], C[0]); vert(b, X[1], Y[1], C[1]); vert(c, X[2], Y[2], C[2]);
                if (fastMesh) drawTriLazy(X, Y, C, useT);
                else drawTri(X, Y, C, useT);
                vert(b, X[0], Y[0], C[0]); vert(e, X[1], Y[1], C[1]); vert(c, X[2], Y[2], C[2]);
                if (fastMesh) drawTriLazy(X, Y, C, useT);
                else drawTri(X, Y, C, useT);
            };
            if (fastMesh && !lat_->strips.empty()) {  // the cells that may reach this band, the last first
                const size_t cw = size_t(L.w - 1);
                meshOrder_.clear();
                forStripRuns(lat_->strips, Y0_, Y1_, triSpan_, [&](uint32_t k) { meshOrder_.push_back(k); });
                left.assign(size_t(H_), W_);
                leftAll = size_t(W_) * size_t(H_);
                rev = true;
                for (size_t i = meshOrder_.size(); i-- > 0 && leftAll;) {
                    const uint32_t k = meshOrder_[i];
                    const size_t a = size_t(k / cw) * size_t(L.w) + k % cw;
                    const size_t b = a + 1, c = a + size_t(L.w), e = c + 1;
                    float X[3], Y[3], C[3][3];
                    vert(b, X[0], Y[0], C[0]); vert(e, X[1], Y[1], C[1]); vert(c, X[2], Y[2], C[2]);
                    drawTriLazy(X, Y, C, useT);
                    vert(a, X[0], Y[0], C[0]); vert(b, X[1], Y[1], C[1]); vert(c, X[2], Y[2], C[2]);
                    drawTriLazy(X, Y, C, useT);
                }
                return meshBuf_.data();
            }
            for (int r = 0; r + 1 < L.h; ++r) {
                if (latRowY[size_t(r) * 2 + 1] <= Y0_ || latRowY[size_t(r) * 2] >= Y1_) continue;
                for (int i = 0; i + 1 < L.w; ++i) cell(size_t(r) * size_t(L.w) + size_t(i));
            }
            return meshBuf_.data();
        }
        size_t nv = S.tri.size() / 2;
        bool useT = lut && S.triT.size() >= nv;
        if (!useT && S.triC.size() < nv) return nullptr;
        auto tri = [&](size_t t) {
            const size_t v = t * 3;
            float X[3], Y[3], C[3][3];
            for (int k = 0; k < 3; ++k) {
                Pt q = xf(dev, S.tri[(v + k) * 2], S.tri[(v + k) * 2 + 1]);
                X[k] = q.x; Y[k] = q.y;
                if (useT) { C[k][0] = S.triT[v + k]; C[k][1] = C[k][2] = 0; }
                else setC(C[k], S.triC[v + k]);
            }
            if (fastMesh) drawTriLazy(X, Y, C, useT);
            else drawTri(X, Y, C, useT);
        };
        const size_t ntri = nv / 3;
        // A band visits only the triangles that may reach its rows, in their order (later ones paint over
        // earlier ones), so the band holds exactly what drawing every triangle would leave in it.
        std::shared_ptr<const LatData> runs =
            (opt_.fastPaths & kFastLatticeMesh) && ntri >= kTriRunsFrom ? triangleRuns(S, dev, ntri) : nullptr;
        if (!runs || runs->strips.empty()) {
            for (size_t t = 0; t < ntri; ++t) tri(t);
            return meshBuf_.data();
        }
        meshOrder_.clear();
        forStripRuns(runs->strips, Y0_, Y1_, triSpan_, [&](uint32_t t) { meshOrder_.push_back(t); });
        left.assign(size_t(H_), W_);
        leftAll = size_t(W_) * size_t(H_);
        rev = true;
        for (size_t i = meshOrder_.size(); i-- > 0 && leftAll;) tri(meshOrder_[i]);
        return meshBuf_.data();
    }

    // sh: paint the shading over the current clip (and the shading's BBox).
    void shadeFill(const DL& d, const Cmd& c, const Mat& M) {
        if (c.paint >= (*paints_).size()) return;
        const Paint& p = (*paints_)[c.paint];
        const Clip& cl0 = clips_.back();
        if (cl0.x0 >= cl0.x1 || cl0.y0 >= cl0.y1) return;
        ensureMask(int(clips_.size()) - 1);
        const Clip& cl = clips_.back();
        const ShadeSampler* sh = prepShade(p.fillShade, M);
        if (!sh || !ensureTile()) return;
        float alpha = (p.fill >> 24) / 255.f;
        int x0 = std::max(0, cl.x0), x1 = std::min(W_, cl.x1), y0 = std::max(Y0_, cl.y0), y1 = std::min(Y1_, cl.y1);
        if (validBox(d.box(c))) {
            DevBox b = xfBox(M, d.box(c));
            x0 = std::max(x0, ifloor(b.x0)); x1 = std::min(x1, iceil(b.x1));
            y0 = std::max(y0, ifloor(b.y0)); y1 = std::min(y1, iceil(b.y1));
        }
        const uint8_t* mk = cl.mask >= 0 ? pool_[size_t(cl.mask)].data() : nullptr;
        alpha = elementAlpha(alpha);
        for (int y = y0; y < y1; ++y) {
            uint32_t* row = rowAt(y);
            const uint8_t* m = mk ? mk + size_t(y - Y0_) * W_ : nullptr;
            if (sh->S->type == 1 && x1 > x0) {  // the function evaluated for the whole row
                rowCols_.resize(size_t(x1 - x0));
                sh->type1Row(x0, x1, y + 0.5f, rowCols_.data());
                for (int x = x0; x < x1; ++x) {
                    float a = alpha * (m ? m[x] / 255.f : 1.f);
                    uint32_t col = rowCols_[size_t(x - x0)];
                    if (a > kMinCov && (col >> 24)) put(row[x], col, a * float(col >> 24) * (1.f / 255.f));
                }
                continue;
            }
            if ((sh->S->type == 2 || sh->S->type == 3) && x1 > x0) {  // the row at once, by the CPU's kernel
                rowCols_.resize(size_t(x1 - x0));
                k_->gradRow(rowCols_.data(), x0, x1 - x0, y + 0.5f, sh->grad);
                for (int x = x0; x < x1; ++x) {
                    float a = alpha * (m ? m[x] / 255.f : 1.f);
                    if (a <= kMinCov) continue;
                    uint32_t col = rowCols_[size_t(x - x0)];
                    if (col >> 24) put(row[x], col, a * float(col >> 24) * (1.f / 255.f));
                }
                continue;
            }
            for (int x = x0; x < x1; ++x) {
                float a = alpha * (m ? m[x] / 255.f : 1.f);
                if (a <= kMinCov) continue;
                uint32_t col = sh->at(x + 0.5f, y + 0.5f, x, y - Y0_);
                if (col >> 24) put(row[x], col, a * float(col >> 24) * (1.f / 255.f));
            }
        }
    }

    void discard() {  // drop accumulated edges without painting
        sweepAll(false, [](int, int, int, float) {}, [](int, int, float) {});
    }

    inline void put(uint32_t& d, uint32_t c, float a) {
        if (simple_) blendOpaque(d, c, a);
        else if (grp_) groupPut(d, c, a);
        else if (mode_ == kBlendNormal) blend(d, c, a);
        else blendModeKept(d, c, a);
    }
    // blendMode with the last result kept: a shape of one colour blended over an area of one colour gives the same
    // pixel again and again.
    struct ModeMemo {
        uint32_t d = 0, c = 0, out = 0;
        float a = -1;
        int mode = -1;
    } modeMemo_;
    void blendModeKept(uint32_t& d, uint32_t c, float a) {
        ModeMemo& m = modeMemo_;
        if (d == m.d && c == m.c && a == m.a && mode_ == m.mode) {
            d = m.out;
            return;
        }
        m.d = d; m.c = c; m.a = a; m.mode = mode_;
        blendMode(d, c, a, mode_);
        m.out = d;
    }

    // Drawing inside a knockout and/or non-isolated group layer (11.4.8 / 11.6.6).
    struct GroupCtx {
        bool knockout = false;
        const uint32_t* b0 = nullptr;  // initial backdrop (non-isolated knockout), else transparent
        uint8_t* ag = nullptr;         // group alpha alone (non-isolated), same layout as the layer
        uint8_t* sh = nullptr;         // group shape (a group inside a knockout group), same layout as the layer
        float q = 1.f;                 // opacity of the element being drawn (shape = coverage / q)
    };
    LEYENDA_NOINLINE void groupPut(uint32_t& d, uint32_t c, float a) {
        const GroupCtx& g = *grp_;
        const size_t i = size_t(&d - base_);
        if (g.sh) {  // union of the elements' shapes
            const float sv = std::min(1.f, a / (g.q > 1e-4f ? g.q : 1.f));
            g.sh[i] = uint8_t(g.sh[i] + (255 - g.sh[i]) * sv + 0.5f);
        }
        if (!g.knockout) {
            if (mode_ == kBlendNormal) blend(d, c, a);
            else blendMode(d, c, a, mode_);
            if (g.ag) g.ag[i] = uint8_t(g.ag[i] + (255 - g.ag[i]) * std::min(a, 1.f) + 0.5f);
            return;
        }
        // Knockout: the element is composited with the group's initial backdrop, then replaces what is
        // there in proportion to its shape. At opacity 0 'a' is the shape alone (see elementAlpha) and the
        // result is the backdrop.
        const bool none = g.q <= 0.f;
        const float q = g.q > 1e-4f ? g.q : 1.f, f = std::min(1.f, a / q);
        uint32_t S = g.b0 ? g.b0[i] : 0u;
        if (!none) {
            if (mode_ == kBlendNormal) blend(S, c, std::min(q, 1.f));
            else blendMode(S, c, std::min(q, 1.f), mode_);
        }
        if (f >= 0.996f) d = S;
        else {
            const uint32_t fi = uint32_t(f * 256.f + 0.5f), ia = 256 - fi;
            uint32_t o = 0;
            for (int k = 0; k < 32; k += 8) o |= ((((d >> k) & 0xff) * ia + ((S >> k) & 0xff) * fi) >> 8) << k;
            d = o;
        }
        if (g.ag) g.ag[i] = uint8_t(g.ag[i] * (1.f - f) + (none ? 0.f : 255.f * q * f) + 0.5f);
    }
    // The opacity to draw an element with, also given to the group being drawn. In a knockout group an element
    // at opacity 0 still replaces what earlier members painted under its shape: it is drawn with opacity 1, so
    // that put() gets the shape, and the group is told 0.
    bool knocking() const { return grp_ && grp_->knockout; }
    float elementAlpha(float alpha) {
        if (!grp_) return alpha;
        if (grp_->knockout && alpha <= 0.f) {
            grp_->q = 0.f;
            return 1.f;
        }
        grp_->q = alpha;
        return alpha;
    }
    void updateSimple() { simple_ = mode_ == kBlendNormal && nest_ == 0 && !transparent_ && !grp_; }
    uint32_t* rowAt(int y) const { return base_ + size_t(y - baseY_) * rowStride_; }

    // ---- transparency layers --------------------------------------------------------------------
    // A layer is a transparent, premultiplied band-sized buffer. Drawing is redirected to it with a
    // fresh clip stack limited to the parent clip's rectangle; the parent's mask applies when the
    // layer is composited (so it is not applied twice).
    struct LayerState {
        uint32_t* base;
        int baseY, rowStride, mode;
        GroupCtx* grp;
        std::vector<Clip> clips;
        std::vector<MaskBuf> pool;
        int pendingFrom;
    };
    static constexpr int kListDepth = kRasterListDepth;
    // Layers: as deep as the lists nest groups. A layer is one band of pixels, allocated on first use. While a soft
    // mask is drawn, no deeper than 32: a mask whose group draws the masked content again draws it twice at each
    // such level, and its cost doubles with every level the limit allows.
    static constexpr int kMaxNest = kListDepth;
    static constexpr int kMaxMaskNest = 32;
    int maskNest_ = 0;  // soft masks being drawn
    int maxNest() const { return maskNest_ > 0 ? kMaxMaskNest : kMaxNest; }

public:
    // Forms that place each other several times multiply: 40 levels of two copies each are 2^40 copies to draw,
    // written in a few KB. The work a page asks for (the area its shapes cover, in device pixels, and a cost per
    // operation) is added up before the bands, through every copy. Past the budget (kCopyWork page areas, and
    // kCopyMul times the operations the lists hold, so that a page large without copies is never cut), a list
    // placed at the depth returned or deeper draws only the first of the form copies it places (the others are
    // left out, kDropFormDepth): the depth is the least that keeps the work within the budget, and never less than
    // kCopyDepthFloor. Nesting one copy deep is never cut, however deep. Worked out for the page, so every band and
    // thread draws the same. kListDepth + 1: no limit. 'first': per list, the index of its first copy (-1: none).
    int pageCopyDepth(const Mat& M, std::vector<int32_t>& first) const {
        const size_t n = pd_.dls.size();
        if (n < 2) return kListDepth + 1;  // no form to copy
        double held = 0;  // operations the lists hold, each drawn once
        for (const DL& d : pd_.dls) held += double(d.cmds.size());
        const double budget = kCopyWork * double(W_) * double(pageH_ > 0 ? pageH_ : W_);
        const double pageDet = std::abs(M.a * M.d - M.b * M.c);
        const auto boxArea = [](const DL& d, const Cmd& c) {
            const Box& b = d.box(c);
            return validBox(b) ? double(b[2] - b[0]) * double(b[3] - b[1]) : 0.0;
        };
        const auto det = [](const Mat& m) { return std::abs(m.a * m.d - m.b * m.c); };
        const auto cost = [&](double a, double o) { return a * pageDet + kCopyOpCost * o; };
        // Each list drawn with all its copies (as deep as kListDepth): the common answer, in one pass.
        std::vector<double> area(n, -1), ops(n, 0);
        std::function<void(uint32_t, int)> full = [&](uint32_t dl, int depth) {
            if (area[dl] >= 0) return;
            area[dl] = 0;  // a form inside itself adds nothing more
            double a = 0, o = 0;
            const DL& d = pd_.dls[dl];
            for (const Cmd& c : d.cmds) {
                if (pd_.hidden(c, opt_.ocgHidden)) continue;
                o += 1;
                if (c.op != Op::Instance) {
                    a += boxArea(d, c);
                } else if (c.b < n && c.a < d.mats.size() && depth < kListDepth) {
                    full(c.b, depth + 1);
                    a += area[c.b] * det(d.mats[c.a]);
                    o += ops[c.b];
                }
            }
            area[dl] = a, ops[dl] = o;
        };
        full(0, 0);
        const double opsAllowed = kCopyMul * held;
        const auto within = [&](double a, double o) { return o <= opsAllowed || cost(a, o) <= budget; };
        if (within(area[0], ops[0])) return kListDepth + 1;
        // Over the budget: the same when only the first copy of each list is drawn from L levels below it on,
        // L = 0 .. kListDepth + 1.
        first.assign(n, -1);
        for (size_t i = 0; i < n; ++i) {
            const DL& d = pd_.dls[i];
            for (size_t k = 0; k < d.cmds.size(); ++k)
                if (d.cmds[k].op == Op::Instance && !pd_.hidden(d.cmds[k], opt_.ocgHidden)) {
                    first[i] = int32_t(k);
                    break;
                }
        }
        constexpr size_t kL = kListDepth + 2;
        using Levels = std::vector<double>;
        std::vector<Levels> la(n), lo(n);
        const Levels none(kL, 0.0);
        std::function<const Levels*(uint32_t, int, bool)> byLevel = [&](uint32_t dl, int depth,
                                                                         bool wantOps) -> const Levels* {
            if (depth > kListDepth) return &none;  // drawn no deeper
            if (!la[dl].empty()) return wantOps ? &lo[dl] : &la[dl];
            la[dl].assign(kL, 0.0), lo[dl].assign(kL, 0.0);  // a form inside itself adds nothing more
            Levels a(kL, 0.0), o(kL, 0.0);
            const DL& d = pd_.dls[dl];
            for (size_t k = 0; k < d.cmds.size(); ++k) {
                const Cmd& c = d.cmds[k];
                if (pd_.hidden(c, opt_.ocgHidden)) continue;
                for (double& v : o) v += 1;
                if (c.op != Op::Instance) {
                    const double ba = boxArea(d, c);
                    for (double& v : a) v += ba;
                } else if (c.b < n && c.a < d.mats.size()) {
                    const Levels& ca = *byLevel(c.b, depth + 1, false);
                    const Levels& co = *byLevel(c.b, depth + 1, true);
                    const double m = det(d.mats[c.a]);
                    const bool only = int32_t(k) == first[dl];  // drawn at L = 0 too
                    for (size_t L = only ? 0 : 1; L < kL; ++L) a[L] += ca[L ? L - 1 : 0] * m, o[L] += co[L ? L - 1 : 0];
                }
            }
            la[dl] = std::move(a), lo[dl] = std::move(o);
            return wantOps ? &lo[dl] : &la[dl];
        };
        byLevel(0, 0, false);
        // Lists at depth >= D draw their first copy only: the budget L below the top is D = L.
        int L = kListDepth + 1;
        while (L > kCopyDepthFloor && !within(la[0][size_t(L)], lo[0][size_t(L)])) --L;
        return L;
    }
    static constexpr double kCopyWork = 256;      // page areas of work a page may ask for through form copies
    static constexpr double kCopyOpCost = 256;    // an operation drawn, in device pixels covered
    static constexpr int kCopyDepthFloor = 8;     // every copy is drawn this deep
    static constexpr double kCopyMul = 64;        // times the operations the lists hold, always drawn
    int copyDepth_ = kListDepth + 1;
    const std::vector<int32_t>* firstCopy_ = nullptr;  // pageCopyDepth's 'first', with copyDepth_
private:

    // Only the rectangle [x0, x1) x [y0, y1) is cleared, drawn and read.
    uint32_t* beginLayer(int x0, int y0, int x1, int y1) {
        int lv = nest_++;
        if (layerBufs_.size() <= size_t(lv)) { layerBufs_.resize(size_t(lv) + 1); poolCache_.resize(size_t(lv) + 1); }
        std::vector<uint32_t>& buf = layerBufs_[size_t(lv)];
        if (buf.size() < size_t(W_) * maxH_) buf.assign(size_t(W_) * maxH_, 0);
        else
            for (int y = std::max(Y0_, y0); y < std::min(Y1_, y1); ++y)
                memset(buf.data() + size_t(y - Y0_) * W_ + std::max(0, x0), 0, size_t(std::max(0, std::min(W_, x1) - std::max(0, x0))) * 4);
        float pb[4];
        std::copy(clips_.back().pb, clips_.back().pb + 4, pb);
        layerStack_.push_back(LayerState{base_, baseY_, rowStride_, mode_, grp_, std::move(clips_), std::move(pool_), pendingFrom_});
        grp_ = nullptr;
        base_ = buf.data(); baseY_ = Y0_; rowStride_ = W_;
        updateSimple();
        clips_.clear();
        clips_.push_back(Clip{std::max(0, x0), std::max(Y0_, y0), std::min(W_, x1), std::min(Y1_, y1)});
        std::copy(pb, pb + 4, clips_.back().pb);
        pendingFrom_ = 1;
        pool_ = std::move(poolCache_[size_t(lv)]);
        return buf.data();
    }

    void endLayer() {
        LayerState& s = layerStack_.back();
        int lv = --nest_;
        poolCache_[size_t(lv)] = std::move(pool_);
        base_ = s.base; baseY_ = s.baseY; rowStride_ = s.rowStride; mode_ = s.mode;
        grp_ = s.grp;
        updateSimple();
        clips_ = std::move(s.clips);
        pendingFrom_ = s.pendingFrom;
        pool_ = std::move(s.pool);
        layerStack_.pop_back();
    }

    // Does a DL (or a form it instantiates) paint with a blend mode other than Normal? Such content
    // depends on the group's backdrop, so isolated / non-isolated groups really differ.
    bool blendInside(uint32_t dl, int depth = 0) {
        if (blendIn_.size() != pd_.dls.size()) blendIn_.assign(pd_.dls.size(), -1);
        if (dl >= blendIn_.size()) return false;
        if (blendIn_[dl] >= 0) return blendIn_[dl] != 0;
        blendIn_[dl] = 0;  // cycles and depth: assume Normal
        bool r = false;
        if (depth < 16)
            for (const Cmd& c : pd_.dls[dl].cmds) {
                if ((c.op == Op::Path || c.op == Op::Glyphs || c.op == Op::Image || c.op == Op::Shading) && c.paint < (*paints_).size() &&
                    (*paints_)[c.paint].blend != kBlendNormal) { r = true; break; }
                if (c.op == Op::Instance) {
                    if ((c.flags & kGroup) && c.paint > 0 && c.paint <= (*groups_).size() && (*groups_)[c.paint - 1].blend != kBlendNormal) { r = true; break; }
                    if (blendInside(c.b, depth + 1)) { r = true; break; }
                }
            }
        blendIn_[dl] = r ? 1 : 0;
        return r;
    }

    // Transparency group: draw into a layer, then composite it with the group's alpha and blend mode
    // through the current clip. Non-isolated groups whose content depends on the backdrop (blend modes,
    // knockout) start from a copy of it and track their own alpha, which is removed at the end (11.4.8).
    // 'fb': device box of the group's content; the layer covers its intersection with the clip.
    void groupLayer(const DL& sub, uint32_t subIndex, const Mat& M2, float sc2, int depth, const GroupInfo& gi, const DevBox& fb) {
        const Clip& cl0 = clips_.back();
        if (cl0.x0 >= cl0.x1 || cl0.y0 >= cl0.y1) return;
        ensureMask(int(clips_.size()) - 1);
        const Clip cl = clips_.back();
        int x0 = std::max(0, cl.x0), x1 = std::min(W_, cl.x1), y0 = std::max(Y0_, cl.y0), y1 = std::min(Y1_, cl.y1);
        if (std::isfinite(fb.x0) && std::isfinite(fb.x1) && std::isfinite(fb.y0) && std::isfinite(fb.y1)) {
            x0 = std::max(x0, int(std::clamp(std::floor(fb.x0) - 2.f, -1.f, float(W_))));
            x1 = std::min(x1, int(std::clamp(std::ceil(fb.x1) + 2.f, -1.f, float(W_))));
            y0 = std::max(y0, int(std::clamp(std::floor(fb.y0) - 2.f, float(Y0_) - 1.f, float(Y1_))));
            y1 = std::min(y1, int(std::clamp(std::ceil(fb.y1) + 2.f, float(Y0_) - 1.f, float(Y1_))));
        }
        if (x0 >= x1 || y0 >= y1) return;
        const bool backdrop = !gi.isolated && (gi.knockout || blendInside(subIndex));
        const int lv = nest_;
        std::vector<uint32_t> parentRows;
        // Inside a knockout group, this group's backdrop is that group's initial backdrop (11.4.6).
        const uint32_t* kb0 = backdrop && knocking() ? grp_->b0 : nullptr;
        // ... and its shape is kept apart from its opacity: the shape says how much of earlier members it replaces.
        const bool shaped = knocking() && gi.alpha > 0.f;
        uint32_t* L = beginLayer(x0, y0, x1, y1);
        GroupCtx g;
        if (backdrop || gi.knockout || shaped) {
            if (agBufs_.size() <= size_t(lv)) {
                agBufs_.resize(size_t(lv) + 1);
                b0Bufs_.resize(size_t(lv) + 1);
                shBufs_.resize(size_t(lv) + 1);
            }
            if (shaped) {
                std::vector<uint8_t>& sh = shBufs_[size_t(lv)];
                if (sh.size() < size_t(W_) * maxH_) sh.assign(size_t(W_) * maxH_, 0);
                else
                    for (int y = y0; y < y1; ++y) memset(sh.data() + size_t(y - Y0_) * W_ + x0, 0, size_t(x1 - x0));
                g.sh = sh.data();
            }
            if (backdrop) {
                const LayerState& ps = layerStack_.back();
                for (int y = y0; y < y1; ++y)
                    memcpy(L + size_t(y - Y0_) * W_ + x0,
                           kb0 ? kb0 + size_t(y - Y0_) * W_ + x0 : ps.base + size_t(y - ps.baseY) * ps.rowStride + x0,
                           size_t(x1 - x0) * 4);
                std::vector<uint8_t>& ag = agBufs_[size_t(lv)];
                if (ag.size() < size_t(W_) * maxH_) ag.assign(size_t(W_) * maxH_, 0);
                else
                    for (int y = y0; y < y1; ++y) memset(ag.data() + size_t(y - Y0_) * W_ + x0, 0, size_t(x1 - x0));
                g.ag = ag.data();
                if (gi.knockout) {
                    std::vector<uint32_t>& b0 = b0Bufs_[size_t(lv)];
                    if (b0.size() < size_t(W_) * maxH_) b0.resize(size_t(W_) * maxH_);
                    for (int y = y0; y < y1; ++y)
                        memcpy(b0.data() + size_t(y - Y0_) * W_ + x0, L + size_t(y - Y0_) * W_ + x0, size_t(x1 - x0) * 4);
                    g.b0 = b0.data();
                }
            }
            g.knockout = gi.knockout;
            grp_ = &g;
            updateSimple();
        }
        drawList(sub, M2, sc2, depth + 1);
        endLayer();
        const uint8_t* mk = cl.mask >= 0 ? pool_[size_t(cl.mask)].data() : nullptr;
        // Composite through put() with the group's blend mode, so that an enclosing knockout or
        // non-isolated group sees this group as one element.
        const int savedMode = mode_;
        mode_ = gi.blend;
        updateSimple();
        const float galpha = elementAlpha(gi.alpha);
        // In a knockout group this group is one element: it composites with the knockout group's initial backdrop
        // (11.4.6) at its opacity, and replaces what earlier members drew in proportion to its shape.
        const bool knock = shaped && grp_->q > 0.f;
        // Source-over at alpha 1 stores the colour itself: an opaque group pixel drawn at full opacity is copied.
        const bool over = simple_ || (!grp_ && mode_ == kBlendNormal);
        const uint8_t* const un = unpremultiplyTable();
        for (int y = y0; y < y1; ++y) {
            const uint32_t* src = L + size_t(y - Y0_) * W_;
            const uint8_t* agr = backdrop ? g.ag + size_t(y - Y0_) * W_ : nullptr;
            uint32_t* dst = rowAt(y);
            const uint8_t* mrow = mk ? mk + size_t(y - Y0_) * W_ : nullptr;
            for (int x = x0; x < x1; ++x) {
                uint32_t s = src[x];
                uint32_t sa = s >> 24;
                if (sa == 0) continue;
                uint32_t c = 0;
                float a;
                if (agr) {
                    // Remove the backdrop: C = Cn + (Cn - C0) * (a0 / ag - a0), non-premultiplied.
                    uint32_t gA = agr[x];
                    if (gA == 0) continue;
                    const uint32_t b = kb0 ? kb0[size_t(y - Y0_) * W_ + x] : dst[x], ba = b >> 24;
                    const float a0 = ba / 255.f, ag = gA / 255.f, k = a0 / ag - a0;
                    for (int ch = 0; ch < 24; ch += 8) {
                        float cn = float((s >> ch) & 0xff) / float(sa);
                        float c0 = ba ? float((b >> ch) & 0xff) / float(ba) : 0.f;
                        float v = std::clamp(cn + (cn - c0) * k, 0.f, 1.f);
                        c |= uint32_t(v * 255.f + 0.5f) << ch;
                    }
                    a = ag * galpha;
                } else {
                    a = sa / 255.f * galpha;
                    const uint8_t* const u = un + size_t(sa) * 256;
                    c = uint32_t(u[s & 0xff]) | uint32_t(u[(s >> 8) & 0xff]) << 8 | uint32_t(u[(s >> 16) & 0xff]) << 16;
                }
                if (knock) {
                    const float shp = g.sh[size_t(y - Y0_) * W_ + x] / 255.f;
                    if (shp <= 0.f || a <= kMinCov) continue;
                    grp_->q = std::min(1.f, a / shp);
                }
                if (mrow) a *= mrow[x] / 255.f;
                if (a <= kMinCov) continue;
                if (over && sa == 255 && !agr && a >= 0.996f) {
                    dst[x] = s;
                    continue;
                }
                put(dst[x], c, a);
            }
        }
        if (knock) grp_->q = galpha;
        mode_ = savedMode;
        updateSimple();
    }

    // ---- point-sampled groups -------------------------------------------------------------------
    // A group composited with a blend mode that is not linear in the source colour has to be blended sample
    // by sample: the blend of a pixel's mean colour is not the mean of the blends, and for detail finer than
    // a pixel the two differ (for Difference the first is always darker). When such a group's content has
    // detail finer than a pixel and a shape this code knows (forms holding only forms and soft masks, and
    // forms holding only paint, with rectangle clips), it is evaluated at kPointK x kPointK points per pixel,
    // every group in it blended point by point, and each pixel is the mean of its points composited one by one.
    // Paint is looked up in textures of each painting command of a form (drawn by coverage, a point standing for
    // a pixel; where two commands share a partial texel, by the 8 x 8 samples each covers in it, see PointOp::mk);
    // the groups inside in textures of their own content evaluated at each texel's centre, shared by
    // every copy at that scale and by every band of the page. Nothing is averaged before the pixel's mean.
    // Over the memory budget, or for content of another shape, the group is drawn as before.
    // 12 x 12: against 8 x 8 it halves what the lattice still misses on strips finer than a pixel, for about twice the
    // work; 16 x 16 gains little more for twice that again. A multiple of 4: the fast path composites four at once.
    static constexpr int kPointK = 12;
    static constexpr int kPointTile = 8;  // px per side of the blocks a group is evaluated in
    static constexpr int kPointTexMin = 256, kPointTexMax = 2048, kPointMaskSide = 512;
    static constexpr size_t kPointTexBytes = size_t(128) << 20;
    std::unique_ptr<PtShare> ptOwn_;
    PtShare& ptShare() {
        Band& o = cacheOwner();
        if (!o.ptShare_) {
            o.ptOwn_ = std::make_unique<PtShare>();
            o.ptShare_ = o.ptOwn_.get();
        }
        return *o.ptShare_;
    }
    size_t ptBytes() const { return opt_.pointBytes ? opt_.pointBytes : kPointTexBytes; }
    bool ptBudget(size_t bytes) {
        std::atomic<size_t>& b = ptShare().bytes;
        if (b.fetch_add(bytes) + bytes <= ptBytes()) return true;
        b.fetch_sub(bytes);
        return false;
    }
    // The texture side of leaf form 'dl' drawn at 'devScale' px per unit (with its content box), and what its
    // textures and the sample masks of its flat commands take; false: it draws nothing.
    bool leafSize(uint32_t dl, double devScale, int& want, float* box, size_t& texBytes, size_t& maskBytes) {
        if (!contentBox(dl, box)) return false;
        const double side = std::max(box[2] - box[0], box[3] - box[1]);
        want = kPointTexMin;
        while (want < kPointTexMax && want < side * devScale * kPointK) want *= 2;
        size_t nops = 0, flat = 0;
        for (const Cmd& c : pd_.dls[dl].cmds)
            if (c.op != Op::ClipPush && c.op != Op::ClipPop && !pd_.hidden(c, opt_.ocgHidden)) {
                ++nops;
                float a = 0;
                if (flatPaint(c, a)) ++flat;
            }
        texBytes = size_t(want) * want * 4 * nops;
        maskBytes = size_t(want) * want * 8 * flat;
        return true;
    }
    std::vector<int8_t> ptKind_;  // per DL: -1 not known yet, 0 not evaluable, 1 paint only, 2 forms only
    bool ptFail_ = false;
    std::vector<std::vector<float>> ptBuf_;  // per level: premultiplied RGBA of each point of a block
    struct PtMaskUse {
        const PointMask* m;  // null: a rectangle clip
        Mat toTex;           // device -> mask texel, or -> the clip's form
        float box[4];        // the clip rectangle, in its form
    };
    std::vector<PtMaskUse> ptMasks_;
    int ptX0_ = 0, ptY0_ = 0, ptW_ = 0, ptH_ = 0;  // the block, in points
    int ptK_ = kPointK;                            // points per unit of the space drawn to (device px or texel)
    // Group textures: looked up at the nearest texel, never averaged. Key: DL and 4 x log2 of the texels per unit.
    static constexpr int kPtBlock = PtTex::kBlock;
    static constexpr int kPtTexSide = 16384;
    static constexpr double kPtDirectSide = 2048;  // texels: larger copies are evaluated at their points
    // Texels per side of a group texture at least: every copy of a form at one scale reads the same texels, so
    // their lattice's error is the same in all of them and does not average out. 512 x 512 points keep it below
    // the rest of the gap however small the copies are; more still lowers it a little, but every level of groups
    // inside groups pays for the texels whether or not its copies need them.
    static constexpr double kPtMinSide = 512;

    static Mat invertMat(const Mat& m) {
        const double det = m.a * m.d - m.b * m.c;
        if (det == 0 || !std::isfinite(det)) return Mat{0, 0, 0, 0, -1e30, -1e30};
        const double id = 1 / det;
        return Mat{m.d * id, -m.b * id, -m.c * id, m.a * id, (m.c * m.f - m.d * m.e) * id, (m.b * m.e - m.a * m.f) * id};
    }

    // Composites straight colour cs at alpha a onto premultiplied d with blend mode MODE (as blendMode).
    template <int MODE>
    static void compositeT(float* d, const float* cs, float a) {
        if (a <= 0) return;
        a = std::min(a, 1.f);
        const float da = d[3];
        float r[3];
        if constexpr (MODE == kBlendNormal) {
            for (int i = 0; i < 3; ++i) r[i] = cs[i];
        } else {
            float cb[3];
            const float ida = da > 0 ? 1.f / da : 0.f;
            for (int i = 0; i < 3; ++i) cb[i] = std::min(1.f, d[i] * ida);
            if constexpr (MODE < kBlendHue) {
                for (int i = 0; i < 3; ++i) r[i] = blendSep(MODE, cb[i], cs[i]);
            } else if constexpr (MODE == kBlendHue) {
                std::copy(cs, cs + 3, r); setSat(r, satOf(cb)); setLum(r, lumOf(cb));
            } else if constexpr (MODE == kBlendSaturation) {
                std::copy(cb, cb + 3, r); setSat(r, satOf(cs)); setLum(r, lumOf(cb));
            } else if constexpr (MODE == kBlendColor) {
                std::copy(cs, cs + 3, r); setLum(r, lumOf(cb));
            } else {
                std::copy(cb, cb + 3, r); setLum(r, lumOf(cs));
            }
        }
        const float ia = 1 - a, k0 = (1 - da) * a, k1 = da * a;
        for (int i = 0; i < 3; ++i) d[i] = d[i] * ia + cs[i] * k0 + r[i] * k1;
        d[3] = da * ia + a;
    }
    using CompF = void (*)(float*, const float*, float);
    static CompF compositeFn(int mode) {
        static constexpr CompF t[16] = {
            &compositeT<0>, &compositeT<1>, &compositeT<2>, &compositeT<3>, &compositeT<4>, &compositeT<5>,
            &compositeT<6>, &compositeT<7>, &compositeT<8>, &compositeT<9>, &compositeT<10>, &compositeT<11>,
            &compositeT<12>, &compositeT<13>, &compositeT<14>, &compositeT<15>};
        return t[mode & 15];
    }
    static void compositeF(float* d, const float* cs, float a, int mode) { compositeFn(mode)(d, cs, a); }

    const GroupInfo* groupOf(const Cmd& c) const {
        return (c.flags & kGroup) && c.paint > 0 && c.paint <= (*groups_).size() ? &(*groups_)[c.paint - 1] : nullptr;
    }

    int pointKind(uint32_t dl, int depth = 0) {
        std::vector<int8_t>& memo = cacheOwner().ptKind_;  // one per thread: tiles reuse it
        if (memo.size() != pd_.dls.size()) memo.assign(pd_.dls.size(), -1);
        if (dl >= memo.size()) return 0;
        if (memo[dl] >= 0) return memo[dl];
        memo[dl] = 0;  // cycles
        if (depth > kListDepth) return 0;
        bool paint = false, forms = false, ok = true;
        for (const Cmd& c : pd_.dls[dl].cmds) {
            switch (c.op) {
                case Op::Path: case Op::Shading: case Op::Image: case Op::Glyphs: paint = true; break;
                case Op::ClipPush:
                    if (c.flags & kSoftMask) {
                        forms = true;
                        ok = c.paint < pd_.softMasks.size() && pointKind(pd_.softMasks[c.paint].dl, depth + 1) == 1;
                    } else if (!rectPath(pd_.dls[dl], c, nullptr)) paint = true;  // other clips only in forms that paint
                    break;
                case Op::ClipPop: break;
                case Op::Instance: {
                    forms = true;
                    const GroupInfo* gi = groupOf(c);
                    if (gi && (gi->knockout || (!gi->isolated && blendInside(c.b)))) ok = false;
                    else ok = c.b < pd_.dls.size() && pointKind(c.b, depth + 1) != 0;
                    break;
                }
            }
            if (!ok) break;
        }
        const int k = !ok || (paint && forms) ? 0 : forms ? 2 : 1;
        memo[dl] = int8_t(k);
        return k;
    }

    // Is clip c a rectangle with sides along its form's axes (its corners in 'box')?
    bool rectPath(const DL& d, const Cmd& c, float* box) {
        const PathData pd = pathOf(d, c, Mat{}, -1);
        if (pd.nv < 4 || pd.nv > 6 || Verb(pd.verbs[0]) != Verb::Move) return false;
        float x0 = pd.pts[0], y0 = pd.pts[1], x1 = x0, y1 = y0;
        const float* p = pd.pts + 2;
        int lines = 0;
        float px = x0, py = y0;
        for (uint32_t i = 1; i < pd.nv; ++i) {
            const Verb v = Verb(pd.verbs[i]);
            if (v == Verb::Close) { if (i + 1 != pd.nv) return false; continue; }
            if (v != Verb::Line) return false;
            if (p[0] != px && p[1] != py) return false;  // not along an axis
            px = p[0]; py = p[1]; p += 2; ++lines;
            x0 = std::min(x0, px); x1 = std::max(x1, px); y0 = std::min(y0, py); y1 = std::max(y1, py);
        }
        if (lines < 3 || lines > 4 || !(x1 > x0 && y1 > y0)) return false;
        if (box) { box[0] = x0; box[1] = y0; box[2] = x1; box[3] = y1; }
        return true;
    }

    // Does DL 'dl' drawn at M hold detail finer than a pixel: a form drawn smaller than one, or a line thinner
    // than one (looked for in at most 'budget' commands)?
    bool finerThanPixel(uint32_t dl, const Mat& M, int depth, int& budget) {
        const DL& d = pd_.dls[dl];
        for (const Cmd& c : d.cmds) {
            if (--budget < 0) return false;
            if (c.op == Op::Path && (c.flags & kStroke) && c.paint < (*paints_).size() &&
                (*paints_)[c.paint].width * M.scale() < 1.0)
                return true;
            if (c.op != Op::Instance || c.b >= pd_.dls.size()) continue;
            if (validBox(d.box(c))) {
                const DevBox b = xfBox(M, d.box(c));
                if (std::max(b.x1 - b.x0, b.y1 - b.y0) < 1.f) return true;
            }
            if (depth < 16 && finerThanPixel(c.b, d.mats[c.a].mul(M), depth + 1, budget)) return true;
        }
        return false;
    }

    // A texture is drawn in bands of kDecideRows rows, whatever the page's: the same texels for every band height.
    std::unique_ptr<Band> textureBand(int N, uint32_t* px, double texPerPx) {
        RasterOptions o = opt_;
        o.bandH = kDecideRows;
        auto tb = std::make_unique<Band>(pd_, N, N, px, o);
        tb->transparent_ = true;
        tb->tileDepth_ = tileDepth_ + 1;
        tb->root_ = &cacheOwner();
        tb->stackTop_ = stackTop_;
        tb->stackBudget_ = stackBudget_;
        tb->vpx_ = float(texPerPx);
        tb->thinFull_ = false;
        tb->pointTex_ = true;
        tb->opt_.thinDensity = false;  // and never the balanced mode's fading: a point stands for a pixel
        tb->thinDen_ = nullptr;
        tb->avgMode_ = avgMode_;
        tb->pageH_ = N;
        tb->updateSimple();
        return tb;
    }

    // The textures of a form that paints, at least kPointK texels per device pixel at scale 'devScale'
    // (null: over the budget; past it, the page's plan may make it at a lower resolution).
    const PointLeaf* pointLeaf(uint32_t dl, double devScale) {
        float box[4];
        int want = 0;
        size_t texBytes = 0, maskBytes = 0;
        if (!leafSize(dl, devScale, want, box, texBytes, maskBytes)) return &emptyLeaf_;
        const double bw = box[2] - box[0], bh = box[3] - box[1], side = std::max(bw, bh);
        PtShare& sh = ptShare();
        if (sh.over) {
            const auto it = sh.leafWant.find(std::make_pair(dl, want));
            if (it != sh.leafWant.end() && it->second != want) {  // made smaller, to fit
                const size_t n = size_t(it->second), was = size_t(want) * want;
                texBytes = texBytes / was * n * n;
                maskBytes = maskBytes / was * n * n;
                want = it->second;
            }
        }
        PointLeaf* Lp;
        {
            std::lock_guard<std::mutex> lk(sh.mu);
            Lp = &sh.leaf.try_emplace(std::make_pair(dl, want)).first->second;
        }
        PointLeaf& L = *Lp;
        std::call_once(L.once, [&] {
            const DL& d = pd_.dls[dl];
            const int N = want;
            // Over the budget, the page's plan made it fit (its masks counted in).
            const bool planned = sh.over;
            if (planned) sh.bytes.fetch_add(texBytes + maskBytes);
            else if (!ptBudget(texBytes)) return;
            std::copy(box, box + 4, L.box);
            L.n = N;
            L.k = N / side;
            L.ox = (N - bw * L.k) / 2;
            L.oy = (N - bh * L.k) / 2;
            for (const Cmd& c : d.cmds)
                if (c.op != Op::ClipPush && c.op != Op::ClipPop && !pd_.hidden(c, opt_.ocgHidden)) {
                    L.ops.push_back(PointOp{c.paint < (*paints_).size() ? (*paints_)[c.paint].blend : 0, std::vector<uint32_t>(size_t(N) * N, 0), {}, 1.f});
                    float a = 0;
                    if (flatPaint(c, a) && (planned || ptBudget(size_t(N) * N * 8))) {
                        L.ops.back().mk.assign(size_t(N) * N, 0);
                        L.ops.back().alpha = a;
                    }
                }
            L.ok = true;
            if (L.ops.empty()) return;
            const Mat T{L.k, 0, 0, L.k, -L.box[0] * L.k + L.ox, -L.box[1] * L.k + L.oy};
            // a point stands for a pixel there: lines thinner than the points' spacing keep their true coverage
            const auto scaled = sh.leafScale.find(std::make_pair(dl, want));
            const double ds = scaled != sh.leafScale.end() ? scaled->second : devScale;
            const float sc = float(T.scale());
            std::vector<std::pair<int, int>> rows;  // the same blocks of rows whatever the page's bands
            for (int y0 = 0, y1; y0 < N; y0 = y1) rows.emplace_back(y0, y1 = bandEnd(y0, kDecideRows, N));
            // Every block of rows is drawn by a texture band of its own that is its own root (its caches its own,
            // the page's plan of tiles shared), so a block's texels depend on that block alone, and the blocks can
            // be drawn on several threads, the others waiting for this texture meanwhile.
            PtShare* const share = &sh;
            const InstancePlan* const plan = cacheOwner().instPlan_;
            const double texPerPx = L.k / std::max(1e-9, ds * kPointK);
            std::atomic<size_t> next{0};
            auto worker = [&] {
                for (size_t r; (r = next.fetch_add(1)) < rows.size();) {
                    auto tb = textureBand(N, L.ops[0].px.data(), texPerPx);
                    tb->root_ = nullptr;
                    tb->ptShare_ = share;
                    tb->instPlan_ = plan;
                    tb->stackTop_ = stackHere();
                    tb->normalOnly_ = true;
                    tb->maskSink_ = true;
                    tb->begin(rows[r].first, rows[r].second);
                    size_t oi = 0;
                    for (const Cmd& c : d.cmds) {
                        if (c.op != Op::ClipPush && c.op != Op::ClipPop) {
                            if (pd_.hidden(c, opt_.ocgHidden)) continue;
                            PointOp& op = L.ops[oi++];
                            tb->base_ = op.px.data();
                            tb->maskOut_ = op.mk.empty() ? nullptr : op.mk.data();
                            tb->baseY_ = 0;
                            tb->rowStride_ = N;
                        }
                        tb->cmd(d, c, T, sc, 1, true);
                    }
                    tb->flushTiny();
                }
            };
            // The page's threads, within the call's limit, which the helpers keep for what they start themselves.
            const int helpers = std::min(ThreadLimit::cap(std::max(1, opt_.threads)), int(rows.size())) - 1;
            std::vector<std::exception_ptr> err(size_t(helpers) + 1);  // thrown again here, once all have finished
            std::vector<std::thread> pool;
            for (int i = 0; i < helpers; ++i)
                pool.emplace_back([&, i, limit = ThreadLimit::current()] {
                    const ThreadLimit keep(limit);
                    try { worker(); } catch (...) { err[size_t(i) + 1] = std::current_exception(); next = rows.size(); }
                });
            try { worker(); } catch (...) { err[0] = std::current_exception(); next = rows.size(); }
            for (std::thread& t : pool) t.join();
            for (const std::exception_ptr& e : err)
                if (e) std::rethrow_exception(e);
            // A texel partial in one command alone blends by its coverage exactly as its points would, inside
            // and outside it; only where two meet (abutting strips) is the mean of their colours not what any
            // point sees. Elsewhere its samples are dropped: they would only add the noise of 8 x 8 points.
            std::vector<uint8_t> shared(size_t(N) * N, 0);
            for (const PointOp& op : L.ops)
                if (!op.mk.empty())
                    for (size_t i = 0; i < shared.size(); ++i)
                        if (op.mk[i] && shared[i] < 2) ++shared[i];
            for (PointOp& op : L.ops) {
                if (op.mk.empty()) continue;
                bool any = false;
                for (size_t i = 0; i < shared.size(); ++i) {
                    if (shared[i] < 2) op.mk[i] = 0;
                    any = any || op.mk[i];
                }
                if (!any) {  // none kept: its memory back to the budget
                    std::vector<uint64_t>().swap(op.mk);
                    ptShare().bytes.fetch_sub(size_t(N) * N * 8);
                }
            }
        });
        return L.ok ? &L : nullptr;
    }
    PointLeaf emptyLeaf_;  // n 0: nothing to draw

    // A path or text painted at one opacity 'a' (what a leaf texture keeps the samples of): no pattern, no
    // dashes, fill and stroke alike, and a shading only when opaque.
    bool flatPaint(const Cmd& c, float& a) const {
        if ((c.op != Op::Path && c.op != Op::Glyphs) || c.paint >= (*paints_).size() || (c.flags & kPatternFill))
            return false;
        const Paint& p = (*paints_)[c.paint];
        const bool f = (c.flags & kFill) != 0, s = (c.flags & kStroke) != 0;
        if (!f && !s) return false;
        const uint32_t fa = p.fill >> 24, sa = p.stroke >> 24;
        if ((f && s && fa != sa) || (s && p.dash) || (f && p.fillShade && fa != 255) || (s && p.strokeShade && sa != 255))
            return false;
        a = float(f ? fa : sa) / 255.f;
        return a > 0;
    }

    // A soft mask as a texture of its values, in the coordinates of the form that sets it.
    const PointMask* pointMask(uint32_t sm) {
        PtShare& sh = ptShare();
        PointMask* Pp;
        {
            std::lock_guard<std::mutex> lk(sh.mu);
            Pp = &sh.mask.try_emplace(sm).first->second;
        }
        PointMask& P = *Pp;
        std::call_once(P.once, [&] {
            const SoftMask& S = pd_.softMasks[sm];
            auto lum = [](uint32_t px) { return ((px & 0xff) * 77u + ((px >> 8) & 0xff) * 151u + ((px >> 16) & 0xff) * 28u + 128u) >> 8; };
            const uint8_t* tr = S.transfer.size() == 256 ? S.transfer.data() : nullptr;
            P.outside = uint8_t(S.luminosity ? lum(S.backdrop | 0xff000000u) : 0);
            if (tr) P.outside = tr[P.outside];
            if (!contentBox(S.dl, P.box)) { P.n = -1; return; }  // nothing drawn: the backdrop's value everywhere
            const int N = kPointMaskSide;
            const double bw = P.box[2] - P.box[0], bh = P.box[3] - P.box[1], side = std::max(bw, bh);
            P.k = N / side;
            P.ox = (N - bw * P.k) / 2;
            P.oy = (N - bh * P.k) / 2;
            std::vector<uint32_t> px(size_t(N) * N, S.luminosity ? (S.backdrop | 0xff000000u) : 0u);
            const Mat T{P.k, 0, 0, P.k, -P.box[0] * P.k + P.ox, -P.box[1] * P.k + P.oy};
            auto tb = textureBand(N, px.data(), 1.0);
            tb->paints_ = tb->glyphPaints_ = &pd_.paints;
            tb->shadings_ = &pd_.shadings;
            tb->groups_ = &pd_.groups;
            const DL& d = pd_.dls[S.dl];
            const float sc = float(T.scale());
            for (int y0 = 0, y1; y0 < N; y0 = y1) {
                y1 = bandEnd(y0, kDecideRows, N);  // the same rows whatever the page's bands
                tb->begin(y0, y1);
                for (const Cmd& c : d.cmds) tb->cmd(d, c, T, sc, 1, true);
                tb->flushTiny();
            }
            P.v.resize(px.size());
            for (size_t i = 0; i < px.size(); ++i) {
                uint32_t v = S.luminosity ? lum(px[i]) : px[i] >> 24;
                P.v[i] = tr ? tr[v] : uint8_t(v);
            }
            P.n = N;
        });
        return &P;
    }

    float* ptAt(int lv, int x, int y) { return ptBuf_[size_t(lv)].data() + (size_t(y - ptY0_) * ptW_ + (x - ptX0_)) * 4; }

    // The product of the soft masks in force at point (x, y).
    float ptMask(int x, int y) const {
        float m = 1;
        const float px = (x + 0.5f) / ptK_, py = (y + 0.5f) / ptK_;
        for (const PtMaskUse& u : ptMasks_) {
            if (!u.m) {
                const Pt t = xf(u.toTex, px, py);
                if (!(t.x >= u.box[0] && t.x < u.box[2] && t.y >= u.box[1] && t.y < u.box[3])) return 0;
                continue;
            }
            const PointMask& P = *u.m;
            uint8_t v = P.outside;
            if (P.n > 0) {
                const Pt t = xf(u.toTex, px, py);
                const int ix = int(std::floor(t.x)), iy = int(std::floor(t.y));
                if (ix >= 0 && iy >= 0 && ix < P.n && iy < P.n) v = P.v[size_t(iy) * P.n + ix];
            }
            m *= v / 255.f;
        }
        return m;
    }

    // Draws DL 'dl' at M onto level lv of the block over points [x0, x1) x [y0, y1).
    void pointDraw(uint32_t dl, const Mat& M, int lv, int x0, int y0, int x1, int y1, int depth) {
        const DL& d = pd_.dls[dl];
        if (pointKind(dl) == 1) {
            const PointLeaf* L = pointLeaf(dl, M.scale() * ptK_ / kPointK);
            if (!L) { ptFail_ = true; return; }
            if (L->n <= 0) return;
            const Mat Q = invertMat(M).mul(Mat{L->k, 0, 0, L->k, -L->box[0] * L->k + L->ox, -L->box[1] * L->k + L->oy});
            const float dx = float(Q.a / ptK_), dy = float(Q.b / ptK_);
            const int N = L->n;
            for (const PointOp& op : L->ops) {
                const CompF comp = compositeFn(op.mode);
                // Fast path kFastPointTexel: the colour of a texel, worked out once for the points that fall in it
                // in turn (the same numbers as working it out at each).
                const bool memo = (opt_.fastPaths & kFastPointTexel) != 0;
                uint32_t lastV = 0;
                float lastCs[3] = {0, 0, 0};
                for (int y = y0; y < y1; ++y) {
                    Pt t = xf(Q, (x0 + 0.5f) / ptK_, (y + 0.5f) / ptK_);
                    for (int x = x0; x < x1; ++x, t.x += dx, t.y += dy) {
                        const int ix = int(std::floor(t.x)), iy = int(std::floor(t.y));
                        if (ix < 0 || iy < 0 || ix >= N || iy >= N) continue;
                        const uint32_t v = op.px[size_t(iy) * N + ix], a8 = v >> 24;
                        if (!a8) continue;
                        float cs[3];
                        if (memo && v == lastV) {
                            cs[0] = lastCs[0]; cs[1] = lastCs[1]; cs[2] = lastCs[2];
                        } else {
                            cs[0] = std::min(1.f, float(v & 0xff) / a8);
                            cs[1] = std::min(1.f, float((v >> 8) & 0xff) / a8);
                            cs[2] = std::min(1.f, float((v >> 16) & 0xff) / a8);
                            lastV = v; lastCs[0] = cs[0]; lastCs[1] = cs[1]; lastCs[2] = cs[2];
                        }
                        float a = a8 / 255.f;
                        if (!op.mk.empty()) {
                            const uint64_t m = op.mk[size_t(iy) * N + ix];
                            // the samples, where they match the texel's coverage (the paint's opacity taken out)
                            if (m && std::fabs(float(bitsSet(m)) / 64.f - a / op.alpha) <= 0.25f) {
                                const int sx = std::clamp(int((t.x - float(ix)) * 8.f), 0, 7), sy = std::clamp(int((t.y - float(iy)) * 8.f), 0, 7);
                                if (!((m >> (8 * sy + sx)) & 1)) continue;
                                a = op.alpha;
                            }
                        }
                        if (!ptMasks_.empty()) a *= ptMask(x, y);
                        comp(ptAt(lv, x, y), cs, a);
                    }
                }
            }
            return;
        }
        const size_t masks0 = ptMasks_.size();
        for (const Cmd& c : d.cmds) {
            if (ptFail_) return;
            if (c.op == Op::ClipPush) {
                if (!(c.flags & kSoftMask)) {
                    PtMaskUse u{nullptr, invertMat(M), {}};
                    if (!rectPath(d, c, u.box)) { ptFail_ = true; return; }
                    ptMasks_.push_back(u);
                    continue;
                }
                const PointMask* P = pointMask(c.paint);
                if (!P) { ptFail_ = true; return; }
                ptMasks_.push_back(PtMaskUse{P, invertMat(M).mul(Mat{P->k, 0, 0, P->k, -P->box[0] * P->k + P->ox, -P->box[1] * P->k + P->oy}), {}});
                continue;
            }
            if (c.op == Op::ClipPop) {
                if (ptMasks_.size() > masks0) ptMasks_.pop_back();
                continue;
            }
            if (c.op != Op::Instance || pd_.hidden(c, opt_.ocgHidden) || depth > kListDepth) continue;
            int cx0 = x0, cy0 = y0, cx1 = x1, cy1 = y1;
            if (validBox(d.box(c))) {
                const DevBox b = xfBox(M, d.box(c));
                cx0 = std::max(x0, int(std::floor(std::clamp(b.x0 * ptK_, -1e9f, 1e9f))));
                cy0 = std::max(y0, int(std::floor(std::clamp(b.y0 * ptK_, -1e9f, 1e9f))));
                cx1 = std::min(x1, int(std::ceil(std::clamp(b.x1 * ptK_, -1e9f, 1e9f))));
                cy1 = std::min(y1, int(std::ceil(std::clamp(b.y1 * ptK_, -1e9f, 1e9f))));
            }
            if (cx0 >= cx1 || cy0 >= cy1) continue;
            const Mat M2 = d.mats[c.a].mul(M);
            const GroupInfo* gi = groupOf(c);
            if (!gi) {
                pointDraw(c.b, M2, lv, cx0, cy0, cx1, cy1, depth + 1);
                continue;
            }
            if (gi->alpha <= 0) continue;
            const CompF comp = compositeFn(gi->blend);
            {
                // A copy too large for a texture of kPtDirectSide texels is evaluated at the points themselves
                // (only the few largest copies are: the many small ones share textures).
                float cbx[4];
                if (contentBox(c.b, cbx) &&
                    (std::max(cbx[2] - cbx[0], cbx[3] - cbx[1]) * M2.scale() * ptK_ > kPtDirectSide || planDirect(c.b, M2.scale() * ptK_))) {
                    if (ptBuf_.size() <= size_t(lv) + 1) ptBuf_.resize(size_t(lv) + 2);
                    std::vector<float>& cb = ptBuf_[size_t(lv) + 1];
                    if (cb.size() < size_t(ptW_) * ptH_ * 4) cb.resize(size_t(ptW_) * ptH_ * 4);
                    for (int y = cy0; y < cy1; ++y) std::fill(ptAt(lv + 1, cx0, y), ptAt(lv + 1, cx1, y), 0.f);
                    std::vector<PtMaskUse> outer;
                    outer.swap(ptMasks_);
                    pointDraw(c.b, M2, lv + 1, cx0, cy0, cx1, cy1, depth + 1);
                    ptMasks_.swap(outer);
                    if (ptFail_) return;
                    for (int y = cy0; y < cy1; ++y)
                        for (int x = cx0; x < cx1; ++x) {
                            const float* sp = ptAt(lv + 1, x, y);
                            if (sp[3] <= 0) continue;
                            const float cs[3] = {std::min(1.f, sp[0] / sp[3]), std::min(1.f, sp[1] / sp[3]), std::min(1.f, sp[2] / sp[3])};
                            float a = sp[3] * gi->alpha;
                            if (!ptMasks_.empty()) a *= ptMask(x, y);
                            comp(ptAt(lv, x, y), cs, a);
                        }
                    continue;
                }
            }
            const PtTex* T = groupTex(c.b, M2.scale() * ptK_, depth + 1);
            if (!T) { ptFail_ = true; return; }
            if (T->w == 0) continue;
            const Mat Q = invertMat(M2).mul(Mat{T->res, 0, 0, T->res, -T->box[0] * T->res, -T->box[1] * T->res});
            const float dx = float(Q.a / ptK_), dy = float(Q.b / ptK_);
            for (int y = cy0; y < cy1; ++y) {
                Pt t = xf(Q, (cx0 + 0.5f) / ptK_, (y + 0.5f) / ptK_);
                for (int x = cx0; x < cx1; ++x, t.x += dx, t.y += dy) {
                    const int ix = int(std::floor(t.x)), iy = int(std::floor(t.y));
                    if (ix < 0 || iy < 0 || ix >= T->w || iy >= T->h) continue;
                    const uint32_t* bp = texBlock(*T, ix / kPtBlock, iy / kPtBlock);
                    if (!bp) { ptFail_ = true; return; }
                    const uint32_t v = bp[(iy % kPtBlock) * kPtBlock + ix % kPtBlock], a8 = v >> 24;
                    if (!a8) continue;
                    const float cs[3] = {std::min(1.f, float(v & 0xff) / a8), std::min(1.f, float((v >> 8) & 0xff) / a8),
                                         std::min(1.f, float((v >> 16) & 0xff) / a8)};
                    float a = a8 / 255.f * gi->alpha;
                    if (!ptMasks_.empty()) a *= ptMask(x, y);
                    comp(ptAt(lv, x, y), cs, a);
                }
            }
        }
        ptMasks_.resize(std::min(ptMasks_.size(), masks0));
    }

    // The texture of group 'dl' with at least 'need' texels per unit of its form (w 0: nothing drawn).
    // The texture group 'dl' is drawn from at 'need' texels per unit of its form: its scale exponent e (res =
    // 2^(e/4)), its size and content box (any false: empty); false when it would be too large for one.
    bool texSize(uint32_t dl, double need, int& e, double& res, double& w, double& h, float* box, bool& any) {
        any = contentBox(dl, box);
        // Every copy of a form at this scale is looked up in the same texels: too few of them would stand for the
        // form at the same few points in all its copies.
        if (any) need = std::max(need, kPtMinSide / std::max(1e-6, double(std::max(box[2] - box[0], box[3] - box[1]))));
        e = need > 0 && std::isfinite(need) ? int(std::ceil(4 * std::log2(need) - 1e-9)) : 0;
        e = std::clamp(e, -120, 120);
        res = std::exp2(e / 4.0);
        w = h = 0;
        if (any) {
            w = std::ceil((box[2] - box[0]) * res);
            h = std::ceil((box[3] - box[1]) * res);
            if (w > kPtTexSide || h > kPtTexSide) return false;
        }
        return true;
    }

    // Over the budget, whether the page's plan evaluates group 'dl' at the points instead of a texture.
    bool planDirect(uint32_t dl, double need) {
        const PtShare& sh = ptShare();
        if (!sh.over) return false;
        float box[4];
        int e = 0;
        double res = 1, w = 0, h = 0;
        bool any = false;
        return !texSize(dl, need, e, res, w, h, box, any) || sh.texDirect.count(std::make_pair(dl, e));
    }

    const PtTex* groupTex(uint32_t dl, double need, int depth) {
        float box[4];
        int e = 0;
        double res = 1, w = 0, h = 0;
        bool any = false;
        if (!texSize(dl, need, e, res, w, h, box, any)) return nullptr;
        PtShare& sh = ptShare();
        std::lock_guard<std::mutex> lk(sh.mu);
        auto [it, fresh] = sh.tex.try_emplace(std::make_pair(dl, e));
        PtTex& T = it->second;
        if (fresh) {
            T.dl = dl;
            T.depth = depth;
            T.res = res;
            if (any) {
                std::copy(box, box + 4, T.box);
                T.w = std::max(1, int(w));
                T.h = std::max(1, int(h));
                T.bw = (T.w + kPtBlock - 1) / kPtBlock;
                T.nblk = size_t(T.bw) * ((T.h + kPtBlock - 1) / kPtBlock);
                T.blk = std::make_unique<std::atomic<uint32_t*>[]>(T.nblk);
                for (size_t k = 0; k < T.nblk; ++k) T.blk[k].store(nullptr);
            }
        }
        return &T;
    }

    // Block (bx, by) of texture T, evaluated on first use (null: over the budget).
    const uint32_t* texBlock(const PtTex& Tc, int bx, int by) {
        PtTex& T = const_cast<PtTex&>(Tc);
        std::atomic<uint32_t*>& slot = T.blk[size_t(by) * T.bw + bx];
        if (uint32_t* p = slot.load(std::memory_order_acquire)) return p;
        const size_t bytes = size_t(kPtBlock) * kPtBlock * 4;
        if (ptShare().over) ptShare().bytes.fetch_add(bytes);  // counted in the page's plan
        else if (!ptBudget(bytes)) return nullptr;
        // evaluated with the caller's state saved: this runs in the middle of drawing a parent
        const int sk = ptK_, sx = ptX0_, sy = ptY0_, sw = ptW_, sh = ptH_;
        std::vector<PtMaskUse> sm;
        sm.swap(ptMasks_);
        std::vector<std::vector<float>> bufs(1);  // every level: the caller may be using any of them
        bufs.swap(ptBuf_);
        ptK_ = 1; ptW_ = ptH_ = kPtBlock;
        ptX0_ = bx * kPtBlock; ptY0_ = by * kPtBlock;
        ptBuf_[0].assign(size_t(kPtBlock) * kPtBlock * 4, 0.f);
        const int ex = std::min(T.w, ptX0_ + kPtBlock), ey = std::min(T.h, ptY0_ + kPtBlock);
        const Mat M{T.res, 0, 0, T.res, -T.box[0] * T.res, -T.box[1] * T.res};
        const bool failed = ptFail_;
        ptFail_ = false;
        pointDraw(T.dl, M, 0, ptX0_, ptY0_, ex, ey, T.depth);
        const bool bad = ptFail_;
        uint32_t* v = nullptr;
        if (!bad) {
            v = new uint32_t[size_t(kPtBlock) * kPtBlock];
            const float* p = ptBuf_[0].data();
            for (size_t k = 0; k < size_t(kPtBlock) * kPtBlock; ++k, p += 4) {
                uint32_t q = 0;
                for (int i = 0; i < 4; ++i) q |= uint32_t(std::clamp(p[i] * 255.f + 0.5f, 0.f, 255.f)) << (8 * i);
                v[k] = q;
            }
        }
        bufs.swap(ptBuf_);
        sm.swap(ptMasks_);
        ptK_ = sk; ptX0_ = sx; ptY0_ = sy; ptW_ = sw; ptH_ = sh;
        ptFail_ = failed || bad;
        if (bad) {
            ptShare().bytes.fetch_sub(bytes);
            return nullptr;
        }
        uint32_t* expect = nullptr;
        if (slot.compare_exchange_strong(expect, v, std::memory_order_acq_rel)) return v;
        delete[] v;  // another band made it first: the same texels
        ptShare().bytes.fetch_sub(bytes);
        return expect;
    }

    // ---- the cost of point-sampled groups ----
    // Before the bands start, each group that would be drawn point by point gets an estimate of its work
    // (pointWork, in units of one of its points: its points, the look-ups of the textures of the groups inside
    // it and the commands of the forms that only paint, evaluated at them). A group whose estimate exceeds
    // pointLimit() is drawn as before. The limit is kPtGroupWork, lowered for a page whose groups together would
    // exceed kPtPageWork: they are taken smallest first, and the limit is the largest estimate that fits
    // (pointThreshold). The estimates are work, not time, and use the boxes of the clip commands, never the
    // band's: the same page at the same size gives the same pixels on every machine and thread count.
    // Drawn by four threads of a desktop CPU, a unit takes 1e-10 to 3e-10 s. A unit is a point: the limits are set at
    // 8 x 8 points per pixel and grow with the points of kPointK, so that the same groups stay on this path. At 8 x 8,
    // kPtPageWork adds about 1.5 s to a page at most, at any size, and keeps on this path a page of 1000 px holding a
    // deep nest of such groups (5.3e9 in all). A page with more forms than kPtPassVisits to look at is drawn as before.
    static constexpr double kPtPointsPer8 = double(kPointK) * kPointK / 64;
    static constexpr double kPtGroupWork = 6e9 * kPtPointsPer8, kPtPageWork = 6e9 * kPtPointsPer8;
    static constexpr int kPtPassVisits = 1 << 20;  // forms looked at by pointThreshold at most
    static constexpr int kPtPlanVisits = 1 << 16;  // forms at their scales looked at by each walk of planBudget
    static constexpr int kPtPlanTries = 10;  // times fewer groups are planned, half of them each, before taking none
    static constexpr int kPtRounds = 64;     // levels of groups opened in search of a limit, at most

    // Would group instance c (in d at M, its form at M2) be drawn point by point, cost aside?
    // With 'limit' >= 0, also within it (pointWork), tested before the costlier search for detail.
    bool pointGated(const DL& d, const Cmd& c, const GroupInfo* gi, const Mat& M, const Mat& M2, double limit = -1) {
        if (!opt_.pointGroups || !gi || gi->alpha <= 0 || gi->knockout) return false;
        if (!nonlinearBlend(gi->blend) && !nonlinearInside(c.b)) return false;
        if (!gi->isolated && blendInside(c.b)) return false;
        if (pointKind(c.b) == 0) return false;
        if (limit >= 0 && !(pointWork(d, c, M, clips_.back().pb) <= limit)) return false;
        int budget = 4096;
        return finerThanPixel(c.b, M2, 0, budget);
    }

    // What drawing DL 'dl' point by point costs, per point of its area, comes from three operations, measured
    // on pages of nested groups at several sizes: a point of the group itself (1), a look-up of a group's texture
    // (kPtWLook) and a painting command of a form that only paints, evaluated at a point (kPtWLeaf).
    static constexpr double kPtWLook = 26, kPtWLeaf = 16;

    // Painting commands of DL 'dl' (what pointLeaf draws one texture for).
    int paintOps(uint32_t dl) {
        int n = 0;
        for (const Cmd& c : pd_.dls[dl].cmds)
            if (c.op != Op::ClipPush && c.op != Op::ClipPop && !pd_.hidden(c, opt_.ocgHidden)) ++n;
        return n;
    }

    // The work of the points of DL 'dl' drawn at 's' band px per unit, per point and per square unit of 'dl', as
    // pointDraw does it: each form placed in it costs the points of its box, a look-up of a group's texture, a
    // command of a form that only paints, or what its own content costs (forms that place forms, and copies of
    // groups too large for a texture, evaluated at the points themselves).
    double pointUnits(uint32_t dl, double s, int depth = 0) {
        if (dl >= pd_.dls.size() || depth > kListDepth || !(s > 0) || !std::isfinite(s)) return 0;
        auto& memo = cacheOwner().ptUnits_;
        const uint64_t key = uint64_t(dl) << 32 | uint32_t(int32_t(std::lround(std::log2(s) * 4)));
        if (auto it = memo.find(key); it != memo.end()) return it->second;
        memo[key] = 0;  // cycles
        const DL& d = pd_.dls[dl];
        double v = 0;
        for (const Cmd& c : d.cmds) {
            if (c.op != Op::Instance || c.b >= pd_.dls.size() || pd_.hidden(c, opt_.ocgHidden) || !validBox(d.box(c))) continue;
            const Box b = d.box(c);
            const double area = double(b[2] - b[0]) * (b[3] - b[1]);
            const Mat& m = d.mats[c.a];
            const double det = std::fabs(m.a * m.d - m.b * m.c), sc = s * m.scale();
            const GroupInfo* gi = groupOf(c);
            if (gi && gi->alpha <= 0) continue;
            float cb[4];
            const bool direct = gi && contentBox(c.b, cb) && std::max(cb[2] - cb[0], cb[3] - cb[1]) * sc * kPointK > kPtDirectSide;
            if (gi && !direct) v += area * kPtWLook;
            else if (pointKind(c.b) == 1) v += area * kPtWLeaf * paintOps(c.b);
            else v += (gi ? area * kPtWLook : 0) + det * pointUnits(c.b, sc, depth + 1);
        }
        memo[key] = v;
        return v;
    }
    std::unordered_map<uint64_t, double> ptUnits_;

    // Does DL 'dl' hold, at any depth, a group composited with a nonlinear blend mode?
    bool nonlinearInside(uint32_t dl, int depth = 0) {
        std::vector<int8_t>& memo = cacheOwner().ptNonlin_;
        if (memo.size() != pd_.dls.size()) memo.assign(pd_.dls.size(), -1);
        if (dl >= memo.size()) return false;
        if (memo[dl] >= 0) return memo[dl] != 0;
        memo[dl] = 0;
        bool r = false;
        if (depth < 16)
            for (const Cmd& c : pd_.dls[dl].cmds) {
                if (c.op != Op::Instance || c.b >= pd_.dls.size()) continue;
                const GroupInfo* gi = groupOf(c);
                if ((gi && nonlinearBlend(gi->blend)) || nonlinearInside(c.b, depth + 1)) { r = true; break; }
            }
        memo[dl] = r ? 1 : 0;
        return r;
    }
    std::vector<int8_t> ptNonlin_;

    // The estimated work of drawing group instance c (in d at M) point by point, in units of one of its points:
    // its points (its area in pixels of the band drawing it, a tile drawing finer than the page, inside the box
    // 'clip' of the clips in force) and what its content costs at them (pointUnits).
    double pointWork(const DL& d, const Cmd& c, const Mat& M, const float* clip) {
        if (!validBox(d.box(c))) return 0;
        const DevBox b = xfBox(M, d.box(c));
        const double bw = std::min<double>(b.x1, clip[2]) - std::max<double>(b.x0, clip[0]);
        const double bh = std::min<double>(b.y1, clip[3]) - std::max<double>(b.y0, clip[1]);
        if (!(bw > 0 && bh > 0)) return 0;
        const double full = std::max(1e-12, double(b.x1 - b.x0) * (b.y1 - b.y0)), pts = bw * bh * kPointK * kPointK;
        if (pointKind(c.b) == 1) return pts * (1 + kPtWLeaf * paintOps(c.b));
        const Mat M2 = d.mats[c.a].mul(M);
        const double det = std::fabs(M2.a * M2.d - M2.b * M2.c);
        return pts + kPointK * kPointK * det * pointUnits(c.b, M2.scale()) * (bw * bh / full);
    }

    double pointLimit() {
        const double l = ptShare().limit;
        return l >= 0 ? l : kPtGroupWork;
    }

    // The page's limit: the estimates of the groups the bands will meet, smallest first, until kPtPageWork.
    // A group over the limit is drawn as before, and the groups inside it are met in turn: they are counted too.
    double pointThreshold(const Mat& M) {
        if (!opt_.pointGroups || pd_.dls.empty() || !nonlinearInside(0)) return kPtGroupWork;
        struct Cand {
            double work;
            uint32_t dl;
            Mat M2;
            double f;
            std::array<float, 4> clip;
            bool open;
        };
        std::vector<Cand> cand;
        std::unordered_set<uint64_t> tiles;  // small forms drawn once per scale through a tile (tinyInstance)
        int visits = 0;
        // Mx: to the pixels of the band drawing dl, f of them to a device pixel, w x h of them.
        // clip: the box of the clips in force, as Clip::pb.
        using Box4 = std::array<float, 4>;
        std::function<void(uint32_t, const Mat&, double, Box4, int)> walk = [&](uint32_t dl, const Mat& Mx, double f, Box4 clip, int depth) {
            const DL& d = pd_.dls[dl];
            std::vector<Box4> clips{clip};
            for (const Cmd& c : d.cmds) {
                if (c.op == Op::ClipPush) {
                    Box4 nb = clips.back();
                    if (validBox(d.box(c))) {
                        const DevBox b = xfBox(Mx, d.box(c));
                        nb = {std::max(nb[0], b.x0), std::max(nb[1], b.y0), std::min(nb[2], b.x1), std::min(nb[3], b.y1)};
                    }
                    clips.push_back(nb);
                    continue;
                }
                if (c.op == Op::ClipPop) {
                    if (clips.size() > 1) clips.pop_back();
                    continue;
                }
                if (c.op != Op::Instance || c.b >= pd_.dls.size() || pd_.hidden(c, opt_.ocgHidden)) continue;
                if (!nonlinearInside(c.b) && !(groupOf(c) && nonlinearBlend(groupOf(c)->blend))) continue;
                if (++visits > kPtPassVisits) return;
                const double work = pointWork(d, c, Mx, clips.back().data());
                if (work <= 0) continue;
                const Mat M2 = d.mats[c.a].mul(Mx);
                if (pointGated(d, c, groupOf(c), Mx, M2)) {
                    cand.push_back(Cand{work, c.b, M2, f, clips.back(), false});
                    continue;
                }
                if (depth >= kListDepth) continue;
                float box[4];
                const double scale = M2.scale() / f;  // device px per form unit
                if (reused(c.b) && contentBox(c.b, box) && box[2] > box[0] && box[3] > box[1] && scale > 0) {
                    const double devPx = std::max(box[2] - box[0], box[3] - box[1]) * scale;
                    if (devPx < kInstanceTileBelow) {  // drawn once per scale into a tile (tinyInstance)
                        const int bin = int(std::lround(std::log2(scale) * 8));
                        if (!tiles.insert(uint64_t(c.b) << 32 | uint32_t(bin)).second) continue;
                        const int N = instanceTileSide(devPx);
                        const double k = N / std::max(box[2] - box[0], box[3] - box[1]);
                        const Mat T{k, 0, 0, k, -box[0] * k + (N - (box[2] - box[0]) * k) / 2, -box[1] * k + (N - (box[3] - box[1]) * k) / 2};
                        walk(c.b, T, k / scale, Box4{0, 0, float(N), float(N)}, depth + 1);
                        continue;
                    }
                }
                walk(c.b, M2, f, clips.back(), depth + 1);
            }
        };
        walk(0, M, 1, Box4{0, 0, float(W_), float(pageH_)}, 0);
        double most = kPtGroupWork;  // the largest estimate taken: lowered until the textures of the groups left fit
        for (int tries = 0;; ++tries) {
            double limit = most;
            bool more = true;
            for (int round = 0; more && round < kPtRounds; ++round) {
                std::vector<double> e;
                for (const Cand& k : cand) e.push_back(k.work);
                std::sort(e.begin(), e.end());
                double sum = 0, t = 0;
                size_t i = 0;
                for (; i < e.size() && e[i] <= most && sum + e[i] <= kPtPageWork; ++i) sum += e[i], t = e[i];
                if (i < e.size() && e[i] <= most) {  // the page is full: groups of e[i] and above are not drawn so
                    while (i > 0 && e[i - 1] >= e[i]) --i;
                    t = i > 0 ? e[i - 1] : 0;
                } else {
                    t = most;
                }
                if (visits > kPtPassVisits) return 0;  // too many forms to know: every group as before
                limit = t;
                more = false;
                const size_t n = cand.size();
                for (size_t k = 0; k < n; ++k)
                    if (!cand[k].open && cand[k].work > limit) {
                        cand[k].open = true;
                        const Cand ck = cand[k];
                        walk(ck.dl, ck.M2, ck.f, ck.clip, 1);
                        more = true;
                    }
            }
            if (more || visits > kPtPassVisits) return 0;
            if (planBudget(cand, limit)) return limit;
            // No plan for them all: the costlier half is drawn as before, and the groups inside it are met in turn.
            std::vector<double> in;
            for (const Cand& k : cand)
                if (!k.open) in.push_back(k.work);
            std::sort(in.begin(), in.end());
            const auto half = std::lower_bound(in.begin(), in.end(), in.empty() ? 0 : in[in.size() / 2]);
            if (half == in.begin() || tries == kPtPlanTries) return 0;
            most = *(half - 1);
        }
    }

    // What the groups drawn point by point (the candidates within 'limit') ask of the texture budget: the leaf
    // and group textures pointDraw makes for them, walked as it walks them (the same matrices and keys), each
    // counted once, a group's texture whole. Within the budget the bands make them as before. Over it, a second
    // walk decides, in its order, how each is drawn instead of refusing some (which would depend on which band
    // asks first, and draw a group partly each way along the bands): a group texture that no longer fits is
    // evaluated at the points themselves, as large copies are, and a leaf texture that does not is made at a
    // lower resolution, down to the least. The bands then follow those decisions. Either way each leaf texture
    // is drawn for the largest scale it is used at. When a walk is cut short (more than kPtPlanVisits forms at
    // their scales, or cancelled), or the textures do not fit even at the least resolution, there is no plan for
    // these groups (false): the caller asks again with fewer. The bands never share the budget out as they ask, the
    // first come the first served: the page would change with their threads.
    template <class Cand>
    bool planBudget(const std::vector<Cand>& cand, double limit) {
        PtShare& sh = ptShare();
        sh.over = false;
        sh.leafScale.clear();
        sh.leafWant.clear();
        sh.texDirect.clear();
        using Key = std::pair<uint32_t, int>;
        const size_t cap = ptBytes();
        std::set<std::pair<uint32_t, double>> seen;  // forms walked, at their scale
        std::set<Key> leaves, texs;   // made, and counted in 'total'
        std::map<Key, double> scale;  // each leaf texture's largest scale
        size_t total = 0;
        int visits = 0;
        bool cut = false, decide = false, squeezed = false;
        int drop = 0;  // over the budget: every leaf texture's side halved this many times (at least the least)
        // DL 'dl' drawn at M (to points / ptK) at nesting 'depth', as pointDraw draws it. Each form is walked once at
        // each scale, and whole: what it asks depends on its scale only, whichever copy is met first (this may
        // count some a band never draws, never one it does).
        std::function<void(uint32_t, const Mat&, double, int)> walk = [&](uint32_t dl, const Mat& M, double ptK, int depth) {
            if (cut || !seen.insert({dl, M.scale() * ptK}).second) return;
            if (++visits > kPtPlanVisits || (opt_.cancel && opt_.cancel->load(std::memory_order_relaxed))) {
                cut = true;
                return;
            }
            if (pointKind(dl) == 1) {
                const double ds = M.scale() * ptK / kPointK;
                float box[4];
                int want = 0;
                size_t tb = 0, mb = 0;
                if (!leafSize(dl, ds, want, box, tb, mb)) return;
                const size_t perTexel = (tb + mb) / (size_t(want) * want);
                int n = want;
                if (decide) {
                    const auto [it, fresh] = sh.leafWant.try_emplace(Key{dl, want}, want);
                    if (fresh) {
                        n = std::max(kPointTexMin, want >> drop);
                        // then the largest side made already, or that fits
                        while (n > kPointTexMin && !leaves.count(Key{dl, n}) && total + perTexel * n * n > cap) {
                            n /= 2;
                            squeezed = true;
                        }
                        // at the least side already and still over: smaller ones for the others may make room
                        if (!leaves.count(Key{dl, n}) && total + perTexel * n * n > cap) squeezed = true;
                        it->second = n;
                    }
                    n = it->second;
                }
                if (leaves.insert(Key{dl, n}).second) total += perTexel * n * n;
                double& top = scale[Key{dl, n}];
                top = std::max(top, ds);
                return;
            }
            const DL& d = pd_.dls[dl];
            for (const Cmd& c : d.cmds) {
                if (cut) return;
                if (c.op != Op::Instance || c.b >= pd_.dls.size() || pd_.hidden(c, opt_.ocgHidden) || depth > kListDepth) continue;
                const Mat M2 = d.mats[c.a].mul(M);
                const GroupInfo* gi = groupOf(c);
                if (!gi) {
                    walk(c.b, M2, ptK, depth + 1);
                    continue;
                }
                if (gi->alpha <= 0) continue;
                float box[4];
                int e = 0;
                double res = 1, w = 0, h = 0;
                bool any = false;
                const bool fits = texSize(c.b, M2.scale() * ptK, e, res, w, h, box, any);
                if (!any) continue;  // nothing drawn
                if (std::max(box[2] - box[0], box[3] - box[1]) * M2.scale() * ptK > kPtDirectSide) {
                    walk(c.b, M2, ptK, depth + 1);  // evaluated at the points themselves
                    continue;
                }
                if (!fits) {
                    if (decide) walk(c.b, M2, ptK, depth + 1);  // over the budget: at the points (else refused)
                    continue;
                }
                const Key k{c.b, e};
                const int tw = std::max(1, int(w)), th = std::max(1, int(h));
                const size_t bytes = size_t((tw + kPtBlock - 1) / kPtBlock) * ((th + kPtBlock - 1) / kPtBlock) * kPtBlock * kPtBlock * 4;
                if (decide && (sh.texDirect.count(k) || (!texs.count(k) && total + bytes > cap))) {
                    sh.texDirect.insert(k);
                    walk(c.b, M2, ptK, depth + 1);
                    continue;
                }
                if (!texs.insert(k).second) continue;  // its contents counted already
                total += bytes;
                walk(c.b, Mat{res, 0, 0, res, -box[0] * res, -box[1] * res}, 1, depth + 1);
            }
        };
        const auto walkAll = [&] {
            for (const Cand& k : cand) {
                if (k.open || !(k.work <= limit)) continue;
                walk(k.dl, k.M2, kPointK, 1);
                if (cut) return false;
            }
            return true;
        };
        const auto none = [&] {
            sh.over = false;
            sh.leafWant.clear();
            sh.texDirect.clear();
            sh.leafScale.clear();
            return false;
        };
        if (!walkAll()) return none();
        if (total > cap) {
            // the least drop of the leaves' resolution that lets every one of them fit as it is
            decide = true;
            for (drop = 1; drop <= 3; ++drop) {
                seen.clear();
                leaves.clear();
                texs.clear();
                scale.clear();
                sh.leafWant.clear();
                sh.texDirect.clear();
                total = 0;
                visits = 0;
                squeezed = false;
                if (!walkAll()) return none();
                if (!squeezed) break;
            }
            if (total > cap) return none();  // too much even at the least
            sh.over = true;
        }
        sh.leafScale = std::move(scale);
        return true;
    }

    // Draws group 'dl' (at M2, content box fb) point-sampled; false (nothing drawn) when it cannot.
    bool pointGroup(uint32_t dl, const Mat& M2, const GroupInfo& gi, const DevBox& fb) {
        const Clip& cl0 = clips_.back();
        if (cl0.x0 >= cl0.x1 || cl0.y0 >= cl0.y1) return true;
        ensureMask(int(clips_.size()) - 1);
        const Clip cl = clips_.back();
        int x0 = std::max(0, cl.x0), x1 = std::min(W_, cl.x1), y0 = std::max(Y0_, cl.y0), y1 = std::min(Y1_, cl.y1);
        if (std::isfinite(fb.x0) && std::isfinite(fb.x1) && std::isfinite(fb.y0) && std::isfinite(fb.y1)) {
            x0 = std::max(x0, int(std::clamp(std::floor(fb.x0) - 1.f, -1.f, float(W_))));
            x1 = std::min(x1, int(std::clamp(std::ceil(fb.x1) + 1.f, -1.f, float(W_))));
            y0 = std::max(y0, int(std::clamp(std::floor(fb.y0) - 1.f, float(Y0_) - 1.f, float(Y1_))));
            y1 = std::min(y1, int(std::clamp(std::ceil(fb.y1) + 1.f, float(Y0_) - 1.f, float(Y1_))));
        }
        if (x0 >= x1 || y0 >= y1) return true;
        const uint8_t* mk = cl.mask >= 0 ? pool_[size_t(cl.mask)].data() : nullptr;
        const int w = x1 - x0, h = y1 - y0;
        std::vector<uint32_t> out(size_t(w) * h);
        for (int y = y0; y < y1; ++y) memcpy(out.data() + size_t(y - y0) * w, rowAt(y) + x0, size_t(w) * 4);
        ptFail_ = false;
        ptMasks_.clear();
        ptK_ = kPointK;
        if ((opt_.fastPaths & kFastPointQuadrature) && fastPoints().accepts(dl)) {  // fast path: the same points, by rows
            if (!pq_->group(dl, M2, gi.blend, gi.alpha, x0, x1, y0, y1, out.data(), mk, W_, Y0_)) return false;
            st.fastPointGroups++;
            for (int y = y0; y < y1; ++y) memcpy(rowAt(y) + x0, out.data() + size_t(y - y0) * w, size_t(w) * 4);
            return true;
        }
        constexpr int B = kPointTile * kPointK;
        ptW_ = ptH_ = B;
        if (ptBuf_.empty()) ptBuf_.resize(1);
        ptBuf_[0].assign(size_t(B) * B * 4, 0.f);
        constexpr float inv = 1.f / (kPointK * kPointK);
        const CompF comp = compositeFn(gi.blend);
        // Tiles on a grid of the page in x: the points of a row are looked up stepping from a tile's left edge, which
        // then does not depend on the band's extent of the clip, so every band height draws the same points.
        for (int by = y0; by < y1 && !ptFail_; by += kPointTile)
            for (int bx = x0 / kPointTile * kPointTile; bx < x1 && !ptFail_; bx += kPointTile) {
                const int ex = std::min(x1, bx + kPointTile), ey = std::min(y1, by + kPointTile);
                ptX0_ = bx * kPointK; ptY0_ = by * kPointK;
                std::fill(ptBuf_[0].begin(), ptBuf_[0].end(), 0.f);
                pointDraw(dl, M2, 0, ptX0_, ptY0_, ex * kPointK, ey * kPointK, 1);
                for (int y = by; y < ey; ++y)
                    for (int x = std::max(bx, x0); x < ex; ++x) {
                        uint32_t& o = out[size_t(y - y0) * w + (x - x0)];
                        const float m = (mk ? mk[size_t(y - Y0_) * W_ + x] / 255.f : 1.f) * gi.alpha;
                        if (m <= 0) continue;
                        const float b[4] = {float(o & 0xff) / 255, float((o >> 8) & 0xff) / 255, float((o >> 16) & 0xff) / 255,
                                            float(o >> 24) / 255};
                        float acc[4] = {0, 0, 0, 0};
                        bool any = false;
                        for (int sy = 0; sy < kPointK; ++sy)
                            for (int sx = 0; sx < kPointK; ++sx) {
                                const float* s = ptAt(0, x * kPointK + sx, y * kPointK + sy);
                                float r[4] = {b[0], b[1], b[2], b[3]};
                                if (s[3] > 0) {
                                    const float cs[3] = {std::min(1.f, s[0] / s[3]), std::min(1.f, s[1] / s[3]), std::min(1.f, s[2] / s[3])};
                                    comp(r, cs, s[3] * m);
                                    any = true;
                                }
                                for (int i = 0; i < 4; ++i) acc[i] += r[i];
                            }
                        if (!any) continue;
                        uint32_t v = 0;
                        for (int i = 0; i < 4; ++i) v |= uint32_t(std::clamp(acc[i] * inv * 255.f + 0.5f, 0.f, 255.f)) << (8 * i);
                        o = v;
                    }
            }
        if (ptFail_) return false;
        for (int y = y0; y < y1; ++y) memcpy(rowAt(y) + x0, out.data() + size_t(y - y0) * w, size_t(w) * 4);
        return true;
    }

    // Fast path kFastPointQuadrature (core/fastpath/fast_point_quadrature.h): what it takes from this band.
    struct PqHost {
        Band& b;
        using Tex = PtTex;
        using Mask = PointMask;
        using Leaf = PointLeaf;
        static constexpr int kPointK = Band::kPointK, kTile = Band::kPointTile, kListDepth = Band::kListDepth;
        static constexpr int kBlock = PtTex::kBlock;
        static constexpr double kDirectSide = Band::kPtDirectSide;
        const DL& dl(uint32_t i) const { return b.pd_.dls[i]; }
        bool hidden(const Cmd& c) const { return b.pd_.hidden(c, b.opt_.ocgHidden); }
        const GroupInfo* groupOf(const Cmd& c) const { return b.groupOf(c); }
        int pointKind(uint32_t d) { return b.pointKind(d); }
        bool rectPath(const DL& d, const Cmd& c, float* box) { return b.rectPath(d, c, box); }
        const PointMask* pointMask(uint32_t sm) { return b.pointMask(sm); }
        bool contentBox(uint32_t d, float* box) const { return b.contentBox(d, box); }
        bool planDirect(uint32_t d, double need) { return b.planDirect(d, need); }
        const PtTex* groupTex(uint32_t d, double need, int depth) { return b.groupTex(d, need, depth); }
        const uint32_t* texBlock(const PtTex& T, int bx, int by) { return b.texBlock(T, bx, by); }
        const PointLeaf* pointLeaf(uint32_t d, double devScale) { return b.pointLeaf(d, devScale); }
        template <int kMode>
        static void comp(float* d, const float* cs, float a) { Band::compositeT<kMode>(d, cs, a); }
        static Mat invert(const Mat& m) { return Band::invertMat(m); }
        static bool validBox(const float* box) { return leyenda::validBox(box); }
        static void xf(const Mat& m, float x, float y, float& ox, float& oy) {
            const Pt p = leyenda::xf(m, x, y);
            ox = p.x;
            oy = p.y;
        }
        static void xfBox(const Mat& m, const float* box, float* out) {
            const DevBox d = leyenda::xfBox(m, box);
            out[0] = d.x0; out[1] = d.y0; out[2] = d.x1; out[3] = d.y1;
        }
    };
    PqHost pqHost_{*this};
    std::unique_ptr<PointQuadrature<PqHost>> pq_;
    PointQuadrature<PqHost>& fastPoints() {
        if (!pq_) pq_ = std::make_unique<PointQuadrature<PqHost>>(pqHost_);
        return *pq_;
    }

    // Soft-mask clip: render the mask group into a layer (over the backdrop colour for luminosity
    // masks), take luminosity or alpha, apply /TR, multiply by the parent's mask.
    void renderSoftMask(Clip& cl, std::vector<uint8_t>& m, const uint8_t* pm, int sr0, int sr1) {
        const SoftMask& sm = pd_.softMasks[size_t(cl.soft)];
        if (sm.dl >= pd_.dls.size()) return;
        if (nest_ >= kMaxMaskNest) {
            st.dropped |= kDropGroupDepth;
            return;
        }
        int sx0 = std::max(0, cl.x0), sx1 = std::min(W_, cl.x1);
        if (sx0 >= sx1) return;
        uint32_t* L = beginLayer(sx0, Y0_ + sr0, sx1, Y0_ + sr1);
        if (sm.luminosity)
            for (int r = sr0; r < sr1; ++r) std::fill(L + size_t(r) * W_ + sx0, L + size_t(r) * W_ + sx1, sm.backdrop | 0xff000000u);
        const DL& sub = pd_.dls[sm.dl];
        float sc = float(cl.M.scale());
        {   // the mask is made from the page's own colours, whatever the look
            const auto saved = std::make_tuple(paints_, glyphPaints_, shadings_, groups_);
            paints_ = glyphPaints_ = &pd_.paints;
            shadings_ = &pd_.shadings;
            groups_ = &pd_.groups;
            ++maskNest_;
            for (const Cmd& s : sub.cmds) cmd(sub, s, cl.M, sc, 1, true);
            flushTiny();
            --maskNest_;
            std::tie(paints_, glyphPaints_, shadings_, groups_) = saved;
        }
        endLayer();
        const uint8_t* tr = sm.transfer.size() == 256 ? sm.transfer.data() : nullptr;
        for (int r = sr0; r < sr1; ++r)
            for (int x = sx0; x < sx1; ++x) {
                uint32_t px = L[size_t(r) * W_ + x];
                uint32_t v = sm.luminosity ? ((px & 0xff) * 77u + ((px >> 8) & 0xff) * 151u + ((px >> 16) & 0xff) * 28u + 128u) >> 8
                                           : px >> 24;
                if (tr) v = tr[v];
                size_t k = size_t(r) * W_ + x;
                m[k] = pm ? uint8_t((v * pm[k] + 127) / 255) : uint8_t(v);
            }
    }

    const PageDL& pd_;
    const DL::Vec<Paint>* paints_ = &pd_.paints;
    const DL::Vec<Paint>* glyphPaints_ = &pd_.paints;
    const std::vector<Shading>* shadings_ = &pd_.shadings;
    const std::vector<GroupInfo>* groups_ = &pd_.groups;
    int W_, S_, nw_ = 0;
    float tol_;
    bool thinFull_;
    float strokeLen_ = 0;  // device length of the last emitStroke
    bool simd_;
    const rk::Kernels* k_;  // the per-pixel kernels: the CPU's best build, or the portable one
    int Y0_ = 0, Y1_ = 0, H_ = 0, rmin_ = 0, rmax_ = -1;
    std::vector<float> acc_;
    // Pieces each row has taken since its last sweep, and the rows kept in doubles past kDeepRow (see rowPiece).
    static constexpr uint32_t kDeepRow = 2048;
    std::vector<uint32_t> rowPieces_;
    std::vector<std::vector<double>> deep_;
    std::vector<int> deepRows_;
    PathScratch ps_;  // decoded compact path (one at a time)
    // Compact paths that span several bands are decoded once per thread and frame into a bounded arena.
    struct CacheRef { uint32_t v, p, nv, np; int lastY; };
    std::unordered_map<uint64_t, CacheRef> dcache_;  // key: DL index << 32 | geometry offset (shared by dedup)
    std::vector<uint8_t> arenaV_;
    std::vector<float> arenaP_;
    static constexpr size_t kArenaPts = 1u << 20;  // floats (4 MB) per thread
    // pad < 0: whole path (no group culling).
    PathData pathOf(const DL& d, const Cmd& c, const Mat& M, float pad) {
        if (d.gq == 0) return pathData(d, c, ps_);
        if (c.flags & kChunked) {
            if (pad < 0) return decodePath(d, c, ps_);
            float view[4] = {0.f, float(Y0_), float(W_), float(Y1_)};
            PathData r = decodePathCulled(d, c, ps_, M, view, pad + 1.f);
            st.decDirect += r.nv;
            return r;
        }
        bool multi = false;
        int lastY = INT32_MAX;
        if (validBox(d.box(c))) {
            DevBox b = xfBox(M, d.box(c));
            multi = ifloor(b.y0 / maxH_) != ifloor(b.y1 / maxH_);
            lastY = int(std::min<int64_t>(int64_t(iceil(b.y1)) + 2, INT32_MAX));  // a path far beyond the view
        } else {
            multi = c.c >= 64;
        }
        if (!multi || size_t(c.c) * 2 > kArenaPts) { st.decDirect += c.c; return pathData(d, c, ps_); }
        uint64_t key = uint64_t(&d - pd_.dls.data()) << 32 | c.a;  // d is an element of pd_.dls
        auto it = dcache_.find(key);
        if (it != dcache_.end()) st.decHit += c.c;
        if (it != dcache_.end()) return {arenaV_.data() + it->second.v, c.b, arenaP_.data() + it->second.p};
        if (arenaV_.capacity() == 0) { arenaV_.reserve(kArenaPts); arenaP_.reserve(kArenaPts); }
        if (arenaP_.size() + size_t(c.c) * 2 > kArenaPts || arenaV_.size() + c.b > kArenaPts) evictAbove();
        if (arenaP_.size() + size_t(c.c) * 2 > kArenaPts || arenaV_.size() + c.b > kArenaPts) {
            dcache_.clear(); arenaV_.clear(); arenaP_.clear();
        }
        CacheRef r{uint32_t(arenaV_.size()), uint32_t(arenaP_.size()), c.b, c.c, lastY};
        arenaV_.resize(arenaV_.size() + c.b);       // within reserved capacity: no reallocation
        arenaP_.resize(arenaP_.size() + size_t(c.c) * 2);
        decodePathInto(d, c, arenaV_.data() + r.v, arenaP_.data() + r.p);
        st.decMiss += c.c;
        dcache_.emplace(key, r);
        return {arenaV_.data() + r.v, c.b, arenaP_.data() + r.p};
    }
    // Bands are processed top-down per thread: drop entries whose path ends above the current band
    // and pack the survivors to the front of the arena.
    void evictAbove() {
        std::vector<std::pair<uint64_t, CacheRef>> live;
        for (auto& [k, r] : dcache_)
            if (r.lastY >= Y0_) live.push_back({k, r});
        std::sort(live.begin(), live.end(), [](auto& a, auto& b) { return a.second.p < b.second.p; });
        dcache_.clear();
        uint32_t v = 0, p = 0;
        for (auto& [k, r] : live) {
            memmove(arenaV_.data() + v, arenaV_.data() + r.v, r.nv);
            memmove(arenaP_.data() + p, arenaP_.data() + r.p, size_t(r.np) * 2 * sizeof(float));
            CacheRef n = r; n.v = v; n.p = p;
            dcache_.emplace(k, n);
            v += r.nv; p += r.np * 2;
        }
        arenaV_.resize(v); arenaP_.resize(p);
    }
    std::vector<uint64_t> bits_;
    uint32_t* base_ = nullptr;  // drawing target rows: rowAt(y) = base_ + (y - baseY_) * rowStride_
    int baseY_ = 0, rowStride_ = 0;
    int mode_ = 0;              // blend mode of the command being drawn
    bool simple_ = true;        // Normal blend onto the opaque page: the fast path
    bool transparent_ = false;  // target starts transparent (pattern tiles): never the opaque path
    bool normalOnly_ = false;   // every command composited Normal (textures of point-sampled groups)
    bool pointTex_ = false;     // a texture of a point-sampled group: thin lines by coverage, whatever the page's mode
    GroupCtx* grp_ = nullptr;   // innermost knockout / non-isolated group being drawn (null: plain layer)
    std::vector<std::vector<uint8_t>> agBufs_;
    std::vector<std::vector<uint32_t>> b0Bufs_;
    std::vector<std::vector<uint8_t>> shBufs_;
    std::vector<int8_t> blendIn_;
    int tileDepth_ = 0;
    static constexpr int kMaxTileDepth = 256;
    int64_t nestedPx_ = 0;  // pixels of the tiles drawn two or more levels down, for this band
    static constexpr int64_t kNestedPx = int64_t(1) << 24;
    static constexpr int kTileSS = 6;                // rotated / sheared tiles: samples per device px side
    static constexpr int kTileSSLarge = 2;           // the same for cells of kTextureBelow px or more
    static constexpr double kTileSSMaxPx = 1 << 22;  // and at most this many tile px
    static constexpr double kAverageBelow = 2;  // samples: smaller pattern cells are drawn in their average colour
    // px per side when drawing a cell to average it: at 32, a disc a few px across already loses area to its
    // flattening, and nested levels add the loss of each to the colour of the next
    static constexpr int kAverageSide = 64;
    static constexpr double kTextureBelow = 16;  // px: thin lines in smaller cells keep their true coverage
    static constexpr double kDirectAbove = 512;  // px: larger cells are drawn over the view, not per period
    std::map<std::tuple<uint32_t, double, double, double, double, double, double, int, int, int, int>, Tile> direct_;
    Band* root_ = nullptr;                      // band whose tile caches this one uses (tile bands)
    double tileSS_ = 1;  // tile px per device px from finer tiles (see kTileSS)
    int filterSS_ = 1;   // samples per device px of the outermost filtered tile this band draws into

    // A top-level command whose shapes meet no other command's partial pixels in the band needs no samples:
    // nothing ever reads its masks, and the picture is the same without them. Per pixel, which command may
    // leave it partial (or translucent): the pixels of the ink box of a run of glyphs (their coverage is exact),
    // the edges of an opaque axis-aligned rectangle and the box of anything else, both a pixel wider (thin
    // shapes are drawn wider). Commands inside non-rectangular clips, and fills that are also stroked, are
    // always sampled; so is every command of a band where the boxes would take long to mark.
    static constexpr size_t kLoneMaxCmds = 4000;
    std::vector<uint8_t> lone_;
    struct LoneSpan { int x0, x1, k; };
    std::vector<std::vector<LoneSpan>> loneRows_;  // per band row: the pixel spans of the boxes crossing it
    bool loneNow_ = false;
    std::vector<int32_t> loneSubOf_;  // per command of the bin: where its form's commands start in loneSub_, or -1
    std::vector<uint8_t> loneSub_;    // lone, per command of the forms looked into (indices from bin.size())
    int32_t loneSubBase_ = -1;        // the form being drawn at the top: its commands' place in loneSub_
    const DL* loneSubDL_ = nullptr;   // and its list
    // A run of glyphs that is not alone: per glyph, whether a command drawn after it has a box reaching a pixel
    // of its ink box (1), indexed from glyphLateOf_ per tested command (-1: not known, every glyph sampled).
    std::vector<int32_t> glyphLateOf_;
    std::vector<uint8_t> glyphLate_;
    const uint8_t* glyphLateNow_ = nullptr;  // the run being drawn: its glyphs' flags
    const uint8_t* lateOf(size_t k) const {
        return k < glyphLateOf_.size() && glyphLateOf_[k] >= 0 ? &glyphLate_[size_t(glyphLateOf_[k])] : nullptr;
    }
    void markLone(const DL& top, const std::vector<uint32_t>& bin, const Mat& Mtop, float scTop) {
        lone_.assign(bin.size(), 0);
        loneSubOf_.assign(bin.size(), -1);
        loneSub_.clear();
        glyphLateOf_.clear();
        glyphLate_.clear();
        if (!sharedOpt_ || tileDepth_ != 0 || bin.size() > kLoneMaxCmds) return;
        // A form drawn straight into the page (no group) is looked into: its commands are tested one by one.
        size_t total = bin.size();
        for (size_t k = 0; k < bin.size(); ++k) {
            const Cmd& c = top.cmds[bin[k]];
            if (c.op != Op::Instance || (c.flags & kGroup) || c.b >= pd_.dls.size() || c.a >= top.mats.size()) continue;
            const size_t n = pd_.dls[c.b].cmds.size();
            if (total + n > kLoneMaxCmds) continue;
            loneSubOf_[k] = int32_t(total);
            total += n;
        }
        struct Box { int k; float x0, y0, x1, y1; bool exact; int g = -1; };  // g: the glyph of a run's box
        std::vector<Box> boxes;
        std::vector<uint8_t> cand(total, 0);
        std::vector<uint8_t> clipRect;  // per open clip: rectangular
        // Per open clip: the device box nothing drawn inside it leaves (its geometry's box within its parent's).
        std::vector<DevBox> clipBound{DevBox{-1e30f, -1e30f, 1e30f, 1e30f}};
        auto add = [&](Box b) {
            const DevBox& cb = clipBound.back();
            b.x0 = std::max(b.x0, cb.x0), b.y0 = std::max(b.y0, cb.y0);
            b.x1 = std::min(b.x1, cb.x1), b.y1 = std::min(b.y1, cb.y1);
            if (b.x0 <= b.x1 && b.y0 <= b.y1) boxes.push_back(b);
        };
        int nonRect = 0;
        // One command (k: its index among those tested) of list d drawn with M; false: nothing is known alone.
        auto visit = [&](const DL& d, const Cmd& c, const Mat& M, float sc, size_t k) -> bool {
            if (c.op == Op::ClipPush) {
                int r[4];
                const bool rect = !(c.flags & kSoftMask) && rectClip(d, c, M, r);
                clipRect.push_back(rect ? 1 : 0);
                nonRect += rect ? 0 : 1;
                DevBox cb = clipBound.back();
                if (!(c.flags & kSoftMask) && validBox(d.box(c))) {
                    const DevBox g = xfBox(M, d.box(c));
                    if (g.x0 == g.x0 && g.x1 == g.x1 && g.y0 == g.y0 && g.y1 == g.y1)
                        cb = DevBox{std::max(cb.x0, g.x0), std::max(cb.y0, g.y0), std::min(cb.x1, g.x1), std::min(cb.y1, g.y1)};
                }
                clipBound.push_back(cb);
                return true;
            }
            if (c.op == Op::ClipPop) {
                if (!clipRect.empty()) {
                    nonRect -= clipRect.back() ? 0 : 1;
                    clipRect.pop_back();
                    if (clipBound.size() > 1) clipBound.pop_back();
                }
                return true;
            }
            if (c.op != Op::Path && c.op != Op::Instance && c.op != Op::Glyphs && c.op != Op::Image && c.op != Op::Shading)
                return true;
            if (pd_.hidden(c, opt_.ocgHidden)) return true;
            const int ki = int(k);
            const Paint* p = c.op == Op::Path ? (c.paint < (*paints_).size() ? &(*paints_)[c.paint] : nullptr)
                             : c.op == Op::Glyphs ? (c.paint < (*glyphPaints_).size() ? &(*glyphPaints_)[c.paint] : nullptr)
                                                  : nullptr;
            const bool fill = (c.flags & kFill) != 0, stroke = (c.flags & kStroke) != 0;
            const bool plainPaint = p && p->blend == 0 && fill != stroke && !(fill ? p->fillShade : p->strokeShade);
            if (c.op == Op::Glyphs && plainPaint && fill && nonRect == 0) {
                // Glyph by glyph: runs side by side whose boxes overlap seldom share a pixel of ink.
                float b[4];
                const size_t before = boxes.size();
                if (glyphInkBox(d, c, M, b, [&](const float* e, uint32_t i) { add({ki, e[0], e[1], e[2], e[3], true, int(i)}); })) {
                    cand[k] = 1;
                    return true;
                }
                boxes.resize(before);
            }
            float r[kStrokeRects][4];
            int nr = 0;
            if (c.op == Op::Path && plainPaint && nonRect == 0) {
                if (fill && (p->fill >> 24) == 255) nr = rectBox(d, c, M, r[0]) ? 1 : 0;
                else if (stroke && (p->stroke >> 24) == 255) nr = strokeRects(d, c, M, sc, *p, r);
            }
            if (nr > 0) {
                cand[k] = 1;  // inside, opaque and whole: what was there is gone, regions and all
                for (int i = 0; i < nr; ++i) {
                    const float* q = r[i];
                    add({ki, q[0], q[1], q[0], q[3], false});
                    add({ki, q[2], q[1], q[2], q[3], false});
                    add({ki, q[0], q[1], q[2], q[1], false});
                    add({ki, q[0], q[3], q[2], q[3], false});
                }
                return true;
            }
            if (!validBox(d.box(c))) return false;  // anywhere: nothing is known alone
            float pad = 0;
            // The box holds the stroke and its joins already; a stroke thinner than a pixel is drawn a pixel wide.
            if ((c.op == Op::Path || c.op == Op::Glyphs) && stroke && p) pad = std::max(p->width * sc, 1.f) * 0.5f * (p->cap == 2 ? 1.4143f : 1.f);
            if (!(pad < 1e6f)) return false;
            DevBox bx = xfBox(M, d.box(c));
            if (!(bx.x0 == bx.x0 && bx.x1 == bx.x1 && bx.y0 == bx.y0 && bx.y1 == bx.y1)) return false;
            if (c.op == Op::Instance && c.a < d.mats.size()) {  // a form reaches only as far as what it draws
                const std::array<float, 4>& ib = inkOf(c.b, 0);
                if (!(ib[0] <= ib[2])) return true;  // draws nothing
                const DevBox ix = xfBox(d.mats[c.a].mul(M), ib.data());
                if (ix.x0 == ix.x0 && ix.x1 == ix.x1 && ix.y0 == ix.y0 && ix.y1 == ix.y1)
                    bx = DevBox{std::max(bx.x0, ix.x0), std::max(bx.y0, ix.y0), std::min(bx.x1, ix.x1), std::min(bx.y1, ix.y1)};
            }
            if (c.op == Op::Path && plainPaint && nonRect == 0) cand[k] = 1;
            add({ki, bx.x0 - pad, bx.y0 - pad, bx.x1 + pad, bx.y1 + pad, false});
            return true;
        };
        for (size_t k = 0; k < bin.size(); ++k) {
            const Cmd& c = top.cmds[bin[k]];
            if (loneSubOf_[k] >= 0 && !pd_.hidden(c, opt_.ocgHidden)) {
                const DL& sub = pd_.dls[c.b];
                const Mat M2 = top.mats[c.a].mul(Mtop);
                const float sc2 = float(M2.scale());
                const size_t clips = clipRect.size();
                const int nonRect0 = nonRect;
                for (size_t i = 0; i < sub.cmds.size(); ++i)
                    if (!visit(sub, sub.cmds[i], M2, sc2, size_t(loneSubOf_[k]) + i)) return;
                clipRect.resize(std::min(clipRect.size(), clips));  // the form's clips end with it
                clipBound.resize(clipRect.size() + 1);
                nonRect = nonRect0;
                continue;
            }
            if (!visit(top, c, Mtop, scTop, k)) return;
        }
        // The band pixels a box may reach: those it touches, and one beyond on every side unless exact.
        struct Px { int x0, r0, x1, r1; };
        auto pixels = [&](const Box& b) {
            const int m = b.exact ? 0 : 1;
            const float X0 = std::max(-2.f, std::min(float(W_) + 1, b.x0)), X1 = std::max(-2.f, std::min(float(W_) + 1, b.x1));
            const float R0 = std::max(-2.f, std::min(float(H_) + 1, b.y0 - float(Y0_)));
            const float R1 = std::max(-2.f, std::min(float(H_) + 1, b.y1 - float(Y0_)));
            Px q{std::max(0, int(std::floor(X0)) - m), std::max(0, int(std::floor(R0)) - m),
                 std::min(W_, std::max(int(std::ceil(X1)), int(std::floor(X0)) + 1) + m),
                 std::min(H_, std::max(int(std::ceil(R1)), int(std::floor(R0)) + 1) + m)};
            return q;
        };
        double work = 0;
        for (const Box& b : boxes) {
            const Px q = pixels(b);
            if (q.x0 < q.x1 && q.r0 < q.r1) work += double(q.x1 - q.x0) * double(q.r1 - q.r0);
        }
        if (work > 4.0 * double(W_) * double(H_)) return;
        // A command is shared where a box of another command reaches a pixel of one of its boxes: where their
        // pixel rectangles meet. Row by row, the rectangles crossing it as spans sorted by start: a span meets one
        // of another command when, of the spans starting before it ends, the one of another command reaching
        // furthest reaches past its start (per prefix: the furthest end, and the furthest of any other command).
        std::vector<uint8_t> shared(total, 0);
        using Span = LoneSpan;
        std::vector<std::vector<Span>>& rows = loneRows_;
        rows.resize(size_t(H_));
        for (auto& r : rows) r.clear();
        for (const Box& b : boxes) {
            const Px q = pixels(b);
            if (q.x0 < q.x1 && q.r0 < q.r1)
                for (int r = q.r0; r < q.r1; ++r) rows[size_t(r)].push_back({q.x0, q.x1, b.k});
        }
        std::vector<int> far1, far2, kFar1;
        for (auto& sp : rows) {
            if (sp.size() < 2) continue;
            std::sort(sp.begin(), sp.end(), [](const Span& a, const Span& b) { return a.x0 < b.x0; });
            far1.assign(sp.size() + 1, INT_MIN), far2.assign(sp.size() + 1, INT_MIN), kFar1.assign(sp.size() + 1, -1);
            for (size_t i = 0; i < sp.size(); ++i) {
                int f1 = far1[i], f2 = far2[i], k1 = kFar1[i];
                const Span& s = sp[i];
                if (s.k == k1) f1 = std::max(f1, s.x1);
                else if (s.x1 > f1) f2 = f1, f1 = s.x1, k1 = s.k;
                else f2 = std::max(f2, s.x1);
                far1[i + 1] = f1, far2[i + 1] = f2, kFar1[i + 1] = k1;
            }
            for (const Span& s : sp) {
                if (shared[size_t(s.k)]) continue;
                const size_t n = size_t(std::lower_bound(sp.begin(), sp.end(), s.x1, [](const Span& a, int x) { return a.x0 < x; }) - sp.begin());
                if ((kFar1[n] != s.k ? far1[n] : far2[n]) > s.x0) shared[size_t(s.k)] = 1;
            }
        }
        for (size_t k = 0; k < bin.size(); ++k) lone_[k] = cand[k] && !shared[k];
        loneSub_.resize(total - bin.size());
        for (size_t k = bin.size(); k < total; ++k) loneSub_[k - bin.size()] = cand[k] && !shared[k];
        lateGlyphs(top, bin, boxes, cand, shared, total, pixels);
    }
    // For the runs of glyphs that are not alone: which of their glyphs a command drawn after the run reaches (its
    // box meets the glyph's pixel rectangle; see glyphLate_). Commands go in drawing order: the bin's, with a
    // form's commands looked into in its place.
    template <class Boxes, class Pixels>
    void lateGlyphs(const DL& top, const std::vector<uint32_t>& bin, const Boxes& boxes, const std::vector<uint8_t>& cand,
                    const std::vector<uint8_t>& shared, size_t total, const Pixels& pixels) {
        bool any = false;
        for (const auto& b : boxes)
            if (b.g >= 0 && cand[size_t(b.k)] && shared[size_t(b.k)]) { any = true; break; }
        if (!any) return;
        std::vector<int64_t> rank(total);
        std::vector<const Cmd*> cmdOf(total, nullptr);
        for (size_t k = 0; k < bin.size(); ++k) {
            rank[k] = int64_t(k) << 21;
            cmdOf[k] = &top.cmds[bin[k]];
            if (loneSubOf_[k] >= 0) {
                const DL& sub = pd_.dls[top.cmds[bin[k]].b];
                for (size_t i = 0; i < sub.cmds.size(); ++i) {
                    rank[size_t(loneSubOf_[k]) + i] = (int64_t(k) << 21) + 1 + int64_t(i);
                    cmdOf[size_t(loneSubOf_[k]) + i] = &sub.cmds[i];
                }
            }
        }
        glyphLateOf_.assign(total, -1);
        auto flags = [&](size_t k) -> uint8_t* {
            if (glyphLateOf_[k] < 0) {
                glyphLateOf_[k] = int32_t(glyphLate_.size());
                glyphLate_.resize(glyphLate_.size() + (cmdOf[k]->b & 0xffff), 0);
            }
            return &glyphLate_[size_t(glyphLateOf_[k])];
        };
        // Per row, the widest span: spans starting further left than that cannot reach a given column.
        std::vector<int> widest(loneRows_.size(), 0);
        for (size_t r = 0; r < loneRows_.size(); ++r)
            for (const LoneSpan& sp : loneRows_[r]) widest[r] = std::max(widest[r], sp.x1 - sp.x0);
        for (const auto& b : boxes) {
            if (b.g < 0 || !cand[size_t(b.k)] || !shared[size_t(b.k)]) continue;
            uint8_t* f = flags(size_t(b.k));
            const auto q = pixels(b);
            if (!(q.x0 < q.x1 && q.r0 < q.r1)) continue;
            const int64_t mine = rank[size_t(b.k)];
            bool late = false;
            for (int r = q.r0; r < q.r1 && !late; ++r) {
                const std::vector<LoneSpan>& sp = loneRows_[size_t(r)];
                // sorted by start when the row holds two spans or more
                const auto from = sp.size() < 2 ? sp.begin()
                                                : std::lower_bound(sp.begin(), sp.end(), q.x0 - widest[size_t(r)],
                                                                   [](const LoneSpan& a, int x) { return a.x0 < x; });
                for (auto it = from; it != sp.end() && it->x0 < q.x1; ++it)
                    if (it->x1 > q.x0 && rank[size_t(it->k)] > mine) { late = true; break; }
            }
            if (late) f[b.g] = 1;
        }
    }
    // The box, in its own space, of what a display list draws: the union of its drawing commands' boxes (empty:
    // x0 > x1; everywhere when one of them has none). Kept per list.
    const std::array<float, 4>& inkOf(uint32_t dl, int depth) {
        static constexpr std::array<float, 4> kAll{-1e30f, -1e30f, 1e30f, 1e30f};
        if (dl >= pd_.dls.size() || depth > kListDepth) return kAll;
        if (inkMemo_.size() < pd_.dls.size()) inkMemo_.resize(pd_.dls.size());
        auto& m = inkMemo_[dl];
        if (m.first) return m.second;
        std::array<float, 4> u{1e30f, 1e30f, -1e30f, -1e30f};
        const DL& d = pd_.dls[dl];
        for (const Cmd& c : d.cmds) {
            if (c.op != Op::Path && c.op != Op::Instance && c.op != Op::Glyphs && c.op != Op::Image && c.op != Op::Shading)
                continue;
            Box b = d.box(c);
            if (!validBox(b.v)) { u = kAll; break; }
            if (c.op == Op::Instance && c.a < d.mats.size()) {
                const std::array<float, 4>& ib = inkOf(c.b, depth + 1);
                if (!(ib[0] <= ib[2])) continue;
                if (ib != kAll) {
                    const DevBox t = xfBox(d.mats[c.a], ib.data());
                    b.v[0] = std::max(b.v[0], t.x0), b.v[1] = std::max(b.v[1], t.y0);
                    b.v[2] = std::min(b.v[2], t.x1), b.v[3] = std::min(b.v[3], t.y1);
                    if (!(b.v[0] <= b.v[2] && b.v[1] <= b.v[3])) continue;
                }
            }
            u = {std::min(u[0], b.v[0]), std::min(u[1], b.v[1]), std::max(u[2], b.v[2]), std::max(u[3], b.v[3])};
        }
        m = {true, u};
        return m.second;
    }
    std::vector<std::pair<bool, std::array<float, 4>>> inkMemo_;

    // The device box of the ink of a run of glyphs (empty: x0 > x1), from their outlines' boxes.
    // each: when given, called with every glyph's box in the band instead (b is still the union).
    template <class Each = std::nullptr_t>
    bool glyphInkBox(const DL& d, const Cmd& c, const Mat& M, float b[4], Each&& each = nullptr) {
        uint32_t fi = c.b >> 16, n = c.b & 0xffff;
        if (fi >= pd_.fonts.size() || !pd_.fonts[fi] || !pd_.fonts[fi]->valid()) return false;
        if (size_t(c.c) + 1 > d.glyphPos.size()) return false;
        const FontProgram& fp = *pd_.fonts[fi];
        uint32_t mi;
        memcpy(&mi, &d.glyphPos[c.c], sizeof mi);
        if (mi >= d.mats.size()) return false;
        const Mat& R = d.mats[mi];
        const float* gp = d.glyphPos.data() + c.c + 1;
        const bool oneBaseline = c.flags & kOneBaseline;
        Mat RM{R.a * M.a + R.b * M.c, R.a * M.b + R.b * M.d, R.c * M.a + R.d * M.c, R.c * M.b + R.d * M.d, 0, 0};
        b[0] = b[1] = 1e30f;
        b[2] = b[3] = -1e30f;
        for (uint32_t i = 0; i < n; ++i) {
            float x = oneBaseline ? gp[1 + i] : gp[2 * i], y = oneBaseline ? gp[0] : gp[2 * i + 1];
            Pt o = xf(M, x, y);
            const GlyphOutline& g = fp.outline(d.glyphs[c.a + i]);
            if (g.verbs.empty()) continue;
            Mat G{RM.a, RM.b, RM.c, RM.d, o.x, o.y};
            float e[4] = {1e30f, 1e30f, -1e30f, -1e30f};
            for (int k = 0; k < 4; ++k) {
                const Pt q = xf(G, g.bbox[k & 1 ? 2 : 0], g.bbox[k & 2 ? 3 : 1]);
                if (!(q.x == q.x && q.y == q.y)) return false;
                e[0] = std::min(e[0], q.x); e[1] = std::min(e[1], q.y);
                e[2] = std::max(e[2], q.x); e[3] = std::max(e[3], q.y);
            }
            b[0] = std::min(b[0], e[0]); b[1] = std::min(b[1], e[1]);
            b[2] = std::max(b[2], e[2]); b[3] = std::max(b[3], e[3]);
            if constexpr (!std::is_same_v<std::decay_t<Each>, std::nullptr_t>)
                if (e[3] + 2 > float(Y0_) && e[1] - 2 < float(Y1_)) each(e, i);
        }
        return true;
    }

    // ---- shared edges ---------------------------------------------------------------------------------------
    // Coverage alone says how much of a pixel a shape covers, not where: two shapes meeting edge to edge, each
    // on half a pixel, leave a quarter of the backdrop showing, and a shape drawn twice comes out darker. With
    // sharedEdges, every edge is also point-sampled on an 8x8 grid per pixel, giving each partial shape a mask
    // of where it lies. A pixel touched by a second partial shape keeps up to kMaxRegions regions (samples,
    // exact area, colour); a new shape shares its exact coverage among the regions it meets, in proportion to
    // the samples it covers in each, so shapes side by side add up and a shape over itself adds nothing. A
    // pixel with one shape is exactly what the plain blend gives.
    static constexpr int kMaxRegions = 8;
    static constexpr int kCellCols = 128;                 // sample columns of a 16-px block
    static constexpr int kCellSize = 8 * kCellCols;       // winding deltas of one block of a pixel row
    struct Region { uint64_t m; uint32_t c; float a; };   // samples, colour, exact area
    struct Regions { uint32_t last; int n; Region g[kMaxRegions]; };  // last: the pixel as they left it
    bool sharedOpt_ = false, shared_ = false;
    bool combining_ = false;  // the shape being drawn is combined with the regions of the pixels it touches
    bool sampling_ = false;   // and its edges are sampled for its masks
    bool wantSamples(bool shaded) const {
        const int mk = clips_.back().mask;
        return shared_ && !shaded && mode_ == kBlendNormal && !grp_ && (mk < 0 || pool_[size_t(mk)].samples);
    }
    // In the textures of point-sampled groups: the samples the command being drawn covers in each partial texel,
    // or-ed in (0: not known), in rows laid out as base_'s. Not for shapes clipped by a mask or drawn wider than
    // they are, whose samples are not where their coverage is.
    uint64_t* maskOut_ = nullptr;
    bool maskSink_ = false;  // a texture band: its edges' samples are kept
    bool sinking() const { return maskOut_ && sampling_ && clips_.back().mask < 0 && !wideOp_; }
    void sinkMask(int r, int x, float cv, const uint64_t* m) {
        if (cv <= kMinCov || cv >= 1.f - kMinCov) return;
        maskOut_[size_t(Y0_ + r - baseY_) * size_t(rowStride_) + size_t(x)] |= ownSamples(m, cv);
    }
    // The share of a pixel inside both a clip (coverage cv, samples o) and its parent (byte pv, samples p): the
    // product where nothing is known of where they lie; by their samples, the smaller area for a clip repeating
    // its parent, about the product for two independent ones and nothing for two that miss each other.
    static uint8_t clipBoth(float cv, uint64_t o, uint8_t pv, uint64_t p) {
        const float pf = float(pv) * (1.f / 255.f);
        float v = std::min(1.f, cv) * pf;
        if (o && p)  // the smaller area, by the share of its samples inside the other
            v = std::min(std::min(1.f, cv), pf) * float(bitsSet(o & p)) /
                float(std::min(bitsSet(o), bitsSet(p)));
        return uint8_t(v * 255.f + 0.5f);
    }
    // The samples of a shape on a pixel by its coverage: all of them where it is whole, none known (0) where
    // its mask is missing or far from its area.
    static uint64_t ownSamples(const uint64_t* mask, float cv) {
        if (cv >= 1.f - kMinCov) return ~0ull;
        if (!mask) return 0;
        const int n = bitsSet(*mask);
        return n == 0 || std::fabs(float(n) / 64.f - cv) > 0.25f ? 0 : *mask;
    }
    bool wideOp_ = false;  // the shape being composited is drawn wider than it is: no usable samples
    bool perSub_ = false;  // thin stroke composited subpath by subpath (see the stroke setup)
    bool forceDense_ = false;  // a thin stroke whose subpaths come back over their pixels: always unioned exactly
    uint32_t subColor_ = 0;
    float subAlpha_ = 1.f;
    std::vector<int16_t> cells_;       // 8 sample rows x 128 columns per touched block, zero while free
    std::vector<uint16_t> touched_;    // per cell and sample row: the pixels whose columns hold a delta
    std::vector<int32_t> cellOf_;      // band row x block: index in cells_ / kCellSize, -1 none
    std::vector<int32_t> cellFree_;
    int cellBlocks_ = 0;               // blocks per band row
    std::vector<int32_t> regionOf_;    // band pixel: index in regions_, -1 none
    std::vector<int32_t> regionPix_;   // band pixels with regions
    std::vector<int32_t> rowRegions_;  // pixels with regions per band row
    std::vector<int32_t> blockRegions_;  // pixels with regions per 16-px block of a band row
    std::vector<Regions> regions_;
    std::vector<int32_t> regionFree_;

    // Fast path for chains of nested clips (fastpath/fast_clip_chain.h): set while the band draws a run the
    // detector accepted, and for each fill of it.
    fastpath::PendingSpans pending_;
public:
    const fastpath::ClipRings* rings_ = nullptr;  // fast path for chains of star-shaped clips (whole page)
private:
    std::vector<uint32_t*> ringRows_;
    std::vector<uint32_t> ringSrc_;
    std::vector<float> ringAcc_;
    std::vector<int> ringXs_;                         // the pixels of a row whose samples are wanted
    std::vector<uint32_t> ringSamples_;               // their 64 samples each
    std::vector<std::array<float, 5>> ringCross_;     // scratch
    // The settled run into the band's rows, through the clips in force: inside them as it is, on their edges as
    // the general path draws a fill there (combined by samples where it would be).
    void drawRings() {
        st.ringRows += uint64_t(H_);
        if (clips_.size() == 1) {
            ringRows_.resize(size_t(H_));
            for (int y = Y0_; y < Y1_; ++y) ringRows_[size_t(y - Y0_)] = rowAt(y);
            rings_->draw(Y0_, Y1_, ringRows_.data(), ringAcc_);
            return;
        }
        ensureMask(int(clips_.size()) - 1);
        const Clip& cl = clips_.back();
        ringSrc_.resize(size_t(H_) * size_t(W_));
        rings_->source(Y0_, Y1_, ringSrc_.data(), ringAcc_);
        mode_ = kBlendNormal;
        updateSimple();
        const MaskBuf* mb = cl.mask >= 0 ? &pool_[size_t(cl.mask)] : nullptr;
        const bool share = mb && mb->samples && shared_ && !grp_;
        const uint8_t* const un = unpremultiplyTable();
        for (int r = std::max(0, cl.y0 - Y0_); r < std::min(H_, cl.y1 - Y0_); ++r) {
            int x0 = std::max(0, cl.x0), x1 = std::min(W_, cl.x1);
            const MaskRow* mr = mb ? &mb->rows[size_t(r)] : nullptr;
            if (mr) x0 = std::max(x0, mr->z0), x1 = std::min(x1, mr->z1);
            uint32_t* p = rowAt(Y0_ + r);
            const uint32_t* src = &ringSrc_[size_t(r) * size_t(W_)];
            // Where the clip in force covers part of a pixel by known samples, the run's paint at those samples:
            // a ring's edge there goes by the same samples, as the run's fills would in the general path.
            ringXs_.clear();
            if (share)
                for (int x = x0; x < x1; ++x) {
                    const size_t k = size_t(r) * size_t(W_) + size_t(x);
                    if ((x < mr->f0 || x >= mr->f1) && mb->px[k] && mb->px[k] < 255 && mb->smp[k] && src[x] >> 24)
                        ringXs_.push_back(x);
                }
            ringSamples_.resize(ringXs_.size() * 64);
            rings_->samples(Y0_ + r, ringXs_.data(), ringXs_.size(), ringSamples_.data(), ringCross_);
            size_t nextS = 0;
            for (int x = x0; x < x1; ++x) {
                if (nextS < ringXs_.size() && ringXs_[nextS] == x) {
                    const uint32_t* cs = &ringSamples_[nextS++ * 64];
                    const bool edge = std::any_of(cs + 1, cs + 64, [&](uint32_t v) { return v != cs[0]; });
                    if (edge) {
                        const size_t k = size_t(r) * size_t(W_) + size_t(x);
                        const float mv = mb->px[k] / 255.f, all = float(bitsSet(mb->smp[k]));
                        for (uint64_t left = mb->smp[k]; left;) {  // the samples of each colour together
                            const uint32_t col = cs[std::countr_zero(left)];
                            uint64_t g = 0;
                            for (uint64_t t = left; t; t &= t - 1)
                                if (cs[std::countr_zero(t)] == col) g |= 1ull << std::countr_zero(t);
                            left &= ~g;
                            if (col >> 24) sharedPut(r, x, mv * float(bitsSet(g)) / all, &g, col, 1.f);
                        }
                        continue;
                    }
                }
                const size_t k = size_t(r) * size_t(W_) + size_t(x);
                const uint8_t mv = !mr || (x >= mr->f0 && x < mr->f1) ? 255 : mb->px[k];
                const uint32_t sv = src[x], sa = sv >> 24;
                if (!mv || !sa) continue;
                if (mv == 255 && sa == 255) {
                    p[x] = sv;
                    continue;
                }
                const uint8_t* u = un + size_t(sa) * 256;
                const uint32_t c = uint32_t(u[sv & 0xff]) | uint32_t(u[(sv >> 8) & 0xff]) << 8 | uint32_t(u[(sv >> 16) & 0xff]) << 16;
                if (share && sa == 255) {
                    const uint64_t e = mb->smp[k];
                    sharedPut(r, x, mv / 255.f, e ? &e : nullptr, c | 0xff000000u, 1.f);
                } else {
                    put(p[x], c, (sa / 255.f) * (mv / 255.f));
                }
            }
        }
    }
    bool inChain_ = false, chainFillNow_ = false;
    void putPending(int r, int x0, int x1, uint32_t c) { std::fill(rowAt(Y0_ + r) + x0, rowAt(Y0_ + r) + x1, c); }
    void flushPending() {
        pending_.flush([this](int r, int x0, int x1, uint32_t c) { putPending(r, x0, x1, c); });
    }
    void touchPending(int r, int x0, int x1) {
        pending_.touch(r, x0, x1, [this](int r2, int a, int b, uint32_t c) { putPending(r2, a, b, c); });
    }
    const uint64_t* blockMasks_ = nullptr;  // the 16 masks of the block being swept
    const uint64_t* pixMask_ = nullptr;     // the mask of the pixel being composited
    const uint64_t* spanMask_ = nullptr;    // the mask of every pixel of the span being composited
    static uint64_t runMask(const int* run, bool eo) {
        uint64_t m = 0;
        for (int k = 0; k < 8; ++k)
            if (eo ? (run[k] & 1) : run[k] != 0) m |= 0xffull << (8 * k);
        return m;
    }

    void startShared(int rows) {
        cellBlocks_ = (W_ + 2 + 15) / 16;  // as the sweep counts blocks: one past the width can be visited
        for (int32_t& c : cellOf_)
            if (c >= 0) {
                std::memset(&cells_[size_t(c) * kCellSize], 0, kCellSize * sizeof(int16_t));
                std::memset(&touched_[size_t(c) * 8], 0, 8 * sizeof(uint16_t));
                cellFree_.push_back(c);
                c = -1;
            }
        cellOf_.assign(size_t(cellBlocks_) * size_t(rows), -1);
        for (int32_t k : regionPix_) regionOf_[size_t(k)] = -1;
        regionPix_.clear();
        if (regionOf_.size() != size_t(W_) * size_t(rows)) regionOf_.assign(size_t(W_) * size_t(rows), -1);
        rowRegions_.assign(size_t(rows), 0);
        blockRegions_.assign(size_t(cellBlocks_) * size_t(rows), 0);
        regions_.clear();
        regionFree_.clear();
    }

    // The samples (k + 0.5) / 8 down each pixel row that the edge crosses: a winding delta at the first sample
    // column at or right of it.
    void sampleEdge(float x0, float y0, float x1, float y1, float ys, float ye, int dir) {
        const float dxdy = (x1 - x0) / (y1 - y0);
        const int k0 = ceilInt(ys * 8.f - 0.5f), k1 = ceilInt(ye * 8.f - 0.5f);
        const int16_t d = dir > 0 ? 1 : -1;
        const int cols = W_ * 8;
        const float colMax = float(cols);
        int lastRow = INT_MIN, rmn = INT_MAX, rmx = INT_MIN;
        int32_t* crow = nullptr;
        uint64_t* brow = nullptr;
        for (int k = std::max(k0, Y0_ * 8); k < std::min(k1, Y1_ * 8); ++k) {
            const float sy = (float(k) + 0.5f) * 0.125f;
            const float xx = x0 + (sy - y0) * dxdy;
            const float at = xx * 8.f - 0.5f;  // in sample columns; the first at or right of it takes the delta
            if (!(at < colMax)) continue;
            const int col = at <= 0 ? 0 : ceilInt(at);
            if (col >= cols) continue;  // right of every sample
            const int rr = (k >> 3) - Y0_;
            if (rr != lastRow) {
                lastRow = rr;
                crow = &cellOf_[size_t(rr) * size_t(cellBlocks_)];
                brow = &bits_[size_t(rr) * nw_];
                rmn = std::min(rmn, rr);
                rmx = std::max(rmx, rr);
            }
            const int bk = col >> 7;
            int32_t& c = crow[bk];
            if (c < 0) {
                if (!cellFree_.empty()) {
                    c = cellFree_.back();
                    cellFree_.pop_back();
                } else {
                    c = int32_t(cells_.size() / kCellSize);
                    cells_.resize(cells_.size() + kCellSize, 0);
                    touched_.resize(touched_.size() + 8, 0);
                }
            }
            cells_[size_t(c) * kCellSize + size_t(k & 7) * kCellCols + size_t(col & (kCellCols - 1))] += d;
            touched_[size_t(c) * 8 + size_t(k & 7)] |= uint16_t(1u << ((col & (kCellCols - 1)) >> 3));
            brow[size_t(bk >> 6)] |= 1ull << (bk & 63);
        }
        if (rmn <= rmx) {
            rmin_ = std::min(rmin_, rmn);
            rmax_ = std::max(rmax_, rmx);
        }
    }

    // The 8x8 masks of the 16 pixels of block blk in band row r (bit 8k + c: sample row k, column c), for the
    // partial pixels (others get 0); carries the windings along and leaves the block's cells zero and free.
    void blockMasks(int r, int blk, int bx0, const float* sums, bool eo, int* run, uint64_t* masks) {
        int32_t& cref = cellOf_[size_t(r) * size_t(cellBlocks_) + size_t(blk)];
        if (cref < 0) {  // no edge crossed a sample here: the windings hold across the block
            uint64_t all = 0;
            for (int k = 0; k < 8; ++k)
                if (eo ? (run[k] & 1) : run[k] != 0) all |= 0xffull << (8 * k);
            for (int i = 0; i < 16; ++i) {
                const float cv = coverage(sums[i], eo);
                masks[i] = bx0 + i < W_ && cv > kMinCov && cv < 1.f - kMinCov ? all : 0;
            }
            return;
        }
        int16_t* cell = &cells_[size_t(cref) * kCellSize];
        uint16_t* tch = &touched_[size_t(cref) * 8];
        unsigned partial = 0;  // the pixels whose masks are wanted
        for (int i = 0; i < 16; ++i) {
            masks[i] = 0;
            if (bx0 + i >= W_) continue;
            const float cv = coverage(sums[i], eo);
            if (cv > kMinCov && cv < 1.f - kMinCov) partial |= 1u << i;
        }
        // Row by row: the pixels an edge touched sample by sample, left to right; between them the winding holds,
        // so the pixels there are inside or out as a whole.
        for (int k = 0; k < 8; ++k) {
            const unsigned t = tch[k];
            tch[k] = 0;
            int w = run[k];
            unsigned in = 0;  // untouched pixels inside
            int from = 0;
            const uint64_t rowBits = 0xffull << (8 * k);
            for (unsigned v = t; v; v &= v - 1) {
                const int i = std::countr_zero(v);
                if (eo ? (w & 1) : w != 0) in |= ((1u << i) - 1) & ~((1u << from) - 1);
                int16_t* sp = cell + k * kCellCols + i * 8;
                uint64_t byte = 0;
                for (int c = 0; c < 8; ++c) {
                    w += sp[c];
                    byte |= uint64_t(eo ? (w & 1) != 0 : w != 0) << c;
                }
                std::memset(sp, 0, 16);
                masks[i] |= (byte << (8 * k)) & (uint64_t(0) - ((partial >> i) & 1));
                from = i + 1;
            }
            if (eo ? (w & 1) : w != 0) in |= 0xffffu & ~((1u << from) - 1);
            for (unsigned v = in & partial; v; v &= v - 1) masks[std::countr_zero(v)] |= rowBits;
            run[k] = w;
        }
        cellFree_.push_back(cref);
        cref = -1;
    }

    int32_t newRegions(size_t pi) {
        ++rowRegions_[pi / size_t(W_)];
        ++blockRegions_[pi / size_t(W_) * size_t(cellBlocks_) + pi % size_t(W_) / 16];
        regionPix_.push_back(int32_t(pi));
        if (!regionFree_.empty()) {
            const int32_t k = regionFree_.back();
            regionFree_.pop_back();
            return k;
        }
        regions_.emplace_back();
        return int32_t(regions_.size() - 1);
    }
    void dropRegions(size_t pi) {
        regionFree_.push_back(regionOf_[pi]);
        regionOf_[pi] = -1;
        --rowRegions_[pi / size_t(W_)];
        --blockRegions_[pi / size_t(W_) * size_t(cellBlocks_) + pi % size_t(W_) / 16];
    }
    static uint32_t mixRegions(const Region* g, int n) {
        float t[4] = {0, 0, 0, 0}, A = 0;
        for (int i = 0; i < n; ++i) {
            A += g[i].a;
            for (int k = 0; k < 4; ++k) t[k] += g[i].a * float((g[i].c >> (8 * k)) & 0xff);
        }
        uint32_t o = 0;
        for (int k = 0; k < 4; ++k) o |= uint32_t(std::clamp(t[k] / A + 0.5f, 0.f, 255.f)) << (8 * k);
        return o;
    }

    // One shape on pixel (r, x): exact coverage cv, mask of the samples it covers (null: none known).
    void sharedPut(int r, int x, float cv, const uint64_t* mask, uint32_t color, float alpha) {
        uint32_t& d = rowAt(Y0_ + r)[x];
        const size_t pi = size_t(r) * size_t(W_) + size_t(x);
        int32_t gi = regionOf_[pi];
        if (gi >= 0 && d != regions_[size_t(gi)].last) {  // painted since by other means: start over
            dropRegions(pi);
            gi = -1;
        }
        const bool full = cv >= 1.f - kMinCov;
        const bool opaque = alpha >= 0.996f && (color >> 24) == 255;
        if (wideOp_) mask = nullptr;
        // Nothing kept and nothing to keep: no regions here and a shape with no mask, or one that covers the whole
        // pixel (it would leave a single region, the plain blend, and drop it).
        if (gi < 0 && (cv >= 1.f || (mask == nullptr && !full))) {
            put(d, color, full && opaque ? alpha : alpha * cv);
            return;
        }
        uint64_t m = mask ? *mask : 0;
        bool known = mask != nullptr;
        if (known && !full) {  // a mask far from the exact area is no shape to go by
            const int nm = bitsSet(m);
            if (nm == 0 || std::fabs(float(nm) / 64.f - std::min(1.f, cv)) > 0.25f) known = false;
            else if (gi < 0) {  // the first shape on the pixel: what the general way below gives, more directly
                const float c = std::min(1.f, cv);
                const float tot = 1.f * float(nm) / float(64);
                const float ain = std::min(1.f, 1.f * float(nm) / float(64) * (c / tot));
                if (c - ain <= 1e-6f) {
                    uint32_t plain = d, cc = d;
                    put(plain, color, alpha * cv);
                    put(cc, color, alpha);
                    if (cc != d && ain > 1e-6f && 1.f - ain > 1e-6f) {
                        gi = newRegions(pi);
                        regionOf_[pi] = gi;
                        Regions& G = regions_[size_t(gi)];
                        G.n = 2;
                        G.g[0] = Region{m, cc, ain};
                        G.g[1] = Region{~m, d, 1.f - ain};
                        G.last = plain;
                    }
                    d = plain;
                    return;
                }
            }
        }
        if (full) {
            if (opaque) {  // covers everything below
                if (gi >= 0) dropRegions(pi);
                put(d, color, alpha);
                return;
            }
            known = true;
            m = ~0ull;
        }
        if (!known) {  // where it lies is unknown: over every region, by its coverage
            if (gi >= 0) {
                Regions& G = regions_[size_t(gi)];
                for (int i = 0; i < G.n; ++i) put(G.g[i].c, color, alpha * std::min(1.f, cv));
                d = mixRegions(G.g, G.n);
                G.last = d;
            } else {
                put(d, color, alpha * cv);
            }
            return;
        }
        const bool first = gi < 0;
        uint32_t plain = d;
        put(plain, color, alpha * cv);
        if (first) {
            gi = newRegions(pi);
            regionOf_[pi] = gi;
            Regions& G = regions_[size_t(gi)];
            G.n = 1;
            G.g[0] = Region{~0ull, d, 1.f};
        }
        Regions& G = regions_[size_t(gi)];
        const int n = G.n;
        const float c = std::min(1.f, cv);
        // Its area goes to the regions it meets, as the share of each region's samples it covers, scaled to c and
        // capped by each region's area.
        float tot = 0;
        for (int i = 0; i < n; ++i) {
            const int gc = bitsSet(G.g[i].m);
            if (gc) tot += G.g[i].a * float(bitsSet(G.g[i].m & m)) / float(gc);
        }
        const float scale = tot > 0 ? c / tot : 0.f;
        Region out[3 * kMaxRegions];
        bool hit[3 * kMaxRegions];
        int no = 0;
        float placed = 0;
        for (int i = 0; i < n; ++i) {
            const Region& g = G.g[i];
            const int in = bitsSet(g.m & m), gc = bitsSet(g.m);
            if (in == 0 || gc == 0 || scale == 0) {
                hit[no] = false;
                out[no++] = g;
                continue;
            }
            const float ain = std::min(g.a, g.a * float(in) / float(gc) * scale);
            placed += ain;
            uint32_t cc = g.c;
            put(cc, color, alpha);
            if (ain > 1e-6f) {
                hit[no] = true;
                out[no++] = Region{g.m & m, cc, ain};
            }
            if (g.a - ain > 1e-6f) {
                hit[no] = false;
                out[no++] = Region{g.m & ~m, g.c, g.a - ain};  // may own no sample
            }
        }
        // Area its samples could not place goes to the parts it missed, by their area: its ink is always c.
        const float rest = c - placed;
        if (rest > 1e-6f) {
            float pool = 0;
            for (int k = 0; k < no; ++k)
                if (!hit[k]) pool += out[k].a;
            if (pool > 1e-6f) {
                const float f = std::min(1.f, rest / pool);
                const int no0 = no;
                for (int k = 0; k < no0; ++k) {
                    if (hit[k]) continue;
                    const float t = out[k].a * f;
                    uint32_t cc = out[k].c;
                    put(cc, color, alpha);
                    hit[no] = true;
                    out[no++] = Region{0, cc, t};  // where exactly is unknown: no sample
                    out[k].a -= t;
                }
                int w = 0;
                for (int k = 0; k < no; ++k)
                    if (out[k].a > 1e-6f) out[w++] = out[k];
                no = w;
            }
        }
        // Regions of one colour merge; past kMaxRegions, the smallest folds into the closest colour.
        Region mg[3 * kMaxRegions];
        int nm = 0;
        for (int k = 0; k < no; ++k) {
            bool done = false;
            for (int h = 0; h < nm && !done; ++h)
                if (mg[h].c == out[k].c) {
                    mg[h].m |= out[k].m;
                    mg[h].a += out[k].a;
                    done = true;
                }
            if (!done) mg[nm++] = out[k];
        }
        while (nm > kMaxRegions) {
            int s0 = 0;
            for (int i = 1; i < nm; ++i)
                if (mg[i].a < mg[s0].a) s0 = i;
            int best = s0 == 0 ? 1 : 0, bd = INT_MAX;
            for (int i = 0; i < nm; ++i) {
                if (i == s0) continue;
                int dd = 0;
                for (int k = 0; k < 3; ++k) dd += std::abs(int((mg[i].c >> (8 * k)) & 0xff) - int((mg[s0].c >> (8 * k)) & 0xff));
                if (dd < bd) {
                    bd = dd;
                    best = i;
                }
            }
            mg[best].m |= mg[s0].m;
            mg[best].a += mg[s0].a;
            for (int i = s0; i + 1 < nm; ++i) mg[i] = mg[i + 1];
            --nm;
        }
        for (int i = 0; i < nm; ++i) G.g[i] = mg[i];
        G.n = nm;
        d = first ? plain : mixRegions(G.g, nm);  // one shape so far: exactly the plain blend
        if (nm == 1) {
            dropRegions(pi);
            return;
        }
        G.last = d;
    }
    float dotScale_ = 1.f;  // a widened thin stroke's dots: radius factor that keeps their area (see stroke)
    float vpx_ = 1.f;  // band pixels per device pixel, for the policies stated in pixels (tiles for averages)
    bool avgMode_ = false;                      // drawing a cell to average it: nested patterns by their average
    static constexpr ptrdiff_t kStackBudget = 256 * 1024;  // of the stack below stackTop_ that tiles may use
    static constexpr ptrdiff_t kDeepStack = 64 * 1024 * 1024;  // of the stack for tiles nested past that
    ptrdiff_t stackBudget_ = kStackBudget;
    bool stackSpent() const {
        return stackTop_ && stackTop_ - stackHere() > stackBudget_;  // the stack grows down on every target
    }
    std::map<uint32_t, uint32_t> avg_;          // average colour per tiling pattern (cacheRef)
    // device-space vertices of the lattice level last used by meshBuffer
    uint16_t latKey_ = 0;
    size_t latLevel_ = 0;
    Mat latM_;
    std::shared_ptr<const LatData> lat_;
    std::vector<std::pair<uint32_t, uint32_t>> triSpan_;
    std::vector<uint32_t> meshOrder_;  // fast path kFastLatticeMesh: this band's cells or triangles, in order
    std::vector<int> meshLeft_;        // and the pixels of each of its rows not yet written  // meshBuffer: the runs of triangles of this band
    static constexpr size_t kTriRunsFrom = 4096;  // triangles or cells of a mesh from which they go into strips
    // The runs of a mesh's free triangles per strip of device rows (LatData): once per (shading, transform),
    // shared by the bands of the page. Rows are bounded with a pixel to spare on each side, beyond the rows a
    // triangle can touch. Abandoned (no strips) when runs come to more than a quarter of the triangles.
    std::shared_ptr<const LatData> triangleRuns(const Shading& S, const Mat& dev, size_t ntri) {
        constexpr size_t kTriLevel = SIZE_MAX;  // the LatShare key of the triangle runs
        auto build = [&] {
            auto o = std::make_shared<LatData>();
            buildStripRuns(o->strips, ntri, pageH_, [&](size_t t, float& lo, float& hi) {
                lo = 1e30f, hi = -1e30f;
                bool finite = true;
                for (int k = 0; k < 3; ++k) {
                    const size_t v = t * 3 + size_t(k);
                    const float y = xf(dev, S.tri[v * 2], S.tri[v * 2 + 1]).y;
                    if (!std::isfinite(y)) finite = false;
                    lo = std::min(lo, y); hi = std::max(hi, y);
                }
                return finite;
            });
            return std::shared_ptr<const LatData>(std::move(o));
        };
        // A band on its own, or rows of unknown extent: every triangle is read.
        if (!latShare_ || pageH_ <= 0 || pageH_ == INT_MAX) return nullptr;
        std::lock_guard<std::mutex> lk(latShare_->mu);
        for (const LatShare::Entry& e : latShare_->entries)
            if (e.s == &S && e.lv == kTriLevel && memcmp(&e.m, &dev, sizeof(Mat)) == 0) return e.d;
        auto d = build();
        latShare_->entries.push_back({&S, kTriLevel, dev, d});
        if (latShare_->entries.size() > LatShare::kMax) latShare_->entries.erase(latShare_->entries.begin());
        return d;
    }

    // Device-space vertices of a lattice level and the y range of each strip of cells: computed once per
    // (shading, level, transform) and shared by the bands of the page (each band used to hold its own copy).
    std::shared_ptr<const LatData> latticeDev(const Shading& S, const Shading::Lattice& L, size_t lv, const Mat& dev) {
        auto build = [&] {
            auto o = std::make_shared<LatData>();
            o->dev.resize(L.xy.size());
            for (size_t k = 0; k + 1 < L.xy.size(); k += 2) {
                Pt q = xf(dev, L.xy[k], L.xy[k + 1]);
                o->dev[k] = q.x; o->dev[k + 1] = q.y;
            }
            o->rowY.assign(size_t(L.h > 1 ? L.h - 1 : 0) * 2, 0.f);
            for (int r = 0; r + 1 < L.h; ++r) {
                float lo = 1e30f, hi = -1e30f;
                for (int rr = r; rr <= r + 1; ++rr)
                    for (int i = 0; i < L.w; ++i) {
                        float y = o->dev[(size_t(rr) * size_t(L.w) + size_t(i)) * 2 + 1];
                        lo = std::min(lo, y); hi = std::max(hi, y);
                    }
                o->rowY[size_t(r) * 2] = lo; o->rowY[size_t(r) * 2 + 1] = hi;
            }
            // Cells by strip of rows: a lattice folded over itself has rows of cells reaching most of the page.
            const size_t cw = L.w > 1 ? size_t(L.w - 1) : 0, ch = L.h > 1 ? size_t(L.h - 1) : 0;
            if ((opt_.fastPaths & kFastLatticeMesh) && cw * ch >= kTriRunsFrom)
                buildStripRuns(o->strips, cw * ch, pageH_, [&](size_t k, float& lo, float& hi) {
                    const size_t r = k / cw, i = k % cw, a = r * size_t(L.w) + i;
                    const size_t v[4] = {a, a + 1, a + size_t(L.w), a + size_t(L.w) + 1};
                    lo = 1e30f, hi = -1e30f;
                    bool finite = true;
                    for (size_t q : v) {
                        const float y = o->dev[q * 2 + 1];
                        if (!std::isfinite(y)) finite = false;
                        lo = std::min(lo, y); hi = std::max(hi, y);
                    }
                    return finite;
                });
            return std::shared_ptr<const LatData>(std::move(o));
        };
        if (!latShare_) return build();
        std::lock_guard<std::mutex> lk(latShare_->mu);
        for (const LatShare::Entry& e : latShare_->entries)
            if (e.s == &S && e.lv == lv && memcmp(&e.m, &dev, sizeof(Mat)) == 0) return e.d;
        auto d = build();
        latShare_->entries.push_back({&S, lv, dev, d});
        if (latShare_->entries.size() > LatShare::kMax) latShare_->entries.erase(latShare_->entries.begin());
        return d;
    }

public:
    LatShare* latShare_ = nullptr;  // set by rasterize: lattice vertices shared across its bands
    BoxPlan* boxPlan_ = nullptr;
    EdgeShare* edgeShare_ = nullptr;  // set by rasterize: paths that repeat their edges (mergedEdges)
    NeedleShare* needleShare_ = nullptr;  // set by rasterize: needles of crossing-path fills (needleFill)
    DenseShare* denseShare_ = nullptr;  // set by rasterize: thin strokes' density, decided once for its bands
    StrokeLatShare* strokeLatShare_ = nullptr;  // set by rasterize: stroke lattices shared across its bands
    std::vector<double> cov_;                   // fast path kFastStrokeLattice: a band's coverage
#include "raster/fast_stroke_lattice.inc"
    ThinDenShare* thinDen_ = nullptr;  // the page's thin-stroke density (markThinDensity)
    PtShare* ptShare_ = nullptr;    // set by rasterize: textures of point-sampled groups shared across its bands
    const InstancePlan* instPlan_ = nullptr;  // set by rasterize: the page's tiles of small forms (tinyInstance)
    void planTiles(const Mat& M, InstancePlan& plan) {  // rasterize, before the bands
        plan.thin = thinImages();
        instPlan_ = &plan;
        planInstanceTiles(M, plan);
        instPlan_ = nullptr;
    }
    double pagePointLimit(const Mat& M) { return pointThreshold(M); }  // rasterize, before the bands
    int pageH_ = INT_MAX;           // rows of the page (tiles: of the tile), for the blocks of decisions
    // Set by rasterize: a local where the thread's work starts. Tiles drawn inside tiles recurse, and the
    // thread may have little stack (512 KB on Apple platforms).
    const char* stackTop_ = nullptr;

private:
    RasterOptions opt_;
    std::map<std::tuple<uint32_t, double, double, double, double>, Tile> tiles_;
    // Shape tiles (see knockShape): a band that draws a pattern cell for its shape alone paints every colour
    // opaque, from these copies of the paint and group tables, made once per owner.
    bool shapeOnly_ = false;
    DL::Vec<Paint> shapePaints_, shapeGlyphPaints_;
    std::vector<GroupInfo> shapeGroups_;
    uint32_t cacheRef(uint16_t ref) const { return ref | (shapeOnly_ ? 0x10000u : 0u); }
    // Turns a tile band into one that draws shapes: colours and groups at opacity 1.
    void drawShapes(Band& tb) {
        Band& o = cacheOwner();
        if (o.shapePaints_.empty() && !paints_->empty()) {
            o.shapePaints_.assign(paints_->begin(), paints_->end());
            for (Paint& q : o.shapePaints_) q.fill |= 0xff000000u, q.stroke |= 0xff000000u;
            o.shapeGlyphPaints_.assign(glyphPaints_->begin(), glyphPaints_->end());
            for (Paint& q : o.shapeGlyphPaints_) q.fill |= 0xff000000u, q.stroke |= 0xff000000u;
            o.shapeGroups_ = *groups_;
            for (GroupInfo& g : o.shapeGroups_) g.alpha = 1.f;
        }
        tb.shapeOnly_ = true;
        tb.paints_ = &o.shapePaints_;
        tb.glyphPaints_ = &o.shapeGlyphPaints_;
        tb.groups_ = &o.shapeGroups_;
    }
    std::vector<uint32_t> rowCols_;  // type 1 shading colours of one run
    const ShadeSampler* shade_ = nullptr;  // per-pixel colour for composite (shading patterns)
    ShadeSampler sampler_;
    std::vector<uint32_t> meshBuf_;
    uint16_t meshKey_ = 0;
    int meshY0_ = -1;
    Mat meshM_;
    std::vector<int32_t> cx0_, cx1_;  // axis-aligned image column tables
    struct AreaLine { int idx = -1; uint64_t used = 0; std::vector<uint16_t> v; };
    AreaLine areaLines_[4];               // imageAreaFast: lines reduced along x
    std::vector<rk::AreaTap> areaTaps_;
    std::vector<uint32_t> areaCols_;
    std::vector<uint16_t> cfx_;
    int nest_ = 0;
    std::vector<LayerState> layerStack_;
    std::vector<std::vector<uint32_t>> layerBufs_;
    std::vector<std::vector<MaskBuf>> poolCache_;
    std::vector<Clip> clips_;
    int pendingFrom_ = 1;  // clips below this index have their masks
    std::vector<MaskBuf> pool_;
    ClipLog clipLogs_[kClipLogs];  // see clipLog()
    uint64_t clipLogTick_ = 0;
    std::vector<Pt> poly_, dash_;
    int maxH_ = 32;
};

}  // namespace

Viewport fitViewport(const PageDL& pd, int rotate, int width, double zoom) {
    double x0 = pd.box[0], y0 = pd.box[1], x1 = pd.box[2], y1 = pd.box[3];
    double pw = x1 - x0, ph = y1 - y0;
    int rot = ((rotate % 360) + 360) % 360;
    bool swap = rot == 90 || rot == 270;
    double s = width / (swap ? ph : pw);
    Viewport v;
    v.w = width;
    v.h = int(std::lround(std::clamp((swap ? pw : ph) * s, -1e9, 1e9)));
    Mat m;
    switch (rot) {
        case 90: m = {0, s, s, 0, -y0 * s, -x0 * s}; break;    // px = (y - y0) s, py = (x - x0) s
        case 180: m = {-s, 0, 0, s, x1 * s, -y0 * s}; break;   // px = (x1 - x) s, py = (y - y0) s
        case 270: m = {0, -s, -s, 0, y1 * s, x1 * s}; break;   // px = (y1 - y) s, py = (x1 - x) s
        default: m = {s, 0, 0, -s, -x0 * s, y1 * s}; break;    // px = (x - x0) s, py = (y1 - y) s
    }
    if (zoom > 1) {
        double cx = v.w / 2.0, cy = v.h / 2.0;
        Mat z{zoom, 0, 0, zoom, cx - zoom * cx, cy - zoom * cy};
        m = m.mul(z);
    }
    v.m = m;
    return v;
}

// Grid cell of a coordinate already divided by the cell size (NaN and overflow safe).
static int cellOf(double v, int g) {
    if (!(v >= 0)) return 0;
    return v >= g - 1 ? g - 1 : int(v);
}

void buildIndex(const PageDL& pd, PageIndex& ix) {
    ix.x0 = pd.box[0]; ix.y0 = pd.box[1];
    ix.cw = std::max(1e-6, (pd.box[2] - pd.box[0]) / ix.g);
    ix.ch = std::max(1e-6, (pd.box[3] - pd.box[1]) / ix.g);
    ix.lazy_ = std::make_unique<PageIndex::Lazy>();
}

const PageIndex::Lists& PageIndex::lists(const PageDL& pd) const {
    std::call_once(lazy_->once, [&] {
        Lists l;
        fill(pd, l);
        lazy_->l = std::move(l);
    });
    return lazy_->l;
}

void PageIndex::fill(const PageDL& pd, Lists& l) const {
    const DL& d = pd.dls[0];
    l.from.assign(size_t(g) * g + 1, 0);
    l.popOf.assign(d.cmds.size(), 0);
    std::vector<uint32_t> open;
    struct Span { uint32_t cmd; uint16_t x0, x1, y0, y1; };  // the cells a command touches
    std::vector<Span> spans;
    for (uint32_t i = 0; i < d.cmds.size(); ++i) {
        const Cmd& c = d.cmds[i];
        if (c.op == Op::ClipPush) { l.clips.push_back(i); open.push_back(i); continue; }
        if (c.op == Op::ClipPop) {
            l.clips.push_back(i);
            if (!open.empty()) { l.popOf[open.back()] = i; open.pop_back(); }
            continue;
        }
        if (c.op != Op::Path && c.op != Op::Instance && c.op != Op::Glyphs && c.op != Op::Image && c.op != Op::Shading) continue;
        if (!validBox(d.box(c))) { l.always.push_back(i); continue; }
        // Strokes may extend beyond the bbox by half their width.
        float pad = ((c.op == Op::Path || c.op == Op::Glyphs) && (c.flags & kStroke)) ? pd.paints[c.paint].width * 0.5f * strokeReach(pd.paints[c.paint]) : 0.f;
        int cx0 = cellOf((d.box(c)[0] - pad - x0) / cw, g), cx1 = cellOf((d.box(c)[2] + pad - x0) / cw, g);
        int cy0 = cellOf((d.box(c)[1] - pad - y0) / ch, g), cy1 = cellOf((d.box(c)[3] + pad - y0) / ch, g);
        if (size_t(cx1 - cx0 + 1) * size_t(cy1 - cy0 + 1) * 4 > size_t(g) * size_t(g)) {  // a large part of the page
            l.always.push_back(i);
            continue;
        }
        spans.push_back({i, uint16_t(cx0), uint16_t(cx1), uint16_t(cy0), uint16_t(cy1)});
        for (int y = cy0; y <= cy1; ++y)
            for (int x = cx0; x <= cx1; ++x) ++l.from[size_t(y) * g + x];
    }
    // Counted, then placed: each count becomes where its cell ends, and filling from the last command back leaves it
    // where the cell starts.
    size_t total = 0;
    for (size_t& n : l.from) n = total += n;
    l.items.resize(total);
    for (size_t k = spans.size(); k-- > 0;)
        for (int y = spans[k].y0; y <= spans[k].y1; ++y)
            for (int x = spans[k].x0; x <= spans[k].x1; ++x) l.items[--l.from[size_t(y) * g + x]] = spans[k].cmd;
    for (uint32_t o : open) l.popOf[o] = uint32_t(d.cmds.size());  // unbalanced: runs to the end
}

// Commands possibly visible in the viewport, in painter's order; clip groups outside the view are skipped.
static bool queryIndex(const PageDL& pd, const PageIndex& ix, const Viewport& vp, std::vector<uint32_t>& out) {
    const Mat& m = vp.m;
    double det = m.a * m.d - m.b * m.c;
    Mat inv{m.d / det, -m.b / det, -m.c / det, m.a / det, (m.c * m.f - m.d * m.e) / det, (m.b * m.e - m.a * m.f) / det};
    float vb[4] = {0, 0, float(vp.w), float(vp.h)};
    DevBox pb = xfBox(inv, vb);  // viewport in page space
    // Margin for strokes and antialiasing: 2 device px in page units.
    double mg = 2.0 / std::max(1e-9, m.scale());
    if (!std::isfinite(pb.x0) || !std::isfinite(pb.x1) || !std::isfinite(pb.y0) || !std::isfinite(pb.y1)) return false;
    int cx0 = cellOf((pb.x0 - mg - ix.x0) / ix.cw, ix.g), cx1 = cellOf((pb.x1 + mg - ix.x0) / ix.cw, ix.g);
    int cy0 = cellOf((pb.y0 - mg - ix.y0) / ix.ch, ix.g), cy1 = cellOf((pb.y1 + mg - ix.y0) / ix.ch, ix.g);
    // Mostly-visible page: a linear walk is cheaper than gathering and sorting.
    if ((cx1 - cx0 + 1) * (cy1 - cy0 + 1) * 2 > ix.g * ix.g) return false;
    // The index is shared by every thread rendering the page: its lists, once made, are not written again.
    const PageIndex::Lists& l = ix.lists(pd);
    out.clear();
    for (int y = cy0; y <= cy1; ++y)
        for (int x = cx0; x <= cx1; ++x) {
            const size_t k = size_t(y) * ix.g + x;
            out.insert(out.end(), l.items.begin() + ptrdiff_t(l.from[k]), l.items.begin() + ptrdiff_t(l.from[k + 1]));
        }
    out.insert(out.end(), l.always.begin(), l.always.end());
    out.insert(out.end(), l.clips.begin(), l.clips.end());
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    // Drop clip groups whose clip path is outside the viewport: nothing inside them can be visible.
    const DL& d = pd.dls[0];
    size_t w = 0;
    for (size_t k = 0; k < out.size(); ++k) {
        uint32_t i = out[k];
        const Cmd& c = d.cmds[i];
        if (c.op == Op::ClipPush && validBox(d.box(c))) {
            DevBox b = xfBox(m, d.box(c));
            if (b.x1 <= 0 || b.x0 >= vp.w || b.y1 <= 0 || b.y0 >= vp.h) {
                uint32_t pop = l.popOf[i];
                while (k + 1 < out.size() && out[k + 1] <= pop) ++k;
                continue;
            }
        }
        out[w++] = i;
    }
    out.resize(w);
    return true;
}

namespace {

// Long-lived worker threads shared by all frames: creating threads per frame costs more than a small page.
class WorkerPool {
public:
    static WorkerPool& get() {
        static WorkerPool p;
        return p;
    }
    // Runs f(0) on the caller and f(1) .. f(n - 1) on workers; returns when all have finished. The first
    // exception any of them throws (out of memory) is thrown again on the caller once all have finished: the
    // workers use what is on the caller's stack, and a worker's exception would otherwise end the process.
    template <class F>
    void run(int n, F&& f) {
        if (n <= 1) { f(0); return; }
        std::mutex dm;
        std::condition_variable dcv;
        int left = n - 1;
        std::exception_ptr err;
        {
            std::lock_guard<std::mutex> lk(mu_);
            while (int(threads_.size()) < n - 1) threads_.emplace_back([this] { loop(); });
            for (int i = 1; i < n; ++i)
                q_.push_back([&, i, limit = ThreadLimit::current()] {
                    const ThreadLimit keep(limit);
                    std::exception_ptr e;
                    try {
                        f(i);
                    } catch (...) {
                        e = std::current_exception();
                    }
                    std::lock_guard<std::mutex> l2(dm);
                    if (e && !err) err = e;
                    if (--left == 0) dcv.notify_one();
                });
        }
        cv_.notify_all();
        std::exception_ptr own;
        try {
            f(0);
        } catch (...) {
            own = std::current_exception();
        }
        std::unique_lock<std::mutex> lk(dm);
        dcv.wait(lk, [&] { return left == 0; });
        if (own) std::rethrow_exception(own);
        if (err) std::rethrow_exception(err);
    }
    ~WorkerPool() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : threads_) t.join();
    }

private:
    void loop() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [&] { return stop_ || !q_.empty(); });
                if (q_.empty()) return;
                job = std::move(q_.front());
                q_.pop_front();
            }
            job();
        }
    }
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> q_;
    std::vector<std::thread> threads_;
    bool stop_ = false;
};

// Decodes of at least this many pixels are worth a thread of their own beside the pool (SideJob).
constexpr int64_t kSideDecodePx = int64_t(1) << 19;

// One job on a thread of its own, beside the pool, joined by finish() or when it goes out of scope. finish()
// throws again what the job threw (out of memory). A thread that cannot be started leaves the job to the caller.
// The job must not use WorkerPool: its workers may be waiting on what the job holds.
class SideJob {
public:
    template <class F>
    void start(const F& f) {
        try {
            t_ = std::thread([this, f, limit = ThreadLimit::current()] {
                const ThreadLimit keep(limit);
                try {
                    f();
                } catch (...) {
                    err_ = std::current_exception();
                }
            });
        } catch (const std::system_error&) {
            f();
        }
    }
    void finish() {
        if (t_.joinable()) t_.join();
        if (err_) std::rethrow_exception(std::exchange(err_, nullptr));
    }
    ~SideJob() {
        if (t_.joinable()) t_.join();
    }

private:
    std::thread t_;
    std::exception_ptr err_;
};

// The density of the page's thin strokes (Band::markThinDensity): their length per ThinDenShare::kCell-px cell,
// smoothed over 3 x 3 cells, as a share of the cell. Only strokes thinner than a pixel and wider than zero,
// in one piece and not of thousands of segments (those are judged on their own); curves by their control
// polygons. Summed on T threads, each over a share of the commands.
void buildThinDensity(const PageDL& pd, const DL::Vec<Paint>& paints, const Mat& M, int W, int H,
                      const RasterOptions& opt, int T, ThinDenShare& out) {
    constexpr int kCell = ThinDenShare::kCell;
    constexpr uint32_t kMaxVerbs = 4096;
    if (pd.dls.empty() || W <= 0 || H <= 0 || H > (1 << 20)) return;
    const DL& d = pd.dls[0];
    const float sc = float(M.scale());
    const int cols = (W + kCell - 1) / kCell, rows = (H + kCell - 1) / kCell;
    const float yhi = float(rows * kCell);
    const size_t n = d.cmds.size();
    const int parts = int(std::clamp<size_t>(n / 4096, 1, size_t(std::max(1, T))));
    std::vector<std::vector<float>> acc(static_cast<size_t>(parts));
    auto run = [&](int t) {
        PathScratch ps;
        std::vector<float>& a = acc[size_t(t)];
        for (size_t k = n * size_t(t) / size_t(parts), k1 = n * size_t(t + 1) / size_t(parts); k < k1; ++k) {
            const Cmd& c = d.cmds[k];
            if (c.op != Op::Path || !(c.flags & kStroke) || (c.flags & kChunked) || c.b >= kMaxVerbs ||
                c.paint >= paints.size() || !validBox(d.box(c)))
                continue;
            const Paint& p = paints[c.paint];
            if (!(p.stroke >> 24) || !(p.width * sc < 1.f) || p.width <= 0.f) continue;
            const DevBox b = xfBox(M, d.box(c));
            if (!(b.y1 >= 0 && b.y0 < yhi && b.x1 >= 0 && b.x0 < float(W)) || (b.x0 == b.x1 && b.y0 == b.y1) ||
                pd.hidden(c, opt.ocgHidden))
                continue;  // (a dot adds no length)
            if (a.empty()) a.assign(size_t(cols) * size_t(rows), 0.f);
            auto seg = [&](Pt u, Pt e) {  // in pieces of half a cell, each to the cell of its middle
                const float l = std::hypot(e.x - u.x, e.y - u.y);
                const int m = std::min(4096, int(l / (0.5f * kCell)) + 1);
                for (int i = 0; i < m; ++i) {
                    const float f = (i + 0.5f) / m, x = u.x + (e.x - u.x) * f, y = u.y + (e.y - u.y) * f;
                    if (!(x >= 0 && x < float(W) && y >= 0 && y < yhi)) continue;
                    a[size_t(int(y) / kCell) * size_t(cols) + size_t(int(x) / kCell)] += l / m;
                }
            };
            const PathData pdt = pathData(d, c, ps);
            const float* q = pdt.pts;
            Pt cur{0, 0}, start{0, 0};
            for (uint32_t i = 0; i < pdt.nv; ++i) {
                switch (Verb(pdt.verbs[i])) {
                    case Verb::Move: start = cur = xf(M, q[0], q[1]); q += 2; break;
                    case Verb::Line: { const Pt e = xf(M, q[0], q[1]); seg(cur, e); cur = e; q += 2; break; }
                    case Verb::Cubic: {
                        const Pt u = xf(M, q[0], q[1]), v = xf(M, q[2], q[3]), e = xf(M, q[4], q[5]);
                        seg(cur, u), seg(u, v), seg(v, e);
                        cur = e;
                        q += 6;
                        break;
                    }
                    case Verb::Close: seg(cur, start); cur = start; break;
                }
            }
        }
    };
    if (parts > 1) WorkerPool::get().run(parts, run);
    else run(0);
    std::vector<float>* sum = nullptr;
    for (auto& a : acc) {
        if (a.empty()) continue;
        if (!sum) { sum = &a; continue; }
        for (size_t i = 0; i < a.size(); ++i) (*sum)[i] += a[i];
    }
    if (!sum) return;
    out.den.assign(sum->size(), 0.f);
    const float norm = 1.f / (9.f * kCell * kCell);
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < cols; ++x) {
            float v = 0;
            for (int yy = std::max(0, y - 1); yy <= std::min(rows - 1, y + 1); ++yy)
                for (int xx = std::max(0, x - 1); xx <= std::min(cols - 1, x + 1); ++xx)
                    v += (*sum)[size_t(yy) * size_t(cols) + size_t(xx)];
            out.den[size_t(y) * size_t(cols) + size_t(x)] = v * norm;
        }
    out.cols = cols, out.rows = rows;
}

}  // namespace

static void rasterizeImpl(const PageDL& pd, const Viewport& vp, uint32_t* pixels, const RasterOptions& opt, RasterStats* st,
               const PageIndex* ix);
void rasterize(const PageDL& pd, const Viewport& vp, uint32_t* pixels, const RasterOptions& opt, RasterStats* st,
               const PageIndex* ix) {
    struct Use {  // the glyph cache keeps the masks this call may read
        GlyphCache* c;
        explicit Use(GlyphCache* g) : c(g) { if (c) c->impl_->enter(); }
        ~Use() { if (c) c->impl_->leave(); }
    } use(opt.glyphCache);
    if (opt.bandPixels <= 0 || vp.w <= 0 || opt.bandPixels / vp.w >= opt.bandH) return rasterizeImpl(pd, vp, pixels, opt, st, ix);
    RasterOptions o = opt;  // wide pages: shorter bands, so that the bands drawn at once share the caches better
    o.bandH = std::max(std::min(8, opt.bandH), opt.bandPixels / vp.w);
    rasterizeImpl(pd, vp, pixels, o, st, ix);
}
static void rasterizeImpl(const PageDL& pd, const Viewport& vp, uint32_t* pixels, const RasterOptions& opt, RasterStats* st,
               const PageIndex* ix) {
    using clk = std::chrono::steady_clock;
    auto t0 = clk::now();
    std::vector<int> starts;  // first row of each band, then vp.h
    for (int y = 0; y < vp.h; y = Band::bandEnd(y, opt.bandH, vp.h)) starts.push_back(y);
    const int nb = int(starts.size());
    starts.push_back(vp.h);
    auto bandOf = [&](float y) {  // the band holding row floor(y), clamped to the page
        if (!(y >= 0)) return 0;
        const int r = y < float(vp.h) ? int(y) : vp.h - 1;
        return int(std::upper_bound(starts.begin(), starts.end(), r) - starts.begin()) - 1;
    };
    std::vector<std::vector<uint32_t>> bins(static_cast<size_t>(nb));
    const DL& d = pd.dls[0];
    float sc = float(vp.m.scale());
    std::vector<uint32_t> visible;
    bool useIx = ix && queryIndex(pd, *ix, vp, visible);
    size_t ncand = useIx ? visible.size() : d.cmds.size();
    int T = std::max(1, opt.threads);
    // A few clip pushes and pops go to every band, as they come. Past that, binning only collects where they
    // are, and each band then gets only the clips around what it draws (below): rebuilding every band's list
    // costs more than a few clips do on pages of millions of commands.
    static constexpr size_t kFewClips = 16;
    auto binRange = [&](size_t from, size_t to, std::vector<std::vector<uint32_t>>& out, std::vector<uint32_t>& clipOps) {
        for (size_t k = from; k < to; ++k) {
            uint32_t i = useIx ? visible[k] : uint32_t(k);
            const Cmd& c = d.cmds[i];
            if (c.op == Op::ClipPush || c.op == Op::ClipPop) {
                clipOps.push_back(i);
                if (clipOps.size() <= kFewClips)
                    for (auto& b : out) b.push_back(i);
                continue;
            }
            if (c.op != Op::Path && c.op != Op::Instance && c.op != Op::Glyphs && c.op != Op::Image && c.op != Op::Shading) continue;
            if (pd.hidden(c, opt.ocgHidden)) continue;
            int b0 = 0, b1 = nb - 1;
            if (validBox(d.box(c))) {
                float pad = 2;
                if ((c.op == Op::Path || c.op == Op::Glyphs) && (c.flags & kStroke)) pad += std::max(pd.paints[c.paint].width * sc, 1.f) * 0.5f;
                DevBox bx = xfBox(vp.m, d.box(c));
                if (bx.x1 + pad <= 0 || bx.x0 - pad >= vp.w || bx.y1 + pad <= 0 || bx.y0 - pad >= vp.h) continue;
                if (!(pad < 1e7f)) pad = 1e7f;  // NaN / huge stroke widths
                const float f0 = bx.y0 - pad, f1 = bx.y1 + pad;
                if (f0 == f0 && f1 == f1) {  // NaN coordinates keep every band
                    b0 = bandOf(f0);
                    b1 = bandOf(f1);
                }
            }
            for (int b = b0; b <= b1; ++b) out[size_t(b)].push_back(i);
        }
    };
    // Long command lists are binned in consecutive pieces on several threads, and each band then takes the
    // pieces' lists in order: the same lists as one pass.
    static constexpr size_t kBinPiece = size_t(1) << 16;
    const size_t pieces = std::min<size_t>(size_t(T), ncand / kBinPiece);
    std::vector<uint32_t> clipOps;  // the clip pushes and pops among the candidates, in order
    if (pieces < 2) {
        binRange(0, ncand, bins, clipOps);
    } else {
        std::vector<std::vector<std::vector<uint32_t>>> part(pieces, std::vector<std::vector<uint32_t>>(size_t(nb)));
        std::vector<std::vector<uint32_t>> partClips(pieces);
        WorkerPool::get().run(int(pieces), [&](int t) {
            binRange(ncand * size_t(t) / pieces, ncand * size_t(t + 1) / pieces, part[size_t(t)], partClips[size_t(t)]);
        });
        for (auto& pc : partClips) clipOps.insert(clipOps.end(), pc.begin(), pc.end());
        std::atomic<int> nextBin{0};
        WorkerPool::get().run(int(pieces), [&](int) {
            for (int b; (b = nextBin.fetch_add(1)) < nb;) {
                size_t n = 0;
                for (auto& pc : part) n += pc[size_t(b)].size();
                std::vector<uint32_t>& out = bins[size_t(b)];
                out.reserve(n);
                for (auto& pc : part) {
                    out.insert(out.end(), pc[size_t(b)].begin(), pc[size_t(b)].end());
                    std::vector<uint32_t>().swap(pc[size_t(b)]);
                }
            }
        });
    }
    if (clipOps.size() > kFewClips) {
        // The clips as a tree: node 0 is the page, a push opens a child of the node it is in and its pop goes
        // back to the parent. A clip around nothing a band draws changes none of its pixels, and pages that clip
        // every line of text to a column as tall as the page would otherwise push and pop all of them in every
        // band. A command is drawn in the node open after the last clip push or pop before it.
        struct ClipNode {
            int32_t parent, depth;
            uint32_t push, pop;
        };
        std::vector<ClipNode> clipNodes{{-1, 0, 0, 0}};
        std::vector<int32_t> nodeAfter(clipOps.size());
        int32_t open = 0;
        for (size_t k = 0; k < clipOps.size(); ++k) {
            const uint32_t i = clipOps[k];
            if (d.cmds[i].op == Op::ClipPush) {
                clipNodes.push_back({open, clipNodes[size_t(open)].depth + 1, i, UINT32_MAX});
                open = int32_t(clipNodes.size() - 1);
            } else if (open) {  // a pop with no clip open changes nothing
                clipNodes[size_t(open)].pop = i;
                open = clipNodes[size_t(open)].parent;
            }
            nodeAfter[k] = open;
        }
        // Each band's commands with the clips they are drawn in: from one command to the next, the pops of the
        // clips left (innermost first) and the pushes of those entered (outermost first), in the page's order.
        auto withClips = [&](std::vector<uint32_t>& bin) {
            std::vector<uint32_t> out, down;
            out.reserve(bin.size() + 2);
            int32_t cur = 0;
            auto at = clipOps.begin();
            for (uint32_t i : bin) {
                if (at != clipOps.end() && *at <= i) at = std::upper_bound(at, clipOps.end(), i);  // a clip in between
                if (at != clipOps.begin() && at[-1] == i) continue;  // one binning put in every band: placed below
                const int32_t n = at == clipOps.begin() ? 0 : nodeAfter[size_t(at - clipOps.begin() - 1)];
                if (n != cur) {
                    int32_t a = cur, b = n;
                    down.clear();
                    while (clipNodes[size_t(a)].depth > clipNodes[size_t(b)].depth) {
                        out.push_back(clipNodes[size_t(a)].pop);
                        a = clipNodes[size_t(a)].parent;
                    }
                    while (clipNodes[size_t(b)].depth > clipNodes[size_t(a)].depth) {
                        down.push_back(clipNodes[size_t(b)].push);
                        b = clipNodes[size_t(b)].parent;
                    }
                    while (a != b) {
                        out.push_back(clipNodes[size_t(a)].pop);
                        a = clipNodes[size_t(a)].parent;
                        down.push_back(clipNodes[size_t(b)].push);
                        b = clipNodes[size_t(b)].parent;
                    }
                    out.insert(out.end(), down.rbegin(), down.rend());
                    cur = n;
                }
                out.push_back(i);
            }
            bin.swap(out);
        };
        std::atomic<int> nextBin{0};
        WorkerPool::get().run(std::min(T, nb), [&](int) {
            for (int b; (b = nextBin.fetch_add(1)) < nb;) withClips(bins[size_t(b)]);
        });
    }
    SideJob side;  // the page's largest decode, when large: beside the rest (joined after the bands)
    BoxPlan boxPlan;
    {   // Decode the visible images at the needed resolution, in parallel, before the bands: those of the page and
        // those of the forms and groups it draws, at the matrices the bands draw them at.
        struct LevelJob {
            ImageEntry* first;
            float second, u, v;  // need, and along the columns and the rows
            bool operator<(const LevelJob& o) const { return std::tie(first, second, u, v) < std::tie(o.first, o.second, o.u, o.v); }
        };
        std::vector<LevelJob> jobs;
        struct TileJob { ImageEntry* ie; int denom, tx0, ty0, tx1, ty1; };
        std::vector<TileJob> tjobs;
        auto boxed = [&](const ImageEntry* ie, const Mat& IM, BoxGrid& g) {  // kFastImageBox: as Band::image has it
            return (opt.fastPaths & kFastImageBox) && ie->boxable() && imageBoxGrid(IM, ie->w, ie->h, vp.w, vp.h, g);
        };
        std::vector<uint32_t> boxCmds;  // the images reduced so, and the lists that may hold some
        for (auto& bin : bins)
            for (uint32_t i : bin) {
                const Cmd& c = d.cmds[i];
                if (c.op == Op::Instance && (opt.fastPaths & kFastImageBox)) boxCmds.push_back(i);
                if (c.op != Op::Image || c.b >= pd.images.size() || !pd.images[c.b]) continue;
                ImageEntry* ie = opt.strictJpx ? pd.images[c.b]->strictJpx() : pd.images[c.b];
                Mat IM = d.mats[c.a].mul(vp.m);
                if (BoxGrid g; boxed(ie, IM, g)) {
                    boxCmds.push_back(i);
                    continue;
                }
                float need = float(std::max(std::hypot(IM.a, IM.b) / std::max(1, ie->w), std::hypot(IM.c, IM.d) / std::max(1, ie->h)));
                int denom = ie->denomFor(need);
                if (ie->tiledAt(denom)) {
                    float vr[4] = {0, 0, float(vp.w), float(vp.h)};
                    int tr[4];
                    if (visibleTiles(*ie, denom, IM, vr, tr)) tjobs.push_back({ie, denom, tr[0], tr[1], tr[2], tr[3]});
                } else {
                    float needU, needV;
                    axisNeeds(IM, *ie, needU, needV);
                    jobs.push_back({ie, need, needU, needV});
                }
            }
        // In the page's order, whatever bands they are in: it is the order each band draws them in.
        std::sort(boxCmds.begin(), boxCmds.end());
        boxCmds.erase(std::unique(boxCmds.begin(), boxCmds.end()), boxCmds.end());
        std::vector<ImageEntry*> bjobs;  // made before the bands: those the page draws itself
        size_t left = size_t(1) << 16;   // commands looked at inside lists; the images past them are reduced one by one
        auto inside = [&](auto& self, const Cmd& at, const Mat& M, int depth) -> void {
            if (at.b >= pd.dls.size() || depth > 8 || pd.hidden(at, opt.ocgHidden)) return;
            const DL& l = pd.dls[at.b];
            for (const Cmd& c : l.cmds) {
                if (left == 0) return;
                --left;
                if (c.op == Op::Instance) self(self, c, l.mats[c.a].mul(M), depth + 1);
                if (c.op != Op::Image || c.b >= pd.images.size() || !pd.images[c.b]) continue;
                ImageEntry* ie = opt.strictJpx ? pd.images[c.b]->strictJpx() : pd.images[c.b];
                if (BoxGrid g; boxed(ie, l.mats[c.a].mul(M), g)) boxPlan.add(ie, g);
            }
        };
        for (uint32_t i : boxCmds) {
            const Cmd& c = d.cmds[i];
            const Mat M = d.mats[c.a].mul(vp.m);
            if (c.op == Op::Instance) {  // made when a band first needs one: not all in lists are drawn
                inside(inside, c, M, 0);
                continue;
            }
            ImageEntry* ie = opt.strictJpx ? pd.images[c.b]->strictJpx() : pd.images[c.b];
            BoxGrid g;
            if (!boxed(ie, M, g)) continue;
            boxPlan.add(ie, g);
            if (!boxPlan.images.at(ie).page) boxPlan.images.at(ie).page = true, bjobs.push_back(ie);
        }
        boxPlan.share(opt.imageBoxBytes ? opt.imageBoxBytes : BoxPlan::kPageBytes, std::min(T, nb));
        // The images of the forms and groups the page draws, but for those reduced by the box fast path (above).
        auto image = [&](const DL& l, const Cmd& c, const Mat& M) {
            if (c.b >= pd.images.size() || !pd.images[c.b]) return;
            ImageEntry* ie = opt.strictJpx ? pd.images[c.b]->strictJpx() : pd.images[c.b];
            Mat IM = l.mats[c.a].mul(M);
            if (BoxGrid g; boxed(ie, IM, g)) return;
            float need = float(std::max(std::hypot(IM.a, IM.b) / std::max(1, ie->w), std::hypot(IM.c, IM.d) / std::max(1, ie->h)));
            int denom = ie->denomFor(need);
            if (ie->tiledAt(denom)) {
                float vr[4] = {0, 0, float(vp.w), float(vp.h)};
                int tr[4];
                if (visibleTiles(*ie, denom, IM, vr, tr)) tjobs.push_back({ie, denom, tr[0], tr[1], tr[2], tr[3]});
            } else {
                float needU, needV;
                axisNeeds(IM, *ie, needU, needV);
                jobs.push_back({ie, need, needU, needV});
            }
        };
        // Which lists draw an image, themselves or in a list they draw (memo: -1 unknown, 0 no, 1 yes).
        std::vector<int8_t> drawsImage(pd.dls.size(), -1);
        std::function<bool(uint32_t, int)> hasImage = [&](uint32_t k, int depth) -> bool {
            if (drawsImage[k] >= 0) return drawsImage[k] != 0;
            drawsImage[k] = 0;  // a list that draws itself draws nothing more
            bool yes = false;
            for (const Cmd& c : pd.dls[k].cmds)
                if ((c.op == Op::Image && c.b < pd.images.size() && pd.images[c.b]) ||
                    (c.op == Op::Instance && c.b < pd.dls.size() && depth < kRasterListDepth && hasImage(c.b, depth + 1))) {
                    yes = true;
                    break;
                }
            drawsImage[k] = int8_t(yes);
            return yes;
        };
        int budget = 1 << 14;  // lists walked: a form drawn thousands of times is left to the bands
        std::function<void(const DL&, const Cmd&, const Mat&, int)> list = [&](const DL& l, const Cmd& c, const Mat& M, int depth) {
            if (c.b >= pd.dls.size() || depth > kRasterListDepth || pd.hidden(c, opt.ocgHidden) || --budget < 0) return;
            if (validBox(l.box(c))) {
                const DevBox b = xfBox(M, l.box(c));
                if (b.y1 <= 0 || b.y0 >= float(vp.h) || b.x1 <= 0 || b.x0 >= float(vp.w)) return;
            }
            if (!hasImage(c.b, depth + 1)) return;
            const Mat M2 = l.mats[c.a].mul(M);
            const DL& sub = pd.dls[c.b];
            for (const Cmd& s : sub.cmds) {
                if (s.op == Op::Image && !pd.hidden(s, opt.ocgHidden)) image(sub, s, M2);
                else if (s.op == Op::Instance) list(sub, s, M2, depth + 1);
            }
        };
        std::vector<uint32_t> forms;  // each top-level form once, though several bands draw it
        for (auto& bin : bins)
            for (uint32_t i : bin)
                if (d.cmds[i].op == Op::Instance) forms.push_back(i);
        std::sort(forms.begin(), forms.end());
        forms.erase(std::unique(forms.begin(), forms.end()), forms.end());
        for (uint32_t i : forms) list(d, d.cmds[i], vp.m, 0);
        std::sort(tjobs.begin(), tjobs.end(), [](auto& a, auto& b) { return std::tie(a.ie, a.denom) < std::tie(b.ie, b.denom); });
        tjobs.erase(std::unique(tjobs.begin(), tjobs.end(), [](auto& a, auto& b) { return a.ie == b.ie && a.denom == b.denom; }), tjobs.end());
        // One job per decode: an image drawn at two sizes may need two. Of those asking for the same one, the
        // finest, which adds the halvings only when every band drawing it would.
        std::sort(jobs.begin(), jobs.end(), [](auto& a, auto& b) {
            const int da = a.first->denomFor(a.second), db = b.first->denomFor(b.second);
            return a.first != b.first ? a.first < b.first : da != db ? da < db : b < a;
        });
        jobs.erase(std::unique(jobs.begin(), jobs.end(), [](auto& a, auto& b) {
            return a.first == b.first && a.first->denomFor(a.second) == b.first->denomFor(b.second);
        }), jobs.end());
        // Largest first: the longest decode starts at once and the small ones fill the other threads.
        std::stable_sort(jobs.begin(), jobs.end(), [](auto& a, auto& b) {
            return int64_t(a.first->w) * a.first->h > int64_t(b.first->w) * b.first->h;
        });
        // The largest, when large, on a thread of its own: the other images and then the bands go on beside it,
        // and a band that draws it waits for it on the image's lock. A level holds the same pixels whoever makes
        // it and whenever; a decode that fails or is refused leaves the image unsupported for every band alike.
        // Its other sizes go with it: on the pool they would only wait for it. The tiles and the box levels stay
        // before the bands: those are made by region, and their pixels could depend on the region asked first.
        if (T > 1 && !jobs.empty() && int64_t(jobs[0].first->w) * jobs[0].first->h >= kSideDecodePx) {
            ImageEntry* const ie = jobs[0].first;
            const auto mine = std::stable_partition(jobs.begin(), jobs.end(), [&](const LevelJob& j) { return j.first == ie; });
            std::vector<LevelJob> own(jobs.begin(), mine);
            jobs.erase(jobs.begin(), mine);
            const uint32_t fast = opt.fastPaths;
            const std::atomic<bool>* const cancel = opt.cancel;
            side.start([own = std::move(own), fast, cancel] {
                for (const LevelJob& j : own) {
                    if (cancel && cancel->load(std::memory_order_relaxed)) break;
                    j.first->level(j.second, j.u, j.v, fast);
                }
            });
        }
        std::atomic<size_t> nj{0};
        size_t total = bjobs.size() + jobs.size() + tjobs.size();
        auto dec = [&] {
            for (size_t k; (k = nj.fetch_add(1)) < total;) {
                if (opt.cancel && opt.cancel->load(std::memory_order_relaxed)) break;
                if (k < bjobs.size()) {
                    BoxPlan::Image& im = boxPlan.images.at(bjobs[k]);
                    if (im.whole) boxPlan.make(bjobs[k], im, opt.fastPaths);
                    continue;
                }
                k -= bjobs.size();
                if (k < jobs.size()) jobs[k].first->level(jobs[k].second, jobs[k].u, jobs[k].v, opt.fastPaths);
                else { auto& t = tjobs[k - jobs.size()]; t.ie->decodeTiles(t.denom, t.tx0, t.ty0, t.tx1, t.ty1); }
            }
        };
        WorkerPool::get().run(std::min<int>(T, int(total)), [&](int) { dec(); });
    }
    // Costly type 1 shadings: their colours made on the GPU from the bottom of the page up while the bands
    // run from the top (the same colours either way).
    const Shading* shadings = opt.recolor ? opt.recolor->shadings.data() : pd.shadings.data();
    std::vector<ShadePlane> planes =
        Band::type1Planes(pd, shadings, opt.recolor ? opt.recolor->shadings.size() : pd.shadings.size(), vp, bins, opt);
    std::atomic<bool> gpuStop{false};
    std::thread gpuThread;
    if (!planes.empty()) gpuThread = std::thread([&] { Band::fillPlanes(planes, shadings, gpuStop); });
    auto t1 = clk::now();
    // Bands are taken largest first, so that the long ones start at once and the short ones fill the threads at
    // the end. Each band's pixels are its own: the order changes no pixel. A band is as large as its list or, on
    // pages of up to kWeighed commands with those of the forms placed in them, as what these draw in it: a form
    // is one command however much it holds.
    static constexpr size_t kWeighed = size_t(1) << 15;
    std::vector<double> weight(static_cast<size_t>(nb));
    for (int b = 0; b < nb; ++b) weight[size_t(b)] = double(bins[size_t(b)].size());
    if (T > 1 && nb > 2 && ncand <= kWeighed && pd.dls.size() > 1) {
        std::vector<double> sum(static_cast<size_t>(nb), 0.0);
        size_t left = kWeighed;
        auto weigh = [&](auto& self, const DL& l, const Mat& m, int depth, const uint32_t* some, size_t n, int top, int end) -> bool {
            if (n > left || depth > 16) return false;
            left -= n;
            for (size_t k = 0; k < n; ++k) {
                const Cmd& c = l.cmds[some ? some[k] : k];
                if (c.op != Op::Path && c.op != Op::Instance && c.op != Op::Glyphs && c.op != Op::Image && c.op != Op::Shading) continue;
                if (pd.hidden(c, opt.ocgHidden)) continue;
                int b0 = top, b1 = end;
                if (validBox(l.box(c))) {
                    const DevBox bx = xfBox(m, l.box(c));
                    if (bx.x1 <= 0 || bx.x0 >= float(vp.w) || bx.y1 <= 0 || bx.y0 >= float(vp.h)) continue;
                    b0 = std::max(b0, bandOf(bx.y0));
                    b1 = bx.y1 < float(vp.h) ? std::min(b1, bandOf(bx.y1)) : b1;
                    if (b0 > b1) continue;
                }
                double w = 8;
                if (c.op == Op::Instance) {
                    if (c.b >= pd.dls.size() || c.a >= l.mats.size()) continue;
                    const DL& sub = pd.dls[c.b];
                    if (!self(self, sub, l.mats[c.a].mul(m), depth + 1, nullptr, sub.cmds.size(), b0, b1)) return false;
                } else if (c.op == Op::Path) {
                    w += double(c.b) / double(b1 - b0 + 1);  // its pieces, spread over the bands it crosses
                } else if (c.op == Op::Glyphs) {
                    w += double(c.b & 0xffff);
                }
                for (int b = b0; b <= b1; ++b) sum[size_t(b)] += w;
            }
            return true;
        };
        if (weigh(weigh, d, vp.m, 0, useIx ? visible.data() : nullptr, ncand, 0, nb - 1)) weight = std::move(sum);
    }
    std::vector<int> order(static_cast<size_t>(nb));
    for (int b = 0; b < nb; ++b) order[size_t(b)] = b;
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return weight[size_t(a)] > weight[size_t(b)]; });
    std::atomic<int> next{0};
    std::vector<RasterStats> sts(static_cast<size_t>(T));
    LatShare latShare;
    NeedleShare needleShare;
    EdgeShare edgeShare;
    DenseShare denseShare;
    StrokeLatShare strokeLatShare;
    ThinDenShare thinDen;
    if (opt.thinFull && opt.thinDensity) buildThinDensity(pd, opt.recolor ? opt.recolor->paints : pd.paints, vp.m, vp.w, vp.h, opt, T, thinDen);
    PtShare ptShare;
    InstancePlan instPlan;
    int copyDepth = 0;
    std::vector<int32_t> firstCopy;
    {
        Band pre(pd, vp.w, opt.stride > 0 ? opt.stride : vp.w, pixels, opt);
        pre.pageH_ = vp.h;
        pre.ptShare_ = &ptShare;
        ptShare.limit = pre.pagePointLimit(vp.m);
        pre.planTiles(vp.m, instPlan);
        copyDepth = pre.pageCopyDepth(vp.m, firstCopy);
    }
    // Fast path for chains of nested star-shaped clips: settled once for the page, copied by each band.
    fastpath::ClipRings rings;
    const fastpath::ClipRings::Runner ringRun = [&](int n, const std::function<void(int)>& task) {
        std::atomic<int> nextTask{0};
        WorkerPool::get().run(std::min(T, n), [&](int) {
            for (int i; (i = nextTask.fetch_add(1)) < n;) task(i);
        });
    };
    const bool ringsOn = (opt.fastPaths & kFastClipRings) && planes.empty() &&
                         rings.build(pd, opt.recolor ? opt.recolor->paints : pd.paints, vp.m, vp.w, vp.h, opt.ocgHidden, &ringRun);
    auto work = [&](int t) {
        Band band(pd, vp.w, opt.stride > 0 ? opt.stride : vp.w, pixels, opt);
        band.rings_ = ringsOn ? &rings : nullptr;
        band.latShare_ = &latShare;
        band.boxPlan_ = &boxPlan;
        band.needleShare_ = &needleShare;
        band.edgeShare_ = &edgeShare;
        band.denseShare_ = &denseShare;
        band.strokeLatShare_ = &strokeLatShare;
        band.thinDen_ = &thinDen;
        band.ptShare_ = &ptShare;
        band.instPlan_ = &instPlan;
        band.copyDepth_ = copyDepth;
        band.firstCopy_ = &firstCopy;
        band.stackTop_ = stackHere();
        band.pageH_ = vp.h;
        band.planes_ = planes.empty() ? nullptr : &planes;
        const size_t stride = size_t(opt.stride > 0 ? opt.stride : vp.w);
        for (;;) {
            int k = next.fetch_add(1);
            if (k >= nb) break;
            const int b = order[size_t(k)];
            if (opt.background >> 24)  // the band's backdrop, then (not cancelled) its drawing
                for (int y = starts[size_t(b)]; y < starts[size_t(b) + 1]; ++y)
                    std::fill_n(pixels + size_t(y) * stride, vp.w, opt.background);
            if (opt.cancel && opt.cancel->load(std::memory_order_relaxed)) {
                if (opt.background >> 24) continue;  // every band still gets its backdrop
                break;
            }
            band.begin(starts[size_t(b)], starts[size_t(b) + 1]);
            band.runTop(bins[size_t(b)], vp.m);
        }
        sts[size_t(t)] = band.st;
    };
    WorkerPool::get().run(T, work);
    side.finish();
    if (gpuThread.joinable()) {
        gpuStop.store(true, std::memory_order_relaxed);
        gpuThread.join();
    }
    auto t2 = clk::now();
    if (st) {
        *st = {};
        st->imagePasses = boxPlan.passes;
        st->firstBand = nb > 0 ? order[0] : 0;
        for (auto& s : sts) {
            st->imagePasses += s.imagePasses;
            st->pathsDrawn += s.pathsDrawn; st->edges += s.edges; st->denseFills += s.denseFills; st->fastPointGroups += s.fastPointGroups;
            st->needleFills += s.needleFills;
            st->mergedFills += s.mergedFills;
            st->dropped |= s.dropped;
            for (int k = 0; k < 5; ++k) st->exactCells[k] += s.exactCells[k];
            st->exactSkipped += s.exactSkipped;
            st->tinyShapes += s.tinyShapes;
            st->problems |= s.problems;
            st->rowsDeferred += s.rowsDeferred; st->coverRows += s.coverRows; st->ringRows += s.ringRows; st->clipsMask += s.clipsMask; st->clipsRect += s.clipsRect; st->clipsReplayed += s.clipsReplayed; st->glyphsDrawn += s.glyphsDrawn; st->glyphHits += s.glyphHits; st->glyphMisses += s.glyphMisses; st->imagesDrawn += s.imagesDrawn; st->decDirect += s.decDirect; st->decHit += s.decHit; st->decMiss += s.decMiss;
        }
        st->binMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        st->rasterMs = std::chrono::duration<double, std::milli>(t2 - t1).count();
        st->cancelled = opt.cancel && opt.cancel->load(std::memory_order_relaxed);
    }
}

}  // namespace leyenda
