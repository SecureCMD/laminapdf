// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Appearances drawn for annotations that have none (ISO 32000-2 12.5.5): built from the annotation's own
// entries with the same generators used when annotations are created.
#pragma once
#include <string>

#include "syntax/document.h"

namespace lamina {

struct SynthAppearance {
    std::string content;  // content stream in page units
    double bbox[4];       // covers every mark drawn
    bool usesFont = false;  // text uses the font resource /Helv (Helvetica, WinAnsi)
    float opacity = 1;
    bool multiply = false;  // highlights blend with what is under them
};

// False for kinds that are not drawn without an appearance (links, popups, widgets, ...) or entries that
// cannot be drawn.
bool synthesizeAppearance(Document& doc, const Dict* annot, SynthAppearance& out);

}  // namespace lamina
