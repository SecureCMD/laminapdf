// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path for chains of nested star-shaped clips (kFastClipRings). A page that paints itself whole in one
// opaque colour, then clips and paints the whole page again in another colour, thousands of times without
// restoring the clip, shows rings: what a clip cuts off keeps the colour it had then. Drawn the general way each
// fill writes every pixel still open. Here the page is settled from the outside in.
//
// What is open is star-shaped around a point that lies inside every clip and sees all of its outline: along each
// ray from it the open part is one segment from the point to a front. The front is kept, by angular sector, as a
// polyline whose pieces remember the colour beyond them, the one that was open when the piece came to bound the
// open region. A clip only changes the front where its outline comes inside; there the old pieces are cut away
// and the clip's outline takes their place. The colour inside a piece is known when it is cut away (or at the end
// of the run): the colour difference across the piece is then integrated once, as the exact signed area to one
// side of it in every pixel row it crosses. Summed along the rows, these give every pixel the exact area of each
// ring in it. Fills between clips only change the current colour.
//
// The general path draws clip edges from coverage sampled per pixel; here edge pixels get the exact areas, and
// pixels inside a ring get the ring's colour, the same bytes as the general path. Anything that does not fit
// (an outline that is not star-shaped around the point, the point outside a clip, work beyond a budget) gives up
// before a pixel is written, and the general path draws the page.
#pragma once
#include <cstddef>
#include <array>
#include <cstdint>
#include <functional>
#include <vector>

#include "displaylist/display_list.h"

namespace leyenda::fastpath {

inline constexpr size_t kRingsMinClips = 64;

class ClipRings {
public:
    // Runs tasks 0..n-1, on any threads (the result does not depend on which).
    using Runner = std::function<void(int n, const std::function<void(int)>& task)>;
    // Looks for a run in the page's top-level list (one linear pass) and settles it for a w x h device view
    // through M. False when there is none, or it does not fit; then nothing is kept. run: null runs the tasks in
    // turn. workScale scales the work budget (tests).
    bool build(const PageDL& pd, const DL::Vec<Paint>& paints, const Mat& M, int w, int h,
               const std::vector<uint8_t>* ocgHidden, const Runner* run = nullptr, double workScale = 1.0);
    // The top-level commands [first, end) are drawn by draw(); after them the clip stack is as it was before.
    uint32_t first() const { return k0_; }
    uint32_t end() const { return kEnd_; }
    // Paints device rows y0..y1-1 (rows[i] is row y0 + i) over what they hold (no clip in force). acc: scratch.
    void draw(int y0, int y1, uint32_t* const* rows, std::vector<float>& acc) const;
    // The run's paint in rows y0..y1-1, premultiplied, its alpha the area it covers (w pixels per row).
    void source(int y0, int y1, uint32_t* out, std::vector<float>& acc) const;
    // The run's paint at the 8 x 8 samples of pixels xs[0..n-1] (ascending) of device row y, as the general path
    // places them in clip masks: bit 8k + c at (x + (c + 0.5) / 8, y + (k + 0.5) / 8). 64 ABGR values per pixel,
    // alpha 255 where the run paints the sample, 0 (all 0) where not. cross: scratch.
    void samples(int y, const int* xs, size_t n, uint32_t* out, std::vector<std::array<float, 5>>& cross) const;

    // What the detector or the settling found (diagnostic).
    size_t clips = 0, pieces = 0;
    int64_t work = 0;
    const char* declined = nullptr;

private:
    struct Piece {
        float x0, y0, x1, y1;
        uint32_t cin, cout;  // colours inside and beyond (indices into palette_; 0: nothing)
    };
    static constexpr int kStrip = 16;  // rows per strip
    uint64_t serial_ = 0;              // which build this is (for scratch kept between calls)
    void accumulate(const Piece& p, int r0, int r1, float* acc, size_t stride) const;
    std::vector<Piece> pieces_;
    std::vector<std::vector<uint32_t>> strips_;  // per strip: the pieces that cross its rows
    std::vector<float> palette_;                // 4 floats per colour: red, green, blue, 1 (colour 0: all 0)
    int w_ = 0, h_ = 0;
    uint32_t k0_ = 0, kEnd_ = 0;
};

}  // namespace leyenda::fastpath
