// F1.4: the logging budgets of the phase 1 plan (section 2.1), caller side.
//
//   disabled   GE_LOG on a level the category filters out: budget 2 ns
//   enabled    GE_LOG of a short message with two arguments, written into the
//              thread's ring while the writer runs: budget 150 ns
//   enabled xN the same on N threads at once (1 to 16), each into its own ring;
//              the median and slowest thread's ns per message: how logging
//              scales when many threads log (messages are ordered by a clock
//              stamp, with no shared counter).
//
// An instruction run (bench.py --instructions, per PR) counts only the disabled
// case, before the writer starts: callgrind counts every thread while a region
// is open, and the enabled cases depend on the writer and on scheduling.
//
// The enabled cases log in bursts smaller than a ring, then wait for the
// writer outside the timing, so they measure the caller and never a full ring.
// In the threaded case all threads start each burst together (a spinning
// barrier), so the bursts overlap.
// The writer thread uses os's futex waits, as os sets it up, and writes to a
// sink that does nothing (console off). The number is the median of several
// runs, best and worst next to it. Use Profile or Shipping.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "ge/base/Log.h"
#include "ge/base/LogWriter.h"
#include "ge/base/ThreadHooks.h"
#include "ge/base/Types.h"
#include "ge/bench/Bench.h"
#include "ge/os/Futex.h"

GE_DECLARE_LOG_CATEGORY(bench);
GE_DEFINE_LOG_CATEGORY(bench, info);

namespace {

using Clock = std::chrono::steady_clock;

// Smaller in a smoke run; set in main().
int g_runs = 7;
int g_disabled_calls = 100'000'000;
int g_bursts = 2000;
constexpr int kBurstSize = 400;  // about 80 bytes per entry: well inside a 64 KiB ring
int g_threaded_bursts = 500;

ge::bench::Session* g_session = nullptr;
constexpr int kThreadCounts[] = {1, 2, 4, 8, 16};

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
    for (int i = 0; i < g_disabled_calls; ++i) {
        GE_LOG(bench, debug, "frame {} value {}", i, 3.5);
    }
    return ns_since(start, g_disabled_calls);
}

double enabled_run()
{
    double total_ns = 0;
    for (int burst = 0; burst < g_bursts; ++burst) {
        const Clock::time_point start = Clock::now();
        for (int i = 0; i < kBurstSize; ++i) {
            GE_LOG(bench, info, "frame {} value {}", i, 3.5);
        }
        total_ns += std::chrono::duration<double, std::nano>(Clock::now() - start).count();
        ge::flush_log();  // not timed
    }
    return total_ns / (static_cast<double>(g_bursts) * kBurstSize);
}

// All threads wait until the last one arrives. Spins (yielding), so a burst
// starts on every thread at once; a futex wake would stagger them by
// microseconds, longer than part of a burst.
class SpinBarrier {
public:
    explicit SpinBarrier(int count) : m_count(count) {}
    void arrive_and_wait()
    {
        const int generation = m_generation.load(std::memory_order_acquire);
        if (m_arrived.fetch_add(1, std::memory_order_acq_rel) + 1 == m_count) {
            m_arrived.store(0, std::memory_order_relaxed);
            m_generation.store(generation + 1, std::memory_order_release);
            return;
        }
        while (m_generation.load(std::memory_order_acquire) == generation) {
            std::this_thread::yield();
        }
    }

private:
    const int m_count;
    std::atomic<int> m_arrived{0};
    std::atomic<int> m_generation{0};
};

