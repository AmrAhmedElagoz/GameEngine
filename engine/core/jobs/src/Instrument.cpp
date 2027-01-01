// Statistics, the profiler's job events, and the watchdog (F6.12). See Instrument.h.

#include "Instrument.h"

#include <chrono>
#include <fmt/base.h>

#include "Scheduler.h"
#include "ge/base/Assert.h"
#include "ge/base/FiberContext.h"
#include "ge/base/Log.h"
#include "ge/base/Profile.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/StackTrace.h"

GE_DECLARE_LOG_CATEGORY(jobs);

namespace ge::jobs {
namespace {

using detail::g_scheduler;
using detail::JobDeque;
using detail::JobFiber;
using detail::JobSlot;
using detail::now_ns;
using detail::Scheduler;
using detail::Waiter;
using detail::Worker;
using detail::WorkerCounters;

void raise_to(u32& peak, u32 value) noexcept
{
    peak = value > peak ? value : peak;
}

#if !defined(GE_BUILD_SHIPPING)

// From both clocks since initialize(). Measured once and then kept: with a slightly different
// value each time, the idle time could go back between two calls.
f64 ns_per_tick(Scheduler& scheduler) noexcept
{
    constexpr u64 kLongEnough = 1'000'000;  // the clocks' own error is then below 0.1 %
    if (const f64 known = scheduler.ns_per_tick.load(std::memory_order_relaxed); known != 0.0) {
        return known;
    }
    const detail::ClockPair now = detail::read_clocks();
    const u64 passed = now.ticks - scheduler.started.ticks;
    const u64 passed_ns = now.ns - scheduler.started.ns;
    f64 measured = passed != 0 ? static_cast<f64>(passed_ns) / static_cast<f64>(passed) : 0.0;
    f64 first = 0.0;
    if (passed_ns >= kLongEnough
        && !scheduler.ns_per_tick.compare_exchange_strong(first, measured, std::memory_order_relaxed)) {
        measured = first;  // another thread was faster
    }
    return measured;
}

WorkerStats stats_of(Scheduler& scheduler, u32 index) noexcept
{
    WorkerCounters& counters = scheduler.workers[index].counters;
    return {.jobs = counters.jobs.value(),
            .steals = counters.steals.value(),
            .sleeps = counters.sleeps.value(),
            .idle_ns = static_cast<u64>(static_cast<f64>(counters.idle.total()) * ns_per_tick(scheduler))};
}

#endif

}  // namespace

detail::ClockPair detail::read_clocks() noexcept
{
    // Again if the thread lost its CPU in between.
    ClockPair best;
    u64 shortest = ~u64{0};
    for (u32 i = 0; i < 5; ++i) {
        const u64 before = ticks();
        const u64 ns = now_ns();
        const u64 took = ticks() - before;
        if (took < shortest) {
            shortest = took;
            best = {.ticks = before + took / 2, .ns = ns};
        }
    }
    return best;
}

WorkerStats worker_stats(u32 worker) noexcept
{
    GE_ASSERT(is_initialized(), "jobs::worker_stats() before jobs::initialize()");
    GE_ASSERT(worker <= g_scheduler.worker_count, "jobs::worker_stats({}): there are {} workers", worker,
              g_scheduler.worker_count);
#if !defined(GE_BUILD_SHIPPING)
    return stats_of(g_scheduler, worker);
#else
    return {};
#endif
}

HighWaterMarks high_water_marks() noexcept
{
    GE_ASSERT(is_initialized(), "jobs::high_water_marks() before jobs::initialize()");
    Scheduler& scheduler = g_scheduler;
    const u32 capacity = scheduler.queue_capacity;
    HighWaterMarks marks{.worker_queue = {.peak = 0, .capacity = capacity},
                         .injection_queue = {.peak = 0, .capacity = capacity},
                         .main_queue = {.peak = scheduler.main_jobs.peak(), .capacity = capacity},
                         .small_fibers = scheduler.small_fibers.high_water_mark(),
                         .large_fibers = scheduler.large_fibers.high_water_mark()};
    for (u32 i = 0; i <= scheduler.worker_count; ++i) {
        for (const JobDeque& deque : scheduler.workers[i].deques) {
            raise_to(marks.worker_queue.peak, deque.peak());
        }
    }
    for (detail::InjectionQueue& queue : scheduler.injected) {
        raise_to(marks.injection_queue.peak, queue.peak());
    }
    return marks;
}

void detail::log_statistics([[maybe_unused]] Scheduler& scheduler) noexcept
{
#if !defined(GE_BUILD_SHIPPING)
    const HighWaterMarks marks = high_water_marks();
    GE_LOG(jobs, info,
           "most in use at once: {} of {} places in a worker's queue, {} in the injection queue, {} in the main "
           "thread's; beside the threads' own fibers, {} of {} small and {} of {} large ones",
           marks.worker_queue.peak, marks.worker_queue.capacity, marks.injection_queue.peak, marks.main_queue.peak,
           marks.small_fibers.peak, marks.small_fibers.capacity, marks.large_fibers.peak, marks.large_fibers.capacity);

    const f64 run_ns = static_cast<f64>(now_ns() - scheduler.started.ns);
    const auto percent = [run_ns](u64 ns) { return run_ns > 0.0 ? 100.0 * static_cast<f64>(ns) / run_ns : 0.0; };
    WorkerStats all;
    u64 workers_idle_ns = 0;
    for (u32 i = 0; i <= scheduler.worker_count; ++i) {
        const WorkerStats stats = stats_of(scheduler, i);
        GE_LOG(jobs, debug, "thread {}: {} jobs, {} taken from other threads, slept {} times, idle {:.1f} %", i,
               stats.jobs, stats.steals, stats.sleeps, percent(stats.idle_ns));
        all.jobs += stats.jobs;
        all.steals += stats.steals;
        all.sleeps += stats.sleeps;
        workers_idle_ns += i != 0 ? stats.idle_ns : 0;
    }
    GE_LOG(jobs, info,
           "{} jobs in {:.1f} s, {} taken from other threads; workers slept {} times and were idle {:.1f} %", all.jobs,
           run_ns / 1e9, all.steals, all.sleeps, percent(workers_idle_ns / scheduler.worker_count));
#endif
}

// --- Job events for the profiler ----------------------------------------------------------

#if GE_ENABLE_PROFILING

constinit std::atomic<bool> detail::g_job_events{false};

namespace {

template <class... Args>
void record(fmt::format_string<Args...> format, Args&&... args) noexcept
{
    char text[128];
    const auto written = fmt::format_to_n(text, sizeof(text) - 1, format, static_cast<Args&&>(args)...);
    *written.out = '\0';
    profiler_message(text);
}

}  // namespace

void set_profiler_job_events(bool enabled) noexcept
{
    detail::g_job_events.store(enabled, std::memory_order_relaxed);
}

bool profiler_job_events() noexcept
{
    return detail::g_job_events.load(std::memory_order_relaxed);
}

void detail::JobZone::begin(const JobSlot& job) noexcept
{
    if (!profiler_connected()) {
        return;
    }
    Worker& worker = *current_worker();
    FiberContext& context = *current_fiber_context();
    m_outer = context.profiler_job;
    // Numbers of a thread's own, so that no two threads count together.
    m_number = ++worker.numbered_jobs * (u64{g_scheduler.worker_count} + 1) + worker.index;
    context.profiler_job = m_number;

    static constexpr ___tracy_source_location_data site{"job", "job", __FILE__, static_cast<u32>(__LINE__), 0};
    m_zone = ge::detail::profile_zone_begin(&site, nullptr);
    if (m_zone.active != 0) {
        char text[96];
        const auto written = fmt::format_to_n(text, sizeof(text) - 1, "function {:#x}, counter {}", job.function,
                                              static_cast<const void*>(job.counter()));
        *written.out = '\0';
        ge::detail::profile_zone_value(m_zone, m_number);
        ge::detail::profile_zone_text(m_zone, text);
    }
}

void detail::JobZone::end() noexcept
{
    current_fiber_context()->profiler_job = m_outer;
    if (m_zone.active != 0) {
        ge::detail::profile_zone_end(m_zone);
    }
}

void detail::record_queued(u32 count, const Counter* counter) noexcept
{
    record("queues {} for counter {}", count, static_cast<const void*>(counter));
}

void detail::record_wait(const Handover& handover) noexcept
{
    if (handover.counter != nullptr) {
        record("waits for counter {}", static_cast<const void*>(handover.counter));
    } else {
        record("waits for mutex {}", static_cast<const void*>(handover.mutex));
    }
}

void detail::record_resume(const Waiter& waiter) noexcept
{
    if (waiter.fiber != nullptr) {
        // Written before the fiber went on the list that it was just taken from.
        record("lets job {} go on", waiter.fiber->context.profiler_job);
    } else if (waiter.main_thread != nullptr) {
        record("lets the main thread go on");
    } else {
        record("lets a thread outside the job system go on");
    }
}

void detail::record_stage_ready(const char* name) noexcept
{
    record("lets stage \"{}\" start", name);
}

const char* detail::fiber_track_name(JobStack stack, u32 index) noexcept
{
    // Not in the pools, and not on the heap: shutdown() frees the one and reports the other as
    // a leak. Only the pages of names in use take memory.
    constexpr u32 kNames = kMaxFibers + (kMaxWorkers + 1) * (1 + kCachedSmallFibers);
    static constinit char names[2][kNames][20] = {};
    if (index >= kNames) {
        return nullptr;
    }
    char* const name = names[stack == JobStack::small ? 0 : 1][index];
    if (name[0] == '\0') {  // else from an earlier initialize(), and the viewer may be reading it
        const auto written = fmt::format_to_n(name, sizeof(names[0][0]) - 1, "{}fiber {}",
                                              stack == JobStack::small ? "" : "large ", index);
        *written.out = '\0';
    }
    return name;
}

#else

void set_profiler_job_events(bool) noexcept
{
}

bool profiler_job_events() noexcept
{
    return false;
}

#endif

// --- Watchdog -----------------------------------------------------------------------------

#if GE_ENABLE_ASSERTS
namespace {

// One line of a call stack, without its number: "update_ai() at game/ai.cpp:12".
void log_place(const char* what, u64 address) noexcept
{
    os::write_stack_trace(
        &address, 1,
        [](void* user_data, const char* text, usize) {
            while (*text != '\0' && *text != ' ') {
                ++text;
            }
            while (*text == ' ') {
                ++text;
            }
            GE_LOG(jobs, warning, "      {} {}", static_cast<const char*>(user_data), text);
        },
        const_cast<char*>(what));
}

// False if it does not wait.
bool log_waiter(const Waiter& waiter, const char* who) noexcept
{
    const void* const object = waiter.note.object.load(std::memory_order_acquire);
    if (object == nullptr) {
        return false;
    }
    GE_LOG(jobs, warning, "  {} waits for {} {}", who,
           waiter.note.is_mutex.load(std::memory_order_relaxed) ? "mutex" : "counter", object);
    if (const u64 function = waiter.note.function.load(std::memory_order_relaxed); function != 0) {
        log_place("job", function + 1);  // it is looked up as a return address
    }
    log_place("waits in", waiter.note.site.load(std::memory_order_relaxed));
    return true;
}

// Only the addresses that the waiting code left behind: it may go on at any time, and its
// counter with it.
void log_waiting(Scheduler& scheduler) noexcept
{
    constexpr u32 kMostShown = 16;
    log_waiter(scheduler.workers[0].waiter, "the main thread");
    u32 waiting = 0;
    for (const detail::FiberPool* const pool : {&scheduler.small_fibers, &scheduler.large_fibers}) {
        for (u32 i = 0; i < pool->fiber_count(); ++i) {
            const Waiter& waiter = pool->fiber(i).waiter;
            const FiberContext& context = pool->fiber(i).context;
            if (waiting >= kMostShown) {
                waiting += waiter.note.object.load(std::memory_order_relaxed) != nullptr ? 1 : 0;
            } else if (log_waiter(waiter, context.profiler_name)) {
                ++waiting;
            }
        }
    }
    if (waiting > kMostShown) {
        GE_LOG(jobs, warning, "  and {} more jobs wait", waiting - kMostShown);
    }
}

}  // namespace

void detail::look_for_deadlock(Scheduler& scheduler) noexcept
{
    Watchdog& watchdog = scheduler.watchdog;
    u32 wakes = 0;
    for (u32 i = 0; i <= scheduler.worker_count; ++i) {
        // The main thread, too, sleeps here only while its own code waits for a counter or a
        // mutex. It does not in an OS call, such as the one that runs while a window is dragged.
        if (!scheduler.sleeping.test(i)) {
            watchdog.looks = 0;
            return;
        }
        wakes += scheduler.workers[i].wake_word.load(std::memory_order_relaxed);
    }
    if (watchdog.looks == 0 || wakes != watchdog.wakes) {  // somebody has run in between
        watchdog.looks = 1;
        watchdog.wakes = wakes;
        return;
    }
    if (++watchdog.looks != kWatchdogLooks + 1) {  // once, until something happens
        return;
    }
    GE_LOG(jobs, warning,
           "no job runs, and the main thread has waited for {:.0f} s: a deadlock, a Counter without its done(), or "
           "something slow outside the job system. Who waits:",
           static_cast<f64>(watchdog.interval_ns) * kWatchdogLooks / 1e9);
    log_waiting(scheduler);
    watchdog.warnings.fetch_add(1, std::memory_order_release);
}

#endif

void detail::log_stuck_shutdown(Scheduler& scheduler, u32 waiting) noexcept
{
    GE_LOG(jobs, error,
           "jobs::shutdown(): {} job(s) still wait after {:.0f} s in which no job ran: a Counter without its done(), "
           "a Mutex that is still locked, or something slow outside the job system",
           waiting, static_cast<f64>(scheduler.shutdown_wait_ns) * kShutdownWaits / 1e9);
#if GE_ENABLE_ASSERTS
    log_waiting(scheduler);
#endif
}

}  // namespace ge::jobs
