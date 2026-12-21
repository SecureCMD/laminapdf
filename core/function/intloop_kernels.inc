// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The integer loop kernel over a vector type V, included in an unnamed namespace by each level's build.
// V provides T, W (lanes), load, store, dup, add, sub, mul, neg, abs, eor, mulhi (floor(x * k / 2^31) for
// x, k >= 0), minu (unsigned minimum) and sign (0 or -1 per lane).

struct S1 {  // one lane: the portable reference, and every build's tail
    using T = int32_t;
    static constexpr int W = 1;
    static T load(const int32_t* p) { return *p; }
    static void store(int32_t* p, T v) { *p = v; }
    static T dup(int32_t v) { return v; }
    static T add(T a, T b) { return int32_t(uint32_t(a) + uint32_t(b)); }
    static T sub(T a, T b) { return int32_t(uint32_t(a) - uint32_t(b)); }
    static T mul(T a, T b) { return int32_t(uint32_t(a) * uint32_t(b)); }
    static T neg(T a) { return int32_t(0u - uint32_t(a)); }
    static T abs(T a) { return a < 0 ? neg(a) : a; }
    static T eor(T a, T b) { return a ^ b; }
    static T mulhi(T x, T k) { return int32_t((int64_t(x) * int64_t(k)) >> 31); }
    static T minu(T a, T b) { return uint32_t(a) < uint32_t(b) ? a : b; }
    static T sign(T a) { return a < 0 ? -1 : 0; }
};

// x reduced modulo m (k = floor(2^31 / m)), as Md says.
template <class V, Mod Md>
inline typename V::T reduce(typename V::T x, typename V::T m, typename V::T k) {
    if constexpr (Md == kSigned) {
        const typename V::T s = V::sign(x), ax = V::abs(x);
        typename V::T r = V::sub(ax, V::mul(V::mulhi(ax, k), m));
        r = V::minu(r, V::sub(r, m));
        return V::sub(V::eor(r, s), s);  // the sign of x
    } else {
        typename V::T r = V::sub(x, V::mul(V::mulhi(x, k), m));
        if constexpr (Md == kExact) r = V::minu(r, V::sub(r, m));
        return r;
    }
}

template <class V, Kind K, bool C, Mod Md>
inline typename V::T lane(const Op& o, int i, const int32_t* a, const int32_t* b, const int32_t* c, typename V::T vs,
                          typename V::T vi, typename V::T vm, typename V::T vk) {
    typename V::T x;
    if constexpr (K == kLoad) x = vi;
    else if constexpr (K == kCopy) x = V::load(a + i);
    else if constexpr (K == kMul) x = V::mul(V::load(a + i), V::load(b + i));
    else if constexpr (K == kSqr) {
        const typename V::T v = V::load(a + i);
        x = V::mul(v, v);
    }
    else if constexpr (K == kMulK) x = V::mul(V::load(a + i), vi);
    else if constexpr (K == kAdd) x = V::add(V::load(a + i), V::load(b + i));
    else if constexpr (K == kSub) x = V::sub(V::load(a + i), V::load(b + i));
    else if constexpr (K == kNeg) x = V::neg(V::load(a + i));
    else x = V::abs(V::load(a + i));
    if constexpr (C) x = V::add(x, V::load(c + i));
    x = V::add(x, vs);
    if constexpr (Md != kNone) x = reduce<V, Md>(x, vm, vk);
    (void)o;
    return x;
}

template <class V, Kind K, bool C, Mod Md>
void loop(const Op& o, int32_t* d, const int32_t* a, const int32_t* b, const int32_t* c, int32_t s, int n) {
    int i = 0;
    if constexpr (V::W > 1) {
        const typename V::T vs = V::dup(s), vi = V::dup(o.imm), vm = V::dup(o.m), vk = V::dup(o.magic);
        for (; i + 4 * V::W <= n; i += 4 * V::W) {
            const typename V::T x0 = lane<V, K, C, Md>(o, i, a, b, c, vs, vi, vm, vk);
            const typename V::T x1 = lane<V, K, C, Md>(o, i + V::W, a, b, c, vs, vi, vm, vk);
            const typename V::T x2 = lane<V, K, C, Md>(o, i + 2 * V::W, a, b, c, vs, vi, vm, vk);
            const typename V::T x3 = lane<V, K, C, Md>(o, i + 3 * V::W, a, b, c, vs, vi, vm, vk);
            V::store(d + i, x0);
            V::store(d + i + V::W, x1);
            V::store(d + i + 2 * V::W, x2);
            V::store(d + i + 3 * V::W, x3);
        }
        for (; i + V::W <= n; i += V::W) V::store(d + i, lane<V, K, C, Md>(o, i, a, b, c, vs, vi, vm, vk));
    }
    for (; i < n; ++i) d[i] = lane<S1, K, C, Md>(o, i, a, b, c, s, o.imm, o.m, o.magic);
}

template <class V, Kind K, bool C>
Loop byMod(Mod md) {
    switch (md) {
        case kNone: return &loop<V, K, C, kNone>;
        case kLazy: return &loop<V, K, C, kLazy>;
        case kExact: return &loop<V, K, C, kExact>;
        case kSigned: return &loop<V, K, C, kSigned>;
    }
    return nullptr;
}

template <class V>
Loop select(const Op& o) {
    switch (o.kind) {
        case kLoad: return byMod<V, kLoad, false>(o.mod);
        case kCopy: return byMod<V, kCopy, false>(o.mod);
        case kMul: return o.c ? byMod<V, kMul, true>(o.mod) : byMod<V, kMul, false>(o.mod);
        case kSqr: return o.c ? byMod<V, kSqr, true>(o.mod) : byMod<V, kSqr, false>(o.mod);
        case kMulK: return o.c ? byMod<V, kMulK, true>(o.mod) : byMod<V, kMulK, false>(o.mod);
        case kAdd: return byMod<V, kAdd, false>(o.mod);
        case kSub: return byMod<V, kSub, false>(o.mod);
        case kNeg: return byMod<V, kNeg, false>(o.mod);
        case kAbs: return byMod<V, kAbs, false>(o.mod);
    }
    return nullptr;
}
