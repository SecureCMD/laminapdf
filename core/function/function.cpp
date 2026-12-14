// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "function/function.h"

#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string_view>

#include "syntax/lexer.h"

namespace lamina {

namespace {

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
        float x[16];
        clipIn(in, x);
        // multilinear interpolation over the 2^nIn corners (nIn <= 4 in practice; corners capped at 16)
        int idx0[16];
        float frac[16];
        for (int i = 0; i < nIn; ++i) {
            float d0 = domain[size_t(2 * i)], d1 = domain[size_t(2 * i + 1)];
            float e = encode[size_t(2 * i)] + (d1 != d0 ? (x[i] - d0) * (encode[size_t(2 * i + 1)] - encode[size_t(2 * i)]) / (d1 - d0) : 0.f);
            float sz = size[size_t(i)];
            e = std::clamp(e, 0.f, sz - 1);
            int k = std::min(int(e), int(sz) - 1);
            idx0[i] = k;
            frac[i] = (k + 1 < int(sz)) ? e - float(k) : 0.f;
        }
        int corners = nIn <= 4 ? 1 << nIn : 1;
        for (int o = 0; o < nOut; ++o) out[o] = 0;
        for (int cmask = 0; cmask < corners; ++cmask) {
            float w = 1;
            size_t off = 0, stride = 1;
            for (int i = 0; i < nIn; ++i) {
                int k = idx0[i];
                if (corners > 1) {
                    if (cmask >> i & 1) { k += frac[i] > 0 ? 1 : 0; w *= frac[i]; }
                    else w *= 1 - frac[i];
                }
                off += size_t(k) * stride;
                stride *= size_t(size[size_t(i)]);
            }
            if (w == 0) continue;
            for (int o = 0; o < nOut; ++o) out[o] += w * samples[off * size_t(nOut) + size_t(o)];
        }
        for (int o = 0; o < nOut; ++o)
            out[o] = decode[size_t(2 * o)] + out[o] * (decode[size_t(2 * o + 1)] - decode[size_t(2 * o)]);
        clipOut(out);
    }

private:
    std::vector<float> size, encode, decode, samples;
    int bps = 8;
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
        nOut = int(std::min(c0.size(), c1.size()));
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
        if (fa.t != ObjType::Arr || fa.a->v.empty() || fa.a->v.size() > 1024) return false;
        for (const Obj& e : fa.a->v) {
            auto f = PdfFunction::parse(doc, doc.resolve(e), depth + 1);
            if (!f || f->nIn != 1) return false;
            fns.push_back(std::move(f));
        }
        nOut = fns[0]->nOut;
        for (auto& f : fns)
            if (f->nOut != nOut) return false;
        bounds = nums(doc, d->get("Bounds"));
        encode = nums(doc, d->get("Encode"));
        if (bounds.size() + 1 != fns.size() || encode.size() < 2 * fns.size()) return false;
        return true;
    }
    void eval(const float* in, float* out) const override {
        float x;
        clipIn(in, &x);
        size_t k = 0;
        while (k < bounds.size() && x >= bounds[k]) ++k;
        float lo = k == 0 ? domain[0] : bounds[k - 1], hi = k == bounds.size() ? domain[1] : bounds[k];
        float e0 = encode[2 * k], e1 = encode[2 * k + 1];
        float t = hi > lo ? e0 + (x - lo) * (e1 - e0) / (hi - lo) : e0;
        fns[k]->eval(&t, out);
        clipOut(out);
    }

private:
    std::vector<std::unique_ptr<PdfFunction>> fns;
    std::vector<float> bounds, encode;
};

// ---- type 4: PostScript calculator ----------------------------------------------------------
enum PsOp : uint8_t {
    kPush, kIf, kIfElse, kJump,  // control: kIf/kIfElse jump when false, kJump unconditional
    kAbs, kAdd, kAtan, kCeiling, kCos, kCvi, kCvr, kDiv, kExp, kFloor, kIdiv, kLn, kLog, kMod, kMul, kNeg,
    kRound, kSin, kSqrt, kSub, kTruncate, kAnd, kBitshift, kEq, kFalse, kGe, kGt, kLe, kLt, kNe, kNot, kOr,
    kTrue, kXor, kCopy, kDup, kExch, kIndex, kPop, kRoll
};

