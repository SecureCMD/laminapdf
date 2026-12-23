// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Interactive form fields (ISO 32000-2 12.7) as data: names, types, values, options and widgets.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "syntax/object.h"

namespace leyenda {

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
        Obj ref;              // the widget annotation (the field's own dictionary when merged)
        int page = -1;
        double rect[4] = {0, 0, 0, 0};
        std::string onState;  // a check box or radio button's state when on
        bool on = false;
    };
    std::vector<Widget> widgets;
    int maxLen = -1;
    Obj ref;                  // the terminal field's dictionary
    std::string da;           // default appearance (/DA), inherited, else the form's
    int quadding = 0;         // /Q: 0 left, 1 centred, 2 right
    bool isSigned = false;
    bool hasCalculation = false;  // a calculate action (/AA /C) on the field or its widgets
    bool hasScripts = false;      // keystroke, format or validate JavaScript (/AA /K, /F, /V)
};

// Terminal fields of the document's AcroForm, in tree order.
std::vector<FormField> readForm(Document& doc);

// The form as a whole: XFA, and the scripts that compute or check field values.
struct FormInfo {
    enum Xfa : uint8_t { None, Hybrid, XfaOnly };
    Xfa xfa = None;               // Hybrid: XFA with AcroForm fields; XfaOnly: dynamic XFA, or no fields
    bool needsRendering = false;  // the catalog's /NeedsRendering
    bool hasCalculations = false; // a field with a calculate action, or a calculation order (/CO)
    bool hasScripts = false;      // a field with keystroke, format or validate JavaScript
    int fieldCount = 0;           // terminal fields
    // JavaScript elsewhere: document-level scripts, the open action, document and page actions,
    // annotation and button actions, bookmarks. Found with or without an AcroForm.
    bool hasDocumentScripts = false;
};

FormInfo readFormInfo(Document& doc);

}  // namespace leyenda
