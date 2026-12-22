// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <memory>
#include <memory_resource>
#include <string>
#include <vector>

#include "check.h"
#include "color/color.h"
#include "content/interpreter.h"
#include "displaylist/display_list.h"
#include "font/font.h"
#include "image/image.h"
#include "pdf_builder.h"
#include "raster/raster.h"
#include "syntax/document.h"
#include "syntax/lexer.h"
#include "syntax/writer.h"

#ifndef LEYENDA_TEST_FONT_DIR
#define LEYENDA_TEST_FONT_DIR "fonts"
#endif

using namespace leyenda;
using leyenda::test::PdfBuilder;
using leyenda::test::streamObj;
using leyenda::test::zlibCompress;

namespace {

class OwnedBytes final : public ByteSource {
public:
    explicit OwnedBytes(std::string s) : s_(std::move(s)) {}
    const uint8_t* data() const override { return reinterpret_cast<const uint8_t*>(s_.data()); }
    size_t size() const override { return s_.size(); }

private:
    std::string s_;
};

std::unique_ptr<Document> openStr(const std::string& s) {
    std::string err;
    return Document::open(std::make_unique<OwnedBytes>(s), err, "");
}

Obj parseText(const std::string& s, std::pmr::memory_resource* mr) {
    Parser ps{reinterpret_cast<const uint8_t*>(s.data()), reinterpret_cast<const uint8_t*>(s.data()) + s.size(), mr};
    return ps.parse();
}

std::string nameBytes(std::string_view raw) {
    std::string out;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '#' && i + 2 < raw.size() && hexValue(raw[i + 1]) >= 0 && hexValue(raw[i + 2]) >= 0) {
            out += char(hexValue(raw[i + 1]) << 4 | hexValue(raw[i + 2]));
            i += 2;
        } else {
            out += raw[i];
        }
    }
    return out;
}

std::string strBytes(const Obj& o) {
    std::string out;
    if (o.t == ObjType::Str) decodeLiteral(o.str(), out);
    else if (o.t == ObjType::HexStr) decodeHex(o.str(), out);
    return out;
}

// Same decoded content; integers and reals compare by value.
bool sameValue(const Obj& a, const Obj& b) {
    if (a.isNum() && b.isNum()) return a.num() == b.num();
    if (a.t != b.t) return false;
    switch (a.t) {
        case ObjType::Null: return true;
        case ObjType::Bool: return a.b == b.b;
        case ObjType::Ref: return a.ref.num == b.ref.num && a.ref.gen == b.ref.gen;
        case ObjType::Name: return nameBytes(a.str()) == nameBytes(b.str());
        case ObjType::Str:
        case ObjType::HexStr: return strBytes(a) == strBytes(b);
        case ObjType::Arr:
            if (a.a->v.size() != b.a->v.size()) return false;
            for (size_t i = 0; i < a.a->v.size(); ++i)
                if (!sameValue(a.a->v[i], b.a->v[i])) return false;
            return true;
        case ObjType::Dct:
            if (a.d->v.size() != b.d->v.size()) return false;
            for (size_t i = 0; i < a.d->v.size(); ++i)
                if (nameBytes(a.d->v[i].first) != nameBytes(b.d->v[i].first) ||
                    !sameValue(a.d->v[i].second, b.d->v[i].second))
                    return false;
            return true;
        default: return false;
    }
}

std::string written(const Obj& v) {
    std::string s;
    writeValue(s, v);
    return s;
}

// Writes 'v', parses the text back and compares.
bool roundTrips(const Obj& v, std::pmr::memory_resource* mr) {
    const std::string s = written(v);
    auto* keep = static_cast<char*>(mr->allocate(s.size() + 1, 1));  // parsed values point into the text
    std::copy(s.begin(), s.end(), keep);
    Parser ps{reinterpret_cast<const uint8_t*>(keep), reinterpret_cast<const uint8_t*>(keep) + s.size(), mr};
    const Obj back = ps.parse();
    ps.skipWs();
    return ps.p == ps.end && sameValue(v, back);
}

double readNumber(const std::string& s) {
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    bool isInt = false;
    int64_t iv = 0;
    return parseNumber(p, p + s.size(), isInt, iv);
}

// A 30 x 30 square filled with the colour 'rgb'.
std::string squareContent(const char* rgb) { return std::string(rgb) + " rg 10 10 30 30 re f"; }

