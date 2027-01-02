// F6, plan 2.1: how much faster parallel_for makes a loop, against one thread and against bare
// threads.
//
//   points   256 points through a matrix and normalized, over and over: float math on data in
//            the L1 cache, which the compiler turns into SIMD code. It keeps the core's math
//            units busy, so an SMT sibling adds little
//   chain    integer steps that each need the one before, like code that follows pointers or
//            branches a lot. One thread uses little of its core, and SMT siblings help
//
// The speedup is the time of one thread, alone on a performance core, over the time of the loop.
// It says more about the loop and the CPU than about the job system: efficiency cores are slower
// than performance cores, and the clock goes down when all are busy. So the same loop also runs
// on bare threads, which spin, take the next batch from a shared number and do nothing else. "of
// bare" is how fast parallel_for is next to them. The budget: at least 95 %.
//
// All of it from the average time of a loop, because a frame pays for its slow loops, too. Bare
// threads are faster in most loops, and much slower in some: when another program needs a CPU, it
// takes that of a thread in the middle of a batch. Idle workers offer theirs (yield() in spin(),
// Run.cpp). "median" shows the usual loop. Above 100 % is no mistake.
//
// Loops of 256 batches of 5 to 100 us. "all" is the default number of workers, one thread per
// logical CPU; "cores" is one thread per physical core. One thread, bare threads and
// parallel_for take turns, in another order in every round, so a slow moment or a hot CPU hits
// all of them. Before it counts, each runs for a while: the OS needs some time to give new
// threads a CPU each.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <immintrin.h>

#include "ge/base/Log.h"
#include "ge/base/Types.h"
#include "ge/bench/Bench.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/SystemInfo.h"
#include "ge/os/Thread.h"

using ge::f32;
using ge::f64;
using ge::u32;
using ge::u64;
using ge::jobs::JobRange;

namespace {

u64 now_ns() noexcept
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

constexpr u32 kBatches = 256;
constexpr u32 kPoints = 256;

struct Points {
    alignas(64) f32 x[kPoints];
    alignas(64) f32 y[kPoints];
    alignas(64) f32 z[kPoints];
};
Points g_points;  // only read by the loops

// Everything a batch computes ends up in its own partial result, so a loop that loses a batch
// or runs one twice has another sum.
u64 transform_points(u32 batch, u32 steps) noexcept
{
    Points out;
    const f32 angle = static_cast<f32>(batch) * 0.01F;
    const f32 c = std::cos(angle);
    const f32 s = std::sin(angle);
    f32 shift = 1.0F;
    for (u32 step = 0; step < steps; ++step) {
        for (u32 i = 0; i < kPoints; ++i) {
            const f32 x = c * g_points.x[i] - s * g_points.y[i] + shift;
            const f32 y = s * g_points.x[i] + c * g_points.y[i] + shift;
            const f32 z = g_points.z[i] + shift;
            const f32 scale = 1.0F / std::sqrt(x * x + y * y + z * z + 1.0F);
            out.x[i] = x * scale;
            out.y[i] = y * scale;
            out.z[i] = z * scale;
        }
        shift = out.x[step % kPoints] + 1.0F;  // the next step needs this one
    }
    return static_cast<u64>(shift * 1048576.0F) + batch;
}

u64 follow_chain(u32 batch, u32 steps) noexcept
{
    u64 value = batch + 1;
    for (u32 step = 0; step < steps; ++step) {
        value = (value ^ (value >> 29)) * 6364136223846793005U;
    }
    return value;
}

struct Kernel {
    const char* name;
    u64 (*run)(u32 batch, u32 steps) noexcept;
    f64 ns_per_step = 0;  // alone on a performance core
};
Kernel g_kernels[] = {{"points", &transform_points}, {"chain", &follow_chain}};

struct Loop {
    const Kernel* kernel = nullptr;
    u32 steps = 0;
    u64 results[kBatches] = {};

