// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Minimal self-registering test harness: no third-party dependency.
#pragma once
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace leyenda::test {

struct Case {
    const char* name;
    std::function<void()> fn;
};
std::vector<Case>& registry();
void fail(const char* file, int line, const std::string& what);

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, std::move(fn)}); }
};

}  // namespace leyenda::test

#define LEYENDA_CAT2(a, b) a##b
#define LEYENDA_CAT(a, b) LEYENDA_CAT2(a, b)
#define TEST_CASE(name)                                                                              \
    static void LEYENDA_CAT(test_fn_, __LINE__)();                                                    \
    static const ::leyenda::test::Registrar LEYENDA_CAT(test_reg_, __LINE__)(name, &LEYENDA_CAT(test_fn_, __LINE__)); \
    static void LEYENDA_CAT(test_fn_, __LINE__)()

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) ::leyenda::test::fail(__FILE__, __LINE__, "CHECK(" #cond ")"); \
    } while (0)

#define CHECK_EQ(a, b)                                                                        \
    do {                                                                                      \
        if (!((a) == (b))) ::leyenda::test::fail(__FILE__, __LINE__, "CHECK_EQ(" #a ", " #b ")"); \
    } while (0)
