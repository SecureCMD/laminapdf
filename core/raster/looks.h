// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <vector>

#include "displaylist/display_list.h"

namespace leyenda {

// How the colours of a page are shown: night (lightness inverted, hue kept), a paper tint the page's white
// becomes, and darker text. Images keep their own colours.
struct ColorLook {
    bool night = false;
    uint32_t paper = 0xffffff;  // 0xRRGGBB
    float textDarken = 0;       // 0..1

    bool identity() const { return !night && (paper & 0xffffff) == 0xffffff && textDarken <= 0; }
    uint64_t key() const;
    // An ABGR colour (R in the low byte) as the look shows it; alpha kept.
    uint32_t map(uint32_t abgr, bool text = false) const;
};

// The page's paints, shadings and group blend modes recoloured for a look. Soft masks keep the page's own.
struct Recolor {
    DL::Vec<Paint> paints, glyphPaints;
    std::vector<Shading> shadings;
    std::vector<GroupInfo> groups;
};
Recolor recolor(const PageDL& pd, const ColorLook& look);

// What is done to the finished pixels: contrast, a colour panel's gamut and half-resolution colour, levels.
struct PanelLook {
    float contrast = 0;      // 0..1
    bool colorPanel = false;  // colour filter over a grey panel
    int levels = 0;           // 0: full colour; else levels of grey (per channel with colorPanel)
    bool diffusion = false;   // error diffusion instead of ordered dither
    int originX = 0, originY = 0;  // the bitmap's top-left pixel in the whole page image

    bool identity() const { return contrast <= 0 && !colorPanel && levels == 0; }
};
// Dark strokes widened by up to one pixel: each channel moves towards the darkest of the pixel and its four
// neighbours by 'amount' (0..1). src is (w x h) with a pixel of margin all round; dst gets the (w-2 x h-2)
// inside. Opaque RGBA8.
void widenDark(const uint32_t* src, int w, int h, int srcStride, uint32_t* dst, int dstStride, float amount);

// pixels: RGBA8 rows (R in the low byte), opaque.
void applyPanel(uint32_t* pixels, int w, int h, int stride, const PanelLook& look);

}  // namespace leyenda
