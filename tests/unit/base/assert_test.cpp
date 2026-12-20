// F1.2: asserts. Death tests (D5) for the checks that stop the program, the
// GE_ENSURE record-and-continue handler (D4), and which expressions are
// evaluated in which configuration (D21: Profile checks what Shipping checks).

#include <doctest/doctest.h>

#include "ge/base/Assert.h"
#include "ge/base/Result.h"
#include "ge/test/DeathTest.h"

namespace {

int g_calls = 0;

bool counted(bool value)
{
    ++g_calls;
    return value;
}

int mode_value(int mode)
{
    switch (mode) {
    case 0: return 10;
    case 1: return 20;
    default: GE_UNREACHABLE("unknown mode {}", mode);
    }
}

}  // namespace

TEST_CASE("passing checks continue and evaluate their condition as documented")
{
    g_calls = 0;
    GE_ASSERT(counted(true));
#if GE_ENABLE_ASSERTS
    CHECK(g_calls == 1);  // Debug, Development: checked
#else
    CHECK(g_calls == 0);  // Profile, Shipping: compiled out, not evaluated
#endif

    g_calls = 0;
    GE_VERIFY(counted(true), "with a message {}", 1);
    CHECK(g_calls == 1);  // always evaluated

    g_calls = 0;
    CHECK(GE_ENSURE(counted(true)));
    CHECK(g_calls == 1);  // always evaluated

    CHECK(mode_value(1) == 20);
}

TEST_CASE("a failed GE_ENSURE is recorded and returns false")
{
    ge::test::EnsureRecorder recorder;
    const int value = 3;
    const bool ok = GE_ENSURE(value == 4, "value was {}", value);
    const int line = __LINE__ - 1;
    CHECK_FALSE(ok);
#if GE_ENABLE_ASSERTS
    CHECK(recorder.count() == 1);
    CHECK(recorder.last_expression() == "value == 4");
    CHECK(recorder.last_message() == "value was 3");
    CHECK(recorder.last_line() == line);
    for (int i = 0; i < 3; ++i) {
        CHECK_FALSE(GE_ENSURE(value < 0));  // a recorder sees every failure
    }
    CHECK(recorder.count() == 4);
#else
    CHECK(recorder.count() == 0);  // not reported in Profile and Shipping
    static_cast<void>(line);
#endif
}

#if GE_ENABLE_ASSERTS

TEST_CASE("a failed GE_ASSERT stops with its expression, file, line and message")
{
    const int value = 1;
    GE_EXPECT_DEATH(GE_ASSERT(value == 2, "value was {}", value), "GE_ASSERT failed: value == 2");
    GE_EXPECT_DEATH(GE_ASSERT(value == 2, "value was {}", value), "assert_test.cpp:");
    GE_EXPECT_DEATH(GE_ASSERT(value == 2, "value was {}", value), "value was 1");
    GE_EXPECT_DEATH(GE_ASSERT(value > 5), "GE_ASSERT failed: value > 5");
}

TEST_CASE("a failed GE_VERIFY stops")
{
    GE_EXPECT_DEATH(GE_VERIFY(counted(false), "verify {}", "message"), "GE_VERIFY failed: counted(false)");
    GE_EXPECT_DEATH(GE_VERIFY(counted(false), "verify {}", "message"), "verify message");
}

TEST_CASE("GE_UNREACHABLE stops")
{
    GE_EXPECT_DEATH(static_cast<void>(mode_value(7)), "unknown mode 7");
}

TEST_CASE("misusing a Result stops")
{
    const ge::Result<int> failed = ge::unexpected(ge::ErrorCode::not_found);
    GE_EXPECT_DEATH(static_cast<void>(failed.value()), "Result::value() on an error");
    const ge::Result<int> fine = 5;
    GE_EXPECT_DEATH(static_cast<void>(fine.error()), "Result::error() on a value");
}

#endif
