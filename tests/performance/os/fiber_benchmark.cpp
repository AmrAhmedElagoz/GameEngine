// F5.8, D11, plan 2.1: the bare fiber switch, the number the M1 backend decision and
// the fiber budget (10 ns per switch) rest on.
//
//   equal flags   the thread and one fiber switch back and forth; both have the same
//                 MXCSR, sticky exception flags included
//   flags differ  the same, but the fiber has a sticky exception flag ("inexact")
//                 that the thread lacks, as ordinary floating-point math leaves it.
//                 A backend that restores MXCSR on every switch loads a different
//                 value each time, which is far slower
//   ring of N     the thread and N fibers in a circle, N from 2 to 512: each switch
//                 goes to a stack last used N switches ago, closer to what the job
//                 system does. Where the cost jumps tells how many fibers a worker
//                 can keep in rotation before its switches go cold (F6.3's pool)
//
// One switch is one direction. The number is the median of several runs, best and
// worst next to it. The harness (ge/bench/Bench.h) pins the program to one logical CPU
// (--cpu N; by default a performance core, F5.13) and prints which kind of core that
// is, because a hybrid CPU's efficiency cores are much slower. It also prints the
// CPU's name: CI's runners are not one machine, and their caches and TLBs move the
// ring's steps. Only compare numbers from one machine and one kind of core. Use the
// Profile or Shipping configuration.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include <xmmintrin.h>

#include "ge/base/Types.h"
#include "ge/bench/Bench.h"
#include "ge/os/Fiber.h"

using ge::f64;
using ge::u32;
using ge::u64;
using ge::usize;
using ge::os::Fiber;
using ge::os::switch_fiber;

namespace {

constexpr u32 kFullRuns = 11;  // runs in a timing run; measure() keeps that many results

// Smaller in a smoke run; set in main().
u32 g_runs = kFullRuns;
std::chrono::milliseconds g_run_time{50};
constexpr u32 kSwitchesPerCheck = 10'000;  // between two looks at the clock
constexpr u32 kMaxRing = 512;
constexpr u32 kRingSizes[] = {2, 4, 8, 16, 32, 64, 128, 256, 512};
constexpr u32 kInexact = 0x20;         // MXCSR's sticky "precision" exception flag
constexpr u32 kExceptionFlags = 0x3F;  // all six sticky flags

// --- The cases ---------------------------------------------------------------------------

struct PingPong {
    Fiber thread;
    Fiber fiber;
    u32 fiber_mxcsr = 0;  // set by the fiber once, when it first runs
};

[[noreturn]] void ping_pong_entry(void* user_data, void*)
{
    auto& state = *static_cast<PingPong*>(user_data);
    _mm_setcsr(state.fiber_mxcsr);
    for (;;) {
        switch_fiber(state.fiber, state.thread);
    }
}

struct Ring;
struct RingSlot {
    Ring* ring = nullptr;
    u32 index = 0;
};
struct Ring {
    Fiber thread;
    Fiber fibers[kMaxRing];
    RingSlot slots[kMaxRing];
    u32 size = 0;
};

[[noreturn]] void ring_entry(void* user_data, void*)
{
    const auto& slot = *static_cast<RingSlot*>(user_data);
    Ring& ring = *slot.ring;
    Fiber& self = ring.fibers[slot.index];
    Fiber& next = slot.index + 1 < ring.size ? ring.fibers[slot.index + 1] : ring.thread;
    for (;;) {
        switch_fiber(self, next);
    }
}

using Clock = std::chrono::steady_clock;

// Runs round() until g_run_time has passed; returns ns per switch. Integer math only
// until the clock stops: a floating-point operation sets MXCSR's "inexact" flag, which
// would change the case being measured.
template <typename Round>
f64 time_run(Round&& round, u32 switches_per_round, u32 thread_mxcsr)
{
    const u32 rounds_per_check = std::max(1u, kSwitchesPerCheck / switches_per_round);
    u64 switches = 0;
    _mm_setcsr(thread_mxcsr);
    const Clock::time_point start = Clock::now();
    Clock::time_point now = start;
    while (now - start < g_run_time) {
        for (u32 i = 0; i < rounds_per_check; ++i) {
            round();
        }
        switches += u64{rounds_per_check} * switches_per_round;
        now = Clock::now();
    }
    const auto elapsed_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count());
    return static_cast<f64>(elapsed_ns) / static_cast<f64>(switches);
}

struct Result {
    f64 median = 0;
    f64 best = 0;
    f64 worst = 0;
};

