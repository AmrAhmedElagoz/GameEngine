// F3.2: RingBuffer, BitArray and IntrusiveList against their std equivalents
// (F3's "done when": a benchmark against the std equivalent for each container).
//
//   ring fifo     a queue of 64 ints in a steady state: push_back + pop_front,
//                 std::deque against RingBuffer (no allocation after the first)
//   ring push     push_back of 2^16 ints into an empty container (growth)
//   ring iterate  a sum over 2^16 ints with a range-for
//   bits set      2^16 set() and test() at scattered indices of 2^16 bits,
//                 std::vector<bool> against BitArray
//   bits count    the set bits of 2^20 (std::count against count())
//   bits scan     the indices of the set bits of 2^20, one in 61 set (a loop
//                 over every index against for_each_set)
//   list cycle    push_back of 1024 elements, then pop_front of all of them:
//                 std::list allocates a node per element, IntrusiveList links
//                 elements that already exist
//   list iterate  a sum over 1024 elements
//
// Plan 2.1 has no budget for these containers; the ratio ge/std is recorded for
// comparison. ns per operation (nanobench). Use Profile or Shipping.

#include <algorithm>
#include <cstdio>
#include <deque>
#include <list>
#include <vector>

#include "ge/base/BitArray.h"
#include "ge/base/IntrusiveList.h"
#include "ge/base/RingBuffer.h"
#include "ge/bench/Bench.h"

namespace {

using ge::f64;
using ge::u64;
using ge::usize;

// Times both, records ge/std (no budget).
template <class Std, class Ge>
void compare(ge::bench::Session& session, const char* name, u64 ops, Std&& std_case, Ge&& ge_case)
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
    session.record(ratio_name, ge_ns / std_ns, "ratio");
    std::printf("%-14s %10.3f %10.3f %8.2f\n", name, std_ns, ge_ns, ge_ns / std_ns);
}

// --- RingBuffer and std::deque -------------------------------------------------------

constexpr u64 kQueue = 64;
constexpr u64 kCycles = u64{1} << 16;
constexpr u64 kRingCount = u64{1} << 16;

template <class Queue>
void fifo(Queue& queue)
{
    for (u64 i = 0; i < kCycles; ++i) {
        queue.push_back(static_cast<int>(i));
        ge::bench::keep(queue.front());
        queue.pop_front();
    }
}

template <class Queue>
void push_many()
{
    Queue queue;
    for (u64 i = 0; i < kRingCount; ++i) {
        queue.push_back(static_cast<int>(i));
    }
    ge::bench::keep(queue.back());
}

template <class Queue>
void sum(const Queue& queue)
{
    ge::bench::keep(queue);
    unsigned total = 0;
    for (const int v : queue) {
        total += static_cast<unsigned>(v);
    }
    ge::bench::keep(total);
}

// --- BitArray and std::vector<bool> --------------------------------------------------

constexpr usize kBits = usize{1} << 16;
constexpr usize kManyBits = usize{1} << 20;
constexpr usize kSparse = 61;  // one set bit in this many

// Scattered indices, a full-period LCG modulo 2^16, computed once: computed in
// the loop, the compiler turned the sequence into parallel closed forms for one
// container and a serial chain for the other, which measured the index
// arithmetic instead of the bits (2026-12-25).
std::vector<ge::u32> scattered_indices()
{
    std::vector<ge::u32> indices(kBits);
    usize index = 0;
    for (ge::u32& i : indices) {
        index = (index * 40503 + 1) & (kBits - 1);
        i = static_cast<ge::u32>(index);
    }
    return indices;
}

template <class Bits>
void set_and_test(Bits& bits, const std::vector<ge::u32>& indices)
{
    for (const ge::u32 index : indices) {
        if constexpr (requires { bits.set(index); }) {
            bits.set(index);
        } else {
            bits[index] = true;
        }
    }
    usize found = 0;
    for (usize i = indices.size(); i-- > 0;) {
        found += bits[indices[i]] ? 1 : 0;
    }
    ge::bench::keep(found);
}

