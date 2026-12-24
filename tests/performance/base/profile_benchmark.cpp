// F1.5: the profiling budget of the phase 1 plan (section 2.1).
//
//   zone       GE_PROFILE_SCOPE_N with the profiler running, in on-demand mode,
//              no Tracy viewer connected: budget 20 ns (Profile)
//   off        the same zone before profiler_start(): one load and one branch
//   memory     GE_PROFILE_ALLOC + GE_PROFILE_FREE with memory events switched
//              off and the profiler running: what every allocation pays (no
//              budget of its own; part of the allocator's, F2.3)
//
// Tracy runs without system tracing (TRACY_NO_SYS_TRACE=1). Each number is
// the loop with the marker minus the same loop without it, the median of
// several runs, best and worst next to it. Use Profile: in Shipping the markers
// are compiled out and every number is about 0.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "ge/base/Profile.h"
#include "ge/base/ThreadHooks.h"
#include "ge/bench/Bench.h"

namespace {

using Clock = std::chrono::steady_clock;

// Smaller in a quick run (smoke, instruction counts); set in main().
int g_runs = 7;
int g_calls = 20'000'000;

ge::bench::Session* g_session = nullptr;

// Keeps the compiler from merging or removing loop iterations; emits no instruction.
GE_FORCEINLINE void barrier()
{
    std::atomic_signal_fence(std::memory_order_seq_cst);
}

double ns_since(Clock::time_point start)
{
    return std::chrono::duration<double, std::nano>(Clock::now() - start).count() / g_calls;
}

double empty_loop()
{
    const Clock::time_point start = Clock::now();
    for (int i = 0; i < g_calls; ++i) {
        barrier();
    }
    return ns_since(start);
}

double zone_loop()
{
    const Clock::time_point start = Clock::now();
    for (int i = 0; i < g_calls; ++i) {
        GE_PROFILE_SCOPE_N("bench");
        barrier();
    }
    return ns_since(start);
}

double memory_loop()
{
    int block = 0;
    const Clock::time_point start = Clock::now();
    for (int i = 0; i < g_calls; ++i) {
        GE_PROFILE_ALLOC(&block, sizeof(block));
        barrier();
        GE_PROFILE_FREE(&block);
    }
    static_cast<void>(block);
    return ns_since(start);
}

template <class Loop>
void measure(const char* name, Loop loop, double budget)
{
    std::vector<double> runs;
    for (int run = 0; run < g_runs; ++run) {
        const double base = empty_loop();
        const ge::bench::Counted counted = g_session->count(name, static_cast<ge::u64>(g_calls));
        runs.push_back(std::max(0.0, loop() - base));
    }
    std::sort(runs.begin(), runs.end());
    const double median = runs[runs.size() / 2];
    g_session->record(name, median, "ns", budget);
    if (budget > 0) {
        std::printf("%-7s %8.2f ns  (best %.2f, worst %.2f)  budget %.0f ns  %s\n", name, median, runs.front(),
                    runs.back(), budget, median <= budget ? "ok" : "OVER");
    } else {
        std::printf("%-7s %8.2f ns  (best %.2f, worst %.2f)\n", name, median, runs.front(), runs.back());
    }
}

}  // namespace

int main(int argc, char** argv)
{
    ge::bench::Session session(argc, argv, {.name = "base_profile", .title = "Tracy markers"});
    g_session = &session;
    g_runs = session.pick(7, 1);
    g_calls = session.pick(20'000'000, 10'000);
    ge::on_thread_start("main");
    measure("off", zone_loop, 0);
    // No system tracing (kernel logger, perf sampling): it would load the machine
    // while the numbers are taken, and under Wine it aborts.
#if defined(_WIN32)
    _putenv_s("TRACY_NO_SYS_TRACE", "1");
#else
    setenv("TRACY_NO_SYS_TRACE", "1", 1);
#endif
    if (!ge::profiler_start()) {
        ge::on_thread_exit();
#if GE_ENABLE_PROFILING
        std::printf("the profiler did not start on this CPU (no invariant TSC): no zone budget measured\n");
        // valgrind's CPU reports no invariant TSC; anywhere else a missing zone case is a failure.
        return session.mode() == ge::bench::Mode::instructions ? 0 : 1;
#else
        std::printf("profiling is compiled out of this configuration: no zone budget to measure\n");
        return 0;
#endif
    }
    measure("zone", zone_loop, 20);
    measure("memory", memory_loop, 0);
    ge::profiler_stop();
    ge::on_thread_exit();
    return 0;
}
