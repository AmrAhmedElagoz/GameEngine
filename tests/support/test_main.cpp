// The doctest main() linked into every unit-test binary (cmake/GETesting.cmake).
// Minimal harness by stream A; F0.7 (stream C) owns and extends it.
//   - records the running test case, so a death test can run it again in a
//     child process (ge/test/DeathTest.h);
//   - in a death-test child, switches asserts to death-test mode (D5);
//   - on Windows, turns off every dialog that could block CI (D5).

#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "ge/test/DeathTest.h"

namespace {

// A doctest listener that only notes which test case is running.
struct CurrentTestListener : doctest::IReporter {
    explicit CurrentTestListener(const doctest::ContextOptions&) {}
    void report_query(const doctest::QueryData&) override {}
    void test_run_start() override {}
    void test_run_end(const doctest::TestRunStats&) override {}
    void test_case_start(const doctest::TestCaseData& data) override
    {
        ge::test::detail::set_current_test_name(data.m_name);
    }
    void test_case_reenter(const doctest::TestCaseData&) override {}
    void test_case_end(const doctest::CurrentTestCaseStats&) override {}
    void test_case_exception(const doctest::TestCaseException&) override {}
    void subcase_start(const doctest::SubcaseSignature&) override {}
    void subcase_end() override {}
    void log_assert(const doctest::AssertData&) override {}
    void log_message(const doctest::MessageData&) override {}
    void test_case_skipped(const doctest::TestCaseData&) override {}
};

}  // namespace

REGISTER_LISTENER("ge_current_test", 1, CurrentTestListener);

int main(int argc, char** argv)
{
    ge::test::detail::initialize_test_process();
    doctest::Context context(argc, argv);
    return context.run();
}
