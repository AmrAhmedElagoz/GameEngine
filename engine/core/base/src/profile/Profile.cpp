// Profiling markers: the profiler's lifetime and switches (F1.5; R17). See
// ge/base/Profile.h.

#include "ge/base/Profile.h"

#if GE_ENABLE_PROFILING
#    include <cstdlib>
#    include <mutex>

#    if defined(_MSC_VER)
#        include <intrin.h>  // __cpuid (MSVC, clang-cl)
#    else
#        include <cpuid.h>  // __get_cpuid (Clang, GCC)
#    endif

#    include "ge/base/Log.h"
#endif

namespace ge {

#if GE_ENABLE_PROFILING

namespace detail {
constinit std::atomic<u8> g_profiler_state{0};
}  // namespace detail

namespace {

// Start and stop only: cold, and never taken by a marker.
std::mutex g_lifetime_mutex;

// Set by the first stop, under the mutex. Tracy is started at most once per process:
// its startup sets up only the calling thread's producer state, so a second start
// after a stop would leave other threads' state from the first run (untested in
// Tracy, and not something to find out in a capture).
bool g_profiler_stopped = false;

// Tracy reads time with RDTSC and calls exit(1) in its startup when the TSC is
// not invariant (CPUID 0x80000007, EDX bit 8). Checked here first, so a Profile
// build on such a machine runs without the profiler instead of ending.
bool tsc_is_invariant() noexcept
{
    // Tracy's own override. The CRT deprecates getenv; _dupenv_s copies the value.
#    if defined(_MSC_VER)
    char* skip = nullptr;
    usize skip_length = 0;
    const bool skip_check = _dupenv_s(&skip, &skip_length, "TRACY_NO_INVARIANT_CHECK") == 0 && skip != nullptr
        && skip[0] == '1';
    std::free(skip);
#    else
    const char* skip = std::getenv("TRACY_NO_INVARIANT_CHECK");
    const bool skip_check = skip != nullptr && skip[0] == '1';
#    endif
    if (skip_check) {
        return true;
    }
#    if defined(_MSC_VER)
    int regs[4] = {};
    __cpuid(regs, static_cast<int>(0x80000000u));
    if (static_cast<unsigned>(regs[0]) < 0x80000007u) {
        return false;
    }
    __cpuid(regs, static_cast<int>(0x80000007u));
    return (static_cast<unsigned>(regs[3]) & (1u << 8)) != 0;
#    else
    unsigned eax = 0;
    unsigned ebx = 0;
    unsigned ecx = 0;
    unsigned edx = 0;
    // __get_cpuid checks the highest extended leaf itself.
    if (__get_cpuid(0x80000007u, &eax, &ebx, &ecx, &edx) == 0) {
        return false;
    }
    return (edx & (1u << 8)) != 0;
#    endif
}

}  // namespace

bool profiler_start() noexcept
{
    const std::scoped_lock lock(g_lifetime_mutex);
    if (detail::profiler_on()) {
        return true;
    }
    if (g_profiler_stopped) {
        GE_LOG(core, warning, "profiler not started: it already ran and stopped in this process (Tracy starts once)");
        return false;
    }
    if (!tsc_is_invariant()) {
        GE_LOG(core, warning,
               "profiler not started: this CPU has no invariant TSC (set TRACY_NO_INVARIANT_CHECK=1 to start it "
               "anyway)");
        return false;
    }
    ___tracy_startup_profiler();
    // Release: a thread that sees the bit also sees what the startup created.
    detail::g_profiler_state.fetch_or(detail::kProfilerRunning, std::memory_order_release);
    return true;
}

void profiler_stop() noexcept
{
    const std::scoped_lock lock(g_lifetime_mutex);
    if (!detail::profiler_on()) {
        return;
    }
    // Markers stop calling Tracy first. Other threads must already have stopped
    // (Profile.h); Tracy's own threads are joined by the shutdown.
    detail::g_profiler_state.fetch_and(static_cast<u8>(~detail::kProfilerRunning), std::memory_order_acq_rel);
    ___tracy_shutdown_profiler();
    g_profiler_stopped = true;
}

bool profiler_running() noexcept
{
    return detail::profiler_on();
}

void set_profiler_memory_events(bool enabled) noexcept
{
    if (enabled) {
        detail::g_profiler_state.fetch_or(detail::kProfilerMemory, std::memory_order_relaxed);
    } else {
        detail::g_profiler_state.fetch_and(static_cast<u8>(~detail::kProfilerMemory), std::memory_order_relaxed);
    }
}

bool profiler_memory_events() noexcept
{
    return (detail::g_profiler_state.load(std::memory_order_relaxed) & detail::kProfilerMemory) != 0;
}

void profiler_set_thread_name(const char* name) noexcept
{
    // Tracy keeps the names in memory its shutdown frees, so only while it runs.
    if (name != nullptr && detail::profiler_on()) {
        ___tracy_set_thread_name(name);
    }
}

#else  // profiling compiled out (Shipping): no Tracy call, so no Tracy code is linked

bool profiler_start() noexcept
{
    return false;
}
void profiler_stop() noexcept
{
}
bool profiler_running() noexcept
{
    return false;
}
void set_profiler_memory_events(bool) noexcept
{
}
bool profiler_memory_events() noexcept
{
    return false;
}
void profiler_set_thread_name(const char*) noexcept
{
}

#endif

}  // namespace ge
