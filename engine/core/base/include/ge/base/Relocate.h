#pragma once

// Trivial relocation (F3.1): moving objects to a new address and ending the old
// ones in one memcpy, instead of a move constructor and a destructor per
// object. Containers use it when they grow, insert and erase.
//
//   struct Mesh {
//       static constexpr bool kTriviallyRelocatable = true;  // opt in
//       ge::Array<Vertex> vertices;
//       ge::u32 material = 0;
//   };
//   static_assert(ge::TriviallyRelocatable<Mesh>);
//
// A type is trivially relocatable when it is trivially copyable, or when it opts
// in with a member `static constexpr bool kTriviallyRelocatable = true`. Opt in
// only if nothing keeps the object's address: no pointer into the object itself
// (an inline buffer, as in SmallVector) and no other object pointing at it (an
// intrusive list node). Those pointers would still point at the old address.
// Most engine types qualify: a heap-backed Array, a handle, a struct of them.
// The member is inherited: a derived class that breaks the rule sets it to false.

#include <cstring>
#include <type_traits>

#include "ge/base/Compiler.h"
#include "ge/base/Types.h"
#include "ge/base/Utility.h"

namespace ge::detail {

// Construction in place without <new>, which costs a public header about 2 ms
// of front end on its own (plan 2.2): `::new (ge::detail::InPlace{}, ptr) T(...)`
// is the standard placement new under another signature. Always inlined, so
// even a Debug build makes no call.
struct InPlace {
    explicit InPlace() = default;
};

}  // namespace ge::detail

// Not noexcept, on purpose: a noexcept allocation function may return null, so
// every new-expression would test the pointer before constructing (only the
// standard placement new is exempt). That test cost push_back 30 % for large
// arrays. Nothing here throws; engine code has no exceptions anyway.
GE_FORCEINLINE void* operator new(ge::usize, ge::detail::InPlace, void* ptr)
{
    return ptr;
}
// The matching placement delete; MSVC warns without one.
inline void operator delete(void*, ge::detail::InPlace, void*) noexcept
{
    // Nothing to free; engine code has no exceptions, so nothing calls it.
}

namespace ge {

template <class T>
concept TriviallyRelocatable = std::is_trivially_copyable_v<T> || requires { requires T::kTriviallyRelocatable; };

namespace detail {

// Moves count objects from src to dst and ends the objects at src. dst is
// uninitialized storage; the two ranges must not overlap.
template <class T>
GE_FORCEINLINE void relocate(T* dst, T* src, usize count) noexcept
{
    if constexpr (TriviallyRelocatable<T>) {
        if (count != 0) {
            std::memcpy(static_cast<void*>(dst), static_cast<const void*>(src), count * sizeof(T));
        }
    } else {
        for (usize i = 0; i < count; ++i) {
            ::new (InPlace{}, dst + i) T(ge::move(src[i]));
            src[i].~T();
        }
    }
}

// The same for overlapping ranges inside one block, as when an insert or an
// erase shifts the tail of an array.
template <class T>
GE_FORCEINLINE void relocate_overlapping(T* dst, T* src, usize count) noexcept
{
    if constexpr (TriviallyRelocatable<T>) {
        if (count != 0) {
            std::memmove(static_cast<void*>(dst), static_cast<const void*>(src), count * sizeof(T));
        }
    } else if (dst < src) {
        for (usize i = 0; i < count; ++i) {
            ::new (InPlace{}, dst + i) T(ge::move(src[i]));
            src[i].~T();
        }
    } else {
        for (usize i = count; i > 0; --i) {
            ::new (InPlace{}, dst + i - 1) T(ge::move(src[i - 1]));
            src[i - 1].~T();
        }
    }
}

// Ends count objects.
template <class T>
GE_FORCEINLINE void destroy(T* first, usize count) noexcept
{
    if constexpr (!std::is_trivially_destructible_v<T>) {
        for (usize i = 0; i < count; ++i) {
            first[i].~T();
        }
    }
}

// Copy-constructs count objects at dst from src (non-overlapping).
template <class T>
GE_FORCEINLINE void copy_construct(T* dst, const T* src, usize count) noexcept
{
    if constexpr (std::is_trivially_copyable_v<T>) {
        if (count != 0) {
            std::memcpy(static_cast<void*>(dst), static_cast<const void*>(src), count * sizeof(T));
        }
    } else {
        for (usize i = 0; i < count; ++i) {
            ::new (InPlace{}, dst + i) T(src[i]);
        }
    }
}

}  // namespace detail
}  // namespace ge
