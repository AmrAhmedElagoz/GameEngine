// F5.14: how ge/os/StackTrace.h is meant to be used.

#include <doctest/doctest.h>

#include <cstring>

#include "ge/base/Assert.h"
#include "ge/os/StackTrace.h"

#if !defined(_WIN32)
#    include <csignal>
#    include <unistd.h>
#endif

using ge::u32;
using ge::u64;
using ge::usize;

namespace {

// --- What os::initialize() does (F5.1) ---------------------------------------------

void install_assert_hooks()
{
    ge::set_assert_hooks({.print_stack = &ge::os::print_stack_trace});
}

// --- A debug-only tracker: capture now, look up names only if it is ever printed ----

struct Allocation {
    u64 frames[8];
    u32 frame_count;
};

void remember(Allocation& allocation)
{
    allocation.frame_count = ge::os::capture_stack_trace(allocation.frames, 8, /*skip=*/1);
}

// Logging (F1.4) takes one message per line, the way this writer does.
struct Report {
    u32 lines = 0;

    static void add_line(void* user_data, const char* line, usize length)
    {
        auto& report = *static_cast<Report*>(user_data);
        CHECK(std::strlen(line) == length);
        ++report.lines;
    }
};

void report_leak(const Allocation& allocation)
{
    Report report;
    ge::os::write_stack_trace(allocation.frames, allocation.frame_count, &Report::add_line, &report);
    CHECK(report.lines >= allocation.frame_count);
}

// --- The crash handler's shape (F5.12) -----------------------------------------------

// Static: a signal stack is too small for it, and a crash may not allocate.
constinit ge::os::CrashStackTrace g_crash_trace{};

#if !defined(_WIN32)
void on_crash(int signal, siginfo_t*, void* context)
{
    ge::os::capture_crash_stack_trace(g_crash_trace, context);
    // F5.12: write g_crash_trace's frames and modules to the crash file with write(),
    // copy the log rings, then die with the signal's default action.
    std::signal(signal, SIG_DFL);
    raise(signal);
}
#endif

}  // namespace

TEST_CASE("stack trace example")
{
    install_assert_hooks();

    Allocation allocation{};
    remember(allocation);
    report_leak(allocation);

    ge::os::capture_crash_stack_trace(g_crash_trace, nullptr);  // outside a crash, too
    for (u32 i = 0; i < g_crash_trace.frame_count; ++i) {
        const ge::os::CrashFrame& frame = g_crash_trace.frames[i];
        if (frame.module != ge::os::CrashFrame::kNoModule) {
            CHECK(frame.module < g_crash_trace.module_count);
        }
    }
#if !defined(_WIN32)
    (void)&on_crash;
#endif

    ge::set_assert_hooks({});  // leave the process as it was
}
