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
};

// The build of a level (null when this binary has none for it), the portable one, and the one to use: the
// highest level the CPU supports and the limit (cpu::setLimit) allows.
const Kernels* kernels(cpu::Level l);
const Kernels& portable();
const Kernels& best();

// Per-level builds (each defined only where its instruction set exists).
const Kernels* neonKernels();
const Kernels* sse41Kernels();
const Kernels* avx2Kernels();

}  // namespace leyenda::rk
