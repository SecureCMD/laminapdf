// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// A synthetic CMYK output profile for tests.
#pragma once
#include <lcms2.h>

#include <cstdint>
#include <vector>

namespace leyenda::test {

// A CMYK output profile (Lab PCS, a 9-node A2B0 table): ink darkens and tints; 'paper' is L* with no ink.
inline std::vector<uint8_t> cmykProfile(double paper, double tint) {
    cmsHPROFILE p = cmsCreateProfilePlaceholder(nullptr);
    cmsSetProfileVersion(p, 2.1);
    cmsSetDeviceClass(p, cmsSigOutputClass);
    cmsSetColorSpace(p, cmsSigCmykData);
    cmsSetPCS(p, cmsSigLabData);
    cmsWriteTag(p, cmsSigMediaWhitePointTag, cmsD50_XYZ());
    cmsStage* clut = cmsStageAllocCLut16bit(nullptr, 9, 4, 3, nullptr);
    double cargo[2] = {paper, tint};
    cmsStageSampleCLut16bit(
        clut,
        [](const cmsUInt16Number in[], cmsUInt16Number out[], void* d) -> cmsInt32Number {
            const double* q = static_cast<const double*>(d);
            const double c = in[0] / 65535.0, m = in[1] / 65535.0, y = in[2] / 65535.0, k = in[3] / 65535.0;
            const double L = q[0] * (1 - k) * (1 - 0.35 * c) * (1 - 0.45 * m) * (1 - 0.1 * y);
            const double a = q[1] * (m - 0.6 * c), b = q[1] * (y - 0.4 * c - 0.2 * m);
            out[0] = cmsUInt16Number(L / 100 * 65535 + 0.5);
            out[1] = cmsUInt16Number((a + 128) * 257 + 0.5);
            out[2] = cmsUInt16Number((b + 128) * 257 + 0.5);
            return 1;
        },
        cargo, 0);
    cmsPipeline* a2b = cmsPipelineAlloc(nullptr, 4, 3);
    cmsPipelineInsertStage(a2b, cmsAT_END, clut);
    cmsWriteTag(p, cmsSigAToB0Tag, a2b);
    cmsPipelineFree(a2b);
    cmsUInt32Number n = 0;
    cmsSaveProfileToMem(p, nullptr, &n);
    std::vector<uint8_t> out(n);
    cmsSaveProfileToMem(p, out.data(), &n);
    cmsCloseProfile(p);
    return out;
}

}  // namespace leyenda::test
