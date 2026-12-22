// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <memory_resource>
#include <string>

#include "check.h"
#include "syntax/lexer.h"

using namespace leyenda;

namespace {

struct Parsed {
    std::pmr::monotonic_buffer_resource arena;
    std::string src;
    Obj obj;
    explicit Parsed(std::string s) : src(std::move(s)) {
        auto* b = reinterpret_cast<const uint8_t*>(src.data());
        Parser p{b, b + src.size(), &arena};
        obj = p.parse();
    }
};

}  // namespace

TEST_CASE("lexer: numbers") {
    CHECK_EQ(Parsed("42").obj.i, 42);
    CHECK(Parsed("42").obj.t == ObjType::Int);
    CHECK_EQ(Parsed("-17").obj.i, -17);
    CHECK_EQ(Parsed("+5").obj.i, 5);
    CHECK_EQ(Parsed("--5").obj.i, -5);
    CHECK(Parsed("3.25").obj.t == ObjType::Real);
    CHECK_EQ(Parsed("3.25").obj.r, 3.25);
    CHECK_EQ(Parsed("-.5").obj.r, -0.5);
    CHECK_EQ(Parsed("4.").obj.r, 4.0);
    // Integers beyond 18 digits keep their magnitude as reals.
    Parsed big("123456789012345678901");
    CHECK(big.obj.t == ObjType::Real);
    CHECK(big.obj.r > 1.2e20 && big.obj.r < 1.3e20);
}

TEST_CASE("lexer: names, strings, booleans") {
    Parsed n("/Type");
    CHECK(n.obj.isName("Type"));
    Parsed s("(a (nested) string)");
    CHECK(s.obj.t == ObjType::Str);
    CHECK(s.obj.str() == "a (nested) string");
    Parsed e("(esc\\) \\( ok)");
    CHECK(e.obj.str() == "esc\\) \\( ok");
    Parsed h("<48 65 6C6C6F>");
    CHECK(h.obj.t == ObjType::HexStr);
    std::string out;
    decodeHex(h.obj.str(), out);
    CHECK(out == "Hello");
    CHECK(Parsed("true").obj.b);
    CHECK(Parsed("false").obj.t == ObjType::Bool);
    CHECK(Parsed("null").obj.isNull());
}

TEST_CASE("lexer: references, arrays, dictionaries") {
    Parsed r("12 0 R");
    CHECK(r.obj.t == ObjType::Ref);
    CHECK_EQ(r.obj.ref.num, 12u);
    Parsed a("[1 2 0 R /N (s) [3]]");
    CHECK(a.obj.t == ObjType::Arr);
    CHECK_EQ(a.obj.a->v.size(), 5u);
    CHECK(a.obj.a->v[1].t == ObjType::Ref);
    CHECK(a.obj.a->v[4].t == ObjType::Arr);
    Parsed d("<< /Type /Page /Count 3 /Kids [4 0 R] /Sub << /A 1 >> >>");
    CHECK(d.obj.t == ObjType::Dct);
    CHECK(d.obj.d->get("Type")->isName("Page"));
    CHECK_EQ(d.obj.d->get("Count")->i, 3);
    CHECK(d.obj.d->get("Sub")->t == ObjType::Dct);
    CHECK(d.obj.d->get("Missing") == nullptr);
}

TEST_CASE("lexer: comments and malformed input") {
    Parsed c("% comment\n/A");
    CHECK(c.obj.isName("A"));
    Parsed junk("<< /A 1 garbage /B 2 >>");
    CHECK(junk.obj.t == ObjType::Dct);
    CHECK(junk.obj.d->get("B") != nullptr);
    Parsed unterminated("<< /A [1 2");
    CHECK(unterminated.obj.t == ObjType::Dct);
    Parsed openStr("(never closed");
    CHECK(openStr.obj.t == ObjType::Str);
    // Deep nesting is cut off instead of recursing without bound.
    Parsed deep(std::string(10000, '[') + std::string(10000, ']'));
    CHECK(deep.obj.t == ObjType::Arr);
}

TEST_CASE("lexer: literal string escapes") {
    std::string out;
    decodeLiteral("a\\nb\\t\\(\\)\\\\\\101\\7x", out);
    CHECK(out == std::string("a\nb\t()\\A\x07x"));
    decodeLiteral("line\\\ncontinued", out);
    CHECK(out == "linecontinued");
    decodeLiteral("trailing\\", out);
    CHECK(out == "trailing");
}
