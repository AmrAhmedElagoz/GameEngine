// F3.4: SparseSet against std::unordered_set<u32> (the std equivalent, F3's "done
// when") and ge::HashSet<u32> (shown for scale).
//
//   insert        2^16 ids into an empty set, no reservation
//   contains      2^16 lookups, present and absent alternating, in another order
//   iterate       a sum over every id
//   insert+erase  the inserts again, then an erase of every id in another order
//                 (each run needs a full set to erase from)
//
// Two layouts of the same 2^16 ids:
//   half       the even ids below 2^17: half the entities have the component,
//              the typical case for an ECS pool; misses are the odd ids
//   scattered  one id in 16 below 2^20: few entities in a large id range, the
//              index's worst case (256 pages, 4 MB, against 1 MB for HashSet);
//              misses are other ids in the same range
//
// Plan 2.1 has no SparseSet budget; ge/std is recorded. ns per operation
// (nanobench). Use Profile or Shipping.

#include <cstdio>
#include <unordered_set>
#include <vector>

#include "ge/base/HashMap.h"
#include "ge/base/SparseSet.h"
#include "ge/bench/Bench.h"

namespace {

using ge::f64;
using ge::u32;
using ge::u64;
using ge::usize;

constexpr usize kCount = usize{1} << 16;

using Std = std::unordered_set<u32>;
using Hash = ge::HashSet<u32>;
using Sparse = ge::SparseSet<>;

struct Layout {
    const char* name;
    std::vector<u32> ids;     // kCount distinct ids, in insertion order
    std::vector<u32> probes;  // present and absent alternating
    std::vector<u32> order;   // the ids in another order, for erasing
};

// A full-period odd step through [0, range) visits every value once: the first
// kCount steps are the ids, the next kCount steps are never ids.
u32 step_id(usize i, u32 range)
{
    return static_cast<u32>((i * 40503 + 12345) % range);
}

Layout half()
{
    Layout layout{"half", std::vector<u32>(kCount), std::vector<u32>(kCount), std::vector<u32>(kCount)};
    for (usize i = 0; i < kCount; ++i) {
        layout.ids[i] = 2 * step_id(i, kCount);  // the even ids below 2^17, shuffled
    }
    for (usize i = 0; i < kCount; ++i) {
        const u32 id = layout.ids[(i * 7919) % kCount];
        layout.probes[i] = i % 2 == 0 ? id : id + 1;  // odd: never an id
        layout.order[i] = id;
    }
    return layout;
}

Layout scattered()
{
    constexpr u32 kRange = u32{1} << 20;
    Layout layout{"scattered", std::vector<u32>(kCount), std::vector<u32>(kCount), std::vector<u32>(kCount)};
    for (usize i = 0; i < kCount; ++i) {
        layout.ids[i] = step_id(i, kRange);
    }
    for (usize i = 0; i < kCount; ++i) {
        const usize step = (i * 7919) % kCount;
        layout.probes[i] = i % 2 == 0 ? step_id(step, kRange) : step_id(kCount + step, kRange);
        layout.order[i] = step_id(step, kRange);
    }
    return layout;
}

template <class Set>
Set filled(const std::vector<u32>& keys)
{
    Set set;
    for (const u32 key : keys) {
        set.insert(key);
    }
    return set;
}

template <class Set>
void lookup(const Set& set, const std::vector<u32>& keys)
{
    usize found = 0;
    for (const u32 key : keys) {
        if constexpr (std::is_same_v<Set, Std>) {
            found += set.count(key);
        } else {
            found += set.contains(key) ? 1 : 0;
        }
    }
    ge::bench::keep(found);
}

template <class Set>
void sum(const Set& set)
{
    u64 total = 0;
    for (const u32 id : set) {
        total += id;
    }
    ge::bench::keep(total);
}

template <class Set>
void insert_erase(const Layout& layout)
{
    Set set = filled<Set>(layout.ids);
    for (const u32 key : layout.order) {
        set.erase(key);
    }
    ge::bench::keep(set.size());
}

template <class S, class H, class G>
void compare(ge::bench::Session& session, const Layout& layout, const char* name, S&& std_case, H&& hash_case,
             G&& sparse_case)
{
    char label[64];
    std::snprintf(label, sizeof(label), "%s %s std", name, layout.name);
    const f64 std_ns = session.time(label, kCount, std_case);
    std::snprintf(label, sizeof(label), "%s %s hashset", name, layout.name);
    const f64 hash_ns = session.time(label, kCount, hash_case);
    std::snprintf(label, sizeof(label), "%s %s ge", name, layout.name);
    const f64 ge_ns = session.time(label, kCount, sparse_case);
    if (session.quick()) {
        return;
    }
    std::snprintf(label, sizeof(label), "%s %s ge/std", name, layout.name);
    session.record(label, ge_ns / std_ns, "ratio");
    std::snprintf(label, sizeof(label), "%s %s", name, layout.name);
    std::printf("%-23s %9.3f %9.3f %9.3f %9.2f\n", label, std_ns, hash_ns, ge_ns, ge_ns / std_ns);
}

}  // namespace

int main(int argc, char** argv)
{
    ge::bench::Session session(argc, argv, {.name = "base_sparse_set", .title = "SparseSet against std"});
    std::printf("ns per operation (nanobench, median of 11 epochs); 2^16 ids\n");
    std::printf("%-23s %9s %9s %9s %9s\n", "", "std", "HashSet", "SparseSet", "ge/std");

    for (const Layout& layout : {half(), scattered()}) {
        compare(
            session, layout, "insert", [&] { ge::bench::keep(filled<Std>(layout.ids).size()); },
            [&] { ge::bench::keep(filled<Hash>(layout.ids).size()); },
            [&] { ge::bench::keep(filled<Sparse>(layout.ids).size()); });
        {
            const auto std_set = filled<Std>(layout.ids);
            const auto hash_set = filled<Hash>(layout.ids);
            const auto sparse_set = filled<Sparse>(layout.ids);
            compare(
                session, layout, "contains", [&] { lookup(std_set, layout.probes); },
                [&] { lookup(hash_set, layout.probes); }, [&] { lookup(sparse_set, layout.probes); });
            compare(
                session, layout, "iterate", [&] { sum(std_set); }, [&] { sum(hash_set); }, [&] { sum(sparse_set); });
        }
        compare(
            session, layout, "insert+erase", [&] { insert_erase<Std>(layout); }, [&] { insert_erase<Hash>(layout); },
            [&] { insert_erase<Sparse>(layout); });
    }
    return 0;
}
