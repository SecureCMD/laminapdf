// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "function/function.h"
#include "cpu/per_thread.h"
#include "function/intloop.h"
#include "gpu/gpu.h"

#include <cstdlib>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <string_view>
#include <unordered_map>

#include "syntax/lexer.h"

namespace leyenda {

namespace {

std::vector<double> numsD(Document& doc, const Obj* o) {
    std::vector<double> v;
    if (!o) return v;
    Obj a = doc.resolve(*o);
    if (a.t != ObjType::Arr) return v;
    v.reserve(a.a->v.size());
    for (const Obj& e : a.a->v) {
        double x = doc.resolve(e).num();
        v.push_back(std::isfinite(x) ? x : 0.0);
    }
    return v;
}

std::vector<float> nums(Document& doc, const Obj* o) {
    std::vector<float> v;
    if (!o) return v;
    Obj a = doc.resolve(*o);
    if (a.t != ObjType::Arr) return v;
    v.reserve(a.a->v.size());
    for (const Obj& e : a.a->v) {
        double x = doc.resolve(e).num();
        v.push_back(std::isfinite(x) ? float(x) : 0.f);
    }
    return v;
}

// ---- type 0: sampled ------------------------------------------------------------------------
class Sampled : public PdfFunction {
public:
    bool init(Document& doc, const Obj& o) {
        if (o.t != ObjType::Strm) return false;
        const Dict* d = o.s->dict;
        if (!parseCommon(doc, d) || range.size() < 2) return false;
        nOut = int(range.size() / 2);
        size = nums(doc, d->get("Size"));
        if (int(size.size()) < nIn) return false;
        bps = toInt(d->get("BitsPerSample") ? doc.resolve(*d->get("BitsPerSample")).num() : 0);
        if (bps != 1 && bps != 2 && bps != 4 && bps != 8 && bps != 12 && bps != 16 && bps != 24 && bps != 32) return false;
        encode = nums(doc, d->get("Encode"));
        decode = nums(doc, d->get("Decode"));
        if (int(encode.size()) < 2 * nIn) {
            encode.clear();
            for (int i = 0; i < nIn; ++i) { encode.push_back(0); encode.push_back(size[size_t(i)] - 1); }
        }
        if (int(decode.size()) < 2 * nOut) decode = range;
        uint64_t total = uint64_t(nOut);
        for (int i = 0; i < nIn; ++i) {
            if (size[size_t(i)] < 1 || size[size_t(i)] > (1 << 20)) return false;
            total *= uint64_t(size[size_t(i)]);
            if (total > (1u << 26)) return false;
        }
        std::vector<uint8_t> raw;
        if (!doc.decode(o.s, raw, false)) return false;
        if (raw.size() * 8 < total * uint64_t(bps)) raw.resize(size_t((total * uint64_t(bps) + 7) / 8), 0);
        samples.resize(size_t(total));
        double mx = std::ldexp(1.0, bps) - 1;
        uint64_t bit = 0;
        for (size_t i = 0; i < samples.size(); ++i, bit += uint64_t(bps)) {
            uint64_t v = 0;
            for (int b = 0; b < bps; ++b) {
                uint64_t k = bit + uint64_t(b);
                v = v << 1 | ((raw[size_t(k >> 3)] >> (7 - (k & 7))) & 1);
            }
            samples[i] = float(double(v) / mx);
        }
        return true;
    }
    void eval(const float* in, float* out) const override {
        float x[kMaxIn];
        clipIn(in, x);
        // multilinear interpolation over the corners of the cell, in the inputs that fall between two samples
        int idx0[kMaxIn], act[kMaxIn], na = 0;
        float frac[kMaxIn];
        for (int i = 0; i < nIn; ++i) {
            float d0 = domain[size_t(2 * i)], d1 = domain[size_t(2 * i + 1)];
            float e = encode[size_t(2 * i)] + (d1 != d0 ? (x[i] - d0) * (encode[size_t(2 * i + 1)] - encode[size_t(2 * i)]) / (d1 - d0) : 0.f);
            float sz = size[size_t(i)];
            e = std::clamp(e, 0.f, sz - 1);
            int k = std::min(int(e), int(sz) - 1);
            idx0[i] = k;
            frac[i] = (k + 1 < int(sz)) ? e - float(k) : 0.f;
            if (frac[i] > 0) act[na++] = i;
        }
        size_t base = 0;
        for (int i = 0, stride = 1; i < nIn; ++i) {
            base += size_t(idx0[i]) * size_t(stride);
            stride *= int(size[size_t(i)]);
        }
        size_t step[kMaxIn];
        for (int j = 0; j < na; ++j) {
            step[j] = 1;
            for (int i = 0; i < act[j]; ++i) step[j] *= size_t(size[size_t(i)]);
        }
        for (int o = 0; o < nOut; ++o) out[o] = 0;
        if (na <= kMaxCornerInputs) {  // multilinear: the 2^na corners of the cell
            for (uint32_t cmask = 0; cmask < (uint32_t(1) << na); ++cmask) {
                float w = 1;
                size_t off = base;
                for (int j = 0; j < na; ++j)
                    if (cmask >> j & 1) w *= frac[act[j]], off += step[j];
                    else w *= 1 - frac[act[j]];
                if (w == 0) continue;
                for (int o = 0; o < nOut; ++o) out[o] += w * samples[off * size_t(nOut) + size_t(o)];
            }
        } else {  // simplex: na + 1 corners, stepping along the inputs by falling fraction
            int ord[kMaxIn];
            for (int k = 0; k < na; ++k) ord[k] = k;
            std::sort(ord, ord + na, [&](int u, int v) { return frac[act[u]] > frac[act[v]]; });
            size_t off = base;
            float prev = 1.f;
            for (int k = 0; k <= na; ++k) {
                const float f = k < na ? frac[act[ord[k]]] : 0.f, w = prev - f;
                if (w > 0)
                    for (int o = 0; o < nOut; ++o) out[o] += w * samples[off * size_t(nOut) + size_t(o)];
                if (k < na) off += step[ord[k]];
                prev = f;
            }
        }
        for (int o = 0; o < nOut; ++o)
            out[o] = decode[size_t(2 * o)] + out[o] * (decode[size_t(2 * o + 1)] - decode[size_t(2 * o)]);
        clipOut(out);
    }

private:
    std::vector<float> size, encode, decode, samples;
    int bps = 8;
    static constexpr int kMaxCornerInputs = 8;  // past this, 2^n corners an evaluation is too many
};

// ---- type 2: exponential --------------------------------------------------------------------
class Exponential : public PdfFunction {
public:
    bool init(Document& doc, const Dict* d) {
        if (!parseCommon(doc, d)) return false;
        c0 = nums(doc, d->get("C0"));
        c1 = nums(doc, d->get("C1"));
        if (c0.empty()) c0 = {0};
        if (c1.empty()) c1 = {1};
        nOut = int(std::min({c0.size(), c1.size(), size_t(kMaxOut)}));  // as many as callers have room for
        n = d->get("N") ? float(doc.resolve(*d->get("N")).num(1)) : 1.f;
        return nIn == 1 && nOut > 0;
    }
    void eval(const float* in, float* out) const override {
        float x;
        clipIn(in, &x);
        float p = n == 1 ? x : (x < 0 && n != std::floor(n)) ? 0.f : std::pow(x, n);
        if (!std::isfinite(p)) p = 0;
        for (int i = 0; i < nOut; ++i) out[i] = c0[size_t(i)] + p * (c1[size_t(i)] - c0[size_t(i)]);
        clipOut(out);
    }

private:
    std::vector<float> c0, c1;
    float n = 1;
};

// ---- type 3: stitching ----------------------------------------------------------------------
class Stitching : public PdfFunction {
public:
    bool init(Document& doc, const Dict* d, int depth) {
        if (!parseCommon(doc, d) || nIn != 1) return false;
        const Obj* fo = d->get("Functions");
        if (!fo) return false;
        Obj fa = doc.resolve(*fo);
        // The standard sets no limit on the pieces. Each object is read once, however many pieces refer to it.
        if (fa.t != ObjType::Arr || fa.a->v.empty() || fa.a->v.size() > kMaxPieces) return false;
        std::unordered_map<uint64_t, std::shared_ptr<PdfFunction>> seen;
        for (const Obj& e : fa.a->v) {
            std::shared_ptr<PdfFunction> f;
            const uint64_t key = e.t == ObjType::Ref ? (uint64_t(e.ref.num) << 32 | e.ref.gen) : 0;
            if (key) {
                auto it = seen.find(key);
                if (it != seen.end()) f = it->second;
            }
            if (!f) {
                f = PdfFunction::parse(doc, doc.resolve(e), depth + 1);
                if (key) seen.emplace(key, f);
            }
            if (!f || f->nIn != 1) return false;
            fns.push_back(std::move(f));
        }
        nOut = fns[0]->nOut;
        for (auto& f : fns)
            if (f->nOut != nOut) return false;
        bounds = nums(doc, d->get("Bounds"));
        encode = nums(doc, d->get("Encode"));
        if (bounds.size() + 1 != fns.size() || encode.size() < 2 * fns.size()) return false;
        sorted = std::is_sorted(bounds.begin(), bounds.end());
        return true;
    }
    void eval(const float* in, float* out) const override {
        float x;
        clipIn(in, &x);
        size_t k = 0;
        if (sorted) {
            k = size_t(std::upper_bound(bounds.begin(), bounds.end(), x) - bounds.begin());
        } else {  // out of order: the first bound above the value, as read
            while (k < bounds.size() && x >= bounds[k]) ++k;
        }
        float lo = k == 0 ? domain[0] : bounds[k - 1], hi = k == bounds.size() ? domain[1] : bounds[k];
        float e0 = encode[2 * k], e1 = encode[2 * k + 1];
        float t = hi > lo ? e0 + (x - lo) * (e1 - e0) / (hi - lo) : e0;
        fns[k]->eval(&t, out);
        clipOut(out);
    }

private:
    static constexpr size_t kMaxPieces = size_t(1) << 20;
    std::vector<std::shared_ptr<PdfFunction>> fns;
    std::vector<float> bounds, encode;
    bool sorted = true;
};

// ---- type 4: PostScript calculator ----------------------------------------------------------
enum PsOp : uint8_t {
    kPush, kIf, kIfElse, kJump,  // control: kIf/kIfElse jump when false, kJump unconditional
    kRepeat, kRepeatEnd,         // a run of identical blocks folded into one (see foldRuns)
    kPushKey,                    // in a keyed repeat: pushes the pass's own constant (keys[to + pass])
    kAbs, kAdd, kAtan, kCeiling, kCos, kCvi, kCvr, kDiv, kExp, kFloor, kIdiv, kLn, kLog, kMod, kMul, kNeg,
    kRound, kSin, kSqrt, kSub, kTruncate, kAnd, kBitshift, kEq, kFalse, kGe, kGt, kLe, kLt, kNe, kNot, kOr,
    kTrue, kXor, kCopy, kDup, kExch, kIndex, kPop, kRoll
};

struct PsInstr {
    PsOp op;
    double v;     // kPush value, as written (a float would change iterated formulas)
    uint32_t to;  // jump target; kRepeat: the number of blocks; kRepeatEnd: the first instruction of the block
                  // kRepeat: v = 1 when keyed (blocks that differ only in some constants, see foldRuns)
};

// int32 view of a real (PostScript integers): NaN -> 0, out of range saturates.
int32_t psInt(double v) {
    if (!(v == v)) return 0;
    return int32_t(std::clamp(std::trunc(v), -2147483648.0, 2147483647.0));
}

bool psUnary(PsOp op) {
    switch (op) {
        case kAbs: case kNeg: case kCeiling: case kFloor: case kRound: case kTruncate: case kCvi: case kCvr:
        case kSqrt: case kSin: case kCos: case kLn: case kLog: case kNot: return true;
        default: return false;
    }
}

bool psBinary(PsOp op) {
    switch (op) {
        case kAdd: case kSub: case kMul: case kDiv: case kIdiv: case kMod: case kExp: case kAtan: case kAnd:
        case kOr: case kXor: case kBitshift: case kEq: case kNe: case kGe: case kGt: case kLe: case kLt: return true;
        default: return false;
    }
}

double psApply1(PsOp op, double a) {
    switch (op) {
        case kAbs: return std::fabs(a);
        case kNeg: return -a;
        case kCeiling: return std::ceil(a);
        case kFloor: return std::floor(a);
        case kRound: return std::floor(a + 0.5);
        case kTruncate: case kCvi: return std::trunc(a);
        case kSqrt: return std::sqrt(std::max(0.0, a));
        case kSin: return std::sin(a * 0.017453292519943295);
        case kCos: return std::cos(a * 0.017453292519943295);
        case kLn: return a > 0 ? std::log(a) : 0;
        case kLog: return a > 0 ? std::log10(a) : 0;
        case kNot: return (a == 0 || a == 1) ? double(a == 0) : double(~psInt(a));
        default: return a;  // cvr
    }
}

double psApply2(PsOp op, double a, double b) {
    const int64_t ia = psInt(a), ib = psInt(b);
    switch (op) {
        case kAdd: return a + b;
        case kSub: return a - b;
        case kMul: return a * b;
        case kDiv: return b != 0 ? a / b : 0;
        case kIdiv: return ib != 0 ? double(ia / ib) : 0;
        case kMod: return ib != 0 ? double(ia % ib) : 0;
        case kExp: { double r = std::pow(a, b); return std::isfinite(r) ? r : 0; }
        case kAtan: { double r = std::atan2(a, b) * 57.29577951308232; return r < 0 ? r + 360 : r; }
        case kAnd: return double(ia & ib);
        case kOr: return double(ia | ib);
        case kXor: return double(ia ^ ib);
        case kBitshift:
            return double(int32_t(ib >= 0 ? (ib < 32 ? uint32_t(ia) << ib : 0u) : (ib > -32 ? uint32_t(int32_t(ia) >> -ib) : 0u)));
        case kEq: return a == b;
        case kNe: return a != b;
        case kGe: return a >= b;
        case kGt: return a > b;
        case kLe: return a <= b;
        case kLt: return a < b;
        default: return 0;
    }
}

class PostScript : public PdfFunction {
public:
    bool init(Document& doc, const Obj& o) {
        if (o.t != ObjType::Strm) return false;
        if (!parseCommon(doc, o.s->dict) || range.size() < 2) return false;
        nOut = int(range.size() / 2);
        std::vector<uint8_t> src;
        if (!doc.decode(o.s, src, false)) return false;
        size_t p = 0;
        while (p < src.size() && src[p] != '{') ++p;
        if (p == src.size()) return false;
        ++p;
        if (!block(src, p, 0) || code.size() > kMaxCode) return false;
        // Every evaluation ends because jumps only go forward: anything else is refused.
        for (size_t i = 0; i < code.size(); ++i)
            if ((code[i].op == kIf || code[i].op == kIfElse || code[i].op == kJump) &&
                (code[i].to <= i || code[i].to > code.size()))
                return false;
        canonicalize();
        foldRuns();
        compileRegs();
        return true;
    }
    // Inputs and constants in double: a float input is widened exactly.
    void eval(const float* in, float* out) const override {
        double x[kMaxIn];
        for (int i = 0; i < nIn; ++i) x[i] = in[i];
        evalD(x, out);
    }
    void evalD(const double* in, float* out) const override {
        double x[kMaxIn];
        clipIn(in, x);
        if (compiled) runRegs(x, out);
        else runStack(x, out);
        clipOut(out);
    }
    void evalBatch(const float* in, float* out, int n) const override {
        constexpr int kChunk = 256;
        double x[kChunk * 16];
        for (int i = 0; i < n; i += kChunk) {
            const int m = std::min(kChunk, n - i);
            for (size_t k = 0; k < size_t(m) * size_t(nIn); ++k) x[k] = in[size_t(i) * size_t(nIn) + k];
            evalBatchD(x, out + size_t(i) * size_t(nOut), m);
        }
    }
    bool evalAccel(const float* in, float* out, int n) const override {
        std::vector<double> x(size_t(n) * size_t(nIn));
        for (size_t k = 0; k < x.size(); ++k) x[k] = in[k];
        return evalAccelD(x.data(), out, n);
    }

