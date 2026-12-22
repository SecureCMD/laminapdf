// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Appearances drawn for annotations that have none (ISO 32000-2 12.5.5): built from the annotation's own
// entries with the same generators used when annotations are created.
#pragma once
#include <string>

#include "syntax/document.h"

namespace leyenda {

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

// A form field widget drawn from its field's value (12.7.4.3): when the widget has no appearance, or the form
// asks viewers to draw them (/NeedAppearances). The content is in the widget's own frame (0 0 width height),
// turned by 'matrix' (the /MK /R rotation); 'fontResource' is the /Font dictionary body to use.
struct WidgetAppearance {
    std::string content;
    double width = 0, height = 0;
    double matrix[6] = {1, 0, 0, 1, 0, 0};
    std::string fontResource;  // e.g. "/Helv << ... >>" or "/F1 12 0 R"; empty: no text
};

// False when the widget is not drawn this way: push buttons, signatures, buttons that have appearances, or
// a widget whose field cannot be read.
bool synthesizeWidget(Document& doc, const Dict* widget, bool needAppearances, WidgetAppearance& out);

}  // namespace leyenda
