#pragma once

// What the job system tells about itself (F6.12): what every thread has done, how full the
// queues and pools were, the jobs' events for the profiler, and a warning when nobody can go
// on. The code is in Instrument.cpp.
//
//   counters     Debug, Development and Profile. Each thread writes its own, without a locked
//                instruction; worker_stats() adds them up when somebody asks.
//   job events   the same builds, only while set_profiler_job_events() has them on. Otherwise
//                a job pays one load and one branch.
//   watchdog     Debug and Development. Worker 1 looks once a second while it sleeps, so
//                there is no thread for it, and no cost while anything runs.
//
// In Shipping nothing of this is left.

#include <atomic>
#if defined(_MSC_VER) && !defined(__clang__)
#    include <intrin.h>  // __rdtsc: MSVC has it only here
#else
#    include <immintrin.h>
#endif

#include "JobQueue.h"
#include "Waiter.h"
#include "ge/base/Compiler.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Profile.h"
#include "ge/base/Types.h"
#include "ge/jobs/Jobs.h"

namespace ge::jobs::detail {

struct Handover;
struct Scheduler;
struct Worker;

// --- Counters -----------------------------------------------------------------------------

// Written by one thread, read by any.
class OwnCounter {
public:
    GE_FORCEINLINE void add(u64 count) noexcept
    {
#if !defined(GE_BUILD_SHIPPING)
        m_value.store(m_value.load(std::memory_order_relaxed) + count, std::memory_order_relaxed);
#else
        static_cast<void>(count);
#endif
    }
    [[nodiscard]] u64 value() const noexcept { return m_value.load(std::memory_order_relaxed); }

private:
    std::atomic<u64> m_value{0};
};

// The CPU's time stamp counter: 7 ns, where a clock takes 20. It runs at one speed on every CPU
// the engine supports, and all cores agree on it.
[[nodiscard]] GE_FORCEINLINE u64 ticks() noexcept
{
    return __rdtsc();
}

// How long a thread has been idle, in ticks. All in one word, so that a reader never counts the
// present rest twice or not at all.
class IdleClock {
public:
    // On the thread itself.
    GE_FORCEINLINE void begin() noexcept
    {
#if !defined(GE_BUILD_SHIPPING)
        const u64 total = m_state.load(std::memory_order_relaxed);
        m_state.store(kIdle | (ticks() - total), std::memory_order_relaxed);
#endif
    }
    GE_FORCEINLINE void end() noexcept
    {
#if !defined(GE_BUILD_SHIPPING)
        m_state.store(total_at(m_state.load(std::memory_order_relaxed), ticks()), std::memory_order_relaxed);
#endif
    }
    // On any thread. Never less than an earlier call returned: the thread may lose its CPU in
    // end(), after it has read the time. Until it stores it, it still looks idle.
    [[nodiscard]] u64 total() noexcept
    {
        const u64 state = m_state.load(std::memory_order_relaxed);
        u64 total = state;
        if ((state & kIdle) != 0) {
            const u64 now = ticks();  // perhaps from before the load
            total = now > (state & ~kIdle) ? total_at(state, now) : 0;
        }
        u64 before = m_reported.load(std::memory_order_relaxed);
        while (before < total && !m_reported.compare_exchange_weak(before, total, std::memory_order_relaxed)) {
        }
        return before < total ? total : before;
    }

private:
    static constexpr u64 kIdle = u64{1} << 63;  // ticks() reaches it after decades
    [[nodiscard]] static u64 total_at(u64 state, u64 now) noexcept { return now - (state & ~kIdle); }

    // The total; while idle, kIdle and the time at which the total would have begun at 0.
    std::atomic<u64> m_state{0};
    std::atomic<u64> m_reported{0};  // written by those who ask, only
};

struct WorkerCounters {
    OwnCounter jobs;
    OwnCounter steals;
    OwnCounter sleeps;
    IdleClock idle;
};

// The same moment on both clocks.
struct ClockPair {
    u64 ticks = 0;
    u64 ns = 0;
};
[[nodiscard]] ClockPair read_clocks() noexcept;

// The most jobs in use, and what each thread did, in the log. At the end of shutdown().
void log_statistics(Scheduler& scheduler) noexcept;

// When shutdown() gives up on jobs that wait: how many, and in Debug and Development which, for
// what and where.
GE_COLD void log_stuck_shutdown(Scheduler& scheduler, u32 waiting) noexcept;

// --- Job events for the profiler ----------------------------------------------------------

#if GE_ENABLE_PROFILING

// Set by set_profiler_job_events(), at any time.
GE_JOBS_API extern constinit std::atomic<bool> g_job_events;

[[nodiscard]] GE_FORCEINLINE bool job_events_on() noexcept
{
    return g_job_events.load(std::memory_order_relaxed);
}

// Around a job and what its end lets go on: a zone with the job's number.
class JobZone : NonMovable {
public:
    GE_FORCEINLINE explicit JobZone(const JobSlot& job) noexcept
    {
        if (job_events_on()) [[unlikely]] {
            begin(job);
        }
    }
    GE_FORCEINLINE ~JobZone()
    {
        if (m_number != 0) [[unlikely]] {
            end();
        }
    }

private:
    GE_COLD GE_NOINLINE void begin(const JobSlot& job) noexcept;
    GE_COLD GE_NOINLINE void end() noexcept;

    u64 m_number = 0;
    u64 m_outer;  // the job that waits for this one, on the same fiber
    TracyCZoneCtx m_zone;
};

GE_COLD GE_NOINLINE void record_queued(u32 count, const Counter* counter) noexcept;
GE_COLD GE_NOINLINE void record_wait(const Handover& handover) noexcept;
GE_COLD GE_NOINLINE void record_resume(const Waiter& waiter) noexcept;
GE_COLD GE_NOINLINE void record_stage_ready(const char* name) noexcept;

// The name of a fiber's track in the viewer. It outlives the fiber, because the viewer may ask
// for it until the profiler stops. Only while the workers are not running.
[[nodiscard]] const char* fiber_track_name(JobStack stack, u32 index) noexcept;

#else

class JobZone {
public:
    explicit JobZone(const JobSlot&) noexcept {}
};
[[nodiscard]] constexpr bool job_events_on() noexcept
{
    return false;
}
inline void record_queued(u32, const Counter*) noexcept
{
}
inline void record_wait(const Handover&) noexcept
{
}
inline void record_resume(const Waiter&) noexcept
{
}
inline void record_stage_ready(const char*) noexcept
{
}

#endif

// --- Watchdog -----------------------------------------------------------------------------

#if GE_ENABLE_ASSERTS

// How long nobody must have been able to go on before it says so: as many looks, one per
// Watchdog::interval_ns. Counted, and not measured, because a clock may run on while the
// computer is suspended or a debugger has stopped the program.
inline constexpr u32 kWatchdogLooks = 10;

struct Watchdog {
    // Constant, but for the unit tests: they set it before initialize().
    u64 interval_ns = 1'000'000'000;

    // Worker 1's.
    u32 looks = 0;  // in a row that found everybody asleep, and nobody woken in between
    u32 wakes = 0;  // of all threads, at the last one
    std::atomic<u32> warnings{0};
};

// Worker 1, while it sleeps.
GE_COLD GE_NOINLINE void look_for_deadlock(Scheduler& scheduler) noexcept;

#endif

}  // namespace ge::jobs::detail