PdfBuilder onePageDoc() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << >> >>");
    b.add(streamObj("/Filter /FlateDecode", zlibCompress(squareContent("1 0 0"))));
    return b;
}

// The colour of the page's pixel at (25, 75), device coordinates; 0 if the page did not render.
uint32_t centrePixel(const std::string& pdf) {
    auto doc = openStr(pdf);
    if (!doc || doc->pageCount() == 0) return 0;
    FontStore fonts(LEYENDA_TEST_FONT_DIR);
    ColorStore color(*doc, ColorOptions{});
    ImageStore images;
    images.color = &color;
    InterpOptions io;
    io.fonts = &fonts;
    io.images = &images;
    io.color = &color;
    const Page pg = doc->page(0);
    PageDL pd;
    interpretPage(*doc, pg, pd, io);
    Viewport vp = fitViewport(pd, pg.rotate, 100, 0);
    std::vector<uint32_t> px(size_t(vp.w) * size_t(vp.h), 0xffffffffu);
    RasterOptions ro;
    ro.threads = 1;
    rasterize(pd, vp, px.data(), ro, nullptr, nullptr);
    return vp.w == 100 && vp.h == 100 ? px[75 * 100 + 25] & 0xffffffu : 0;
}

bool noRepairs(const Document& d) {
    if (d.repaired()) return false;
    for (size_t k = 0; k < kRepairKinds; ++k)
        if (d.repairCount(Repair(k)) != 0) return false;
    return true;
}

const std::string kId1 = "0123456789abcdef", kId2 = "FEDCBA9876543210";

struct Applied {
    std::string pdf;
    std::string update;
};

// Appends an update to 'base' holding 'objs'; the kind of cross-reference follows the newest section. A
// cross-reference stream is numbered 'nextFree'.
Applied applyUpdate(const std::string& base, const std::vector<UpdateObject>& objs, uint32_t nextFree,
                    std::string_view newId, bool compress = true) {
    auto doc = openStr(base);
    Applied r;
    if (!doc) return r;
    UpdateOptions o;
    o.baseSize = base.size();
    o.baseEndsWithEol = !base.empty() && (base.back() == '\n' || base.back() == '\r');
    o.prevXref = doc->startXref();
    const Dict* t = doc->trailer().d;
    o.trailer = t;
    const Obj* ty = t->get("Type");
    o.xrefStream = ty && ty->isName("XRef");
    const Obj* sz = t->get("Size");
    o.size = uint32_t(sz ? sz->num() : 0);
    o.xrefStreamNum = nextFree;
    o.compress = compress;
    o.newId = newId;
    r.update = buildUpdate(objs, o);
    r.pdf = base + r.update;
    return r;
}

}  // namespace

TEST_CASE("writer: parsed values round-trip") {
    std::pmr::monotonic_buffer_resource arena;
    const std::vector<std::string> inputs = {
        "/Name#20With#23Hash",
        "/A#2fB#28#29",
        std::string("/high\x80\xff"),
        "/",
        "(simple)",
        "(nested (parens (deep)) here)",
        "(esc \\( \\) \\\\ \\n \\r \\t \\b \\f \\101 \\7 \\0123 \\q)",
        "(line\\\ncontinued\\\r\nagain)",
        std::string("(binary \x00\x01\xff\r\n end)", 18),
        "(abc",       // cut short by the end of the input
        "(ab(c",      // cut short with an open parenthesis
        "(ab\\",      // cut short after a backslash
        "<48656c6c6f>",
        "<4 8 6>",
        "<>",
        "0.000001",
        "-0",
        "-0.0",
        "123456789012345678",
        "-123456789012345",
        "3.14159",
        "-.002",
        "12345678901234567890123",
        "[1 0 R 2 5 R /A/B (x)<ab> true false null [[]] << >>]",
        "<< /Type /Page /Kids [1 0 R 2 0 R] /N null /S (x) /H <ab> /D << /X 1.5 /Y -3 >> /K#20ey 1 >>",
    };
    for (const std::string& in : inputs) {
        const Obj v = parseText(in, &arena);
        const bool ok = roundTrips(v, &arena);
        if (!ok) std::fprintf(stderr, "  no round trip: %s -> %s\n", in.c_str(), written(v).c_str());
        CHECK(ok);
    }
    // Spellings kept where they read back the same.
    CHECK_EQ(written(parseText("<< /Type /Page /Parent 2 0 R >>", &arena)), "<</Type/Page/Parent 2 0 R>>");
    CHECK_EQ(written(parseText("[ /A /B 1 -2 (x) <ab> ]", &arena)), "[/A/B 1 -2(x)<ab>]");
    CHECK_EQ(written(parseText("/A#20B", &arena)), "/A#20B");
    CHECK_EQ(written(parseText("(a\\)b (c))", &arena)), "(a\\)b (c))");
    CHECK_EQ(written(parseText("(ab(c", &arena)), "(ab\\(c)");
    CHECK_EQ(written(parseText("< 4a 4B >", &arena)), "<4a4B>");
    // A space only where two tokens would otherwise merge.
    std::string s = "/Key";
    writeValue(s, makeInt(5));
    CHECK_EQ(s, "/Key 5");
    s = "/Key";
    writeValue(s, makeName("V", &arena));
    CHECK_EQ(s, "/Key/V");
    Array* a = newArray(&arena);
    a->v.push_back(makeName("", &arena));
    a->v.push_back(makeInt(1));
    CHECK_EQ(written(makeArray(a)), "[/ 1]");
    CHECK(roundTrips(makeArray(a), &arena));
}

