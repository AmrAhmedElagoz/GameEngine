// F6, plan 2.1: what the job system itself costs, on one worker.
//
//   empty job, batch of 256      run() of 256 jobs that do nothing, and wait() for them: the
//                                budget (100 ns per job). wait() runs them on the caller's own
//                                stack, as in any code that queues jobs and then waits.
//   the same, caller parked      the last job queued belongs to another counter, so wait()
//                                parks the caller and the worker's loop runs all of them
//   run + wait of one job        also the smallest thing a program can do with the API
//   fork-join tree               jobs that start two jobs and wait, 255 in all
//   parallel_for, empty batches  256 batches that do nothing, per batch
//   Mutex                        lock() and unlock() without anybody else
//
// All of it runs in a job on worker 1, pinned to the session's CPU, while the main thread
// sleeps: with one thread, nothing is stolen or woken, and the numbers and instruction counts
// repeat. What threads cost each other is in scaling_benchmark.cpp and wake_benchmark.cpp.

#include <atomic>
#include <cstdio>

#include "ge/base/Types.h"
#include "ge/bench/Bench.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Futex.h"

using ge::f64;
using ge::u32;
using ge::usize;
using ge::jobs::Counter;
using ge::jobs::JobDecl;
using ge::jobs::JobRange;

namespace {

constexpr u32 kBatch = 256;
constexpr u32 kTreeDepth = 7;
constexpr u32 kTreeJobs = (2U << kTreeDepth) - 1;  // 255

void empty_job(void*)
{
}

void tree_job(u32 depth) noexcept
{
    if (depth == 0) {
        return;
    }
    Counter done;
    ge::jobs::run([depth] { tree_job(depth - 1); }, &done);
    ge::jobs::run([depth] { tree_job(depth - 1); }, &done);
    ge::jobs::wait(done);
}

void time_case(ge::bench::Session& session, const char* name, u32 ops, auto&& fn, f64 budget = 0)
{
    const f64 ns = session.time(name, ops, fn, budget);
    if (session.mode() == ge::bench::Mode::timing) {
        std::printf("  %-32s %7.2f ns\n", name, ns);
    }
}

void run_cases(ge::bench::Session& session)
{
    ge::bench::pin_this_thread();  // worker 1, which runs everything from here on
    JobDecl decls[kBatch];
    for (JobDecl& decl : decls) {
        decl.entry = &empty_job;
    }

    time_case(
        session, "empty job, batch of 256", kBatch,
        [&] {
            Counter done;
            ge::jobs::run(decls, &done);
            ge::jobs::wait(done);
        },
        100);
    time_case(session, "empty job, one run() each", kBatch, [&] {
        Counter done;
        for (const JobDecl& decl : decls) {
            ge::jobs::run(decl, &done);
        }
        ge::jobs::wait(done);
    });
    time_case(session, "empty job, caller parked", kBatch, [&] {
        Counter done;
        Counter other;
        ge::jobs::run(decls, &done);
        ge::jobs::run(decls[0], &other);
        ge::jobs::wait(done);
        ge::jobs::wait(other);
    });
    time_case(session, "run + wait of one job", 1, [&] {
        Counter done;
        ge::jobs::run(decls[0], &done);
        ge::jobs::wait(done);
    });
    time_case(session, "fork-join tree, per job", kTreeJobs, [] { tree_job(kTreeDepth); });
    time_case(session, "parallel_for, empty batch", kBatch,
              [] { ge::jobs::parallel_for(kBatch, 1, [](JobRange range) { ge::bench::keep(range.begin); }); });
    ge::jobs::Mutex mutex;
    time_case(session, "Mutex lock + unlock", 1, [&] {
        const ge::jobs::ScopedLock lock(mutex);
        ge::bench::keep(mutex);
    });
}

struct Main {
    ge::bench::Session* session = nullptr;
    std::atomic<u32> ended{0};
};

}  // namespace

int main(int argc, char** argv)
{
    // Not pinned here: the worker would inherit it.
    ge::bench::Session session(
        argc, argv, {.name = "jobs_overhead", .title = "what a job costs, on one worker", .pin = ge::bench::Pin::none});
    // The profiler as in a game: on, with nobody connected (plan 2.1).
    const bool profiler = session.mode() == ge::bench::Mode::timing;
    // The cases run on a small stack, like most jobs, but nanobench needs a bit more.
    if (!ge::os::initialize({.app_name = "bench", .start_profiler = profiler, .video = false, .gamepads = false})
        || !ge::jobs::initialize({.workers = 1, .small_stack = 256 * usize{1024}})) {
        std::fputs("cannot start the job system\n", stderr);
        return 1;
    }
    Main state{.session = &session};
    ge::jobs::run([&state] {
        run_cases(*state.session);
        state.ended.store(1, std::memory_order_release);
        ge::os::futex_wake(state.ended, 1);
    });
    // Not in jobs::wait(), where the main thread would take jobs, too.
    while (state.ended.load(std::memory_order_acquire) == 0) {
        ge::os::futex_wait(state.ended, 0);
    }
    ge::jobs::shutdown();
    ge::os::shutdown();
    return 0;
}
