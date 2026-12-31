// F3.3: HashMap<K, V, Alloc> and HashSet<K, Alloc> (D6).
//
// The probes (container_probes.h) check that every value is destroyed once and
// every byte comes back through the policy. Beyond the basics: lookups by other
// types (converted, or as is), a key type with its own hash found by ADL,
// erase_if, the sorted iteration that deterministic code relies on, and the
// three kinds of policy a map can take (stateless, AllocatorRef, StackAlloc).

#include <doctest/doctest.h>

#include <vector>

#include "container_probes.h"
#include "ge/base/HashMap.h"
#include "ge/base/StackAlloc.h"
#include "test_pages.h"

using ge::HashMap;
using ge::HashSet;
using ge::u64;
using ge::usize;
using namespace ge_test;

namespace probe_keys {

// A key type with its own hash, found by argument-dependent lookup.
struct AssetId {
    ge::u32 bank = 0;
    ge::u32 index = 0;
    bool operator==(const AssetId&) const = default;
    bool operator<(const AssetId& other) const noexcept
    {
        return bank != other.bank ? bank < other.bank : index < other.index;
    }
};
[[nodiscard]] ge::u64 hash(const AssetId& id) noexcept
{
    return ge::hash_combine(ge::hash(id.bank), ge::hash(id.index));
}

// A lookup type that does not convert to AssetId but hashes and compares like it.
struct AssetRef {
    ge::u32 bank = 0;
    ge::u32 index = 0;
};
[[nodiscard]] bool operator==(const AssetRef& ref, const AssetId& id) noexcept
{
    return ref.bank == id.bank && ref.index == id.index;
}
[[nodiscard]] ge::u64 hash(const AssetRef& ref) noexcept
{
    return ge::hash_combine(ge::hash(ref.bank), ge::hash(ref.index));
}

enum class Layer : ge::u8 { world, ui, debug };

}  // namespace probe_keys

using probe_keys::AssetId;
using probe_keys::AssetRef;
using probe_keys::Layer;

static_assert(ge::HashKey<u64>);
static_assert(ge::HashKey<AssetId>);
static_assert(ge::HashLookup<AssetRef, AssetId>);
static_assert(!ge::HashLookup<int, u64>);  // converts: looked up as the key type
static_assert(!ge::HashKey<double>);       // no ge::hash for floating point

TEST_CASE("HashMap: an empty map never allocates")
{
    HeapScope heap;
    HashMap<u64, int, CountingHeap> map;
    CHECK(map.empty());
    CHECK(map.find(1) == nullptr);
    CHECK(!map.contains(1));
    CHECK(!map.erase(1));
    HashMap<u64, int, CountingHeap> moved(ge::move(map));
#if !defined(_ITERATOR_DEBUG_LEVEL) || _ITERATOR_DEBUG_LEVEL == 0
    // Not with MSVC's standard library in Debug (iterator debugging on): there every
    // std::vector, the backend's value container too, allocates a tracking proxy
    // when it is built, through the policy. HeapScope still sees it freed.
    CHECK(heap.table.empty());
#endif
}

TEST_CASE("HashMap: insert, emplace, insert_or_assign, operator[], find, erase")
{
    HashMap<u64, int> map;
    CHECK(map.insert(1, 10));
    CHECK(!map.insert(1, 99));  // already there: unchanged
    CHECK(*map.find(1) == 10);

    const auto added = map.emplace(2, 20);
    CHECK(added.inserted);
    CHECK(added.value == 20);
    const auto existing = map.emplace(2, 99);
    CHECK(!existing.inserted);
    CHECK(existing.value == 20);

    CHECK(map.insert_or_assign(1, 11) == 11);
    CHECK(map.insert_or_assign(3, 30) == 30);
    CHECK(map[4] == 0);  // value-initialized
    map[4] = 40;
    CHECK(*map.find(4) == 40);
    CHECK(map.size() == 4);

    const HashMap<u64, int>& view = map;
    CHECK(*view.find(3) == 30);
    CHECK(view.find(5) == nullptr);
    CHECK(map.erase(3));
    CHECK(!map.erase(3));
    CHECK(!map.contains(3));
    map.clear();
    CHECK(map.empty());
}

