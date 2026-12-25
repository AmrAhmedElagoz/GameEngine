#pragma once

// Result<T, E> (F1.3, D4): a value or an error, like C++23's std::expected.
// Errors in engine code go through Result and asserts; exceptions are off.
//
//   ge::Result<File> open(const char* path)
//   {
//       if (...) { return ge::unexpected(ge::ErrorCode::not_found); }
//       return File{...};
//   }
//   ge::Result<File> file = open("a.bin");
//   if (!file) { log(ge::error_name(file.error().code)); return; }
//   use(*file);
//
// [[nodiscard]]: discarding a Result is a compile error in engine code
// (-Werror=unused-result, /we4834; checked by build.result_nodiscard).
// value(), operator* and operator-> on an error, and error() on a value, are
// GE_ASSERT failures. Trivially copyable when T and E are, so small results
// are returned in registers.
//
// Placement new is the containers' ge::detail::InPlace (Relocate.h), not <new>:
// with MSVC's library <new> adds about 12 ms of front end on top of {fmt} (plan 2.2).

#include <type_traits>

#include "ge/base/Assert.h"
#include "ge/base/Error.h"
#include "ge/base/Relocate.h"
#include "ge/base/Utility.h"

namespace ge {

// The error side, wrapped so it cannot be mistaken for a value.
template <class E>
class Unexpected {
public:
    constexpr explicit Unexpected(const E& error) : m_error(error) {}
    constexpr explicit Unexpected(E&& error) : m_error(ge::move(error)) {}

    [[nodiscard]] constexpr const E& error() const& noexcept { return m_error; }
    [[nodiscard]] constexpr E& error() & noexcept { return m_error; }
    [[nodiscard]] constexpr E&& error() && noexcept { return ge::move(m_error); }

private:
    E m_error;
};

template <class E>
[[nodiscard]] constexpr Unexpected<std::remove_cvref_t<E>> unexpected(E&& error)
{
    return Unexpected<std::remove_cvref_t<E>>(ge::forward<E>(error));
}

// ge::unexpected(ErrorCode::not_found) for the default error type.
[[nodiscard]] constexpr Unexpected<Error> unexpected(ErrorCode code, i32 os_code = 0) noexcept
{
    return Unexpected<Error>(Error{code, os_code});
}

namespace detail {
template <class T>
inline constexpr bool is_unexpected = false;
template <class E>
inline constexpr bool is_unexpected<Unexpected<E>> = true;
}  // namespace detail

template <class T, class E = Error>
class [[nodiscard]] Result {
    static_assert(!std::is_reference_v<T> && !std::is_reference_v<E>, "Result holds values, not references");
    static_assert(!detail::is_unexpected<std::remove_cv_t<T>>, "Result<Unexpected<...>> is not allowed");

    static constexpr bool trivially_copyable = std::is_trivially_copy_constructible_v<T>
        && std::is_trivially_copy_constructible_v<E> && std::is_trivially_copy_assignable_v<T>
        && std::is_trivially_copy_assignable_v<E> && std::is_trivially_destructible_v<T>
        && std::is_trivially_destructible_v<E>;
    static constexpr bool trivially_movable = std::is_trivially_move_constructible_v<T>
        && std::is_trivially_move_constructible_v<E> && std::is_trivially_move_assignable_v<T>
        && std::is_trivially_move_assignable_v<E> && std::is_trivially_destructible_v<T>
        && std::is_trivially_destructible_v<E>;
    static constexpr bool trivially_destructible = std::is_trivially_destructible_v<T>
        && std::is_trivially_destructible_v<E>;

public:
    using value_type = T;
    using error_type = E;

    // A value-initialized T, like std::expected.
    constexpr Result() noexcept(std::is_nothrow_default_constructible_v<T>)
        requires std::is_default_constructible_v<T>
        : m_value(), m_has_value(true)
    {
    }

    // From a value (implicit, so `return value;` works).
    template <class U = T>
        requires(std::is_constructible_v<T, U> && !std::is_same_v<std::remove_cvref_t<U>, Result>
                 && !detail::is_unexpected<std::remove_cvref_t<U>>)
    constexpr Result(U&& value) noexcept(std::is_nothrow_constructible_v<T, U>)
        : m_value(ge::forward<U>(value)), m_has_value(true)
    {
    }

    // From an error.
    template <class G>
        requires std::is_constructible_v<E, const G&>
    constexpr Result(const Unexpected<G>& error) noexcept(std::is_nothrow_constructible_v<E, const G&>)
        : m_error(error.error()), m_has_value(false)
    {
    }

    template <class G>
        requires std::is_constructible_v<E, G>
    constexpr Result(Unexpected<G>&& error) noexcept(std::is_nothrow_constructible_v<E, G>)
        : m_error(ge::move(error).error()), m_has_value(false)
    {
    }

    // --- Copy, move, destroy: trivial when T and E are --------------------------

    constexpr Result(const Result&)
        requires trivially_copyable
    = default;
    Result(const Result& other) noexcept(std::is_nothrow_copy_constructible_v<T>
                                         && std::is_nothrow_copy_constructible_v<E>)
        requires(!trivially_copyable && std::is_copy_constructible_v<T> && std::is_copy_constructible_v<E>)
        : m_has_value(other.m_has_value)
    {
        construct_from(other);
    }