// N threads log their bursts at the same time. Returns each thread's ns per
// message, sorted.
std::vector<double> threaded_run(int threads)
{
    SpinBarrier barrier(threads);
    std::vector<double> per_thread(static_cast<std::size_t>(threads));
    std::vector<std::thread> pool;
    pool.reserve(static_cast<std::size_t>(threads));
    for (int t = 0; t < threads; ++t) {
        pool.emplace_back([&, t] {
            const std::string name = "bench " + std::to_string(t);
            ge::on_thread_start(name.c_str());
            double total_ns = 0;
            for (int burst = 0; burst < g_threaded_bursts; ++burst) {
                barrier.arrive_and_wait();
                const Clock::time_point start = Clock::now();
                for (int i = 0; i < kBurstSize; ++i) {
                    GE_LOG(bench, info, "frame {} value {}", i, 3.5);
                }
                total_ns += std::chrono::duration<double, std::nano>(Clock::now() - start).count();
                barrier.arrive_and_wait();
                if (t == 0) {
                    ge::flush_log();  // not timed; the others wait at the next barrier
                }
            }
            per_thread[static_cast<std::size_t>(t)] = total_ns / (static_cast<double>(g_threaded_bursts) * kBurstSize);
            ge::on_thread_exit();
        });
    }
    for (std::thread& thread : pool) {
        thread.join();
    }
    std::sort(per_thread.begin(), per_thread.end());
    return per_thread;
}

double median_of(std::vector<double> values)
{
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

void report(const char* name, std::vector<double> runs, double budget, const char* extra = "")
{
    std::sort(runs.begin(), runs.end());
    const double median = runs[runs.size() / 2];
    g_session->record(name, median, "ns", budget);
    std::printf("%-11s %8.2f ns  (best %.2f, worst %.2f)  budget %.0f ns  %s%s\n", name, median, runs.front(),
                runs.back(), budget, median <= budget ? "ok" : "OVER", extra);
}

}  // namespace

int main(int argc, char** argv)
{
    // Not pinned as a whole: the writer and the threaded runs start threads, which
    // would inherit the pin. The single-threaded runs pin their own thread.
    ge::bench::Session session(argc, argv,
                               {.name = "base_log", .title = "logging, caller side", .pin = ge::bench::Pin::none});
    g_session = &session;
    g_runs = session.pick(7, 1);
    g_disabled_calls = session.pick(100'000'000, 10'000);
    g_bursts = session.pick(2000, 5);
    g_threaded_bursts = session.pick(500, 2);

    if (session.mode() == ge::bench::Mode::instructions) {
        g_disabled_calls = 100'000;  // as Session::time() counts
        ge::on_thread_start("bench");
        static_cast<void>(disabled_run());  // warm-up, not counted
        {
            const ge::bench::Counted counted = session.count("disabled", static_cast<ge::u64>(g_disabled_calls));
            static_cast<void>(disabled_run());
        }
        ge::on_thread_exit();
        return 0;
    }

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
        ge::bench::pin_this_thread();
        ge::on_thread_start("bench");
        for (int run = 0; run < g_runs; ++run) {
            disabled.push_back(disabled_run());
            enabled.push_back(enabled_run());
        }
        ge::on_thread_exit();
    });
    bench.join();

    // Per thread count: the median over runs of the median thread, and of the
    // slowest thread.
    std::vector<std::vector<double>> median_thread(std::size(kThreadCounts));
    std::vector<std::vector<double>> slowest_thread(std::size(kThreadCounts));
    for (int run = 0; run < g_runs; ++run) {
        for (std::size_t i = 0; i < std::size(kThreadCounts); ++i) {
            const std::vector<double> per_thread = threaded_run(kThreadCounts[i]);
            median_thread[i].push_back(per_thread[per_thread.size() / 2]);
            slowest_thread[i].push_back(per_thread.back());
        }
    }
    ge::stop_log_writer();
    writer.join();

    report("disabled", disabled, 2);
    report("enabled", enabled, 150);
    for (std::size_t i = 0; i < std::size(kThreadCounts); ++i) {
        const std::string name = "enabled x" + std::to_string(kThreadCounts[i]);
        char extra[64];
        std::snprintf(extra, sizeof(extra), "  (slowest thread %.2f ns)", median_of(slowest_thread[i]));
        report(name.c_str(), median_thread[i], 150, extra);
        g_session->record((name + " slowest").c_str(), median_of(slowest_thread[i]), "ns");
    }
    return 0;
}
