#pragma once

// The small utility set base provides instead of <utility> and <algorithm> (D19,
// F1.1): move, forward, swap, min, max, bit_cast and GE_ARRAY_COUNT.
//
// All are force-inlined, so they cost nothing even in Debug: compilers treat
// only std::move and std::forward as builtins at -O0. ge::move and
// ge::forward are also [[msvc::intrinsic]] on MSVC, whose /Od ignores
// __forceinline. Call them qualified (ge::swap, ge::min): with std types an
// unqualified call could also find the std version.

#include <type_traits>

#include "ge/base/Compiler.h"
#include "ge/base/Types.h"

namespace ge {

template <class T>
[[nodiscard]] GE_MSVC_INTRINSIC GE_FORCEINLINE constexpr std::remove_reference_t<T>&& move(T&& value) noexcept
{
    return static_cast<std::remove_reference_t<T>&&>(value);
}

template <class T>
[[nodiscard]] GE_MSVC_INTRINSIC GE_FORCEINLINE constexpr T&& forward(std::remove_reference_t<T>& value) noexcept
{
    return static_cast<T&&>(value);
}

template <class T>
[[nodiscard]] GE_MSVC_INTRINSIC GE_FORCEINLINE constexpr T&& forward(std::remove_reference_t<T>&& value) noexcept
{
    static_assert(!std::is_lvalue_reference_v<T>, "ge::forward: cannot forward an rvalue as an lvalue");
    return static_cast<T&&>(value);
}

template <class T>
GE_FORCEINLINE constexpr void swap(T& a, T& b) noexcept(std::is_nothrow_move_constructible_v<T>
                                                        && std::is_nothrow_move_assignable_v<T>)
{
    T tmp = ge::move(a);
    a = ge::move(b);
    b = ge::move(tmp);
}

// Same contract as std::min / std::max: returns a reference to one argument,
// the first one when they are equivalent. Do not bind the result of a call on
// temporaries to a reference that outlives the expression.
template <class T>
[[nodiscard]] GE_FORCEINLINE constexpr const T& min(const T& a, const T& b) noexcept(noexcept(b < a))
{
    return b < a ? b : a;
}

template <class T>
[[nodiscard]] GE_FORCEINLINE constexpr const T& max(const T& a, const T& b) noexcept(noexcept(a < b))
{
    return a < b ? b : a;
}

// Reinterprets the bytes of a value as another type of the same size, without
// undefined behavior (C++20 std::bit_cast, on the compiler builtin).
template <class To, class From>
    requires(sizeof(To) == sizeof(From) && std::is_trivially_copyable_v<To> && std::is_trivially_copyable_v<From>)
[[nodiscard]] GE_FORCEINLINE constexpr To bit_cast(const From& from) noexcept
{
    return __builtin_bit_cast(To, from);
}

namespace detail {
template <class T, usize N>
char (&array_count_helper(T (&)[N]))[N];
}  // namespace detail

}  // namespace ge

// Number of elements of a C array, as a constant expression. Does not compile
// for a pointer, unlike sizeof(a) / sizeof(a[0]).
#define GE_ARRAY_COUNT(array) (sizeof(::ge::detail::array_count_helper(array)))
