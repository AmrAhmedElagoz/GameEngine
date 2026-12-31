// F3.4: SparseSet<Alloc> (D6).
//
// The counting heap (container_probes.h) checks that every byte comes back and
// that the index allocates only the pages its ids are in. A random sequence of
// inserts and erases is compared with std::unordered_set after every step, and
// the parallel-array pattern the ECS will use (erase, then erase_unordered on the
// values) is checked to keep each value with its id.

#include <doctest/doctest.h>

#include <unordered_set>

#include "container_probes.h"
#include "ge/base/Array.h"
#include "ge/base/SparseSet.h"
#include "ge/base/StackAlloc.h"
#include "ge/test/DeathTest.h"
#include "test_pages.h"

using ge::SparseSet;
using ge::u32;
using ge::u64;
using ge::usize;
using namespace ge_test;

namespace {

constexpr u32 kNotFound = SparseSet<>::kNotFound;
constexpr usize kPageBytes = SparseSet<>::kPageSize * sizeof(u32);

// The number of index pages the counting heap holds: blocks of exactly a page.
usize pages_held(const HeapScope& heap)
{
    usize pages = 0;
    for (const auto& [ptr, size] : heap.table) {
        pages += size == kPageBytes ? 1 : 0;
    }
    return pages;
}

static_assert(ge::TriviallyRelocatable<SparseSet<>>);

}  // namespace

TEST_CASE("SparseSet: an empty set never allocates")
{
    HeapScope heap;
    SparseSet<CountingHeap> set;
    CHECK(set.empty());
    CHECK(!set.contains(0));
    CHECK(set.index_of(123456) == kNotFound);
    CHECK(set.erase(7) == kNotFound);
    CHECK(set.ids().empty());
    SparseSet<CountingHeap> moved(ge::move(set));
    CHECK(heap.table.empty());
}

TEST_CASE("SparseSet: insert, contains, index_of; the ids stay packed in insertion order")
{
    SparseSet<> set;
    CHECK(set.insert(5).inserted);
    CHECK(set.insert(0).index == 1);
    const SparseSet<>::Inserted again = set.insert(5);
    CHECK(!again.inserted);
    CHECK(again.index == 0);
    CHECK(set.insert(9000).index == 2);  // another page
    CHECK(set.size() == 3);
    CHECK(set.contains(0));
    CHECK(set.contains(9000));
    CHECK(!set.contains(1));
    CHECK(!set.contains(8999));
    CHECK(set.index_of(9000) == 2);
    CHECK(set[1] == 0);
    u32 expected[] = {5, 0, 9000};
    usize i = 0;
    for (const u32 id : set) {
        CHECK(id == expected[i++]);
    }
    CHECK(set.ids().size() == 3);
}

TEST_CASE("SparseSet: erase moves the last id into the gap and returns the gap")
{
    SparseSet<> set;
    for (u32 id : {10u, 20u, 30u, 40u}) {
        set.insert(id);
    }
    CHECK(set.erase(20) == 1);  // 40 moves to index 1
    CHECK(set.ids()[1] == 40);
    CHECK(set.index_of(40) == 1);
    CHECK(!set.contains(20));
    CHECK(set.erase(40) == 1);  // 30, the last, moves to 1
    CHECK(set.index_of(30) == 1);
    CHECK(set.erase(30) == 1);  // the last one itself
    CHECK(set.size() == 1);
    CHECK(set.erase(30) == kNotFound);
    CHECK(set.erase(12345678) == kNotFound);  // no page there
    CHECK(set.index_of(10) == 0);
    set.insert(20);  // ids come back
    CHECK(set.index_of(20) == 1);
}

TEST_CASE("SparseSet: a parallel value array follows insert and erase")
{
    SparseSet<> set;
    ge::Array<u64> values;
    for (u32 id = 0; id < 1000; id += 3) {
        if (set.insert(id).inserted) {
            values.push_back(u64{id} * 100);
        }
    }
    for (u32 id = 0; id < 1000; id += 9) {
        const u32 slot = set.erase(id);
        if (slot != kNotFound) {
            values.erase_unordered(slot);  // the same move as the set's
        }
    }
    REQUIRE(values.size() == set.size());
    for (u32 i = 0; i < set.size(); ++i) {
        REQUIRE(values[i] == u64{set[i]} * 100);
    }
}