TEST_CASE("HashMap: many elements, erasing half, growth from a reservation")
{
    HashMap<u64, u64> map;
    constexpr u64 kCount = 10000;  // 100000 took 3 s under TSan Debug, and over 120 s under SDE
    for (u64 i = 0; i < kCount; ++i) {
        REQUIRE(map.insert(i * 7919, i));
    }
    CHECK(map.size() == kCount);
    for (u64 i = 0; i < kCount; i += 2) {
        REQUIRE(map.erase(i * 7919));
    }
    CHECK(map.size() == kCount / 2);
    for (u64 i = 0; i < kCount; ++i) {
        const u64* value = map.find(i * 7919);
        REQUIRE((value != nullptr) == (i % 2 == 1));
        if (value != nullptr) {
            REQUIRE(*value == i);
        }
    }
    HashMap<u64, u64> reserved;
    reserved.reserve(1000);
    for (u64 i = 0; i < 1000; ++i) {
        reserved.insert(i, i);
    }
    CHECK(reserved.size() == 1000);
}

TEST_CASE("HashMap: lookups by other types, enum, pointer and own-hash keys")
{
    HashMap<u64, int> by_number;
    by_number.insert(5, 50);
    CHECK(*by_number.find(5) == 50);  // int converts to u64: same value, same hash
    CHECK(by_number.contains(static_cast<unsigned char>(5)));
    CHECK(by_number.erase(5));

    HashMap<AssetId, int> assets;
    assets.insert(AssetId{1, 2}, 12);
    CHECK(*assets.find(AssetId{1, 2}) == 12);
    CHECK(*assets.find(AssetRef{1, 2}) == 12);  // as is, no AssetId built
    CHECK(assets.contains(AssetRef{1, 2}));
    CHECK(!assets.contains(AssetRef{2, 1}));
    CHECK(assets.erase(AssetRef{1, 2}));

    HashMap<Layer, int> layers;
    layers.insert(Layer::ui, 1);
    CHECK(*layers.find(Layer::ui) == 1);
    CHECK(layers.find(Layer::debug) == nullptr);

    int a = 0;
    int b = 0;
    HashMap<const int*, char> owners;
    owners.insert(&a, 'a');
    owners.insert(&b, 'b');
    CHECK(*owners.find(&b) == 'b');
}

TEST_CASE("HashMap: iteration visits every element once; values can be changed through it")
{
    HashMap<u64, int> map;
    for (u64 i = 0; i < 100; ++i) {
        map.insert(i, static_cast<int>(i));
    }
    std::vector<int> seen(100, 0);
    for (auto [key, value] : map) {
        ++seen[key];
        value *= 2;
    }
    for (const int count : seen) {
        REQUIRE(count == 1);
    }
    const HashMap<u64, int>& view = map;
    int total = 0;
    for (const auto entry : view) {
        CHECK(entry.value == static_cast<int>(entry.key) * 2);
        total += entry.value;
    }
    CHECK(total == 2 * (99 * 100 / 2));
    HashMap<u64, int>::const_iterator it = map.begin();  // a mutable iterator converts
    CHECK(it != map.end());
}

TEST_CASE("HashMap: erase_if removes while iterating; for_each_sorted visits keys in order")
{
    HashMap<u64, int> map;
    usize multiples_of_3 = 0;
    for (u64 i = 0; i < 1000; ++i) {
        const u64 key = (i * 7919) % 1009;  // 1000 distinct keys: 1009 is prime
        map.insert(key, static_cast<int>(i));
        multiples_of_3 += key % 3 == 0 ? 1 : 0;
    }
    REQUIRE(map.size() == 1000);
    const usize removed = map.erase_if([](const u64& key, int&) { return key % 3 == 0; });
    CHECK(removed == multiples_of_3);
    CHECK(map.size() == 1000 - removed);
    u64 previous = 0;
    bool first = true;
    usize visits = 0;
    map.for_each_sorted([&](const u64& key, int& value) {
        CHECK(key % 3 != 0);
        CHECK((first || key > previous));
        first = false;
        previous = key;
        value = 0;
        ++visits;
    });
    CHECK(visits == map.size());
    const HashMap<u64, int>& view = map;
    view.for_each_sorted([](const u64&, const int& value) { CHECK(value == 0); });

    HashMap<AssetId, int> assets;
    assets.insert(AssetId{2, 0}, 0);
    assets.insert(AssetId{1, 5}, 0);
    assets.insert(AssetId{1, 2}, 0);
    std::vector<AssetId> order;
    assets.for_each_sorted([&](const AssetId& id, int&) { order.push_back(id); });
    CHECK(order == std::vector<AssetId>{{1, 2}, {1, 5}, {2, 0}});
}

