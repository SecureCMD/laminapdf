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

struct InterpOptions {
    bool instanceForms = true;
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
};

// Returns false when opt.cancel stopped it (the display list is then incomplete).
bool interpretPage(Document& doc, const Page& page, PageDL& out, const InterpOptions& opt);

}  // namespace leyenda
