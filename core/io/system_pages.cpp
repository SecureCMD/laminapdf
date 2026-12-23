// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "io/system_pages.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace leyenda {

void* sysAlloc(size_t bytes) {
    if (bytes == 0) bytes = 1;
#ifdef _WIN32
    return VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
#endif
}

void sysFree(void* p, size_t bytes) {
    if (!p) return;
#ifdef _WIN32
    (void)bytes;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, bytes == 0 ? 1 : bytes);
#endif
}

namespace {

class SystemPages final : public std::pmr::memory_resource {
    void* do_allocate(size_t bytes, size_t) override {
        void* p = sysAlloc(bytes);
        if (!p) throw std::bad_alloc();
        return p;
    }
    void do_deallocate(void* p, size_t bytes, size_t) override { sysFree(p, bytes); }
    bool do_is_equal(const std::pmr::memory_resource& o) const noexcept override { return this == &o; }
};

}  // namespace

std::pmr::memory_resource* systemPages() {
    static SystemPages r;
    return &r;
}

}  // namespace leyenda
