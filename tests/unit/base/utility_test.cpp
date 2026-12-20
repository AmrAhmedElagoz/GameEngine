// F1.1: move, forward, swap, min, max, bit_cast, GE_ARRAY_COUNT. That they cost
// no call in Debug is checked by the build test "build.utility_inlined".

#include <doctest/doctest.h>

#include <type_traits>

#include "ge/base/Utility.h"

namespace {

struct Tracker {
    int moves = 0;
    int copies = 0;
    Tracker() = default;
    Tracker(const Tracker& other) : moves(other.moves), copies(other.copies + 1) {}
    Tracker(Tracker&& other) noexcept : moves(other.moves + 1), copies(other.copies) {}
    Tracker& operator=(const Tracker& other)
    {
        moves = other.moves;
        copies = other.copies + 1;
        return *this;
    }
    Tracker& operator=(Tracker&& other) noexcept
    {
        moves = other.moves + 1;
        copies = other.copies;
        return *this;
    }
};

enum class Kind { lvalue, rvalue };
Kind kind_of(const Tracker&)
{
    return Kind::lvalue;
}
Kind kind_of(Tracker&&)
{
    return Kind::rvalue;
}
template <class T>
Kind relay(T&& value)
{
    return kind_of(ge::forward<T>(value));
}

}  // namespace

// Value categories, exactly as std::move / std::forward.
static_assert(std::is_same_v<decltype(ge::move(std::declval<int&>())), int&&>);
static_assert(std::is_same_v<decltype(ge::forward<int&>(std::declval<int&>())), int&>);
static_assert(std::is_same_v<decltype(ge::forward<int>(std::declval<int&>())), int&&>);

// constexpr everywhere.
static_assert(ge::min(3, 7) == 3 && ge::max(3, 7) == 7);
static_assert(ge::bit_cast<ge::u32>(1.0f) == 0x3F800000u);
static_assert(ge::bit_cast<ge::f64>(ge::u64{0x4000000000000000ull}) == 2.0);
constexpr int swapped_first()
{
    int a = 1;
    int b = 2;
    ge::swap(a, b);
    return a * 10 + b;
}
static_assert(swapped_first() == 21);

constexpr int kTable[] = {1, 2, 3, 5, 8};
static_assert(GE_ARRAY_COUNT(kTable) == 5);

TEST_CASE("move and forward keep value categories")
{
    Tracker source;
    Tracker moved = ge::move(source);
    CHECK(moved.moves == 1);
    CHECK(moved.copies == 0);

    Tracker named;
    CHECK(relay(named) == Kind::lvalue);
    CHECK(relay(Tracker{}) == Kind::rvalue);
}

TEST_CASE("swap moves, never copies")
{
    Tracker a;
    Tracker b;
    ge::swap(a, b);
    CHECK(a.copies == 0);
    CHECK(b.copies == 0);
}

TEST_CASE("min and max return the first argument when equal, like std")
{
    struct Keyed {
        int key;
        int id;
        bool operator<(const Keyed& other) const { return key < other.key; }
    };
    const Keyed first{1, 100};
    const Keyed second{1, 200};
    CHECK(ge::min(first, second).id == 100);
    CHECK(ge::max(first, second).id == 100);
}
