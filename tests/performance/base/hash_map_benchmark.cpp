// F3.3: HashMap against its backend used directly (plan 2.1: "HashMap find (hit
// and miss), compared with the backend used directly: at most 3 % slower").
//
//   find hit N    N lookups of present keys, in another order than inserted
//   find miss N   N lookups of absent keys
//                 (N = 1024: in cache; N = 2^20: from memory; random 64-bit keys)
//   find ... seq  the same with the keys 0 to 1023 (hits) and 1024 to 2047
//                 (misses): sequential ids, as entity and asset ids often are
//   insert 2^16   2^16 inserts into an empty map, no reservation (growth)
//   iterate 2^16  a sum over every value
//   erase 2^16    erase of every key, in another order than inserted
//
// dense is ankerl::unordered_dense::map<u64, u64> as it comes (its hash,
// std::allocator); ge is ge::HashMap<u64, u64> (ge::hash, the engine heap through
// the allocator policy). std::unordered_map is shown for scale. ns per
// operation (nanobench). The find rows are budgeted: ge/dense <= 1.03. Use
// Profile or Shipping.

#include <ankerl/unordered_dense.h>

#include <cstdio>
#include <unordered_map>
#include <vector>

#include "ge/base/HashMap.h"
#include "ge/bench/Bench.h"

namespace {

using ge::f64;
using ge::u64;
using ge::usize;

constexpr f64 kFindBudget = 1.03;  // plan 2.1

using Dense = ankerl::unordered_dense::map<u64, u64>;
using Engine = ge::HashMap<u64, u64>;
using Std = std::unordered_map<u64, u64>;

std::vector<u64> random_keys(usize count, u64 seed)
{
    // splitmix64: well mixed. Keys from a plain LCG were not: two LCG sequences
    // are related, and with dense's multiplier its in-cache misses never met a
    // false fingerprint (1.21 ns against 1.54 with these keys), which made ge
    // look 22 % slower on misses with an equally good hash (2026-12-25).
    std::vector<u64> keys(count);
    u64 x = seed * 0x9e3779b97f4a7c15ull;
    for (u64& key : keys) {
        x += 0x9e3779b97f4a7c15ull;
        u64 z = x;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        key = z ^ (z >> 31);
    }
    return keys;
}

// The same keys in another order: a full-period step through the indices.
std::vector<u64> reordered(const std::vector<u64>& keys)
{
    std::vector<u64> order(keys.size());
    for (usize i = 0; i < keys.size(); ++i) {
        order[i] = keys[(i * 40503) % keys.size()];
    }
    return order;
}

template <class Map>
Map filled(const std::vector<u64>& keys)
{
    Map map;
    for (const u64 key : keys) {
        map.insert({key, key});
    }
    return map;
}
template <>
Engine filled<Engine>(const std::vector<u64>& keys)
{
    Engine map;
    for (const u64 key : keys) {
        map.insert(key, key);
    }
    return map;
}

template <class Map>
void lookup(const Map& map, const std::vector<u64>& keys)
{
    u64 total = 0;
    for (const u64 key : keys) {
        if constexpr (std::is_same_v<Map, Engine>) {
            const u64* value = map.find(key);
            total += value != nullptr ? *value : 1;
        } else {
            const auto it = map.find(key);
            total += it != map.end() ? it->second : 1;
        }
    }
    ge::bench::keep(total);
}

template <class Map>
void insert_all(const std::vector<u64>& keys)
{
    Map map = filled<Map>(keys);
    ge::bench::keep(map.size());
}

template <class Map>
void iterate(const Map& map)
{
    u64 total = 0;
    for (const auto& entry : map) {
        if constexpr (std::is_same_v<Map, Engine>) {
            total += entry.value;
        } else {
            total += entry.second;
        }
    }
    ge::bench::keep(total);
}

template <class Map>
void erase_all(const std::vector<u64>& keys, const std::vector<u64>& order)
{
    Map map = filled<Map>(keys);
    for (const u64 key : order) {
        map.erase(key);
    }
    ge::bench::keep(map.size());
}

// Times std, dense and ge; records ge/dense, with the budget on the find rows.
template <class S, class D, class G>
void compare(ge::bench::Session& session, const char* name, u64 ops, S&& std_case, D&& dense_case, G&& ge_case,
             bool budgeted)
{
    char label[64];
    std::snprintf(label, sizeof(label), "%s std", name);
    const f64 std_ns = session.time(label, ops, std_case);
    std::snprintf(label, sizeof(label), "%s dense", name);
    const f64 dense_ns = session.time(label, ops, dense_case);
    std::snprintf(label, sizeof(label), "%s ge", name);
    const f64 ge_ns = session.time(label, ops, ge_case);
    if (session.quick()) {
        return;
    }
    std::snprintf(label, sizeof(label), "%s ge/dense", name);
    session.record(label, ge_ns / dense_ns, "ratio", budgeted ? kFindBudget : 0);
    const char* verdict = !budgeted ? "" : ge_ns / dense_ns <= kFindBudget ? "ok" : "OVER BUDGET";
    std::printf("%-15s %9.3f %9.3f %9.3f %9.2f  %s\n", name, std_ns, dense_ns, ge_ns, ge_ns / dense_ns, verdict);
}

}  // namespace

