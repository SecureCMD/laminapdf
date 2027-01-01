// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The portable build of the rasterizer kernels and the choice among the builds.
#include "raster/rkernels.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>

namespace leyenda::rk {
namespace {
#include "raster/rkernels_scalar.inc"

void spanOpaque(uint32_t* p, int n, uint32_t c, float a) { spanOpaqueTail(p, 0, n, c, a); }
bool blockOpaque(uint32_t*, const float*, bool, uint32_t, float) { return false; }
void spanMasked(uint32_t* p, const uint8_t* m, int n, uint32_t c, float a) { spanMaskedTail(p, m, 0, n, c, a); }
bool blockMasked(uint32_t*, const uint8_t*, const float*, bool, uint32_t, float) { return false; }
bool maskBlock(uint8_t*, const uint8_t*, const float*, bool) { return false; }

void imageRow(uint32_t* p, int n, const ImageRow& s) { imageRowTail(p, 0, n, s); }
void areaLine(uint16_t* o, int n, const AreaTap* t, const uint32_t* line, bool premul) {
    areaLineTail(o, 0, n, t, line, premul);
}
void areaRow(uint32_t* p, int n, const uint16_t* a, const uint16_t* b, const uint16_t* c, uint32_t w0, uint32_t w1,
             uint32_t w2) {
    areaRowTail(p, 0, n, a, b, c, w0, w1, w2);
}

const Kernels kPortable{spanOpaque, blockOpaque, spanMasked, blockMasked, maskBlock, prefix16Scalar, imageRow,
                        areaLine, areaRow, gradRowPortable, sampleRowPortable};

}  // namespace

void gradRowPortable(uint32_t* o, int x0, int n, float y, const Gradient& g) { gradRowTail(o, x0, 0, n, y, g); }
void sampleRowPortable(uint32_t* col, float* a, int n, const ImageSample& s) {
    sampleRowTail(col, a, 0, n, s.u, s.v, s);
}

const Kernels& portable() { return kPortable; }

const Kernels* kernels(cpu::Level l) {
    switch (l) {
        case cpu::kScalar: return &kPortable;
        case cpu::kNeon: return neonKernels();
        case cpu::kSse41: return sse41Kernels();
        case cpu::kAvx2: return avx2Kernels();
        case cpu::kAvx512: return nullptr;  // no gain measured over AVX2: AVX-512 CPUs run the AVX2 build
    }
    return nullptr;
}

const Kernels& best() {
    for (cpu::Level l : {cpu::kAvx2, cpu::kSse41, cpu::kNeon})
        if (l <= cpu::ceiling(cpu::Kernel::kRaster) && cpu::supports(l))
            if (const Kernels* k = kernels(l)) return *k;
    return kPortable;
}

}  // namespace leyenda::rk
