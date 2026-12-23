// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Memory taken straight from the system and given back to it when freed.
//
// Large blocks freed to the heap are not always returned: macOS keeps them as empty regions that still count
// against the process. Buffers that grow by reallocation (a display list on a dense page) or are dropped
// after one use leave a trail of such blocks. These come from the system and go back to it.
#pragma once
#include <cstddef>
#include <memory_resource>
#include <new>
#include <vector>

namespace leyenda {

// Page-aligned zeroed memory; null when the system refuses.
void* sysAlloc(size_t bytes);
void sysFree(void* p, size_t bytes);

// Polymorphic resource over sysAlloc (for pools that release whole blocks).
std::pmr::memory_resource* systemPages();

// Allocator for vectors that can grow large: from kSysMin bytes on, blocks come from the system.
constexpr size_t kSysMin = size_t(4) << 20;
template <class T>
struct SysAlloc {
    using value_type = T;
    SysAlloc() noexcept = default;
    template <class U>
    SysAlloc(const SysAlloc<U>&) noexcept {}
    T* allocate(size_t n) {
        if (n > size_t(-1) / sizeof(T)) throw std::bad_array_new_length();
        const size_t bytes = n * sizeof(T);
        if (bytes < kSysMin) return static_cast<T*>(::operator new(bytes));
        void* p = sysAlloc(bytes);
        if (!p) throw std::bad_alloc();
        return static_cast<T*>(p);
    }
    void deallocate(T* p, size_t n) noexcept {
        const size_t bytes = n * sizeof(T);
        if (bytes < kSysMin) ::operator delete(p);
        else sysFree(p, bytes);
    }
    template <class U>
    bool operator==(const SysAlloc<U>&) const noexcept { return true; }
    template <class U>
    bool operator!=(const SysAlloc<U>&) const noexcept { return false; }
};

template <class T>
using SysVec = std::vector<T, SysAlloc<T>>;

}  // namespace leyenda
