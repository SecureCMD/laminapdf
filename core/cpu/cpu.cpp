// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "cpu/cpu.h"

#include <array>
#include <atomic>

#include <cstdio>
#include <cstring>

#if defined(LEYENDA_CPU_X86) && defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#elif defined(LEYENDA_CPU_X86)
#include <cpuid.h>
#endif
#if (defined(LEYENDA_CPU_ARM64) || defined(LEYENDA_CPU_ARM32)) && defined(__linux__)
#include <sys/auxv.h>
#define LEYENDA_CPU_AUXV 1
#endif
#if defined(LEYENDA_CPU_ARM64) && defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace leyenda::cpu {
namespace {

#if defined(LEYENDA_CPU_X86)
// CPUID leaf and subleaf into r = {eax, ebx, ecx, edx}; false when the CPU has no such leaf.
bool cpuid(unsigned leaf, unsigned sub, unsigned r[4]) {
#if defined(_MSC_VER) && !defined(__clang__)
    int v[4];
    __cpuid(v, int(leaf & 0x80000000u));
    if (unsigned(v[0]) < leaf) return false;
    __cpuidex(v, int(leaf), int(sub));
    for (int i = 0; i < 4; ++i) r[i] = unsigned(v[i]);
    return true;
#else
    return __get_cpuid_count(leaf, sub, &r[0], &r[1], &r[2], &r[3]) != 0;
#endif
}

// The low half of XCR0: the register state the OS saves on a context switch.
unsigned xcr0() {
#if defined(_MSC_VER) && !defined(__clang__)
    return unsigned(_xgetbv(0));
#else
    unsigned lo = 0, hi = 0;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return lo;
#endif
}
#endif

#if defined(LEYENDA_CPU_ARM64) && defined(__APPLE__)
bool sysctlFlag(const char* name) {
    int v = 0;
    size_t n = sizeof v;
    return sysctlbyname(name, &v, &n, nullptr, 0) == 0 && v != 0;
}
#endif

#if defined(LEYENDA_CPU_ARM64) && defined(__linux__)
// The part number of the first core's main ID register, as the kernel shows it (0 when it does not).
unsigned armPartNumber() {
    std::FILE* f = std::fopen("/sys/devices/system/cpu/cpu0/regs/identification/midr_el1", "r");
    if (!f) return 0;
    unsigned long long midr = 0;
    const int got = std::fscanf(f, "%llx", &midr);
    std::fclose(f);
    return got == 1 ? unsigned(midr >> 4 & 0xfff) : 0;
}
#endif

Features detect() {
    Features f;
#if defined(LEYENDA_CPU_ARM64)
    f.neon = true;  // part of the arm64 baseline
#if defined(__APPLE__)
    f.rdm = sysctlFlag("hw.optional.arm.FEAT_RDM");
    f.dotprod = sysctlFlag("hw.optional.arm.FEAT_DotProd");
    f.fp16 = sysctlFlag("hw.optional.arm.FEAT_FP16");
    f.i8mm = sysctlFlag("hw.optional.arm.FEAT_I8MM");
    f.armAes = sysctlFlag("hw.optional.arm.FEAT_AES");
    f.armSha2 = sysctlFlag("hw.optional.arm.FEAT_SHA256");
    f.crc32 = sysctlFlag("hw.optional.armv8_crc32");
#elif defined(LEYENDA_CPU_AUXV)
    // Linux and Android arm64 hwcap bits (asm/hwcap.h), spelled out for old headers.
    const unsigned long h = getauxval(AT_HWCAP), h2 = getauxval(AT_HWCAP2);
    f.armAes = h >> 3 & 1;
    f.armSha2 = h >> 6 & 1;
    f.crc32 = h >> 7 & 1;
    f.fp16 = h >> 10 & 1;  // asimdhp
    f.rdm = h >> 12 & 1;
    f.dotprod = h >> 20 & 1;
    f.sve = h >> 22 & 1;
    f.sve2 = h2 >> 1 & 1;
    f.i8mm = h2 >> 13 & 1;
    f.armPart = armPartNumber();
#endif
#elif defined(LEYENDA_CPU_ARM32)
#if defined(LEYENDA_CPU_AUXV)
    const unsigned long h = getauxval(AT_HWCAP), h2 = getauxval(AT_HWCAP2);
    f.neon = h >> 12 & 1;  // HWCAP_NEON
    f.armAes = h2 & 1;
    f.armSha2 = h2 >> 3 & 1;
    f.crc32 = h2 >> 4 & 1;
#endif
#elif defined(LEYENDA_CPU_X86)
    unsigned r[4] = {};
    if (cpuid(0, 0, r)) {
        std::memcpy(f.vendor, &r[1], 4);
        std::memcpy(f.vendor + 4, &r[3], 4);
        std::memcpy(f.vendor + 8, &r[2], 4);
    }
    if (cpuid(1, 0, r)) {
        const unsigned a = r[0], c = r[2];
        const int base = int(a >> 8 & 0xf);
        f.family = base == 0xf ? base + int(a >> 20 & 0xff) : base;
        f.model = (base == 0x6 || base == 0xf) ? int((a >> 16 & 0xf) << 4 | (a >> 4 & 0xf)) : int(a >> 4 & 0xf);
        f.ssse3 = c >> 9 & 1;
        f.sse41 = c >> 19 & 1;
        f.aes = c >> 25 & 1;
        // AVX state must be enabled by the OS (OSXSAVE, then XCR0 bits 1 and 2; 5 to 7 for AVX-512).
        const bool osxsave = c >> 27 & 1, avx = c >> 28 & 1;
        const unsigned x = (osxsave && avx) ? xcr0() : 0;
        const bool ymm = (x & 6) == 6, zmm = ymm && (x & 0xe0) == 0xe0;
        f.fma = ymm && (c >> 12 & 1);
        unsigned l7[4] = {};
        if (cpuid(7, 0, l7)) {
            const unsigned b = l7[1], c7 = l7[2];
            f.avx2 = ymm && (b >> 5 & 1);
            f.bmi2 = b >> 8 & 1;
            f.sha = b >> 29 & 1;
            // F 16, DQ 17, CD 28, BW 30, VL 31
            f.avx512 = zmm && (b >> 16 & 1) && (b >> 17 & 1) && (b >> 28 & 1) && (b >> 30 & 1) && (b >> 31 & 1);
            f.vnni = f.avx512 && (c7 >> 11 & 1);
            unsigned l71[4] = {};
            if (!f.vnni && ymm && cpuid(7, 1, l71)) f.vnni = l71[0] >> 4 & 1;  // AVX-VNNI
        }
    }
#endif
    return f;
}

std::atomic<int> gLimit{kTop};

// Per-model caps, from measurements on the machines named in each entry's comment. Empty until a higher build is
// measured slower than a lower one on some model; each kernel's own build is otherwise always the best one.
constexpr std::array<ModelCap, 0> kModelCaps{};

}  // namespace

