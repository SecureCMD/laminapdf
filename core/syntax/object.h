// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// PDF object model (ISO 32000-2 7.3). Objects are small values; containers and strings live in the
// owning document's arena and are immutable once the object has been published.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <string_view>
#include <utility>
#include <vector>

namespace leyenda {

enum class ObjType : uint8_t { Null, Bool, Int, Real, Name, Str, HexStr, Arr, Dct, Ref, Strm };

struct Array;
struct Dict;
struct Stream;

struct RefId {
    uint32_t num;
    uint32_t gen;
};

struct StrRef {
    const char* p;
    uint32_t n;
};

struct Obj {
    ObjType t = ObjType::Null;
    union {
        bool b;
        int64_t i;
        double r;
        RefId ref;
        const Array* a;
        const Dict* d;
        const Stream* s;
        StrRef sv;
    };
    Obj() : sv{nullptr, 0} {}  // the widest member: every byte of the value is set
    bool isNull() const { return t == ObjType::Null; }
    bool isNum() const { return t == ObjType::Int || t == ObjType::Real; }
    double num(double def = 0) const { return t == ObjType::Int ? double(i) : t == ObjType::Real ? r : def; }
    // Raw bytes of names and strings (strings still escaped or hex-encoded); any other type reads as
    // empty, so malformed files degrade gracefully.
    std::string_view str() const {
        return t == ObjType::Name || t == ObjType::Str || t == ObjType::HexStr ? std::string_view{sv.p, sv.n}
                                                                               : std::string_view{};
    }
    bool isName(std::string_view n) const { return t == ObjType::Name && str() == n; }
};

// Saturating conversions of PDF numbers (which may be huge, infinite or NaN in hostile files).
inline int64_t toInt64(double v) {
    if (!(v == v)) return 0;
    if (v >= 9.2e18) return INT64_C(9200000000000000000);
    if (v <= -9.2e18) return -INT64_C(9200000000000000000);
    return int64_t(v);
}
inline int toInt(double v) {
    if (!(v == v)) return 0;
    if (v >= 2147483647.0) return 2147483647;
    if (v <= -2147483648.0) return -2147483647 - 1;
    return int(v);
}

struct Array {
    std::pmr::vector<Obj> v;
    explicit Array(std::pmr::memory_resource* mr) : v(mr) {}
};

struct Dict {
    std::pmr::vector<std::pair<std::string_view, Obj>> v;
    explicit Dict(std::pmr::memory_resource* mr) : v(mr) {}
    const Obj* get(std::string_view k) const {
        for (auto& e : v)
            if (e.first == k) return &e.second;
        return nullptr;
    }
};

struct Stream {
    const Dict* dict;
    const uint8_t* data;
    size_t len;
    // Indirect object identity, used to derive the decryption key; 0 for streams that are never
    // encrypted (inline images, streams inside object streams).
    uint32_t num = 0, gen = 0;
};

}  // namespace leyenda
