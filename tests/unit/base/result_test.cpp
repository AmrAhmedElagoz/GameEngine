// F1.3: Result<T, E> and Error. Misuse (value() on an error) is a death test in
// assert_test.cpp; discarding a Result is a compile error (build.result_nodiscard).

#include <doctest/doctest.h>

#include <string>
#include <type_traits>

#include "ge/base/Result.h"

using ge::ErrorCode;
using ge::Result;

namespace {

Result<int> parse_digit(char c)
{
    if (c < '0' || c > '9') {
        return ge::unexpected(ErrorCode::invalid_argument);
    }
    return c - '0';
}

Result<void> check_positive(int value)
{
    if (value <= 0) {
        return ge::unexpected(ge::make_error(ErrorCode::out_of_range, 34));
    }
    return {};
}

struct Counted {
    static inline int live = 0;
    int value = 0;
    explicit Counted(int v) : value(v) { ++live; }
    Counted(const Counted& other) : value(other.value) { ++live; }
    Counted(Counted&& other) noexcept : value(other.value) { ++live; }
    Counted& operator=(const Counted&) = default;
    Counted& operator=(Counted&&) noexcept = default;
    ~Counted() { --live; }
};

}  // namespace

// Small results are plain data: returned in registers, copied with memcpy.
static_assert(std::is_trivially_copyable_v<Result<int>>);
static_assert(std::is_trivially_copyable_v<Result<void>>);
static_assert(sizeof(ge::Error) == 8);
static_assert(sizeof(Result<int>) <= 12);
static_assert(!std::is_trivially_copyable_v<Result<std::string>>);

// Usable in constant expressions.
constexpr Result<int> kSeven = 7;
static_assert(kSeven.has_value() && *kSeven == 7);
constexpr Result<int> kMissing = ge::unexpected(ErrorCode::not_found);
static_assert(!kMissing && kMissing.error().code == ErrorCode::not_found && kMissing.value_or(-1) == -1);

TEST_CASE("Result holds a value or an error")
{
    const Result<int> digit = parse_digit('7');
    REQUIRE(digit.has_value());
    CHECK(*digit == 7);
    CHECK(digit.value() == 7);

    const Result<int> bad = parse_digit('x');
    REQUIRE_FALSE(bad);
    CHECK(bad.error().code == ErrorCode::invalid_argument);
    CHECK(bad.error().os_code == 0);
    CHECK(bad.value_or(-1) == -1);
    CHECK(std::string(ge::error_name(bad.error().code)) == "invalid_argument");
}

TEST_CASE("Result<void> reports success or an error")
{
    CHECK(check_positive(3).has_value());
    const Result<void> failed = check_positive(-1);
    REQUIRE_FALSE(failed);
    CHECK(failed.error() == ge::make_error(ErrorCode::out_of_range, 34));
}

TEST_CASE("Result with a non-trivial value copies, moves, assigns and destroys correctly")
{
    Counted::live = 0;
    {
        Result<Counted> a = Counted{1};
        Result<Counted> b = a;                     // copy
        Result<Counted> c = static_cast<Result<Counted>&&>(b);  // move
        CHECK(a->value == 1);
        CHECK(c->value == 1);
        CHECK(Counted::live == 3);

        Result<Counted> e = ge::unexpected(ErrorCode::busy);
        CHECK(Counted::live == 3);
        e = a;                                     // error -> value
        CHECK(e->value == 1);
        CHECK(Counted::live == 4);
        a = Result<Counted>(ge::unexpected(ErrorCode::busy));  // value -> error
        CHECK_FALSE(a);
        CHECK(Counted::live == 3);
    }
    CHECK(Counted::live == 0);

    Result<std::string> text = std::string(64, 'x');
    Result<std::string> moved = static_cast<Result<std::string>&&>(text);
    CHECK(moved->size() == 64);
}

TEST_CASE("every error code has a name")
{
    for (int code = 1; code <= static_cast<int>(ErrorCode::busy); ++code) {
        CHECK(std::string(ge::error_name(static_cast<ErrorCode>(code))) != "invalid");
    }
    CHECK(std::string(ge::error_name(static_cast<ErrorCode>(999))) == "invalid");
}