// thread_mxcsr: the thread side's MXCSR, set again before every run.
template <typename Round>
Result measure(Round&& round, u32 switches_per_round, u32 thread_mxcsr)
{
    f64 runs[kFullRuns];
    time_run(round, switches_per_round, thread_mxcsr);  // warm up: caches, branch predictors, clocks
    for (u32 i = 0; i < g_runs; ++i) {
        runs[i] = time_run(round, switches_per_round, thread_mxcsr);
    }
    std::sort(runs, runs + g_runs);
    return {runs[g_runs / 2], runs[0], runs[g_runs - 1]};
}

ge::bench::Session* g_session = nullptr;

// budget: plan 2.1's 10 ns for the bare switch (0: none).
void print(const char* name, const Result& result, f64 budget = 0)
{
    g_session->record(name, result.median, "ns", budget);
    std::printf("  %-14s %7.2f ns per switch  (best %.2f, worst %.2f)\n", name, result.median, result.best,
                result.worst);
}

// Does a switch carry MXCSR with the fiber? Sets a flag on the fiber's side and looks
// whether the thread still sees it afterwards.
bool fibers_keep_their_own_mxcsr()
{
    PingPong state;
    const u32 clean = _mm_getcsr() & ~kExceptionFlags;
    state.fiber_mxcsr = clean | kInexact;
    if (!state.thread.adopt_thread().has_value()
        || !state.fiber.create({.entry = &ping_pong_entry, .user_data = &state, .name = "probe"}).has_value()) {
        return false;
    }
    _mm_setcsr(clean);
    switch_fiber(state.thread, state.fiber);
    const bool own = (_mm_getcsr() & kInexact) == 0;
    _mm_setcsr(clean);
    state.fiber.destroy();
    state.thread.destroy();
    return own;
}

Result ping_pong(bool flags_differ)
{
    PingPong state;
    const u32 clean = _mm_getcsr() & ~kExceptionFlags;
    state.fiber_mxcsr = flags_differ ? clean | kInexact : clean;
    if (!state.thread.adopt_thread().has_value()
        || !state.fiber.create({.entry = &ping_pong_entry, .user_data = &state, .name = "ping-pong"}).has_value()) {
        std::fputs("creating the fibers failed\n", stderr);
        std::exit(1);
    }
    _mm_setcsr(clean);
    switch_fiber(state.thread, state.fiber);  // the fiber sets its MXCSR once
    _mm_setcsr(clean);
    const Result result = measure([&] { switch_fiber(state.thread, state.fiber); }, 2, clean);
    _mm_setcsr(clean);
    state.fiber.destroy();
    state.thread.destroy();
    return result;
}

Result ring(u32 size)
{
    static Ring state;  // up to 512 fibers: 32 KB of objects, kept off the stack
    state.size = size;
    if (!state.thread.adopt_thread().has_value()) {
        std::fputs("adopting the thread failed\n", stderr);
        std::exit(1);
    }
    for (u32 i = 0; i < size; ++i) {
        state.slots[i] = {&state, i};
        if (!state.fibers[i].create({.entry = &ring_entry, .user_data = &state.slots[i], .name = "ring"}).has_value()) {
            std::fputs("creating the fibers failed\n", stderr);
            std::exit(1);
        }
    }
    // Each ring fiber starts with the same flags as the thread side (none).
    const Result result = measure([&] { switch_fiber(state.thread, state.fibers[0]); }, size + 1,
                                  _mm_getcsr() & ~kExceptionFlags);
    for (u32 i = 0; i < size; ++i) {
        state.fibers[i].destroy();
    }
    state.thread.destroy();
    return result;
}

}  // namespace

int main(int argc, char** argv)
{
    ge::bench::Session session(argc, argv, {.name = "os_fiber", .title = "the bare fiber switch"});
    g_session = &session;
    g_runs = session.pick(kFullRuns, 1u);
    g_run_time = session.pick(std::chrono::milliseconds{50}, std::chrono::milliseconds{1});

    std::printf("Fiber switch, backend %s\n", ge::os::fiber_backend_name());
    std::printf("  fibers keep their own MXCSR: %s\n", fibers_keep_their_own_mxcsr() ? "yes" : "no");
    print("equal flags", ping_pong(false), 10);
    print("flags differ", ping_pong(true));
    for (const u32 size : kRingSizes) {
        char name[16];
        std::snprintf(name, sizeof(name), "ring of %u", size);
        print(name, ring(size));
    }
    return 0;
}
