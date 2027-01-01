// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "cpu/cpu.h"
#include "cpu/per_thread.h"
#include "function/function.h"
#include "function/intloop.h"
#include "gpu/gpu.h"
#include "pdf_builder.h"

#if defined(_WIN32)
// Declared here: <windows.h> defines near and far as macros.
extern "C" __declspec(dllimport) int __stdcall IsProcessorFeaturePresent(unsigned long feature);
#endif

using namespace leyenda;
using leyenda::test::PdfBuilder;
using leyenda::test::streamObj;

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

TEST_CASE("function: stitching with many pieces") {
    // The standard sets no limit on the pieces: 3000 alternating pieces, each referring to one of two
    // functions, the value found by its bounds.
    constexpr int kPieces = 3000;
    std::string fns, bounds, encode;
    for (int k = 0; k < kPieces; ++k) {
        fns += k % 2 ? "5 0 R " : "4 0 R ";
        encode += "0 1 ";
        if (k) bounds += std::to_string(double(k) / kPieces) + " ";
    }
    Fixture fx(withFunctions({
        "<< /FunctionType 2 /Domain [0 1] /C0 [0] /C1 [1] /N 1 >>",  // 4: rising
        "<< /FunctionType 2 /Domain [0 1] /C0 [1] /C1 [0] /N 1 >>",  // 5: falling
        "<< /FunctionType 3 /Domain [0 1] /Functions [" + fns + "] /Bounds [" + bounds + "] /Encode [" + encode + "] >>",
    }));
    CHECK(fx.doc != nullptr);
    if (!fx.doc) return;
    auto s = fx.fn(6);
    CHECK(s != nullptr);
    if (!s) return;
    float out = 0;
    float in = (2.f + 0.25f) / kPieces;  // a quarter into piece 2 (rising)
    s->eval(&in, &out);
    CHECK(std::fabs(out - 0.25f) < 0.01f);
    in = (2999.f + 0.25f) / kPieces;  // a quarter into the last piece (falling)
    s->eval(&in, &out);
    CHECK(std::fabs(out - 0.75f) < 0.01f);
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

TEST_CASE("function: PostScript constants and double inputs keep their precision") {
    // (x - 0.1) x 1e9: zero for the input 0.1 only if neither the constant nor the input was rounded to a float
    // (0.1f is 1.49e-9 away from 0.1).
    Fixture fx(withFunctions({streamObj("/FunctionType 4 /Domain [0 1] /Range [-10 10]", "{ 0.1 sub 1000000000 mul }")}));
    CHECK(fx.doc != nullptr);
    if (!fx.doc) return;
    auto f = fx.fn(4);
    CHECK(f != nullptr);
    if (!f) return;
    const double in[3] = {0.1, 0.1, 0.1};
    float one = 9, batch[3] = {9, 9, 9};
    f->evalD(in, &one);
    f->evalBatchD(in, batch, 3);
    CHECK(std::fabs(one) < 1e-3f);
    for (float v : batch) CHECK(std::fabs(v) < 1e-3f);
    const float inF = 0.1f;
    f->eval(&inF, &one);  // a float input is the float's own value
    CHECK(std::fabs(one - 1.49f) < 0.01f);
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

namespace {

// Mandelbrot escape count of c = (x, y) after at most n steps, as the PostScript below computes it.
int escapeCount(double cx, double cy, int n) {
    double zx = 0, zy = 0;
    int k = 0;
    for (int i = 0; i < n; ++i) {
        if (!(zx * zx + zy * zy < 4)) continue;
        const double t = zx * zx - zy * zy + cx;
        zy = 2 * zx * zy + cy;
        zx = t;
        ++k;
    }
    return k;
}

// The iteration unrolled n times (the language has no loops): stack cx cy k zx zy.
std::string mandelbrot(int n) {
    std::string s = "{ 0 0 0\n";
    for (int i = 0; i < n; ++i)
        s += "2 copy dup mul exch dup mul add 4 lt {2 copy mul 2 mul 3 1 roll dup mul exch dup mul exch sub 4 index add "
             "exch 3 index add 3 -1 roll 1 add 3 1 roll} if\n";
    return s + "pop pop 3 1 roll pop pop " + std::to_string(n) + " div }";
}

}  // namespace

TEST_CASE("function: PostScript with thousands of unrolled iterations") {
    const int n = 3000;  // ~120,000 operators
    Fixture fx(withFunctions({
        streamObj("/FunctionType 4 /Domain [-2 1 -1.5 1.5] /Range [0 1]", mandelbrot(n)),
    }));
    CHECK(fx.doc != nullptr);
    if (!fx.doc) return;
    auto f = fx.fn(4);
    CHECK(f != nullptr);
    if (!f) return;
    // Points that escape at once, late, never (inside the set), and on both sides of the boundary.
    std::vector<float> in;
    for (int i = 0; i < 37; ++i) {
        const double t = i / 36.0;
        in.push_back(float(-2 + 3 * t));
        in.push_back(float(-1.2 + 1.5 * t * t));
    }
    in.insert(in.end(), {-0.5f, 0.f, 0.25f, 0.5f, -0.75f, 0.1f, -1.f, 0.f, 0.3f, 0.f});
    const int pts = int(in.size() / 2);
    std::vector<float> batch(static_cast<size_t>(pts));
    f->evalBatch(in.data(), batch.data(), pts);
    int bad = 0;
    for (int i = 0; i < pts; ++i) {
        float one;
        f->eval(&in[size_t(2 * i)], &one);
        const float want = float(escapeCount(in[size_t(2 * i)], in[size_t(2 * i + 1)], n)) / n;
        bad += !(std::fabs(one - want) < 1e-6f) || one != batch[size_t(i)];
    }
    CHECK(bad == 0);
}

TEST_CASE("function: PostScript branches, and stacks whose depth depends on the input") {
    Fixture fx(withFunctions({
        streamObj("/FunctionType 4 /Domain [0 1] /Range [0 1]", "{ dup 0.5 lt { 2 mul } { 1 exch sub } ifelse }"),
        // The 'if' leaves one more value when taken: run on the stack, not in registers.
        streamObj("/FunctionType 4 /Domain [0 1] /Range [0 1]", "{ dup 0.5 gt { dup } if pop }"),
        // A block repeated that keeps changing the stack: every copy runs.
        streamObj("/FunctionType 4 /Domain [0 1] /Range [0 100]",
                  "{ 1 add 1 add 1 add 1 add 1 add 1 add 1 add 1 add 1 add 1 add }"),
    }));
    CHECK(fx.doc != nullptr);
    if (!fx.doc) return;
    auto tent = fx.fn(4), uneven = fx.fn(5), count = fx.fn(6);
    CHECK(tent && uneven && count);
    if (!tent || !uneven || !count) return;
    float in[20], out[20];
    for (int i = 0; i < 20; ++i) in[i] = (i + 0.5f) / 20;
    tent->evalBatch(in, out, 20);
    int bad = 0;
    for (int i = 0; i < 20; ++i) bad += !near(out[i], in[i] < 0.5f ? 2 * in[i] : 1 - in[i]);
    CHECK(bad == 0);
    uneven->evalBatch(in, out, 20);
    bad = 0;
    for (int i = 0; i < 20; ++i) bad += !near(out[i], in[i] > 0.5f ? in[i] : 0.f);
    CHECK(bad == 0);
    float x = 0.25f, y;
    count->eval(&x, &y);
    CHECK(near(y, 10.25f));
}

TEST_CASE("function: PostScript repeats that cycle give the same result as running every pass") {
    std::string flip = "{ 0\n", wrap = "{ 0\n";
    for (int i = 0; i < 1001; ++i) {
        flip += "exch 1 exch sub exch 1 add\n";     // x flips with period 2; n only counts
        wrap += "1 add dup 7 ge { 7 sub } if\n";    // n counts modulo 7: it decides a branch
    }
    flip += "}";
    wrap += "}";
    Fixture fx(withFunctions({
        streamObj("/FunctionType 4 /Domain [0 1] /Range [0 1 0 2000]", flip),
        streamObj("/FunctionType 4 /Domain [0 1] /Range [0 1 0 2000]", wrap),
    }));
    CHECK(fx.doc != nullptr);
    if (!fx.doc) return;
    auto f = fx.fn(4), g = fx.fn(5);
    CHECK(f && g);
    if (!f || !g) return;
    float in[20], out[40], one[2];
    for (int i = 0; i < 20; ++i) in[i] = (i + 0.5f) / 20;
    f->evalBatch(in, out, 20);
    int bad = 0;
    for (int i = 0; i < 20; ++i) {
        f->eval(&in[i], one);
        bad += !near(out[2 * i], 1 - in[i]) || out[2 * i + 1] != 1001.f || one[0] != out[2 * i] || one[1] != 1001.f;
    }
    CHECK(bad == 0);
    g->evalBatch(in, out, 20);
    bad = 0;
    for (int i = 0; i < 20; ++i) {
        g->eval(&in[i], one);
        bad += out[2 * i] != in[i] || out[2 * i + 1] != float(1001 % 7) || one[1] != out[2 * i + 1];
    }
    CHECK(bad == 0);
}

TEST_CASE("function: PostScript escape-time loops, points that stop at very different passes") {
    // z -> z^2 + c while |z| < 2, counted, in two runs of different blocks with code between them: some points
    // leave at once, some cycle, some run every pass.
    std::string s = "{ 0 0 0\n";
    const char* step = "2 copy dup mul exch dup mul add 4 lt { 2 copy mul 2 mul 3 1 roll dup mul exch dup mul exch sub "
                       "4 index add exch 3 index add 3 -1 roll 1 add 3 1 roll } if\n";
    const char* trap = "2 copy dup mul exch dup mul add 4 lt { 2 copy mul 2 mul 3 1 roll dup mul exch dup mul exch sub "
                       "4 index add exch 3 index add 3 -1 roll 1 add 3 1 roll } if 1 index 40 mul sin 0.999 gt { 3 -1 roll 7 add 3 1 roll } if\n";
    for (int i = 0; i < 300; ++i) s += step;
    s += "3 -1 roll 2 div 3 1 roll\n";
    for (int i = 0; i < 700; ++i) s += trap;
    s += "pop pop 3 1 roll pop pop 10000 div 0 0 }";
    Fixture fx(withFunctions({streamObj("/FunctionType 4 /Domain [-2 1 -1.5 1.5] /Range [0 100 0 1 0 1]", s)}));
    auto f = fx.fn(4);
    CHECK(f != nullptr);
    if (!f) return;
    const int pts = 400;
    std::vector<float> in;
    for (int i = 0; i < pts; ++i) {
        in.push_back(-2.f + 3.f * float((i * 37) % 400) / 400.f + 0.003f);
        in.push_back(-1.5f + 3.f * float((i * 101) % 400) / 400.f + 0.001f);
    }
    std::vector<float> got(size_t(pts) * 3);
    f->evalBatch(in.data(), got.data(), pts);
    int bad = 0, kinds[3] = {};
    for (int i = 0; i < pts; ++i) {
        const double cx = in[size_t(2 * i)], cy = in[size_t(2 * i + 1)];
        double x = 0, y = 0, n = 0;
        auto iterate = [&] {
            if (x * x + y * y < 4) {
                const double t = x * y * 2;
                x = x * x - y * y + cx;
                y = t + cy;
                n += 1;
            }
        };
        for (int k = 0; k < 300; ++k) iterate();
        n /= 2;
        for (int k = 0; k < 700; ++k) {
            iterate();
            if (std::sin(x * 40 * 0.017453292519943295) > double(0.999f)) n += 7;  // degrees
        }
        kinds[n < 20 ? 0 : n < 800 ? 1 : 2]++;
        float one[3];
        f->eval(&in[size_t(2 * i)], one);
        bad += got[size_t(3 * i)] != float(n / 10000) || one[0] != got[size_t(3 * i)];
    }
    CHECK(bad == 0);
    CHECK(kinds[0] > 0 && kinds[1] > 0 && kinds[2] > 0);
}

TEST_CASE("function: PostScript steps written in different but equivalent ways") {
    // The same iteration as mandelbrot(), each copy written one of several ways: operands of add and mul
    // swapped, comparisons mirrored, constants subtracted as negated sums, rolls by equivalent amounts,
    // copies of the top through index and copy.
    const char* forms[] = {
        "2 copy dup mul exch dup mul add 4 lt {2 copy mul 2 mul 3 1 roll dup mul exch dup mul exch sub 4 index add "
        "exch 3 index add 3 -1 roll 1 add 3 1 roll} if\n",
        "2 copy 0 index mul 2 1 roll dup mul exch add 4 exch gt {2 copy mul 2 exch mul 3 -2 roll 1 copy mul exch dup "
        "mul exch sub 4 index exch add exch 3 index add 3 2 roll 1 exch add 3 1 roll} if\n",
        "2 copy dup mul exch dup mul add 4 lt {2 copy exch mul 2 mul 3 1 roll dup mul 2 -1 roll dup mul exch sub 4 "
        "index add exch 3 index add 3 -1 roll -1 neg add 3 -2 roll} if\n",
        "2 copy 1 copy mul exch dup mul exch add 4.0 lt {2 copy mul 2. mul 3 7 roll dup mul exch 0 index mul exch sub "
        "4 index add exch 3 index exch add 3 -1 roll -1 sub 3 1 roll} if\n",
    };
    const int n = 2000;
    std::string s = "{ 0 0 0\n";
    for (int i = 0; i < n; ++i) s += forms[(i * 7 + i / 3) % 4];
    s += "pop pop 3 1 roll pop pop " + std::to_string(n) + " div }";
    Fixture fx(withFunctions({streamObj("/FunctionType 4 /Domain [-2 1 -1.5 1.5] /Range [0 1]", s)}));
    CHECK(fx.doc != nullptr);
    if (!fx.doc) return;
    auto f = fx.fn(4);
    CHECK(f != nullptr);
    if (!f) return;
    std::vector<float> in;
    for (int i = 0; i < 40; ++i) {
        const double t = i / 39.0;
        in.push_back(float(-2 + 3 * t));
        in.push_back(float(-1.2 + 1.5 * t * t));
    }
    in.insert(in.end(), {-0.5f, 0.f, 0.25f, 0.5f, -0.75f, 0.1f, -1.f, 0.f, 0.3f, 0.f});
    const int pts = int(in.size() / 2);
    std::vector<float> batch(static_cast<size_t>(pts));
    f->evalBatch(in.data(), batch.data(), pts);
    int bad = 0;
    for (int i = 0; i < pts; ++i) {
        float one;
        f->eval(&in[size_t(2 * i)], &one);
        const float want = float(escapeCount(in[size_t(2 * i)], in[size_t(2 * i + 1)], n)) / n;
        bad += !(std::fabs(one - want) < 1e-6f) || one != batch[size_t(i)];
    }
    CHECK(bad == 0);
}

TEST_CASE("function: PostScript with thousands of distinct constants") {
    // Integer rounds (x, y) -> (y, (x + y*y + k) mod 4093), a different k in each: no two rounds alike.
    const int rounds = 3000;
    std::vector<int> keys;
    uint32_t r = 12345;
    for (int i = 0; i < rounds; ++i) {
        r = r * 1103515245u + 12345u;
        keys.push_back(int(r >> 8) % 4093);
    }
    std::string s = "{ cvi exch cvi exch\n";
    for (int k : keys) s += "dup dup mul " + std::to_string(k) + " add 3 -1 roll add 4093 mod\n";
    s += "exch 4092 div exch 4092 div 1 2 index sub }";
    Fixture fx(withFunctions({streamObj("/FunctionType 4 /Domain [0 1000 0 1000] /Range [0 1 0 1 0 1]", s)}));
    CHECK(fx.doc != nullptr);
    if (!fx.doc) return;
    auto f = fx.fn(4);
    CHECK(f != nullptr);
    if (!f) return;
    const int pts = 150;  // more than one batch of the widest kind
    std::vector<float> in, batch(size_t(pts) * 3);
    for (int i = 0; i < pts; ++i) {
        in.push_back(float((i * 37) % 1000) + 0.5f);
        in.push_back(float((i * 101) % 1000) + 0.25f);
    }
    f->evalBatch(in.data(), batch.data(), pts);
    int bad = 0;
    for (int i = 0; i < pts; ++i) {
        int64_t x = int64_t(in[size_t(2 * i)]), y = int64_t(in[size_t(2 * i + 1)]);
        for (int k : keys) {
            const int64_t t = (x + y * y + k) % 4093;
            x = y;
            y = t;
        }
        const float want[3] = {float(double(x) / 4092), float(double(y) / 4092), float(1 - double(x) / 4092)};
        float one[3];
        f->eval(&in[size_t(2 * i)], one);
        for (int c = 0; c < 3; ++c) bad += !near(one[c], want[c]) || one[c] != batch[size_t(3 * i + c)];
    }
    CHECK(bad == 0);
}

TEST_CASE("function: PostScript rounds that differ in their constants, every kind of value") {
    // Rounds (x, y) -> (y, f(x, y, k)) with a key per round; each program is checked point by point against the
    // same arithmetic in 64-bit integers or doubles, through single evaluation and batches of every width.
    struct Case { const char* round; int64_t (*f)(int64_t, int64_t, int64_t); bool reals; int lo, hi; const char* pre; };
    const Case cases[] = {
        // negative values: mod and idiv take the dividend's sign
        {"dup dup mul neg K sub 3 -1 roll sub 4093 mod\n",
         [](int64_t x, int64_t y, int64_t k) { return (-(y * y) - k - x) % 4093; }, false, -1000, 1000, "cvi exch cvi exch"},
        {"dup K mul 3 -1 roll add 7 idiv 1000 mod\n",
         [](int64_t x, int64_t y, int64_t k) { return ((y * k + x) / 7) % 1000; }, false, -1000, 1000, "cvi exch cvi exch"},
        // past 2^24: computed in double precision
        {"dup dup mul K add 3 -1 roll add 40000 mod\n",
         [](int64_t x, int64_t y, int64_t k) { return (x + y * y + k) % 40000; }, false, 0, 1000, "cvi exch cvi exch"},
        // reals: not integers
        {"dup 0.5 mul K add 3 -1 roll add 97 mod\n", nullptr, true, 0, 1000, ""},
    };
    for (const Case& c : cases) {
        const int rounds = 40;
        std::vector<int> keys;
        uint32_t r = 777;
        for (int i = 0; i < rounds; ++i) {
            r = r * 1103515245u + 12345u;
            keys.push_back(int(r >> 8) % 1000);
        }
        std::string body;
        for (int k : keys) {
            std::string t = c.round;
            t.replace(t.find('K'), 1, std::to_string(k));
            body += t;
        }
        for (const bool branch : {false, true}) {
            // inside a branch the rounds run under lane masks
            std::string s = std::string("{ ") + c.pre + "\n" + (branch ? "1 index 0 ge { " : "") + body +
                            (branch ? "} if " : "") + "exch 4096 div exch 4096 div 0 }";
            Fixture fx(withFunctions({streamObj("/FunctionType 4 /Domain [-1000 1000 -1000 1000] /Range [-1000000 1000000 -1000000 1000000 0 1]", s)}));
            auto f = fx.fn(4);
            CHECK(f != nullptr);
            if (!f) return;
            const int pts = 300;
            std::vector<float> in;
            for (int i = 0; i < pts; ++i) {
                in.push_back(float(c.lo + (i * 37) % (c.hi - c.lo)) + 0.5f);
                in.push_back(float(c.lo + (i * 101) % (c.hi - c.lo)) + 0.25f);
            }
            int bad = 0;
            for (int width : {1, 20, 64, 300}) {
                std::vector<float> got(size_t(pts) * 3);
                for (int i = 0; i < pts; i += width) f->evalBatch(&in[size_t(2 * i)], &got[size_t(3 * i)], std::min(width, pts - i));
                for (int i = 0; i < pts; ++i) {
                    double want[2];
                    const double x0 = in[size_t(2 * i)], y0 = in[size_t(2 * i + 1)];
                    if (branch && (c.reals ? x0 : double(int64_t(x0))) < 0) {  // the condition sees x after cvi
                        want[0] = c.reals ? x0 : double(int64_t(x0)), want[1] = c.reals ? y0 : double(int64_t(y0));
                    } else if (c.reals) {
                        double x = x0, y = y0;
                        for (int k : keys) {
                            const double t = std::fmod(std::trunc(x + y * 0.5 + k), 97);  // PostScript mod: integers
                            x = y;
                            y = t;
                        }
                        want[0] = x, want[1] = y;
                    } else {
                        int64_t x = int64_t(x0), y = int64_t(y0);
                        for (int k : keys) {
                            const int64_t t = c.f(x, y, k);
                            x = y;
                            y = t;
                        }
                        want[0] = double(x), want[1] = double(y);
                    }
                    for (int k = 0; k < 2; ++k) bad += got[size_t(3 * i + k)] != float(want[k] / 4096);
                }
            }
            CHECK(bad == 0);
            if (bad) std::printf("  round: %s branch %d\n", c.round, int(branch));
        }
    }
}

TEST_CASE("function: PostScript with if and ifelse nested inside other branches") {
    // Gradient stops picked by nested comparisons, as browsers write them.
    const std::string prog =
        "{pop dup 0 le {pop 0 0 0 0 0} if dup dup 0 gt exch 1 le and { dup .47099999 le { dup .22499999 "
        "le { dup .081 le { 0 sub 0 exch 0 exch 0 exch .160493836 mul }{ dup .155000001 le { .081 sub 0 "
        "exch 0 exch 0 exch .48648646 mul .013 add }{ .155000001 sub 0 exch 0 exch 0 exch .78571439 mul "
        ".049 add } ifelse } ifelse }{ dup .35299999 le { dup .28999999 le { .22499999 sub 0 exch 0 exch "
        "0 exch 1.09230769 mul .104 add }{ .28999999 sub 0 exch 0 exch 0 exch 1.33333361 mul .175 add } "
        "ifelse }{ dup .412 le { .35299999 sub 0 exch 0 exch 0 exch 1.5762707 mul .259 add }{ .412 sub 0 "
        "exch 0 exch 0 exch 1.66101718 mul .352 add } ifelse } ifelse } ifelse }{ dup .70999998 le { dup "
        ".588 le { dup .52900004 le { .47099999 sub 0 exch 0 exch 0 exch 1.7241366 mul .45 add }{ "
        ".52900004 sub 0 exch 0 exch 0 exch 1.66101801 mul .55 add } ifelse }{ dup .64699996 le { .588 "
        "sub 0 exch 0 exch 0 exch 1.57627225 mul .648 add }{ .64699996 sub 0 exch 0 exch 0 exch "
        "1.33333266 mul .741 add } ifelse } ifelse }{ dup .84500003 le { dup .77499998 le { .70999998 "
        "sub 0 exch 0 exch 0 exch 1.09230828 mul .825 add }{ .77499998 sub 0 exch 0 exch 0 exch "
        ".78571296 mul .896 add } ifelse }{ dup .91900003 le { .84500003 sub 0 exch 0 exch 0 exch "
        ".48648667 mul .951 add }{ .91900003 sub 0 exch 0 exch 0 exch .16049403 mul .987 add } ifelse } "
        "ifelse } ifelse } ifelse 0} if 0 gt {0 0 0 1} if dup abs 0.00001 lt{ pop pop pop pop 0 0 0 }{ "
        "dup 3 1 roll div 4 1 roll dup 3 1 roll div 4 1 roll div 3 1 roll} ifelse }";
    Fixture f(withFunctions({streamObj("/FunctionType 4 /Domain [-3.0634527 1.00797558 -2.2946429 .0029761791] "
                                       "/Range [0 1 0 1 0 1]",
                                       prog)}));
    auto fn = f.fn(4);
    CHECK(fn != nullptr);
    if (!fn) return;
    for (float x : {0.1f, 0.3f, 0.5f, 0.8f, 0.95f, -1.f}) {
        const float in[2] = {x, -1.f};
        float out[3] = {9, 9, 9};
        fn->eval(in, out);
        CHECK(out[0] == 0 && out[1] == 0 && out[2] == 0);
    }
}

TEST_CASE("function: PostScript integer rounds give the same result at every CPU level") {
    // Rounds (x, y) -> (g(x, y, k), f(x, y, k)), a key per round, checked against 64-bit integers with each
    // kernel level the CPU has: values reduced late, reduced at once, signed, and the cases that must give
    // up the late reduction (a state left unreduced, two moduli, abs).
    struct Case {
        const char* round;
        int64_t (*f)(int64_t, int64_t, int64_t);
        int64_t (*g)(int64_t, int64_t, int64_t);  // the new x (null: y)
        int lo, hi;
    };
    const Case cases[] = {
        {"dup dup mul K add 3 -1 roll add 4093 mod\n",
         [](int64_t x, int64_t y, int64_t k) { return (x + y * y + k) % 4093; }, nullptr, 0, 1000},
        {"dup dup mul K add 3 -1 roll add 40000 mod\n",  // (2m)^2 would pass 2^31: reduced at once
         [](int64_t x, int64_t y, int64_t k) { return (x + y * y + k) % 40000; }, nullptr, 0, 1000},
        {"dup K mul 3 -1 roll add 1000 mod\n",
         [](int64_t x, int64_t y, int64_t k) { return (x + y * k) % 1000; }, nullptr, 0, 1000},
        {"dup dup mul neg K sub 3 -1 roll sub 4093 mod\n",
         [](int64_t x, int64_t y, int64_t k) { return (-(y * y) - k - x) % 4093; }, nullptr, -1000, 1000},
        {"dup 5000 add exch dup mul K add 3 -1 roll add 4093 mod\n",
         [](int64_t x, int64_t y, int64_t k) { return (x + y * y + k) % 4093; },
         [](int64_t, int64_t y, int64_t) { return y + 5000; }, 0, 1000},
        {"dup dup mul K add 3 -1 roll add 4093 mod 1000 mod\n",
         [](int64_t x, int64_t y, int64_t k) { return (x + y * y + k) % 4093 % 1000; }, nullptr, 0, 1000},
        {"dup abs dup mul K add 3 -1 roll add 4093 mod\n",
         [](int64_t x, int64_t y, int64_t k) { return (x + y * y + k) % 4093; }, nullptr, -1000, 1000},
    };
    std::vector<cpu::Level> levels;
    for (cpu::Level l : {cpu::kScalar, cpu::kNeon, cpu::kSse41, cpu::kAvx2, cpu::kAvx512})
        if (cpu::supports(l) && intloop::kernel(l)) levels.push_back(l);
    for (const Case& c : cases) {
        const int rounds = 60;
        std::vector<int> keys;
        uint32_t r = 4242;
        for (int i = 0; i < rounds; ++i) {
            r = r * 1103515245u + 12345u;
            keys.push_back(int(r >> 8) % 1000);
        }
        std::string body;
        for (int k : keys) {
            std::string t = c.round;
            t.replace(t.find('K'), 1, std::to_string(k));
            body += t;
        }
        const std::string s = "{ cvi exch cvi exch\n" + body + "exch 4096 div exch 4096 div 0 }";
        Fixture fx(withFunctions({streamObj("/FunctionType 4 /Domain [-1000 1000 -1000 1000] /Range [-1000000 1000000 -1000000 1000000 0 1]", s)}));
        auto f = fx.fn(4);
        CHECK(f != nullptr);
        if (!f) return;
        const int pts = 600;
        std::vector<float> in;
        std::vector<float> want;
        for (int i = 0; i < pts; ++i) {
            const float x0 = float(c.lo + (i * 37) % (c.hi - c.lo)) + 0.5f, y0 = float(c.lo + (i * 101) % (c.hi - c.lo)) + 0.25f;
            in.push_back(x0);
            in.push_back(y0);
            int64_t x = int64_t(x0), y = int64_t(y0);
            for (int k : keys) {
                const int64_t t = c.f(x, y, k);
                x = c.g ? c.g(x, y, k) : y;
                y = t;
            }
            want.push_back(float(double(x) / 4096));
            want.push_back(float(double(y) / 4096));
        }
        for (cpu::Level l : levels) {
            cpu::setLimit(l);
            int bad = 0;
            for (int width : {1, 20, 64, 300, 600}) {
                std::vector<float> got(size_t(pts) * 3);
                for (int i = 0; i < pts; i += width) f->evalBatch(&in[size_t(2 * i)], &got[size_t(3 * i)], std::min(width, pts - i));
                for (int i = 0; i < pts; ++i)
                    for (int k = 0; k < 2; ++k) bad += got[size_t(3 * i + k)] != want[size_t(2 * i + k)];
            }
            CHECK(bad == 0);
            if (bad) std::printf("  round: %s level %d\n", c.round, int(l));
        }
        cpu::setLimit(cpu::kTop);
        std::vector<float> got(size_t(pts) * 3);
        if (f->evalAccel(in.data(), got.data(), pts)) {  // the rounds on the GPU
            int bad = 0;
            for (int i = 0; i < pts; ++i)
                for (int k = 0; k < 2; ++k) bad += got[size_t(3 * i + k)] != want[size_t(2 * i + k)];
            CHECK(bad == 0);
            if (bad) std::printf("  round: %s on the GPU\n", c.round);
        }
    }
}

namespace {
struct Counted {
    static inline std::atomic<int> made{0}, gone{0};
    int value = 0;
    Counted() { ++made; }
    ~Counted() { ++gone; }
};
}  // namespace

TEST_CASE("cpu: per-thread objects are one per site and thread, and go when their thread ends") {
    const int made0 = Counted::made, gone0 = Counted::gone;
    auto siteA = [] { return &perThread<Counted>([] {}); };
    auto siteB = [] { return &perThread<Counted>([] {}); };
    Counted* a = siteA();
    CHECK(siteA() == a);
    CHECK(siteB() != a);
    a->value = 7;
    std::vector<std::thread> threads;
    std::atomic<int> sameAsMain{0}, keptValue{0};
    for (int t = 0; t < 8; ++t)
        threads.emplace_back([&] {
            Counted* mine = siteA();
            sameAsMain += mine == a;
            mine->value = 3;
            keptValue += siteA()->value == 3;
            siteB();
        });
    for (auto& t : threads) t.join();
    CHECK(sameAsMain == 0);
    CHECK(keptValue == 8);
    CHECK(a->value == 7);
    // main made two (A, B); each thread made two and destroyed them when it ended
    CHECK_MSG(Counted::made - made0 == 2 + 16, "made " + std::to_string(Counted::made - made0));
    CHECK_MSG(Counted::gone - gone0 == 16, "gone " + std::to_string(Counted::gone - gone0));
}

TEST_CASE("cpu: a per-model entry holds only its kernel on only its CPUs") {
    const cpu::ModelCap table[] = {
        {"GenuineIntel", 6, 0x9e, 0x9e, cpu::Kernel::kRaster, cpu::kSse41},
        {"ARM", 0, 0xd05, 0xd05, cpu::Kernel::kIntloop, cpu::kScalar},
    };
    cpu::Features intel;
    std::snprintf(intel.vendor, sizeof intel.vendor, "GenuineIntel");
    intel.family = 6;
    intel.model = 0x9e;
    CHECK(cpu::capFor(intel, cpu::Kernel::kRaster, table) == cpu::kSse41);
    CHECK(cpu::capFor(intel, cpu::Kernel::kIntloop, table) == cpu::kTop);
    cpu::Features other = intel;
    other.model = 0x9f;
    CHECK(cpu::capFor(other, cpu::Kernel::kRaster, table) == cpu::kTop);
    std::snprintf(other.vendor, sizeof other.vendor, "AuthenticAMD");
    other.model = 0x9e;
    CHECK(cpu::capFor(other, cpu::Kernel::kRaster, table) == cpu::kTop);
    cpu::Features a55;
    a55.armPart = 0xd05;
    CHECK(cpu::capFor(a55, cpu::Kernel::kIntloop, table) == cpu::kScalar);
    CHECK(cpu::capFor(a55, cpu::Kernel::kRaster, table) == cpu::kTop);
    CHECK(cpu::capFor(cpu::Features{}, cpu::Kernel::kIntloop, table) == cpu::kTop);  // part unknown
    // The limit still caps every kernel.
    cpu::setLimit(cpu::kScalar);
    CHECK(cpu::ceiling(cpu::Kernel::kRaster) == cpu::kScalar);
    cpu::setLimit(cpu::kTop);
}

TEST_CASE("cpu: the levels found agree with the system's own report, and x86 builds have their kernels") {
    const cpu::Features& f = cpu::features();
    std::printf("cpu: %s\n", cpu::describe(f).c_str());
#if defined(LEYENDA_CPU_X86)
    CHECK(!f.neon);
    // Every x86 build carries the SSE4.1 and AVX2 kernels; which one runs is decided at run time.
    CHECK(intloop::sse41Kernel() != nullptr);
    CHECK(intloop::avx2Kernel() != nullptr);
#if defined(_WIN32)
    // Windows answers for the CPU and for the OS saving the AVX state (37: SSE4.1, 40: AVX2).
    if (IsProcessorFeaturePresent(37)) CHECK(f.sse41);
    if (IsProcessorFeaturePresent(40)) CHECK(f.avx2);
#endif
#if defined(__GNUC__) || defined(__clang__)
    __builtin_cpu_init();
    CHECK(f.sse41 == (__builtin_cpu_supports("sse4.1") != 0));
    CHECK(f.avx2 == (__builtin_cpu_supports("avx2") != 0));
    CHECK(f.ssse3 == (__builtin_cpu_supports("ssse3") != 0));
    CHECK(f.fma == (__builtin_cpu_supports("fma") != 0));
    CHECK(f.bmi2 == (__builtin_cpu_supports("bmi2") != 0));
    CHECK(f.avx512 == (__builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") &&
                       __builtin_cpu_supports("avx512cd") && __builtin_cpu_supports("avx512dq") &&
                       __builtin_cpu_supports("avx512vl")));
#endif
    if (f.avx512) CHECK(intloop::best() == intloop::avx512Kernel());
    else if (f.avx2) CHECK(intloop::best() == intloop::avx2Kernel());
    else if (f.sse41) CHECK(intloop::best() == intloop::sse41Kernel());
#elif defined(LEYENDA_CPU_ARM64)
    CHECK(f.neon);
    CHECK(f.sve || !f.sve2);
    CHECK(intloop::best() == intloop::neonKernel());
#endif
    // A cap on the level is obeyed.
    cpu::setLimit(cpu::kScalar);
    CHECK(intloop::best() == intloop::scalarKernel());
    cpu::setLimit(cpu::kTop);
}

TEST_CASE("intloop: every CPU level gives the portable result") {
    // Each kind of instruction, with and without an added slot, under each reduction, on lane counts that
    // leave tails; operands kept where the caller's proofs keep them (non-negative and below 2^31 before a
    // reduction that needs it), anything for plain int32 arithmetic.
    const intloop::Kernel ref = intloop::scalarKernel();
    std::vector<intloop::Kernel> others;
    for (cpu::Level l : {cpu::kNeon, cpu::kSse41, cpu::kAvx2, cpu::kAvx512})
        if (cpu::supports(l) && intloop::kernel(l)) others.push_back(intloop::kernel(l));
    uint64_t seed = 99;
    auto rnd = [&] {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return uint32_t(seed >> 32);
    };
    int bad = 0, runs = 0;
    for (int kind = intloop::kLoad; kind <= intloop::kAbs; ++kind)
        for (int withC = 0; withC < 2; ++withC)
            for (int mod = intloop::kNone; mod <= intloop::kSigned; ++mod)
                for (int trial = 0; trial < 6; ++trial) {
                    intloop::Op o;
                    o.kind = intloop::Kind(kind);
                    o.mod = intloop::Mod(mod);
                    o.c = withC && (o.kind == intloop::kMul || o.kind == intloop::kMulK || o.kind == intloop::kSqr);
                    o.m = trial == 0 ? 2 : trial == 1 ? (1 << 30) : int32_t(2 + rnd() % 100000);
                    o.magic = int32_t((int64_t(1) << 31) / o.m);
                    const bool wrap = o.mod == intloop::kNone;
                    const bool signedOk = o.mod == intloop::kSigned || wrap;
                    // Small enough that every sum and product stays below 2^31 in magnitude.
                    auto val = [&](int32_t lim) {
                        if (wrap) return int32_t(rnd());
                        const int32_t v = int32_t(rnd() % uint32_t(lim));
                        return signedOk && (rnd() & 1) ? -v : v;
                    };
                    o.imm = val(20000);
                    const int32_t s = val(100000);
                    for (int n : {1, 7, 37, 256}) {
                        const size_t len = static_cast<size_t>(n);
                        std::vector<int32_t> a(len), b(len), c(len), want(len), got(len);
                        // The value before the reduction, in 64 bits.
                        auto pre = [&](int i) {
                            int64_t x;
                            const int64_t A = a[size_t(i)], B = b[size_t(i)];
                            switch (o.kind) {
                                case intloop::kLoad: x = o.imm; break;
                                case intloop::kCopy: x = A; break;
                                case intloop::kMul: x = A * B; break;
                                case intloop::kSqr: x = A * A; break;
                                case intloop::kMulK: x = A * o.imm; break;
                                case intloop::kAdd: x = A + B; break;
                                case intloop::kSub: x = A - B; break;
                                case intloop::kNeg: x = -A; break;
                                default: x = A < 0 ? -A : A; break;
                            }
                            return x + (o.c ? c[size_t(i)] : 0) + s;
                        };
                        for (int i = 0; i < n; ++i) {
                            a[size_t(i)] = val(20000), b[size_t(i)] = val(20000), c[size_t(i)] = val(1000000);
                            // Only what a caller sends: x >= 0 for the unsigned reductions, |x| < 2^31 for all.
                            const int64_t x = pre(i);
                            const bool ok = wrap || (x < 2147483648ll && x > -2147483648ll &&
                                                     (o.mod == intloop::kSigned || x >= 0));
                            if (!ok) a[size_t(i)] = b[size_t(i)] = c[size_t(i)] = 0;
                        }
                        ref(o)(o, want.data(), a.data(), b.data(), c.data(), s, n);
                        for (intloop::Kernel k : others) {
                            std::fill(got.begin(), got.end(), 0x5a5a5a5a);
                            k(o)(o, got.data(), a.data(), b.data(), c.data(), s, n);
                            bad += got != want;
                            ++runs;
                        }
                        if (gpu::available()) {  // the same instruction as a one-pass GPU loop
                            gpu::IntLoop G;
                            gpu::IntStep st;
                            st.op = o, st.a = 0, st.b = 1, st.c = 2, st.d = 3, st.keyAt = 0, st.add = 0;
                            G.steps.push_back(st);
                            G.passes = 1;
                            G.keys = &s, G.nkeys = 1;
                            G.state = {0, 1, 2, 3};
                            std::vector<int32_t> io;
                            for (const auto* v : {&a, &b, &c, &want}) io.insert(io.end(), v->begin(), v->end());
                            std::fill(io.begin() + 3 * n, io.end(), 0x5a5a5a5a);
                            if (gpu::runIntLoop(G, io.data(), len)) {
                                bad += !std::equal(want.begin(), want.end(), io.begin() + 3 * n);
                                ++runs;
                            }
                        }
                        // The portable result itself, for the reductions: exact ones against 64-bit integers.
                        if (o.mod == intloop::kExact || o.mod == intloop::kSigned || o.mod == intloop::kLazy)
                            for (int i = 0; i < n; ++i) {
                                const int64_t x = pre(i);
                                const int64_t v = want[size_t(i)];
                                if (o.mod == intloop::kLazy) bad += !(v >= 0 && v < 2 * int64_t(o.m) && (v - x) % o.m == 0);
                                else bad += v != x % o.m;
                            }
                    }
                }
    CHECK(bad == 0);
    std::printf("  intloop: %zu levels besides the portable one, %d comparisons\n", others.size(), runs);
}
