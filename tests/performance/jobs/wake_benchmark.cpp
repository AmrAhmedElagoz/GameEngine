// F6.6, plan 2.1: threads without work: how fast they start again, and what they cost meanwhile.
//
//   wake, asleep 1 ms    from run() on the main thread to the job's first instruction, while
//                        the worker sleeps. Beside it a bare thread that sleeps on a futex, from
//                        futex_wake() to its first instruction: that is the OS and the CPU, and
//                        no scheduler can be faster. The budget is the difference, at most 5 us
//                        at the median. The absolute times have no budget: a laptop takes 100 us
//                        to leave its deep sleep states
//   asleep 4 and 16 ms   the same, only reported
//   idle at 60 Hz        how much of the whole machine the process uses while each frame has
//                        half a millisecond of short jobs, and nothing else until the next
//                        frame: at most 5 %. "one busy thread" checks the measurement itself:
//                        it must be near 100 % of a CPU
//
// Two things make the difference repeat, and both were wrong by more than the budget before:
//   - Job and bare thread run on the same CPU, the session's, which has slept for the same time.
//     Of two CPUs, one may sleep deeper, or share its core with the busy main thread and be
//     awake. So there is one worker here; the idle part has all of them.
//   - They take turns at random, after times that vary. With fixed turns the job started about
//     6 us later in most runs, most likely because the OS learns from the pattern how deep to
//     sleep. The scheduler's own part is below 1 us.
//
// The main thread spins between two wakes, as a game's is busy when it queues jobs.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <immintrin.h>

#include "ge/base/Log.h"
#include "ge/base/Types.h"
#include "ge/bench/Bench.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Futex.h"
#include "ge/os/SystemInfo.h"
#include "ge/os/Thread.h"

#if defined(_WIN32)
#    include <windows.h>

#    include <intrin.h>  // __rdtsc: MSVC has it only here
#else
#    include <ctime>
#endif

using ge::f64;
using ge::u32;
using ge::u64;
using ge::usize;
using ge::jobs::Counter;
using ge::jobs::JobRange;

