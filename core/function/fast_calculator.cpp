// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path for calculator functions made of long runs of one step (see fast_calculator.h).
//
// The program is read as the general evaluator reads it, and rewritten into one form where two spellings give
// the same number for every operand. A run is a sequence of copies of a block that agree instruction by
// instruction, except where one copy has an operator and another the other one of a pair that agrees on all
// operands but a few (a comparison and the negation of its opposite differ only for NaN; b - a and -(a - b)
// only in the sign of a zero). The stack depth must be known at every instruction, so the program becomes
// straight code over registers: branches compute both sides on every point and select per point. Each run
// becomes a loop over its block, its passes taking each copy's operators from a table.
//
// A point leaves a run's loop early when a pass leaves its state as it was (to the bit when the run has pairs,
// and only if no operand of a pair was one where the two operators differ: then every later pass leaves it so
// too), or skips whole periods once its state, but a counter, comes back to an earlier one (the counter only
// adds integers, which nothing else reads). Both give the state that running every pass gives.
//
// A program without branches may instead be a chain of integer rounds (x, y) -> (y, (x + y * f + k) mod m) and
// the like (see Round): it runs in int32 when bounds carried from the domain prove every value fits.
#include "function/fast_calculator.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#include "cpu/per_thread.h"
#include "fastpath/fast_paths.h"
#include "function/intloop.h"
#include "syntax/lexer.h"

