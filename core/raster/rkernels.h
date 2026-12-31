// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The rasterizer's per-pixel kernels, with one build per CPU level. Every build writes exactly what the
// portable one writes; the level only changes the speed.
#pragma once
#include <cstdint>

#include "cpu/cpu.h"

namespace leyenda::rk {

// One device row of an axis-aligned image, sampled bilinearly with 8-bit fractions. Tables are indexed by the
// pixel's place in the row.
struct ImageRow {
    const uint32_t* r0;    // the two source rows (straight RGBA, alpha in the top byte)
    const uint32_t* r1;
    const int32_t* cx0;    // per pixel: the two source columns (cx0 < 0: the pixel is outside the image)
    const int32_t* cx1;
    const uint16_t* cfx;   // per pixel: the columns' fraction, 0 to 255
    uint32_t fy;           // the rows' fraction, 0 to 255
    uint32_t ga;           // constant alpha times 256
    const uint8_t* m;      // the clip mask of the row (nullptr: none)
    bool stencil;          // paint 'fill' with the image's alpha
    uint32_t fill;
    bool opaque = false;   // every sample opaque, ga 256, no mask, not a stencil: the samples replace the pixels
};

// One pixel of an image line reduced by area: three consecutive samples from 'first', weights in 1/256ths
// (at most 256 together). first < 0: the pixel is outside the image.
// An image drawn under a transform that is not axis-aligned, along one device row.
struct ImageSample {
    const uint32_t* src;   // the level's samples, straight RGBA, lw x lh, row 0 at the top
    int lw, lh;
    double u, v;           // the first pixel's centre in the image's unit square
    double du, dv;         // what each pixel to the right adds to u and v, one pixel at a time
    bool crisp;            // fractions sharpened by magU, magV where above 1 (an enlarged image, not interpolated)
    double magU, magV;
    float alpha;           // constant alpha
    const uint8_t* m;      // the clip mask from the first pixel (nullptr: none)
    bool stencil;          // colour 'fill' with the image's alpha
    uint32_t fill;
};

struct AreaTap {
    int32_t first;
    uint16_t w[3];
    uint16_t sum;
};

// An axial (type 2) or radial (type 3) shading as the rasterizer samples it at device points.
struct Gradient {
    double ia, ib, ic, id, ie, ifn;  // device -> shading space
    float bbox[4];
    float c[6];                      // axial x0 y0 x1 y1 | radial x0 y0 r0 x1 y1 r1
    float dx, dy, il2;               // axial: the axis and the inverse of its squared length
    float ra;                        // radial: dc.dc - dr^2
    const uint32_t* lut;             // 512 colours over t in [0, 1]
    uint32_t bg;                     // the colour where the shading does not extend
    int type;
    bool hasBBox, extend0, extend1;
};

struct Kernels {
    // Constant alpha a over n pixels of an opaque destination.
    void (*spanOpaque)(uint32_t* p, int n, uint32_t c, float a);
    // 16 pixels whose running winding sums are known: coverage, threshold, blend. False: not handled here
    // (the caller blends pixel by pixel).
    bool (*blockOpaque)(uint32_t* p, const float* sums, bool eo, uint32_t c, float alpha);
    // As spanOpaque under a clip mask m: pixel x gets alpha (a * m[x]) / 255, none where m[x] is 0.
    void (*spanMasked)(uint32_t* p, const uint8_t* m, int n, uint32_t c, float a);
    // As blockOpaque under a clip mask (16 bytes at m).
    bool (*blockMasked)(uint32_t* p, const uint8_t* m, const float* sums, bool eo, uint32_t c, float alpha);
    // One 16-px block of a clip mask from its running winding sums; q is the parent mask (nullptr: none).
    bool (*maskBlock)(uint8_t* o, const uint8_t* q, const float* sums, bool eo);
    // Running winding sums of one 16-px accumulator block, which it zeroes; returns the sum at its end.
    float (*prefix16)(float* row, float s, float* sums);
    // n pixels of an image row onto an opaque destination, normal blend.
    void (*imageRow)(uint32_t* p, int n, const ImageRow& s);
    // n pixels of a line reduced along it: o[4i + c] = the weighted sum of channel c of the pixel's three
    // samples of 'line' (0 where first < 0). premul: the colour channels premultiplied by alpha first,
    // (c a + 128 + ((c a + 128) >> 8)) >> 8.
    void (*areaLine)(uint16_t* o, int n, const AreaTap* t, const uint32_t* line, bool premul);
    // n pixels from three reduced lines: channel c of p[i] = (w0 a + w1 b + w2 c + 32768) >> 16 of their sums
    // (w0 + w1 + w2 <= 256), the four channels.
    void (*areaRow)(uint32_t* p, int n, const uint16_t* a, const uint16_t* b, const uint16_t* c, uint32_t w0,
                    uint32_t w1, uint32_t w2);
    // n pixels of a device row at y: o[i] = the colour of g at (x0 + i + 0.5, y), as gradPoint gives it (0 outside
    // its BBox).
    void (*gradRow)(uint32_t* o, int x0, int n, float y, const Gradient& g);
    // n pixels of an image row, as imagePixel gives them: col[i] and its alpha a[i] (both 0 where the pixel takes
    // nothing: outside the image, or alpha at most kMinCov).
    void (*sampleRow)(uint32_t* col, float* a, int n, const ImageSample& s);
};

// The build of a level (null when this binary has none for it), the portable one, and the one to use: the
// highest level the CPU supports and the limit (cpu::setLimit) allows.
const Kernels* kernels(cpu::Level l);
const Kernels& portable();
// The portable axial/radial row itself, one compiled function: a build that has no faster row of its own (32-bit
// ARM, whose NEON unit is compiled with other floating-point options) points at it, so that the two agree bit for bit.
void gradRowPortable(uint32_t* o, int x0, int n, float y, const Gradient& g);
void sampleRowPortable(uint32_t* col, float* a, int n, const ImageSample& s);
const Kernels& best();

// Per-level builds (each defined only where its instruction set exists).
const Kernels* neonKernels();
const Kernels* sse41Kernels();
const Kernels* avx2Kernels();

}  // namespace leyenda::rk