    void evalBatchD(const double* in, float* out, int n) const override {
        if (!compiled) { runEach(in, out, n); return; }
        if (!pools_.empty() && n > kLanes) {
            runPooled(in, out, n);
            return;
        }
        if (straightFast_ && n > kWideLanes) {  // no lane masks needed
            for (int i = 0; i < n; i += kFastLanes)
                runLanes<kFastLanes>(in + size_t(i) * size_t(nIn), out + size_t(i) * size_t(nOut), std::min(kFastLanes, n - i));
            return;
        }
        if ((rcode.size() >= kWideCode || !fast_.empty()) && n > kLanes) {
            for (int i = 0; i < n; i += kWideLanes)
                runLanes<kWideLanes>(in + size_t(i) * size_t(nIn), out + size_t(i) * size_t(nOut), std::min(kWideLanes, n - i));
            return;
        }
        for (int i = 0; i < n; i += kLanes) runLanes<kLanes>(in + size_t(i) * size_t(nIn), out + size_t(i) * size_t(nOut), std::min(kLanes, n - i));
    }

    double cost() const override {
        double c = double(compiled ? rcode.size() : code.size());
        for (const auto& [at, F] : fast_) c += double(F.count) * double(F.code.size() + 1);
        return c;
    }

    struct FastLoop;
    // evalAccel: the state of the program's integer loop, taken out of the lanes before it (capture) and put
    // back after it (inject), for lanes base .. base + lanes - 1 of n.
    struct AccelPass {
        const FastLoop* F = nullptr;
        int32_t* st = nullptr;
        size_t n = 0, base = 0;
        int lanes = 0;
        bool inject = false, ok = true, seen = false;
        const std::vector<int64_t>* mu = nullptr;
    };
    static AccelPass*& accelPass() {
        static thread_local AccelPass* p = nullptr;
        return p;
    }

    bool evalAccelD(const double* in, float* out, int n) const override {
        // One integer loop in a program without branches: the code before and after it runs here, the loop
        // on the GPU (exact).
        if (!compiled || !straightFast_ || fast_.size() != 1 || n <= 0 || !gpu::available()) return false;
        const FastLoop& F = fast_.begin()->second;
        if (F.icode.empty() || F.state.empty()) return false;
        constexpr int L = kFastLanes;
        const size_t N = size_t(n), ns = F.state.size();
        std::vector<int32_t> st(ns * N);
        std::vector<float> scratch(size_t(L) * size_t(nOut));
        AccelPass h;
        h.F = &F, h.st = st.data(), h.n = N;
        struct Scope {
            explicit Scope(AccelPass* p) { accelPass() = p; }
            ~Scope() { accelPass() = nullptr; }
        };
        auto sweep = [&](bool inject) {
            Scope scope(&h);
            h.inject = inject;
            for (size_t i = 0; i < N && h.ok; i += L) {
                h.base = i, h.lanes = int(std::min<size_t>(L, N - i)), h.seen = false;
                runLanes<L>(in + i * size_t(nIn), inject ? out + i * size_t(nOut) : scratch.data(), h.lanes);
                h.ok &= h.seen;
            }
            return h.ok;
        };
        if (!sweep(false)) return false;
        std::vector<std::pair<double, double>> spans(ns, {INFINITY, -INFINITY});
        for (size_t k = 0; k < ns; ++k)
            for (size_t i = 0; i < N; ++i) {
                const double x = st[k * N + i];
                spans[k].first = std::min(spans[k].first, x), spans[k].second = std::max(spans[k].second, x);
            }
        std::vector<intloop::Mod> mode;
        std::vector<int64_t> mu;
        if (!analyseRanges(F, spans, true, mode, mu) && !analyseRanges(F, spans, false, mode, mu)) return false;
        gpu::IntLoop G;
        G.passes = F.count;
        G.keys = ikeys_.data(), G.nkeys = ikeys_.size();
        for (size_t i = 0; i < F.icode.size(); ++i) {
            const IInstr& I = F.icode[i];
            gpu::IntStep s;
            s.op = I.op, s.op.mod = mode[i];
            s.d = I.d, s.a = I.a, s.b = I.b, s.c = I.c, s.add = I.add;
            s.keyAt = I.key ? int32_t(I.to) : -1;
            G.steps.push_back(s);
        }
        for (const auto& [r, sl] : F.state) G.state.push_back(sl);
        for (const auto& [sl, x] : F.fixed) G.fixed.push_back({sl, int32_t(x)});
        G.next = F.next;
        if (!gpu::runIntLoop(G, st.data(), N)) return false;
        h.mu = &mu;
        return sweep(true);
    }

    void runStack(const double* x, float* out) const {
        // Reals are evaluated in double precision: iterated formulas (fractals) otherwise drift within a few
        // hundred steps. Jumps only go forward and repeats are bounded, so every evaluation terminates.
        double st[100], seen[100];
        int sp = 0, seenSp = -1;
        uint32_t left = 0, total = 0;  // blocks still to run in the current repeat, and in all
        bool keyed = false;
        for (int i = 0; i < nIn && sp < 100; ++i) st[sp++] = x[i];
        size_t pc = 0;
        auto need = [&](int n) { return sp >= n; };
        while (pc < code.size()) {
            const PsInstr& I = code[pc++];
            switch (I.op) {
                case kPush: if (sp < 100) st[sp++] = I.v; break;
                case kPushKey: if (sp < 100) st[sp++] = keys[I.to + (total - left)]; break;
                case kJump: pc = I.to; break;
                case kRepeat:
                    left = total = I.to;
                    keyed = I.v != 0;
                    seenSp = sp;
                    std::copy(st, st + sp, seen);
                    break;
                case kRepeatEnd:
                    // A block that left the stack as it found it leaves it so every time after: the block
                    // depends on nothing else. Iterations that have converged (escaped) end here.
                    if (--left == 0 || (!keyed && sp == seenSp && std::equal(st, st + sp, seen))) break;
                    seenSp = sp;
                    std::copy(st, st + sp, seen);
                    pc = I.to;
                    break;
                case kIf: case kIfElse:
                    if (!need(1)) goto done;
                    if (st[--sp] == 0) pc = I.to;
                    break;
                case kAbs: case kNeg: case kCeiling: case kFloor: case kRound: case kTruncate: case kCvi:
                case kSqrt: case kSin: case kCos: case kLn: case kLog: case kNot:
                    if (need(1)) st[sp - 1] = psApply1(I.op, st[sp - 1]);
                    break;
                case kCvr: break;
                case kTrue: if (sp < 100) st[sp++] = 1; break;
                case kFalse: if (sp < 100) st[sp++] = 0; break;
                case kDup: if (need(1) && sp < 100) { st[sp] = st[sp - 1]; ++sp; } break;
                case kPop: if (need(1)) --sp; break;
                case kExch: if (need(2)) std::swap(st[sp - 1], st[sp - 2]); break;
                case kCopy: {
                    if (!need(1)) goto done;
                    int n = psInt(st[--sp]);
                    if (n < 0 || n > sp || sp + n > 100) goto done;
                    for (int i = 0; i < n; ++i) st[sp + i] = st[sp - n + i];
                    sp += n;
                    break;
                }
                case kIndex: {
                    if (!need(1)) goto done;
                    int n = psInt(st[sp - 1]);
                    if (n < 0 || n >= sp - 1) goto done;
                    st[sp - 1] = st[sp - 2 - n];
                    break;
                }
                case kRoll: {
                    if (!need(2)) goto done;
                    int j = psInt(st[--sp]), n = psInt(st[--sp]);
                    if (n <= 0 || n > sp) break;
                    j = ((j % n) + n) % n;
                    std::rotate(st + sp - n, st + sp - j, st + sp);
                    break;
                }
                default: {  // binary operators
                    if (!need(2)) goto done;
                    const double bv = st[--sp];
                    st[sp - 1] = psApply2(I.op, st[sp - 1], bv);
                }
            }
        }
    done:
        for (int i = 0; i < nOut; ++i) {
            int k = sp - nOut + i;
            out[i] = k >= 0 ? float(st[k]) : 0.f;
        }
    }


    // Register form of the program, when the stack depth at every instruction is known before running it
    // (the usual case): stack shuffles then cost nothing, constants fold and only arithmetic is left.
    // Registers 0..kHomes-1 hold stack slot i at block boundaries (if, ifelse, repeats); constants and
    // temporaries follow.
    static constexpr int kHomes = 100, kMaxRegs = 512;
    enum ROp : uint8_t { rMov = 200, rBrz, rJump, rRepeat, rRepeatEnd, rLoadK, rAddK, rMulK, rLoadKey, rAddKey };
    struct RInstr {
        uint8_t op;      // PsOp (arithmetic) or ROp
        uint16_t d, a, b;
        uint32_t to;     // rBrz / rJump / rRepeatEnd: target; rRepeat: count. rRepeat / rRepeatEnd: d = depth
                         // rBrz: b = 1 for ifelse (its then-part ends with the rJump at to - 1)
                         // rLoadK: d = pool[to]; rAddK, rMulK: d = a + / * pool[to]
                         // rLoadKey: d = keys[to + pass]; rRepeat, rRepeatEnd: b = 1 when keyed
    };
    bool compiled = false;
    std::vector<RInstr> rcode;
    std::vector<double> consts;  // registers kHomes .. kHomes + consts.size() - 1
    std::vector<double> pool;    // constants past those, loaded where they are used
    std::unordered_map<uint64_t, uint32_t> constAt, poolAt;
    static constexpr size_t kMaxConstRegs = 160;
    static constexpr uint16_t kNoReg = 0xFFFF;
    std::vector<uint16_t> outRegs;

    void runRegs(const double* x, float* out) const {
        double R[kMaxRegs], seen[kHomes];
        for (int i = 0; i < nIn; ++i) R[i] = x[i];
        std::copy(consts.begin(), consts.end(), R + kHomes);
        uint32_t left = 0, total = 0;
        int counter = -1;
        CycleSearch cs;
        const RInstr* const base = rcode.data();
        const RInstr* const end = base + rcode.size();
        const RInstr* I = base;
        for (; I != end;) {
            const RInstr& J = *I++;
            switch (J.op) {
                case rMov: R[J.d] = R[J.a]; break;
                case rLoadK: R[J.d] = pool[J.to]; break;
                case rLoadKey: R[J.d] = keys[J.to + (total - left)]; break;
                case rAddK: R[J.d] = R[J.a] + pool[J.to]; break;
                case rMulK: R[J.d] = R[J.a] * pool[J.to]; break;
                case rBrz: if (R[J.a] == 0) I = base + J.to; break;
                case rJump: I = base + J.to; break;
                case rRepeat:
                    left = total = J.to;
                    std::copy(R, R + J.d, seen);
                    counter = int(J.a) - 1;
                    cs = CycleSearch{};
                    break;
                case rRepeatEnd: {
                    if (J.b) {  // keyed: every pass runs
                        if (--left != 0) I = base + J.to;
                        break;
                    }
                    bool same = std::equal(R, R + J.d, seen);
                    std::copy(R, R + J.d, seen);
                    if (--left != 0 && !same) {
                        if (counter >= 0) {
                            double add = 0;
                            const uint32_t skip = skipPeriods(cs, R, J.d, counter, left, add);
                            if (skip) { left -= skip; R[counter] += add; seen[counter] = R[counter]; }
                            if (left == 0) break;
                        }
                        I = base + J.to;
                    }
                    break;
                }
                case kAdd: R[J.d] = R[J.a] + R[J.b]; break;
                case kSub: R[J.d] = R[J.a] - R[J.b]; break;
                case kMul: R[J.d] = R[J.a] * R[J.b]; break;
                case kLt: R[J.d] = R[J.a] < R[J.b]; break;
                case kGe: R[J.d] = R[J.a] >= R[J.b]; break;
                default:
                    R[J.d] = psBinary(PsOp(J.op)) ? psApply2(PsOp(J.op), R[J.a], R[J.b]) : psApply1(PsOp(J.op), R[J.a]);
            }
        }
        for (int i = 0; i < nOut; ++i) out[i] = float(R[outRegs[size_t(i)]]);
    }