namespace leyenda {
namespace {

enum Op : uint8_t {
    oPush, oIf, oIfElse, oJump,
    oAbs, oAdd, oAtan, oCeiling, oCos, oCvi, oCvr, oDiv, oExp, oFloor, oIdiv, oLn, oLog, oMod, oMul, oNeg,
    oRound, oSin, oSqrt, oSub, oTruncate, oAnd, oBitshift, oEq, oFalse, oGe, oGt, oLe, oLt, oNe, oNot, oOr,
    oTrue, oXor, oCopy, oDup, oExch, oIndex, oPop, oRoll,
    oNotLt, oNotGe, oNotGt, oNotLe,  // a comparison followed by not
    oNSubR                           // -(b - a): exch, then sub followed by neg
};

struct Ins {
    Op op;
    double v;     // oPush: the value as written
    uint32_t to;  // jump target
};

// The pairs of operators that agree on every operand but NaN (comparisons) or operands whose difference is
// zero or NaN (subtraction, where only the sign of a zero result can differ).
constexpr int kPairs = 5;
constexpr Op kFirst[kPairs] = {oLt, oGe, oGt, oLe, oSub};
constexpr Op kSecond[kPairs] = {oNotGe, oNotLt, oNotLe, oNotGt, oNSubR};
int pairOf(Op a, Op b) {
    for (int p = 0; p < kPairs; ++p)
        if ((a == kFirst[p] && b == kSecond[p]) || (a == kSecond[p] && b == kFirst[p])) return p;
    return -1;
}

// int32 view of a real, as the general evaluator takes it.
int32_t psInt(double v) {
    if (!(v == v)) return 0;
    return int32_t(std::clamp(std::trunc(v), -2147483648.0, 2147483647.0));
}

bool unary(Op op) {
    switch (op) {
        case oAbs: case oNeg: case oCeiling: case oFloor: case oRound: case oTruncate: case oCvi: case oCvr:
        case oSqrt: case oSin: case oCos: case oLn: case oLog: case oNot: return true;
        default: return false;
    }
}

bool binary(Op op) {
    switch (op) {
        case oAdd: case oSub: case oMul: case oDiv: case oIdiv: case oMod: case oExp: case oAtan: case oAnd:
        case oOr: case oXor: case oBitshift: case oEq: case oNe: case oGe: case oGt: case oLe: case oLt:
        case oNotLt: case oNotGe: case oNotGt: case oNotLe: case oNSubR: return true;
        default: return false;
    }
}

// The operators, computed as the general evaluator computes them.
double apply1(Op op, double a) {
    switch (op) {
        case oAbs: return std::fabs(a);
        case oNeg: return -a;
        case oCeiling: return std::ceil(a);
        case oFloor: return std::floor(a);
        case oRound: return std::floor(a + 0.5);
        case oTruncate: case oCvi: return std::trunc(a);
        case oSqrt: return std::sqrt(std::max(0.0, a));
        case oSin: return std::sin(a * 0.017453292519943295);
        case oCos: return std::cos(a * 0.017453292519943295);
        case oLn: return a > 0 ? std::log(a) : 0;
        case oLog: return a > 0 ? std::log10(a) : 0;
        case oNot: return (a == 0 || a == 1) ? double(a == 0) : double(~psInt(a));
        default: return a;  // cvr
    }
}

double apply2(Op op, double a, double b) {
    switch (op) {
        case oAdd: return a + b;
        case oSub: return a - b;
        case oMul: return a * b;
        case oDiv: return b != 0 ? a / b : 0;
        case oEq: return a == b;
        case oNe: return a != b;
        case oGe: return a >= b;
        case oGt: return a > b;
        case oLe: return a <= b;
        case oLt: return a < b;
        case oNotLt: return !(a < b);
        case oNotGe: return !(a >= b);
        case oNotGt: return !(a > b);
        case oNotLe: return !(a <= b);
        case oNSubR: return -(b - a);
        case oExp: { double r = std::pow(a, b); return std::isfinite(r) ? r : 0; }
        case oAtan: { double r = std::atan2(a, b) * 57.29577951308232; return r < 0 ? r + 360 : r; }
        default: break;
    }
    const int64_t ia = psInt(a), ib = psInt(b);
    switch (op) {
        case oIdiv: return ib != 0 ? double(ia / ib) : 0;
        case oMod: return ib != 0 ? double(ia % ib) : 0;
        case oAnd: return double(ia & ib);
        case oOr: return double(ia | ib);
        case oXor: return double(ia ^ ib);
        case oBitshift:
            return double(int32_t(ib >= 0 ? (ib < 32 ? uint32_t(ia) << ib : 0u) : (ib > -32 ? uint32_t(int32_t(ia) >> -ib) : 0u)));
        default: return 0;
    }
}

// ---- reading --------------------------------------------------------------------------------------------------

constexpr size_t kMaxCode = size_t(1) << 21;

// Tokens up to the matching '}', as the general evaluator reads them: procedures only before if and ifelse,
// others inlined.
bool block(const std::vector<uint8_t>& s, size_t& p, int depth, std::vector<Ins>& code) {
    if (depth > 32) return false;
    std::vector<std::vector<Ins>> procs;
    auto append = [&](const std::vector<Ins>& b) {
        const uint32_t at = uint32_t(code.size());
        for (Ins I : b) {
            if (I.op == oIf || I.op == oIfElse || I.op == oJump) I.to += at;
            code.push_back(I);
        }
    };
    auto flushProcs = [&] {
        for (auto& pr : procs) append(pr);
        procs.clear();
    };
    while (p < s.size()) {
        const uint8_t ch = s[p];
        if (isWs(ch)) { ++p; continue; }
        if (ch == '%') { while (p < s.size() && s[p] != '\n' && s[p] != '\r') ++p; continue; }
        if (ch == '}') { ++p; flushProcs(); return true; }
        if (ch == '{') {
            ++p;
            std::vector<Ins> inner;
            if (!block(s, p, depth + 1, inner)) return false;
            procs.push_back(std::move(inner));
            continue;
        }
        const size_t b = p;
        while (p < s.size() && !isWs(s[p]) && s[p] != '{' && s[p] != '}' && s[p] != '%') ++p;
        std::string_view tok(reinterpret_cast<const char*>(s.data() + b), p - b);
        if (tok.empty()) { ++p; continue; }
        if ((tok[0] >= '0' && tok[0] <= '9') || tok[0] == '-' || tok[0] == '+' || tok[0] == '.') {
            code.push_back({oPush, strtod(std::string(tok).c_str(), nullptr), 0});
            continue;
        }
        if (tok == "if" && !procs.empty()) {
            auto body = std::move(procs.back());
            procs.pop_back();
            flushProcs();
            const size_t at = code.size();
            code.push_back({oIf, 0, 0});
            append(body);
            code[at].to = uint32_t(code.size());
            continue;
        }
        if (tok == "ifelse" && procs.size() >= 2) {
            auto f = std::move(procs.back()); procs.pop_back();
            auto t = std::move(procs.back()); procs.pop_back();
            flushProcs();
            const size_t at = code.size();
            code.push_back({oIfElse, 0, 0});
            append(t);
            const size_t j = code.size();
            code.push_back({oJump, 0, 0});
            code[at].to = uint32_t(code.size());
            append(f);
            code[j].to = uint32_t(code.size());
            continue;
        }
        static const struct { const char* n; Op op; } ops[] = {
            {"abs", oAbs}, {"add", oAdd}, {"atan", oAtan}, {"ceiling", oCeiling}, {"cos", oCos}, {"cvi", oCvi},
            {"cvr", oCvr}, {"div", oDiv}, {"exp", oExp}, {"floor", oFloor}, {"idiv", oIdiv}, {"ln", oLn},
            {"log", oLog}, {"mod", oMod}, {"mul", oMul}, {"neg", oNeg}, {"round", oRound}, {"sin", oSin},
            {"sqrt", oSqrt}, {"sub", oSub}, {"truncate", oTruncate}, {"and", oAnd}, {"bitshift", oBitshift},
            {"eq", oEq}, {"false", oFalse}, {"ge", oGe}, {"gt", oGt}, {"le", oLe}, {"lt", oLt}, {"ne", oNe},
            {"not", oNot}, {"or", oOr}, {"true", oTrue}, {"xor", oXor}, {"copy", oCopy}, {"dup", oDup},
            {"exch", oExch}, {"index", oIndex}, {"pop", oPop}, {"roll", oRoll}};
        bool found = false;
        for (auto& o : ops)
            if (tok == o.n) { flushProcs(); code.push_back({o.op, 0, 0}); found = true; break; }
        if (!found) return false;
    }
    return false;  // unterminated
}

bool intConst(const Ins& I, int& v) {
    if (I.op != oPush || !(std::fabs(I.v) < 1e6) || I.v != std::trunc(I.v)) return false;
    v = int(I.v);
    return true;
}

// Rewrites spellings of the same operations into one form with the same result for every operand (the stack
// depth is known everywhere, see compile). Never across a jump target.
void canonicalize(std::vector<Ins>& code) {
    const size_t n = code.size();
    std::vector<uint8_t> target(n + 1, 0);
    for (const Ins& I : code)
        if (I.op == oIf || I.op == oIfElse || I.op == oJump) target[std::min<size_t>(I.to, n)] = 1;
    std::vector<Ins> out;
    out.reserve(n);
    std::vector<uint32_t> map(n + 1, 0);
    size_t barrier = 0;
    auto tail = [&](size_t k) -> Ins* { return out.size() >= barrier + k ? &out[out.size() - k] : nullptr; };
    for (size_t i = 0; i <= n; ++i) {
        if (target[i]) barrier = out.size();
        map[i] = uint32_t(out.size());
        if (i == n) break;
        out.push_back(code[i]);
        for (bool again = true; again;) {
            again = false;
            Ins* a = tail(2);
            Ins* b = tail(1);
            if (!a || !b) break;
            int v1, v2;
            if (a->op == oExch) {
                Op r = b->op;
                switch (b->op) {
                    case oAdd: case oMul: case oEq: case oNe: case oAnd: case oOr: case oXor: break;
                    case oGt: r = oLt; break;
                    case oLt: r = oGt; break;
                    case oGe: r = oLe; break;
                    case oLe: r = oGe; break;
                    case oNotLt: r = oNotGt; break;
                    case oNotGt: r = oNotLt; break;
                    case oNotGe: r = oNotLe; break;
                    case oNotLe: r = oNotGe; break;
                    case oExch: out.resize(out.size() - 2); again = true; continue;
                    default: r = oPush;
                }
                if (r != oPush) { out.resize(out.size() - 1); out.back() = {r, 0, 0}; again = true; }
            } else if (b->op == oNot && (a->op == oLt || a->op == oGe || a->op == oGt || a->op == oLe ||
                                         a->op == oEq || a->op == oNe)) {
                // the comparison gives 0 or 1, which not turns into 1 or 0
                const Op r = a->op == oLt ? oNotLt : a->op == oGe ? oNotGe : a->op == oGt ? oNotGt
                           : a->op == oLe ? oNotLe : a->op == oEq ? oNe : oEq;
                out.pop_back();
                out.back() = {r, 0, 0};
                again = true;
            } else if (a->op == oSub && b->op == oNeg) {
                a->op = oExch;
                b->op = oNSubR;
                again = true;
            } else if (a->op == oDup && b->op == oAdd) {
                *a = {oPush, 2, 0};  // x + x and 2x: the same number
                b->op = oMul;
                again = true;
            } else if (a->op == oPush && b->op == oNeg) {
                a->v = -a->v;
                out.pop_back();
                again = true;
            } else if (a->op == oPush && b->op == oSub) {
                a->v = -a->v;
                b->op = oAdd;
                again = true;
            } else if (b->op == oIndex && intConst(*a, v1) && v1 == 0) {
                out.pop_back();
                out.back() = {oDup, 0, 0};
                again = true;
            } else if (b->op == oCopy && intConst(*a, v1) && v1 == 1) {
                out.pop_back();
                out.back() = {oDup, 0, 0};
                again = true;
            } else if (b->op == oRoll && intConst(*a, v2)) {
                Ins* c = tail(3);
                if (!c || !intConst(*c, v1) || v1 <= 0) break;
                const int j = ((v2 % v1) + v1) % v1;
                if (j == 0) { out.resize(out.size() - 3); again = true; }
                else if (v1 == 2) { out.resize(out.size() - 2); out.back() = {oExch, 0, 0}; again = true; }
                else a->v = double(j);
            }
        }
    }
    for (Ins& I : out)
        if (I.op == oIf || I.op == oIfElse || I.op == oJump) I.to = map[std::min<size_t>(I.to, n)];
    code.swap(out);
}

// ---- straight code over the points ----------------------------------------------------------------------------

constexpr int kLanes = 64;   // points a loop runs together
constexpr int kMaxRegs = 2048;

enum TKind : uint8_t {
    tAdd, tSub, tMul, tDiv, tLt, tGe, tGt, tLe, tEq, tNe, tNotLt, tNotGe, tNotGt, tNotLe, tNSubR, tNeg, tAbs,
    tTrunc, tBin, tUn,
    tSel,    // d = c != 0 ? a : b
    tMaskT,  // d = a != 0 ? b : 0 (b: the enclosing branch's mask, 1 on the points that run it)
    tMaskF,  // d = a != 0 ? 0 : b
    tVar     // d = a op b, op the first or second of pair 'op' by the pass (flags[key + pass]); c: its mask
};
struct TOp {
    uint8_t k = 0, op = 0;
    int32_t d = 0, a = 0, b = 0, c = 0;  // registers: while compiling, values (negative: constants)
    uint32_t key = 0;
};
struct Tape {
    std::vector<TOp> ops;
    int regs = 0;  // registers it uses, constants included
};

// A run of copies of a block, as a loop.
struct Loop {
    Tape body;
    int depth = 0;                 // the state: the stack at the block's ends, in registers base .. base + depth - 1
    int base = 0;
    uint32_t count = 0;            // passes
    bool varied = false;           // has operators that differ between passes
    int counter = -1;              // the state slot that only counts, or -1
    std::vector<std::pair<int, int>> commit;  // after a pass: (slot register, register of its new value)
    std::vector<uint8_t> flags;    // tVar: per site and pass, 1 for the pair's second operator
    bool direct = true;            // commit can copy in place: no new value comes from another slot
};

// A chain of integer rounds on a two-value state (x, y) -> (y, z), z = red(x mix (y * f + k)), f = y or a
// constant, mix + or xor, red a modulus or a mask of low bits: run in int32, which holds every value exactly
// (bounds are proven from the inputs' domain).
struct Round {
    intloop::Op op;            // without xor: z = (y * f + c(x) + k) reduced; with xor: t = y * f + k
    intloop::Loop fn = nullptr;
    int32_t k = 0;
    bool xr = false;           // z = (t ^ x) mod m
    int32_t m = 0;
};
struct Chain {
    std::vector<Round> rounds;
    // Stretches of two or more rounds whose modulus is a power of two up to 2^16 (from, to): z depends only on
    // the operands' low 16 bits, so they run on 16-bit lanes in wrapping arithmetic.
    std::vector<std::pair<uint32_t, uint32_t>> low;
};

struct Item {
    bool loop = false, chain = false;
    Chain ch;
    Tape seg;          // code between loops: reads stack slots 0 .. inDepth - 1, leaves outDepth
    int inDepth = 0, outDepth = 0;
    std::vector<int> outRegs;  // the registers of the stack it leaves
    Loop L;
};

struct RoundSpec;
struct Val;

class FastCalc final : public PdfFunction {
public:
    std::unique_ptr<PdfFunction> general;
    std::vector<Item> items;
    std::vector<double> consts;  // registers 0 .. consts.size() - 1
    int maxDepth = 1, regs = 1;
    uint32_t paths = 0;  // the FastPath bits in force

    bool init(Document& doc, const Obj& o, std::unique_ptr<PdfFunction>& gen);
    bool buildChain(const std::vector<RoundSpec>& rounds, const std::vector<Val>& st, const Item& prev,
                    const std::vector<int>& prevPins) const;