TEST_CASE("writer: reals") {
    CHECK_EQ(written(makeReal(0.000001)), "0.000001");
    CHECK_EQ(written(makeReal(1e-7)), "0.0000001");
    CHECK_EQ(written(makeReal(-0.0)), "0");
    CHECK_EQ(written(makeReal(0.1)), "0.1");
    CHECK_EQ(written(makeReal(1.5)), "1.5");
    CHECK_EQ(written(makeReal(-2.25)), "-2.25");
    CHECK_EQ(written(makeReal(100.0)), "100");
    CHECK_EQ(written(makeReal(1e20)), "100000000000000000000");
    CHECK_EQ(written(makeReal(1e-20)), "0");
    CHECK_EQ(written(makeReal(-1e-20)), "0");
    CHECK_EQ(written(makeReal(std::numeric_limits<double>::quiet_NaN())), "0");
    CHECK_EQ(written(makeReal(std::numeric_limits<double>::infinity())), "340282346638528860000000000000000000000");
    CHECK_EQ(written(makeInt(INT64_C(-9223372036854775807) - 1)), "-9223372036854775808");
    const double values[] = {1.0 / 3, 2.0 / 3, 123456.789, 0.7, 612.0001, 1e-5 / 3, 4.5e15, 9007199254740993.0,
                             1.2345678901234567e-3, 72.0 / 25.4, -1e10 / 7, 1e30 / 7};
    for (double v : values) {
        const std::string t = written(makeReal(v));
        CHECK(t.find_first_of("eE") == std::string::npos);
        const double back = readNumber(t);
        const bool close = std::fabs(back - v) <= std::max(std::fabs(v) * 1e-15, 1e-17);  // 17 decimals at most
        if (!close) std::fprintf(stderr, "  real %.17g -> %s -> %.17g\n", v, t.c_str(), back);
        CHECK(close);
    }
}

