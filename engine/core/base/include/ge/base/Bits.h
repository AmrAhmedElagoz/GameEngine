#pragma once

// Bit utilities (F1.1): the C++20 <bit> set on compiler builtins (D19 keeps
// <bit> out of core headers), plus alignment helpers for allocators.
//
// The counting functions take any unsigned integer type and follow <bit>'s
// contract: countl_zero(0) and countr_zero(0) return the type's bit count;
// bit_ceil(x) needs the result to fit in the type. With the x86-64-v3 baseline
// (D10) they compile to single LZCNT, TZCNT and POPCNT instructions.
// The alignment helpers need a power-of-two alignment.

#include <type_traits>

#include "ge/base/Compiler.h"
#include "ge/base/Types.h"

#if GE_COMPILER_MSVC
// Declared here rather than through <intrin.h>, which D19 keeps out of core headers.
extern "C" unsigned char _BitScanForward64(unsigned long* index, unsigned long long mask);
extern "C" unsigned char _BitScanReverse64(unsigned long* index, unsigned long long mask);
extern "C" unsigned long long __popcnt64(unsigned long long value);
#    pragma intrinsic(_BitScanForward64, _BitScanReverse64, __popcnt64)
#endif

namespace ge {

template <class T>
concept UnsignedInteger = std::is_integral_v<T> && std::is_unsigned_v<T> && !std::is_same_v<T, bool> && sizeof(T) <= 8;

namespace detail {
// std::numeric_limits<T>::digits for an UnsignedInteger (no padding bits on our
// targets), without <limits>, which costs about 6 ms of front end in every file.
template <UnsignedInteger T>
inline constexpr int kBitsOf = static_cast<int>(sizeof(T) * 8);
}  // namespace detail

template <UnsignedInteger T>
[[nodiscard]] GE_FORCEINLINE constexpr int countr_zero(T value) noexcept
{
    if (value == 0) {
        return detail::kBitsOf<T>;
    }
#if GE_COMPILER_MSVC
    if (std::is_constant_evaluated()) {
        int count = 0;
        while ((value & 1u) == 0) {
            value = static_cast<T>(value >> 1);
            ++count;
        }
        return count;
    }
    unsigned long index = 0;
    _BitScanForward64(&index, value);
    return static_cast<int>(index);
#else
    if constexpr (sizeof(T) <= 4) {
        return __builtin_ctz(value);
    } else {
        return __builtin_ctzll(value);
    }
#endif
}

template <UnsignedInteger T>
[[nodiscard]] GE_FORCEINLINE constexpr int countl_zero(T value) noexcept
{
    constexpr int digits = detail::kBitsOf<T>;
    if (value == 0) {
        return digits;
    }
#if GE_COMPILER_MSVC
    if (std::is_constant_evaluated()) {
        int count = 0;
        for (int bit = digits - 1; bit >= 0 && ((value >> bit) & 1u) == 0; --bit) {
            ++count;
        }
        return count;
    }
    unsigned long index = 0;
    _BitScanReverse64(&index, value);
    return digits - 1 - static_cast<int>(index);
#else
    if constexpr (sizeof(T) <= 4) {
        return __builtin_clz(value) - (32 - digits);
    } else {
        return __builtin_clzll(value);
    }
#endif
}

template <UnsignedInteger T>
[[nodiscard]] GE_FORCEINLINE constexpr int popcount(T value) noexcept
{
#if GE_COMPILER_MSVC
    if (std::is_constant_evaluated()) {
        int count = 0;
        for (; value != 0; value = static_cast<T>(value & (value - 1u))) {
            ++count;
        }
        return count;
    }
    return static_cast<int>(__popcnt64(value));
#else
    if constexpr (sizeof(T) <= 4) {
        return __builtin_popcount(value);
    } else {
        return __builtin_popcountll(value);
    }
#endif
}

template <UnsignedInteger T>
[[nodiscard]] GE_FORCEINLINE constexpr bool has_single_bit(T value) noexcept
{
    return value != 0 && (value & (value - 1u)) == 0;
}

// Bits needed to represent value: 0 for 0, 1 for 1, 3 for 5.
template <UnsignedInteger T>
[[nodiscard]] GE_FORCEINLINE constexpr int bit_width(T value) noexcept
{
    return detail::kBitsOf<T> - ge::countl_zero(value);
}

// Smallest power of two >= value (1 for 0).
template <UnsignedInteger T>
[[nodiscard]] GE_FORCEINLINE constexpr T bit_ceil(T value) noexcept
{
    if (value <= 1u) {
        return T{1};
    }
    return static_cast<T>(T{1} << ge::bit_width(static_cast<T>(value - 1u)));
}

// Largest power of two <= value (0 for 0).
template <UnsignedInteger T>
[[nodiscard]] GE_FORCEINLINE constexpr T bit_floor(T value) noexcept
{
    if (value == 0) {
        return T{0};
    }
    return static_cast<T>(T{1} << (ge::bit_width(value) - 1));
}

template <UnsignedInteger T>
[[nodiscard]] GE_FORCEINLINE constexpr T rotl(T value, int shift) noexcept
{
    constexpr int digits = detail::kBitsOf<T>;
    const int s = shift & (digits - 1);
    return s == 0 ? value : static_cast<T>((value << s) | (value >> (digits - s)));
}

template <UnsignedInteger T>
[[nodiscard]] GE_FORCEINLINE constexpr T rotr(T value, int shift) noexcept
{
    constexpr int digits = detail::kBitsOf<T>;
    const int s = shift & (digits - 1);
    return s == 0 ? value : static_cast<T>((value >> s) | (value << (digits - s)));
}

// --- Alignment (alignment must be a power of two) ---------------------------------

template <UnsignedInteger T>
[[nodiscard]] GE_FORCEINLINE constexpr T align_up(T value, T alignment) noexcept
{
    return static_cast<T>((value + (alignment - 1u)) & ~(alignment - 1u));
}

template <UnsignedInteger T>
[[nodiscard]] GE_FORCEINLINE constexpr T align_down(T value, T alignment) noexcept
{
    return static_cast<T>(value & ~(alignment - 1u));
}

template <UnsignedInteger T>
[[nodiscard]] GE_FORCEINLINE constexpr bool is_aligned(T value, T alignment) noexcept
{
    return (value & (alignment - 1u)) == 0;
}

template <class T>
[[nodiscard]] GE_FORCEINLINE T* align_up(T* ptr, usize alignment) noexcept
{
    const auto address = reinterpret_cast<std::uintptr_t>(ptr);
    return reinterpret_cast<T*>(ge::align_up<std::uintptr_t>(address, alignment));
}

template <class T>
[[nodiscard]] GE_FORCEINLINE T* align_down(T* ptr, usize alignment) noexcept
{
    const auto address = reinterpret_cast<std::uintptr_t>(ptr);
    return reinterpret_cast<T*>(ge::align_down<std::uintptr_t>(address, alignment));
}

template <class T>
[[nodiscard]] GE_FORCEINLINE bool is_aligned(const T* ptr, usize alignment) noexcept
{
    return ge::is_aligned<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(ptr), alignment);
}

}  // namespace ge