int main(int argc, char** argv)
{
    ge::bench::Session session(argc, argv, {.name = "base_hash_map", .title = "HashMap against its backend"});
    std::printf("ns per operation (nanobench, median of 11 epochs)\n");
    std::printf("%-15s %9s %9s %9s %9s  %s\n", "", "std", "dense", "ge", "ge/dense", "budget: find ge/dense <= 1.03");

    // A quick run (smoke, instruction counts) skips 2^20: filling four maps of it took
    // 40 s as a TSan Debug smoke test, and its instructions per lookup are the 1024
    // case's (37.1); only its timing, from memory, is new.
    for (const usize count : {usize{1024}, usize{1} << 20}) {
        if (count > 1024 && session.quick()) {
            continue;
        }
        const std::vector<u64> keys = random_keys(count, 1);
        const std::vector<u64> hits = reordered(keys);
        const std::vector<u64> misses = random_keys(count, 2);
        const auto std_map = filled<Std>(keys);
        const auto dense_map = filled<Dense>(keys);
        const auto ge_map = filled<Engine>(keys);
        char name[32];
        std::snprintf(name, sizeof(name), count == 1024 ? "find hit 1024" : "find hit 2^20");
        compare(
            session, name, count, [&] { lookup(std_map, hits); }, [&] { lookup(dense_map, hits); },
            [&] { lookup(ge_map, hits); }, true);
        std::snprintf(name, sizeof(name), count == 1024 ? "find miss 1024" : "find miss 2^20");
        compare(
            session, name, count, [&] { lookup(std_map, misses); }, [&] { lookup(dense_map, misses); },
            [&] { lookup(ge_map, misses); }, true);
    }

    {
        std::vector<u64> keys(1024);
        std::vector<u64> misses(1024);
        for (u64 i = 0; i < 1024; ++i) {
            keys[i] = i;
            misses[i] = 1024 + i;
        }
        const std::vector<u64> hits = reordered(keys);
        const auto std_map = filled<Std>(keys);
        const auto dense_map = filled<Dense>(keys);
        const auto ge_map = filled<Engine>(keys);
        compare(
            session, "find hit seq", 1024, [&] { lookup(std_map, hits); }, [&] { lookup(dense_map, hits); },
            [&] { lookup(ge_map, hits); }, true);
        compare(
            session, "find miss seq", 1024, [&] { lookup(std_map, misses); }, [&] { lookup(dense_map, misses); },
            [&] { lookup(ge_map, misses); }, true);
    }

    constexpr usize kCount = usize{1} << 16;
    const std::vector<u64> keys = random_keys(kCount, 3);
    const std::vector<u64> order = reordered(keys);
    compare(
        session, "insert 2^16", kCount, [&] { insert_all<Std>(keys); }, [&] { insert_all<Dense>(keys); },
        [&] { insert_all<Engine>(keys); }, false);
    {
        const auto std_map = filled<Std>(keys);
        const auto dense_map = filled<Dense>(keys);
        const auto ge_map = filled<Engine>(keys);
        compare(
            session, "iterate 2^16", kCount, [&] { iterate(std_map); }, [&] { iterate(dense_map); },
            [&] { iterate(ge_map); }, false);
    }
    compare(
        session, "erase 2^16", kCount, [&] { erase_all<Std>(keys, order); }, [&] { erase_all<Dense>(keys, order); },
        [&] { erase_all<Engine>(keys, order); }, false);
    return 0;
}