    constexpr Result(Result&&)
        requires trivially_movable
    = default;
    Result(Result&& other) noexcept(std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_constructible_v<E>)
        requires(!trivially_movable && std::is_move_constructible_v<T> && std::is_move_constructible_v<E>)
        : m_has_value(other.m_has_value)
    {
        construct_from(ge::move(other));
    }

    constexpr Result& operator=(const Result&)
        requires trivially_copyable
    = default;
    Result& operator=(const Result& other) noexcept(std::is_nothrow_copy_constructible_v<T>
                                                    && std::is_nothrow_copy_constructible_v<E>)
        requires(!trivially_copyable && std::is_copy_constructible_v<T> && std::is_copy_constructible_v<E>)
    {
        if (this != &other) {
            assign_from(other);
        }
        return *this;
    }

    constexpr Result& operator=(Result&&)
        requires trivially_movable
    = default;
    Result& operator=(Result&& other) noexcept(std::is_nothrow_move_constructible_v<T>
                                               && std::is_nothrow_move_constructible_v<E>)
        requires(!trivially_movable && std::is_move_constructible_v<T> && std::is_move_constructible_v<E>)
    {
        if (this != &other) {
            assign_from(ge::move(other));
        }
        return *this;
    }

    constexpr ~Result()
        requires trivially_destructible
    = default;
    constexpr ~Result()
        requires(!trivially_destructible)
    {
        destroy();
    }

    // --- Observers ------------------------------------------------------------------

    [[nodiscard]] constexpr bool has_value() const noexcept { return m_has_value; }
    constexpr explicit operator bool() const noexcept { return m_has_value; }

    [[nodiscard]] constexpr T& value() & noexcept
    {
        GE_ASSERT(m_has_value, "Result::value() on an error");
        return m_value;
    }
    [[nodiscard]] constexpr const T& value() const& noexcept
    {
        GE_ASSERT(m_has_value, "Result::value() on an error");
        return m_value;
    }
    [[nodiscard]] constexpr T&& value() && noexcept
    {
        GE_ASSERT(m_has_value, "Result::value() on an error");
        return ge::move(m_value);
    }

    [[nodiscard]] constexpr T& operator*() & noexcept { return value(); }
    [[nodiscard]] constexpr const T& operator*() const& noexcept { return value(); }
    [[nodiscard]] constexpr T&& operator*() && noexcept { return ge::move(*this).value(); }
    [[nodiscard]] constexpr T* operator->() noexcept { return &value(); }
    [[nodiscard]] constexpr const T* operator->() const noexcept { return &value(); }

    [[nodiscard]] constexpr E& error() & noexcept
    {
        GE_ASSERT(!m_has_value, "Result::error() on a value");
        return m_error;
    }
    [[nodiscard]] constexpr const E& error() const& noexcept
    {
        GE_ASSERT(!m_has_value, "Result::error() on a value");
        return m_error;
    }
    [[nodiscard]] constexpr E&& error() && noexcept
    {
        GE_ASSERT(!m_has_value, "Result::error() on a value");
        return ge::move(m_error);
    }

    template <class U>
    [[nodiscard]] constexpr T value_or(U&& fallback) const&
    {
        return m_has_value ? m_value : static_cast<T>(ge::forward<U>(fallback));
    }
    template <class U>
    [[nodiscard]] constexpr T value_or(U&& fallback) &&
    {
        return m_has_value ? ge::move(m_value) : static_cast<T>(ge::forward<U>(fallback));
    }

private:
    template <class Other>
    void construct_from(Other&& other)
    {
        if (other.m_has_value) {
            ::new (detail::InPlace{}, static_cast<void*>(&m_value)) T(ge::forward<Other>(other).m_value);
        } else {
            ::new (detail::InPlace{}, static_cast<void*>(&m_error)) E(ge::forward<Other>(other).m_error);
        }
    }

    template <class Other>
    void assign_from(Other&& other)
    {
        if (m_has_value && other.m_has_value) {
            m_value = ge::forward<Other>(other).m_value;
        } else if (!m_has_value && !other.m_has_value) {
            m_error = ge::forward<Other>(other).m_error;
        } else {
            destroy();
            m_has_value = other.m_has_value;
            construct_from(ge::forward<Other>(other));
        }
    }

    constexpr void destroy() noexcept
    {
        if (m_has_value) {
            m_value.~T();
        } else {
            m_error.~E();
        }
    }

    union {
        T m_value;
        E m_error;
    };
    bool m_has_value;
};

// Success or an error, with no value.
template <class E>
class [[nodiscard]] Result<void, E> {
    static_assert(std::is_trivially_copyable_v<E>, "Result<void, E> needs a trivially copyable error type");

public:
    using value_type = void;
    using error_type = E;

    constexpr Result() noexcept : m_none(), m_has_value(true) {}

    template <class G>
        requires std::is_constructible_v<E, const G&>
    constexpr Result(const Unexpected<G>& error) noexcept : m_error(error.error()), m_has_value(false)
    {
    }

    [[nodiscard]] constexpr bool has_value() const noexcept { return m_has_value; }
    constexpr explicit operator bool() const noexcept { return m_has_value; }

    constexpr void value() const noexcept { GE_ASSERT(m_has_value, "Result::value() on an error"); }

    [[nodiscard]] constexpr const E& error() const noexcept
    {
        GE_ASSERT(!m_has_value, "Result::error() on a value");
        return m_error;
    }

private:
    struct None {};
    union {
        None m_none;
        E m_error;
    };
    bool m_has_value;
};

}  // namespace ge
