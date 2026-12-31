// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The calculator-function fast path against the general evaluator: the same output, bit for bit, on what the fast
// path accepts, and the general evaluator on what it does not.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "check.h"
#include "fastpath/fast_paths.h"
#include "function/fast_calculator.h"
#include "function/function.h"
#include "pdf_builder.h"

using namespace leyenda;
using leyenda::test::PdfBuilder;
using leyenda::test::streamObj;

namespace {

struct Pair {
    std::string pdf;
    std::unique_ptr<Document> doc;
    std::unique_ptr<PdfFunction> general, fast;
    bool accepted = false;
};

// Parses the function twice: once as is, once through the fast path.
Pair build(const std::string& dict, const std::string& ps, uint32_t paths = 0xffffffffu) {
    Pair p;
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] >>");
    b.add(streamObj(dict, ps));
    p.pdf = b.build();
    std::string err;
    p.doc = Document::openMemory(reinterpret_cast<const uint8_t*>(p.pdf.data()), p.pdf.size(), err);
    if (!p.doc) return p;
    Obj r;
    r.t = ObjType::Ref;
    r.ref = {4, 0};
    p.general = PdfFunction::parse(*p.doc, r);
    std::unique_ptr<PdfFunction> g = PdfFunction::parse(*p.doc, r);
    const PdfFunction* raw = g.get();
    p.fast = fastCalculator(*p.doc, r, std::move(g), paths);
    p.accepted = p.fast && p.fast.get() != raw;
    return p;
}

// Both forms on a grid of points over [x0, x1] x [y0, y1], one at a time and in batches: the same bits.
int differences(const Pair& p, int nOut, double x0, double x1, double y0, double y1, int w) {
    std::vector<double> in;
    for (int j = 0; j < w; ++j)
        for (int i = 0; i < w; ++i) {
            in.push_back(x0 + (x1 - x0) * (i + 0.5) / w);
            in.push_back(y0 + (y1 - y0) * (j + 0.5) / w);
        }
    in.insert(in.end(), {std::nan(""), 0.0, -0.0, 0.0, 1e300, -1e300});
    const int n = int(in.size() / 2);
    const size_t no = size_t(nOut);
    std::vector<float> a(size_t(n) * no), b(a.size()), c(no), d(no);
    for (int at = 0; at < n; at += 97) {
        const int m = std::min(97, n - at);
        p.general->evalBatchD(in.data() + 2 * at, a.data() + size_t(at) * size_t(nOut), m);
        p.fast->evalBatchD(in.data() + 2 * at, b.data() + size_t(at) * size_t(nOut), m);
    }
    int bad = std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) != 0;
    for (int i = 0; i < n; i += 13) {
        p.general->evalD(&in[size_t(2 * i)], c.data());
        p.fast->evalD(&in[size_t(2 * i)], d.data());
        bad += std::memcmp(c.data(), d.data(), c.size() * sizeof(float)) != 0;
    }
    return bad;
}

// An escape-time step, written one of three equivalent ways by form: 2x as x + x or 2 * x, b - a as -(a - b),
// a < b as not (a >= b), x + 1 as x - -1.
const char* kForms[] = {
    "2 copy dup mul exch dup mul add 4 lt { 2 copy mul 2 mul 3 1 roll dup mul exch dup mul exch sub 4 index add "
    "exch 3 index add 3 -1 roll 1 add 3 1 roll } if\n",
    "2 copy dup mul exch dup mul add 4 ge not { 2 copy mul dup add 3 -2 roll dup mul exch dup mul sub neg 4 index "
    "add exch 3 index add 3 2 roll -1 sub 3 1 roll } if\n",
    "2 copy 0 index mul exch dup mul exch add 4 exch gt { 2 copy exch mul 2 exch mul 3 1 roll dup mul exch 1 copy "
    "mul exch sub 4 index exch add 2 1 roll 3 index add 3 -1 roll 1 exch add 3 -2 roll } if\n",
};

