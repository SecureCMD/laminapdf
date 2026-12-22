// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "syntax/writer.h"

#include <zlib.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <new>

#include "syntax/lexer.h"

namespace leyenda {

namespace {

constexpr char kHex[] = "0123456789ABCDEF";
constexpr double kMaxReal = 3.4028234663852886e38;
constexpr int kMaxFrac = 17;

StrRef copyBytes(std::string_view s, std::pmr::memory_resource* mr) {
    char* p = static_cast<char*>(mr->allocate(s.size() + 1, 1));
    if (!s.empty()) std::memcpy(p, s.data(), s.size());
    p[s.size()] = 0;
    return {p, uint32_t(s.size())};
}

void appendHexByte(std::string& out, uint8_t c) {
    out += kHex[c >> 4];
    out += kHex[c & 15];
}

void encodeName(std::string& out, std::string_view plain) {
    for (char ch : plain) {
        const auto c = uint8_t(ch);
        if (c < 0x21 || c > 0x7e || c == '#' || !isRegular(c)) {
            out += '#';
            appendHexByte(out, c);
        } else {
            out += ch;
        }
    }
}

void escapeLiteral(std::string& out, std::string_view bytes) {
    for (char c : bytes) {
        if (c == '\\' || c == '(' || c == ')') {
            out += '\\';
            out += c;
        } else if (c == '\r') {
            out += "\\r";
        } else {
            out += c;
        }
    }
}

// A name in written form; bytes the parser would end it at are escaped.
void appendName(std::string& out, std::string_view raw) {
    out += '/';
    for (char ch : raw) {
        const auto c = uint8_t(ch);
        if (isRegular(c)) {
            out += ch;
        } else {
            out += '#';
            appendHexByte(out, c);
        }
    }
}

// Whether "(raw)" reads back as a literal string with exactly 'raw' between its parentheses.
bool literalIntact(std::string_view raw) {
    int depth = 1;
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == '\\') {
            if (i + 1 >= raw.size()) return false;
            ++i;
        } else if (c == '(') {
            ++depth;
        } else if (c == ')' && --depth == 0) {
            return false;
        }
    }
    return depth == 1;
}

// Fixed-point text for digits d0.d1d2... x 10^exp; trailing fractional zeros dropped.
std::string fixedText(const std::string& digits, int exp) {
    std::string s;
    if (exp >= 0) {
        const size_t intLen = size_t(exp) + 1;
        s = digits.substr(0, std::min(intLen, digits.size()));
        if (s.size() < intLen) s.append(intLen - s.size(), '0');
        if (digits.size() > intLen) s += '.' + digits.substr(intLen);
    } else {
        s = "0.";
        s.append(size_t(-exp - 1), '0');
        s += digits;
    }
    if (s.find('.') != std::string::npos) {
        while (s.back() == '0') s.pop_back();
        if (s.back() == '.') s.pop_back();
    }
    return s;
}

// Significant digits and decimal exponent of 'a' (> 0) rounded to 'prec' digits.
void sciDigits(double a, int prec, std::string& digits, int& exp) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*e", prec - 1, a);
    digits.clear();
    const char* p = buf;
    for (; *p && *p != 'e' && *p != 'E'; ++p)
        if (*p >= '0' && *p <= '9') digits += *p;
    exp = *p ? int(std::strtol(p + 1, nullptr, 10)) : 0;
}

double readBack(const std::string& s) {
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    bool isInt = false;
    int64_t iv = 0;
    return parseNumber(p, p + s.size(), isInt, iv);
}

std::string realText(double v) {
    if (!(v == v)) return "0";
    v = std::clamp(v, -kMaxReal, kMaxReal);
    const bool neg = v < 0;
    const double a = neg ? -v : v;
    std::string best;
    std::string digits;
    int exp = 0;
    for (int prec = 1; prec <= 17; ++prec) {
        sciDigits(a, prec, digits, exp);
        if (prec - 1 - exp > kMaxFrac) {
            if (prec == 1 && exp < -kMaxFrac) {  // below the smallest fraction written
                best = a >= 0.5e-17 ? "0.00000000000000001" : "0";
            }
            break;
        }
        best = fixedText(digits, exp);
        if (readBack(best) == a) break;
    }
    if (best.empty() || best.find_first_not_of("0.") == std::string::npos) return "0";
    return neg ? "-" + best : best;
}

class Writer {
public:
    explicit Writer(std::string& out) : out_(out) {
        sep_ = !out.empty() && isRegular(uint8_t(out.back()));
    }
    bool ok = true;

    void value(const Obj& v, int depth = 0) {
        switch (v.t) {
            case ObjType::Null: word("null"); break;
            case ObjType::Bool: word(v.b ? "true" : "false"); break;
            case ObjType::Int: word(std::to_string(v.i)); break;
            case ObjType::Real: word(realText(v.r)); break;
            case ObjType::Ref: word(std::to_string(v.ref.num) + ' ' + std::to_string(v.ref.gen) + " R"); break;
            case ObjType::Name: name(v.str()); break;
            case ObjType::Str: literal(v.str()); break;
            case ObjType::HexStr: hex(v.str()); break;
            case ObjType::Arr:
                if (depth > Parser::kMaxDepth) {
                    word("null");
                    ok = false;
                    break;
                }
                out_ += '[';
                sep_ = false;
                for (const Obj& e : v.a->v) value(e, depth + 1);
                out_ += ']';
                sep_ = false;
                break;
            case ObjType::Dct:
                if (depth > Parser::kMaxDepth) {
                    word("null");
                    ok = false;
                    break;
                }
                dict(*v.d, depth, nullptr);
                break;
            case ObjType::Strm:
                word("null");
                ok = false;
                break;
        }
    }

