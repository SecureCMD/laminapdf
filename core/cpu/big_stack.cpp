// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <cstdint>
#include "cpu/big_stack.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <intrin.h>
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

namespace leyenda {

namespace {

struct Job {
    void (*fn)(void*);
    void* arg;
};

#ifdef _WIN32
unsigned __stdcall start(void* p) {
    Job* j = static_cast<Job*>(p);
    j->fn(j->arg);
    return 0;
}
#else
void* start(void* p) {
    Job* j = static_cast<Job*>(p);
    j->fn(j->arg);
    return nullptr;
}
#endif

}  // namespace

bool runOnLargeStack(size_t bytes, void (*fn)(void*), void* arg) {
    Job job{fn, arg};
#ifdef _WIN32
    if (bytes > 0xffffffffu) bytes = 0xffffffffu;
    const uintptr_t h = _beginthreadex(nullptr, unsigned(bytes), start, &job, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) return false;
    HANDLE th = reinterpret_cast<HANDLE>(h);
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
    return true;
#else
    const long page = sysconf(_SC_PAGESIZE);
    const size_t unit = page > 0 ? size_t(page) : 4096;
    bytes = (bytes + unit - 1) / unit * unit;
    pthread_attr_t at;
    if (pthread_attr_init(&at) != 0) return false;
    pthread_t th;
    const bool ok = pthread_attr_setstacksize(&at, bytes) == 0 && pthread_create(&th, &at, start, &job) == 0;
    pthread_attr_destroy(&at);
    if (!ok) return false;
    pthread_join(th, nullptr);
    return true;
#endif
}

namespace {

// The lowest address of this thread's stack, 0 where the system does not tell. It does not change while the
// thread lives, and finding it may be slow (on Linux, for the main thread, it reads the process's memory map).
uintptr_t stackLow() {
#if defined(__APPLE__)
    const pthread_t self = pthread_self();
    return reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(self)) - pthread_get_stacksize_np(self);
#elif defined(__linux__)
    pthread_attr_t at;
    if (pthread_getattr_np(pthread_self(), &at) != 0) return 0;
    void* base = nullptr;
    size_t size = 0;
    const bool ok = pthread_attr_getstack(&at, &base, &size) == 0;
    pthread_attr_destroy(&at);
    return ok ? reinterpret_cast<uintptr_t>(base) : 0;
#elif defined(_WIN32)
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    return uintptr_t(low);
#else
    return 0;
#endif
}

}  // namespace

size_t stackLeft() {
#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
    thread_local const uintptr_t low = stackLow();
#if defined(_MSC_VER) && !defined(__clang__)
    const uintptr_t here = reinterpret_cast<uintptr_t>(_AddressOfReturnAddress());
#else
    const uintptr_t here = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#endif
    return low && here > low ? size_t(here - low) : 0;
#else
    return 0;
#endif
}

}  // namespace leyenda
