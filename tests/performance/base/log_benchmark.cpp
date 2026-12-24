// F1.4: the logging budgets of the phase 1 plan (section 2.1), caller side.
//
//   disabled   GE_LOG on a level the category filters out: budget 2 ns
//   enabled    GE_LOG of a short message with two arguments, written into the
//              thread's ring while the writer runs: budget 150 ns
//
// The enabled case logs in bursts smaller than a ring, then waits for the
// writer outside the timing, so it measures the caller and never a full ring.
// The writer thread uses os's futex waits, as os sets it up, and writes to a
// sink that does nothing (console off). The number is the median of several
// runs, best and worst next to it. Use Profile or Shipping.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

#include "ge/base/Log.h"
#include "ge/base/LogWriter.h"
#include "ge/base/ThreadHooks.h"
#include "ge/base/Types.h"
#include "ge/os/Futex.h"

GE_DECLARE_LOG_CATEGORY(bench);
GE_DEFINE_LOG_CATEGORY(bench, info);

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kRuns = 7;
constexpr int kDisabledCalls = 100'000'000;
constexpr int kBursts = 2000;
constexpr int kBurstSize = 400;  // about 80 bytes per entry: well inside a 64 KiB ring

void null_sink(void*, const ge::LogRecord&, const char*, ge::usize) noexcept
{
}

double ns_since(Clock::time_point start, double count)
{
    return std::chrono::duration<double, std::nano>(Clock::now() - start).count() / count;
}

double disabled_run()
{
    const Clock::time_point start = Clock::now();
    for (int i = 0; i < kDisabledCalls; ++i) {
        GE_LOG(bench, debug, "frame {} value {}", i, 3.5);
    }
    return ns_since(start, kDisabledCalls);
}

double enabled_run()
{
    double total_ns = 0;
    for (int burst = 0; burst < kBursts; ++burst) {
        const Clock::time_point start = Clock::now();
        for (int i = 0; i < kBurstSize; ++i) {
            GE_LOG(bench, info, "frame {} value {}", i, 3.5);
        }
        total_ns += std::chrono::duration<double, std::nano>(Clock::now() - start).count();
        ge::flush_log();  // not timed
    }
    return total_ns / (double{kBursts} * kBurstSize);
}

void report(const char* name, std::vector<double> runs, double budget)
{
    std::sort(runs.begin(), runs.end());
    const double median = runs[runs.size() / 2];
    std::printf("%-9s %8.2f ns  (best %.2f, worst %.2f)  budget %.0f ns  %s\n", name, median, runs.front(), runs.back(),
                budget, median <= budget ? "ok" : "OVER");
}

}  // namespace

int main()
{
    ge::set_log_console_enabled(false);
    ge::LogSink sink;
    sink.write = &null_sink;
    static_cast<void>(ge::add_log_sink(sink));
    ge::LogWaitHooks hooks;
    hooks.wait = &ge::os::futex_wait_for;
    hooks.wake_all = &ge::os::futex_wake_all;
    ge::set_log_wait_hooks(hooks);

    std::thread writer([] {
        ge::on_thread_start("log writer");
        ge::run_log_writer();
        ge::on_thread_exit();
    });
    while (!ge::log_writer_running()) {
        std::this_thread::yield();
    }

    std::vector<double> disabled;
    std::vector<double> enabled;
    std::thread bench([&] {
        ge::on_thread_start("bench");
        for (int run = 0; run < kRuns; ++run) {
            disabled.push_back(disabled_run());
            enabled.push_back(enabled_run());
        }
        ge::on_thread_exit();
    });
    bench.join();
    ge::stop_log_writer();
    writer.join();

    report("disabled", disabled, 2);
    report("enabled", enabled, 150);
    return 0;
}
