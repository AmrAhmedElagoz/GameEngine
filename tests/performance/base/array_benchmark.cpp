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
// std::vector through the engine's global operator new (F0.3). Each case is
// timed by nanobench (ns per element), and the budget is the ratio ge/std.
// Use Profile or Shipping: Debug and Development check every index.

#include <cstdio>
#include <vector>

#include "ge/base/Array.h"
#include "ge/bench/Bench.h"

namespace {

using ge::f64;
using ge::u64;

constexpr f64 kBudget = 1.05;  // plan 2.1: no slower than std::vector, within 5 % noise

template <class Container>
void push(u64 count)
{
    Container c;
    for (u64 i = 0; i < count; ++i) {
        // NOLINTNEXTLINE(performance-inefficient-vector-operation): growth is what is measured
        c.push_back(static_cast<int>(i));
    }
    ge::bench::keep(c.data()[count - 1]);
}

template <class Container>
Container filled(u64 count)
{
    Container c;
    c.reserve(count);
    for (u64 i = 0; i < count; ++i) {
        c.push_back(static_cast<int>(i));
    }
    return c;
}

template <class Container>
void iterate(const Container& c)
{
    ge::bench::keep(c);
    unsigned sum = 0;
    for (const int v : c) {
        sum += static_cast<unsigned>(v);
    }
    ge::bench::keep(sum);
}

template <class Outer>
void push_moved(u64 count)
{
    Outer outer;
    for (u64 i = 0; i < count; ++i) {
        // NOLINTNEXTLINE(performance-inefficient-vector-operation): growth is what is measured
        outer.emplace_back();
    }
    ge::bench::keep(outer.data()[count - 1]);
}

// Times both, records ge/std; budgeted rows carry plan 2.1's limit.
template <class Std, class Ge>
void compare(ge::bench::Session& session, const char* name, u64 ops, Std&& std_case, Ge&& ge_case, bool budgeted)
{
    char std_name[64];
    char ge_name[64];
    char ratio_name[64];
    std::snprintf(std_name, sizeof(std_name), "%s std", name);
    std::snprintf(ge_name, sizeof(ge_name), "%s ge", name);
    std::snprintf(ratio_name, sizeof(ratio_name), "%s ge/std", name);
    const f64 std_ns = session.time(std_name, ops, std_case);
    const f64 ge_ns = session.time(ge_name, ops, ge_case);
    if (session.quick()) {
        return;
    }
    const f64 ratio = ge_ns / std_ns;
    session.record(ratio_name, ratio, "ratio", budgeted ? kBudget : 0);
    const char* verdict = !budgeted ? "" : ratio <= kBudget ? "ok" : "OVER BUDGET";
    std::printf("%-14s %10.3f %10.3f %8.2f  %s\n", name, std_ns, ge_ns, ratio, verdict);
}

}  // namespace

int main(int argc, char** argv)
{
    ge::bench::Session session(argc, argv, {.name = "base_array", .title = "Array against std::vector"});
    std::printf("ns per element (nanobench, median of 11 epochs)\n");
    std::printf("%-14s %10s %10s %8s  %s\n", "", "std", "ge", "ge/std", "budget: ge/std <= 1.05");

    // The same sizes in every mode: a quick run (smoke, instructions) makes fewer calls.
    constexpr u64 kLarge = u64{1} << 20;
    compare(session, "push 16", 16, [] { push<std::vector<int>>(16); }, [] { push<ge::Array<int>>(16); }, true);
    compare(session, "push 1024", 1024, [] { push<std::vector<int>>(1024); }, [] { push<ge::Array<int>>(1024); }, true);
    compare(
        session, "push 2^20", kLarge, [] { push<std::vector<int>>(kLarge); }, [] { push<ge::Array<int>>(kLarge); },
        true);

    constexpr u64 count = kLarge;
    const auto std_ints = filled<std::vector<int>>(count);
    const auto ge_ints = filled<ge::Array<int>>(count);
    compare(session, "iterate 2^20", count, [&] { iterate(std_ints); }, [&] { iterate(ge_ints); }, true);

    compare(
        session, "push moved", 4096, [] { push_moved<std::vector<std::vector<int>>>(4096); },
        [] { push_moved<ge::Array<ge::Array<int>>>(4096); }, false);
    return 0;
}
