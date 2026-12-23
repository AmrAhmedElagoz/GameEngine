// F3.1: Array against std::vector (plan section 2.1: "Array push and iterate,
// compared with std::vector: no slower, within 5 % noise").
//
//   push N      push_back of N ints into an empty container, then destroy it:
//               growth, the allocator and the per-element path (N = 16, 1024,
//               2^20)
//   iterate     a sum over 2^20 ints with a range-for
//   push moved  push_back of 4096 empty 24-byte containers (Array<int> /
//               std::vector<int>): growth moves the elements, with memcpy for
//               Array (trivially relocatable), one by one for std::vector
//
// Both use the engine heap: Array through HeapAlloc (mimalloc, D20),
// std::vector through the engine's global operator new (F0.3). Each number is
// nanoseconds per element, the median of several runs. Use Profile or
// Shipping: Debug and Development check every index.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <vector>

#include "ge/base/Array.h"

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kRuns = 9;
constexpr long kElementsPerRun = 1L << 24;

// Keeps a value or pointer alive in the compiler's eyes, so loops and
// allocations are not removed. Emits no instruction.
template <class T>
GE_FORCEINLINE void keep(const T& value)
{
#if GE_COMPILER_MSVC
    static volatile const void* sink;
    sink = &value;
#else
    asm volatile("" : : "r"(&value) : "memory");
#endif
}

template <class Fn>
double median_ns_per_element(long elements, Fn&& fn)
{
    double runs[kRuns];
    for (double& run : runs) {
        const Clock::time_point start = Clock::now();
        fn();
        run = std::chrono::duration<double, std::nano>(Clock::now() - start).count() / static_cast<double>(elements);
    }
    std::sort(runs, runs + kRuns);
    return runs[kRuns / 2];
}

template <class Container>
double push(long count)
{
    const long rounds = kElementsPerRun / count;
    return median_ns_per_element(rounds * count, [&] {
        for (long r = 0; r < rounds; ++r) {
            Container c;
            for (long i = 0; i < count; ++i) {
                // NOLINTNEXTLINE(performance-inefficient-vector-operation): growth is what is measured
                c.push_back(static_cast<int>(i));
            }
            keep(c.data()[count - 1]);
        }
    });
}

template <class Container>
double iterate()
{
    constexpr long kCount = 1L << 20;
    Container c;
    c.reserve(kCount);
    for (long i = 0; i < kCount; ++i) {
        c.push_back(static_cast<int>(i));
    }
    const long passes = kElementsPerRun / kCount;
    return median_ns_per_element(passes * kCount, [&] {
        for (long p = 0; p < passes; ++p) {
            keep(c);
            unsigned sum = 0;
            for (int v : c) {
                sum += static_cast<unsigned>(v);
            }
            keep(sum);
        }
    });
}

template <class Outer>
double push_moved()
{
    constexpr long kCount = 4096;
    const long rounds = (kElementsPerRun / 16) / kCount;
    return median_ns_per_element(rounds * kCount, [&] {
        for (long r = 0; r < rounds; ++r) {
            Outer outer;
            for (long i = 0; i < kCount; ++i) {
                // NOLINTNEXTLINE(performance-inefficient-vector-operation): growth is what is measured
                outer.emplace_back();
            }
            keep(outer.data()[kCount - 1]);
        }
    });
}

void row(const char* name, double std_ns, double ge_ns, bool budgeted)
{
    const double ratio = ge_ns / std_ns;
    const char* verdict = !budgeted ? "" : ratio <= 1.05 ? "ok" : "OVER BUDGET";
    std::printf("%-14s %10.3f %10.3f %8.2f  %s\n", name, std_ns, ge_ns, ratio, verdict);
}

}  // namespace

int main()
{
    std::printf("Array against std::vector, ns per element (median of %d runs)\n", kRuns);
    std::printf("%-14s %10s %10s %8s  %s\n", "", "std", "ge", "ge/std", "budget: ge/std <= 1.05");
    row("push 16", push<std::vector<int>>(16), push<ge::Array<int>>(16), true);
    row("push 1024", push<std::vector<int>>(1024), push<ge::Array<int>>(1024), true);
    row("push 2^20", push<std::vector<int>>(1L << 20), push<ge::Array<int>>(1L << 20), true);
    row("iterate 2^20", iterate<std::vector<int>>(), iterate<ge::Array<int>>(), true);
    row("push moved", push_moved<std::vector<std::vector<int>>>(), push_moved<ge::Array<ge::Array<int>>>(), false);
    return 0;
}
