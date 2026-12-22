// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Appearances of form field widgets (ISO 32000-2 12.7.4.3): text, check boxes, radio buttons, combo boxes and
// lists, drawn from the field's value and its default appearance string.
#pragma once
#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "nav/forms.h"

namespace leyenda {

struct FieldLook {
    double width = 0, height = 0;    // the widget in its own (unrotated) frame
    bool hasBackground = false;
    float background[3] = {1, 1, 1};
    bool hasBorder = false;
    float border[3] = {0, 0, 0};
    double borderWidth = 1;
    std::string font = "Helv";       // resource name in the appearance's /Font
    double fontSize = 0;             // 0: as large as fits
    std::string colour = "0 g";      // the fill colour operator of the default appearance
    std::array<double, 256> widths{};  // advance per byte, in ems
    int quadding = 0;                // 0 left, 1 centred, 2 right
    bool multiline = false, comb = false, password = false;
    int maxLen = -1;
};

// The pieces of a default appearance string ("/Helv 12 Tf 0 g"): font name, size and colour operator.
void parseDefaultAppearance(std::string_view da, std::string& font, double& size, std::string& colour);

// Widths of Helvetica, in ems, for WinAnsi bytes.
std::array<double, 256> helveticaWidths();

// A text field or combo box showing 'text' (bytes in the font's encoding).
std::string textFieldAppearance(const FieldLook& look, std::string_view text);

// A list box: 'options' (display texts) from 'top', the selected ones highlighted.
std::string listAppearance(const FieldLook& look, const std::vector<std::string>& options,
                           const std::vector<bool>& selected, int top);

// A check box (a check mark) or radio button (a dot), on or off.
std::string buttonAppearance(const FieldLook& look, bool radio, bool on);

class Document;
struct Dict;

// The look of a field's widget: size in its own frame, /MK colours and rotation (0, 90, 180, 270 in
// 'rotation'), border, default appearance (the widget's, else the field's), quadding and the field's flags.
FieldLook widgetLook(Document& doc, const Dict* widget, const FormField& field, int& rotation);

}  // namespace leyenda