    void run(u32 batch) noexcept { results[batch] = kernel->run(batch, steps); }
    [[nodiscard]] u64 sum() const noexcept
    {
        u64 total = 0;
        for (const u64 result : results) {
            total += result;
        }
        return total;
    }
};
Loop g_loop;

// --- One thread ------------------------------------------------------------------------------

// Alone on the session's CPU, a performance core. The main thread is not pinned for it, because
// the workers and the bare threads would inherit that.
f64 alone_ns()
{
    u64 ns = 0;
    ge::os::Thread thread;
    const auto entry = [](void* out) {
        ge::bench::pin_this_thread();
        g_loop.run(0);  // warm up
        const u64 start = now_ns();
        for (u32 i = 0; i < kBatches; ++i) {
            g_loop.run(i);
        }
        *static_cast<u64*>(out) = now_ns() - start;
    };
    if (!thread.create({.entry = entry, .user_data = &ns, .name = "alone"})) {
        std::fputs("cannot start a thread\n", stderr);
        std::exit(1);
    }
    thread.join();
    return static_cast<f64>(ns);
}

// --- Bare threads ----------------------------------------------------------------------------

class BareThreads {
public:
    explicit BareThreads(u32 others) : m_threads(others)
    {
        for (ge::os::Thread& thread : m_threads) {
            const auto entry = [](void* self) { static_cast<BareThreads*>(self)->main(); };
            if (!thread.create({.entry = entry, .user_data = this, .name = "bare"})) {
                std::fputs("cannot start a thread\n", stderr);
                std::exit(1);
            }
        }
    }
    ~BareThreads()
    {
        m_stop.store(true);
        for (ge::os::Thread& thread : m_threads) {
            thread.join();
        }
    }
    BareThreads(const BareThreads&) = delete;
    BareThreads& operator=(const BareThreads&) = delete;