TEST_CASE("HashMap: clone and move; every value is destroyed once")
{
    CountScope counts;
    {
        HashMap<u64, Tracked> map;
        for (u64 i = 0; i < 500; ++i) {
            map.emplace(i, static_cast<int>(i));  // grows several times
        }
        CHECK(g_counts.live == 500);
        HashMap<u64, Tracked> copy = map.clone();
        CHECK(g_counts.live == 1000);
        CHECK(copy.find(499)->value == 499);
        HashMap<u64, Tracked> moved(ge::move(map));
        CHECK(map.empty());
        CHECK(moved.size() == 500);
        map.insert(1, Tracked(1));  // a moved-from map is usable
        moved.erase_if([](const u64& key, Tracked&) { return key < 100; });
        CHECK(g_counts.live == 1 + 1000 - 100);
        copy = ge::move(moved);
        CHECK(g_counts.live == 1 + 400);
    }
    CHECK(g_counts.live == 0);
}

TEST_CASE("HashMap and HashSet: every byte goes through the policy and comes back")
{
    {
        HeapScope heap;
        HashMap<u64, u64, CountingHeap> map;
        for (u64 i = 0; i < 5000; ++i) {
            map.insert(i, i);
        }
        HashMap<u64, u64, CountingHeap> copy = map.clone();
        map.erase_if([](const u64& key, u64&) { return key % 2 == 0; });
        HashSet<u64, CountingHeap> set;
        for (u64 i = 0; i < 5000; ++i) {
            set.insert(i);
        }
        CHECK(CountingHeap::bytes > 0);
    }

    struct Counting final : ge::IAllocator {
        usize live_bytes = 0;
        void* allocate(usize size, usize align) noexcept override
        {
            live_bytes += size;
            return ge::default_allocator().allocate(size, align);
        }
        void deallocate(void* ptr, usize size) noexcept override
        {
            live_bytes -= size;
            ge::default_allocator().deallocate(ptr, size);
        }
        bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept override
        {
            if (!ge::default_allocator().try_grow_in_place(ptr, old_size, new_size)) {
                return false;
            }
            live_bytes += new_size - old_size;
            return true;
        }
    };
    Counting counting;
    {
        HashMap<u64, int, ge::AllocatorRef> map{ge::AllocatorRef(counting)};
        for (u64 i = 0; i < 1000; ++i) {
            map.insert(i, 0);
        }
        CHECK(counting.live_bytes > 0);
        CHECK(&map.allocator().allocator() == &counting);
        HashMap<u64, int, ge::AllocatorRef> moved(ge::move(map));
        HashMap<u64, int, ge::AllocatorRef> copy = moved.clone();
        CHECK(copy.size() == 1000);
    }
    CHECK(counting.live_bytes == 0);

    const ge::test::TestPages pages;  // the arena's memory
    ge::StackArena arena(ge::MemoryTag::containers);
    {
        const ge::StackScope scope(arena);
        HashMap<u64, int, ge::StackAlloc> scratch{ge::StackAlloc(arena)};
        for (u64 i = 0; i < 1000; ++i) {
            scratch.insert(i, static_cast<int>(i));
        }
        CHECK(*scratch.find(999) == 999);
        scratch.clear();
    }
}

TEST_CASE("HashSet: insert, contains, erase, erase_if, iteration, for_each_sorted, clone")
{
    HashSet<u64> set;
    CHECK(set.insert(3));
    CHECK(!set.insert(3));
    for (u64 i = 0; i < 100; ++i) {
        set.insert(i);
    }
    CHECK(set.size() == 100);
    CHECK(set.contains(42));
    CHECK(set.contains(42u));
    CHECK(set.erase(42));
    CHECK(!set.contains(42));
    CHECK(set.erase_if([](const u64& key) { return key >= 50; }) == 50);
    usize count = 0;
    for (const u64 key : set) {
        CHECK(key < 50);
        ++count;
    }
    CHECK(count == 49);
    std::vector<u64> order;
    set.for_each_sorted([&](const u64& key) { order.push_back(key); });
    CHECK(std::is_sorted(order.begin(), order.end()));
    CHECK(order.size() == 49);
    HashSet<u64> copy = set.clone();
    HashSet<u64> moved(ge::move(set));
    CHECK(set.empty());
    CHECK(copy.size() == moved.size());

    HashSet<AssetId> assets;
    assets.insert(AssetId{1, 2});
    CHECK(assets.contains(AssetRef{1, 2}));
    CHECK(assets.erase(AssetRef{1, 2}));
}