TEST_CASE("writer: values built in memory") {
    std::pmr::monotonic_buffer_resource arena;
    const std::string bin("a(b)\\c\r\n)(\x00\xff", 12);
    const Obj n = makeName("A B#(/\x80", &arena);
    CHECK_EQ(std::string(n.str()), "A#20B#23#28#2F#80");
    CHECK_EQ(written(n), "/A#20B#23#28#2F#80");
    CHECK(makeName("Type", &arena).isName("Type"));
    const Obj str = makeString(bin, &arena);
    CHECK_EQ(strBytes(str), bin);
    CHECK(roundTrips(str, &arena));
    const Obj hex = makeHexString(bin, &arena);
    CHECK_EQ(strBytes(hex), bin);
    CHECK(roundTrips(hex, &arena));
    // Stored forms that would not read back as they are: re-escaped from their bytes.
    Obj raw;
    raw.t = ObjType::Str;
    raw.sv = {"x)y", 3};
    CHECK_EQ(written(raw), "(x\\)y)");
    raw.sv = {"ab\\", 3};
    CHECK_EQ(written(raw), "(ab)");
    Obj badName;
    badName.t = ObjType::Name;
    badName.sv = {"a b/c", 5};
    CHECK_EQ(written(badName), "/a#20b#2Fc");

    Dict* d = newDict(&arena);
    dictSet(*d, "Type", makeName("Annot", &arena));
    dictSet(*d, makeKey("Sub Type", &arena), makeName("Text", &arena));
    Array* rect = newArray(&arena);
    for (double v : {10.0, 20.5, 30.25, 40.0}) rect->v.push_back(makeReal(v));
    dictSet(*d, "Rect", makeArray(rect));
    dictSet(*d, "Contents", makeString("Note (1)", &arena));
    dictSet(*d, "P", makeRef(3));
    dictSet(*d, "F", makeInt(4));
    dictSet(*d, "F", makeInt(5));  // replaces
    dictSet(*d, "Open", makeBool(false));
    CHECK_EQ(written(makeDict(d)),
             "<</Type/Annot/Sub#20Type/Text/Rect[10 20.5 30.25 40]/Contents(Note \\(1\\))/P 3 0 R/F 5/Open false>>");
    CHECK(roundTrips(makeDict(d), &arena));

    // Streams are only written as indirect objects.
    Dict* sd = newDict(&arena);
    dictSet(*sd, "Length", makeRef(9));
    dictSet(*sd, "Filter", makeName("FlateDecode", &arena));
    static const uint8_t data[] = {'a', 'b', 'c'};
    const Obj st = makeStream(sd, data, 3, &arena);
    std::string s;
    CHECK(!writeValue(s, st));
    CHECK_EQ(s, "null");
    s.clear();
    CHECK(writeIndirect(s, 7, 0, st));
    CHECK_EQ(s, "7 0 obj\n<</Filter/FlateDecode/Length 3>>\nstream\nabc\nendstream\nendobj\n");
    s.clear();
    CHECK(writeIndirect(s, 8, 2, makeInt(1)));
    CHECK_EQ(s, "8 2 obj\n1\nendobj\n");
}

