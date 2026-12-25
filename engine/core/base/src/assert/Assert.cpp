// Assert and ensure failure paths (F1.2). See ge/base/Assert.h.

#include "ge/base/Assert.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>

#include "assert/AssertInternal.h"
#include "ge/base/Log.h"
#include "log/LogInternal.h"

namespace ge {
namespace {

AssertHooks g_hooks;
std::atomic<bool> g_death_test_mode{false};
std::atomic<EnsureHandler> g_ensure_handler{nullptr};

// One report at a time: a second thread that fails while the first reports
// waits here; the first ends the process.
std::atomic_flag g_reporting = ATOMIC_FLAG_INIT;
// A failure inside the failure path (e.g. in a hook) must not recurse.
thread_local bool t_in_failure = false;

#if GE_ENABLE_ASSERTS
constexpr usize kMessageCapacity = 1024;
#endif
constexpr usize kReportCapacity = 2048;

// A fixed buffer that never allocates; text past the end is cut.
struct Text {
    char data[kReportCapacity];
    usize size = 0;

    void append(const char* text)
    {
        for (; text != nullptr && *text != '\0' && size + 1 < sizeof(data); ++text) {
            data[size++] = *text;
        }
        data[size] = '\0';
    }
    void append_int(int value)
    {
        char digits[16];
        int count = 0;
        unsigned int v = value < 0 ? 0u : static_cast<unsigned int>(value);
        do {
            digits[count++] = static_cast<char>('0' + v % 10u);
            v /= 10u;
        } while (v != 0u && count < 15);
        while (count > 0 && size + 1 < sizeof(data)) {
            data[size++] = digits[--count];
        }
        data[size] = '\0';
    }
};

// Default: through the log, after what was logged before it (stderr until os
// adds sinks).
void write_text(LogLevel level, const Text& text) noexcept
{
    if (g_hooks.write != nullptr) {
        g_hooks.write(text.data, text.size);
        return;
    }
    detail::log_write_report(level, text.data, text.size);
}

// Profile and Shipping keep only what fatal_error needs: the assert and ensure
// failure paths exist where the checks do (Assert.h).
#if GE_ENABLE_ASSERTS
// "GE_ASSERT failed: index < size\n  at file:42\n  index 5 out of range 3\n"
Text format_report(const char* macro, const char* outcome, const char* expression, const char* file, int line,
                   const char* message)
{
    Text text;
    text.append(macro);
    text.append(outcome);
    text.append(expression);
    text.append("\n  at ");
    text.append(file);
    text.append(":");
    text.append_int(line);
    text.append("\n");
    if (message != nullptr && *message != '\0') {
        text.append("  ");
        text.append(message);
        text.append("\n");
    }
    return text;
}
#endif  // GE_ENABLE_ASSERTS

// Stops: kAssertExitCode in death-test mode, otherwise after the debugger hook,
// abort() (the crash handler runs).
[[noreturn]] void finish() noexcept
{
    if (g_hooks.print_stack != nullptr) {
        g_hooks.print_stack();
    }
    if (g_death_test_mode.load(std::memory_order_relaxed)) {
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(kAssertExitCode);
    }
    if (g_hooks.break_if_debugger_attached != nullptr) {
        g_hooks.break_if_debugger_attached();
    }
    std::abort();
}

// Writes the report, then stops.
[[noreturn]] void stop(const Text& report) noexcept
{
    write_text(LogLevel::fatal, report);
    finish();
}

// One report at a time, and none from inside the failure path.
void enter_failure() noexcept
{
    if (t_in_failure) {
        // A hook failed while reporting: report the original site minimally and stop.
        static const char nested[] = "GE: assert failed while reporting an assert failure\n";
        std::fwrite(nested, 1, sizeof(nested) - 1, stderr);
        std::abort();
    }
    t_in_failure = true;
    while (g_reporting.test_and_set(std::memory_order_acquire)) {
        // Another thread is reporting and will end the process.
    }
}

#if GE_ENABLE_ASSERTS
[[noreturn]] void fail(const detail::AssertSite& site, const char* message) noexcept
{
    enter_failure();
    stop(format_report(site.macro, " failed: ", site.expression, site.file, site.line, message));
}

void format_message(char (&buffer)[kMessageCapacity], fmt::string_view format, fmt::format_args args) noexcept
{
    const auto result = fmt::vformat_to_n(buffer, kMessageCapacity - 1, format, args);
    *result.out = '\0';
}

bool report_ensure(detail::EnsureSite& site, const char* message) noexcept
{
    const EnsureReport report{site.site.expression, site.site.file, site.site.line, message};
    // An installed handler (tests) sees every failure.
    if (const EnsureHandler handler = g_ensure_handler.load(std::memory_order_acquire); handler != nullptr) {
        handler(report);
        return false;
    }
    // The default report: once per call site; later failures only return false.
    std::atomic_ref<int> reported(site.reported);
    if (reported.exchange(1, std::memory_order_relaxed) != 0) {
        return false;
    }
    write_text(LogLevel::error,
               format_report("GE_ENSURE", " failed: ", report.expression, report.file, report.line, message));
    if (g_hooks.print_stack != nullptr) {
        g_hooks.print_stack();
    }
    if (!g_death_test_mode.load(std::memory_order_relaxed) && g_hooks.break_if_debugger_attached != nullptr) {
        g_hooks.break_if_debugger_attached();
    }
    return false;
}
#endif  // GE_ENABLE_ASSERTS

}  // namespace

void set_assert_hooks(const AssertHooks& hooks) noexcept
{
    g_hooks = hooks;
}

void set_assert_death_test_mode(bool enabled) noexcept
{
    g_death_test_mode.store(enabled, std::memory_order_relaxed);
}

EnsureHandler set_ensure_handler(EnsureHandler handler) noexcept
{
    return g_ensure_handler.exchange(handler, std::memory_order_acq_rel);
}

namespace detail {

#if GE_ENABLE_ASSERTS
void assert_failed(const AssertSite& site) noexcept
{
    fail(site, nullptr);
}

void assert_failed_message(const AssertSite& site, fmt::string_view format, fmt::format_args args) noexcept
{
    char message[kMessageCapacity];
    format_message(message, format, args);
    fail(site, message);
}
#endif  // GE_ENABLE_ASSERTS

void fatal_error(const char* text) noexcept
{
    enter_failure();
    Text report;
    report.append(text);
    report.append("\n");
    stop(report);
}

void stop_after_fatal_log() noexcept
{
    enter_failure();
    finish();
}

#if GE_ENABLE_ASSERTS
bool ensure_failed(EnsureSite& site) noexcept
{
    return report_ensure(site, nullptr);
}

bool ensure_failed_message(EnsureSite& site, fmt::string_view format, fmt::format_args args) noexcept
{
    char message[kMessageCapacity];
    format_message(message, format, args);
    return report_ensure(site, message);
}
#endif  // GE_ENABLE_ASSERTS

}  // namespace detail
}  // namespace ge