void scan_std(const std::vector<bool>& bits)
{
    usize total = 0;
    for (usize i = 0; i < bits.size(); ++i) {
        if (bits[i]) {
            total += i;
        }
    }
    ge::bench::keep(total);
}

void scan_ge(const ge::BitArray<>& bits)
{
    usize total = 0;
    bits.for_each_set([&](usize i) { total += i; });
    ge::bench::keep(total);
}

// --- IntrusiveList and std::list -----------------------------------------------------

constexpr usize kListCount = 1024;

struct Element : ge::IntrusiveListNode<> {
    int id = 0;
};

void list_cycle_std()
{
    std::list<int> list;
    for (usize i = 0; i < kListCount; ++i) {
        list.push_back(static_cast<int>(i));
    }
    while (!list.empty()) {
        ge::bench::keep(list.front());
        list.pop_front();
    }
}

void list_cycle_ge(ge::IntrusiveList<Element>& list, Element* elements)
{
    for (usize i = 0; i < kListCount; ++i) {
        list.push_back(elements[i]);
    }
    while (!list.empty()) {
        ge::bench::keep(list.pop_front().id);
    }
}

}  // namespace

int main(int argc, char** argv)
{
    ge::bench::Session session(argc, argv,
                               {.name = "base_containers", .title = "RingBuffer, BitArray, IntrusiveList against std"});
    std::printf("ns per operation (nanobench, median of 11 epochs)\n");
    std::printf("%-14s %10s %10s %8s\n", "", "std", "ge", "ge/std");

    {
        std::deque<int> std_queue(kQueue, 0);
        ge::RingBuffer<int> ge_queue;
        for (u64 i = 0; i < kQueue; ++i) {
            ge_queue.push_back(0);
        }
        compare(session, "ring fifo", kCycles, [&] { fifo(std_queue); }, [&] { fifo(ge_queue); });
    }
    compare(
        session, "ring push", kRingCount, [] { push_many<std::deque<int>>(); },
        [] { push_many<ge::RingBuffer<int>>(); });
    {
        std::deque<int> std_queue;
        ge::RingBuffer<int> ge_queue;
        for (u64 i = 0; i < kRingCount; ++i) {
            std_queue.push_back(static_cast<int>(i));
            ge_queue.push_back(static_cast<int>(i));
        }
        compare(session, "ring iterate", kRingCount, [&] { sum(std_queue); }, [&] { sum(ge_queue); });
    }

    {
        const std::vector<ge::u32> indices = scattered_indices();
        std::vector<bool> std_bits(kBits);
        ge::BitArray<> ge_bits(kBits);
        compare(
            session, "bits set", 2 * kBits, [&] { set_and_test(std_bits, indices); },
            [&] { set_and_test(ge_bits, indices); });
    }
    {
        std::vector<bool> std_bits(kManyBits);
        ge::BitArray<> ge_bits(kManyBits);
        for (usize i = 0; i < kManyBits; i += kSparse) {
            std_bits[i] = true;
            ge_bits.set(i);
        }
        compare(
            session, "bits count", kManyBits,
            [&] { ge::bench::keep(std::count(std_bits.begin(), std_bits.end(), true)); },
            [&] { ge::bench::keep(ge_bits.count()); });
        compare(session, "bits scan", kManyBits, [&] { scan_std(std_bits); }, [&] { scan_ge(ge_bits); });
    }

    {
        std::vector<Element> elements(kListCount);
        ge::IntrusiveList<Element> list;
        compare(
            session, "list cycle", kListCount, [] { list_cycle_std(); }, [&] { list_cycle_ge(list, elements.data()); });

        std::list<int> std_list;
        for (usize i = 0; i < kListCount; ++i) {
            std_list.push_back(static_cast<int>(i));
            elements[i].id = static_cast<int>(i);
            list.push_back(elements[i]);
        }
        compare(
            session, "list iterate", kListCount,
            [&] {
                int total = 0;
                for (const int v : std_list) {
                    total += v;
                }
                ge::bench::keep(total);
            },
            [&] {
                int total = 0;
                for (const Element& e : list) {
                    total += e.id;
                }
                ge::bench::keep(total);
            });
        list.clear();
    }
    return 0;
}