    // kLanes points in lockstep: the same instructions, with a mask of the lanes each branch applies to.
    // Arithmetic runs on every lane (it has no side effects); only the moves into home registers, which carry
    // values past a branch or a repeat, are masked. A lane whose repeat has converged drops out of the mask.
    // Long programs run on wider batches.
    static constexpr int kLanes = 16, kWideLanes = 64, kFastLanes = 256;
    static constexpr size_t kWideCode = 4096;  // instructions
    // Brent's cycle search over a repeat's state without its counter, one per evaluation (or lane).
    struct CycleSearch {
        double snap[kHomes], count = 0;
        uint32_t since = 0, power = 1;  // passes since the snapshot; the next snapshot is taken after 'power'
        bool snapped = false, off = false;
    };
    template <int L>
    struct LaneWork {
        double R[kMaxRegs][L], seen[kHomes][L];
        CycleSearch cs[L];
        int32_t stopIn[L];
        double bonus[L];
    };
    template <int L>
    void runLanes(const double* in, float* out, int n) const {
        auto& work = perThread<std::unique_ptr<LaneWork<L>>>([] {});
        if (!work) work = std::make_unique<LaneWork<L>>();
        auto& R = work->R;
        for (int l = 0; l < L; ++l) {
            double x[kMaxIn];
            clipIn(in + size_t(std::min(l, n - 1)) * size_t(nIn), x);
            for (int i = 0; i < nIn; ++i) R[i][l] = x[i];
        }
        for (size_t c = 0; c < consts.size(); ++c)
            for (int l = 0; l < L; ++l) R[kHomes + c][l] = consts[c];
        const uint64_t all = n >= 64 ? ~uint64_t(0) : (uint64_t(1) << n) - 1;
        if (!execLanes<L>(*work, 0, rcode.size(), all, all)) return runEach(in, out, n);
        for (int l = 0; l < n; ++l) {
            float* o = out + size_t(l) * size_t(nOut);
            for (int i = 0; i < nOut; ++i) o[i] = float(R[outRegs[size_t(i)]][l]);
            clipOut(o);
        }
    }

    // Long repeats whose passes end at different times for different points (see pools_): the code between them
    // runs on batches of points, each repeat on kLanes lanes that each take the next point when theirs is done.
    // Each point runs what runLanes runs for it.
    void runPooled(const double* in, float* out, int n) const {
        constexpr int L = kLanes;
        auto& work = perThread<std::unique_ptr<LaneWork<L>>>([] {});
        auto& H = perThread<std::vector<double>>([] {});  // per point, the homes that carry between the parts
        if (!work) work = std::make_unique<LaneWork<L>>();
        auto& R = work->R;
        int K = 0;
        for (const Pool& P : pools_) K = std::max(K, int(rcode[P.at].d));
        H.resize(size_t(n) * size_t(std::max(K, 1)));
        auto home = [&](int p, int k) -> double& { return H[size_t(p) * size_t(K) + size_t(k)]; };
        for (size_t c = 0; c < consts.size(); ++c)
            for (int l = 0; l < L; ++l) R[kHomes + c][l] = consts[c];
        constexpr uint64_t full = (uint64_t(1) << L) - 1;
        for (size_t part = 0; part <= pools_.size(); ++part) {
            // the code before the repeat (or after the last one)
            const size_t from = part ? pools_[part - 1].end + 1 : 0;
            const size_t to = part < pools_.size() ? pools_[part].at : rcode.size();
            for (int i = 0; i < n; i += L) {
                const int m = std::min(L, n - i);
                for (int l = 0; l < L; ++l) {
                    const int p = i + std::min(l, m - 1);
                    if (part == 0) {
                        double x[kMaxIn];
                        clipIn(in + size_t(p) * size_t(nIn), x);
                        for (int k = 0; k < nIn; ++k) R[k][l] = x[k];
                    } else {
                        for (int k = 0; k < K; ++k) R[k][l] = home(p, k);
                    }
                }
                if (!execLanes<L>(*work, from, to, full, full)) return runEach(in, out, n);
                for (int l = 0; l < m; ++l) {
                    if (part < pools_.size()) {
                        for (int k = 0; k < K; ++k) home(i + l, k) = R[k][l];
                    } else {
                        float* o = out + size_t(i + l) * size_t(nOut);
                        for (int k = 0; k < nOut; ++k) o[k] = float(R[outRegs[size_t(k)]][l]);
                        clipOut(o);
                    }
                }
            }
            if (part == pools_.size()) break;
            // the repeat
            const RInstr& Rep = rcode[pools_[part].at];
            const size_t at = pools_[part].at, end = pools_[part].end;
            const int d = Rep.d;
            auto& seen = work->seen;
            auto& stopIn = work->stopIn;
            auto& bonus = work->bonus;
            const int counter = int(Rep.a) - 1;
            // per lane, the cycle search of skipPeriods, with the snapshots across lanes
            static thread_local uint64_t snap[kHomes][L];
            double count[L];
            uint32_t since[L], power[L];
            bool snapped[L], off[L];
            int point[L];
            uint32_t left[L];
            int next = 0;
            uint64_t M = 0;
            auto save = [&](int l) {
                for (int k = 0; k < d; ++k) home(point[l], k) = R[k][l];
                M &= ~(uint64_t(1) << l);
            };
            auto takeSnap = [&](int l) {
                for (int k = 0; k < d; ++k) snap[k][l] = std::bit_cast<uint64_t>(R[k][l]);
                count[l] = R[counter][l];
                since[l] = 0;
                snapped[l] = true;
            };
            for (;;) {
                for (int l = 0; l < L && next < n; ++l) {
                    if (M >> l & 1) continue;
                    point[l] = next++;
                    for (int k = 0; k < d; ++k) R[k][l] = seen[k][l] = home(point[l], k);
                    since[l] = 0, power[l] = 1, snapped[l] = false, off[l] = false;
                    stopIn[l] = -1;
                    left[l] = Rep.to;
                    M |= uint64_t(1) << l;
                }
                if (!M) break;
                if (!execLanes<L>(*work, at + 1, end, M, full)) return runEach(in, out, n);
                uint8_t moved[L] = {}, same[L];
                std::fill(same, same + L, uint8_t(1));
                for (int k = 0; k < d; ++k) {
                    for (int l = 0; l < L; ++l) {
                        moved[l] |= R[k][l] != seen[k][l];
                        seen[k][l] = R[k][l];
                    }
                    if (k != counter)
                        for (int l = 0; l < L; ++l) same[l] &= std::bit_cast<uint64_t>(R[k][l]) == snap[k][l];
                }
                for (int l = 0; l < L; ++l) {
                    if (!(M >> l & 1)) continue;
                    if (!moved[l]) { save(l); continue; }  // the block changed nothing: done
                    if (counter >= 0 && left[l] > 1) {
                        if (stopIn[l] >= 0) {
                            if (--stopIn[l] == 0) { R[counter][l] += bonus[l]; save(l); continue; }
                        } else if (!off[l]) {  // as skipPeriods
                            bool snapNow = !snapped[l];
                            if (snapped[l]) {
                                ++since[l];
                                if (same[l]) {
                                    off[l] = true;  // one skip: what is left after it is shorter than a period
                                    const uint32_t per = since[l], m = (left[l] - 1) / per;
                                    const double D = R[counter][l] - count[l];
                                    if (m != 0 && D == std::trunc(D) &&
                                        std::fabs(R[counter][l]) + double(m) * std::fabs(D) < 9007199254740992.0) {
                                        stopIn[l] = int32_t(left[l] - 1 - m * per);
                                        bonus[l] = double(m) * D;
                                        if (stopIn[l] == 0) { R[counter][l] += bonus[l]; save(l); continue; }
                                    }
                                } else if (since[l] >= power[l]) {
                                    power[l] *= 2;  // a new snapshot, twice as far
                                    snapNow = true;
                                }
                            }
                            if (snapNow) takeSnap(l);
                        }
                    }
                    if (--left[l] == 0) save(l);
                }
            }
        }
    }

    // Runs rcode[from, to) on the lanes of M (all: the lanes in use); false if it nests too deep.
    template <int L>
    bool execLanes(LaneWork<L>& w, size_t from, size_t to, uint64_t M, const uint64_t all) const {
        auto& R = w.R;
        auto& seen = w.seen;
        struct Frame { uint64_t saved, elseMask; uint32_t elseAt, merge, left; };
        Frame F[96];
        // the repeat with a counter running now (it holds no other repeat): per lane, its cycle search, and for
        // a lane that found its period, the passes it still runs before taking the skip and stopping
        int counter = -1;
        auto& cs = w.cs;
        auto& stopIn = w.stopIn;
        auto& bonus = w.bonus;
        int fp = 0;
        uint32_t pass = 0;  // of the keyed repeat running now
        const size_t N = to;
        for (size_t pc = from;;) {
            while (fp && pc == F[fp - 1].merge) M = F[--fp].saved;
            if (pc >= N) break;
            const RInstr& J = rcode[pc++];
            switch (J.op) {
                case rMov:
                    if (J.d < kHomes && M != all) {
                        for (int l = 0; l < L; ++l)
                            if (M >> l & 1) R[J.d][l] = R[J.a][l];
                    } else {
                        for (int l = 0; l < L; ++l) R[J.d][l] = R[J.a][l];
                    }
                    break;
                case rAddK: { const double v = pool[J.to]; for (int l = 0; l < L; ++l) R[J.d][l] = R[J.a][l] + v; break; }
                case rMulK: { const double v = pool[J.to]; for (int l = 0; l < L; ++l) R[J.d][l] = R[J.a][l] * v; break; }
                case rLoadK: {
                    const double v = pool[J.to];
                    for (int l = 0; l < L; ++l)
                        if (J.d >= kHomes || (M >> l & 1)) R[J.d][l] = v;
                    break;
                }
                case rLoadKey: {
                    const double v = keys[J.to + pass];
                    for (int l = 0; l < L; ++l) R[J.d][l] = v;
                    break;
                }
                case rBrz: {
                    uint64_t T = 0;
                    for (int l = 0; l < L; ++l) T |= uint64_t(R[J.a][l] != 0) << l;
                    T &= M;
                    const uint64_t Fm = M & ~T;
                    if (fp >= 95) return false;
                    if (!J.b) {  // if
                        if (!T) { pc = J.to; break; }
                        F[fp++] = {M, 0, 0, J.to, 0};
                        M = T;
                    } else {     // ifelse
                        const uint32_t merge = rcode[J.to - 1].to;
                        if (T) {
                            F[fp++] = {M, Fm, J.to, merge, 0};
                            M = T;
                        } else {
                            F[fp++] = {M, 0, 0, merge, 0};
                            M = Fm;
                            pc = J.to;
                        }
                    }
                    break;
                }
                case rJump: {  // end of a then-part: run the else-part for the other lanes
                    Frame& f = F[fp - 1];
                    if (f.elseMask) { M = f.elseMask; f.elseMask = 0; pc = f.elseAt; }
                    else pc = J.to;
                    break;
                }
                case rRepeat:
                    if (J.b && M == all) {  // keyed: in single precision when that is exact
                        const auto it = fast_.find(uint32_t(pc - 1));
                        if (it != fast_.end() && runFast<L>(it->second, R)) {
                            pc = it->second.end + 1;
                            break;
                        }
                    }
                    if (fp >= 95) return false;
                    F[fp++] = {M, 0, 0, ~0u, J.to};
                    pass = 0;
                    if (J.b) { counter = -1; break; }  // keyed
                    for (int k = 0; k < J.d; ++k) std::copy(R[k], R[k] + L, seen[k]);
                    counter = int(J.a) - 1;
                    if (counter >= 0)
                        for (int l = 0; l < L; ++l) { cs[l] = CycleSearch{}; stopIn[l] = -1; }
                    break;
                case rRepeatEnd: {
                    Frame& f = F[fp - 1];
                    if (J.b) {  // keyed: every pass runs
                        ++pass;
                        if (--f.left == 0) M = F[--fp].saved;
                        else pc = J.to;
                        break;
                    }
                    uint64_t moved = 0;
                    for (int k = 0; k < J.d; ++k)
                        for (int l = 0; l < L; ++l) {
                            moved |= uint64_t(R[k][l] != seen[k][l]) << l;
                            seen[k][l] = R[k][l];
                        }
                    M &= moved;  // lanes whose block changed nothing are done
                    if (counter >= 0 && f.left > 1) {
                        for (int l = 0; l < L; ++l) {
                            if (!(M >> l & 1)) continue;
                            if (stopIn[l] >= 0) {
                                if (--stopIn[l] == 0) { R[counter][l] += bonus[l]; M &= ~(uint64_t(1) << l); }
                                continue;
                            }
                            double h[kHomes];
                            for (int k = 0; k < J.d; ++k) h[k] = R[k][l];
                            double add = 0;
                            const uint32_t skip = skipPeriods(cs[l], h, J.d, counter, f.left - 1, add);
                            if (!skip) continue;
                            // the passes left after the skip still run; then the lane stops with the skipped ones added
                            stopIn[l] = int32_t(f.left - 1 - skip);
                            bonus[l] = add;
                            if (stopIn[l] == 0) { R[counter][l] += add; M &= ~(uint64_t(1) << l); }
                        }
                    }
                    if (--f.left == 0 || M == 0) { M = F[--fp].saved; counter = -1; }
                    else pc = J.to;
                    break;
                }
                case kAdd: for (int l = 0; l < L; ++l) R[J.d][l] = R[J.a][l] + R[J.b][l]; break;
                case kSub: for (int l = 0; l < L; ++l) R[J.d][l] = R[J.a][l] - R[J.b][l]; break;
                case kMul: for (int l = 0; l < L; ++l) R[J.d][l] = R[J.a][l] * R[J.b][l]; break;
                case kLt: for (int l = 0; l < L; ++l) R[J.d][l] = R[J.a][l] < R[J.b][l]; break;
                case kGe: for (int l = 0; l < L; ++l) R[J.d][l] = R[J.a][l] >= R[J.b][l]; break;
                case kGt: for (int l = 0; l < L; ++l) R[J.d][l] = R[J.a][l] > R[J.b][l]; break;
                case kLe: for (int l = 0; l < L; ++l) R[J.d][l] = R[J.a][l] <= R[J.b][l]; break;
                case kEq: for (int l = 0; l < L; ++l) R[J.d][l] = R[J.a][l] == R[J.b][l]; break;
                case kNe: for (int l = 0; l < L; ++l) R[J.d][l] = R[J.a][l] != R[J.b][l]; break;
                case kNeg: for (int l = 0; l < L; ++l) R[J.d][l] = -R[J.a][l]; break;
                case kAbs: for (int l = 0; l < L; ++l) R[J.d][l] = std::fabs(R[J.a][l]); break;
                case kDiv:
                    for (int l = 0; l < L; ++l) {
                        const double bv = R[J.b][l];
                        R[J.d][l] = bv != 0 ? R[J.a][l] / bv : 0;
                    }
                    break;
                case kMod: case kIdiv:
                    if (J.op == kMod && J.b >= kHomes && J.b < tempBase() && modByConst<L>(R[J.a], R[J.d], consts[size_t(J.b - kHomes)]))
                        break;
                    for (int l = 0; l < L; ++l) {
                        const int64_t ia = psInt(R[J.a][l]), ib = psInt(R[J.b][l]);
                        R[J.d][l] = ib == 0 ? 0 : J.op == kMod ? double(ia % ib) : double(ia / ib);
                    }
                    break;
                case kCvi: case kTruncate: for (int l = 0; l < L; ++l) R[J.d][l] = std::trunc(R[J.a][l]); break;
                default:
                    if (psBinary(PsOp(J.op))) for (int l = 0; l < L; ++l) R[J.d][l] = psApply2(PsOp(J.op), R[J.a][l], R[J.b][l]);
                    else for (int l = 0; l < L; ++l) R[J.d][l] = psApply1(PsOp(J.op), R[J.a][l]);
            }
        }
        return true;
    }
    // An instruction of a pass in int32 (see intloop.h): d = op(a, b) [+ c] + keys[to + pass] + add, reduced.
    // A kMod instruction starts as a kCopy with op.mod set; how it reduces is chosen per batch (runInt).
    struct IInstr {
        intloop::Op op;
        uint16_t d = 0, a = 0, b = 0, c = 0;
        bool key = false;
        uint32_t to = 0;
        int32_t add = 0;
        int32_t klo = 0, khi = 0;  // the range of the keys
    };
    // Keyed repeats of straight integer arithmetic, run in int32 or in single precision when that gives the
    // same result.
    struct FInstr {
        uint8_t op;
        uint16_t d, a, b;
        uint32_t to;     // rLoadKey: keys[to + pass]
        float k, inv;    // rLoadK, rAddK, rMulK: the constant; kMod, kIdiv: |divisor| and its reciprocal
        float klo, khi;  // rLoadKey: the range of its keys
        bool neg;        // kIdiv: the divisor is negative
    };
    struct FastLoop {
        uint32_t end = 0, count = 0;
        std::vector<FInstr> code;
        uint16_t slots = 0;
        std::vector<std::pair<uint16_t, uint16_t>> state;  // (register, slot it starts each pass in)
        std::vector<std::pair<uint16_t, double>> fixed;    // (slot, constant)
        std::vector<std::pair<uint16_t, uint16_t>> next;   // (state slot, slot of its value after a pass)
        std::vector<std::pair<uint16_t, uint16_t>> copies; // (to, from): 'next' as copies in a safe order
        bool rename = false;  // 'next' as an exchange of buffers instead
        std::vector<uint16_t> spare, need;  // the buffers of 'spare' go to 'need'
        std::vector<IInstr> icode;  // the pass in int32 with fused instructions, when it has that form
    };
    std::unordered_map<uint32_t, FastLoop> fast_;  // by the rRepeat's index
    std::vector<int32_t> ikeys_;  // keys as int32 (see buildInt)
    bool straightFast_ = false;
    struct Pool { uint32_t at, end; };
    std::vector<Pool> pools_;  // long repeats outside any branch or repeat: their points share the lanes (runPooled)  // fast loops, and no branches or other repeats: no lane masks needed