namespace {

u64 now_ns() noexcept
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

void spin_until(u64 deadline_ns) noexcept
{
    while (now_ns() < deadline_ns) {
        _mm_pause();
    }
}

// The CPU time that all threads of this process have used, and the time now, in the same unit.
struct CpuTime {
    u64 used = 0;
    u64 now = 0;
};

// Windows: cycles. GetProcessTimes() charges a whole timer tick (15.6 ms) to whatever runs when it
// ends. A frame here starts right after a tick, when a sleep ends, and is over before the next
// one, so it read 0 %. The cycles are counted at each thread switch, at the rate of the TSC.
CpuTime cpu_time() noexcept
{
#if defined(_WIN32)
    ULONG64 cycles = 0;
    QueryProcessCycleTime(GetCurrentProcess(), &cycles);
    return {.used = cycles, .now = __rdtsc()};
#else
    timespec time = {};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &time);
    return {.used = static_cast<u64>(time.tv_sec) * 1'000'000'000 + static_cast<u64>(time.tv_nsec), .now = now_ns()};
#endif
}

// How many CPUs the process kept busy from `before` to now.
f64 busy_cpus(const CpuTime& before) noexcept
{
    const CpuTime after = cpu_time();
    return static_cast<f64>(after.used - before.used) / static_cast<f64>(after.now - before.now);
}

f64 median(std::vector<f64>& values)
{
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

// --- Waking ----------------------------------------------------------------------------------

std::atomic<u64> g_started{0};  // when the woken code began, and 0 until then

class BareThread {
public:
    BareThread()
    {
        const auto entry = [](void* self) { static_cast<BareThread*>(self)->main(); };
        if (!m_thread.create({.entry = entry, .user_data = this, .name = "bare"})) {
            std::fputs("cannot start a thread\n", stderr);
            std::exit(1);
        }
    }
    ~BareThread()
    {
        m_stop.store(true);
        wake();
        m_thread.join();
    }
    BareThread(const BareThread&) = delete;
    BareThread& operator=(const BareThread&) = delete;

    void wake() noexcept
    {
        m_word.fetch_add(1, std::memory_order_release);
        ge::os::futex_wake(m_word, 1);
    }

private:
    void main() noexcept
    {
        ge::bench::pin_this_thread();
        u32 seen = 0;
        while (!m_stop.load()) {
            const u32 word = m_word.load(std::memory_order_acquire);
            if (word != seen) {
                g_started.store(now_ns(), std::memory_order_release);
                seen = word;
            } else {
                ge::os::futex_wait(m_word, seen);
            }
        }
    }

    ge::os::Thread m_thread;
    std::atomic<u32> m_word{0};
    std::atomic<bool> m_stop{false};
};

// From wake() until the code it starts has run its first instruction.
f64 time_wake(auto&& wake) noexcept
{
    g_started.store(0, std::memory_order_relaxed);
    const u64 start = now_ns();
    wake();
    u64 started = 0;
    while ((started = g_started.load(std::memory_order_acquire)) == 0) {
        _mm_pause();
    }
    return static_cast<f64>(started - start);
}

void measure_wake(ge::bench::Session& session, u32 asleep_ms, u32 samples, f64 budget_us)
{
    const u64 asleep_ns = session.pick(asleep_ms * u64{1'000'000}, u64{1000});
    // After a job, the worker spins for 200 us before its CPU sleeps (F6.6).
    const u64 spin_ns = session.pick(u64{200'000}, u64{0});
    BareThread bare;
    std::vector<f64> bare_ns;
    std::vector<f64> job_ns;
    u64 random = 1;
    u64 asleep_since = now_ns();
    for (u32 i = 0; i < 2 * samples; ++i) {
        random = random * 6364136223846793005U + 1442695040888963407U;
        spin_until(asleep_since + asleep_ns + (random >> 40) % (asleep_ns / 8));
        if ((session.quick() ? i : random >> 32) % 2 == 0) {
            bare_ns.push_back(time_wake([&] { bare.wake(); }));
            asleep_since = now_ns();
        } else {
            job_ns.push_back(
                time_wake([] { ge::jobs::run([] { g_started.store(now_ns(), std::memory_order_release); }); }));
            asleep_since = now_ns() + spin_ns;
        }
    }
    if (session.quick()) {
        return;
    }
    const f64 bare_us = median(bare_ns) / 1000;
    const f64 job_us = median(job_ns) / 1000;
    std::printf("  asleep %2u ms: bare thread %6.1f us, job %6.1f us, difference %+5.1f us\n", asleep_ms, bare_us,
                job_us, job_us - bare_us);
    std::fflush(stdout);
    const auto record = [&](const char* what, f64 value, f64 budget) {
        char name[64];
        std::snprintf(name, sizeof(name), "wake after %u ms, %s", asleep_ms, what);
        session.record(name, value, "us", budget);
    };
    record("bare", bare_us, 0);
    record("job", job_us, 0);
    record("difference", job_us - bare_us, budget_us);
}

// --- Idle ------------------------------------------------------------------------------------

void measure_idle(ge::bench::Session& session)
{
    constexpr u64 kFrameNs = 16'666'667;
    constexpr u32 kParts = 4;
    constexpr u64 kGapNs = 50'000;
    const u32 frames = session.pick(300U, 3U);
    const u32 cpus = ge::os::cpu_topology().usable_count;

    // Is the CPU time right at all? One thread that never sleeps must read as about one CPU.
    ge::os::this_thread::sleep(session.pick(u64{20'000'000}, u64{1000}));  // until the workers sleep
    const CpuTime before_busy = cpu_time();
    spin_until(now_ns() + session.pick(u64{200'000'000}, u64{1000}));
    const f64 one_busy = 100.0 * busy_cpus(before_busy);

    const CpuTime before = cpu_time();
    u64 due = now_ns();
    u64 jobs_ns = 0;
    for (u32 frame = 0; frame < frames; ++frame) {
        // What a game does that only shows a menu: a few loops and single jobs, one after the
        // other, with short gaps in which the workers spin.
        const u64 start = now_ns();
        for (u32 part = 0; part < kParts; ++part) {
            ge::jobs::parallel_for(32, 1, [](JobRange) { spin_until(now_ns() + 2'000); });
            Counter done;
            for (u32 i = 0; i < 4; ++i) {
                ge::jobs::run([] { spin_until(now_ns() + 5'000); }, &done);
            }
            ge::jobs::wait(done);
            spin_until(now_ns() + kGapNs);
        }
        jobs_ns += now_ns() - start;
        due += kFrameNs;
        if (const u64 now = now_ns(); now < due) {
            ge::os::this_thread::sleep(due - now);
        }
    }
    const f64 percent = 100.0 * busy_cpus(before) / cpus;
    if (session.quick()) {
        return;
    }
    session.record("one busy thread", one_busy, "% of a CPU");
    // The gaps alone keep the main thread busy for this long. Half of it, because the OS may run
    // something else meanwhile. A reading below that is wrong, and must not pass the budget.
    const f64 least = 100.0 * (kParts * kGapNs) / kFrameNs / cpus / 2;
    if (!(percent >= least)) {
        std::printf("  idle at 60 Hz: not measured, the OS reports %.3f %% and at least %.3f %% was used\n", percent,
                    least);
        return;
    }
    std::printf("  idle at 60 Hz: %.2f %% of %u CPUs; each frame is busy for %.0f us\n", percent, cpus,
                static_cast<f64>(jobs_ns) / frames / 1000);
    session.record("idle at 60 Hz", percent, "% of the machine", 5);
}

// workers: 0 for the default number.
void start_jobs(u32 workers)
{
    if (!ge::jobs::initialize({.workers = workers})) {
        std::fputs("cannot start the job system\n", stderr);
        std::exit(1);
    }
}

}  // namespace

int main(int argc, char** argv)
{
    ge::bench::Session session(argc, argv,
                               {.name = "jobs_wake", .title = "threads without work", .pin = ge::bench::Pin::none});
    if (!ge::os::initialize(
            {.app_name = "bench", .start_profiler = !session.quick(), .video = false, .gamepads = false})) {
        std::fputs("cannot start os\n", stderr);
        return 1;
    }
    ge::set_log_console_enabled(false);
    start_jobs(1);
    Counter pinned;
    ge::jobs::run([] { ge::bench::pin_this_thread(); }, &pinned);
    while (pinned.value() != 0) {  // not wait(), which could run it on this thread
        _mm_pause();
    }
    measure_wake(session, 1, session.pick(2000U, 4U), 5);
    measure_wake(session, 4, session.pick(500U, 1U), 0);
    measure_wake(session, 16, session.pick(150U, 1U), 0);
    ge::jobs::shutdown();

    start_jobs(0);
    measure_idle(session);
    ge::jobs::shutdown();
    ge::os::shutdown();
    return 0;
}