namespace {

// The update tests: replaces the page (adding /Extra), its content stream (blue square, with a stale /Length)
// and adds a new object.
void checkUpdate(const std::string& base, bool streamKind) {
    std::pmr::monotonic_buffer_resource arena;
    auto doc = openStr(base);
    CHECK(doc != nullptr);
    if (!doc) return;
    CHECK(noRepairs(*doc));
    const size_t revs = doc->revisions().size();
    const Obj* sz = doc->trailer().d->get("Size");
    const uint32_t newNum = uint32_t(sz->num());

    Dict* page = newDict(&arena);
    for (const auto& kv : doc->page(0).dict->v) page->v.push_back(kv);
    dictSet(*page, "Extra", makeRef(newNum));
    Dict* sd = newDict(&arena);
    dictSet(*sd, "Length", makeRef(999));
    const std::string blue = squareContent("0 0 1");
    Dict* extra = newDict(&arena);
    dictSet(*extra, "Updated", makeBool(true));
    dictSet(*extra, "Label", makeString("v1 (first)", &arena));
    std::vector<UpdateObject> objs = {
        {3, 0, makeDict(page)},
        {4, 0, makeStream(sd, reinterpret_cast<const uint8_t*>(blue.data()), blue.size(), &arena)},
        {newNum, 0, makeDict(extra)},
    };
    const Applied a = applyUpdate(base, objs, newNum + 1, kId1);
    CHECK(a.pdf.compare(0, base.size(), base) == 0);
    CHECK_EQ(a.update.find("/Type/XRef") != std::string::npos, streamKind);
    CHECK_EQ(a.update.find("\nxref\n") != std::string::npos, !streamKind);
    CHECK_EQ(a.update.find("/Prev " + std::to_string(doc->startXref())) != std::string::npos, true);

    auto d1 = openStr(a.pdf);
    CHECK(d1 != nullptr);
    if (!d1) return;
    CHECK_EQ(d1->revisions().size(), revs + 1);
    const auto& last = d1->revisions().back();
    CHECK_EQ(last.eof, a.pdf.size() - 1);
    CHECK_EQ(last.entries.size(), streamKind ? 4u : 3u);
    CHECK_EQ(d1->pageCount(), 1u);
    const Obj ex = d1->resolve(*d1->page(0).dict->get("Extra"));
    CHECK(ex.t == ObjType::Dct && ex.d->get("Updated") && ex.d->get("Updated")->b);
    CHECK_EQ(strBytes(*ex.d->get("Label")), "v1 (first)");
    const Obj* id = d1->trailer().d->get("ID");
    CHECK(id && id->t == ObjType::Arr && id->a->v.size() == 2);
    if (id && id->t == ObjType::Arr && id->a->v.size() == 2) {
        CHECK_EQ(strBytes(id->a->v[0]), kId1);
        CHECK_EQ(strBytes(id->a->v[1]), kId1);
    }
    CHECK_EQ(centrePixel(base), 0x0000ffu);
    CHECK_EQ(centrePixel(a.pdf), 0xff0000u);
    CHECK(noRepairs(*d1));

    // A second update on top: /Prev chains through both.
    Dict* extra2 = newDict(&arena);
    dictSet(*extra2, "Updated", makeBool(true));
    dictSet(*extra2, "Label", makeString("v2", &arena));
    const std::string green = squareContent("0 1 0");
    Dict* sd2 = newDict(&arena);
    dictSet(*sd2, "Filter", makeName("FlateDecode", &arena));
    const std::string greenZ = zlibCompress(green);
    std::vector<UpdateObject> objs2 = {
        {newNum, 0, makeDict(extra2)},
        {4, 0, makeStream(sd2, reinterpret_cast<const uint8_t*>(greenZ.data()), greenZ.size(), &arena)},
    };
    const Applied b = applyUpdate(a.pdf, objs2, newNum + 2, kId2, false);
    CHECK_EQ(b.update.find("/Type/XRef") != std::string::npos, streamKind);
    auto d2 = openStr(b.pdf);
    CHECK(d2 != nullptr);
    if (!d2) return;
    CHECK_EQ(d2->revisions().size(), revs + 2);
    const Obj ex2 = d2->resolve(*d2->page(0).dict->get("Extra"));
    CHECK(ex2.t == ObjType::Dct && strBytes(*ex2.d->get("Label")) == "v2");
    CHECK(d2->objectAt(newNum, revs).t == ObjType::Dct);
    CHECK_EQ(strBytes(*d2->objectAt(newNum, revs).d->get("Label")), "v1 (first)");
    const Obj* id2 = d2->trailer().d->get("ID");
    CHECK(id2 && id2->t == ObjType::Arr && id2->a->v.size() == 2);
    if (id2 && id2->t == ObjType::Arr && id2->a->v.size() == 2) {
        CHECK_EQ(strBytes(id2->a->v[0]), kId1);
        CHECK_EQ(strBytes(id2->a->v[1]), kId2);
    }
    CHECK_EQ(centrePixel(b.pdf), 0x00ff00u);
    CHECK(noRepairs(*d2));
}

}  // namespace

TEST_CASE("writer: incremental update to a file with a cross-reference table") {
    checkUpdate(onePageDoc().build(), false);
}

TEST_CASE("writer: incremental update to a file with a cross-reference stream") {
    checkUpdate(onePageDoc().buildCompressed(), true);
}

TEST_CASE("writer: incremental update to a file without a final end-of-line") {
    for (bool compressed : {false, true}) {
        std::string base = compressed ? onePageDoc().buildCompressed() : onePageDoc().build();
        while (base.back() == '\n') base.pop_back();
        std::pmr::monotonic_buffer_resource arena;
        Dict* extra = newDict(&arena);
        dictSet(*extra, "N", makeInt(1));
        const uint32_t next = compressed ? 7 : 5;
        const Applied a = applyUpdate(base, {{next, 0, makeDict(extra)}}, next + 1, "");
        CHECK_EQ(a.update[0], '\n');
        auto d = openStr(a.pdf);
        CHECK(d != nullptr);
        if (!d) continue;
        CHECK(noRepairs(*d));
        CHECK_EQ(d->revisions().size(), 2u);
        const Obj o = d->resolveRef({next, 0});
        CHECK(o.t == ObjType::Dct && o.d->get("N") && o.d->get("N")->i == 1);
        CHECK(d->trailer().d->get("ID") == nullptr);
        const Obj* size = d->trailer().d->get("Size");
        CHECK(size && size->i == int64_t(compressed ? next + 2 : next + 1));
        CHECK_EQ(centrePixel(a.pdf), 0x0000ffu);
    }
}