    void prepareFast() {
        const int tb = tempBase();
        auto intK = [](double v) { return std::isfinite(v) && v == std::trunc(v) && std::fabs(v) < 16777216.0; };
        for (uint32_t at = 0; at < rcode.size(); ++at) {
            if (rcode[at].op != rRepeat || !rcode[at].b) continue;
            const int depth = rcode[at].d;
            FastLoop F;
            F.count = rcode[at].to;
            std::vector<int> cur(kMaxRegs, -1), stateSlot(kMaxRegs, -1);
            bool ok = true;
            auto use = [&](uint16_t r) -> uint16_t {
                if (cur[r] >= 0) return uint16_t(cur[r]);
                const uint16_t sl = F.slots++;
                if (r < depth) {
                    F.state.push_back({r, sl});
                    stateSlot[r] = sl;
                } else if (r >= kHomes && r < tb && intK(consts[size_t(r - kHomes)])) {
                    F.fixed.push_back({sl, consts[size_t(r - kHomes)]});
                } else {
                    ok = false;  // a temporary from before the pass, or another register
                }
                cur[r] = sl;
                return sl;
            };
            uint32_t pc = at + 1;
            for (; pc < rcode.size() && ok && F.slots < 4000; ++pc) {
                const RInstr& J = rcode[pc];
                if (J.op == rRepeatEnd) break;
                if (J.d >= kHomes && J.d < tb) { ok = false; break; }  // writes a constant's register
                if (J.d < kHomes && J.d >= depth) { ok = false; break; }
                if (J.op == rMov) {
                    cur[J.d] = use(J.a);
                    continue;
                }
                FInstr f{J.op, 0, 0, 0, J.to, 0, 0, 0, 0, false};
                switch (J.op) {
                    case kNeg: case kAbs: f.a = use(J.a); break;
                    case kAdd: case kSub: case kMul: f.a = use(J.a); f.b = use(J.b); break;
                    case rLoadK: case rAddK: case rMulK:
                        if (J.op != rLoadK) f.a = use(J.a);
                        ok = intK(pool[J.to]);
                        f.k = float(pool[J.to]);
                        break;
                    case rLoadKey: {
                        double lo = INFINITY, hi = -INFINITY;
                        for (uint32_t c = 0; c < F.count && ok; ++c) {
                            const double v = keys[J.to + c];
                            ok = intK(v);
                            lo = std::min(lo, v);
                            hi = std::max(hi, v);
                        }
                        f.klo = float(lo);
                        f.khi = float(hi);
                        break;
                    }
                    case kMod: case kIdiv: {
                        if (J.b < kHomes || J.b >= tb) { ok = false; break; }
                        const double c = consts[size_t(J.b - kHomes)];
                        ok = intK(c) && c != 0;
                        f.a = use(J.a);
                        f.k = float(std::fabs(c));
                        f.inv = 1.f / f.k;
                        f.neg = c < 0;
                        break;
                    }
                    default: ok = false;
                }
                f.d = F.slots++;
                cur[J.d] = f.d;
                F.code.push_back(f);
            }
            if (!ok || pc >= rcode.size() || rcode[pc].op != rRepeatEnd) continue;
            for (int r = 0; r < depth; ++r) {
                if (cur[size_t(r)] < 0 || cur[size_t(r)] == stateSlot[size_t(r)]) continue;  // unchanged
                if (stateSlot[size_t(r)] < 0) {  // written but never read: still state
                    stateSlot[size_t(r)] = F.slots++;
                    F.state.push_back({uint16_t(r), uint16_t(stateSlot[size_t(r)])});
                }
                F.next.push_back({uint16_t(stateSlot[size_t(r)]), uint16_t(cur[size_t(r)])});
            }
            std::vector<int> uses(F.slots, 0);
            for (const FInstr& f : F.code) {
                if (f.op == kNeg || f.op == kAbs || f.op == rAddK || f.op == rMulK || f.op == kMod || f.op == kIdiv) ++uses[f.a];
                if (f.op == kAdd || f.op == kSub || f.op == kMul) ++uses[f.a], ++uses[f.b];
            }
            for (const auto& nx : F.next) ++uses[nx.second];
            for (size_t i = 0; i < F.code.size(); ++i) {
                const FInstr& k = F.code[i];
                if (k.op != rLoadKey || uses[k.d] != 1) continue;
                for (size_t j = i + 1; j < F.code.size(); ++j) {
                    FInstr& f = F.code[j];
                    if (f.op != kAdd || (f.a != k.d && f.b != k.d)) continue;
                    f.op = rAddKey;
                    f.a = f.a == k.d ? f.b : f.a;
                    f.to = k.to;
                    f.klo = k.klo, f.khi = k.khi;
                    F.code.erase(F.code.begin() + std::ptrdiff_t(i));
                    --i;
                    break;
                }
            }
            // The state's new values as an exchange of buffers when every one comes from a different slot,
            // else as copies in a safe order.
            {
                std::vector<char> isIn(F.slots, 0), isFrom(F.slots, 0), isState(F.slots, 0);
                for (const auto& st : F.state) isState[st.second] = 1;
                bool distinct = true;
                for (const auto& [in, from] : F.next) {
                    isIn[in] = 1;
                    distinct &= !isFrom[from];
                    isFrom[from] = 1;
                }
                if (distinct) {
                    for (const auto& [in, from] : F.next) {
                        if (!isFrom[in]) F.spare.push_back(in);
                        if (!isIn[from] && !isState[from]) F.need.push_back(from);
                    }
                    F.rename = F.spare.size() >= F.need.size() && F.next.size() <= 8;
                    F.spare.resize(std::min(F.spare.size(), F.need.size()));
                }
            }
            std::vector<std::pair<uint16_t, uint16_t>> left = F.next;
            while (!left.empty()) {
                size_t k = 0;
                for (; k < left.size(); ++k) {
                    bool needed = false;
                    for (const auto& o : left) needed |= o.second == left[k].first && &o != &left[k];
                    if (!needed) break;
                }
                if (k == left.size()) {  // a cycle
                    const uint16_t t = F.slots++;
                    F.copies.push_back({t, left[0].second});
                    left[0].second = t;
                    continue;
                }
                if (left[k].first != left[k].second) F.copies.push_back(left[k]);
                left.erase(left.begin() + std::ptrdiff_t(k));
            }
            F.end = pc;
            buildInt(F);
            fast_.emplace(at, std::move(F));
        }
        straightFast_ = !fast_.empty();
        for (const RInstr& J : rcode)
            if (J.op == rBrz || J.op == rJump || (J.op == rRepeat && !J.b)) straightFast_ = false;
    }

    // The pass of F as int32 instructions (see intloop.h); F.icode stays empty when the pass has another form.
    void buildInt(FastLoop& F) {
        if (ikeys_.size() != keys.size()) {  // the keys as int32 where they are integers (fast loops check)
            ikeys_.resize(keys.size());
            for (size_t i = 0; i < keys.size(); ++i)
                ikeys_[i] = std::fabs(keys[i]) < 2147483648.0 ? int32_t(keys[i]) : 0;
        }
        std::vector<IInstr> v;
        for (const FInstr& f : F.code) {
            IInstr I;
            I.d = f.d, I.a = f.a, I.b = f.b;
            switch (f.op) {
                case rLoadK: I.op.kind = intloop::kLoad, I.op.imm = int32_t(f.k); break;
                case rLoadKey: I.op.kind = intloop::kLoad, I.key = true, I.to = f.to; break;
                case rAddKey: I.op.kind = intloop::kCopy, I.key = true, I.to = f.to; break;
                case rAddK: I.op.kind = intloop::kCopy, I.add = int32_t(f.k); break;
                case rMulK: I.op.kind = intloop::kMulK, I.op.imm = int32_t(f.k); break;
                case kAdd: I.op.kind = intloop::kAdd; break;
                case kSub: I.op.kind = intloop::kSub; break;
                case kMul: I.op.kind = intloop::kMul; break;
                case kNeg: I.op.kind = intloop::kNeg; break;
                case kAbs: I.op.kind = intloop::kAbs; break;
                case kMod:
                    if (!(f.k >= 2 && f.k <= 1073741824.f)) return;
                    I.op.kind = intloop::kCopy, I.op.mod = intloop::kExact;
                    I.op.m = int32_t(f.k);
                    I.op.magic = int32_t((int64_t(1) << 31) / I.op.m);
                    break;
                default: return;
            }
            if (I.key) I.klo = int32_t(f.klo), I.khi = int32_t(f.khi);
            v.push_back(I);
        }
        auto binary = [](const IInstr& I) {
            return I.op.kind == intloop::kMul || I.op.kind == intloop::kAdd || I.op.kind == intloop::kSub;
        };
        std::vector<int> uses(F.slots, 0), def(F.slots, -1);
        for (size_t i = 0; i < v.size(); ++i) {
            const IInstr& I = v[i];
            if (I.op.kind != intloop::kLoad) ++uses[I.a];
            if (binary(I)) ++uses[I.b];
            def[I.d] = int(i);
        }
        for (const auto& nx : F.next) ++uses[nx.second];
        std::vector<char> dead(v.size(), 0);
        // The instruction that made slot t, when only X reads t and that instruction can take X's work.
        auto producer = [&](uint16_t t) -> IInstr* {
            if (uses[t] != 1 || def[t] < 0) return nullptr;
            IInstr& P = v[size_t(def[t])];
            return P.op.mod == intloop::kNone ? &P : nullptr;
        };
        for (size_t i = 0; i < v.size(); ++i) {
            IInstr& X = v[i];
            IInstr* P = nullptr;
            if (X.op.kind == intloop::kCopy && X.op.mod == intloop::kNone) {  // + key / constant
                P = producer(X.a);
                if (!P || (P->key && X.key)) continue;
                const int64_t add = int64_t(P->add) + X.add;
                if (add != int32_t(add)) continue;
                if (X.key) P->key = true, P->to = X.to, P->klo = X.klo, P->khi = X.khi;
                P->add = int32_t(add);
            } else if (X.op.kind == intloop::kAdd && !X.key && X.add == 0) {  // product + slot
                for (int side = 0; side < 2 && !P; ++side) {
                    const uint16_t t = side ? X.b : X.a, o = side ? X.a : X.b;
                    IInstr* Q = producer(t);
                    if (!Q || Q->op.c || (Q->op.kind != intloop::kMul && Q->op.kind != intloop::kMulK)) continue;
                    if (def[o] >= 0 && def[o] >= int(Q - v.data())) continue;  // o is made after Q runs
                    if (o == t) continue;
                    Q->op.c = true, Q->c = o;
                    P = Q;
                }
                if (!P) continue;
            } else if (X.op.kind == intloop::kCopy && X.op.mod != intloop::kNone && !X.key && X.add == 0) {  // mod
                P = producer(X.a);
                if (!P) continue;
                P->op.mod = X.op.mod, P->op.m = X.op.m, P->op.magic = X.op.magic;
            } else {
                continue;
            }
            def[X.d] = def[P->d];
            P->d = X.d;
            dead[i] = 1;
        }
        F.icode.clear();
        for (size_t i = 0; i < v.size(); ++i) {
            if (dead[i]) continue;
            if (v[i].op.kind == intloop::kMul && v[i].a == v[i].b) v[i].op.kind = intloop::kSqr;
            F.icode.push_back(v[i]);
        }
    }