    // A dictionary; with 'length', its /Length replaced by that value.
    void dict(const Dict& d, int depth, const int64_t* length) {
        out_ += "<<";
        sep_ = false;
        for (const auto& [k, val] : d.v) {
            if (length && k == "Length") continue;
            name(k);
            value(val, depth + 1);
        }
        if (length) {
            name("Length");
            word(std::to_string(*length));
        }
        out_ += ">>";
        sep_ = false;
    }

private:
    void word(const std::string& w) {
        if (sep_) out_ += ' ';
        out_ += w;
        sep_ = true;
    }
    void name(std::string_view raw) {
        appendName(out_, raw);
        sep_ = true;
    }
    void literal(std::string_view raw) {
        out_ += '(';
        if (literalIntact(raw)) {
            out_ += raw;
        } else {
            std::string bytes;
            decodeLiteral(raw, bytes);
            escapeLiteral(out_, bytes);
        }
        out_ += ')';
        sep_ = false;
    }
    void hex(std::string_view raw) {
        out_ += '<';
        for (char c : raw)
            if (hexValue(c) >= 0) out_ += c;
        out_ += '>';
        sep_ = false;
    }

    std::string& out_;
    bool sep_ = false;
};

void putBE(std::string& out, uint64_t v, int bytes) {
    for (int k = bytes - 1; k >= 0; --k) out += char((v >> (8 * k)) & 0xff);
}

}  // namespace

Obj makeBool(bool v) {
    Obj o;
    o.t = ObjType::Bool;
    o.b = v;
    return o;
}

Obj makeInt(int64_t v) {
    Obj o;
    o.t = ObjType::Int;
    o.i = v;
    return o;
}

Obj makeReal(double v) {
    Obj o;
    o.t = ObjType::Real;
    o.r = v;
    return o;
}

Obj makeRef(uint32_t num, uint32_t gen) {
    Obj o;
    o.t = ObjType::Ref;
    o.ref = {num, gen};
    return o;
}

Obj makeName(std::string_view plain, std::pmr::memory_resource* mr) {
    Obj o;
    o.t = ObjType::Name;
    o.sv = copyBytes(makeKey(plain, mr), mr);
    return o;
}

std::string_view makeKey(std::string_view plain, std::pmr::memory_resource* mr) {
    std::string enc;
    encodeName(enc, plain);
    const StrRef r = copyBytes(enc, mr);
    return {r.p, r.n};
}

Obj makeString(std::string_view bytes, std::pmr::memory_resource* mr) {
    std::string enc;
    escapeLiteral(enc, bytes);
    Obj o;
    o.t = ObjType::Str;
    o.sv = copyBytes(enc, mr);
    return o;
}

Obj makeHexString(std::string_view bytes, std::pmr::memory_resource* mr) {
    std::string enc;
    for (char c : bytes) appendHexByte(enc, uint8_t(c));
    Obj o;
    o.t = ObjType::HexStr;
    o.sv = copyBytes(enc, mr);
    return o;
}

Array* newArray(std::pmr::memory_resource* mr) {
    return new (mr->allocate(sizeof(Array), alignof(Array))) Array(mr);
}

Dict* newDict(std::pmr::memory_resource* mr) {
    return new (mr->allocate(sizeof(Dict), alignof(Dict))) Dict(mr);
}

Obj makeArray(const Array* a) {
    Obj o;
    o.t = ObjType::Arr;
    o.a = a;
    return o;
}

Obj makeDict(const Dict* d) {
    Obj o;
    o.t = ObjType::Dct;
    o.d = d;
    return o;
}

Obj makeStream(const Dict* dict, const uint8_t* data, size_t len, std::pmr::memory_resource* mr) {
    auto* s = new (mr->allocate(sizeof(Stream), alignof(Stream))) Stream{dict, data, len};
    Obj o;
    o.t = ObjType::Strm;
    o.s = s;
    return o;
}

void dictSet(Dict& d, std::string_view key, const Obj& v) {
    for (auto& e : d.v)
        if (e.first == key) {
            e.second = v;
            return;
        }
    d.v.emplace_back(key, v);
}

bool writeValue(std::string& out, const Obj& v) {
    Writer w(out);
    w.value(v);
    return w.ok;
}

