// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Overprint simulation (11.7.4): a page drawn as separations, one grey plane per ink (cyan, magenta, yellow,
// black, then each spot colorant), where overprinted paint leaves the other inks as they are; the planes are
// then combined and converted to RGB.
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "color/color.h"
#include "content/interpreter.h"
#include "image/image.h"
#include "raster/raster.h"

namespace leyenda {

struct Separations {
    std::shared_ptr<const std::vector<std::string>> spots;
    std::vector<std::unique_ptr<ColorStore>> colors;  // per plane
    std::vector<std::unique_ptr<ImageStore>> images;  // per plane
    std::vector<PageDL> planes;
    std::vector<PageIndex> index;
    std::vector<std::vector<uint8_t>> spotCmyk;  // per spot: process equivalent at 256 tints, C M Y K
    // Without overprint the cyan, magenta and yellow planes are the same page (each holds all three inks, as
    // RGB): only plane 0 is interpreted and drawn, and the other two are read from it.
    bool cmyOnce = false;
    // What converts the inks to RGB when it is not the document's DeviceCMYK conversion: the profile of the page's
    // CMYK blending space, when the page is drawn so only to blend in it.
    std::shared_ptr<const CmykGrid> toRGB;
};

// Interprets the page once per plane: the process inks, then the spots 'pd' (the page in full colour) uses.
// 'base' holds the options the page was loaded with. False when cancelled.
bool buildSeparations(Document& doc, const Page& page, const PageDL& pd, const InterpOptions& base, Separations& out);

// Draws the planes and combines them into 'pixels' (RGBA8, opaque, the backdrop): ink amounts added up, the
// spots through their process equivalents, converted by 'toRGB', and multiplied with the backdrop.
void drawSeparations(const Separations& s, const CmykGrid& toRGB, const Viewport& vp, uint32_t* pixels,
                     const RasterOptions& opt, RasterStats* st);

// A PDF/X document: an output intent of subtype GTS_PDFX.
bool isPdfX(Document& doc);

}  // namespace leyenda
