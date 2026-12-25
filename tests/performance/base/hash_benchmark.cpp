// F3.5: ge::hash against the hashes the std library and ankerl::unordered_dense
// (F3.3's backend, D6) use.
//
//   int          1024 u64 keys: ge::hash(u64), inline; std::hash<u64> (libstdc++:
//                the identity, no mixing at all, shown for scale) and
//                ankerl::unordered_dense::hash<u64> (wyhash's mixer)
//   bytes N      one buffer of N bytes (8, 32, 256, 4096): ge::hash(data, size),
//                out of line; std::hash<std::string_view> and
//                ankerl::unordered_dense::hash<std::string_view>
//
// ns per key or per buffer (nanobench). Plan 2.1 has no hashing budget; the ratio
// against unordered_dense's hash is recorded, since that is what ge::hash
// replaces in the hash map. Use Profile or Shipping.

#include <ankerl/unordered_dense.h>

#include <cstdio>
#include <functional>
#include <string_view>
#include <vector>

#include "ge/base/Hash.h"
#include "ge/bench/Bench.h"

namespace {

using ge::f64;
using ge::u64;
using ge::usize;

constexpr usize kKeys = 1024;

template <class Hasher>
void hash_keys(const std::vector<u64>& keys, Hasher&& hasher)
{
    u64 total = 0;
    for (const u64 key : keys) {
        total += hasher(key);
    }
    ge::bench::keep(total);
}

}  // namespace

int main(int argc, char** argv)
{
    ge::bench::Session session(argc, argv, {.name = "base_hash", .title = "ge::hash against std and unordered_dense"});
    std::printf("ns per key / buffer (nanobench, median of 11 epochs)\n");
    std::printf("%-12s %10s %10s %10s %12s\n", "", "std", "dense", "ge", "ge/dense");

    std::vector<u64> keys(kKeys);
    u64 x = 1;
    for (u64& key : keys) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        key = x;
    }
    {
        const f64 std_ns = session.time("int std", kKeys, [&] { hash_keys(keys, std::hash<u64>{}); });
        const f64 dense_ns = session.time("int dense", kKeys,
                                          [&] { hash_keys(keys, ankerl::unordered_dense::hash<u64>{}); });
        const f64 ge_ns = session.time("int ge", kKeys, [&] { hash_keys(keys, [](u64 k) { return ge::hash(k); }); });
        if (!session.quick()) {
            session.record("int ge/dense", ge_ns / dense_ns, "ratio");
            std::printf("%-12s %10.3f %10.3f %10.3f %12.2f\n", "int", std_ns, dense_ns, ge_ns, ge_ns / dense_ns);
        }
    }

    std::vector<char> buffer(4096);
    for (usize i = 0; i < buffer.size(); ++i) {
        buffer[i] = static_cast<char>(i * 31 + 7);
    }
    for (const usize size : {usize{8}, usize{32}, usize{256}, usize{4096}}) {
        char name[48];
        const std::string_view view(buffer.data(), size);
        std::snprintf(name, sizeof(name), "bytes %zu std", size);
        const f64 std_ns = session.time(name, 1, [&] {
            ge::bench::keep(view);
            ge::bench::keep(std::hash<std::string_view>{}(view));
        });
        std::snprintf(name, sizeof(name), "bytes %zu dense", size);
        const f64 dense_ns = session.time(name, 1, [&] {
            ge::bench::keep(view);
            ge::bench::keep(ankerl::unordered_dense::hash<std::string_view>{}(view));
        });
        std::snprintf(name, sizeof(name), "bytes %zu ge", size);
        const f64 ge_ns = session.time(name, 1, [&] {
            ge::bench::keep(view);
            ge::bench::keep(ge::hash(view.data(), view.size()));
        });
        if (!session.quick()) {
            std::snprintf(name, sizeof(name), "bytes %zu ge/dense", size);
            session.record(name, ge_ns / dense_ns, "ratio");
            std::snprintf(name, sizeof(name), "bytes %zu", size);
            std::printf("%-12s %10.3f %10.3f %10.3f %12.2f\n", name, std_ns, dense_ns, ge_ns, ge_ns / dense_ns);
        }
    }
    return 0;
}
