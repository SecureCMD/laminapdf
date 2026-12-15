// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Content stream interpreter: executes a page's content streams (and its annotation appearances) into an
// immutable display list. No rasterization happens here.
#pragma once
#include "displaylist/display_list.h"
#include "syntax/document.h"

namespace lamina {

struct InterpOptions {
    bool instanceForms = true;
    bool annotations = true;     // draw annotation normal appearances (PDF 12.5.5)
    FontStore* fonts = nullptr;  // resolve glyph outlines (one store per document)
    ImageStore* images = nullptr;  // image XObjects (one store per document)
    ColorStore* color = nullptr;   // colour spaces, ICC profiles, CMYK conversion (one per document)
};

bool interpretPage(Document& doc, const Page& page, PageDL& out, const InterpOptions& opt);

}  // namespace lamina