std::string escapeTime(int n, int odd = -1, const std::string& oddStep = "") {
    std::string ps = "{ 0 0 0\n";
    for (int i = 0; i < n; ++i) ps += i == odd ? oddStep : kForms[(i * 5 + i / 7) % 3];
    return ps + "pop pop 3 1 roll pop pop " + std::to_string(n) + " div }";
}

}  // namespace

TEST_CASE("fast calculator: an iteration written several equivalent ways") {
    const Pair p = build("/FunctionType 4 /Domain [-2 1 -1.5 1.5] /Range [0 1]", escapeTime(2000));
    CHECK(p.doc && p.general && p.fast);
    if (!p.fast) return;
    CHECK(p.accepted);
    CHECK(p.fast->cost() == p.general->cost());
    CHECK(differences(p, 1, -2, 1, -1.5, 1.5, 48) == 0);
    CHECK(differences(p, 1, -0.75, -0.74, 0.1, 0.11, 24) == 0);  // near the boundary: long, varied escapes
}

TEST_CASE("fast calculator: a step that differs in one operator is not folded with the others") {
    // Step 1000 squares with a different sign (x^2 + y^2 where the others take x^2 - y^2): the result changes for
    // points that live that long, so a fast path folding it with its neighbours would show.
    const std::string odd = "2 copy dup mul exch dup mul add 4 lt { 2 copy mul 2 mul 3 1 roll dup mul exch dup mul add "
                            "4 index add exch 3 index add 3 -1 roll 1 add 3 1 roll } if\n";
    const Pair p = build("/FunctionType 4 /Domain [-2 1 -1.5 1.5] /Range [0 1]", escapeTime(2000, 1000, odd));
    const Pair q = build("/FunctionType 4 /Domain [-2 1 -1.5 1.5] /Range [0 1]", escapeTime(2000));
    CHECK(p.fast && q.fast);
    if (!p.fast || !q.fast) return;
    CHECK(differences(p, 1, -2, 1, -1.5, 1.5, 48) == 0);
    // and it does change some values
    int changed = 0;
    for (int i = 0; i < 400; ++i) {
        const double c[2] = {-2 + 3 * (i % 20 + 0.5) / 20, -1.5 + 3 * (i / 20 + 0.5) / 20};
        float a = 0, b = 0;
        p.fast->evalD(c, &a);
        q.fast->evalD(c, &b);
        changed += a != b;
    }
    CHECK(changed > 0);
}

TEST_CASE("fast calculator: comparisons with NaN and subtractions to zero keep their written form") {
    // A trap whose test is written lt or ge not (different on NaN), and an exch sub or sub neg that gives 0 or -0;
    // 1/x makes the zero's sign visible.
    std::string ps = "{ 0 0 0\n";
    for (int i = 0; i < 1200; ++i) {
        ps += kForms[i % 3];
        ps += i % 2 ? "2 copy sub neg 0 eq { 1 index 0.5 mul 2 index sub neg 1 exch div 0 lt { pop 0 } if } if\n"
                    : "2 copy exch sub 0 eq { 1 index 0.5 mul 2 index exch sub 1 exch div 0 lt { pop 0 } if } if\n";
    }
    ps += "pop pop 3 1 roll pop pop 1200 div }";
    const Pair p = build("/FunctionType 4 /Domain [-2 1 -1.5 1.5] /Range [0 1]", ps);
    CHECK(p.fast);
    if (!p.fast) return;
    CHECK(differences(p, 1, -2, 1, -1.5, 1.5, 40) == 0);
}

TEST_CASE("fast calculator: integer rounds of a Feistel network") {
    // Linear rounds modulo a prime, a quadratic round in the middle, then 12-bit rounds mixing by add and xor.
    std::string ps = "{ cvi exch cvi exch\n";
    for (int i = 0; i < 2001; ++i) {
        const int k = (i * 7919) % 3001, c = 2 + (i * 104729) % 2999;
        if (i == 1000) ps += "dup dup mul " + std::to_string(k) + " add 3 -1 roll add 3001 mod\n";
        else if (i < 1500) ps += "dup " + std::to_string(c) + " mul " + std::to_string(k) + " add 3 -1 roll add 3001 mod\n";
        else ps += "dup " + std::to_string(c % 4096) + " mul " + std::to_string(k) + " add 3 -1 roll " + (i % 2 ? "xor" : "add") +
                   (i % 3 ? " 4095 and\n" : " 4096 mod\n");
    }
    ps += "exch 4095 div exch 4095 div 1 2 index sub }";
    const Pair p = build("/FunctionType 4 /Domain [0 1000 0 1000] /Range [0 1 0 1 0 1]", ps);
    CHECK(p.fast);
    if (!p.fast) return;
    CHECK(p.accepted);
    CHECK(differences(p, 3, 0, 1000, 0, 1000, 40) == 0);
    CHECK(differences(p, 3, 0, 3, 997, 1000, 8) == 0);
}