TEST_CASE("SparseSet: random inserts and erases agree with std::unordered_set")
{
    SparseSet<> set;
    std::unordered_set<u32> reference;
    u64 x = 0x9e3779b97f4a7c15ull;
    for (int step = 0; step < 20000; ++step) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        const u32 id = static_cast<u32>(x >> 40) % 5000;  // ids reused often
        if ((x >> 20) % 3 != 0) {
            const bool inserted = set.insert(id).inserted;
            REQUIRE(inserted == reference.insert(id).second);
        } else {
            const bool erased = set.erase(id) != kNotFound;
            REQUIRE(erased == (reference.erase(id) == 1));
        }
        REQUIRE(set.size() == reference.size());
    }
    for (u32 id = 0; id < 5000; ++id) {
        REQUIRE(set.contains(id) == (reference.count(id) == 1));
    }
    for (u32 i = 0; i < set.size(); ++i) {
        REQUIRE(set.index_of(set[i]) == i);
    }
}

TEST_CASE("SparseSet: the index allocates only the pages its ids are in")
{
    HeapScope heap;
    {
        constexpr u32 kPage = SparseSet<>::kPageSize;
        SparseSet<CountingHeap> set;
        set.insert(1);
        CHECK(pages_held(heap) == 1);
        set.insert(kPage - 1);  // the same page
        CHECK(pages_held(heap) == 1);
        set.insert(kPage);
        set.insert(1'000'000);
        set.insert(0xfffffffe);  // the largest id: the last page there can be
        CHECK(pages_held(heap) == 4);
        CHECK(set.contains(0xfffffffe));
        CHECK(!set.contains(0xfffffffd));
        CHECK(!set.contains(4'000'000));  // a page that does not exist
        set.erase(1'000'000);
        CHECK(pages_held(heap) == 4);  // pages stay until the set goes
        set.clear();
        CHECK(set.empty());
        CHECK(!set.contains(1));
        set.insert(1);
        CHECK(set.index_of(1) == 0);
    }
    CHECK(heap.table.empty());  // HeapScope also checks the bytes
}

TEST_CASE("SparseSet: clone, move, swap; every byte comes back")
{
    HeapScope heap;
    SparseSet<CountingHeap> a;
    for (u32 id = 0; id < 10000; id += 7) {
        a.insert(id);
    }
    a.erase(70);
    SparseSet<CountingHeap> b = a.clone();
    CHECK(b.size() == a.size());
    for (u32 i = 0; i < a.size(); ++i) {
        REQUIRE(b[i] == a[i]);  // the same dense order
    }
    SparseSet<CountingHeap> c(ge::move(a));
    CHECK(a.empty());
    CHECK(!a.contains(7));
    a.insert(3);  // a moved-from set is usable
    c.swap(a);
    CHECK(c.size() == 1);
    CHECK(a.contains(7));
    a = ge::move(b);
    CHECK(a.contains(14));
    CHECK(!a.contains(70));
}

TEST_CASE("SparseSet: through AllocatorRef and StackAlloc")
{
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
        SparseSet<ge::AllocatorRef> set{ge::AllocatorRef(counting)};
        for (u32 id = 0; id < 20000; id += 3) {
            set.insert(id);
        }
        CHECK(counting.live_bytes > 0);
    }
    CHECK(counting.live_bytes == 0);

    const ge::test::TestPages pages;  // the arena's memory
    ge::StackArena arena(ge::MemoryTag::containers);
    {
        const ge::StackScope scope(arena);
        SparseSet<ge::StackAlloc> scratch{ge::StackAlloc(arena)};
        scratch.insert(42);
        CHECK(scratch.contains(42));
    }
}

#if GE_ENABLE_ASSERTS
TEST_CASE("SparseSet: the reserved id and indices are checked")
{
    SparseSet<> set;
    set.insert(1);
    GE_EXPECT_DEATH(set.insert(kNotFound), "SparseSet: id 4294967295 is reserved (kNotFound)");
    GE_EXPECT_DEATH(static_cast<void>(set[1]), "SparseSet index 1 out of range (size 1)");
}
#endif
