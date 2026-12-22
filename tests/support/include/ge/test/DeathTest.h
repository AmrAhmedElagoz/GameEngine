#pragma once

// Death tests (D5) and the GE_ENSURE recorder (D4) for unit tests.
//
// NOTE FOR STREAM C (owner of F0.7): first version, written by stream A for F1.2
// (2026-12-20), as the note in cmake/GETesting.cmake announced. Replace or
// extend it; keep GE_EXPECT_DEATH's meaning or update its callers.
//
//   GE_EXPECT_DEATH(GE_ASSERT(x == 2, "x was {}", x), "x was 1");
//
// The test binary is run again in a child process, filtered to the current
// test case, with GE_DEATH_TEST naming this statement. In the child the
// statement runs in death-test mode, where a failed assert exits with
// ge::kAssertExitCode instead of aborting (no debugger break, no dialogs); the
// parent checks that exit code and that the child's output contains the text.
// Every other GE_EXPECT_DEATH in the child is skipped. A statement that does
// not stop the child fails the test.
//
// Gotcha (D5): with DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS a failed
// REQUIRE does not stop the test case; code after it still runs.

#include <doctest/doctest.h>

#include <string>

#include "ge/base/Assert.h"

namespace ge::test {

struct DeathOutcome {
    bool started = false;  // the child process could be started
    int exit_code = -1;    // its exit code, or -signal on Linux
    std::string output;    // its stdout and stderr together

    [[nodiscard]] bool contains(const char* text) const { return output.find(text) != std::string::npos; }
};

// True if the environment variable GE_SKIP_DEATH_TESTS is set: every GE_EXPECT_DEATH
// does nothing. For runs under an emulator, where each child process is a second
// emulator that can fail for its own reasons (tests/build, the SDE tests). The first
// skipped statement prints a note.
[[nodiscard]] bool death_tests_skipped();
// True in a death-test child (GE_DEATH_TEST is set).
[[nodiscard]] bool in_death_test_child();
// True in the child for this statement.
[[nodiscard]] bool is_death_test_for(const char* statement_id);
// Child: the statement returned. Reports it and exits with a failure code.
[[noreturn]] void death_statement_returned(const char* statement_id);
// Parent: runs the current test case in a child process for this statement.
[[nodiscard]] DeathOutcome run_death_test(const char* statement_id);

// Records every failed GE_ENSURE while alive (record and continue, D4).
class EnsureRecorder {
public:
    EnsureRecorder();
    ~EnsureRecorder();
    EnsureRecorder(const EnsureRecorder&) = delete;
    EnsureRecorder& operator=(const EnsureRecorder&) = delete;

    [[nodiscard]] int count() const;
    [[nodiscard]] const std::string& last_message() const;
    [[nodiscard]] const std::string& last_expression() const;
    [[nodiscard]] int last_line() const;

private:
    EnsureHandler m_previous;
};

namespace detail {
void set_current_test_name(const char* name);
void initialize_test_process();  // test main(): dialogs off, death-test mode
}  // namespace detail

}  // namespace ge::test

#define GE_TEST_STRINGIFY_(x) #x
#define GE_TEST_STRINGIFY(x) GE_TEST_STRINGIFY_(x)

#define GE_EXPECT_DEATH(statement, expected_text)                                                  \
    do {                                                                                           \
        static constexpr const char* ge_death_id = __FILE__ ":" GE_TEST_STRINGIFY(__LINE__);       \
        if (::ge::test::in_death_test_child()) {                                                   \
            if (::ge::test::is_death_test_for(ge_death_id)) {                                      \
                statement;                                                                         \
                ::ge::test::death_statement_returned(ge_death_id);                                 \
            }                                                                                      \
        } else if (!::ge::test::death_tests_skipped()) {                                           \
            const ::ge::test::DeathOutcome ge_death = ::ge::test::run_death_test(ge_death_id);     \
            INFO("death test child output:\n" << ge_death.output);                                 \
            CHECK(ge_death.started);                                                               \
            CHECK(ge_death.exit_code == ::ge::kAssertExitCode);                                    \
            CHECK(ge_death.contains(expected_text));                                               \
        }                                                                                          \
    } while (false)