    void eval(const float* in, float* out) const override {
        double x[kMaxIn];
        for (int i = 0; i < nIn; ++i) x[i] = in[i];
        evalBatchD(x, out, 1);
    }
    void evalD(const double* in, float* out) const override { evalBatchD(in, out, 1); }
    void evalBatch(const float* in, float* out, int n) const override {
        constexpr int kChunk = 256;
        double x[kChunk * kMaxIn];
        for (int i = 0; i < n; i += kChunk) {
            const int m = std::min(kChunk, n - i);
            for (size_t k = 0; k < size_t(m) * size_t(nIn); ++k) x[k] = in[size_t(i) * size_t(nIn) + k];
            evalBatchD(x, out + size_t(i) * size_t(nOut), m);
        }
    }
    void evalBatchD(const double* in, float* out, int n) const override;
    double cost() const override { return general->cost(); }
    bool evalAccel(const float* in, float* out, int n) const override { return general->evalAccel(in, out, n); }
    bool evalAccelD(const double* in, float* out, int n) const override { return general->evalAccelD(in, out, n); }

private:
    void runTape(const Tape& T, double* R, int na, const uint32_t* pass, const uint8_t* flags, uint64_t& taint) const;
    void runLoop(const Loop& L, double* R, std::vector<double>& P, int width, int n) const;
    void runChain(const Chain& ch, std::vector<double>& P, int width, int n) const;
};

// ---- compiling ------------------------------------------------------------------------------------------------

struct Val {
    bool k;
    double c;
    int r;
};

struct Compiler {
    const std::vector<Ins>& code;
    std::vector<double>& consts;
    std::unordered_map<uint64_t, int> constAt;
    std::vector<TOp>* ops = nullptr;
    int next = 0;  // values: 0, 1, ... (constants: -1 - index)
    // tVar sites while compiling a run's block: by instruction, the pair and its flags' offset
    const std::vector<std::pair<int, uint32_t>>* sites = nullptr;
    size_t siteBase = 0;
    bool anyVar = false;

    int constReg(double v) {
        const uint64_t bits = std::bit_cast<uint64_t>(v);
        const auto it = constAt.find(bits);
        if (it != constAt.end()) return -1 - it->second;
        constAt.emplace(bits, int(consts.size()));
        consts.push_back(v);
        return -1 - int(consts.size() - 1);
    }
    int reg(const Val& v) { return v.k ? constReg(v.c) : v.r; }
    int emit(uint8_t k, uint8_t op, int a, int b, int c = 0, uint32_t key = 0) {
        TOp t;
        t.k = k, t.op = op, t.d = next++, t.a = a, t.b = b, t.c = c, t.key = key;
        ops->push_back(t);
        return t.d;
    }
    static bool sameVal(const Val& a, const Val& b) {
        if (a.k != b.k) return false;
        return a.k ? std::bit_cast<uint64_t>(a.c) == std::bit_cast<uint64_t>(b.c) : a.r == b.r;
    }

    static uint8_t kindOf(Op op) {
        switch (op) {
            case oAdd: return tAdd; case oSub: return tSub; case oMul: return tMul; case oDiv: return tDiv;
            case oLt: return tLt; case oGe: return tGe; case oGt: return tGt; case oLe: return tLe;
            case oEq: return tEq; case oNe: return tNe; case oNotLt: return tNotLt; case oNotGe: return tNotGe;
            case oNotGt: return tNotGt; case oNotLe: return tNotLe; case oNSubR: return tNSubR;
            case oNeg: return tNeg; case oAbs: return tAbs; case oCvi: case oTruncate: return tTrunc;
            default: return binary(op) ? tBin : tUn;
        }
    }