    // Value ranges in a pass run in int32: t, the value the program computes; r, the one held in the lanes,
    // equal to t (mu = 0) or equal to it modulo mu.
    struct IRange {
        double tlo = 0, thi = 0, rlo = 0, rhi = 0;
        int64_t mu = 0;
    };
    // Whether the pass, from the lanes' state, keeps every value an int32; mode gets each instruction's
    // reduction, stateMu each state slot's modulus (0: exact).
    template <int L>
    bool analyseInt(const FastLoop& F, const double (&R)[kMaxRegs][L], bool lazy, std::vector<intloop::Mod>& mode,
                    std::vector<int64_t>& stateMu) const {
        std::vector<std::pair<double, double>> spans;
        for (const auto& [r, sl] : F.state) {
            double a = INFINITY, b = -INFINITY;
            for (int l = 0; l < L; ++l) {
                const double x = R[r][l];
                if (!(std::fabs(x) <= 2147483647.0) || x != std::trunc(x)) return false;
                a = std::min(a, x), b = std::max(b, x);
            }
            spans.push_back({a, b});
        }
        return this->analyseRanges(F, spans, lazy, mode, stateMu);
    }
    // The same from the range of each state slot (in F.state's order), integers within int32.
    bool analyseRanges(const FastLoop& F, const std::vector<std::pair<double, double>>& spans, bool lazy,
                       std::vector<intloop::Mod>& mode, std::vector<int64_t>& stateMu) const {
        constexpr double kMax = 2147483647.0;
        mode.assign(F.icode.size(), intloop::kNone);
        std::vector<IRange> g(F.slots);
        std::vector<IRange> st;
        for (const auto& [a, b] : spans) st.push_back({a, b, a, b, 0});
        for (const auto& [sl, x] : F.fixed) {
            if (!(std::fabs(x) <= kMax) || x != std::trunc(x)) return false;
            g[sl] = {x, x, x, x, 0};
        }
        auto join = [](int64_t a, int64_t b, int64_t& out) {
            if (a && b && a != b) return false;
            out = a ? a : b;
            return true;
        };
        auto span = [](double a, double b, double c, double d, double& lo, double& hi) {
            lo = std::min({a, b, c, d}), hi = std::max({a, b, c, d});
        };
        for (int round = 0; round < 48; ++round) {
            for (size_t i = 0; i < F.state.size(); ++i) g[F.state[i].second] = st[i];
            for (size_t i = 0; i < F.icode.size(); ++i) {
                const IInstr& I = F.icode[i];
                const IRange A = g[I.a], B = g[I.b];
                IRange x;
                switch (I.op.kind) {
                    case intloop::kLoad: x = {double(I.op.imm), double(I.op.imm), double(I.op.imm), double(I.op.imm), 0}; break;
                    case intloop::kCopy: x = A; break;
                    case intloop::kMul:
                        if (!join(A.mu, B.mu, x.mu)) return false;
                        span(A.tlo * B.tlo, A.tlo * B.thi, A.thi * B.tlo, A.thi * B.thi, x.tlo, x.thi);
                        span(A.rlo * B.rlo, A.rlo * B.rhi, A.rhi * B.rlo, A.rhi * B.rhi, x.rlo, x.rhi);
                        break;
                    case intloop::kSqr:  // the product of a value with itself: never negative
                        x.mu = A.mu;
                        x.tlo = A.tlo <= 0 && A.thi >= 0 ? 0 : std::min(A.tlo * A.tlo, A.thi * A.thi);
                        x.thi = std::max(A.tlo * A.tlo, A.thi * A.thi);
                        x.rlo = A.rlo <= 0 && A.rhi >= 0 ? 0 : std::min(A.rlo * A.rlo, A.rhi * A.rhi);
                        x.rhi = std::max(A.rlo * A.rlo, A.rhi * A.rhi);
                        break;
                    case intloop::kMulK: {
                        const double k = I.op.imm;
                        x.mu = A.mu;
                        span(A.tlo * k, A.thi * k, A.tlo * k, A.thi * k, x.tlo, x.thi);
                        span(A.rlo * k, A.rhi * k, A.rlo * k, A.rhi * k, x.rlo, x.rhi);
                        break;
                    }
                    case intloop::kAdd:
                        if (!join(A.mu, B.mu, x.mu)) return false;
                        x.tlo = A.tlo + B.tlo, x.thi = A.thi + B.thi, x.rlo = A.rlo + B.rlo, x.rhi = A.rhi + B.rhi;
                        break;
                    case intloop::kSub:
                        if (!join(A.mu, B.mu, x.mu)) return false;
                        x.tlo = A.tlo - B.thi, x.thi = A.thi - B.tlo, x.rlo = A.rlo - B.rhi, x.rhi = A.rhi - B.rlo;
                        break;
                    case intloop::kNeg: x = {-A.thi, -A.tlo, -A.rhi, -A.rlo, A.mu}; break;
                    case intloop::kAbs:
                        if (A.mu) return false;
                        x.tlo = A.tlo >= 0 ? A.tlo : A.thi <= 0 ? -A.thi : 0;
                        x.thi = std::max(std::fabs(A.tlo), std::fabs(A.thi));
                        x.rlo = x.tlo, x.rhi = x.thi;
                        break;
                }
                auto inRange = [&](const IRange& q) {
                    return q.tlo >= -kMax && q.thi <= kMax && q.rlo >= -kMax && q.rhi <= kMax;
                };
                if (!inRange(x)) return false;
                if (I.op.c) {
                    const IRange C = g[I.c];
                    if (!join(x.mu, C.mu, x.mu)) return false;
                    x.tlo += C.tlo, x.thi += C.thi, x.rlo += C.rlo, x.rhi += C.rhi;
                    if (!inRange(x)) return false;
                }
                const double slo = (I.key ? I.klo : 0) + double(I.add), shi = (I.key ? I.khi : 0) + double(I.add);
                x.tlo += slo, x.thi += shi, x.rlo += slo, x.rhi += shi;
                if (!inRange(x)) return false;
                if (I.op.mod != intloop::kNone) {
                    const double m = I.op.m;
                    if (x.mu && x.mu != I.op.m) return false;
                    if (x.tlo >= 0 && x.rlo >= 0) {
                        const double t1 = std::min(m - 1, x.thi);
                        if (lazy) {
                            mode[i] = intloop::kLazy;
                            x = {0, t1, 0, std::min(2 * m - 1, x.rhi), I.op.m};
                        } else {
                            mode[i] = intloop::kExact;
                            x = {0, t1, 0, t1, 0};
                        }
                    } else {
                        if (x.mu) return false;  // the sign needs the true value
                        mode[i] = intloop::kSigned;
                        const double lo = x.tlo >= 0 ? 0 : -std::min(m - 1, -x.tlo), hi = x.thi <= 0 ? 0 : std::min(m - 1, x.thi);
                        x = {lo, hi, lo, hi, 0};
                    }
                }
                g[I.d] = x;
            }
            bool inside = true;  // the state after a pass within the state before it
            for (const auto& [in, from] : F.next) {
                size_t i = 0;
                while (F.state[i].second != in) ++i;
                const IRange& n = g[from];
                IRange& s = st[i];
                int64_t mu;
                if (!join(s.mu, n.mu, mu)) return false;
                if (n.tlo < s.tlo || n.thi > s.thi || n.rlo < s.rlo || n.rhi > s.rhi || mu != s.mu) {
                    inside = false;
                    s = {std::min(s.tlo, n.tlo), std::max(s.thi, n.thi), std::min(s.rlo, n.rlo), std::max(s.rhi, n.rhi), mu};
                }
            }
            if (!inside) continue;
            // After the loop, a state slot held modulo mu is reduced: its value must be a mod's, in [0, mu).
            stateMu.assign(F.state.size(), 0);
            for (size_t i = 0; i < F.state.size(); ++i) {
                const IRange& s = st[i];
                if (!s.mu) continue;
                if (s.tlo < 0 || s.thi >= double(s.mu) || s.rlo < 0) return false;
                stateMu[i] = s.mu;
            }
            return true;
        }
        return false;
    }

    template <int L>
#if defined(__GNUC__)
    __attribute__((noinline))
#endif
    bool runInt(const FastLoop& F, double (&R)[kMaxRegs][L]) const {
        auto& mode = perThread<std::vector<intloop::Mod>>([] {});
        auto& stateMu = perThread<std::vector<int64_t>>([] {});
        if (!analyseInt<L>(F, R, true, mode, stateMu) && !analyseInt<L>(F, R, false, mode, stateMu)) return false;
        auto& buf = perThread<std::vector<int32_t>>([] {});
        auto& P = perThread<std::vector<int32_t*>>([] {});
        buf.resize(size_t(F.slots) * L + 16);
        P.resize(F.slots);
        for (uint16_t i = 0; i < F.slots; ++i) P[i] = buf.data() + size_t(i) * L;
        for (const auto& [r, sl] : F.state)
            for (int l = 0; l < L; ++l) P[sl][l] = int32_t(R[r][l]);
        for (const auto& [sl, x] : F.fixed)
            for (int l = 0; l < L; ++l) P[sl][l] = int32_t(x);
        // Each instruction's loop for this batch.
        struct Step {
            intloop::Op op;
            intloop::Loop loop;
            const int32_t* key;  // its keys from the first pass, or null
            int32_t add;
            uint16_t d, a, b, c;
        };
        auto& steps = perThread<std::vector<Step>>([] {});
        steps.clear();
        const intloop::Kernel pick = intloop::best();
        for (size_t i = 0; i < F.icode.size(); ++i) {
            const IInstr& I = F.icode[i];
            Step st{I.op, nullptr, I.key ? ikeys_.data() + I.to : nullptr, I.add, I.d, I.a, I.b, I.c};
            st.op.mod = mode[i];
            st.loop = pick(st.op);
            steps.push_back(st);
        }
        for (uint32_t pass = 0; pass < F.count; ++pass) {
            for (const Step& st : steps)
                st.loop(st.op, P[st.d], P[st.a], P[st.b], P[st.c], (st.key ? st.key[pass] : 0) + st.add, L);
            if (F.rename) {
                int32_t* spare[8];
                int32_t* got[8];
                const size_t ns = std::min<size_t>(F.spare.size(), 8), nn = std::min<size_t>(F.next.size(), 8);
                for (size_t k = 0; k < ns; ++k) spare[k] = P[F.spare[k]];
                for (size_t i = 0; i < nn; ++i) got[i] = P[F.next[i].second];
                for (size_t i = 0; i < nn; ++i) P[F.next[i].first] = got[i];
                for (size_t k = 0; k < ns; ++k) P[F.need[k]] = spare[k];
            } else {
                for (const auto& [to, from] : F.copies) std::memcpy(P[to], P[from], L * sizeof(int32_t));
            }
        }
        for (size_t i = 0; i < F.state.size(); ++i) {
            const auto [r, sl] = F.state[i];
            const int64_t mu = stateMu[i];
            for (int l = 0; l < L; ++l) R[r][l] = double(mu ? int32_t(P[sl][l] % mu) : P[sl][l]);
        }
        return true;
    }

    // Whether every value of the block stays an integer below 2^24 in magnitude, from the lanes' state.
    template <int L>
    bool provenExact(const FastLoop& F, const double (&R)[kMaxRegs][L], std::vector<uint8_t>& nonneg) const {
        nonneg.assign(F.code.size(), 0);
        constexpr double kMax = 16777216.0;
        std::vector<double> lo(F.slots, 0), hi(F.slots, 0);
        std::vector<std::pair<double, double>> st;
        for (const auto& [r, sl] : F.state) {
            double a = INFINITY, b = -INFINITY;
            for (int l = 0; l < L; ++l) {
                const double v = R[r][l];
                if (!(std::fabs(v) < kMax) || v != std::trunc(v)) return false;
                a = std::min(a, v);
                b = std::max(b, v);
            }
            st.push_back({a, b});
        }
        for (const auto& [sl, v] : F.fixed) lo[sl] = hi[sl] = v;
        for (int round = 0; round < 48; ++round) {
            for (size_t i = 0; i < F.state.size(); ++i) lo[F.state[i].second] = st[i].first, hi[F.state[i].second] = st[i].second;
            for (const FInstr& f : F.code) {
                const double al = lo[f.a], ah = hi[f.a], bl = lo[f.b], bh = hi[f.b];
                double a = 0, b = 0;
                switch (f.op) {
                    case rLoadK: a = b = f.k; break;
                    case rLoadKey: a = f.klo, b = f.khi; break;
                    case rAddKey: a = al + f.klo, b = ah + f.khi; break;
                    case rAddK: a = al + f.k, b = ah + f.k; break;
                    case rMulK: a = std::min(al * f.k, ah * f.k), b = std::max(al * f.k, ah * f.k); break;
                    case kAdd: a = al + bl, b = ah + bh; break;
                    case kSub: a = al - bh, b = ah - bl; break;
                    case kMul: {
                        const double p[4] = {al * bl, al * bh, ah * bl, ah * bh};
                        a = *std::min_element(p, p + 4), b = *std::max_element(p, p + 4);
                        break;
                    }
                    case kNeg: a = -ah, b = -al; break;
                    case kAbs: a = al >= 0 ? al : ah <= 0 ? -ah : 0, b = std::max(std::fabs(al), std::fabs(ah)); break;
                    case kMod: {
                        if (std::max(std::fabs(al), std::fabs(ah)) + f.k >= kMax) return false;
                        const double m = f.k - 1;
                        a = al >= 0 ? 0 : -std::min(m, std::fabs(al));
                        b = ah <= 0 ? 0 : std::min(m, ah);
                        break;
                    }
                    case kIdiv: {
                        if (std::max(std::fabs(al), std::fabs(ah)) + f.k >= kMax) return false;
                        const double q0 = std::trunc(al / f.k), q1 = std::trunc(ah / f.k);
                        a = f.neg ? -q1 : q0, b = f.neg ? -q0 : q1;
                        break;
                    }
                    default: return false;
                }
                if (!(a > -kMax && b < kMax)) return false;
                nonneg[size_t(&f - F.code.data())] = al >= 0;
                lo[f.d] = a, hi[f.d] = b;
            }
            bool inside = true;  // the state after a pass within the state before it
            for (const auto& [in, from] : F.next) {
                size_t i = 0;
                while (F.state[i].second != in) ++i;
                if (lo[from] < st[i].first || hi[from] > st[i].second) {
                    inside = false;
                    st[i].first = std::min(st[i].first, lo[from]);
                    st[i].second = std::max(st[i].second, hi[from]);
                }
            }
            if (inside) return true;
        }
        return false;
    }

