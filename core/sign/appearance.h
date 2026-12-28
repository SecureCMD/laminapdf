// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// A visible signature's appearance: the text template with the certificate's values, tax identifiers masked,
// and the content stream that draws an image and the text in the field's box.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include "font/subset.h"
#include "sign/certinfo.h"

namespace leyenda::sign {

struct TemplateValues {
    x509::Summary cert;
    std::string reason, location, contact;
    int64_t time = 0;          // seconds since 1970 UTC
    int utcOffsetMinutes = 0;  // for dates shown
    bool maskTaxIds = false;
};

// The template's placeholders replaced: $$SUBJECTCN$$, $$ISSUERCN$$, $$CERTSERIAL$$, $$GIVENNAME$$, $$SURNAME$$,
// $$ORGANIZATION$$, $$TAXID$$, $$REASON$$, $$LOCATION$$, $$CONTACT$$ and $$SIGNDATE=pattern$$ (yyyy, yy, MM,
// dd, HH, hh, mm, ss, a, XXX, Z; text in single quotes). Unknown placeholders are left as they are. With
// maskTaxIds, Spanish DNI/NIE numbers in the result are masked as the Spanish data protection authority advises.
std::string expandTemplate(std::string_view tpl, const TemplateValues& v);
std::string formatDate(std::string_view pattern, int64_t time, int utcOffsetMinutes);
// "***4567**" for 12345678Z, "****4567*" for X1234567L: only the digits in positions 4 to 7 shown.
std::string maskSpanishId(std::string_view id);
// Every Spanish DNI/NIE (with a right check letter) in 'text' masked, and 'taxId' wherever it appears.
std::string maskTaxIds(std::string_view text, std::string_view taxId);

struct BoxText {
    std::string content;              // the operators: an image named /Im (when 'image') and text in /F1
    std::map<uint16_t, char32_t> used;  // with a face: the glyphs shown and the character of each
    double fontSize = 0;
};

// The text (UTF-8, '\n' breaks lines) wrapped and fitted into a w x h box: at 'size' points, or when 0 the
// largest size up to 12 that fits (not below 4). With 'face' the text is shown as two-byte glyph ids
// (Identity-H); without, as WinAnsi in Helvetica. An image of imageW x imageH pixels is drawn first, fitted and
// centred. rotation: 0, 90, 180 or 270 degrees clockwise; the box is that of the field on the page.
BoxText boxText(std::string_view utf8, double w, double h, double size, const ttf::Face* face, const float rgb[3],
                bool image, int imageW, int imageH, int rotation);

}  // namespace leyenda::sign
