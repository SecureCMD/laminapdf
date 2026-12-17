// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Interactive form fields (ISO 32000-2 12.7) as data: names, types, values, options and widgets.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace lamina {

class Document;

struct FormField {
    enum Type : uint8_t { Unknown, Text, Checkbox, Radio, Push, Combo, List, Signature };
    std::string name;     // fully qualified: parent names joined with '.'
    std::string label;    // /TU, the name shown to users
    Type type = Unknown;
    uint32_t flags = 0;   // /Ff
    std::vector<std::string> values;  // text, the selected options, or a button's state
    std::vector<std::string> defaults;
    struct Option {
        std::string exportValue, display;
    };
    std::vector<Option> options;
    struct Widget {
        int page = -1;
        double rect[4] = {0, 0, 0, 0};
        std::string onState;  // a check box or radio button's state when on
        bool on = false;
    };
    std::vector<Widget> widgets;
    int maxLen = -1;
    bool isSigned = false;
};

// Terminal fields of the document's AcroForm, in tree order.
std::vector<FormField> readForm(Document& doc);

}  // namespace lamina
