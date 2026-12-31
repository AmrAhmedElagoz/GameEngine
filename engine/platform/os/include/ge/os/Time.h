#pragma once

// Time (F5.9): the clocks, precise sleep and the frame pacer.
// DRAFT FOR REVIEW: declared, not implemented. The example,
// tests/build/api_draft/time_example.cpp, is compiled in every build but not linked.
//
//   const ge::u64 start = ge::os::monotonic_ns();
//   load_level();
//   const ge::u64 took_ns = ge::os::monotonic_ns() - start;
//
//   ge::os::FramePacer pacer{60.0};
//   while (running) {
//       const ge::os::FrameTime frame = pacer.begin_frame();  // sleeps until the frame is due
//       pump_events();                                        // after the sleep: the newest input
//       update(frame.delta_ns);
//   }
//
// Every time and duration is a count of nanoseconds, with _ns in its name, as in Futex.h
// and Thread.h.
//
// Which sleep
//   - this_thread::sleep() (Thread.h) costs no CPU time and may end milliseconds late.
//     For anything that is not tied to a frame.
//   - precise_sleep_until() and FramePacer aim to end within a microsecond, and spin for
//     the last part of the wait to get there: about 0.3 ms on Linux. For the few threads
//     that need it.
//   - To sleep until something happens, not until a time: Futex.h or Sync.h.
//
// Rules
//   - These block the thread, not the fiber: in a job they stop the whole worker. The
//     main thread runs no jobs while the pacer sleeps.
//   - Simulation code that must give the same result everywhere (D26) steps by a fixed
//     time. It never reads a clock.

#include "ge/base/Types.h"
#include "ge/os/api.h"

namespace ge::os {

inline constexpr u64 kNsPerMicrosecond = 1'000;
inline constexpr u64 kNsPerMillisecond = 1'000'000;
inline constexpr u64 kNsPerSecond = 1'000'000'000;

[[nodiscard]] constexpr f64 to_seconds(u64 duration_ns) noexcept
{
    return static_cast<f64>(duration_ns) / static_cast<f64>(kNsPerSecond);
}

// --- Clocks ---------------------------------------------------------------------------
// Both work before os::initialize(), on any thread and in a signal handler (the crash
// handler, F5.12).

// For measuring: never goes back, on any thread, and never jumps when the user sets the
// clock. Only differences mean something; where it starts is up to the OS. The same clock
// as the log's timestamps. CLOCK_MONOTONIC on Linux; QueryPerformanceCounter on Windows,
// which counts in steps of 100 ns on most machines.
//
// While the computer is suspended it stops on Linux and runs on in Windows, so the
// difference across a suspend can be hours.
[[nodiscard]] GE_OS_API u64 monotonic_ns() noexcept;

// For dates: nanoseconds since 1970-01-01 00:00 UTC. It can jump either way when the
// clock is set or synchronized, so never measure with it.
[[nodiscard]] GE_OS_API i64 wall_clock_ns() noexcept;

// --- Precise sleep --------------------------------------------------------------------

namespace this_thread {

// Returns once monotonic_ns() has reached deadline_ns, never before; at once if it already
// has. Sleeps for most of the time, then spins, because the OS wakes a thread late. Still
// late if the OS gives the CPU to another thread meanwhile.
GE_OS_API void precise_sleep_until(u64 deadline_ns) noexcept;

}  // namespace this_thread

// --- Frame pacing ---------------------------------------------------------------------

struct FrameTime {
    u64 start_ns = 0;  // monotonic_ns() when the frame began
    u64 delta_ns = 0;  // since the frame before began; 0 for the first
};

// Starts frames at a steady rate: call begin_frame() at the top of the frame loop.
//
// Frames are due at fixed times, one interval apart, so the time a frame takes and a
// slightly late wake do not add up. A frame that runs over by less than one interval makes
// the next one shorter, which keeps the average rate. After a longer delay (a load, a
// breakpoint) the pacer starts again from the present: it never runs a burst of short
// frames to catch up.
//
// With vertical sync the display sets the rate; leave the pacer without a limit then, and
// it only measures. Plain data, one thread at a time.
class FramePacer {
public:
    constexpr FramePacer() noexcept = default;  // no limit
    explicit FramePacer(f64 frames_per_second) noexcept { set_rate(frames_per_second); }

    // Frames per second, at least 1 (asserted); 0 for no limit. Any fraction works, such as
    // 59.94. Takes effect with the next frame.
    GE_OS_API void set_rate(f64 frames_per_second) noexcept;

    // 0: no limit.
    [[nodiscard]] constexpr u64 interval_ns() const noexcept { return m_interval_ns; }

    // Sleeps until the next frame is due, with precise_sleep_until(). The first call
    // returns at once.
    GE_OS_API FrameTime begin_frame() noexcept;

    // The next frame counts as the first again, with a delta of 0: after a load, or when
    // the game comes back from the background. Keeps the rate.
    constexpr void restart() noexcept
    {
        m_due_ns = 0;
        m_last_start_ns = 0;
    }

private:
    u64 m_interval_ns = 0;
    u64 m_due_ns = 0;         // when the next frame is due
    u64 m_last_start_ns = 0;  // 0: no frame yet
};

}  // namespace ge::os