struct PsInstr {
    PsOp op;
    float v;      // kPush value
    uint32_t to;  // jump target
};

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
        return block(src, p, 0) && code.size() < 100000;
    }
    void eval(const float* in, float* out) const override {
        float st[100];
        int sp = 0;
        float x[16];
        clipIn(in, x);
        for (int i = 0; i < nIn && sp < 100; ++i) st[sp++] = x[i];
        size_t pc = 0, steps = 0;
        auto need = [&](int n) { return sp >= n; };
        while (pc < code.size() && ++steps < 200000) {
            const PsInstr& I = code[pc++];
            switch (I.op) {
                case kPush: if (sp < 100) st[sp++] = I.v; break;
                case kJump: pc = I.to; break;
                case kIf: case kIfElse:
                    if (!need(1)) goto done;
                    if (st[--sp] == 0) pc = I.to;
                    break;
                case kAbs: if (need(1)) st[sp - 1] = std::fabs(st[sp - 1]); break;
                case kNeg: if (need(1)) st[sp - 1] = -st[sp - 1]; break;
                case kCeiling: if (need(1)) st[sp - 1] = std::ceil(st[sp - 1]); break;
                case kFloor: if (need(1)) st[sp - 1] = std::floor(st[sp - 1]); break;
                case kRound: if (need(1)) st[sp - 1] = std::floor(st[sp - 1] + 0.5f); break;
                case kTruncate: case kCvi: if (need(1)) st[sp - 1] = std::trunc(st[sp - 1]); break;
                case kCvr: break;
                case kSqrt: if (need(1)) st[sp - 1] = std::sqrt(std::max(0.f, st[sp - 1])); break;
                case kSin: if (need(1)) st[sp - 1] = std::sin(st[sp - 1] * 0.017453292f); break;
                case kCos: if (need(1)) st[sp - 1] = std::cos(st[sp - 1] * 0.017453292f); break;
                case kLn: if (need(1)) st[sp - 1] = st[sp - 1] > 0 ? std::log(st[sp - 1]) : 0; break;
                case kLog: if (need(1)) st[sp - 1] = st[sp - 1] > 0 ? std::log10(st[sp - 1]) : 0; break;
                case kNot:
                    if (need(1)) st[sp - 1] = (st[sp - 1] == 0 || st[sp - 1] == 1) ? float(st[sp - 1] == 0) : float(~int32_t(st[sp - 1]));
                    break;
                case kTrue: if (sp < 100) st[sp++] = 1; break;
                case kFalse: if (sp < 100) st[sp++] = 0; break;
                case kDup: if (need(1) && sp < 100) { st[sp] = st[sp - 1]; ++sp; } break;
                case kPop: if (need(1)) --sp; break;
                case kExch: if (need(2)) std::swap(st[sp - 1], st[sp - 2]); break;
                case kCopy: {
                    if (!need(1)) goto done;
                    int n = int(st[--sp]);
                    if (n < 0 || n > sp || sp + n > 100) goto done;
                    for (int i = 0; i < n; ++i) st[sp + i] = st[sp - n + i];
                    sp += n;
                    break;
                }
                case kIndex: {
                    if (!need(1)) goto done;
                    int n = int(st[sp - 1]);
                    if (n < 0 || n >= sp - 1) goto done;
                    st[sp - 1] = st[sp - 2 - n];
                    break;
                }
                case kRoll: {
                    if (!need(2)) goto done;
                    int j = int(st[--sp]), n = int(st[--sp]);
                    if (n <= 0 || n > sp) break;
                    j = ((j % n) + n) % n;
                    std::rotate(st + sp - n, st + sp - j, st + sp);
                    break;
                }
                default: {  // binary operators
                    if (!need(2)) goto done;
                    float b = st[--sp], a = st[sp - 1], r = 0;
                    int32_t ia = int32_t(a), ib = int32_t(b);
                    switch (I.op) {
                        case kAdd: r = a + b; break;
                        case kSub: r = a - b; break;
                        case kMul: r = a * b; break;
                        case kDiv: r = b != 0 ? a / b : 0; break;
                        case kIdiv: r = ib != 0 ? float(ia / ib) : 0; break;
                        case kMod: r = ib != 0 ? float(ia % ib) : 0; break;
                        case kExp: r = std::pow(a, b); if (!std::isfinite(r)) r = 0; break;
                        case kAtan: {
                            r = std::atan2(a, b) * 57.29578f;
                            if (r < 0) r += 360;
                            break;
                        }
                        case kAnd: r = float(ia & ib); break;
                        case kOr: r = float(ia | ib); break;
                        case kXor: r = float(ia ^ ib); break;
                        case kBitshift: r = float(ib >= 0 ? (ib < 32 ? ia << ib : 0) : (ib > -32 ? ia >> -ib : 0)); break;
                        case kEq: r = a == b; break;
                        case kNe: r = a != b; break;
                        case kGe: r = a >= b; break;
                        case kGt: r = a > b; break;
                        case kLe: r = a <= b; break;
                        case kLt: r = a < b; break;
                        default: break;
                    }
                    st[sp - 1] = r;
                }
            }
        }
    done:
        for (int i = 0; i < nOut; ++i) {
            int k = sp - nOut + i;
            out[i] = k >= 0 ? st[k] : 0;
        }
        clipOut(out);
    }