    template <int L>
#if defined(__GNUC__)
    __attribute__((noinline))
#endif
    bool runFast(const FastLoop& F, double (&R)[kMaxRegs][L]) const {
        if (AccelPass* h = L == kFastLanes ? accelPass() : nullptr; h && h->F == &F) {  // evalAccel: state out, or back in
            const size_t ns = F.state.size();
            for (size_t k = 0; k < ns; ++k) {
                const uint16_t r = F.state[k].first;
                int32_t* v = h->st + k * h->n + h->base;
                if (h->inject) {
                    const int64_t mu = (*h->mu)[k];
                    for (int l = 0; l < L; ++l) {
                        const int32_t x = v[std::min(l, h->lanes - 1)];
                        R[r][l] = double(mu ? int32_t(x % mu) : x);
                    }
                } else {
                    for (int l = 0; l < h->lanes; ++l) {
                        const double x = R[r][l];
                        if (!(std::fabs(x) <= 2147483647.0) || x != std::trunc(x)) h->ok = false;
                        v[l] = h->ok ? int32_t(x) : 0;
                    }
                }
            }
            h->seen = true;
            return true;
        }
        if (!F.icode.empty() && runInt<L>(F, R)) return true;
        auto& nonneg = perThread<std::vector<uint8_t>>([] {});  // per instruction: its operand a is never negative
        if (!provenExact<L>(F, R, nonneg)) return false;
        auto& buf = perThread<std::vector<float>>([] {});
        auto& P = perThread<std::vector<float*>>([] {});
        buf.resize(size_t(F.slots) * L + 16);
        P.resize(F.slots);
        for (uint16_t i = 0; i < F.slots; ++i) P[i] = buf.data() + size_t(i) * L;
        for (const auto& [r, sl] : F.state)
            for (int l = 0; l < L; ++l) P[sl][l] = float(R[r][l]);
        for (const auto& [sl, v] : F.fixed)
            for (int l = 0; l < L; ++l) P[sl][l] = float(v);
        for (uint32_t pass = 0; pass < F.count; ++pass) {
            for (size_t i = 0; i < F.code.size(); ++i) {
                const FInstr& f = F.code[i];
                float* d = P[f.d];  // never an operand's slot
                const float* a = P[f.a];
                const float* b = P[f.b];
                switch (f.op) {
                    case rLoadK: for (int l = 0; l < L; ++l) d[l] = f.k; break;
                    case rLoadKey: { const float v = float(keys[f.to + pass]); for (int l = 0; l < L; ++l) d[l] = v; break; }
                    case rAddKey: { const float v = float(keys[f.to + pass]); for (int l = 0; l < L; ++l) d[l] = a[l] + v; break; }
                    case rAddK: for (int l = 0; l < L; ++l) d[l] = a[l] + f.k; break;
                    case rMulK: for (int l = 0; l < L; ++l) d[l] = a[l] * f.k; break;
                    case kAdd: for (int l = 0; l < L; ++l) d[l] = a[l] + b[l]; break;
                    case kSub: for (int l = 0; l < L; ++l) d[l] = a[l] - b[l]; break;
                    case kMul: for (int l = 0; l < L; ++l) d[l] = a[l] * b[l]; break;
                    case kNeg: for (int l = 0; l < L; ++l) d[l] = -a[l]; break;
                    case kAbs: for (int l = 0; l < L; ++l) d[l] = std::fabs(a[l]); break;
                    case kMod: {
                        // The result takes the dividend's sign.
                        const float m = f.k, inv = f.inv;
                        if (m == 1) { for (int l = 0; l < L; ++l) d[l] = 0; break; }
                        if (nonneg[i]) {
                            for (int l = 0; l < L; ++l) {
                                float r = std::fma(-m, std::trunc(a[l] * inv), a[l]);
                                r += r < 0 ? m : 0.f;
                                d[l] = r >= m ? r - m : r;
                            }
                            break;
                        }
                        for (int l = 0; l < L; ++l) {
                            const float x = std::fabs(a[l]);
                            float r = std::fma(-m, std::trunc(x * inv), x);
                            r += r < 0 ? m : 0.f;
                            r -= r >= m ? m : 0.f;
                            d[l] = std::copysign(r, a[l]) + 0.f;
                        }
                        break;
                    }
                    case kIdiv: {
                        const float m = f.k, inv = f.inv;
                        for (int l = 0; l < L; ++l) {
                            const float x = std::fabs(a[l]);
                            float q = std::trunc(x * inv);
                            const float r = std::fma(-m, q, x);
                            q += r >= m ? 1.f : 0.f;
                            q -= r < 0 ? 1.f : 0.f;
                            d[l] = ((a[l] < 0) != f.neg ? -q : q) + 0.f;
                        }
                        break;
                    }
                    default: break;
                }
            }
            if (F.rename) {
                float* spare[8];
                float* got[8];
                const size_t ns = std::min<size_t>(F.spare.size(), 8), nn = std::min<size_t>(F.next.size(), 8);
                for (size_t k = 0; k < ns; ++k) spare[k] = P[F.spare[k]];
                for (size_t i = 0; i < nn; ++i) got[i] = P[F.next[i].second];
                for (size_t i = 0; i < nn; ++i) P[F.next[i].first] = got[i];
                for (size_t k = 0; k < ns; ++k) P[F.need[k]] = spare[k];
            } else {
                for (const auto& [to, from] : F.copies) std::memcpy(P[to], P[from], L * sizeof(float));
            }
        }
        for (const auto& [r, sl] : F.state)
            for (int l = 0; l < L; ++l) R[r][l] = double(P[sl][l]);
        return true;
    }

    // x mod c on every lane, when every x is an integer below 2^31 and c a non-zero integer; false otherwise.
    template <int L>
    static bool modByConst(const double* a, double* d, double c) {
        const double m = std::fabs(c);
        if (!(m >= 1 && m < 2147483648.0) || m != std::trunc(m)) return false;
        bool simple = true;
        for (int l = 0; l < L; ++l) simple &= a[l] == std::trunc(a[l]) && std::fabs(a[l]) < 2147483648.0;
        if (!simple) return false;
        const double inv = 1.0 / m;
        for (int l = 0; l < L; ++l) {
            const double x = std::fabs(a[l]);
            double r = x - std::trunc(x * inv) * m;
            r += r < 0 ? m : 0.0;
            r -= r >= m ? m : 0.0;
            d[l] = std::copysign(r, a[l]) + 0.0;  // the sign of x, as the integer operator; never -0
        }
        return true;
    }
    void runEach(const double* in, float* out, int n) const {
        for (int i = 0; i < n; ++i) evalD(in + size_t(i) * size_t(nIn), out + size_t(i) * size_t(nOut));
    }

    // Compiler state: each stack slot is a constant or a register; temporaries are reference counted.
    struct Val { bool k; double c; uint16_t r; };
    struct Comp {
        std::vector<Val> st;
        std::vector<int> refs = std::vector<int>(kMaxRegs, 0);
        std::vector<uint16_t> freeT, loaded;  // loaded: temporaries holding pool constants for one instruction
        int nextT = 0;
        bool ok = true;
    };

    static uint64_t bitsOf(double v) { uint64_t b; std::memcpy(&b, &v, sizeof b); return b; }
    // The register of a constant, or kNoReg once the constant registers are taken.
    uint16_t constReg(Comp& C, double v) {
        const auto it = constAt.find(bitsOf(v));
        if (it != constAt.end()) return uint16_t(kHomes + it->second);
        if (consts.size() >= kMaxConstRegs) return kNoReg;
        if (kHomes + int(consts.size()) >= kMaxRegs - C.nextT) { C.ok = false; return 0; }
        constAt.emplace(bitsOf(v), uint32_t(consts.size()));
        consts.push_back(v);
        return uint16_t(kHomes + consts.size() - 1);
    }
    uint32_t poolIndex(double v) {
        const auto [it, added] = poolAt.emplace(bitsOf(v), uint32_t(pool.size()));
        if (added) pool.push_back(v);
        return it->second;
    }
    int tempBase() const { return kHomes + int(consts.size()); }
    uint16_t newTemp(Comp& C) {
        uint16_t t;
        if (!C.freeT.empty()) { t = C.freeT.back(); C.freeT.pop_back(); }
        else {
            // temporaries are numbered from the top down, so constants added later never collide
            t = uint16_t(kMaxRegs - 1 - C.nextT++);
            if (int(t) < tempBase()) { C.ok = false; return 0; }
        }
        C.refs[t] = 0;
        return t;
    }
    void hold(Comp& C, const Val& v) { if (!v.k) ++C.refs[v.r]; }
    void drop(Comp& C, const Val& v) {
        if (v.k || v.r < kHomes) return;
        if (v.r >= kHomes && v.r < tempBase()) return;  // constant register
        if (--C.refs[v.r] == 0) C.freeT.push_back(v.r);
    }
    uint16_t regOf(Comp& C, const Val& v) {
        if (!v.k) return v.r;
        const uint16_t r = constReg(C, v.c);
        if (r != kNoReg || !C.ok) return r;
        const uint16_t t = newTemp(C);
        rcode.push_back({rLoadK, t, 0, 0, poolIndex(v.c)});
        C.loaded.push_back(t);
        return t;
    }
    // Frees the temporaries regOf loaded pool constants into, once the instruction reading them is out.
    void release(Comp& C) {
        C.freeT.insert(C.freeT.end(), C.loaded.begin(), C.loaded.end());
        C.loaded.clear();
    }
    void push(Comp& C, Val v) { hold(C, v); C.st.push_back(v); }
    Val pop(Comp& C) { Val v = C.st.back(); C.st.pop_back(); drop(C, v); return v; }

    // Moves every slot into its home register (a parallel move: values sitting in other homes go through
    // temporaries first).
    void settle(Comp& C) {
        const size_t n = C.st.size();
        for (size_t i = 0; i < n && C.ok; ++i) {
            Val& v = C.st[i];
            if (!v.k && v.r < kHomes && v.r != i) {
                uint16_t t = newTemp(C);
                rcode.push_back({rMov, t, v.r, 0, 0});
                ++C.refs[t];
                v.r = t;
            }
        }
        for (size_t i = 0; i < n && C.ok; ++i) {
            Val v = C.st[i];
            if (!v.k && v.r == i) continue;
            const uint16_t k = v.k ? constReg(C, v.c) : v.r;
            if (k == kNoReg) rcode.push_back({rLoadK, uint16_t(i), 0, 0, poolIndex(v.c)});
            else rcode.push_back({rMov, uint16_t(i), k, 0, 0});
            drop(C, v);
            C.st[i] = Val{false, 0, uint16_t(i)};
        }
    }

    bool constArg(Comp& C, int& n) {
        if (C.st.empty() || !C.st.back().k) return false;
        n = psInt(pop(C).c);
        return true;
    }

