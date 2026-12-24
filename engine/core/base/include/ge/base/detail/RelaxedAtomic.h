#pragma once

// Relaxed atomic load and store of a plain integer, for public headers that must
// not include <atomic>: libstdc++'s C++20 <atomic> costs about 44 ms of front end
// per file (plan 2.2's budget is 50 ms per header). Both compile to one plain
// move on x86-64, like std::atomic's relaxed load and store, and ThreadSanitizer
// sees them as atomic. Every access to such a variable must go through these.

#include "ge/base/Compiler.h"

#if GE_COMPILER_MSVC
extern "C" char __iso_volatile_load8(const volatile char*);
extern "C" short __iso_volatile_load16(const volatile short*);
extern "C" int __iso_volatile_load32(const volatile int*);
extern "C" long long __iso_volatile_load64(const volatile long long*);
extern "C" void __iso_volatile_store8(volatile char*, char);
extern "C" void __iso_volatile_store16(volatile short*, short);
extern "C" void __iso_volatile_store32(volatile int*, int);
extern "C" void __iso_volatile_store64(volatile long long*, long long);
#endif

namespace ge::detail {

template <class T>
[[nodiscard]] GE_FORCEINLINE T relaxed_load(const T& value) noexcept
{
    static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8);
#if GE_COMPILER_MSVC
    // What MSVC's own std::atomic uses for a relaxed load.
    if constexpr (sizeof(T) == 1) {
        return static_cast<T>(__iso_volatile_load8(reinterpret_cast<const volatile char*>(&value)));
    } else if constexpr (sizeof(T) == 2) {
        return static_cast<T>(__iso_volatile_load16(reinterpret_cast<const volatile short*>(&value)));
    } else if constexpr (sizeof(T) == 4) {
        return static_cast<T>(__iso_volatile_load32(reinterpret_cast<const volatile int*>(&value)));
    } else {
        return static_cast<T>(__iso_volatile_load64(reinterpret_cast<const volatile long long*>(&value)));
    }
#else
    return __atomic_load_n(&value, __ATOMIC_RELAXED);
#endif
}

template <class T>
GE_FORCEINLINE void relaxed_store(T& target, T value) noexcept
{
    static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8);
#if GE_COMPILER_MSVC
    if constexpr (sizeof(T) == 1) {
        __iso_volatile_store8(reinterpret_cast<volatile char*>(&target), static_cast<char>(value));
    } else if constexpr (sizeof(T) == 2) {
        __iso_volatile_store16(reinterpret_cast<volatile short*>(&target), static_cast<short>(value));
    } else if constexpr (sizeof(T) == 4) {
        __iso_volatile_store32(reinterpret_cast<volatile int*>(&target), static_cast<int>(value));
    } else {
        __iso_volatile_store64(reinterpret_cast<volatile long long*>(&target), static_cast<long long>(value));
    }
#else
    __atomic_store_n(&target, value, __ATOMIC_RELAXED);
#endif
}

}  // namespace ge::detail
