// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CMYK profile grids: the nodes computed on several threads are the bytes lcms's own transform gives.
#include <lcms2.h>

#include <cstdint>
#include <vector>

#include "check.h"
#include "color/cmyk.h"
#include "color/color.h"

using namespace leyenda;

namespace {

// A CMYK output profile (Lab PCS, a 9-node A2B0 table): ink darkens and tints; 'paper' is L* with no ink.
std::vector<uint8_t> cmykProfile(double paper, double tint) {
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

}  // namespace

TEST_CASE("color: CMYK profile grids made on several threads are the bytes of lcms's transform") {
    // White, off-white and grey paper (lcms makes the no-ink node white) and near-black paper (too far off:
    // left as it is).
    for (double paper : {100.0, 96.0, 8.0, 1.0}) {
        const std::vector<uint8_t> icc = cmykProfile(paper, 70);
        std::vector<uint8_t> a(CmykGrid::kBytes, 1), b(CmykGrid::kBytes, 2);
        CHECK(color_detail::cmykProfileNodes(icc.data(), icc.size(), a.data(), false));
        CHECK(color_detail::cmykProfileNodes(icc.data(), icc.size(), b.data(), true));
        size_t diff = 0;
        for (size_t i = 0; i < a.size(); ++i) diff += a[i] != b[i];
        CHECK(diff == 0);
        CHECK((paper > 2) == (a[0] == 255 && a[1] == 255 && a[2] == 255));  // the no-ink node
    }
    const uint8_t junk[200] = {1, 2, 3};
    std::vector<uint8_t> n(CmykGrid::kBytes);
    CHECK(!color_detail::cmykProfileNodes(junk, sizeof junk, n.data(), true));
    CHECK(!color_detail::cmykProfileKeyNodes(junk, sizeof junk, n.data()));
}

TEST_CASE("color: a profile grid's K axis made alone is the same bytes, and gray takes it until the grid is made") {
    for (double paper : {100.0, 96.0, 8.0, 1.0}) {
        const auto icc = std::make_shared<std::vector<uint8_t>>(cmykProfile(paper, 70));
        std::vector<uint8_t> all(CmykGrid::kBytes);
        uint8_t key[CmykGrid::kN * 3];
        CHECK(color_detail::cmykProfileNodes(icc->data(), icc->size(), all.data(), true));
        CHECK(color_detail::cmykProfileKeyNodes(icc->data(), icc->size(), key));
        CHECK(std::equal(key, key + sizeof key, all.begin()));  // K fastest: the first 17 nodes
        int wholeBuilds = 0;
        auto g = CmykGrid::deferred(
            [&](uint8_t* nodes) { ++wholeBuilds; return color_detail::cmykProfileNodes(icc->data(), icc->size(), nodes, true); },
            [&](uint8_t* k) { return color_detail::cmykProfileKeyNodes(icc->data(), icc->size(), k); });
        const CmykGrid whole(all.data());
        std::vector<uint32_t> before;
        for (uint32_t k = 0; k < 256; ++k) before.push_back(g->toRGBA(0, 0, 0, k));
        CHECK(wholeBuilds == 0);  // gray alone: no grid
        CHECK(g->toRGBA(10, 0, 0, 7) == whole.toRGBA(10, 0, 0, 7));
        CHECK(wholeBuilds == 1);
        for (uint32_t k = 0; k < 256; ++k) {
            CHECK(before[k] == whole.toRGBA(0, 0, 0, k));
            CHECK(g->toRGBA(0, 0, 0, k) == before[k]);
        }
    }
}
