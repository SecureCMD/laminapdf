// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Display list: the immutable, resolution-independent result of interpreting a page.
#pragma once

#include <atomic>
#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "io/system_pages.h"
#include "syntax/document.h"

namespace leyenda {

class FontProgram;
class FontStore;
class ImageEntry;
class ImageStore;
class ColorStore;
class CmykGrid;

struct Mat {
    double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
    Mat mul(const Mat& m) const {  // this * m  (apply this first, then m)
        return {a * m.a + b * m.c,       a * m.b + b * m.d,       c * m.a + d * m.c,
                c * m.b + d * m.d,       e * m.a + f * m.c + m.e, e * m.b + f * m.d + m.f};
    }
    double scale() const {
        double det = a * d - b * c;
        return std::sqrt(std::abs(det));
    }
};

enum class Verb : uint8_t { Move, Line, Cubic, Close };

enum class Op : uint8_t { Path, ClipPush, ClipPop, Glyphs, Image, Shading, Instance };

enum : uint8_t {
    kFill = 1,
    kEvenOdd = 2,
    kStroke = 4,
    kClipEvenOdd = 8,
    kPatternFill = 16,
    kClipOpposite = 16,  // ClipPush: a clip whose pieces wind both ways side by side (fillWindsBothWays)
    kGroup = 32,     // Instance: transparency group (Cmd::paint = 1 + index into PageDL::groups, 0 = none)
    kSoftMask = 32,  // ClipPush: soft mask (Cmd::paint = index into PageDL::softMasks; no geometry)
    kStencil = 64,  // Image: ImageMask painted with the fill paint
    kClipJoin = 64,  // ClipPush: removed together with the clip below it (no q between them)
    kOpposite = 64,  // Path: a fill whose pieces wind both ways side by side (fillWindsBothWays)
    kChunked = 128,  // Path/Clip (compact): geometry split into subpath groups with bboxes
    kOneBaseline = 128,  // Glyphs: every glyph on one baseline; positions stored as [y, x0, x1, ...]
};

struct Paint {
    uint32_t fill = 0xff000000;    // ABGR
    uint32_t stroke = 0xff000000;  // ABGR
    float width = 1;               // in DL coordinate units; 0 = hairline
    float miter = 10;              // miter limit (ratio)
    uint8_t cap = 0, join = 0;     // PDF line cap / join style
    uint8_t blend = 0, pad = 0;    // BlendMode
    uint16_t dash = 0;             // 0 = solid, else 1 + index into PageDL::dashes
    uint16_t fillShade = 0, strokeShade = 0;  // shading pattern: 1 + index into PageDL::shadings (0 = colour)
    uint16_t pen = 0;  // stroke under a non-uniform transform: 1 + index into PageDL::pens (0 = round pen)
    bool operator==(const Paint& o) const {
        return fill == o.fill && stroke == o.stroke && width == o.width && miter == o.miter && cap == o.cap &&
               join == o.join && blend == o.blend && dash == o.dash && fillShade == o.fillShade &&
               strokeShade == o.strokeShade && pen == o.pen;
    }
};

// PDF blend modes (11.3.5), in the order of the specification's tables.
enum BlendMode : uint8_t {
    kBlendNormal, kBlendMultiply, kBlendScreen, kBlendOverlay, kBlendDarken, kBlendLighten, kBlendColorDodge,
    kBlendColorBurn, kBlendHardLight, kBlendSoftLight, kBlendDifference, kBlendExclusion,
    kBlendHue, kBlendSaturation, kBlendColor, kBlendLuminosity
};

// A shading (PDF 8.7.4.5), resolved for rendering: colours are final RGB (ABGR, alpha from the paint).
struct Shading {
    uint8_t type = 0;  // PDF ShadingType 1..7
    uint8_t extend0 = 0, extend1 = 0, hasBBox = 0, hasBackground = 0, useT = 0;
    uint32_t background = 0;  // ABGR (shading patterns only)
    Mat m;                    // shading space -> DL space
    float bbox[4] = {0, 0, 0, 0};
    float coords[6] = {0, 0, 0, 0, 0, 0};  // axial x0 y0 x1 y1 | radial x0 y0 r0 x1 y1 r1
    std::vector<uint32_t> lut;             // axial/radial and parametric meshes: colour at t in [0,1]
    // type 1 (function-based): the colour at a point of Domain, evaluated at every device pixel (fmat: domain
    // space -> shading space). A sampled grid would blur detail the function has at any zoom.
    struct Func {
        virtual ~Func() = default;
        // Points in double: a float would move them, and iterated functions answer differently a float ulp away.
        virtual uint32_t color(const double* in) const = 0;  // opaque ABGR; thread-safe
        // n points (x, y pairs) at once: lets the function work on several in lockstep.
        virtual void colors(const double* in, int n, uint32_t* out) const {
            for (int i = 0; i < n; ++i) out[i] = color(in + 2 * i);
        }
        // Rough work per point, in instructions.
        virtual double cost() const { return 1; }
        // colors() computed on the GPU, with exactly the same result; false when it cannot (out unspecified).
        virtual bool colorsAccel(const double* in, int n, uint32_t* out) const { return false; }
        // The function on a kGrid x kGrid grid over the domain, made on first use: each cell the mean of
        // K x K points in it, as a pixel covering the cell shows it (K up to kGridSub, as the function's cost
        // allows). Used where the whole domain covers no more pixels than that; one point per cell would
        // alias detail finer than a cell the same way wherever the shading is drawn.
        const uint32_t* grid(const float* dom) const {
            std::call_once(gridOnce_, [&] {
                constexpr int G = kGrid;
                int K = kGridSub;
                while (K > 1 && double(G) * G * K * K * cost() > kGridWork) K /= 2;
                const int N = G * K;
                std::vector<uint32_t> row(size_t(N) * K);
                std::vector<double> at2(size_t(2) * N * K);
                grid_.resize(size_t(G) * G);
                for (int y = 0; y < G; ++y) {
                    for (int sy = 0; sy < K; ++sy)
                        for (int x = 0; x < N; ++x) {
                            const size_t i = size_t(2) * (size_t(sy) * N + x);
                            at2[i] = dom[0] + (dom[1] - dom[0]) * (x + 0.5) / N;
                            at2[i + 1] = dom[2] + (dom[3] - dom[2]) * (y * K + sy + 0.5) / N;
                        }
                    colors(at2.data(), N * K, row.data());
                    for (int x = 0; x < G; ++x) {
                        uint32_t sum[3] = {0, 0, 0};
                        for (int sy = 0; sy < K; ++sy)
                            for (int sx = 0; sx < K; ++sx) {
                                const uint32_t c = row[size_t(sy) * N + x * K + sx];
                                for (int k = 0; k < 3; ++k) sum[k] += (c >> (8 * k)) & 0xff;
                            }
                        uint32_t o = 0xff000000u;
                        for (int k = 0; k < 3; ++k) o |= ((sum[k] + K * K / 2) / (K * K)) << (8 * k);
                        grid_[size_t(y) * G + x] = o;
                    }
                }
                // Summed areas of the cells, per channel, for the mean over a pixel that covers several.
                sat_.assign(size_t(G + 1) * (G + 1) * 3, 0);
                for (int y = 0; y < G; ++y)
                    for (int x = 0; x < G; ++x)
                        for (int k = 0; k < 3; ++k)
                            sat_[(size_t(y + 1) * (G + 1) + x + 1) * 3 + k] =
                                ((grid_[size_t(y) * G + x] >> (8 * k)) & 0xff) + sat_[(size_t(y) * (G + 1) + x + 1) * 3 + k] +
                                sat_[(size_t(y + 1) * (G + 1) + x) * 3 + k] - sat_[(size_t(y) * (G + 1) + x) * 3 + k];
            });
            return grid_.data();
        }
        // The mean of the grid over cells gx0..gx1-1, gy0..gy1-1 (after grid()).
        uint32_t gridMean(int gx0, int gy0, int gx1, int gy1) const {
            constexpr int G = kGrid;
            const uint32_t n = uint32_t((gx1 - gx0) * (gy1 - gy0));
            uint32_t o = 0xff000000u;
            for (int k = 0; k < 3; ++k) {
                const uint32_t v = sat_[(size_t(gy1) * (G + 1) + gx1) * 3 + k] - sat_[(size_t(gy0) * (G + 1) + gx1) * 3 + k] -
                                   sat_[(size_t(gy1) * (G + 1) + gx0) * 3 + k] + sat_[(size_t(gy0) * (G + 1) + gx0) * 3 + k];
                o |= ((v + n / 2) / n) << (8 * k);
            }
            return o;
        }