private:
    std::vector<PsInstr> code;

    // Compiles tokens up to the matching '}'. Nested procedures are only allowed before if/ifelse.
    bool block(const std::vector<uint8_t>& s, size_t& p, int depth) {
        if (depth > 32) return false;
        struct Proc { size_t begin, end; };  // compiled range of a pending {...}
        std::vector<std::vector<PsInstr>> procs;
        auto flushProcs = [&] {
            for (auto& pr : procs) code.insert(code.end(), pr.begin(), pr.end());  // stray procedures: inline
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
                code.push_back({kPush, strtof(std::string(tok).c_str(), nullptr), 0});
                continue;
            }
            if (tok == "if" && !procs.empty()) {
                auto body = std::move(procs.back());
                procs.pop_back();
                flushProcs();
                size_t at = code.size();
                code.push_back({kIf, 0, 0});
                code.insert(code.end(), body.begin(), body.end());
                code[at].to = uint32_t(code.size());
                continue;
            }
            if (tok == "ifelse" && procs.size() >= 2) {
                auto f = std::move(procs.back()); procs.pop_back();
                auto t = std::move(procs.back()); procs.pop_back();
                flushProcs();
                size_t at = code.size();
                code.push_back({kIfElse, 0, 0});
                code.insert(code.end(), t.begin(), t.end());
                size_t j = code.size();
                code.push_back({kJump, 0, 0});
                code[at].to = uint32_t(code.size());
                code.insert(code.end(), f.begin(), f.end());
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
    for (int i = 0; i < nIn && i < 16; ++i) {
        float v = std::isfinite(in[i]) ? in[i] : 0.f;
        if (size_t(2 * i + 1) < domain.size()) v = std::clamp(v, domain[size_t(2 * i)], std::max(domain[size_t(2 * i)], domain[size_t(2 * i + 1)]));
        x[i] = v;
    }
}

void PdfFunction::clipOut(float* out) const {
    for (int i = 0; i < nOut; ++i) {
        if (!std::isfinite(out[i])) out[i] = 0;
        if (size_t(2 * i + 1) < range.size()) out[i] = std::clamp(out[i], range[size_t(2 * i)], std::max(range[size_t(2 * i)], range[size_t(2 * i + 1)]));
    }
}

bool PdfFunction::parseCommon(Document& doc, const Dict* d) {
    domain = nums(doc, d->get("Domain"));
    range = nums(doc, d->get("Range"));
    if (domain.size() < 2) domain = {0, 1};
    nIn = int(domain.size() / 2);
    return nIn >= 1 && nIn <= 16 && range.size() <= 64;
}

namespace {
class ArrayOf : public PdfFunction {
public:
    std::vector<std::unique_ptr<PdfFunction>> fns;
    void eval(const float* in, float* out) const override {
        for (size_t i = 0; i < fns.size(); ++i) fns[i]->eval(in, out + i);
    }
};
}  // namespace

std::unique_ptr<PdfFunction> PdfFunction::parse(Document& doc, const Obj& o0, int depth) {
    if (depth > 16) return nullptr;
    Obj o = doc.resolve(o0);
    if (o.t == ObjType::Arr) {
        auto a = std::make_unique<ArrayOf>();
        if (o.a->v.empty() || o.a->v.size() > 32) return nullptr;
        for (const Obj& e : o.a->v) {
            auto f = parse(doc, e, depth + 1);
            if (!f || f->nOut != 1) return nullptr;
            a->nIn = f->nIn;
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

}  // namespace lamina
