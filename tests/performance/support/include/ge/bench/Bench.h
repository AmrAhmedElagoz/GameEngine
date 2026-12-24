#pragma once

// The benchmark harness (F0.8, D16, D17). Every program in tests/performance/ is
// built with ge_add_benchmark() (cmake/GETesting.cmake) and starts with a Session:
//
//   int main(int argc, char** argv)
//   {
//       ge::bench::Session session(argc, argv, {.name = "base_array", .title = "Array against std::vector"});
//       const ge::f64 ns = session.time("push 16 ge", 16, [] { ... });  // nanobench, ns per op
//       session.record("push 16 ge/std", ns / std_ns, "ratio", 1.05);  // budgets are checked by bench.py
//   }
//
// The Session sets the conditions every number is measured under (D17, D20):
// - the thread is pinned to one performance core (not CPU 0's core, which takes
//   more interrupts); which CPU and which kind of core is recorded, because a hybrid
//   CPU's efficiency cores are several times slower. Programs that start threads
//   pass Pin::none, as threads inherit the pin, and pin their own threads;
// - transparent huge pages are off for the process (Linux): players don't have
//   large pages, and with THP set to "always" ordinary reservations would get them;
// - Tracy memory events are off; Tracy stays in on-demand mode with no viewer.
//
// Modes, from the command line (scripts/bench.py passes them):
//   (default)        timing: the full run
//   --smoke          each case runs a few times, to check that it still works (ctest
//                    runs every benchmark this way: bench.<module>.<name>)
//   --instructions   under valgrind's callgrind (bench.py runs it): each count() or
//                    time() region is dumped with its operation count, and bench.py
//                    divides. Instruction counts are stable to about 1 %, timings on
//                    shared CI runners are not (D17)
//   --json FILE      write the environment and the results as JSON
//   --cpu N          pin to CPU N instead; --no-pin: don't pin
//
// A smoke or instruction run is "quick": pick(normal, quick) chooses the loop sizes.

#include <nanobench.h>

#include "ge/base/Compiler.h"
#include "ge/base/Types.h"

namespace ge::bench {

enum class Mode : u8 {
    timing,
    smoke,
    instructions,
};

enum class Pin : u8 {
    performance_core,  // the calling thread, to one performance core
    none,              // the program pins its own threads (pin_this_thread())
};

enum class Better : u8 {
    lower,
    higher,
};

struct Options {
    const char* name = "";   // the program in results: "<module>_<name>", as in ge_bench_<module>_<name>
    const char* title = "";  // one line for the console
    Pin pin = Pin::performance_core;
};

// Pins the calling thread to the CPU the session chose (or --cpu N); does nothing
// with --no-pin. Returns whether the thread is pinned.
bool pin_this_thread() noexcept;

namespace detail {
void count_begin() noexcept;
void count_end(const char* name, u64 ops) noexcept;
}  // namespace detail

// Under callgrind (--instructions), the instructions run in its scope, for ops
// operations. Only the thread that made it is counted. Does nothing otherwise.
class [[nodiscard]] Counted {
public:
    Counted(const Counted&) = delete;
    Counted& operator=(const Counted&) = delete;
    ~Counted()
    {
        if (m_name != nullptr) {
            detail::count_end(m_name, m_ops);
        }
    }

private:
    friend class Session;
    Counted(const char* name, u64 ops) noexcept : m_name(name), m_ops(ops)
    {
        if (m_name != nullptr) {
            detail::count_begin();
        }
    }
    const char* m_name;
    u64 m_ops;
};

class Session {
public:
    // Reads the command line (prints the usage and exits on a mistake or --help),
    // sets up the conditions above and prints the environment.
    Session(int argc, char** argv, const Options& options) noexcept;
    // Writes the JSON file (--json).
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    [[nodiscard]] Mode mode() const noexcept { return m_mode; }
    [[nodiscard]] bool quick() const noexcept { return m_mode != Mode::timing; }
    template <class T>
    [[nodiscard]] T pick(T normal, T quick_value) const noexcept
    {
        return quick() ? quick_value : normal;
    }

    // One result. unit: "ns/op", "ns", "ratio", ... budget (0: none) is the plan's
    // limit (section 2.1) in the same unit; bench.py reports a result past it.
    void record(const char* name, f64 value, const char* unit, f64 budget = 0, Better better = Better::lower) noexcept;

    // Instructions of a region, under callgrind; see Counted.
    [[nodiscard]] Counted count(const char* name, u64 ops) const noexcept
    {
        return {m_mode == Mode::instructions ? name : nullptr, ops};
    }

    // A single-threaded case: fn() does ops_per_call operations. Timing: nanobench,
    // 11 epochs of at least 10 ms each, the median; records and returns ns per
    // operation (and instructions per operation where the CPU's counters can be
    // read). Instructions: one warm-up call, then about 100 000 operations in a
    // counted region. Smoke: one call. Returns 0 when nothing was timed.
    template <class Fn>
    f64 time(const char* name, u64 ops_per_call, Fn&& fn, f64 budget = 0)
    {
        if (m_mode == Mode::timing) {
            ankerl::nanobench::Bench bench;
            configure(bench);
            bench.run(name, fn);
            return record_timing(name, ops_per_call, bench.results().back(), budget);
        }
        fn();
        if (m_mode == Mode::instructions) {
            const u64 calls = quick_calls(ops_per_call);
            const Counted counted = count(name, calls * ops_per_call);
            for (u64 i = 0; i < calls; ++i) {
                fn();
            }
        }
        return 0;
    }

private:
    static void configure(ankerl::nanobench::Bench& bench) noexcept;
    f64 record_timing(const char* name, u64 ops_per_call, const ankerl::nanobench::Result& result, f64 budget) noexcept;
    static u64 quick_calls(u64 ops_per_call) noexcept;

    Mode m_mode = Mode::timing;
};

// Keeps a value (and what it points to) alive in the compiler's eyes, so the work
// that made it is not removed. Emits no instruction on Clang and GCC.
template <class T>
GE_FORCEINLINE void keep(const T& value) noexcept
{
    ankerl::nanobench::doNotOptimizeAway(value);
}

}  // namespace ge::bench
