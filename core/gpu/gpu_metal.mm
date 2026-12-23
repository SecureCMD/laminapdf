// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Metal backend: one fixed compute shader, specialised per loop shape with function constants.
#include "gpu/gpu.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

namespace leyenda::gpu {
namespace {

constexpr int kSteps = 4, kSlots = 16, kState = 8, kFixed = 4, kNext = 8;

const char* kSource = R"MSL(
#include <metal_stdlib>
using namespace metal;
constant int NI [[function_constant(0)]];
constant int NS [[function_constant(1)]];
constant int NF [[function_constant(2)]];
constant int NN [[function_constant(3)]];
#define STEPC(i, base) \
    constant int K##i [[function_constant(base + 0)]]; constant int MD##i [[function_constant(base + 1)]]; \
    constant int C##i [[function_constant(base + 2)]]; constant int A##i [[function_constant(base + 3)]]; \
    constant int B##i [[function_constant(base + 4)]]; constant int CS##i [[function_constant(base + 5)]]; \
    constant int D##i [[function_constant(base + 6)]]; constant int KEY##i [[function_constant(base + 7)]];
STEPC(0, 10) STEPC(1, 20) STEPC(2, 30) STEPC(3, 40)
#define SLOTC(name, i, base) constant int name##i [[function_constant(base + i)]];
SLOTC(SS, 0, 50) SLOTC(SS, 1, 50) SLOTC(SS, 2, 50) SLOTC(SS, 3, 50) SLOTC(SS, 4, 50) SLOTC(SS, 5, 50) SLOTC(SS, 6, 50) SLOTC(SS, 7, 50)
SLOTC(FS, 0, 60) SLOTC(FS, 1, 60) SLOTC(FS, 2, 60) SLOTC(FS, 3, 60)
SLOTC(NT, 0, 70) SLOTC(NT, 1, 70) SLOTC(NT, 2, 70) SLOTC(NT, 3, 70) SLOTC(NT, 4, 70) SLOTC(NT, 5, 70) SLOTC(NT, 6, 70) SLOTC(NT, 7, 70)
SLOTC(NFR, 0, 80) SLOTC(NFR, 1, 80) SLOTC(NFR, 2, 80) SLOTC(NFR, 3, 80) SLOTC(NFR, 4, 80) SLOTC(NFR, 5, 80) SLOTC(NFR, 6, 80) SLOTC(NFR, 7, 80)

struct StepU { int imm, m, magic, keyAt, add; };

inline int quot(int x, int k) {  // floor(x * k / 2^31), x, k >= 0
    const uint lo = uint(x) * uint(k);
    return int((uint(mulhi(x, k)) << 1) | (lo >> 31));
}
inline int reduce(int x, int m, int k, int md) {
    if (md == 3) {
        const int sg = x >> 31, ax = abs(x);
        int r = ax - quot(ax, k) * m;
        r = int(min(uint(r), uint(r - m)));
        return (r ^ sg) - sg;
    }
    int r = x - quot(x, k) * m;
    if (md == 2) r = int(min(uint(r), uint(r - m)));
    return r;
}

#define STEP(i) if (NI > i) { \
    int x; const int av = s[A##i]; \
    switch (K##i) { \
        case 0: x = U[i].imm; break; \
        case 1: x = av; break; \
        case 2: x = int(uint(av) * uint(s[B##i])); break; \
        case 3: x = int(uint(av) * uint(av)); break; \
        case 4: x = int(uint(av) * uint(U[i].imm)); break; \
        case 5: x = int(uint(av) + uint(s[B##i])); break; \
        case 6: x = int(uint(av) - uint(s[B##i])); break; \
        case 7: x = int(0u - uint(av)); break; \
        default: x = av < 0 ? int(0u - uint(av)) : av; break; \
    } \
    if (C##i) x = int(uint(x) + uint(s[CS##i])); \
    if (KEY##i) x = int(uint(x) + uint(keys[U[i].keyAt + int(p)])); \
    x = int(uint(x) + uint(U[i].add)); \
    if (MD##i != 0) x = reduce(x, U[i].m, U[i].magic, MD##i); \
    s[D##i] = x; }
#define LOAD(k) if (NS > k) s[SS##k] = st[k * n + gid];
#define STORE(k) if (NS > k) st[k * n + gid] = s[SS##k];
#define FIX(k) if (NF > k) s[FS##k] = fixedv[k];
#define TAKE(k) if (NN > k) t[k] = s[NFR##k];
#define PUT(k) if (NN > k) s[NT##k] = t[k];

kernel void intloop(device int* st [[buffer(0)]], constant StepU* U [[buffer(1)]], device const int* keys [[buffer(2)]],
                    constant int* fixedv [[buffer(3)]], constant uint* dims [[buffer(4)]],
                    uint gid [[thread_position_in_grid]]) {
    const uint n = dims[0], passes = dims[1];
    if (gid >= n) return;
    int s[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    int t[8];
    LOAD(0) LOAD(1) LOAD(2) LOAD(3) LOAD(4) LOAD(5) LOAD(6) LOAD(7)
    FIX(0) FIX(1) FIX(2) FIX(3)
    for (uint p = 0; p < passes; ++p) {
        STEP(0) STEP(1) STEP(2) STEP(3)
        TAKE(0) TAKE(1) TAKE(2) TAKE(3) TAKE(4) TAKE(5) TAKE(6) TAKE(7)
        PUT(0) PUT(1) PUT(2) PUT(3) PUT(4) PUT(5) PUT(6) PUT(7)
    }
    STORE(0) STORE(1) STORE(2) STORE(3) STORE(4) STORE(5) STORE(6) STORE(7)
}
)MSL";

struct StepU {
    int32_t imm, m, magic, keyAt, add;
};

struct Device {
    std::mutex mu;  // one job at a time; guards the caches below
    id<MTLDevice> dev = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLLibrary> lib = nil;
    std::map<std::string, id<MTLComputePipelineState>> pipes;
    id<MTLBuffer> keyBuf = nil;  // the keys of the last loop, and a copy to compare with
    std::vector<int32_t> keys;
    bool ok = false;
};

std::atomic<bool> gEnabled{true};

Device& device() {
    static Device d;
    static std::once_flag once;
    std::call_once(once, [] {
        @autoreleasepool {
            d.dev = MTLCreateSystemDefaultDevice();
            if (!d.dev) return;
            d.queue = [d.dev newCommandQueue];
            NSError* err = nil;
            d.lib = [d.dev newLibraryWithSource:@(kSource) options:nil error:&err];
            d.ok = d.queue && d.lib;
        }
    });
    return d;
}

}  // namespace

bool available() {
    if (!gEnabled.load(std::memory_order_relaxed)) return false;
    static const bool has = [] {
        @autoreleasepool {
            id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
            return dev != nil;
        }
    }();
    return has;
}

void setEnabled(bool on) { gEnabled.store(on, std::memory_order_relaxed); }

bool runIntLoop(const IntLoop& L, int32_t* st, size_t n) {
    if (!available() || n == 0 || n > (1u << 30) || L.steps.size() > kSteps || L.state.size() > kState ||
        L.fixed.size() > kFixed || L.next.size() > kNext || L.state.empty())
        return false;
    for (const IntStep& s : L.steps) {
        if (s.d >= kSlots || s.a >= kSlots || s.b >= kSlots || s.c >= kSlots) return false;
        if (s.keyAt >= 0 && (size_t(s.keyAt) + L.passes > L.nkeys)) return false;
    }
    for (uint16_t s : L.state) if (s >= kSlots) return false;
    for (const auto& f : L.fixed) if (f.first >= kSlots) return false;
    for (const auto& x : L.next) if (x.first >= kSlots || x.second >= kSlots) return false;
    Device& D = device();
    if (!D.ok) return false;
    std::lock_guard<std::mutex> lk(D.mu);
    @autoreleasepool {
        // The specialisation: the loop's shape, every constant given (unused ones 0).
        int32_t cv[90] = {};
        cv[0] = int32_t(L.steps.size()), cv[1] = int32_t(L.state.size()), cv[2] = int32_t(L.fixed.size()),
        cv[3] = int32_t(L.next.size());
        for (size_t i = 0; i < L.steps.size(); ++i) {
            const IntStep& s = L.steps[i];
            int32_t* c = cv + 10 + 10 * i;
            c[0] = s.op.kind, c[1] = s.op.mod, c[2] = s.op.c, c[3] = s.a, c[4] = s.b, c[5] = s.c, c[6] = s.d, c[7] = s.keyAt >= 0;
        }
        for (size_t k = 0; k < L.state.size(); ++k) cv[50 + k] = L.state[k];
        for (size_t k = 0; k < L.fixed.size(); ++k) cv[60 + k] = L.fixed[k].first;
        for (size_t k = 0; k < L.next.size(); ++k) cv[70 + k] = L.next[k].first, cv[80 + k] = L.next[k].second;
        const std::string key(reinterpret_cast<const char*>(cv), sizeof cv);
        id<MTLComputePipelineState> ps = nil;
        if (auto it = D.pipes.find(key); it != D.pipes.end()) {
            ps = it->second;
        } else {
            MTLFunctionConstantValues* vals = [MTLFunctionConstantValues new];
            auto set = [&](int at) { [vals setConstantValue:&cv[at] type:MTLDataTypeInt atIndex:NSUInteger(at)]; };
            for (int i = 0; i < 4; ++i) set(i);
            for (int i = 0; i < kSteps; ++i)
                for (int j = 0; j < 8; ++j) set(10 + 10 * i + j);
            for (int k = 0; k < kState; ++k) set(50 + k);
            for (int k = 0; k < kFixed; ++k) set(60 + k);
            for (int k = 0; k < kNext; ++k) set(70 + k), set(80 + k);
            NSError* err = nil;
            id<MTLFunction> fn = [D.lib newFunctionWithName:@"intloop" constantValues:vals error:&err];
            if (!fn) return false;
            ps = [D.dev newComputePipelineStateWithFunction:fn error:&err];
            if (!ps) return false;
            D.pipes.emplace(key, ps);
        }
        if (!D.keyBuf || D.keys.size() != L.nkeys ||
            (L.nkeys && std::memcmp(D.keys.data(), L.keys, L.nkeys * sizeof(int32_t)) != 0)) {
            D.keys.assign(L.keys, L.keys + L.nkeys);
            D.keyBuf = L.nkeys ? [D.dev newBufferWithBytes:L.keys length:L.nkeys * sizeof(int32_t) options:MTLResourceStorageModeShared]
                               : [D.dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        }
        const size_t bytes = L.state.size() * n * sizeof(int32_t);
        id<MTLBuffer> sb = [D.dev newBufferWithBytes:st length:bytes options:MTLResourceStorageModeShared];
        StepU u[kSteps] = {};
        for (size_t i = 0; i < L.steps.size(); ++i) {
            const IntStep& s = L.steps[i];
            u[i] = {s.op.imm, s.op.m, s.op.magic, s.keyAt < 0 ? 0 : s.keyAt, s.add};
        }
        int32_t fv[kFixed] = {};
        for (size_t k = 0; k < L.fixed.size(); ++k) fv[k] = L.fixed[k].second;
        const uint32_t dims[2] = {uint32_t(n), L.passes};
        if (!sb || !D.keyBuf) return false;
        id<MTLCommandBuffer> cb = [D.queue commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:ps];
        [e setBuffer:sb offset:0 atIndex:0];
        [e setBytes:u length:sizeof u atIndex:1];
        [e setBuffer:D.keyBuf offset:0 atIndex:2];
        [e setBytes:fv length:sizeof fv atIndex:3];
        [e setBytes:dims length:sizeof dims atIndex:4];
        const NSUInteger tg = std::min<NSUInteger>(ps.maxTotalThreadsPerThreadgroup, 256);
        [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return false;
        std::memcpy(st, sb.contents, bytes);
    }
    return true;
}

}  // namespace leyenda::gpu