    void run()
    {
        m_left.store(kBatches, std::memory_order_relaxed);
        m_next.store(0);  // starts it
        take_batches();
        while (m_left.load(std::memory_order_acquire) != 0) {
            _mm_pause();
        }
    }

private:
    void take_batches() noexcept
    {
        for (;;) {
            const u32 batch = m_next.fetch_add(1);
            if (batch >= kBatches) {
                return;
            }
            g_loop.run(batch);
            m_left.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
    void main() noexcept
    {
        while (!m_stop.load(std::memory_order_relaxed)) {
            if (m_next.load(std::memory_order_relaxed) < kBatches) {
                take_batches();
            }
            _mm_pause();
        }
    }

    std::vector<ge::os::Thread> m_threads;
    alignas(GE_FALSE_SHARING_SIZE) std::atomic<u32> m_next{kBatches};
    alignas(GE_FALSE_SHARING_SIZE) std::atomic<u32> m_left{0};
    std::atomic<bool> m_stop{false};
};

// --- Measuring -------------------------------------------------------------------------------

// Smaller in a smoke run; set in main().
u32 g_rounds = 15;
u64 g_measure_ns = 25'000'000;  // per round
u64 g_warm_up_ns = 30'000'000;  // before them
bool g_smoke = false;
bool g_wrong = false;

ge::bench::Session* g_session = nullptr;

f64 median(std::vector<f64>& values)
{
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

f64 average(const std::vector<f64>& values)
{
    f64 sum = 0;
    for (const f64 value : values) {
        sum += value;
    }
    return sum / static_cast<f64>(values.size());
}

void measure_loops(std::vector<f64>& out, u64 expected, auto&& loop)
{
    const u64 warm_until = now_ns() + g_warm_up_ns;
    for (u64 end = 0; end < warm_until + g_measure_ns;) {
        std::fill(std::begin(g_loop.results), std::end(g_loop.results), u64{0});
        const u64 start = now_ns();
        loop();
        end = now_ns();
        if (start >= warm_until) {
            out.push_back(static_cast<f64>(end - start));
        }
        if (g_loop.sum() != expected) {
            g_wrong = true;
        }
    }
}

// workers: 0 for the default number.
void start_jobs(u32 workers)
{
    if (!ge::jobs::initialize({.workers = workers})) {
        std::fputs("cannot start the job system\n", stderr);
        std::exit(1);
    }
}

// workers: besides the main thread. budget: for the part of bare, 0 for none.
void compare(const Kernel& kernel, u32 batch_us, u32 workers, const char* threads_name, f64 budget)
{
    g_loop.kernel = &kernel;
    g_loop.steps = g_smoke ? 1 : std::max(1U, static_cast<u32>(batch_us * 1000.0 / kernel.ns_per_step));
    alone_ns();
    const u64 expected = g_loop.sum();
    std::vector<f64> alone;
    std::vector<f64> bare;
    std::vector<f64> ours;
    for (u32 turn = 0; turn < 3 * g_rounds; ++turn) {
        // In another order in every round: whoever comes last meets the hottest CPU.
        switch ((turn + turn / 3) % 3) {
        case 0: alone.push_back(alone_ns()); break;
        case 1: {
            BareThreads threads(workers);
            measure_loops(bare, expected, [&] { threads.run(); });
            break;
        }
        default:
            start_jobs(workers);
            measure_loops(ours, expected,
                          [] { ge::jobs::parallel_for(kBatches, 1, [](JobRange range) { g_loop.run(range.batch); }); });
            ge::jobs::shutdown();
            break;
        }
    }
    if (g_smoke) {
        return;
    }
    const f64 one_thread = average(alone);
    const f64 bare_speedup = one_thread / average(bare);
    const f64 speedup = one_thread / average(ours);
    const f64 of_bare = average(bare) / average(ours);
    const f64 median_of_bare = median(bare) / median(ours);
    char name[64];
    std::snprintf(name, sizeof(name), "%s %u us, %s", kernel.name, batch_us, threads_name);
    std::printf("  %-22s %7u   %7.2fx %7.2fx   %6.1f %%   %6.1f %%\n", name, workers + 1, bare_speedup, speedup,
                100.0 * of_bare, 100.0 * median_of_bare);
    std::fflush(stdout);
    g_session->record(name, speedup, "speedup", 0, ge::bench::Better::higher);
    std::snprintf(name, sizeof(name), "%s %u us, %s, of bare", kernel.name, batch_us, threads_name);
    g_session->record(name, of_bare, "ratio", budget, ge::bench::Better::higher);
    std::snprintf(name, sizeof(name), "%s %u us, %s, median", kernel.name, batch_us, threads_name);
    g_session->record(name, median_of_bare, "ratio", 0, ge::bench::Better::higher);
}

u32 physical_cores()
{
    const ge::os::CpuTopology& topology = ge::os::cpu_topology();
    u32 cores = 0;
    for (u32 i = 0; i < topology.logical_count; ++i) {
        const ge::os::LogicalCpu& cpu = topology.cpus[i];
        cores += cpu.usable && cpu.smt_index == 0 && cpu.kind != ge::os::CoreKind::low_power ? 1 : 0;
    }
    return std::max(1U, cores);
}

}  // namespace

int main(int argc, char** argv)
{
    ge::bench::Session session(
        argc, argv, {.name = "jobs_scaling", .title = "parallel_for against one thread", .pin = ge::bench::Pin::none});
    g_session = &session;
    g_smoke = session.quick();
    g_rounds = session.pick(g_rounds, 1U);
    g_measure_ns = session.pick(g_measure_ns, u64{1});
    g_warm_up_ns = session.pick(g_warm_up_ns, u64{0});

    if (!ge::os::initialize({.app_name = "bench", .start_profiler = !g_smoke, .video = false, .gamepads = false})) {
        std::fputs("cannot start os\n", stderr);
        return 1;
    }
    for (u32 i = 0; i < kPoints; ++i) {
        g_points.x[i] = static_cast<f32>(i) * 0.5F;
        g_points.y[i] = static_cast<f32>(kPoints - i) * 0.25F;
        g_points.z[i] = static_cast<f32>(i % 16);
    }

    ge::set_log_console_enabled(false);  // the job system reports every start
    // The default number of workers.
    start_jobs(0);
    const u32 all = ge::jobs::worker_count();
    ge::jobs::shutdown();
    const u32 cores = physical_cores();

    for (Kernel& kernel : g_kernels) {
        g_loop.kernel = &kernel;
        g_loop.steps = session.pick(200U, 1U);
        alone_ns();
        kernel.ns_per_step = alone_ns() / kBatches / g_loop.steps;
    }

    std::printf("%u physical cores; averages, and the median of bare\n", cores);
    std::printf("  %-22s %7s   %8s %8s   %8s   %8s\n", "loop", "threads", "bare", "ours", "of bare", "median");
    for (const Kernel& kernel : g_kernels) {
        for (const u32 batch_us : {5U, 20U, 100U}) {
            compare(kernel, batch_us, all, "all", batch_us == 20 ? 0.95 : 0);
        }
        if (cores > 1 && cores - 1 != all) {
            compare(kernel, 20, cores - 1, "cores", 0);
        }
    }
    ge::os::shutdown();
    if (g_wrong) {
        std::fputs("FAILED: a loop's sum differs from one thread's\n", stderr);
        return 1;
    }
    return 0;
}
