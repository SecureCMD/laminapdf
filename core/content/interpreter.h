// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Content stream interpreter: executes a page's content streams (and its annotation appearances) into an
// immutable display list. No rasterization happens here.
#pragma once
#include "fastpath/fast_paths.h"
#include <atomic>

#include "displaylist/display_list.h"
#include "syntax/document.h"

namespace leyenda {

class Progress;
class TextSink;

// InterpOptions::strict: behaviours of ISO 32000 that are off by default (the same values as LP_STRICT_*).
enum : uint32_t {
    kStrictTextKnockout = 1,        // no effect: text knockout (TK, 9.3.8) is always followed; the bit is still accepted
    kStrictDefaultColorSpaces = 2,  // DefaultGray, DefaultRGB, DefaultCMYK replace the device spaces (8.6.5.6),
                                    // even with InterpOptions::defaultColorSpaces off (they are on by default)
    kStrictType3RenderModes = 4,    // no effect: Type 3 glyphs follow mode 3 only (9.3.6); the bit is still accepted
    kStrictDeepNesting = 8,         // every page read on a large stack, not only those nested past the depth limit
    kStrictPointBlend = 16,         // nonlinear blend modes over detail finer than a pixel: blended point by point
                                    // (11.3.5) rather than from each pixel's mean colour (RasterOptions::pointGroups)
    kStrictAll = 31
};

struct InterpOptions {
    bool instanceForms = true;
    // DefaultGray, DefaultRGB and DefaultCMYK in the resources replace the device spaces they name (8.6.5.6), for
    // colours, images and shadings; off, only kStrictDefaultColorSpaces applies them.
    bool defaultColorSpaces = true;
    bool annotations = true;     // draw annotation normal appearances (PDF 12.5.5)
    bool formsOnly = false;      // of the annotations, draw only widgets (form fields)
    // RenderIntent: which annotations are drawn by their flags (view: not Hidden or NoView; print and export:
    // Print and not Hidden), and the automatic optional content states applied.
    int intent = kIntentView;
    FontStore* fonts = nullptr;  // resolve glyph outlines (one store per document)
    ImageStore* images = nullptr;  // image XObjects (one store per document)
    ColorStore* color = nullptr;   // colour spaces, ICC profiles, CMYK conversion (one per document)
    // Separations: with a plane store (ColorStore::plane) as 'color', the page is drawn as the grey of that one
    // ink, and overprinted paint leaves the plane alone. Soft masks keep their colour: their images come from
    // 'plainImages' (the document's store).
    ImageStore* plainImages = nullptr;
    // Separations: overprinted paint leaves the plane alone. When false, the planes only serve blending in CMYK
    // and every paint knocks out.
    bool overprint = true;
    // Compact the display list (compactDL) as it is built: the page's raw path buffers stay small instead of
    // holding every path of the page until the end. The result is compacted either way.
    bool compact = false;
    size_t compactBatchPts = size_t(1) << 20;  // raw point coordinates per batch (small in tests)
    // Checked between operators: once set, interpretation stops and interpretPage returns false.
    const std::atomic<bool>* cancel = nullptr;
    // Reports the stage kStageContents as the page's contents are read: stored bytes of its content streams
    // done out of their total (forms and annotations drawn from them do not move it on). Called on the
    // interpreting thread.
    Progress* progress = nullptr;
    TextSink* text = nullptr;  // collects the page's text (Unicode and quads) when set
    uint32_t fastPaths = kFastAll;  // FastPath bits: which fast paths may read what fits them (0: general path only)
    uint32_t strict = 0;       // kStrict* bits
};

// Returns false when opt.cancel stopped it (the display list is then incomplete).
bool interpretPage(Document& doc, const Page& page, PageDL& out, const InterpOptions& opt);

}  // namespace leyenda
