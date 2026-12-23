// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// One object of type T per thread, made on first use and destroyed when the thread ends. Use it instead of a
// thread_local whose type has a destructor:
//     auto& scratch = perThread<Scratch>([] {});
// The empty lambda gives each call site its own object, also for equal T.
//
// On MinGW the GCC builds keep thread_local storage in blocks that a thread may release before the destructors
// of its thread_local objects run, so those destructors can read freed memory when a thread ends. There the
// object lives on the heap, the thread_local holds only a pointer, and a thread-specific key, which is handed
// the object itself, destroys it. Elsewhere it is a plain thread_local.
#pragma once

#if defined(__MINGW32__)
#include <pthread.h>
#endif

namespace leyenda {

template <class T, class Site>
T& perThread(Site) {
#if defined(__MINGW32__)
    static const pthread_key_t key = [] {
        pthread_key_t k;
        pthread_key_create(&k, [](void* p) { delete static_cast<T*>(p); });
        return k;
    }();
    thread_local T* mine = nullptr;
    if (!mine) {
        mine = new T();
        pthread_setspecific(key, mine);
    }
    return *mine;
#else
    thread_local T mine;
    return mine;
#endif
}

}  // namespace leyenda
