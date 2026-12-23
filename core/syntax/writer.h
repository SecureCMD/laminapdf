// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// PDF serialisation: values, indirect objects and incremental-update sections (ISO 32000-2 7.3, 7.5.6).
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <string>
#include <string_view>
#include <vector>

#include "syntax/object.h"

namespace leyenda {

// Values built in memory. Names, literal strings and hex strings hold the same form the parser gives them:
// a name in its written form (#xx escapes), a literal string escaped as between its parentheses, a hex
// string as hex digits. The make* functions encode plain bytes into that form, copied into 'mr'.
Obj makeBool(bool v);
Obj makeInt(int64_t v);
Obj makeReal(double v);
Obj makeRef(uint32_t num, uint32_t gen = 0);
Obj makeName(std::string_view plain, std::pmr::memory_resource* mr);
Obj makeString(std::string_view bytes, std::pmr::memory_resource* mr);     // literal string
Obj makeHexString(std::string_view bytes, std::pmr::memory_resource* mr);  // hex string
// A dictionary key in written form, copied into 'mr'.
std::string_view makeKey(std::string_view plain, std::pmr::memory_resource* mr);
Array* newArray(std::pmr::memory_resource* mr);
Dict* newDict(std::pmr::memory_resource* mr);
Obj makeArray(const Array* a);
Obj makeDict(const Dict* d);
// A stream over 'data' (not copied) with dictionary 'dict'; its /Length is written from 'len'.
Obj makeStream(const Dict* dict, const uint8_t* data, size_t len, std::pmr::memory_resource* mr);
// Sets 'key' (written form) to 'v', replacing an existing entry.
void dictSet(Dict& d, std::string_view key, const Obj& v);

// Appends 'v' in PDF syntax. A space is put before it when the text already in 'out' ends with a regular
// character. Integers are exact; reals use the shortest decimal form that reads back to the same value,
// without exponent (magnitudes below 1e-17 as 0, beyond 3.4028235e38 clamped, NaN as 0). Names and literal
// strings are written as stored when that reads back to the same stored form, otherwise re-escaped.
// A stream (only written as an indirect object) is written as null: returns false then.
bool writeValue(std::string& out, const Obj& v);
// "num gen obj ... endobj\n". A stream is written with its dictionary, /Length set to its data length, and
// its data as stored (not encoded or encrypted here).
bool writeIndirect(std::string& out, uint32_t num, uint16_t gen, const Obj& v);

struct UpdateObject {
    uint32_t num = 0;  // > 0
    uint16_t gen = 0;
    Obj value;
};

struct UpdateOptions {
    uint64_t baseSize = 0;         // bytes of the file the update is appended to
    bool baseEndsWithEol = false;  // the file ends with an end-of-line marker; otherwise one is written first
    uint64_t prevXref = 0;         // offset of the file's newest cross-reference section (its last startxref)
    bool xrefStream = false;       // a cross-reference stream; otherwise a cross-reference table
    uint32_t xrefStreamNum = 0;    // the cross-reference stream's object number (xrefStream only)
    bool compress = true;          // FlateDecode the cross-reference stream
    uint32_t size = 0;             // the file's /Size; raised to cover the objects written
    // The newest trailer (for a cross-reference stream, its dictionary). Its entries are copied except /Prev,
    // /Size, /XRefStm, /Type, /W, /Index, /Filter, /DecodeParms, /Length and /ID.
    const Dict* trailer = nullptr;
    // Raw bytes of the second /ID element. The first is kept from the trailer's /ID, or is 'newId' too when
    // there is none. Empty: the trailer's /ID is kept as it is.
    std::string_view newId;
};

// The bytes to append to the file: the objects, a cross-reference section for them with a trailer, and
// startxref / %%EOF. Offsets count from the start of the file (baseSize + position in the update).
// When an object number appears more than once, the last one is the one indexed. Objects numbered 0 are
// skipped.
std::string buildUpdate(const std::vector<UpdateObject>& objs, const UpdateOptions& o);

}  // namespace leyenda
