// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#include "check.h"

namespace leyenda::test {

std::vector<Case>& registry() {
    static std::vector<Case> r;
    return r;
}

namespace {
int g_failures = 0;
}

namespace {
std::string dirOf(const char* variable, const char* built, const char* local) {
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)  // getenv: read once, before any test runs
#endif
    const char* v = std::getenv(variable);
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    if (v && *v) return v;
    std::error_code ec;
    return std::filesystem::is_directory(built, ec) ? built : local;
}
}  // namespace

const char* fontDir() {
    static const std::string d = dirOf("LEYENDA_TEST_FONT_DIR", LEYENDA_TEST_FONT_DIR_BUILT, "fonts");
    return d.c_str();
}
const char* tmpDir() {
    static const std::string d = dirOf("LEYENDA_TEST_TMP_DIR", LEYENDA_TEST_TMP_DIR_BUILT, ".");
    return d.c_str();
}

void fail(const char* file, int line, const std::string& what) {
    ++g_failures;
    std::fprintf(stderr, "%s:%d: failed: %s\n", file, line, what.c_str());
}

}  // namespace leyenda::test

int main(int argc, char** argv) {
    using namespace leyenda::test;
    const char* filter = argc > 1 ? argv[1] : nullptr;
    // LEYENDA_TEST_SHARD=i/n: only the cases whose index is i modulo n (n processes run the suite in parallel).
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
    const char* shard = std::getenv("LEYENDA_TEST_SHARD");
    const bool verbose = std::getenv("LEYENDA_TEST_VERBOSE") != nullptr;  // each case named before it runs
    unsigned si = 0, sn = 1;
    if (shard && std::sscanf(shard, "%u/%u", &si, &sn) != 2) si = 0, sn = 1;
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    if (sn == 0 || si >= sn) si = 0, sn = 1;
    int run = 0, failedCases = 0;
    unsigned index = 0;
    for (auto& c : registry()) {
        if (index++ % sn != si) continue;
        if (filter && !std::strstr(c.name, filter)) continue;
        if (verbose) std::fprintf(stderr, "RUN %s\n", c.name);
        int before = g_failures;
        c.fn();
        ++run;
        if (g_failures != before) {
            ++failedCases;
            std::fprintf(stderr, "FAIL %s\n", c.name);
        }
    }
    std::printf("%d test cases, %d failed\n", run, failedCases);
    return failedCases ? 1 : 0;
}
