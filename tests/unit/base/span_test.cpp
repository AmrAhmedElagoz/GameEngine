// F3.1: Span<T>, a pointer and a count (D7, D19).

#include <doctest/doctest.h>

#include <type_traits>
#include <utility>

#include "ge/base/Array.h"
#include "ge/base/Span.h"
#include "ge/test/DeathTest.h"

using ge::Span;
using ge::usize;

namespace {

int sum(Span<const int> values)
{
    int total = 0;
    for (int v : values) {
        total += v;
    }
    return total;
}

void twice(Span<int> values)
{
    for (int& v : values) {
        v *= 2;
    }
}

ge::Array<int> make_array()
{
    return {1, 2, 3, 4};
}

struct Base {
    int a = 0;
};
struct Derived : Base {
    int b = 0;
};

// What converts to a span, and what must not.
static_assert(std::is_convertible_v<ge::Array<int>&, Span<int>>);
static_assert(std::is_convertible_v<ge::Array<int>&, Span<const int>>);
static_assert(std::is_convertible_v<const ge::Array<int>&, Span<const int>>);
static_assert(!std::is_convertible_v<const ge::Array<int>&, Span<int>>, "a const array is read-only");
static_assert(std::is_convertible_v<ge::Array<int>&&, Span<const int>>, "a temporary, for an argument");
static_assert(!std::is_convertible_v<ge::Array<int>&&, Span<int>>, "writing into a temporary is a bug");
static_assert(std::is_convertible_v<Span<int>, Span<const int>>);
static_assert(!std::is_convertible_v<Span<const int>, Span<int>>);
static_assert(!std::is_convertible_v<Span<Derived>, Span<Base>>, "element sizes differ");
static_assert(std::is_trivially_copyable_v<Span<int>> && sizeof(Span<int>) == 2 * sizeof(void*));

// Deduction.
static_assert(std::is_same_v<decltype(Span(static_cast<int*>(nullptr), 0)), Span<int>>);
static_assert(std::is_same_v<decltype(Span(std::declval<ge::Array<int>&>())), Span<int>>);
static_assert(std::is_same_v<decltype(Span(std::declval<const ge::Array<int>&>())), Span<const int>>);

// Usable in constant expressions.
constexpr int kPrimes[] = {2, 3, 5, 7, 11};
static_assert(Span(kPrimes).size() == 5 && Span(kPrimes)[4] == 11 && Span(kPrimes).last(2).front() == 7);

}  // namespace

TEST_CASE("Span: views a C array, a pointer and a count, or an Array")
{
    Span<const int> empty;
    CHECK(empty.empty());
    CHECK(empty.data() == nullptr);
    CHECK(empty.begin() == empty.end());

    int raw[] = {1, 2, 3};
    Span<int> from_c_array = raw;
    CHECK(from_c_array.size() == 3);
    CHECK(from_c_array.data() == raw);
    CHECK(from_c_array.size_bytes() == sizeof(raw));

    Span<int> from_pointer(raw + 1, 2);
    CHECK(from_pointer.front() == 2);
    CHECK(from_pointer.back() == 3);

    ge::Array<int> array = {10, 20, 30};
    CHECK(sum(array) == 60);
    twice(array);
    CHECK(array[2] == 60);
    CHECK(sum(make_array()) == 10);  // a temporary lives until the call returns
    CHECK(sum({raw, 3}) == 6);
    CHECK(sum(from_c_array) == 6);  // Span<int> to Span<const int>
}

TEST_CASE("Span: first, last, subspan")
{
    int raw[] = {0, 1, 2, 3, 4, 5};
    const Span<int> all = raw;
    CHECK(all.first(2).size() == 2);
    CHECK(all.first(2).back() == 1);
    CHECK(all.last(2).front() == 4);
    CHECK(all.subspan(4).size() == 2);
    CHECK(all.subspan(1, 3).front() == 1);
    CHECK(all.subspan(1, 3).back() == 3);
    CHECK(all.subspan(6).empty());
    CHECK(all.first(0).empty());
}

TEST_CASE("Span: as_bytes views the same memory")
{
    ge::u32 words[] = {0x04030201u, 0x08070605u};
    const Span<const ge::u8> bytes = ge::as_bytes(Span<ge::u32>(words));
    CHECK(bytes.size() == 8);
    CHECK(static_cast<const void*>(bytes.data()) == static_cast<const void*>(words));
    Span<ge::u8> writable = ge::as_writable_bytes(Span<ge::u32>(words));
    writable[0] = 0xff;
    CHECK((words[0] & 0xffu) == 0xffu);
}

#if GE_ENABLE_ASSERTS
TEST_CASE("Span: indices and ranges are checked in Debug and Development")
{
    int raw[] = {1, 2, 3};
    const Span<int> span = raw;
    GE_EXPECT_DEATH(static_cast<void>(span[3]), "Span index 3 out of range (size 3)");
    GE_EXPECT_DEATH(static_cast<void>(span.subspan(2, 2)), "Span::subspan(2, 2) of 3 elements");
    GE_EXPECT_DEATH(static_cast<void>(Span<int>().front()), "Span::front() on an empty span");
}
#endif
