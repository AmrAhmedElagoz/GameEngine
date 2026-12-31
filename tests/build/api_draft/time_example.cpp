// F5.9: how ge/os/Time.h is meant to be used. Draft for the API review: compiled in every
// build (ge_api_draft), not linked until F5.9 is implemented; then it moves to
// tests/unit/os/ and runs. Its checks are lower bounds only, so that a busy machine cannot
// fail them.

#include <doctest/doctest.h>

#include "ge/base/Log.h"
#include "ge/base/Types.h"
#include "ge/os/Time.h"

GE_DECLARE_LOG_CATEGORY(time_example);
GE_DEFINE_LOG_CATEGORY(time_example, info);

namespace {

// --- A frame loop: a paced frame, a fixed simulation step ---------------------------------

struct PacedGame {
    ge::u32 steps = 0;
    ge::f64 blend = 0.0;  // how far rendering is between the last two steps

    void step() noexcept { ++steps; }
};

// The simulation never sees the clock, only how many steps to take (D26).
void advance(PacedGame& game, ge::u64& unspent_ns, ge::u64 delta_ns) noexcept
{
    constexpr ge::u64 kStep = ge::os::kNsPerSecond / 120;
    constexpr ge::u64 kMostPerFrame = 8 * kStep;

    // After a suspend the delta can be hours. Drop what the game cannot catch up with.
    unspent_ns += delta_ns < kMostPerFrame ? delta_ns : kMostPerFrame;
    for (; unspent_ns >= kStep; unspent_ns -= kStep) {
        game.step();
    }
    game.blend = static_cast<ge::f64>(unspent_ns) / static_cast<ge::f64>(kStep);
}

}  // namespace

TEST_CASE("os time example: a frame loop at a target rate")
{
    PacedGame game;
    ge::u64 unspent_ns = 0;

    ge::os::FramePacer pacer{200.0};
    ge::os::FrameTime frame = pacer.begin_frame();  // the first returns at once
    const ge::u64 loop_start = frame.start_ns;
    CHECK(frame.delta_ns == 0);

    for (int i = 0; i < 4; ++i) {
        frame = pacer.begin_frame();
        // pump_events() belongs here, right after the sleep, so that the frame sees the
        // newest input (F5.3); then the jobs queued for the main thread.
        advance(game, unspent_ns, frame.delta_ns);
        // ... render with game.blend ...
    }

    // Frames are due at fixed times, so four of them take at least four intervals.
    CHECK(frame.start_ns - loop_start >= 4 * pacer.interval_ns());

    // In the background: fewer frames. Back in front: full rate, and no huge delta.
    pacer.set_rate(10.0);
    pacer.set_rate(200.0);
    pacer.restart();
    CHECK(pacer.begin_frame().delta_ns == 0);
}

TEST_CASE("os time example: measuring and dating work")
{
    const ge::u64 start = ge::os::monotonic_ns();
    ge::os::this_thread::precise_sleep_until(start + 2 * ge::os::kNsPerMillisecond);
    const ge::u64 took_ns = ge::os::monotonic_ns() - start;
    CHECK(took_ns >= 2 * ge::os::kNsPerMillisecond);

    // The wall clock says when it happened, never how long it took.
    GE_LOG(time_example, info, "saved at {} s since 1970, in {:.3f} ms", ge::os::wall_clock_ns() / 1'000'000'000,
           ge::os::to_seconds(took_ns) * 1000.0);
}
