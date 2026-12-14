// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <cmath>
#include <string>

#include "check.h"
#include "function/function.h"
#include "pdf_builder.h"

using namespace lamina;
using lamina::test::PdfBuilder;
using lamina::test::streamObj;

namespace {

struct Fixture {
    std::string pdf;
    std::unique_ptr<Document> doc;
    explicit Fixture(PdfBuilder b) {
        pdf = b.build();
        std::string err;
        doc = Document::openMemory(reinterpret_cast<const uint8_t*>(pdf.data()), pdf.size(), err);
    }
    std::unique_ptr<PdfFunction> fn(uint32_t num) {
        Obj r;
        r.t = ObjType::Ref;
        r.ref = {num, 0};
        return PdfFunction::parse(*doc, r);
    }
};

PdfBuilder withFunctions(std::initializer_list<std::string> fns) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] >>");
    for (auto& f : fns) b.add(f);
    return b;
}

bool near(float a, float b) { return std::fabs(a - b) < 1e-3f; }

}  // namespace

TEST_CASE("function: exponential and stitching") {
    Fixture fx(withFunctions({
        "<< /FunctionType 2 /Domain [0 1] /C0 [0 0] /C1 [1 0.5] /N 2 >>",                       // 4
        "<< /FunctionType 2 /Domain [0 1] /C0 [1] /C1 [0] /N 1 >>",                             // 5
        "<< /FunctionType 3 /Domain [0 1] /Functions [4 0 R 4 0 R] /Bounds [0.5] /Encode [0 1 1 0] >>",  // 6
    }));
    CHECK(fx.doc != nullptr);
    if (!fx.doc) return;
    auto f = fx.fn(4);
    CHECK(f && f->nIn == 1 && f->nOut == 2);
    if (!f) return;
    float in = 0.5f, out[2];
    f->eval(&in, out);
    CHECK(near(out[0], 0.25f) && near(out[1], 0.125f));
    in = 2.f;  // clipped to the domain
    f->eval(&in, out);
    CHECK(near(out[0], 1.f));
    auto s = fx.fn(6);
    CHECK(s != nullptr);
    if (!s) return;
    in = 0.25f;  // first half maps to 0..1
    s->eval(&in, out);
    CHECK(near(out[0], 0.25f));
    in = 0.75f;  // second half is reversed
    s->eval(&in, out);
    CHECK(near(out[0], 0.25f));
}

TEST_CASE("function: PostScript calculator") {
    Fixture fx(withFunctions({
        streamObj("/FunctionType 4 /Domain [0 1 0 1] /Range [0 1 0 1]",
                  "{ 2 copy mul 3 1 roll add 2 div exch dup 0.5 gt { pop 1 } { pop 0 } ifelse }"),
    }));
    CHECK(fx.doc != nullptr);
    if (!fx.doc) return;
    auto f = fx.fn(4);
    CHECK(f && f->nIn == 2 && f->nOut == 2);
    if (!f) return;
    float in[2] = {0.5f, 0.8f}, out[2];
    f->eval(in, out);
    // Stack after: (x+y)/2 = 0.65, then x*y = 0.4 -> 0.4 > 0.5 ? no -> 0
    CHECK(near(out[0], 0.65f));
    CHECK(near(out[1], 0.f));
}

TEST_CASE("function: sampled") {
    // 1-in 1-out, 3 samples of 8 bits: 0, 255, 0 (a tent).
    std::string samples = std::string("\x00\xff\x00", 3);
    Fixture fx(withFunctions({
        streamObj("/FunctionType 0 /Domain [0 1] /Range [0 1] /Size [3] /BitsPerSample 8", samples),
    }));
    CHECK(fx.doc != nullptr);
    if (!fx.doc) return;
    auto f = fx.fn(4);
    CHECK(f != nullptr);
    if (!f) return;
    float in = 0.5f, out;
    f->eval(&in, &out);
    CHECK(near(out, 1.f));
    in = 0.25f;
    f->eval(&in, &out);
    CHECK(near(out, 0.5f));
}

TEST_CASE("function: malformed definitions are rejected") {
    Fixture fx(withFunctions({
        "<< /FunctionType 7 >>",
        "<< /FunctionType 3 /Domain [0 1] /Functions [5 0 R] /Bounds [] /Encode [0 1] >>",  // self-reference
        streamObj("/FunctionType 0 /Domain [0 1] /Range [0 1] /Size [100000000] /BitsPerSample 8", "x"),
    }));
    CHECK(fx.doc != nullptr);
    if (!fx.doc) return;
    CHECK(fx.fn(4) == nullptr);
    fx.fn(5);  // must terminate
    CHECK(fx.fn(6) == nullptr);
}