TEST_CASE("fast calculator: rounds whose values could leave the integers are left to the general evaluator") {
    // Quadratic rounds modulo 30011 fit 31 bits from inputs below 30011, not from inputs up to 1e9.
    std::string ps = "{ cvi exch cvi exch\n";
    for (int i = 0; i < 1200; ++i) ps += "dup dup mul 7 add 3 -1 roll add 30011 mod\n";
    ps += "exch 30011 div exch 30011 div }";
    const Pair p = build("/FunctionType 4 /Domain [0 1e9 0 1e9] /Range [0 1 0 1]", ps);
    CHECK(p.fast);
    if (!p.fast) return;
    CHECK(!p.accepted);
    const Pair q = build("/FunctionType 4 /Domain [0 1000 0 1000] /Range [0 1 0 1]", ps);
    CHECK(q.accepted);
    if (q.fast) CHECK(differences(q, 2, 0, 1000, 0, 1000, 32) == 0);
}

TEST_CASE("fast calculator: small functions keep the general evaluator") {
    const Pair p = build("/FunctionType 4 /Domain [0 1] /Range [0 1]", "{ dup 0.5 lt { 2 mul } { 1 exch sub } ifelse }");
    CHECK(p.fast && !p.accepted);
}

TEST_CASE("fast calculator: rounds modulo powers of two on short lanes") {
    // Stretches modulo 4096 and 65536 (by mod and by and, mixing by add and xor, products up to 2^31), and a
    // single such round between rounds modulo a prime, whose new x must stay its unreduced input.
    std::string ps = "{ cvi exch cvi exch\ndup 7 mul 11 add 3 -1 roll add 4096 mod\n";  // y up to 10^5 becomes x
    for (int i = 0; i < 1600; ++i) {
        const int k = (i * 7919) % 4001, c = 2 + (i * 104729) % 4093;
        const int part = i / 400;
        const std::string mix = i % 3 ? "add" : "xor";
        if (part == 0 || part == 2 || i == 1000)
            ps += (i % 2 ? "dup dup mul " : "dup " + std::to_string(c) + " mul ") + std::to_string(k) + " add 3 -1 roll add 30011 mod\n";
        else if (part == 1)
            ps += (i % 2 ? "dup dup mul " : "dup " + std::to_string(c) + " mul ") + std::to_string(k) + " add 3 -1 roll " + mix +
                  (i % 4 < 2 ? " 4095 and\n" : " 4096 mod\n");
        else
            ps += "dup " + std::to_string(2 + (i * 104729) % 29999) + " mul " + std::to_string(k) + " add 3 -1 roll " + mix +
                  (i % 2 ? " 65535 and\n" : " 65536 mod\n");
        if (i == 1100) ps += "dup 7 mul 11 add 3 -1 roll add 4096 mod\n";  // a lone round modulo 2^12
    }
    ps += "exch 65535 div exch 65535 div }";
    const std::string dict = "/FunctionType 4 /Domain [0 100000 0 100000] /Range [0 1 0 1]";
    const Pair on = build(dict, ps), off = build(dict, ps, ~uint32_t(kFastCalcLanes16));
    CHECK(on.accepted && off.accepted);
    if (!on.accepted || !off.accepted) return;
    CHECK(differences(on, 2, 0, 100000, 0, 100000, 40) == 0);
    CHECK(differences(off, 2, 0, 100000, 0, 100000, 40) == 0);
    CHECK(differences(on, 2, 99990, 100000, 99990, 100000, 8) == 0);
}