    // Compiles code[from, to) from the state in C. False when the depth depends on the data, or on any
    // condition the stack interpreter treats as an error.
    bool compileRange(Comp& C, size_t from, size_t to) {
        for (size_t pc = from; pc < to && C.ok;) {
            const PsInstr& I = code[pc];
            const size_t depth = C.st.size();
            switch (I.op) {
                case kPushKey: {
                    if (depth >= 100) return false;
                    const uint16_t t = newTemp(C);
                    rcode.push_back({rLoadKey, t, 0, 0, I.to});
                    push(C, Val{false, 0, t});
                    ++pc;
                    break;
                }
                case kPush: case kTrue: case kFalse:
                    if (depth >= 100) return false;
                    push(C, Val{true, I.op == kPush ? double(I.v) : I.op == kTrue ? 1.0 : 0.0, 0});
                    ++pc;
                    break;
                case kDup:
                    if (depth < 1 || depth >= 100) return false;
                    push(C, C.st.back());
                    ++pc;
                    break;
                case kPop:
                    if (depth < 1) return false;
                    pop(C);
                    ++pc;
                    break;
                case kExch:
                    if (depth < 2) return false;
                    std::swap(C.st[depth - 1], C.st[depth - 2]);
                    ++pc;
                    break;
                case kCopy: {
                    int n;
                    if (depth < 1 || !constArg(C, n)) return false;
                    const int sp = int(C.st.size());
                    if (n < 0 || n > sp || sp + n > 100) return false;
                    for (int i = 0; i < n; ++i) push(C, C.st[size_t(sp - n + i)]);
                    ++pc;
                    break;
                }
                case kIndex: {
                    int n;
                    if (depth < 1 || !constArg(C, n)) return false;
                    const int sp = int(C.st.size()) + 1;  // as the interpreter counts: the operand still there
                    if (n < 0 || n >= sp - 1) return false;
                    push(C, C.st[size_t(sp - 2 - n)]);
                    ++pc;
                    break;
                }
                case kRoll: {
                    int j, n;
                    if (depth < 2 || !constArg(C, j) || !constArg(C, n)) return false;
                    const int sp = int(C.st.size());
                    if (n <= 0 || n > sp) return false;
                    j = ((j % n) + n) % n;
                    std::rotate(C.st.end() - n, C.st.end() - j, C.st.end());
                    ++pc;
                    break;
                }
                case kIf: case kIfElse: {
                    if (depth < 1) return false;
                    // The condition is kept in a register settle() leaves alone until the branch reads it.
                    Val c = C.st.back();  // its reference passes to 'cond'
                    C.st.pop_back();
                    Val cond = c;
                    if (!c.k && c.r < kHomes) {
                        cond = Val{false, 0, newTemp(C)};
                        rcode.push_back({rMov, cond.r, c.r, 0, 0});
                        hold(C, cond);
                    }
                    settle(C);
                    const size_t d0 = C.st.size();
                    const uint16_t condReg = regOf(C, cond);
                    const size_t brz = rcode.size();
                    rcode.push_back({rBrz, 0, condReg, uint16_t(I.op == kIfElse), 0});
                    release(C);
                    drop(C, cond);
                    if (I.op == kIf) {
                        if (!compileRange(C, pc + 1, I.to)) return false;
                        settle(C);
                        if (C.st.size() != d0) return false;
                    } else {
                        const size_t elseAt = I.to;  // the then-part ends with a kJump to the end
                        if (elseAt <= pc + 1 || code[elseAt - 1].op != kJump) return false;
                        const size_t end = code[elseAt - 1].to;
                        Comp saved = C;
                        if (!compileRange(C, pc + 1, elseAt - 1)) return false;
                        settle(C);
                        const size_t d1 = C.st.size();
                        const size_t jmp = rcode.size();
                        rcode.push_back({rJump, 0, 0, 0, 0});
                        rcode[brz].to = uint32_t(rcode.size());
                        const int usedT = C.nextT;  // constants added since must stay below every temporary
                        C = std::move(saved);
                        C.nextT = std::max(C.nextT, usedT);
                        if (!compileRange(C, elseAt, end)) return false;
                        settle(C);
                        if (C.st.size() != d1) return false;
                        rcode[jmp].to = uint32_t(rcode.size());
                        pc = end;
                        break;
                    }
                    rcode[brz].to = uint32_t(rcode.size());
                    pc = I.to;
                    break;
                }
                case kRepeat: {
                    size_t endAt = pc + 1;
                    while (endAt < to && !(code[endAt].op == kRepeatEnd && code[endAt].to == pc + 1)) ++endAt;
                    if (endAt >= to) return false;
                    settle(C);
                    const size_t d0 = C.st.size();
                    const uint16_t keyed = I.v != 0;
                    rcode.push_back({rRepeat, uint16_t(d0), 0, keyed, I.to});
                    const size_t start = rcode.size();
                    if (!compileRange(C, pc + 1, endAt)) return false;
                    settle(C);
                    if (C.st.size() != d0) return false;
                    rcode.push_back({rRepeatEnd, uint16_t(d0), 0, keyed, uint32_t(start)});
                    pc = endAt + 1;
                    break;
                }
                case kJump: case kRepeatEnd:
                    return false;
                default: {
                    if (psUnary(I.op)) {
                        if (depth < 1) return false;
                        if (I.op == kCvr) { ++pc; break; }
                        Val a = pop(C);
                        if (a.k) push(C, Val{true, psApply1(I.op, a.c), 0});
                        else {
                            uint16_t t = newTemp(C);
                            rcode.push_back({uint8_t(I.op), t, a.r, 0, 0});
                            push(C, Val{false, 0, t});
                        }
                    } else if (psBinary(I.op)) {
                        if (depth < 2) return false;
                        const Val b = C.st.back(), a = C.st[depth - 2];
                        if (a.k && b.k) {
                            pop(C);
                            pop(C);
                            push(C, Val{true, psApply2(I.op, a.c, b.c), 0});
                        } else if ((I.op == kAdd || I.op == kMul) && (a.k || b.k) && constReg(C, a.k ? a.c : b.c) == kNoReg && C.ok) {
                            // a constant past the registers, folded into the operation (both are symmetric)
                            pop(C);
                            pop(C);
                            const Val& k = a.k ? a : b;
                            const Val& r = a.k ? b : a;
                            const uint16_t t = newTemp(C);
                            rcode.push_back({uint8_t(I.op == kAdd ? rAddK : rMulK), t, r.r, 0, poolIndex(k.c)});
                            push(C, Val{false, 0, t});
                        } else {
                            // operand registers first: a loaded constant must not take the other operand's
                            const uint16_t ra = regOf(C, a), rb = regOf(C, b);
                            pop(C);
                            pop(C);
                            const uint16_t t = newTemp(C);
                            rcode.push_back({uint8_t(I.op), t, ra, rb, 0});
                            release(C);
                            push(C, Val{false, 0, t});
                        }
                    } else {
                        return false;
                    }
                    ++pc;
                }
            }
        }
        return C.ok;
    }

    void compileRegs() {
        Comp C;
        for (int i = 0; i < nIn; ++i) C.st.push_back(Val{false, 0, uint16_t(i)});
        if (!compileRange(C, 0, code.size()) || int(C.st.size()) < nOut) {
            rcode.clear();
            consts.clear();
            pool.clear();
            return;
        }
        for (int i = 0; i < nOut; ++i) outRegs.push_back(regOf(C, C.st[C.st.size() - size_t(nOut) + size_t(i)]));
        if (!C.ok) { rcode.clear(); consts.clear(); pool.clear(); outRegs.clear(); return; }
        for (size_t i = 0; i < rcode.size(); ++i)
            if (rcode[i].op == rRepeat) rcode[i].a = rcode[i].b ? 0 : uint16_t(findCounter(i) + 1);
        prepareFast();
        // The long repeats outside branches and repeats.
        {
            std::vector<uint32_t> ends;
            for (uint32_t pc = 0; pc < rcode.size(); ++pc) {
                while (!ends.empty() && pc >= ends.back()) ends.pop_back();
                const RInstr& J = rcode[pc];
                if (J.op == rBrz) ends.push_back(J.b ? rcode[J.to - 1].to : J.to);
                if (J.op != rRepeat) continue;
                uint32_t end = pc + 1;
                while (end < rcode.size() && !(rcode[end].op == rRepeatEnd && rcode[end].to == pc + 1)) ++end;
                if (ends.empty() && !J.b && J.to >= 64 && end < rcode.size()) pools_.push_back({pc, end});
                ends.push_back(end + 1);
            }
        }
        compiled = true;
    }

    // A repeat's counter: a home the block only adds integer constants to, which nothing else in the block
    // depends on (no condition, no other home). The rest of the state then decides the path through each
    // pass, and once it cycles with period p the counter grows by the same D every p passes: whole periods
    // can be skipped, adding D for each (see skipPeriods), with the result of running them all. -1 if none.
    int findCounter(size_t at) const {
        const int d = rcode[at].d;
        size_t end = at + 1;
        while (end < rcode.size() && !(rcode[end].op == rRepeatEnd && rcode[end].to == at + 1)) {
            if (rcode[end].op == rRepeat) return -1;  // nested repeats: not analysed
            ++end;
        }
        if (end >= rcode.size() || d == 0) return -1;
        const int tb = tempBase();
        auto integralConst = [&](uint16_t r) {
            if (r < kHomes || r >= tb) return false;
            const double v = consts[size_t(r - kHomes)];
            return std::isfinite(v) && v == std::trunc(v) && std::fabs(v) < 1e9;
        };
        for (int k = 0; k < d; ++k) {
            enum : uint8_t { Free, Aff, Oth };  // no counter in it; counter + integer constants; anything else
            std::vector<uint8_t> st(kMaxRegs, Free);
            std::vector<uint32_t> wroteEnd(kMaxRegs, 0);  // end of the region of a temporary's last write
            std::vector<uint32_t> regionEnds;             // ends of the branch regions around pc
            st[size_t(k)] = Aff;
            bool ok = true;
            for (size_t pc = at + 1; pc < end && ok; ++pc) {
                while (!regionEnds.empty() && pc >= regionEnds.back()) regionEnds.pop_back();
                const RInstr& J = rcode[pc];
                const uint32_t here = regionEnds.empty() ? uint32_t(end) : regionEnds.back();
                auto readOk = [&](uint16_t r) {  // temporaries must not carry anything from the previous pass
                    if (r < kHomes || r < tb) return true;
                    return wroteEnd[r] != 0 && pc < wroteEnd[r];
                };
                auto write = [&](uint16_t r, uint8_t v) {
                    if (r >= tb) {  // a temporary only lives in its region (readOk)
                        st[r] = v;
                        wroteEnd[r] = here;
                    } else {        // a home under a branch keeps either value past it
                        st[r] = regionEnds.empty() || st[r] == v ? v : uint8_t(Oth);
                    }
                };
                switch (J.op) {
                    case rBrz: {
                        if (!readOk(J.a) || st[J.a] != Free) { ok = false; break; }
                        const uint32_t stop = J.b ? rcode[J.to - 1].to : J.to;  // the whole if or ifelse
                        regionEnds.push_back(stop);
                        break;
                    }
                    case rJump: break;
                    case rLoadK: write(J.d, Free); break;
                    case rAddK: case rMulK: {
                        if (!readOk(J.a)) { ok = false; break; }
                        const double v = pool[J.to];
                        const bool step = J.op == rAddK && std::isfinite(v) && v == std::trunc(v) && std::fabs(v) < 1e9;
                        write(J.d, st[J.a] == Free ? uint8_t(Free) : st[J.a] == Aff && step ? uint8_t(Aff) : uint8_t(Oth));
                        break;
                    }
                    case rMov:
                        if (!readOk(J.a)) { ok = false; break; }
                        write(J.d, st[J.a]);
                        break;
                    case kAdd: case kSub: {
                        if (!readOk(J.a) || !readOk(J.b)) { ok = false; break; }
                        const uint8_t a = st[J.a], b = st[J.b];
                        uint8_t v = Oth;
                        if (a == Free && b == Free) v = Free;
                        else if (a == Aff && b == Free && integralConst(J.b)) v = Aff;
                        else if (J.op == kAdd && b == Aff && a == Free && integralConst(J.a)) v = Aff;
                        write(J.d, v);
                        break;
                    }
                    default: {
                        const bool bin = psBinary(PsOp(J.op));
                        if (!readOk(J.a) || (bin && !readOk(J.b))) { ok = false; break; }
                        write(J.d, st[J.a] == Free && (!bin || st[J.b] == Free) ? Free : Oth);
                    }
                }
            }
            if (!ok || st[size_t(k)] != Aff) continue;
            for (int j = 0; j < d && ok; ++j)
                if (j != k && st[size_t(j)] != Free) ok = false;
            if (ok) return k;
        }
        return -1;
    }

    // At the end of a pass, with 'left' passes still to run after it: if the state (but the counter) is back to
    // the snapshot's, returns how many passes can be skipped and what they add to the counter. Exact: the counter
    // only adds integers, and stays below 2^53.
    static uint32_t skipPeriods(CycleSearch& c, const double* homes, int d, int k, uint32_t left, double& add) {
        if (c.off) return 0;
        if (c.snapped) {
            ++c.since;
            bool same = true;
            for (int j = 0; j < d && same; ++j)
                if (j != k && std::memcmp(&homes[j], &c.snap[j], sizeof(double)) != 0) same = false;
            if (same) {
                c.off = true;  // one skip: what is left after it is shorter than a period
                const uint32_t p = c.since, m = left / p;
                const double D = homes[k] - c.count;
                if (m == 0 || !(D == std::trunc(D)) ||
                    !(std::fabs(homes[k]) + double(m) * std::fabs(D) < 9007199254740992.0))
                    return 0;
                add = double(m) * D;
                return m * p;
            }
            if (c.since < c.power) return 0;
            c.power *= 2;  // a new snapshot, twice as far
        }
        std::copy(homes, homes + d, c.snap);
        c.count = homes[k];
        c.since = 0;
        c.snapped = true;
        return 0;
    }

private:
    static constexpr size_t kMaxCode = size_t(1) << 21;  // instructions
    std::vector<PsInstr> code;
    std::vector<double> keys;  // keyed repeats: each varying constant's values, one per pass

    static bool same(const PsInstr& a, size_t ia, const PsInstr& b, size_t ib) {
        if (a.op != b.op) return false;
        if (a.op == kPush) return std::memcmp(&a.v, &b.v, sizeof a.v) == 0;
        if (a.op == kIf || a.op == kIfElse || a.op == kJump) return a.to - ia == b.to - ib;
        return true;
    }

    static bool intConst(const PsInstr& I, int& v) {
        if (I.op != kPush || !(std::fabs(I.v) < 1e6f) || I.v != std::trunc(I.v)) return false;
        v = int(I.v);
        return true;
    }

    // Rewrites equivalent spellings of the same operations into one form, with the same result for every
    // input. Never across a jump target.
    void canonicalize() {
        const size_t n = code.size();
        std::vector<uint8_t> target(n + 1, 0);
        for (const PsInstr& I : code)
            if (I.op == kIf || I.op == kIfElse || I.op == kJump) target[std::min<size_t>(I.to, n)] = 1;
        std::vector<PsInstr> out;
        out.reserve(n);
        std::vector<uint32_t> map(n + 1, 0);
        size_t barrier = 0;
        auto tail = [&](size_t k) -> PsInstr* { return out.size() >= barrier + k ? &out[out.size() - k] : nullptr; };
        for (size_t i = 0; i <= n; ++i) {
            if (target[i]) barrier = out.size();
            map[i] = uint32_t(out.size());
            if (i == n) break;
            out.push_back(code[i]);
            for (bool again = true; again;) {
                again = false;
                PsInstr* a = tail(2);
                PsInstr* b = tail(1);
                if (!a || !b) break;
                int v1, v2;
                if (a->op == kExch) {
                    PsOp r = b->op;
                    switch (b->op) {
                        case kAdd: case kMul: case kEq: case kNe: case kAnd: case kOr: case kXor: break;
                        case kGt: r = kLt; break;
                        case kLt: r = kGt; break;
                        case kGe: r = kLe; break;
                        case kLe: r = kGe; break;
                        case kExch: out.resize(out.size() - 2); again = true; continue;
                        default: r = kPush;
                    }
                    if (r != kPush) { out.resize(out.size() - 1); out.back() = {r, 0, 0}; again = true; }
                } else if (a->op == kPush && b->op == kNeg) {
                    a->v = -a->v;
                    out.pop_back();
                    again = true;
                } else if (a->op == kPush && b->op == kSub) {
                    a->v = -a->v;
                    b->op = kAdd;
                    again = true;
                } else if (b->op == kIndex && intConst(*a, v1) && v1 == 0) {
                    out.pop_back();
                    out.back() = {kDup, 0, 0};
                    again = true;
                } else if (b->op == kCopy && intConst(*a, v1) && v1 == 1) {
                    out.pop_back();
                    out.back() = {kDup, 0, 0};
                    again = true;
                } else if (b->op == kRoll && intConst(*a, v2)) {
                    PsInstr* c = tail(3);
                    if (!c || !intConst(*c, v1) || v1 <= 0) break;
                    const int j = ((v2 % v1) + v1) % v1;
                    if (j == 0) { out.resize(out.size() - 3); again = true; }
                    else if (v1 == 2) { out.resize(out.size() - 2); out.back() = {kExch, 0, 0}; again = true; }
                    else a->v = double(j);
                }
            }
        }
        for (PsInstr& I : out)
            if (I.op == kIf || I.op == kIfElse || I.op == kJump) I.to = map[std::min<size_t>(I.to, n)];
        code.swap(out);
    }

