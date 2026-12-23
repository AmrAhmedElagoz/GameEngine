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
// worst next to it. The program pins itself to one logical CPU (--cpu N; by default the
// first performance core, F5.13) and prints which kind of core that is, because a
// hybrid CPU's efficiency cores are much slower. It also prints the CPU's name: CI's runners are not
// one machine, and their caches and TLBs move the ring's steps. Only compare numbers
// from one machine and one kind of core. Use the Profile or Shipping configuration.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <xmmintrin.h>

#include "ge/base/Types.h"
#include "ge/os/Fiber.h"
#include "ge/os/SystemInfo.h"
#include "ge/os/Thread.h"

using ge::f64;
using ge::u32;
using ge::u64;
using ge::usize;
using ge::os::Fiber;
using ge::os::switch_fiber;

namespace {

constexpr u32 kRuns = 11;
constexpr std::chrono::milliseconds kRunTime{50};
constexpr u32 kSwitchesPerCheck = 10'000;  // between two looks at the clock
constexpr u32 kMaxRing = 512;
constexpr u32 kRingSizes[] = {2, 4, 8, 16, 32, 64, 128, 256, 512};
constexpr u32 kInexact = 0x20;         // MXCSR's sticky "precision" exception flag
constexpr u32 kExceptionFlags = 0x3F;  // all six sticky flags

// --- Which CPU, and which kind of core -------------------------------------------------

// The first usable performance core: where budgets are measured (F0.8).
u32 default_cpu()
{
    const ge::os::CpuTopology& topology = ge::os::cpu_topology();
    for (u32 i = 0; i < topology.logical_count; ++i) {
        const ge::os::LogicalCpu& cpu = topology.cpus[i];
        if (cpu.usable && cpu.kind == ge::os::CoreKind::performance) {
            return cpu.cpu;
        }
    }
    return 0;
}

const char* core_kind(u32 cpu)
{
    const ge::os::CpuTopology& topology = ge::os::cpu_topology();
    for (u32 i = 0; i < topology.logical_count; ++i) {
        if (topology.cpus[i].cpu == cpu) {
            if (!topology.is_hybrid()) {
                return "one kind of core";
            }
            switch (topology.cpus[i].kind) {
            case ge::os::CoreKind::performance: return "performance core";
            case ge::os::CoreKind::efficiency: return "efficiency core";
            case ge::os::CoreKind::low_power: return "low-power core";
            }
        }
    }
    return "no such CPU";
}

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

// Runs round() until kRunTime has passed; returns ns per switch. Integer math only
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
    while (now - start < kRunTime) {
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
    f64 runs[kRuns];
    time_run(round, switches_per_round, thread_mxcsr);  // warm up: caches, branch predictors, clocks
    for (f64& run : runs) {
        run = time_run(round, switches_per_round, thread_mxcsr);
    }
    std::sort(runs, runs + kRuns);
    return {runs[kRuns / 2], runs[0], runs[kRuns - 1]};
}

void print(const char* name, const Result& result)
{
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
    u32 cpu = default_cpu();
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--cpu") == 0 && i + 1 < argc) {
            cpu = static_cast<u32>(std::strtoul(argv[++i], nullptr, 10));
        } else {
            std::fprintf(stderr, "usage: %s [--cpu N]\n", argv[0]);
            return 2;
        }
    }
    ge::os::CpuSet pin;
    pin.add(cpu);
    const bool pinned = ge::os::this_thread::set_affinity(pin).has_value();

    std::printf("Fiber switch, backend %s, %s\n", ge::os::fiber_backend_name(), ge::os::cpu_info().brand);
    std::printf("  %s CPU %u (%s)\n", pinned ? "pinned to" : "NOT pinned, asked for", cpu, core_kind(cpu));
    std::printf("  fibers keep their own MXCSR: %s\n", fibers_keep_their_own_mxcsr() ? "yes" : "no");
    print("equal flags", ping_pong(false));
    print("flags differ", ping_pong(true));
    for (const u32 size : kRingSizes) {
        char name[16];
        std::snprintf(name, sizeof(name), "ring of %u", size);
        print(name, ring(size));
    }
    return 0;
}