const Features& features() {
    static const Features f = detect();
    return f;
}

bool supports(Level l) {
    const Features& f = features();
    switch (l) {
        case kScalar: return true;
        case kNeon: return f.neon;
        case kSse41: return f.sse41;
        case kAvx2: return f.avx2 && f.sse41;
        case kAvx512: return f.avx512 && f.avx2 && f.sse41;
    }
    return false;
}

std::string describe(const Features& f) {
    std::string s;
    auto add = [&](bool on, const char* name) {
        if (!on) return;
        if (!s.empty()) s += ' ';
        s += name;
    };
    add(f.neon, "neon"); add(f.rdm, "rdm"); add(f.dotprod, "dotprod"); add(f.fp16, "fp16"); add(f.i8mm, "i8mm");
    add(f.sve, "sve"); add(f.sve2, "sve2"); add(f.armAes, "aes"); add(f.armSha2, "sha2"); add(f.crc32, "crc32");
    add(f.ssse3, "ssse3"); add(f.sse41, "sse4.1"); add(f.avx2, "avx2"); add(f.fma, "fma"); add(f.bmi2, "bmi2");
    add(f.avx512, "avx512"); add(f.vnni, "vnni"); add(f.aes, "aes-ni"); add(f.sha, "sha-ni");
    char id[64] = "";
    if (f.vendor[0]) std::snprintf(id, sizeof id, " (%s family %d model %d)", f.vendor, f.family, f.model);
    else if (f.armPart) std::snprintf(id, sizeof id, " (part 0x%03x)", f.armPart);
    return (s.empty() ? std::string("portable") : s) + id;
}

Level capFor(const Features& f, Kernel k, std::span<const ModelCap> table) {
    Level cap = kTop;
    for (const ModelCap& m : table) {
        if (m.kernel != k) continue;
        const bool arm = std::strcmp(m.vendor, "ARM") == 0;
        const bool hit = arm ? (f.armPart != 0 && int(f.armPart) >= m.modelLo && int(f.armPart) <= m.modelHi)
                             : (std::strcmp(m.vendor, f.vendor) == 0 && m.family == f.family &&
                                f.model >= m.modelLo && f.model <= m.modelHi);
        if (hit && m.max < cap) cap = m.max;
    }
    return cap;
}

Level ceiling(Kernel k) {
    static const Level kCap[3] = {capFor(features(), Kernel::kRaster, kModelCaps),
                                  capFor(features(), Kernel::kInflateCopy, kModelCaps),
                                  capFor(features(), Kernel::kIntloop, kModelCaps)};
    const Level c = kCap[int(k)], l = limit();
    return c < l ? c : l;
}

void setLimit(Level l) { gLimit.store(int(l), std::memory_order_relaxed); }
Level limit() { return Level(gLimit.load(std::memory_order_relaxed)); }

}  // namespace leyenda::cpu
