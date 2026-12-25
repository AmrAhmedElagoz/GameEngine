#pragma once

// Span<T> (F3.1; D7, D19): a pointer and a count that view elements stored
// elsewhere. Functions take spans, not containers, so the allocator type stays
// out of signatures.
//
//   void upload(ge::Span<const Vertex> vertices);   // reads
//   void transform(ge::Span<Vertex> vertices);      // writes the elements
//
//   upload(mesh.vertices);                          // any Array converts
//   upload({quad, 4});                              // a pointer and a count
//   upload(quad);                                   // a C array
//   upload(mesh.vertices.first(16));
//
// A span never owns or allocates. It holds a raw pointer: it must not outlive
// what it views, and anything that reallocates the viewed array (growth,
// shrink_to_fit) leaves it dangling. Debug and Development check indices and
// ranges; Profile and Shipping do not (D21).

#include <type_traits>

#include "ge/base/Compiler.h"
#include "ge/base/Types.h"
#include "ge/base/api.h"

namespace ge::detail {

// A failed index or range check of a container (F3), reported exactly like a
// failed GE_ASSERT: same report, stack, debugger break and death-test mode.
// format is an {fmt} format string for up to three of the numbers. Out of line
// and not a template: a GE_ASSERT with a message makes {fmt} check the format at
// compile time, at every call site, even in a template that is never used,
// which would make every header that includes a container slower to compile
// (plan 2.2). The containers' messages are checked by their death tests instead.
// Declared and defined only where the checks are on, like GE_ASSERT's failure path.
#if GE_ENABLE_ASSERTS
[[noreturn]] GE_COLD GE_NOINLINE GE_BASE_API void container_check_failed(const char* expression, const char* file,
                                                                         int line, const char* format, usize a = 0,
                                                                         usize b = 0, usize c = 0) noexcept;
#endif

}  // namespace ge::detail

// GE_ASSERT for the containers' headers: GE_CONTAINER_CHECK_(cond, format, numbers...).
// On in Debug and Development; compiled out, cond not evaluated, in Profile and
// Shipping (D21), like GE_ASSERT.
#if GE_ENABLE_ASSERTS
#    define GE_CONTAINER_CHECK_(cond, ...)                                                    \
        do {                                                                                  \
            if (GE_UNLIKELY(!(cond))) {                                                       \
                ::ge::detail::container_check_failed(#cond, __FILE__, __LINE__, __VA_ARGS__); \
            }                                                                                 \
        } while (false)
#else
#    define GE_CONTAINER_CHECK_(cond, ...) \
        do {                               \
            if constexpr (false) {         \
                static_cast<void>(cond);   \
            }                              \
        } while (false)
#endif

namespace ge {

template <class T>
class Span;

namespace detail {

template <class C>
using SpanDataPointer = decltype(static_cast<std::remove_reference_t<C>*>(nullptr)->data());

// A contiguous container with data() and size() whose elements T can view.
// An rvalue only for a read-only span (passing a temporary to a function).
template <class C, class T>
concept SpanSource =
    requires(std::remove_reference_t<C>& c) {
        c.data();
        c.size();
    } && std::is_pointer_v<SpanDataPointer<C>>
    && std::is_convertible_v<decltype(static_cast<std::remove_reference_t<C>*>(nullptr)->size()), usize>
    && std::is_convertible_v<std::remove_pointer_t<SpanDataPointer<C>> (*)[], T (*)[]>
    && (std::is_lvalue_reference_v<C> || std::is_const_v<T>);

}  // namespace detail

template <class T>
class Span {
public:
    constexpr Span() noexcept = default;
    constexpr Span(T* data, usize size) noexcept : m_data(data), m_size(size)
    {
        GE_CONTAINER_CHECK_(data != nullptr || size == 0, "Span of {} elements at null", size);
    }
    template <usize N>
    constexpr Span(T (&array)[N]) noexcept : m_data(array), m_size(N)
    {
    }
    // Arrays, other spans (Span<T> converts to Span<const T>), anything with
    // data() and size().
    template <class C>
        requires detail::SpanSource<C, T>
    constexpr Span(C&& container) noexcept : m_data(container.data()), m_size(container.size())
    {
    }

    [[nodiscard]] constexpr T* data() const noexcept { return m_data; }
    [[nodiscard]] constexpr usize size() const noexcept { return m_size; }
    [[nodiscard]] constexpr usize size_bytes() const noexcept { return m_size * sizeof(T); }
    [[nodiscard]] constexpr bool empty() const noexcept { return m_size == 0; }

    [[nodiscard]] constexpr T& operator[](usize index) const noexcept
    {
        GE_CONTAINER_CHECK_(index < m_size, "Span index {} out of range (size {})", index, m_size);
        return m_data[index];
    }
    [[nodiscard]] constexpr T& front() const noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "Span::front() on an empty span");
        return m_data[0];
    }
    [[nodiscard]] constexpr T& back() const noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "Span::back() on an empty span");
        return m_data[m_size - 1];
    }

    [[nodiscard]] constexpr T* begin() const noexcept { return m_data; }
    [[nodiscard]] constexpr T* end() const noexcept { return m_data + m_size; }

    // The first or last count elements.
    [[nodiscard]] constexpr Span first(usize count) const noexcept
    {
        GE_CONTAINER_CHECK_(count <= m_size, "Span::first({}) of {} elements", count, m_size);
        return Span(m_data, count);
    }
    [[nodiscard]] constexpr Span last(usize count) const noexcept
    {
        GE_CONTAINER_CHECK_(count <= m_size, "Span::last({}) of {} elements", count, m_size);
        return Span(m_data + (m_size - count), count);
    }
    // The elements from offset to the end, or count elements from offset.
    [[nodiscard]] constexpr Span subspan(usize offset) const noexcept
    {
        GE_CONTAINER_CHECK_(offset <= m_size, "Span::subspan({}) of {} elements", offset, m_size);
        return Span(m_data + offset, m_size - offset);
    }
    [[nodiscard]] constexpr Span subspan(usize offset, usize count) const noexcept
    {
        GE_CONTAINER_CHECK_(offset <= m_size && count <= m_size - offset, "Span::subspan({}, {}) of {} elements",
                            offset, count, m_size);
        return Span(m_data + offset, count);
    }

private:
    T* m_data = nullptr;
    usize m_size = 0;
};

template <class T>
Span(T*, usize) -> Span<T>;
template <class T, usize N>
Span(T (&)[N]) -> Span<T>;
template <class C>
Span(C&&) -> Span<std::remove_pointer_t<detail::SpanDataPointer<C>>>;

// The bytes of the elements, for hashing, copying and I/O.
template <class T>
[[nodiscard]] Span<const u8> as_bytes(Span<T> span) noexcept
{
    return {reinterpret_cast<const u8*>(span.data()), span.size_bytes()};
}
template <class T>
    requires(!std::is_const_v<T>)
[[nodiscard]] Span<u8> as_writable_bytes(Span<T> span) noexcept
{
    return {reinterpret_cast<u8*>(span.data()), span.size_bytes()};
}

}  // namespace ge