    // code[from, to) on the stack st, in the branch whose mask is 'mask'. False when the depth is not known
    // or anything the general evaluator would treat as an error happens.
    bool run(std::vector<Val>& st, size_t from, size_t to, int mask) {
        auto constArg = [&](int& n) {
            if (st.empty() || !st.back().k) return false;
            n = psInt(st.back().c);
            st.pop_back();
            return true;
        };
        for (size_t pc = from; pc < to;) {
            const Ins& I = code[pc];
            const size_t depth = st.size();
            if (next > (1 << 28)) return false;
            switch (I.op) {
                case oPush: case oTrue: case oFalse:
                    if (depth >= 100) return false;
                    st.push_back(Val{true, I.op == oPush ? I.v : I.op == oTrue ? 1.0 : 0.0, 0});
                    ++pc;
                    break;
                case oDup:
                    if (depth < 1 || depth >= 100) return false;
                    st.push_back(st.back());
                    ++pc;
                    break;
                case oPop:
                    if (depth < 1) return false;
                    st.pop_back();
                    ++pc;
                    break;
                case oExch:
                    if (depth < 2) return false;
                    std::swap(st[depth - 1], st[depth - 2]);
                    ++pc;
                    break;
                case oCopy: {
                    int n;
                    if (depth < 1 || !constArg(n)) return false;
                    const int sp = int(st.size());
                    if (n < 0 || n > sp || sp + n > 100) return false;
                    for (int i = 0; i < n; ++i) st.push_back(st[size_t(sp - n + i)]);
                    ++pc;
                    break;
                }
                case oIndex: {
                    int n;
                    if (depth < 1 || !constArg(n)) return false;
                    const int sp = int(st.size()) + 1;
                    if (n < 0 || n >= sp - 1) return false;
                    st.push_back(st[size_t(sp - 2 - n)]);
                    ++pc;
                    break;
                }
                case oRoll: {
                    int j, n;
                    if (depth < 2 || !constArg(j) || !constArg(n)) return false;
                    const int sp = int(st.size());
                    if (n <= 0 || n > sp) return false;
                    j = ((j % n) + n) % n;
                    std::rotate(st.end() - n, st.end() - j, st.end());
                    ++pc;
                    break;
                }
                case oIf: case oIfElse: {
                    if (depth < 1) return false;
                    const Val c = st.back();
                    st.pop_back();
                    size_t thenEnd = I.to, elseAt = I.to, end = I.to;
                    if (I.op == oIfElse) {
                        if (I.to <= pc + 1 || code[I.to - 1].op != oJump) return false;
                        thenEnd = I.to - 1;
                        end = code[I.to - 1].to;
                    }
                    if (end > to || end <= pc) return false;
                    if (c.k) {  // known: only the side taken
                        if (!(c.c == 0)) { if (!run(st, pc + 1, thenEnd, mask)) return false; }
                        else if (I.op == oIfElse && !run(st, elseAt, end, mask)) return false;
                        pc = end;
                        break;
                    }
                    const int cr = c.r;
                    std::vector<Val> st2 = st;
                    const int mT = emit(tMaskT, 0, cr, mask);
                    if (!run(st, pc + 1, thenEnd, mT)) return false;
                    if (I.op == oIfElse) {
                        const int mF = emit(tMaskF, 0, cr, mask);
                        if (!run(st2, elseAt, end, mF)) return false;
                    }
                    if (st.size() != st2.size()) return false;
                    for (size_t i = 0; i < st.size(); ++i)
                        if (!sameVal(st[i], st2[i])) st[i] = Val{false, 0, emit(tSel, 0, reg(st[i]), reg(st2[i]), cr)};
                    pc = end;
                    break;
                }
                case oJump:
                    return false;
                default: {
                    if (sites && pc - siteBase < sites->size() && (*sites)[pc - siteBase].first >= 0) {
                        if (depth < 2) return false;
                        const Val b = st.back(), a = st[depth - 2];
                        st.pop_back();
                        st.pop_back();
                        const auto [pair, key] = (*sites)[pc - siteBase];
                        st.push_back(Val{false, 0, emit(tVar, uint8_t(pair), reg(a), reg(b), mask, key)});
                        anyVar = true;
                        ++pc;
                        break;
                    }
                    if (unary(I.op)) {
                        if (depth < 1) return false;
                        if (I.op == oCvr) { ++pc; break; }
                        const Val a = st.back();
                        st.pop_back();
                        if (a.k) st.push_back(Val{true, apply1(I.op, a.c), 0});
                        else st.push_back(Val{false, 0, emit(kindOf(I.op), I.op, a.r, a.r)});
                    } else if (binary(I.op)) {
                        if (depth < 2) return false;
                        const Val b = st.back(), a = st[depth - 2];
                        st.pop_back();
                        st.pop_back();
                        if (a.k && b.k) st.push_back(Val{true, apply2(I.op, a.c, b.c), 0});
                        else st.push_back(Val{false, 0, emit(kindOf(I.op), I.op, reg(a), reg(b))});
                    } else {
                        return false;
                    }
                    ++pc;
                }
            }
        }
        return true;
    }
};

// Drops what no output reads, and numbers the values as registers: constants first, then 'pinned' (in their
// order), then the rest, reusing a register once its value is no longer read. outs: values read after the tape.
bool allocate(Tape& T, int nConst, const std::vector<int>& pinned, std::vector<int>& outs) {
    std::vector<TOp>& o = T.ops;
    std::unordered_map<int, int> lastUse;  // value -> index of the last op reading it (o.size(): after)
    const int after = int(o.size());
    for (int v : outs) if (v >= 0) lastUse[v] = after;
    for (int v : pinned) lastUse[v] = after;
    std::vector<uint8_t> live(o.size(), 0);
    auto reads = [](const TOp& t, int (&r)[3]) {
        int n = 0;
        r[n++] = t.a;
        if (t.k != tUn && t.k != tNeg && t.k != tAbs && t.k != tTrunc) r[n++] = t.b;
        if (t.k == tSel || t.k == tVar) r[n++] = t.c;
        if (t.k == tMaskT || t.k == tMaskF) n = 2;  // a and b
        return n;
    };
    for (int i = int(o.size()) - 1; i >= 0; --i) {
        const TOp& t = o[size_t(i)];
        if (t.k != tVar && !lastUse.count(t.d)) continue;
        live[size_t(i)] = 1;
        int r[3];
        const int n = reads(t, r);
        for (int k = 0; k < n; ++k)
            if (r[k] >= 0 && !lastUse.count(r[k])) lastUse[r[k]] = i;
    }
    std::unordered_map<int, int> phys;
    int top = nConst;
    for (int v : pinned) phys[v] = top++;
    std::vector<int> freeRegs;
    std::vector<TOp> kept;
    auto map = [&](int v) { return v < 0 ? -1 - v : phys.at(v); };
    for (size_t i = 0; i < o.size(); ++i) {
        if (!live[i]) continue;
        TOp t = o[i];
        int r[3];
        const int n = reads(t, r);
        int m[3];
        for (int k = 0; k < n; ++k) {
            if (r[k] >= 0 && !phys.count(r[k])) return false;  // read before written
            m[k] = map(r[k]);
        }
        for (int k = 0; k < n; ++k)  // free what this op reads last (its result may take the register)
            if (r[k] >= 0 && lastUse[r[k]] == int(i) && std::find(pinned.begin(), pinned.end(), r[k]) == pinned.end()) {
                const int p = phys[r[k]];
                if (std::find(freeRegs.begin(), freeRegs.end(), p) == freeRegs.end()) freeRegs.push_back(p);
            }
        int dst;
        if (!freeRegs.empty()) { dst = freeRegs.back(); freeRegs.pop_back(); }
        else dst = top++;
        if (top > kMaxRegs) return false;
        phys[t.d] = dst;
        t.d = dst;
        t.a = m[0];
        if (n > 1) t.b = m[1];
        else t.b = t.a;
        if (t.k == tSel || t.k == tVar) t.c = m[2];
        kept.push_back(t);
        if (t.k == tVar && !lastUse.count(o[i].d)) freeRegs.push_back(dst);  // only its taint is wanted
    }
    for (int& v : outs) v = map(v);
    o.swap(kept);
    T.regs = top;
    return true;
}

// A home that only counts: its new value is itself plus integer constants (chosen by conditions that do not
// depend on it), and nothing else reads it. -1 if none.
int findCounter(const Tape& T, const std::vector<int>& homes, const std::vector<int>& next,
                const std::vector<double>& consts) {
    auto integral = [&](int v) {
        if (v >= 0) return false;
        const double c = consts[size_t(-1 - v)];
        return std::isfinite(c) && c == std::trunc(c) && std::fabs(c) < 1e9;
    };
    for (size_t k = 0; k < homes.size(); ++k) {
        std::unordered_map<int, uint8_t> st;  // value -> 1: the home plus integers; 2: depends on it otherwise
        st[homes[k]] = 1;
        auto of = [&](int v) -> uint8_t { const auto it = st.find(v); return it == st.end() ? 0 : it->second; };
        bool ok = true;
        for (const TOp& t : T.ops) {
            const bool un = t.k == tUn || t.k == tNeg || t.k == tAbs || t.k == tTrunc;
            const uint8_t a = of(t.a), b = un ? 0 : of(t.b), c = (t.k == tSel || t.k == tVar) ? of(t.c) : 0;
            uint8_t r = (a || b || c) ? 2 : 0;
            if (t.k == tAdd && ((a == 1 && b == 0 && integral(t.b)) || (b == 1 && a == 0 && integral(t.a)))) r = 1;
            if (t.k == tSub && a == 1 && b == 0 && integral(t.b)) r = 1;
            if (t.k == tSel && c == 0 && a == 1 && b == 1) r = 1;
            if (r == 2) { ok = false; break; }
            if (r) st[t.d] = r;
        }
        if (!ok || of(next[k]) != 1) continue;
        for (size_t j = 0; j < homes.size() && ok; ++j)
            if (j != k && of(next[j]) != 0) ok = false;
        if (ok) return int(k);
    }
    return -1;
}

struct RunAt { size_t from, period, count; };

// One round of a chain from code[pc]: the instructions that take the stack (x, y) to (y, z), as above.
struct RoundSpec {
    bool quad = false, xorMix = false;
    int64_t c = 0, k = 0, m = 0;  // m: the modulus (a mask of b low bits: 2^b)
    size_t len = 0;
};
bool matchRound(const std::vector<Ins>& code, size_t pc, RoundSpec& R) {
    enum : uint8_t { sX, sY, sC, sAdd, sMul, sXor, sAnd, sMod };
    struct Node { uint8_t k; int a, b; int64_t c; };
    Node nodes[64];
    int nn = 0;
    auto add = [&](Node x) { nodes[nn] = x; return nn++; };
    std::vector<int> st = {add({sX, 0, 0, 0}), add({sY, 0, 0, 0})};
    const int X = 0, Y = 1;
    for (size_t i = pc; i < code.size() && i < pc + 24 && nn < 60; ++i) {
        const Ins& I = code[i];
        const size_t d = st.size();
        auto constArg = [&](int& v) {
            if (st.size() < 1 || nodes[st.back()].k != sC) return false;
            v = int(nodes[st.back()].c);
            st.pop_back();
            return true;
        };
        switch (I.op) {
            case oPush:
                if (!(std::fabs(I.v) < 2147483648.0) || I.v != std::trunc(I.v)) return false;
                st.push_back(add({sC, 0, 0, int64_t(I.v)}));
                break;
            case oDup: if (d < 1) return false; st.push_back(st.back()); break;
            case oExch: if (d < 2) return false; std::swap(st[d - 1], st[d - 2]); break;
            case oPop: if (d < 1) return false; st.pop_back(); break;
            case oCopy: {
                int n;
                if (!constArg(n) || n < 0 || n > int(st.size())) return false;
                const size_t sp = st.size();
                for (int j = 0; j < n; ++j) st.push_back(st[sp - size_t(n) + size_t(j)]);
                break;
            }
            case oIndex: {
                int n;
                if (!constArg(n) || n < 0 || n >= int(st.size())) return false;
                st.push_back(st[st.size() - 1 - size_t(n)]);
                break;
            }
            case oRoll: {
                int j, n;
                if (!constArg(j) || !constArg(n) || n <= 0 || n > int(st.size())) return false;
                j = ((j % n) + n) % n;
                std::rotate(st.end() - n, st.end() - j, st.end());
                break;
            }
            case oAdd: case oMul: case oXor: case oAnd: case oMod: {
                if (d < 2) return false;
                const int b = st.back(); st.pop_back();
                const int a = st.back(); st.pop_back();
                const uint8_t k = I.op == oAdd ? sAdd : I.op == oMul ? sMul : I.op == oXor ? sXor : I.op == oAnd ? sAnd : sMod;
                if (nodes[a].k == sC && nodes[b].k == sC) return false;  // not in a round
                st.push_back(add({k, a, b, 0}));
                break;
            }
            default: return false;
        }
        if (st.size() < 2 || st[0] != Y || st.size() != 2) continue;
        // (y, z): is z a round?
        const Node& z = nodes[st[1]];
        int t = -1;
        if (z.k == sMod && nodes[z.b].k == sC && nodes[z.b].c >= 2 && nodes[z.b].c <= (1 << 30)) t = z.a, R.m = nodes[z.b].c;
        else if (z.k == sAnd) {
            const int mk = nodes[z.a].k == sC ? z.a : z.b, o = mk == z.a ? z.b : z.a;
            const int64_t mask = nodes[mk].k == sC ? nodes[mk].c : -1;
            if (mask >= 1 && mask < (1 << 30) && ((mask + 1) & mask) == 0) t = o, R.m = mask + 1;
        }
        if (t < 0) continue;  // not reduced yet
        const Node& T = nodes[t];
        if (T.k != sAdd && T.k != sXor) return false;
        R.xorMix = T.k == sXor;
        const int f = T.a == X ? T.b : T.b == X ? T.a : -1;
        if (f < 0) return false;
        // f: p or p + k, p = y * y or y * c
        int pn = f;
        R.k = 0;
        if (nodes[f].k == sAdd) {
            const Node& F = nodes[f];
            if (nodes[F.b].k == sC) pn = F.a, R.k = nodes[F.b].c;
            else if (nodes[F.a].k == sC) pn = F.b, R.k = nodes[F.a].c;
            else return false;
        }
        const Node& P = nodes[pn];
        if (P.k != sMul) return false;
        if (P.a == Y && P.b == Y) R.quad = true, R.c = 0;
        else if (P.a == Y && nodes[P.b].k == sC) R.quad = false, R.c = nodes[P.b].c;
        else if (P.b == Y && nodes[P.a].k == sC) R.quad = false, R.c = nodes[P.a].c;
        else return false;
        if (R.k < 0 || R.c < 0) return false;
        R.len = i + 1 - pc;
        return true;
    }
    return false;
}

// Value bounds in code compiled from the inputs: lo, hi, and whether the value is an integer.
struct Bound { double lo, hi; bool integral; };


// Runs of copies of a block that agree but for pair operators, at the top level, of at least kMin copies.
std::vector<RunAt> findRuns(const std::vector<Ins>& code) {
    constexpr size_t kMaxPeriod = 256, kMin = 16;
    const size_t n = code.size();
    std::vector<int> nest(n + 1, 0);  // branches around each instruction
    for (size_t i = 0; i < n; ++i) {
        const Ins& I = code[i];
        if (I.op != oIf && I.op != oIfElse) continue;
        size_t end = I.to;
        if (I.op == oIfElse && I.to >= 1 && I.to <= n && code[I.to - 1].op == oJump) end = code[I.to - 1].to;
        if (end > n || end <= i) continue;
        ++nest[i + 1];
        --nest[end];
    }
    for (size_t i = 1; i <= n; ++i) nest[i] += nest[i - 1];
    auto same = [&](size_t a, size_t b) {
        const Ins &x = code[a], &y = code[b];
        if (x.op != y.op) return pairOf(x.op, y.op) >= 0;
        if (x.op == oPush) return std::bit_cast<uint64_t>(x.v) == std::bit_cast<uint64_t>(y.v);
        if (x.op == oIf || x.op == oIfElse || x.op == oJump) return x.to - a == y.to - b;
        return true;
    };
    std::vector<RunAt> runs;
    for (size_t i = 0; i + kMin <= n;) {
        if (nest[i] != 0) { ++i; continue; }
        size_t bestP = 0, bestR = 0;
        for (size_t P = 1; P <= kMaxPeriod && i + P * kMin <= n; ++P) {
            if (!same(i, i + P)) continue;
            size_t len = 0;
            while (i + P + len < n && same(i + len, i + P + len)) ++len;
            const size_t R = 1 + len / P;
            if (R < kMin || P * R <= bestP * bestR) continue;
            bool inside = nest[i + P] == 0;
            for (size_t k = i; k < i + P && inside; ++k)
                if (code[k].op == oIf || code[k].op == oIfElse || code[k].op == oJump)
                    inside = code[k].to > k && code[k].to <= i + P;
            if (inside) bestP = P, bestR = R;
        }
        if (bestP) {
            runs.push_back({i, bestP, bestR});
            i += bestP * bestR;
        } else {
            ++i;
        }
    }
    return runs;
}

// Whether the chain's rounds keep every value an int32 and never negative, from the stack st that the first
// item (prev, pinned on the inputs) leaves.
bool FastCalc::buildChain(const std::vector<RoundSpec>& rounds, const std::vector<Val>& st, const Item& prev,
                          const std::vector<int>& prevPins) const {
    if (st.size() != 2 || items.size() != 1) return false;
    std::unordered_map<int, Bound> b;
    for (size_t i = 0; i < prevPins.size(); ++i) {
        if (2 * i + 1 >= domainD.size()) return false;
        const double lo = domainD[2 * i], hi = std::max(domainD[2 * i], domainD[2 * i + 1]);
        b[prevPins[i]] = {lo, hi, false};
    }
    auto of = [&](int v, Bound& out) {
        if (v < 0) {
            const double c = consts[size_t(-1 - v)];
            out = {c, c, c == std::trunc(c)};
            return std::isfinite(c);
        }
        const auto it = b.find(v);
        if (it == b.end()) return false;
        out = it->second;
        return true;
    };
    for (const TOp& t : prev.seg.ops) {
        Bound x{}, y{}, r{};
        if (!of(t.a, x)) continue;
        switch (t.k) {
            case tTrunc: r = {std::trunc(x.lo), std::trunc(x.hi), true}; break;
            case tAdd: case tSub: case tMul: {
                if (!of(t.b, y)) continue;
                double c[4];
                if (t.k == tAdd) r = {x.lo + y.lo, x.hi + y.hi, x.integral && y.integral};
                else if (t.k == tSub) r = {x.lo - y.hi, x.hi - y.lo, x.integral && y.integral};
                else {
                    c[0] = x.lo * y.lo, c[1] = x.lo * y.hi, c[2] = x.hi * y.lo, c[3] = x.hi * y.hi;
                    r = {*std::min_element(c, c + 4), *std::max_element(c, c + 4), x.integral && y.integral};
                }
                if (!(std::fabs(r.lo) < 1e15 && std::fabs(r.hi) < 1e15)) continue;
                break;
            }
            default: continue;
        }
        b[t.d] = r;
    }
    double bx = 0, by = 0;
    for (int k = 0; k < 2; ++k) {
        Bound v{};
        if (st[size_t(k)].k) v = {st[size_t(k)].c, st[size_t(k)].c, st[size_t(k)].c == std::trunc(st[size_t(k)].c)};
        else if (!of(st[size_t(k)].r, v)) return false;
        if (!v.integral || !(v.lo >= 0) || !(v.hi < 2147483647.0)) return false;
        (k ? by : bx) = v.hi;
    }
    constexpr double kMax = 2147483647.0;
    for (const RoundSpec& R : rounds) {
        const double p = R.quad ? by * by : by * double(R.c), t = p + double(R.k);
        if (!(t <= kMax)) return false;
        double z;
        if (R.xorMix) {
            double top = 1;
            while (top <= std::max(bx, t)) top *= 2;
            z = top - 1;
        } else {
            z = bx + t;
        }
        if (!(z <= kMax)) return false;
        z = std::min(z, double(R.m - 1));
        bx = by, by = z;
    }
    return true;
}

bool FastCalc::init(Document& doc, const Obj& o, std::unique_ptr<PdfFunction>& gen) {
    if (o.t != ObjType::Strm) return false;
    if (!parseCommon(doc, o.s->dict) || range.size() < 2) return false;
    nOut = int(range.size() / 2);
    if (gen->nIn != nIn || gen->nOut != nOut) return false;
    std::vector<uint8_t> src;
    if (!doc.decode(o.s, src, false)) return false;
    size_t p = 0;
    while (p < src.size() && src[p] != '{') ++p;
    if (p == src.size()) return false;
    ++p;
    std::vector<Ins> code;
    if (!block(src, p, 0, code) || code.size() > kMaxCode) return false;
    for (size_t i = 0; i < code.size(); ++i)
        if ((code[i].op == oIf || code[i].op == oIfElse || code[i].op == oJump) && (code[i].to <= i || code[i].to > code.size()))
            return false;
    // Programs with many branches qualify by their runs (a run's early stop needs one); programs without
    // any by a chain of integer rounds.
    size_t branches = 0;
    for (const Ins& I : code) branches += I.op == oIf || I.op == oIfElse;
    if (code.size() < 1024 || (branches > 0 && branches < 64)) return false;
    canonicalize(code);
    std::vector<RunAt> runs;
    std::vector<RoundSpec> rounds;
    size_t chainAt = 0;
    if (branches) {
        runs = findRuns(code);
        size_t covered = 0, longest = 0;
        for (const RunAt& r : runs) covered += r.period * r.count, longest = std::max(longest, r.count);
        if (longest < 64 || covered * 2 < code.size()) return false;
    } else {
        for (size_t at = 0; at < std::min<size_t>(code.size(), 4096) && rounds.empty(); ++at) {
            RoundSpec R;
            for (size_t q = at; matchRound(code, q, R); q += R.len) rounds.push_back(R);
            if (rounds.size() < 1000) rounds.clear();
            else chainAt = at;
        }
        size_t covered = 0;
        for (const RoundSpec& R : rounds) covered += R.len;
        if (rounds.empty() || covered * 2 < code.size()) return false;
        runs.push_back({chainAt, covered, 0});  // its place in the code; count 0 marks the chain
    }

    Compiler C{code, consts, {}};
    std::vector<Val> st;
    for (int i = 0; i < nIn; ++i) st.push_back(Val{false, 0, 0});
    // Each item starts from the stack in per-point slots: values pinned as its first registers.
    std::vector<std::vector<int>> pins;  // per item
    auto startItem = [&](Item& it, std::vector<int>& pinned) {
        it.inDepth = int(st.size());
        for (size_t i = 0; i < st.size(); ++i) {
            const int v = C.next++;
            pinned.push_back(v);
            st[i] = Val{false, 0, v};
        }
    };
    size_t pc = 0;
    for (size_t r = 0; r <= runs.size(); ++r) {
        const size_t segEnd = r < runs.size() ? runs[r].from : code.size();
        {   // the code before the run (or after the last)
            Item it;
            std::vector<int> pinned;
            startItem(it, pinned);
            C.ops = &it.seg.ops;
            C.sites = nullptr;
            if (!C.run(st, pc, segEnd, C.constReg(1.0))) return false;
            it.outDepth = int(st.size());
            for (const Val& v : st) it.outRegs.push_back(C.reg(v));
            items.push_back(std::move(it));
            pins.push_back(pinned);
            pc = segEnd;
        }
        if (r == runs.size()) break;
        const RunAt& R = runs[r];
        if (R.count == 0) {  // the chain
            if (!buildChain(rounds, st, items.back(), pins.back())) return false;
            Item it;
            it.chain = true;
            std::vector<int> start;
            startItem(it, start);
            it.outDepth = 2;
            for (const RoundSpec& Q : rounds) {
                Round rd;
                rd.op.kind = Q.quad ? intloop::kSqr : intloop::kMulK;
                rd.op.imm = int32_t(Q.c);
                rd.k = int32_t(Q.k);
                rd.m = int32_t(Q.m);
                rd.xr = Q.xorMix;
                if (!rd.xr) {
                    rd.op.c = true;
                    rd.op.mod = intloop::kExact;
                    rd.op.m = int32_t(Q.m);
                    rd.op.magic = int32_t((int64_t(1) << 31) / Q.m);
                }
                rd.fn = intloop::best()(rd.op);
                if (!rd.fn) return false;
                it.ch.rounds.push_back(rd);
            }
            for (size_t i = 0; (paths & kFastCalcLanes16) && i < it.ch.rounds.size();) {
                size_t j = i;
                auto pow2 = [&](size_t q) { const int32_t mq = it.ch.rounds[q].m; return mq <= 65536 && (mq & (mq - 1)) == 0; };
                while (j < it.ch.rounds.size() && pow2(j)) ++j;
                if (j - i >= 2) it.ch.low.push_back({uint32_t(i), uint32_t(j)});
                i = j + 1;
            }
            for (int v : start) it.outRegs.push_back(v);
            items.push_back(std::move(it));
            pins.push_back(start);
            pc = R.from + R.period;
            continue;
        }
        Item it;
        it.loop = true;
        Loop& L = it.L;
        std::vector<int> homes;
        startItem(it, homes);
        L.depth = int(st.size());
        L.count = uint32_t(R.count);
        // the pair operators: per position of the block, the pair (or -1) and its flags
        std::vector<std::pair<int, uint32_t>> sites(R.period, {-1, 0});
        for (size_t k = 0; k < R.period; ++k) {
            int pair = -1;
            for (size_t c = 1; c < R.count && pair < 0; ++c) pair = pairOf(code[R.from + k].op, code[R.from + c * R.period + k].op);
            if (pair < 0) continue;
            sites[k] = {pair, uint32_t(L.flags.size())};
            for (size_t c = 0; c < R.count; ++c) L.flags.push_back(code[R.from + c * R.period + k].op == kSecond[pair] ? 1 : 0);
        }
        C.ops = &L.body.ops;
        C.sites = &sites;
        C.siteBase = R.from;
        C.anyVar = false;
        if (!C.run(st, R.from, R.from + R.period, C.constReg(1.0))) return false;
        C.sites = nullptr;
        if (int(st.size()) != L.depth) return false;
        L.varied = C.anyVar;
        std::vector<int> nextVals;
        for (const Val& v : st) nextVals.push_back(C.reg(v));
        L.counter = findCounter(L.body, homes, nextVals, consts);
        it.inDepth = it.outDepth = L.depth;
        // the state after the run, in its slots
        for (size_t i = 0; i < st.size(); ++i) st[i] = Val{false, 0, homes[i]};
        it.outRegs = nextVals;
        items.push_back(std::move(it));
        pins.push_back(homes);
        pc = R.from + R.period * R.count;
    }
    if (int(st.size()) < nOut) return false;
    // registers: constants, then each item's start values, then its temporaries
    const int nc = int(consts.size());
    for (size_t i = 0; i < items.size(); ++i) {
        Item& it = items[i];
        Tape& T = it.loop ? it.L.body : it.seg;
        if (!allocate(T, nc, pins[i], it.outRegs)) return false;
        if (it.chain) it.outRegs = {nc, nc + 1};
        regs = std::max(regs, T.regs);
        maxDepth = std::max({maxDepth, it.inDepth, it.outDepth});
        if (it.loop) {
            it.L.base = nc;
            for (int k = 0; k < it.L.depth; ++k) it.L.commit.push_back({nc + k, it.outRegs[size_t(k)]});
            for (const auto& [hd, sr] : it.L.commit) it.L.direct &= sr < nc || sr >= nc + it.L.depth || sr == hd;
        }
    }
    return true;
}

// ---- running --------------------------------------------------------------------------------------------------

// d = f(a, b) on lanes 0 .. n - 1 (n a multiple of 8); d may be a or b.
template <class F>
inline void lanes2(double* d, const double* a, const double* b, int n, F f) {
    for (int l0 = 0; l0 < n; l0 += 8) {
        double x[8], y[8], r[8];
        for (int i = 0; i < 8; ++i) x[i] = a[l0 + i], y[i] = b[l0 + i];
        for (int i = 0; i < 8; ++i) r[i] = f(x[i], y[i]);
        for (int i = 0; i < 8; ++i) d[l0 + i] = r[i];
    }
}

struct Work {
    std::vector<double> R, P, buf;
    std::vector<uint64_t> snap;
};

void FastCalc::runTape(const Tape& T, double* R, int na, const uint32_t* pass, const uint8_t* flags,
                       uint64_t& taint) const {
    const int nl = (na + 7) & ~7;  // lanes past na compute too; nothing reads them
    for (const TOp& t : T.ops) {
        double* d = R + size_t(t.d) * kLanes;
        const double* a = R + size_t(t.a) * kLanes;
        const double* b = R + size_t(t.b) * kLanes;
        switch (t.k) {
            case tAdd: lanes2(d, a, b, nl, [](double x, double y) { return x + y; }); break;
            case tSub: lanes2(d, a, b, nl, [](double x, double y) { return x - y; }); break;
            case tMul: lanes2(d, a, b, nl, [](double x, double y) { return x * y; }); break;
            case tDiv: lanes2(d, a, b, nl, [](double x, double y) { return y != 0 ? x / y : 0; }); break;
            case tLt: lanes2(d, a, b, nl, [](double x, double y) { return double(x < y); }); break;
            case tGe: lanes2(d, a, b, nl, [](double x, double y) { return double(x >= y); }); break;
            case tGt: lanes2(d, a, b, nl, [](double x, double y) { return double(x > y); }); break;
            case tLe: lanes2(d, a, b, nl, [](double x, double y) { return double(x <= y); }); break;
            case tEq: lanes2(d, a, b, nl, [](double x, double y) { return double(x == y); }); break;
            case tNe: lanes2(d, a, b, nl, [](double x, double y) { return double(x != y); }); break;
            case tNotLt: lanes2(d, a, b, nl, [](double x, double y) { return double(!(x < y)); }); break;
            case tNotGe: lanes2(d, a, b, nl, [](double x, double y) { return double(!(x >= y)); }); break;
            case tNotGt: lanes2(d, a, b, nl, [](double x, double y) { return double(!(x > y)); }); break;
            case tNotLe: lanes2(d, a, b, nl, [](double x, double y) { return double(!(x <= y)); }); break;
            case tNSubR: lanes2(d, a, b, nl, [](double x, double y) { return -(y - x); }); break;
            case tNeg: lanes2(d, a, a, nl, [](double x, double) { return -x; }); break;
            case tAbs: lanes2(d, a, a, nl, [](double x, double) { return std::fabs(x); }); break;
            case tTrunc: lanes2(d, a, a, nl, [](double x, double) { return std::trunc(x); }); break;
            case tBin: { const Op op = Op(t.op); lanes2(d, a, b, nl, [op](double x, double y) { return apply2(op, x, y); }); break; }
            case tUn: { const Op op = Op(t.op); lanes2(d, a, a, nl, [op](double x, double) { return apply1(op, x); }); break; }
            case tSel: {
                const double* c = R + size_t(t.c) * kLanes;
                for (int l0 = 0; l0 < nl; l0 += 8) {
                    double r[8];
                    for (int i = 0; i < 8; ++i) r[i] = c[l0 + i] != 0 ? a[l0 + i] : b[l0 + i];
                    for (int i = 0; i < 8; ++i) d[l0 + i] = r[i];
                }
                break;
            }
            case tMaskT: lanes2(d, a, b, nl, [](double x, double m) { return x != 0 ? m : 0.0; }); break;
            case tMaskF: lanes2(d, a, b, nl, [](double x, double m) { return x != 0 ? 0.0 : m; }); break;
            case tVar: {
                const double* c = R + size_t(t.c) * kLanes;
                const uint8_t* fl = flags + t.key;
                uint64_t tn = 0;
                // the two operators give the same bits but where 'sensitive': there each lane takes its pass's
                auto run = [&](auto first, auto second, auto sensitive) {
                    for (int l0 = 0; l0 < nl; l0 += 8) {
                        double x[8], y[8], r[8];
                        bool sv[8];
                        for (int i = 0; i < 8; ++i) x[i] = a[l0 + i], y[i] = b[l0 + i];
                        bool any = false;
                        for (int i = 0; i < 8; ++i) {
                            r[i] = first(x[i], y[i]);
                            sv[i] = sensitive(x[i], y[i]);
                            any |= sv[i];
                        }
                        if (any)
                            for (int i = 0; i < 8; ++i) {
                                const int l = l0 + i;
                                if (!sv[i] || l >= na) continue;
                                tn |= uint64_t(c[l] != 0) << l;
                                if (fl[pass[l]]) r[i] = second(x[i], y[i]);
                            }
                        for (int i = 0; i < 8; ++i) d[l0 + i] = r[i];
                    }
                };
                auto nan = [](double x, double y) { return x != x || y != y; };
                switch (t.op) {
                    case 0: run([](double x, double y) { return double(x < y); }, [](double x, double y) { return double(!(x >= y)); }, nan); break;
                    case 1: run([](double x, double y) { return double(x >= y); }, [](double x, double y) { return double(!(x < y)); }, nan); break;
                    case 2: run([](double x, double y) { return double(x > y); }, [](double x, double y) { return double(!(x <= y)); }, nan); break;
                    case 3: run([](double x, double y) { return double(x <= y); }, [](double x, double y) { return double(!(x > y)); }, nan); break;
                    default:
                        run([](double x, double y) { return x - y; }, [](double x, double y) { return -(y - x); },
                            [](double x, double y) { return !(x - y != 0); });
                }
                taint |= tn;
                break;
            }
        }
    }
}

// The loop of a run over the n points whose state is in P (width slots each), on kLanes lanes that each take
// the next point when theirs is done.
void FastCalc::runLoop(const Loop& L, double* R, std::vector<double>& P, int width, int n) const {
    auto& W = perThread<Work>([] {});
    const int d = L.depth, base = L.base, counter = L.counter;
    W.snap.resize(size_t(d) * kLanes);
    uint64_t* snap = W.snap.data();
    double* home = R + size_t(base) * kLanes;  // slot k of lane l: home[k * kLanes + l]
    double count[kLanes], bonus[kLanes];
    W.buf.resize(size_t(d) * kLanes);
    double* buf = W.buf.data();
    uint32_t since[kLanes], power[kLanes], left[kLanes], pass[kLanes];
    int32_t stopIn[kLanes];
    uint8_t snapped[kLanes], off[kLanes], done[kLanes];
    int point[kLanes];
    int next = 0, na = 0;
    auto load = [&](int l) {
        point[l] = next++;
        for (int k = 0; k < d; ++k) home[k * kLanes + l] = P[size_t(point[l]) * size_t(width) + size_t(k)];
        since[l] = 0, power[l] = 1, snapped[l] = 0, off[l] = 0, stopIn[l] = -1, left[l] = L.count;
    };
    auto move = [&](int to, int from) {
        for (int k = 0; k < d; ++k) {
            home[k * kLanes + to] = home[k * kLanes + from];
            snap[k * kLanes + to] = snap[k * kLanes + from];
        }
        count[to] = count[from], bonus[to] = bonus[from], since[to] = since[from], power[to] = power[from];
        left[to] = left[from], stopIn[to] = stopIn[from], snapped[to] = snapped[from], off[to] = off[from];
        point[to] = point[from];
    };
    auto save = [&](int l) {
        for (int k = 0; k < d; ++k) P[size_t(point[l]) * size_t(width) + size_t(k)] = home[k * kLanes + l];
        done[l] = 1;
    };
    auto takeSnap = [&](int l) {
        for (int k = 0; k < d; ++k) snap[k * kLanes + l] = std::bit_cast<uint64_t>(home[k * kLanes + l]);
        count[l] = home[counter * kLanes + l];
        since[l] = 0;
        snapped[l] = 1;
    };
    // the new state; parallel copies through a buffer when a value comes from another slot
    auto commit = [&](int lanes) {
        const size_t bytes = size_t((lanes + 7) & ~7) * sizeof(double);
        if (L.direct) {
            for (const auto& [h, src] : L.commit)
                if (src != h) std::memcpy(R + size_t(h) * kLanes, R + size_t(src) * kLanes, bytes);
        } else {
            for (size_t i = 0; i < L.commit.size(); ++i)
                std::memcpy(buf + i * kLanes, R + size_t(L.commit[i].second) * kLanes, bytes);
            for (size_t i = 0; i < L.commit.size(); ++i)
                std::memcpy(R + size_t(L.commit[i].first) * kLanes, buf + i * kLanes, bytes);
        }
    };
    while (na < kLanes && next < n) load(na++);
    while (na > 0) {
        uint64_t taint = 0;
        // With pair operators, a state that a pass leaves as it was stays so in every later pass, and a period
        // seen over several passes is one too: passes may run unchecked, up to the next one some lane must
        // count exactly. Otherwise every pass is checked, as the general evaluator does.
        int K = L.varied ? 8 : 1;
        for (int l = 0; l < na && K > 1; ++l) {
            if (stopIn[l] >= 0 || left[l] <= 2) K = 1;
            else K = std::min<int>(K, int(left[l] - 1));
        }
        for (int r = 1; r < K; ++r) {
            for (int l = 0; l < na; ++l) pass[l] = L.count - left[l];
            runTape(L.body, R, na, pass, L.flags.data(), taint);
            commit(na);
            for (int l = 0; l < na; ++l) {
                --left[l];
                since[l] += uint32_t(counter >= 0 && !off[l]);
            }
        }
        for (int l = 0; l < na; ++l) pass[l] = L.count - left[l];
        runTape(L.body, R, na, pass, L.flags.data(), taint);
        // whether the state moved, and whether it is back to the snapshot (but the counter)
        uint8_t moved[kLanes] = {}, same[kLanes];
        std::fill(same, same + kLanes, uint8_t(1));
        for (int k = 0; k < d; ++k) {
            const double* h = home + k * kLanes;
            const double* v = R + size_t(L.commit[size_t(k)].second) * kLanes;
            if (L.varied) {  // unchanged to the bit
                for (int l = 0; l < na; ++l) moved[l] |= std::bit_cast<uint64_t>(v[l]) != std::bit_cast<uint64_t>(h[l]);
            } else {         // unchanged as a number, as the general evaluator stops its repeats
                for (int l = 0; l < na; ++l) moved[l] |= v[l] != h[l];
            }
            if (k != counter) {
                const uint64_t* sn = snap + k * kLanes;
                for (int l = 0; l < na; ++l) same[l] &= std::bit_cast<uint64_t>(v[l]) == sn[l];
            }
        }
        commit(na);
        // lanes with nothing to decide: one pass fewer left, one more since the snapshot
        uint8_t plain[kLanes];
        for (int l = 0; l < na; ++l) {
            const bool search = counter >= 0 && stopIn[l] < 0 && !off[l];
            plain[l] = moved[l] && left[l] > 2 && stopIn[l] < 0 &&
                       (!search || (snapped[l] && !same[l] && since[l] + 1 < power[l]));
            done[l] = 0;
        }
        uint64_t decide = taint;  // lanes that take the slow path
        for (int l = 0; l < na; ++l) decide |= uint64_t(!plain[l]) << l;
        for (int l = 0; l < na; ++l) {
            const uint32_t p = uint32_t(!(decide >> l & 1));
            since[l] += p & uint32_t(counter >= 0 && stopIn[l] < 0 && !off[l]);
            left[l] -= p;
        }
        for (uint64_t rest = decide; rest; rest &= rest - 1) {
            const int l = std::countr_zero(rest);
            const bool tainted = taint >> l & 1;
            if (!moved[l] && !tainted) { save(l); continue; }  // every later pass leaves the state so too
            if (counter >= 0 && left[l] > 1) {
                if (stopIn[l] < 0 && tainted)  // no period through a pass whose pair operators could differ
                    since[l] = 0, power[l] = 1, snapped[l] = 0, off[l] = 0;
                if (stopIn[l] >= 0) {
                    if (--stopIn[l] == 0) { home[counter * kLanes + l] += bonus[l]; save(l); continue; }
                } else if (!off[l]) {
                    bool snapNow = !snapped[l];
                    if (snapped[l]) {
                        ++since[l];
                        if (same[l]) {
                            off[l] = 1;  // one skip: what is left after it is shorter than a period
                            const uint32_t per = since[l], m = (left[l] - 1) / per;
                            const double c = home[counter * kLanes + l], D = c - count[l];
                            if (m != 0 && D == std::trunc(D) && c == std::trunc(c) &&
                                std::fabs(c) + double(m) * std::fabs(D) < 9007199254740992.0) {
                                // the remaining passes after the skipped periods still run; then the counter
                                // takes what the periods add
                                stopIn[l] = int32_t(left[l] - 1 - m * per);
                                bonus[l] = double(m) * D;
                                if (stopIn[l] == 0) { home[counter * kLanes + l] += bonus[l]; save(l); continue; }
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
        // finished lanes take the next points, or the last lanes in use
        for (int l = 0; l < na; ++l) {
            if (!done[l]) continue;
            if (next < n) { load(l); continue; }
            while (na > l + 1 && done[na - 1]) --na;
            if (na > l + 1) {
                move(l, na - 1);
                done[l] = 0;
            }
            --na;
        }
    }
}

namespace {

// One round on kChunk 16-bit lanes in wrapping arithmetic: a = ((b * (sq ? b : c) + k) op a) & mask, op + or xor.
template <bool Sq, bool Xr>
inline void lowRoundT(uint16_t* a, const uint16_t* b, uint16_t mask, uint16_t k, uint16_t c) {
    constexpr int kChunk = 256;
#if defined(__ARM_NEON) || defined(__aarch64__)
    const uint16x8_t vm = vdupq_n_u16(mask), vk = vdupq_n_u16(k), vc = vdupq_n_u16(c);
    for (int l = 0; l < kChunk; l += 8) {
        const uint16x8_t vb = vld1q_u16(b + l), va = vld1q_u16(a + l);
        const uint16x8_t t = vaddq_u16(vmulq_u16(vb, Sq ? vb : vc), vk);
        vst1q_u16(a + l, vandq_u16(Xr ? veorq_u16(t, va) : vaddq_u16(t, va), vm));
    }
#elif defined(__SSE2__) || defined(_M_X64)
    const __m128i vm = _mm_set1_epi16(short(mask)), vk = _mm_set1_epi16(short(k)), vc = _mm_set1_epi16(short(c));
    for (int l = 0; l < kChunk; l += 8) {
        const __m128i vb = _mm_load_si128(reinterpret_cast<const __m128i*>(b + l));
        const __m128i va = _mm_load_si128(reinterpret_cast<const __m128i*>(a + l));
        const __m128i t = _mm_add_epi16(_mm_mullo_epi16(vb, Sq ? vb : vc), vk);
        _mm_store_si128(reinterpret_cast<__m128i*>(a + l), _mm_and_si128(Xr ? _mm_xor_si128(t, va) : _mm_add_epi16(t, va), vm));
    }
#else
    for (int l = 0; l < kChunk; ++l) {
        const uint32_t t = uint32_t(b[l]) * (Sq ? b[l] : c) + k;
        a[l] = uint16_t((Xr ? (t ^ a[l]) : (t + a[l])) & mask);
    }
#endif
}

inline void lowRound(uint16_t* a, const uint16_t* b, uint16_t mask, uint16_t k, uint16_t c, bool sq, bool xr) {
    if (sq) xr ? lowRoundT<true, true>(a, b, mask, k, c) : lowRoundT<true, false>(a, b, mask, k, c);
    else xr ? lowRoundT<false, true>(a, b, mask, k, c) : lowRoundT<false, false>(a, b, mask, k, c);
}

// Rounds from .. to - 1 of ch (a stretch of Chain::low) on m lanes of x and y, which take the values after it;
// returns to.
uint32_t runLow(const Chain& ch, uint32_t from, uint32_t to, int32_t*& x, int32_t*& y, int m) {
    constexpr int kChunk = 256;
    alignas(64) uint16_t v[2][kChunk] = {};
    for (int l = 0; l < m; ++l) v[0][l] = uint16_t(x[l]), v[1][l] = uint16_t(y[l]);
    int xr = 0;  // the row holding x: round i writes z over it
    for (uint32_t i = from; i < to; ++i) {
        const Round& r = ch.rounds[i];
        uint16_t* a = v[xr];
        const uint16_t* b = v[xr ^ 1];
        const uint16_t mask = uint16_t(r.m - 1), k = uint16_t(r.k), c = uint16_t(r.op.imm);
        const bool sq = r.op.kind == intloop::kSqr;
        lowRound(a, b, mask, k, c, sq, r.xr);
        xr ^= 1;
    }
    for (int l = 0; l < m; ++l) x[l] = v[xr][l], y[l] = v[xr ^ 1][l];
    return to;
}

}  // namespace

void FastCalc::runChain(const Chain& ch, std::vector<double>& P, int width, int n) const {
    constexpr int kChunk = 256;
    alignas(64) int32_t buf[3][kChunk];
    for (int i0 = 0; i0 < n; i0 += kChunk) {
        const int m = std::min(kChunk, n - i0);
        int32_t* x = buf[0];
        int32_t* y = buf[1];
        int32_t* t = buf[2];
        for (int l = 0; l < m; ++l) {
            x[l] = int32_t(P[size_t(i0 + l) * size_t(width)]);
            y[l] = int32_t(P[size_t(i0 + l) * size_t(width) + 1]);
        }
        size_t lowAt = 0;
        for (size_t ri = 0; ri < ch.rounds.size(); ++ri) {
            if (lowAt < ch.low.size() && ch.low[lowAt].first == ri) {
                const uint32_t to = ch.low[lowAt++].second;
                ri = runLow(ch, uint32_t(ri), to, x, y, m) - 1;
                continue;
            }
            const Round& r = ch.rounds[ri];
            if (!r.xr) {
                r.fn(r.op, x, y, y, x, r.k, m);  // z into x's buffer
            } else {
                r.fn(r.op, t, y, y, y, r.k, m);
                if ((r.m & (r.m - 1)) == 0) {
                    const int32_t mask = r.m - 1;
                    for (int l = 0; l < m; ++l) x[l] = (t[l] ^ x[l]) & mask;
                } else {
                    for (int l = 0; l < m; ++l) x[l] = (t[l] ^ x[l]) % r.m;
                }
            }
            std::swap(x, y);  // (x, y) -> (y, z)
        }
        for (int l = 0; l < m; ++l) {
            P[size_t(i0 + l) * size_t(width)] = double(x[l]);
            P[size_t(i0 + l) * size_t(width) + 1] = double(y[l]);
        }
    }
}

void FastCalc::evalBatchD(const double* in, float* out, int n) const {
    if (n <= 0) return;
    auto& W = perThread<Work>([] {});
    W.R.resize(size_t(regs) * kLanes);
    double* R = W.R.data();
    for (size_t c = 0; c < consts.size(); ++c) std::fill(R + c * kLanes, R + (c + 1) * kLanes, consts[c]);
    const int width = maxDepth;
    std::vector<double>& P = W.P;
    P.resize(size_t(n) * size_t(width));
    for (int i = 0; i < n; ++i) clipIn(in + size_t(i) * size_t(nIn), P.data() + size_t(i) * size_t(width));
    const int nc = int(consts.size());
    int depth = nIn;
    for (const Item& it : items) {
        if (it.loop) {
            runLoop(it.L, R, P, width, n);
        } else if (it.chain) {
            runChain(it.ch, P, width, n);
        } else {
            for (int i0 = 0; i0 < n; i0 += kLanes) {
                const int na = std::min(kLanes, n - i0);
                for (int k = 0; k < it.inDepth; ++k) {
                    double* r = R + size_t(nc + k) * kLanes;
                    for (int l = 0; l < kLanes; ++l) r[l] = P[size_t(i0 + std::min(l, na - 1)) * size_t(width) + size_t(k)];
                }
                uint64_t taint = 0;
                runTape(it.seg, R, na, nullptr, nullptr, taint);
                for (int k = 0; k < it.outDepth; ++k) {
                    const double* r = R + size_t(it.outRegs[size_t(k)]) * kLanes;
                    for (int l = 0; l < na; ++l) P[size_t(i0 + l) * size_t(width) + size_t(k)] = r[l];
                }
            }
        }
        depth = it.outDepth;
    }
    for (int i = 0; i < n; ++i) {
        float* o = out + size_t(i) * size_t(nOut);
        const double* s = P.data() + size_t(i) * size_t(width);
        for (int k = 0; k < nOut; ++k) o[k] = float(s[depth - nOut + k]);
        clipOut(o);
    }
}

}  // namespace

std::unique_ptr<PdfFunction> fastCalculator(Document& doc, const Obj& o0, std::unique_ptr<PdfFunction> general,
                                            uint32_t paths) {
    if (!general) return general;
    const Obj o = doc.resolve(o0);
    if (o.t != ObjType::Strm) return general;
    const Obj* ft = o.s->dict->get("FunctionType");
    if (!ft || doc.resolve(*ft).num(-1) != 4) return general;
    auto f = std::make_unique<FastCalc>();
    f->paths = paths;
    if (!f->init(doc, o, general)) return general;
    f->general = std::move(general);
    return f;
}

}  // namespace leyenda
