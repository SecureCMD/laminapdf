// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "fastpath/fast_clip_chain.h"

namespace leyenda::fastpath {

bool chainFill(const PageDL& pd, const Cmd& c) {
    if (c.op != Op::Path || !(c.flags & kFill) || (c.flags & (kStroke | kPatternFill))) return false;
    if (c.paint >= pd.paints.size()) return false;
    const Paint& p = pd.paints[c.paint];
    return !p.fillShade && (p.fill >> 24) == 255 && p.blend == kBlendNormal;
}

size_t clipChainEnd(const PageDL& pd, const std::vector<uint32_t>& bin, size_t k, size_t* stop) {
    const DL& d = pd.dls[0];
    size_t pushes = 0, fills = 0, i = k;
    for (; i < bin.size(); ++i) {
        const Cmd& c = d.cmds[bin[i]];
        if (c.op == Op::ClipPush && !(c.flags & kSoftMask)) {
            ++pushes;
            continue;
        }
        if (chainFill(pd, c)) {
            ++fills;
            continue;
        }
        break;
    }
    if (stop) *stop = i;  // no chain starts before here: what is between was read
    return pushes >= kClipChainMinSteps && fills >= kClipChainMinSteps ? i : k;
}

}  // namespace leyenda::fastpath
