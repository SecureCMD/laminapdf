// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <cstring>

#include "check.h"

namespace leyenda::test {

std::vector<Case>& registry() {
    static std::vector<Case> r;
    return r;
}

namespace {
int g_failures = 0;
}

void fail(const char* file, int line, const std::string& what) {
    ++g_failures;
    std::fprintf(stderr, "%s:%d: failed: %s\n", file, line, what.c_str());
}

}  // namespace leyenda::test

int main(int argc, char** argv) {
    using namespace leyenda::test;
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int run = 0, failedCases = 0;
    for (auto& c : registry()) {
        if (filter && !std::strstr(c.name, filter)) continue;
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