bool writeIndirect(std::string& out, uint32_t num, uint16_t gen, const Obj& v) {
    out += std::to_string(num) + ' ' + std::to_string(gen) + " obj\n";
    bool ok = true;
    if (v.t == ObjType::Strm) {
        static const Dict kEmpty(std::pmr::new_delete_resource());
        const Dict& d = v.s->dict ? *v.s->dict : kEmpty;
        const int64_t len = int64_t(v.s->len);
        Writer w(out);
        w.dict(d, 0, &len);
        ok = w.ok;
        out += "\nstream\n";
        if (v.s->len) out.append(reinterpret_cast<const char*>(v.s->data), v.s->len);
        out += "\nendstream";
    } else {
        ok = writeValue(out, v);
    }
    out += "\nendobj\n";
    return ok;
}

std::string buildUpdate(const std::vector<UpdateObject>& objs, const UpdateOptions& o) {
    std::string out;
    if (!o.baseEndsWithEol) out += '\n';
    struct Entry {
        uint16_t gen;
        uint64_t off;
    };
    std::map<uint32_t, Entry> entries;
    for (const UpdateObject& u : objs) {
        if (u.num == 0) continue;
        entries[u.num] = {u.gen, o.baseSize + out.size()};
        writeIndirect(out, u.num, u.gen, u.value);
    }
    const uint64_t xrefOff = o.baseSize + out.size();
    if (o.xrefStream && o.xrefStreamNum) entries[o.xrefStreamNum] = {0, xrefOff};
    uint32_t size = o.size;
    if (!entries.empty()) size = std::max(size, entries.rbegin()->first + 1);

    // Subsections: runs of consecutive object numbers.
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    for (const auto& [num, e] : entries) {
        (void)e;
        if (!runs.empty() && runs.back().first + runs.back().second == num) ++runs.back().second;
        else runs.emplace_back(num, 1);
    }

    std::string tail;  // the trailer's entries
    {
        if (o.prevXref) tail += "/Prev " + std::to_string(o.prevXref);
        static constexpr std::string_view kDropped[] = {"Prev", "Size",   "XRefStm",     "Type",   "W",
                                                        "Index", "Filter", "DecodeParms", "Length", "ID"};
        const Obj* oldId = nullptr;
        if (o.trailer)
            for (const auto& [k, v] : o.trailer->v) {
                if (k == "ID") oldId = &v;
                if (std::find(std::begin(kDropped), std::end(kDropped), k) != std::end(kDropped)) continue;
                appendName(tail, k);
                writeValue(tail, v);
            }
        if (!o.newId.empty()) {
            tail += "/ID[";
            const Obj* first = oldId && oldId->t == ObjType::Arr && !oldId->a->v.empty() ? &oldId->a->v[0] : nullptr;
            if (first && (first->t == ObjType::Str || first->t == ObjType::HexStr)) writeValue(tail, *first);
            else {
                tail += '<';
                for (char c : o.newId) appendHexByte(tail, uint8_t(c));
                tail += '>';
            }
            tail += '<';
            for (char c : o.newId) appendHexByte(tail, uint8_t(c));
            tail += ">]";
        } else if (oldId) {
            tail += "/ID";
            writeValue(tail, *oldId);
        }
    }

    if (!o.xrefStream) {
        out += "xref\n";
        char line[32];
        for (const auto& [first, count] : runs) {
            out += std::to_string(first) + ' ' + std::to_string(count) + '\n';
            for (uint32_t n = first; n < first + count; ++n) {
                const Entry& e = entries[n];
                std::snprintf(line, sizeof line, "%010llu %05u n\r\n", static_cast<unsigned long long>(e.off),
                              unsigned(e.gen));
                out += line;
            }
        }
        out += "trailer\n<</Size " + std::to_string(size) + tail + ">>\n";
    } else {
        int w2 = 1;
        uint64_t maxOff = 0;
        for (const auto& [num, e] : entries) {
            (void)num;
            maxOff = std::max(maxOff, e.off);
        }
        while (w2 < 8 && (maxOff >> (8 * w2)) != 0) ++w2;
        std::string rows;
        for (const auto& [num, e] : entries) {
            (void)num;
            rows += char(1);
            putBE(rows, e.off, w2);
            putBE(rows, e.gen, 2);
        }
        std::string index;
        for (const auto& [first, count] : runs) {
            if (!index.empty()) index += ' ';
            index += std::to_string(first) + ' ' + std::to_string(count);
        }
        std::string data = rows;
        bool flate = false;
        if (o.compress) {
            uLongf n = compressBound(uLong(rows.size()));
            std::string z(n, '\0');
            if (compress2(reinterpret_cast<Bytef*>(z.data()), &n, reinterpret_cast<const Bytef*>(rows.data()),
                          uLong(rows.size()), Z_BEST_COMPRESSION) == Z_OK) {
                z.resize(n);
                data = std::move(z);
                flate = true;
            }
        }
        out += std::to_string(o.xrefStreamNum) + " 0 obj\n<</Type/XRef/Size " + std::to_string(size) + "/W[1 " +
               std::to_string(w2) + " 2]/Index[" + index + "]" + (flate ? "/Filter/FlateDecode" : "") + tail +
               "/Length " + std::to_string(data.size()) + ">>\nstream\n" + data + "\nendstream\nendobj\n";
    }
    out += "startxref\n" + std::to_string(xrefOff) + "\n%%EOF\n";
    return out;
}

}  // namespace leyenda