    // Folds runs of identical blocks (an unrolled loop: the language has none) into one block run up to n
    // times, which stops early once the block leaves the stack unchanged. A block qualifies when its jumps
    // stay inside it; periods up to kMaxPeriod instructions, at least kMinRepeats copies. Long runs of blocks
    // that differ only in constants that arithmetic takes (keys) fold too: each pass pushes its own.
    void foldRuns() {
        constexpr size_t kMaxPeriod = 256, kMinRepeats = 4, kMinKeyed = 16, kMaxKeys = 8;
        const size_t n = code.size();
        struct Run { size_t from, period, count; bool keyed; };
        std::vector<Run> runs;
        auto shapeSame = [&](size_t a, size_t b) {
            return (code[a].op == kPush && code[b].op == kPush) || same(code[a], a, code[b], b);
        };
        // A push whose value may vary between passes: one an arithmetic operator takes at once.
        auto keyable = [&](size_t k) {
            return code[k].op == kPush && k + 1 < n && (psBinary(code[k + 1].op) || psUnary(code[k + 1].op));
        };
        for (size_t i = 0; i + kMinRepeats <= n;) {
            size_t bestP = 0, bestR = 0;
            bool bestKeyed = false;
            for (size_t P = 1; P <= kMaxPeriod && i + P * kMinRepeats <= n; ++P) {
                size_t len = 0;  // instructions from i equal to the one P after them
                while (i + P + len < n && same(code[i + len], i + len, code[i + P + len], i + P + len)) ++len;
                size_t R = 1 + len / P;
                bool keyed = false;
                if (R < kMinRepeats) {
                    size_t slen = len;  // the same, constants aside
                    while (i + P + slen < n && shapeSame(i + slen, i + P + slen)) ++slen;
                    const size_t SR = 1 + slen / P;
                    if (SR < kMinKeyed) continue;
                    size_t nk = 0;  // the block's constants that vary, all taken by arithmetic
                    bool ok = true;
                    for (size_t k = 0; k < P && ok; ++k) {
                        if (code[i + k].op != kPush) continue;
                        bool varies = false;
                        for (size_t r = 1; r < SR && !varies; ++r) varies = !same(code[i + k], i + k, code[i + r * P + k], i + r * P + k);
                        if (!varies) continue;
                        ok = ++nk <= kMaxKeys;
                        for (size_t r = 0; r < SR && ok; ++r) ok = keyable(i + r * P + k);
                    }
                    if (!ok || nk == 0) continue;
                    R = SR;
                    keyed = true;
                }
                if (P * R <= bestP * bestR) continue;
                bool inside = true;
                for (size_t k = i; k < i + P && inside; ++k)
                    if (code[k].op == kIf || code[k].op == kIfElse || code[k].op == kJump || code[k].op == kRepeat ||
                        code[k].op == kRepeatEnd)
                        inside = keyed ? false : code[k].to > k && code[k].to <= i + P;
                if (inside) { bestP = P; bestR = R; bestKeyed = keyed; }
            }
            if (bestP) {
                runs.push_back({i, bestP, bestR, bestKeyed});
                i += bestP * bestR;
            } else {
                ++i;
            }
        }
        if (runs.empty()) return;
        // Each run becomes kRepeat, one copy of the block and kRepeatEnd. map: old index -> new index, or -1
        // for the folded copies; a run's end maps to the instruction after its kRepeatEnd.
        std::vector<PsInstr> out;
        std::vector<int64_t> map(n + 1, -1);
        std::vector<uint8_t> blockCode(n, 0);  // instructions of a kept block (their jumps are already remapped)
        size_t r = 0;
        for (size_t i = 0; i < n;) {
            if (r < runs.size() && runs[r].from == i) {
                const Run& R = runs[r++];
                map[i] = int64_t(out.size());  // a jump to the run's start enters at kRepeat
                out.push_back({kRepeat, R.keyed ? 1.f : 0.f, uint32_t(R.count)});
                const size_t start = out.size();
                for (size_t k = 0; k < R.period; ++k) {
                    PsInstr I = code[i + k];
                    if (R.keyed && I.op == kPush) {
                        bool varies = false;
                        for (size_t c = 1; c < R.count && !varies; ++c) varies = !same(I, i + k, code[i + c * R.period + k], i + c * R.period + k);
                        if (varies) {
                            I = {kPushKey, 0, uint32_t(keys.size())};
                            for (size_t c = 0; c < R.count; ++c) keys.push_back(code[i + c * R.period + k].v);
                        }
                    }
                    if (I.op == kIf || I.op == kIfElse || I.op == kJump) I.to = uint32_t(start + (I.to - i));
                    blockCode[i + k] = 1;
                    out.push_back(I);
                }
                out.push_back({kRepeatEnd, 0, uint32_t(start)});
                i += R.period * R.count;
                continue;
            }
            map[i] = int64_t(out.size());
            out.push_back(code[i]);
            ++i;
        }
        map[n] = int64_t(out.size());
        for (size_t i = 0; i < n; ++i) {
            if (map[i] < 0 || blockCode[i]) continue;
            PsInstr& I = out[size_t(map[i])];
            if (I.op != kIf && I.op != kIfElse && I.op != kJump) continue;
            if (map[I.to] < 0) return;  // a jump into a folded copy: keep the code as it was
            I.to = uint32_t(map[I.to]);
        }
        code.swap(out);
    }

    // Compiles tokens up to the matching '}'. Nested procedures are only allowed before if/ifelse.
    bool block(const std::vector<uint8_t>& s, size_t& p, int depth) {
        if (depth > 32) return false;
        struct Proc { size_t begin, end; };  // compiled range of a pending {...}
        std::vector<std::vector<PsInstr>> procs;
        // A procedure is compiled on its own, its jumps counted from its first instruction: moved by where it lands.
        auto append = [&](const std::vector<PsInstr>& b) {
            const uint32_t at = uint32_t(code.size());
            for (PsInstr I : b) {
                if (I.op == kIf || I.op == kIfElse || I.op == kJump || I.op == kRepeatEnd) I.to += at;
                code.push_back(I);
            }
        };
        auto flushProcs = [&] {
            for (auto& pr : procs) append(pr);  // stray procedures: inline
            procs.clear();
        };
        while (p < s.size()) {
            uint8_t ch = s[p];
            if (isWs(ch)) { ++p; continue; }
            if (ch == '%') { while (p < s.size() && s[p] != '\n' && s[p] != '\r') ++p; continue; }
            if (ch == '}') { ++p; flushProcs(); return true; }
            if (ch == '{') {
                ++p;
                std::vector<PsInstr> saved;
                saved.swap(code);
                if (!block(s, p, depth + 1)) return false;
                procs.push_back(std::move(code));
                code.swap(saved);
                continue;
            }
            size_t b = p;
            while (p < s.size() && !isWs(s[p]) && s[p] != '{' && s[p] != '}' && s[p] != '%') ++p;
            std::string_view tok(reinterpret_cast<const char*>(s.data() + b), p - b);
            if (tok.empty()) { ++p; continue; }
            if ((tok[0] >= '0' && tok[0] <= '9') || tok[0] == '-' || tok[0] == '+' || tok[0] == '.') {
                code.push_back({kPush, strtod(std::string(tok).c_str(), nullptr), 0});
                continue;
            }
            if (tok == "if" && !procs.empty()) {
                auto body = std::move(procs.back());
                procs.pop_back();
                flushProcs();
                size_t at = code.size();
                code.push_back({kIf, 0, 0});
                append(body);
                code[at].to = uint32_t(code.size());
                continue;
            }
            if (tok == "ifelse" && procs.size() >= 2) {
                auto f = std::move(procs.back()); procs.pop_back();
                auto t = std::move(procs.back()); procs.pop_back();
                flushProcs();
                size_t at = code.size();
                code.push_back({kIfElse, 0, 0});
                append(t);
                size_t j = code.size();
                code.push_back({kJump, 0, 0});
                code[at].to = uint32_t(code.size());
                append(f);
                code[j].to = uint32_t(code.size());
                continue;
            }
            static const struct { const char* n; PsOp op; } ops[] = {
                {"abs", kAbs}, {"add", kAdd}, {"atan", kAtan}, {"ceiling", kCeiling}, {"cos", kCos}, {"cvi", kCvi},
                {"cvr", kCvr}, {"div", kDiv}, {"exp", kExp}, {"floor", kFloor}, {"idiv", kIdiv}, {"ln", kLn},
                {"log", kLog}, {"mod", kMod}, {"mul", kMul}, {"neg", kNeg}, {"round", kRound}, {"sin", kSin},
                {"sqrt", kSqrt}, {"sub", kSub}, {"truncate", kTruncate}, {"and", kAnd}, {"bitshift", kBitshift},
                {"eq", kEq}, {"false", kFalse}, {"ge", kGe}, {"gt", kGt}, {"le", kLe}, {"lt", kLt}, {"ne", kNe},
                {"not", kNot}, {"or", kOr}, {"true", kTrue}, {"xor", kXor}, {"copy", kCopy}, {"dup", kDup},
                {"exch", kExch}, {"index", kIndex}, {"pop", kPop}, {"roll", kRoll}};
            bool found = false;
            for (auto& o : ops)
                if (tok == o.n) { flushProcs(); code.push_back({o.op, 0, 0}); found = true; break; }
            if (!found) return false;
        }
        return false;  // unterminated
    }
};

}  // namespace

void PdfFunction::clipIn(const float* in, float* x) const {
    for (int i = 0; i < nIn && i < kMaxIn; ++i) {
        float v = std::isfinite(in[i]) ? in[i] : 0.f;
        if (size_t(2 * i + 1) < domain.size()) v = std::clamp(v, domain[size_t(2 * i)], std::max(domain[size_t(2 * i)], domain[size_t(2 * i + 1)]));
        x[i] = v;
    }
}

void PdfFunction::clipIn(const double* in, double* x) const {
    for (int i = 0; i < nIn && i < kMaxIn; ++i) {
        double v = std::isfinite(in[i]) ? in[i] : 0.0;
        if (size_t(2 * i + 1) < domainD.size())
            v = std::clamp(v, domainD[size_t(2 * i)], std::max(domainD[size_t(2 * i)], domainD[size_t(2 * i + 1)]));
        x[i] = v;
    }
}

void PdfFunction::evalD(const double* in, float* out) const {
    float x[kMaxIn];
    for (int i = 0; i < nIn && i < kMaxIn; ++i) x[i] = float(in[i]);
    eval(x, out);
}

void PdfFunction::evalBatchD(const double* in, float* out, int n) const {
    constexpr int kChunk = 256;
    std::vector<float> x(size_t(kChunk) * size_t(nIn));
    for (int i = 0; i < n; i += kChunk) {
        const int m = std::min(kChunk, n - i);
        for (size_t k = 0; k < size_t(m) * size_t(nIn); ++k) x[k] = float(in[size_t(i) * size_t(nIn) + k]);
        evalBatch(x.data(), out + size_t(i) * size_t(nOut), m);
    }
}

bool PdfFunction::evalAccelD(const double* in, float* out, int n) const {
    std::vector<float> x(size_t(n) * size_t(nIn));
    for (size_t k = 0; k < x.size(); ++k) x[k] = float(in[k]);
    return evalAccel(x.data(), out, n);
}

void PdfFunction::clipOut(float* out) const {
    for (int i = 0; i < nOut; ++i) {
        if (!std::isfinite(out[i])) out[i] = 0;
        if (size_t(2 * i + 1) < range.size()) out[i] = std::clamp(out[i], range[size_t(2 * i)], std::max(range[size_t(2 * i)], range[size_t(2 * i + 1)]));
    }
}

bool PdfFunction::parseCommon(Document& doc, const Dict* d) {
    domain = nums(doc, d->get("Domain"));
    domainD = numsD(doc, d->get("Domain"));
    range = nums(doc, d->get("Range"));
    if (domain.size() < 2) domain = {0, 1}, domainD = {0, 1};
    nIn = int(domain.size() / 2);
    return nIn >= 1 && nIn <= kMaxIn && range.size() <= 2 * size_t(kMaxOut);
}

namespace {
class ArrayOf : public PdfFunction {
public:
    std::vector<std::unique_ptr<PdfFunction>> fns;
    void eval(const float* in, float* out) const override {
        for (size_t i = 0; i < fns.size(); ++i) fns[i]->eval(in, out + i);
    }
    void evalD(const double* in, float* out) const override {
        for (size_t i = 0; i < fns.size(); ++i) fns[i]->evalD(in, out + i);
    }
    void evalBatchD(const double* in, float* out, int n) const override {
        for (int i = 0; i < n; ++i) evalD(in + size_t(i) * size_t(nIn), out + size_t(i) * size_t(nOut));
    }
};
}  // namespace

std::unique_ptr<PdfFunction> PdfFunction::parse(Document& doc, const Obj& o0, int depth) {
    if (depth > 16) return nullptr;
    Obj o = doc.resolve(o0);
    if (o.t == ObjType::Arr) {
        auto a = std::make_unique<ArrayOf>();
        if (o.a->v.empty() || o.a->v.size() > size_t(kMaxOut)) return nullptr;
        for (const Obj& e : o.a->v) {
            auto f = parse(doc, e, depth + 1);
            if (!f || f->nOut != 1) return nullptr;
            a->nIn = std::max(a->fns.empty() ? 0 : a->nIn, f->nIn);  // every one reads its own from the same inputs
            a->fns.push_back(std::move(f));
        }
        a->nOut = int(a->fns.size());
        return a;
    }
    const Dict* d = o.t == ObjType::Strm ? o.s->dict : o.t == ObjType::Dct ? o.d : nullptr;
    if (!d) return nullptr;
    const Obj* ft = d->get("FunctionType");
    int type = ft ? toInt(doc.resolve(*ft).num(-1)) : -1;
    switch (type) {
        case 0: { auto f = std::make_unique<Sampled>(); if (f->init(doc, o)) return f; break; }
        case 2: { auto f = std::make_unique<Exponential>(); if (f->init(doc, d)) return f; break; }
        case 3: { auto f = std::make_unique<Stitching>(); if (f->init(doc, d, depth)) return f; break; }
        case 4: { auto f = std::make_unique<PostScript>(); if (f->init(doc, o)) return f; break; }
        default: break;
    }
    return nullptr;
}

}  // namespace leyenda