    private:
        mutable std::once_flag gridOnce_;
        mutable std::vector<uint32_t> grid_;
        mutable std::vector<uint32_t> sat_;
    };
    float domain[4] = {0, 1, 0, 1};
    Mat fmat;
    std::shared_ptr<const Func> func;
    static constexpr int kGrid = 64;     // Func::grid
    static constexpr int kGridSub = 8;   // points per cell side, averaged, at most
    static constexpr double kGridWork = double(1 << 26);  // the grid's budget, in Func::cost units
    // types 4-7: triangles in shading space (patches subdivided), 3 vertices each
    SysVec<float> tri;       // x, y per vertex
    SysVec<uint32_t> triC;   // colour per vertex (useT = 0)
    SysVec<float> triT;      // t in [0,1] per vertex (useT = 1, colour from lut)
    // type 5 (lattice): the vertex grid instead of triangles. lattice[0] is the full grid; each next level keeps
    // every second row and column (and the last ones), so a raster can pick the level whose cells are about a
    // pixel instead of drawing millions of sub-pixel triangles.
    struct Lattice {
        int w = 0, h = 0;
        SysVec<float> xy;       // w * h vertices, row by row
        SysVec<uint32_t> c;     // colour per vertex (useT = 0)
        SysVec<float> t;        // t per vertex (useT = 1)
    };
    std::vector<Lattice> lattice;
    float latBox[4] = {0, 0, 0, 0};  // bounds of the lattice vertices, shading space
    // type kTiling: tiling pattern. The cell is a sub-DL in pattern space (m: pattern space -> DL space),
    // clipped to bbox, repeated every xstep / ystep.
    static constexpr uint8_t kTiling = 32;
    uint32_t cell = 0;
    float xstep = 0, ystep = 0;
    // Patterns: the blend mode everything they paint is composited with; kMixedBlend: a cell with several.
    static constexpr uint8_t kMixedBlend = 255;
    uint8_t blend = kBlendNormal;
};

// Transparency group parameters of an Instance (alpha and blend mode in effect at the Do).
struct GroupInfo {
    float alpha = 1;
    uint8_t blend = kBlendNormal, isolated = 0, knockout = 0, pad = 0;
};

// Soft mask (ExtGState /SMask): the group's content is a sub-DL in the coordinates of the DL holding the
// ClipPush; the mask is its luminosity over the backdrop colour, or its alpha.
struct SoftMask {
    uint32_t dl = 0;
    uint8_t luminosity = 1;
    uint32_t backdrop = 0xff000000u;  // ABGR, luminosity masks
    std::vector<uint8_t> transfer;    // 256-entry /TR table, empty = identity
};

// Dash pattern in DL coordinate units (like Paint::width): even number of on/off lengths, sum > 0.
struct DashPattern {
    float phase = 0;
    std::vector<float> len;
    float period = 0;  // the sum of len
};

// How far a stroke reaches beyond its centre line, in units of the half width: miter joins up to
// the miter limit, square caps sqrt(2) at the corners.
// 'sharpest': the largest miter ratio the path's joins need (miterRatio), when known; beyond 100 the limit
// alone would make boxes needlessly large.
inline float strokeReach(const Paint& p, float sharpest = 0.f) {
    float r = p.cap == 2 ? 1.4143f : 1.f;
    return p.join == 0 ? std::max(r, std::min(p.miter, std::max(100.f, sharpest))) : r;
}

// The largest miter ratio (miter length / line width) among the joins of a path, from its points (curve control
// points give the tangents at their ends). 1 / sin(angle / 2) = 2 / |d1 + d2| for unit directions d1 into and d2
// out of the vertex, exact even for the sharpest turns.
inline float miterRatio(const uint8_t* verbs, size_t nv, const float* pts) {
    float worst = 1.f;
    std::vector<float> sub;  // the current subpath's distinct points, x y
    auto joins = [&](bool closed) {
        const size_t n = sub.size() / 2;
        if (n < 3 && !(closed && n >= 2)) return;
        auto at = [&](size_t i) { return std::pair<float, float>{sub[2 * (i % n)], sub[2 * (i % n) + 1]}; };
        const size_t first = closed ? 0 : 1, last = closed ? n : n - 1;
        for (size_t i = first; i < last; ++i) {
            auto [ax, ay] = at(i + n - 1);
            auto [px, py] = at(i);
            auto [bx, by] = at(i + 1);
            float d1x = px - ax, d1y = py - ay, d2x = bx - px, d2y = by - py;
            const float l1 = std::hypot(d1x, d1y), l2 = std::hypot(d2x, d2y);
            if (!(l1 > 0) || !(l2 > 0)) continue;
            const float s = std::hypot(d1x / l1 + d2x / l2, d1y / l1 + d2y / l2);
            worst = std::max(worst, s > 0 ? 2.f / s : 3.4e38f);
        }
    };
    size_t k = 0;
    auto add = [&](float x, float y) {
        const size_t n = sub.size();
        if (n >= 2 && sub[n - 2] == x && sub[n - 1] == y) return;
        sub.push_back(x);
        sub.push_back(y);
    };
    for (size_t i = 0; i < nv; ++i) {
        const Verb v = Verb(verbs[i]);
        if (v == Verb::Move) {
            joins(false);
            sub.clear();
            add(pts[2 * k], pts[2 * k + 1]);
            ++k;
        } else if (v == Verb::Line) {
            add(pts[2 * k], pts[2 * k + 1]);
            ++k;
        } else if (v == Verb::Cubic) {
            for (int j = 0; j < 3; ++j, ++k) add(pts[2 * k], pts[2 * k + 1]);
        } else {  // Close: back to the start, which joins too
            if (sub.size() >= 4 && sub[sub.size() - 2] == sub[0] && sub[sub.size() - 1] == sub[1]) {
                sub.pop_back();
                sub.pop_back();
            }
            joins(true);
            if (sub.size() >= 2) sub.resize(2);  // the next segment starts where the subpath did
            else sub.clear();
        }
    }
    joins(false);
    return worst;
}

struct PaintHash {
    size_t operator()(const Paint& p) const {
        uint64_t h = p.fill * 0x9E3779B97F4A7C15ull ^ p.stroke;
        uint32_t w;
        memcpy(&w, &p.width, 4);
        h ^= (uint64_t(w) << 17) ^ (uint64_t(p.cap | p.join << 4 | p.blend << 8) | uint64_t(p.dash) << 16) ^
             uint64_t(p.fillShade) << 40 ^ uint64_t(p.strokeShade) << 52 ^ uint64_t(p.pen) << 28;
        // Tables index by the low bits: mix the high ones down (fills differing in width alone would collide).
        h ^= h >> 33;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33;
        return size_t(h);
    }
};

// 28 bytes
struct Cmd {
    Op op;
    uint8_t flags;
    uint16_t ocg;     // optional content group index (0 = none)
    uint32_t paint;   // index into paints
    uint32_t a;       // Path/Clip: first verb    | Glyphs: first glyph | Image/Instance/Shading: matrix index
    uint32_t b;       // Path/Clip: verb count    | Glyphs: count | font<<16 | Instance: sub-DL index | Image: index in PageDL::images (or obj num)
    uint32_t c;       // Path/Clip: first point   | Glyphs: first float of the run in DL::glyphPos (see there)
    int16_t bb[4];    // bbox x0, y0, x1, y1 in the DL's box frame, rounded outwards (DL::box / DL::setBox)
};

struct Box {
    float v[4];
    operator const float*() const { return v; }
    float operator[](int i) const { return v[i]; }
};

struct CompactState;  // compaction in progress (compact.cpp)

// Path geometry has two encodings. Raw (as produced by the interpreter): Cmd.a = first verb in DL::verbs,
// Cmd.b = verb count, Cmd.c = first point in DL::pts. Compact (after compactDL): Cmd.a = byte offset in
// DL::geom, Cmd.b = verb count, Cmd.c = point count. Read paths through pathData() only.
struct DL {
    // Vectors that grow with the page: from the system, so reallocation leaves no retained blocks behind.
    template <class T>
    using Vec = SysVec<T>;
    Vec<Cmd> cmds;
    Vec<uint8_t> verbs;
    Vec<float> pts;  // x,y pairs
    Vec<uint8_t> geom;  // compact geometry: per path origin, verb runs, zigzag-varint point deltas
    float gq = 0;               // compact quantum (DL units); 0 = raw encoding
    bool gExactF = false;       // all coordinates < 2^24 quanta: float math is exact
    int32_t gox = 0, goy = 0;   // compact origin of the DL, in quanta
    // Box frame: command bboxes are int16 steps of fs around (fcx, fcy). Boxes beyond the frame are clamped
    // to it, so the frame must cover everything that can be viewed (page DL: page box with margin; forms: BBox).
    float fcx = 0, fcy = 0, fs = 32.f;
    // The union of the boxes given to setBox, unclamped (x0 > x1: none).
    mutable float ext[4] = {FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX};
    bool beyondFrame() const {  // some box given lies outside what the frame holds
        const float h = 32000.f * fs;
        return ext[0] <= ext[2] && (ext[0] < fcx - h || ext[2] > fcx + h || ext[1] < fcy - h || ext[3] > fcy + h);
    }
    // Compaction started while interpreting (compactPartial): paths of cmds before the state's mark are already
    // encoded there, the rest are raw. compactDL finishes it; until then gq stays 0 and the DL must not be drawn.
    std::shared_ptr<CompactState> cs;
    bool noPartial = false;  // coordinates beyond the early quantum: compacted at the end only
    // Names the raw verbs and points as they stand: unique among DLs, and new each time they are replaced or
    // emptied (offsets into them taken under an older name no longer hold). Points added keep it.
    struct RawName {
        uint64_t v = make();
        static uint64_t make() {
            static std::atomic<uint64_t> next{1};
            return next.fetch_add(1, std::memory_order_relaxed);
        }
        RawName() = default;
        RawName(const RawName&) : v(make()) {}  // a copy grows on its own
        RawName(RawName&& o) noexcept : v(o.v) { o.v = make(); }
        RawName& operator=(const RawName&) { v = make(); return *this; }
        RawName& operator=(RawName&& o) noexcept {
            v = o.v;
            o.v = make();
            return *this;
        }
        bool operator==(uint64_t x) const { return v == x; }
    };
    RawName raw;
    void rawReplaced() { raw.v = RawName::make(); }
    void setFrame(double x0, double y0, double x1, double y1) {
        double w = std::max(x1 - x0, y1 - y0);
        if (!(w > 0) || !std::isfinite(w)) return;
        // The step a power of two, the centre on a grid of 256 steps (moved by at most 128; the half width is at
        // most 32500 steps): boxes fall on the same absolute grid whatever the frame's size and place (within a
        // power of two), so content drawn with a larger page box around it is decided alike.
        const double step = std::ldexp(1.0, int(std::ceil(std::log2(std::max(w / 65000.0, 1e-7)))));
        const double g = 256 * step;
        const double cx = std::round((x0 + x1) * 0.5 / g) * g, cy = std::round((y0 + y1) * 0.5 / g) * g;
        if (!std::isfinite(cx) || !std::isfinite(cy)) return;
        fcx = float(cx); fcy = float(cy);
        fs = float(step);
    }
    void setBox(Cmd& c, float x0, float y0, float x1, float y1) const {
        if (!(x0 <= x1 && y0 <= y1)) { c.bb[0] = c.bb[1] = 32767; c.bb[2] = c.bb[3] = -32768; return; }
        if (std::isfinite(x0) && std::isfinite(y0) && std::isfinite(x1) && std::isfinite(y1)) {
            ext[0] = std::min(ext[0], x0); ext[1] = std::min(ext[1], y0);
            ext[2] = std::max(ext[2], x1); ext[3] = std::max(ext[3], y1);
        }
        auto q = [&](double t) { return int16_t(t == t ? std::clamp(t, -32768.0, 32767.0) : 0.0); };
        auto lo = [&](float v, float cc) { return q(std::floor((double(v) - cc) / fs) - 1); };
        auto hi = [&](float v, float cc) { return q(std::ceil((double(v) - cc) / fs) + 1); };
        c.bb[0] = lo(x0, fcx); c.bb[1] = lo(y0, fcy); c.bb[2] = hi(x1, fcx); c.bb[3] = hi(y1, fcy);
    }
    void setBox(Cmd& c, const float b[4]) const { setBox(c, b[0], b[1], b[2], b[3]); }
    Box box(const Cmd& c) const {
        return {{fcx + c.bb[0] * fs, fcy + c.bb[1] * fs, fcx + c.bb[2] * fs, fcy + c.bb[3] * fs}};
    }
    void growBox(Cmd& c, float by) const { growBoxIn(c, by, fs); }
    static void growBoxIn(Cmd& c, float by, float fs) {  // by >= 0, in DL units; fs: the DL's box step
        if (c.bb[0] > c.bb[2]) return;
        const float kf = std::ceil(by / fs);
        const int k = kf < 65536.f ? int(kf) : 65536;  // also NaN
        c.bb[0] = int16_t(std::max(-32768, c.bb[0] - k)); c.bb[1] = int16_t(std::max(-32768, c.bb[1] - k));
        c.bb[2] = int16_t(std::min(32767, c.bb[2] + k)); c.bb[3] = int16_t(std::min(32767, c.bb[3] + k));
    }
    // Per glyph run: the index of its matrix in mats (2x2 text->DL, no translation; the float's bits), then the
    // glyph origins in DL units: x0 y0 x1 y1 ..., or y x0 x1 ... when the run is flagged kOneBaseline.
    Vec<float> glyphPos;
    Vec<uint16_t> glyphs;   // glyph slots in the run's FontProgram (or raw codes without a FontStore)
    Vec<Mat> mats;
    // Memory in use: the vectors take system pages, where capacity beyond the size is never touched.
    size_t bytes() const {
        return cmds.size() * sizeof(Cmd) + verbs.size() + pts.size() * 4 + geom.size() + glyphPos.size() * 4 +
               glyphs.size() * 2 + mats.size() * sizeof(Mat);
    }
};

// Content left out because an engine limit was reached. Each limit is either far beyond real documents or
// protects against hostile input; when one is hit the page is still drawn, and these bits say what is missing.
enum Dropped : uint32_t {
    kDropMeshSize = 1,       // mesh shading larger than the vertex budget: the rest of the mesh
    kDropShadingCount = 2,   // more shadings/patterns on a page than the display list can index
    kDropDashCount = 4,      // more distinct dash patterns than the display list can index (drawn solid)
    kDropFormDepth = 8,      // form XObjects nested deeper than the limit
    kDropMaskDepth = 16,     // soft masks nested deeper than the limit
    kDropPatternDepth = 32,  // tiling patterns nested deeper than the limit
    kDropGroupDepth = 64,    // transparency groups nested deeper than the raster layer limit (composited flat)
    kDropContentSize = 128,  // page contents decoded past kMaxPageContent bytes in all: the rest of the contents
};
// Comma-separated names of the bits set in 'dropped'.
std::string droppedNames(uint32_t dropped);
// Content that damage in the file kept from being read completely: the page is drawn without it.
enum Problem : uint32_t {
    kProblemSyntax = 1,          // unknown operators or malformed tokens in a content stream
    kProblemResource = 2,        // a named resource (font, XObject, ExtGState, colour space, pattern, shading) missing
    kProblemStreamData = 4,      // a content stream's compressed data is damaged or cut short
    kProblemMissingContent = 8,  // a content stream of the page or of a form is missing
    kProblemImage = 16,          // an image that cannot be decoded
    kProblemFont = 32,           // an embedded font program that cannot be read (a substitute is used)
};

struct Stats {
    uint64_t paths = 0, segments = 0, curves = 0, clips = 0, glyphs = 0, images = 0, inlineImages = 0;
    uint64_t maskClips = 0;  // clips above a soft mask taken from the segments that pushed them (kFastMaskClips)
    uint64_t scanRuns = 0;   // operators the page thread scanned in runs (kFastScanRuns)
    uint64_t fillRuns = 0;   // polygons filled in runs by the segments' threads (kFastScanRuns)
    uint64_t instances = 0, forms = 0, shadings = 0, ops = 0, qOps = 0, annots = 0;
    uint64_t contentBytes = 0;
    uint64_t splitForms = 0;    // forms whose contents were read on several threads (kFastFormThreads)
    uint64_t contentSegs = 0;   // segments of the page's contents interpreted on other threads
    uint64_t splitMeshes = 0;   // meshes decoded on several threads (kFastMeshSplit)
    uint64_t tinyShapes = 0;    // paths read by the fast path for clouds of tiny shapes
    uint64_t dedupPaths = 0;    // paths sharing an identical compact encoding
    uint64_t chunkedPaths = 0;  // paths split into subpath groups
    double decodeMs = 0;
};

struct PageDL {
    std::vector<DL> dls;  // dls[0] = page; others = form sub-lists
    // Commands of dls[0] from this one on draw annotation appearances: they go over the page once it is on
    // its paper, as mature readers draw them.
    uint32_t annotFrom = UINT32_MAX;
    DL::Vec<Paint> paints;  // one per distinct paint: may number millions
    std::vector<DashPattern> dashes;        // indexed by Paint::dash - 1
    // Indexed by Paint::pen - 1: the linear part of the transform a line was stroked under, divided by its
    // scale (Mat::scale): the pen is a circle in user space, drawn through this map.
    std::vector<std::array<float, 4>> pens;
    std::vector<GroupInfo> groups;          // indexed by Instance Cmd::paint - 1
    std::vector<Shading> shadings;          // Shading cmd b / Paint fill|strokeShade - 1
    std::vector<SoftMask> softMasks;        // indexed by soft-mask ClipPush Cmd::paint
    std::vector<std::string> ocgNames;
    std::vector<uint8_t> ocgHidden;  // per OCG index - 1: hidden in the default configuration
    // Per OCG index - 1: the conditions for its content to be visible, all of which must hold (a group or
    // membership dictionary, and those of enclosing content).
    struct OcTerm {
        enum Policy : uint8_t { One, AnyOn, AllOn, AnyOff, AllOff } policy = One;
        std::vector<uint32_t> groups;  // object numbers of the optional content groups
        // A membership dictionary's visibility expression (/VE), in prefix order; when present it decides
        // instead of groups and policy.
        struct Ve {
            enum Op : uint8_t { Group, And, Or, Not } op = Group;
            uint16_t n = 0;      // operands of And/Or (Not has one)
            uint32_t group = 0;  // Group: the object number
        };
        std::vector<Ve> ve;
    };
    // Whether content under 'term' is visible, given which groups are on.
    template <class IsOn>
    static bool ocVisible(const OcTerm& t, IsOn&& on) {
        if (!t.ve.empty()) return veValue(t.ve, on);
        if (t.groups.empty()) return true;
        bool any = false, all = true;
        for (uint32_t g : t.groups) {
            const bool v = on(g);
            any |= v;
            all &= v;
        }
        return t.policy == OcTerm::AllOn    ? all
               : t.policy == OcTerm::AnyOff ? !all
               : t.policy == OcTerm::AllOff ? !any
                                            : any;
    }
    // The value of a visibility expression in prefix order, nested to any depth. Every group is asked once per
    // appearance, in order.
    template <class IsOn>
    static bool veValue(const std::vector<OcTerm::Ve>& v, IsOn& on) {
        struct Open {
            OcTerm::Ve::Op op;
            uint32_t left;  // operands still to come
            bool r;         // And/Or: the value so far
        };
        std::vector<Open> open;
        for (size_t at = 0; at < v.size();) {
            const OcTerm::Ve& x = v[at++];
            if (x.op != OcTerm::Ve::Group) {
                open.push_back({x.op, x.op == OcTerm::Ve::Not ? 1u : x.n, x.op == OcTerm::Ve::And});
                continue;
            }
            bool b = on(x.group);
            for (;;) {  // hand the value up to the operators it completes
                if (open.empty()) return b;
                Open& o = open.back();
                if (o.op == OcTerm::Ve::Not) {
                    b = !b;
                } else {
                    o.r = o.op == OcTerm::Ve::And ? o.r && b : o.r || b;
                    if (--o.left) break;
                    b = o.r;
                }
                open.pop_back();
            }
        }
        return true;  // not reached: a well-formed expression ends on its last group
    }
    std::vector<std::vector<OcTerm>> ocgTerms;
    // Overprint (11.7.4): whether it can change the page, that is whether some paint with overprint on (OP or op
    // true) leaves an ink that the page marks somewhere (inkLeaves, inkMarks: bits 0-3 process, the rest spots),
    // and the spot colorants the page
    // uses (Separation and DeviceN names other than the process ones, All and None), each with its process
    // equivalent at 256 tints (C, M, Y, K as 0..255), from its alternate space.
    bool overprint = false;
    uint64_t inkMarks = 0, inkLeaves = 0;
    // A blend mode other than Normal used where the blending colour space is CMYK (11.3.4): the page group's
    // or a transparency group's /CS. Such blending is done on the inks, which the separations give.
    bool cmykBlend = false;
    // The page group's blending space when it is an ICC-based CMYK one: its profile's grid, which converts the
    // separations, and the key of its profile (ColorStore::profileGrid, profileKey).
    std::shared_ptr<const CmykGrid> cmykBlendGrid;
    uint64_t cmykBlendKey = 0;
    // And one used where it is not (the page's default space, or an RGB or grey group's): the page then mixes
    // both, which the separations cannot, and is blended in colour throughout.
    bool rgbBlend = false;
    struct Spot {
        std::string name;
        std::vector<uint8_t> cmyk;  // 256 x 4
    };
    std::vector<Spot> spots;
    // With 'state' (per OCG index - 1, as from ocgState), else the default configuration.
    bool hidden(const Cmd& c, const std::vector<uint8_t>* state = nullptr) const {
        const std::vector<uint8_t>& h = state ? *state : ocgHidden;
        return c.ocg && c.ocg <= h.size() && h[c.ocg - 1];
    }
    // Hidden flags for every OCG index, given which groups are on.
    template <class IsOn>
    void ocgState(IsOn&& on, std::vector<uint8_t>& hiddenOut) const {
        hiddenOut.assign(ocgTerms.size(), 0);
        for (size_t i = 0; i < ocgTerms.size(); ++i)
            for (const OcTerm& t : ocgTerms[i])
                if (!ocVisible(t, on)) {
                    hiddenOut[i] = 1;
                    break;
                }
    }
    std::vector<std::shared_ptr<const FontProgram>> fonts;  // indexed by Glyphs cmd (b >> 16); null when no FontStore
    std::vector<ImageEntry*> images;        // indexed by Image cmd b; empty when no ImageStore
    // Marked-content ids of the page's own content: from command index first (in dls[0]), the id (-1: none).
    std::vector<std::pair<uint32_t, int32_t>> mcidRuns;
    int32_t mcidAt(uint32_t cmd) const {
        auto it = std::upper_bound(mcidRuns.begin(), mcidRuns.end(), cmd,
                                   [](uint32_t v, const std::pair<uint32_t, int32_t>& r) { return v < r.first; });
        return it == mcidRuns.begin() ? -1 : std::prev(it)->second;
    }
    Stats st;
    double box[4];
    uint32_t dropped = 0;   // Dropped bits
    uint32_t problems = 0;  // Problem bits
    size_t bytes() const {
        size_t b = paints.capacity() * sizeof(Paint);
        for (auto& q : dashes) b += sizeof(DashPattern) + q.len.capacity() * sizeof(float);
        for (auto& d : dls) b += d.bytes();
        return b;
    }
    // expanded segment count including form instances
    uint64_t expandedSegments(size_t dl = 0, int depth = 0) const;
};

// ---- path access (both encodings)
struct PathScratch {  // grows only; never zero-filled
    std::unique_ptr<uint8_t[]> verbs;
    std::unique_ptr<float[]> pts;
    uint32_t vcap = 0, pcap = 0;
    void reserve(uint32_t nv, uint32_t np) {
        if (nv > vcap) { vcap = std::max(nv, vcap * 2); verbs.reset(new uint8_t[vcap]); }
        if (np * 2 > pcap) { pcap = std::max(np * 2, pcap * 2); pts.reset(new float[pcap]); }
    }
};
struct PathData {
    const uint8_t* verbs;
    uint32_t nv;
    const float* pts;
};
PathData decodePath(const DL& d, const Cmd& c, PathScratch& s);
// Whether pieces of a fill wind both ways side by side: subpaths of opposite orientations whose boxes touch or
// overlap, neither inside a box of the other orientation (a hole inside an outline, or an outline inside a hole,
// is not such a piece). Past a bound on the box pairs compared, assumed so.
bool fillWindsBothWays(const uint8_t* verbs, uint32_t nv, const float* pts);
void decodePathInto(const DL& d, const Cmd& c, uint8_t* verbsOut, float* ptsOut);  // c.b verbs, 2*c.c floats
// Chunked paths: only the subpath groups whose device bbox (via M, grown by pad) meets view[x0,y0,x1,y1].
// Subpaths outside a band contribute nothing to it, for fills and strokes alike.
PathData decodePathCulled(const DL& d, const Cmd& c, PathScratch& s, const Mat& M, const float view[4], float pad);
inline PathData pathData(const DL& d, const Cmd& c, PathScratch& s) {
    if (d.gq == 0) return {d.verbs.data() + c.a, c.b, d.pts.data() + size_t(c.c) * 2};
    return decodePath(d, c, s);
}
// Re-encodes every DL of the page compactly (quantum 1/512 page unit, adapted to form instance scales);
// expands command bboxes by one quantum so culling stays conservative. Returns bytes before/after.
std::pair<size_t, size_t> compactDL(PageDL& pd);
// Encodes the raw paths added since the last call and reuses the raw buffers (page DL, while interpreting).
void compactPartial(DL& d);
// Waits for the batch compactPartial may be encoding on another thread (before the DL is read).
void compactSettle(DL& d);
// Paths encoded apart (on another thread) for the page DL, then appended to it in order. compactGrid gives the
// page DL's quantum and origin (false: it is not compacted while interpreting); compactPiece encodes the paths
// of a DL of raw paths with them (false: coordinates out of range); appendPiece appends the piece's commands
// (paints and glyphs already as the page's) after the page DL's (false, with nothing done: not possible).
struct CompactPiece {
    std::shared_ptr<CompactState> s;
    DL::Vec<Cmd> cmds;
};
bool compactGrid(DL& d, float& q, int32_t& ox, int32_t& oy);
bool compactPiece(const DL& d, float q, int32_t ox, int32_t oy, CompactPiece& out, bool shortPaths = false);
bool appendPiece(DL& d, CompactPiece& p);

}  // namespace leyenda
