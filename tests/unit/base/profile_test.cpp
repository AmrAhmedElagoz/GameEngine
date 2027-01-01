// F1.5 profiling markers: no-ops before the profiler starts, Tracy started and
// stopped with markers on several threads, no restart after the stop, memory events from the engine heap,
// nothing at all when profiling is compiled out.
//
// No Tracy viewer connects here, so the zones Tracy is asked for are not
// recorded (on-demand mode). The tests check that every marker is safe in each
// state: with TRACY_MANUAL_LIFETIME, a call into Tracy before its start or after
// its stop would dereference freed or missing state and crash.

#include <doctest/doctest.h>

#include <cstdlib>
#include <thread>
#include <vector>

#include "ge/base/Allocator.h"
#include "ge/base/Profile.h"
#include "ge/base/ThreadHooks.h"

namespace {

int g_evaluated = 0;

// Tracy starts system tracing when the process may (admin on Windows, which CI
// runners are; root on Linux): the machine-wide kernel logger, perf sampling. A
// test must not, and under Wine it calls an ETW function Wine lacks and aborts.
// Set by the SDE tests (tests/build): under the emulator, Tracy's start (its
// threads, its memory reservations) made Pin fail on Windows CI. unit.base
// starts it without SDE.
[[maybe_unused]] bool profiler_start_skipped()
{
#if defined(_WIN32)
    char* value = nullptr;
    std::size_t length = 0;
    const bool set = _dupenv_s(&value, &length, "GE_SKIP_PROFILER_START") == 0 && value != nullptr;
    std::free(value);
    return set;
#else
    return std::getenv("GE_SKIP_PROFILER_START") != nullptr;
#endif
}

[[maybe_unused]] void disable_system_tracing()  // unused in Shipping
{
#if defined(_WIN32)
    _putenv_s("TRACY_NO_SYS_TRACE", "1");
#else
    setenv("TRACY_NO_SYS_TRACE", "1", 1);
#endif
}

[[maybe_unused]] int count_evaluation()  // unused in Shipping, where markers are empty
{
    ++g_evaluated;
    return 0;
}

// Every marker once, in the order a frame of engine code could use them.
void use_every_marker()
{
    GE_PROFILE_SCOPE;
    {
        GE_PROFILE_SCOPE_N("inner");
        GE_PROFILE_SCOPE_DYNAMIC("named at run time");
        ge::FiberContext* const thread = ge::current_fiber_context();
        ge::FiberContext fiber;
        fiber.profiler_name = "profile_test fiber";
        GE_PROFILE_FIBER_SWITCH(fiber);
        ge::set_current_fiber_context(&fiber);
        {
            GE_PROFILE_SCOPE_N("on the fiber");
            ge::profiler_message("message");
        }
        if (thread != nullptr) {
            GE_PROFILE_FIBER_SWITCH(*thread);
        }
        ge::set_current_fiber_context(thread);
    }
    int block = 0;
    GE_PROFILE_ALLOC(&block, sizeof(block));
    GE_PROFILE_FREE(&block);
    GE_PROFILE_FRAME;
    static_cast<void>(block);  // Shipping: the markers above are empty
}

// The heap and operator new/delete report to Tracy when memory events are on.
void allocate_from_every_heap()
{
    ge::HeapAlloc<> heap;
    void* block = heap.allocate(250, 16);
    // mimalloc grows within the block's size class; the system heap never grows.
    const ge::usize size = heap.try_grow_in_place(block, 250, 256) ? 256 : 250;
    heap.deallocate(block, size);
    std::vector<int> values(100, 1);
    CHECK(values.size() == 100);
}

}  // namespace

TEST_CASE("before profiler_start every marker is a no-op, and the memory switch only records a wish")
{
    REQUIRE_FALSE(ge::profiler_running());
    use_every_marker();
    ge::set_profiler_memory_events(true);
#if GE_ENABLE_PROFILING
    CHECK(ge::profiler_memory_events());
#endif
    allocate_from_every_heap();  // memory events wanted, but Tracy is not there to call
    GE_PROFILE_THREAD_NAME("not running");
    ge::set_profiler_memory_events(false);
    CHECK_FALSE(ge::profiler_memory_events());
    ge::profiler_stop();  // stopping a profiler that never ran does nothing
    CHECK_FALSE(ge::profiler_running());
}

#if GE_ENABLE_PROFILING

TEST_CASE("the profiler starts once, takes markers from several threads, and stops")
{
    REQUIRE_FALSE(ge::profiler_running());
    if (profiler_start_skipped()) {
        MESSAGE("GE_SKIP_PROFILER_START is set (run under SDE): Tracy not started");
        return;
    }
    disable_system_tracing();
    if (!ge::profiler_start()) {
        // A CPU without an invariant TSC (some virtual machines, emulators):
        // profiler_start logged a warning and markers stay no-ops.
        MESSAGE("profiler not started on this CPU; checking that markers stay no-ops");
        CHECK_FALSE(ge::profiler_running());
        use_every_marker();
        return;
    }
    CHECK(ge::profiler_running());
    CHECK(ge::profiler_start());  // a second start does nothing
    ge::set_profiler_memory_events(true);

    constexpr int kThreads = 8;
    constexpr int kRounds = 2000;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([] {
            ge::on_thread_start("profiled");  // also names the thread in Tracy
            for (int i = 0; i < kRounds; ++i) {
                use_every_marker();
                if (i % 100 == 0) {
                    allocate_from_every_heap();
                }
            }
            ge::on_thread_exit();
        });
    }
    use_every_marker();
    allocate_from_every_heap();
    for (std::thread& thread : threads) {
        thread.join();
    }

    ge::set_profiler_memory_events(false);
    ge::profiler_stop();
    CHECK_FALSE(ge::profiler_running());
    // Tracy runs once per process: no restart after a stop (with a warning in the log).
    CHECK_FALSE(ge::profiler_start());
    CHECK_FALSE(ge::profiler_running());
    // After the stop Tracy's state is freed: markers must not reach it.
    ge::set_profiler_memory_events(true);
    use_every_marker();
    allocate_from_every_heap();
    GE_PROFILE_THREAD_NAME("stopped");
    ge::set_profiler_memory_events(false);
}

TEST_CASE("markers evaluate their arguments only while they report")
{
    REQUIRE_FALSE(ge::profiler_running());
    g_evaluated = 0;
    int block = 0;
    GE_PROFILE_ALLOC(&block, static_cast<ge::usize>(count_evaluation()));
    CHECK(g_evaluated == 0);  // memory events off, profiler off
}

#else  // profiling compiled out (Shipping)

TEST_CASE("with profiling compiled out the profiler never runs and markers evaluate nothing")
{
    CHECK_FALSE(ge::profiler_start());
    CHECK_FALSE(ge::profiler_running());
    ge::set_profiler_memory_events(true);
    CHECK_FALSE(ge::profiler_memory_events());
    g_evaluated = 0;
    int block = 0;
    GE_PROFILE_ALLOC(&block, static_cast<ge::usize>(count_evaluation()));
    GE_PROFILE_FREE((count_evaluation(), &block));
    GE_PROFILE_THREAD_NAME((count_evaluation(), "name"));
    CHECK(g_evaluated == 0);
    static_cast<void>(block);
    use_every_marker();
    ge::profiler_stop();
}

#endif
