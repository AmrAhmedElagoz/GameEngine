// F3.2: RingBuffer<T, Alloc> and FixedRingBuffer (D6).
//
// The probes (container_probes.h) check that every element is destroyed once and
// every byte comes back. Growth is checked on both paths: a new block (the
// counting heap never grows in place) and growth in place (GrowingArena, whose
// last block always grows), each with the ring wrapped either way.

#include <doctest/doctest.h>

#include <cstdint>

#include "container_probes.h"
#include "ge/base/RingBuffer.h"
#include "ge/test/DeathTest.h"

using ge::RingBuffer;
using ge::usize;
using namespace ge_test;

namespace {

// A bump allocator over one buffer whose last block always grows in place.
struct GrowingArena {
    alignas(64) static inline unsigned char buffer[1 << 16];
    static inline usize used = 0;
    static inline void* last = nullptr;
    static inline int grown = 0;  // successful in-place growths

    [[nodiscard]] void* allocate(usize size, usize) noexcept
    {
        void* block = buffer + used;
        used += (size + 63) & ~usize{63};
        REQUIRE(used <= sizeof(buffer));
        last = block;
        return block;
    }
    void deallocate(void*, usize) noexcept {}
    [[nodiscard]] bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept
    {
        if (ptr != last) {
            return false;
        }
        used += ((new_size + 63) & ~usize{63}) - ((old_size + 63) & ~usize{63});
        REQUIRE(used <= sizeof(buffer));
        ++grown;
        return true;
    }
    [[nodiscard]] static constexpr bool can_transfer(const void*) noexcept { return true; }
};

struct ArenaScope {
    ArenaScope()
    {
        GrowingArena::used = 0;
        GrowingArena::last = nullptr;
        GrowingArena::grown = 0;
    }
};

int value_of(const Tracked& t)
{
    return t.value;
}

// The values from the front, for comparing with a list.
template <class R>
bool holds(const R& ring, std::initializer_list<int> values)
{
    if (ring.size() != values.size()) {
        return false;
    }
    usize i = 0;
    for (const int v : values) {
        if (value_of(ring[i++]) != v) {
            return false;
        }
    }
    return true;
}

// Fills a ring of capacity 8 so that it wraps: head at 5, elements 0..7.
template <class R>
void fill_wrapped(R& ring)
{
    for (int i = 0; i < 8; ++i) {
        ring.push_back(-1);
    }
    for (int i = 0; i < 5; ++i) {
        ring.pop_front();
    }
    for (int i = 0; i < 5; ++i) {
        ring.push_back(-1);
    }
    for (int i = 0; i < 8; ++i) {
        ring.pop_front();
        ring.push_back(i);
    }
}

static_assert(ge::TriviallyRelocatable<RingBuffer<int>>);
static_assert(!ge::TriviallyRelocatable<ge::FixedRingBuffer<int, 4>>);
static_assert(sizeof(RingBuffer<int>) == 4 * sizeof(void*));

}  // namespace

TEST_CASE("RingBuffer: an empty ring never allocates")
{
    HeapScope heap;
    RingBuffer<int, CountingHeap> ring;
    CHECK(ring.empty());
    CHECK(ring.capacity() == 0);
    CHECK(!ring.full());  // nothing allocated yet
    CHECK(heap.table.empty());
    RingBuffer<int, CountingHeap> moved(ge::move(ring));
    CHECK(heap.table.empty());
}

TEST_CASE("RingBuffer: first in, first out; the capacity is a power of two and doubles")
{
    HeapScope heap;
    RingBuffer<int, CountingHeap> ring;
    ring.push_back(1);
    CHECK(ring.capacity() == 16);  // one cache line of ints
    for (int i = 2; i <= 16; ++i) {
        ring.push_back(i);
    }
    CHECK(ring.full());
    ring.push_back(17);
    CHECK(ring.capacity() == 32);
    for (int i = 1; i <= 17; ++i) {
        CHECK(ring.front() == i);
        ring.pop_front();
    }
    CHECK(ring.empty());

    RingBuffer<char, CountingHeap> bytes;
    bytes.push_back('a');
    CHECK(bytes.capacity() == 64);
    struct Big {
        char data[24];
    };
    RingBuffer<Big, CountingHeap> big;
    big.push_back({});
    CHECK(big.capacity() == 4);  // at least 4 elements
}

TEST_CASE("RingBuffer: both ends, indices from the front, and wrapping")
{
    CountScope counts;
    HeapScope heap;
    RingBuffer<Tracked, CountingHeap> ring;
    ring.push_back(2);
    ring.push_back(3);
    ring.push_front(1);
    ring.push_front(0);
    CHECK(holds(ring, {0, 1, 2, 3}));
    CHECK(ring.front().value == 0);
    CHECK(ring.back().value == 3);
    ring.pop_back();
    ring.pop_front();
    CHECK(holds(ring, {1, 2}));

    // Round and round a ring that never grows.
    const usize capacity = ring.capacity();
    for (int i = 0; i < 1000; ++i) {
        ring.push_back(i);
        ring.pop_front();
    }
    CHECK(ring.capacity() == capacity);
    CHECK(holds(ring, {998, 999}));
    CHECK(g_counts.live == 2);

    int expected = 998;
    for (const Tracked& t : ring) {
        CHECK(t.value == expected++);
    }
    const RingBuffer<Tracked, CountingHeap>& view = ring;
    auto it = view.begin();
    CHECK(it->value == 998);
    CHECK((++it)->value == 999);
    CHECK(++it == view.end());
}

TEST_CASE("RingBuffer: growing a wrapped ring into a new block unwraps it")
{
    CountScope counts;
    HeapScope heap;
    RingBuffer<Tracked, CountingHeap> ring;
    ring.reserve(8);
    REQUIRE(ring.capacity() == 8);
    fill_wrapped(ring);
    const ge::RingBuffer<Tracked, CountingHeap>::Parts<Tracked> before = ring.parts();
    CHECK(before.first.size() == 3);
    CHECK(before.second.size() == 5);
    ring.push_back(8);
    CHECK(ring.capacity() == 16);
    CHECK(holds(ring, {0, 1, 2, 3, 4, 5, 6, 7, 8}));
    CHECK(ring.parts().second.empty());
    CHECK(g_counts.live == 9);
}

TEST_CASE("RingBuffer: growing a wrapped ring in place moves the shorter half")
{
    ArenaScope arena;
    CountScope counts;
    {
        // Head at 5 of 8: 3 elements before the old end, 5 wrapped. The 3 move up.
        RingBuffer<Relocated, GrowingArena> ring;
        ring.reserve(8);
        fill_wrapped(ring);
        const Relocated* block = ring.parts().second.data();
        ring.push_back(8);
        CHECK(GrowingArena::grown == 1);
        CHECK(ring.parts().second.data() == block);  // same block
        CHECK(holds(ring, {0, 1, 2, 3, 4, 5, 6, 7, 8}));
    }
    {
        // Head at 2 of 8: 6 before the end, 2 wrapped. The 2 move after the old end.
        RingBuffer<Tracked, GrowingArena> ring;
        ring.reserve(8);
        for (int i = 0; i < 8; ++i) {
            ring.push_back(-1);
        }
        ring.pop_front();
        ring.pop_front();
        ring.push_back(-1);
        ring.push_back(-1);
        for (int i = 0; i < 8; ++i) {
            ring.pop_front();
            ring.push_back(i);
        }
        ring.push_front(-1);  // full: grows, then adds at the front
        CHECK(GrowingArena::grown == 2);
        CHECK(holds(ring, {-1, 0, 1, 2, 3, 4, 5, 6, 7}));
    }
    CHECK(g_counts.live == 0);
}

TEST_CASE("RingBuffer: arguments may be elements of the same ring, also when it grows")
{
    CountScope counts;
    RingBuffer<Tracked> ring;
    ring.reserve(4);
    for (int i = 0; i < 4; ++i) {
        ring.push_back(i);
    }
    REQUIRE(ring.full());
    ring.push_back(ring.front());
    ring.push_front(ring.back());
    CHECK(holds(ring, {0, 0, 1, 2, 3, 0}));
}

TEST_CASE("RingBuffer: parts, pop_front(count) and clear")
{
    CountScope counts;
    RingBuffer<Tracked> ring;
    ring.reserve(8);
    fill_wrapped(ring);
    const auto parts = ring.parts();
    CHECK(parts.first[0].value == 0);
    CHECK(parts.second[0].value == 3);
    CHECK(parts.first.size() + parts.second.size() == 8);
    ring.pop_front(4);
    CHECK(holds(ring, {4, 5, 6, 7}));
    CHECK(ring.parts().second.empty());
    ring.pop_front(0);
    CHECK(ring.size() == 4);
    ring.clear();
    CHECK(ring.empty());
    CHECK(ring.capacity() == 8);
    CHECK(g_counts.live == 0);
    CHECK(RingBuffer<int>().parts().first.empty());
}

TEST_CASE("RingBuffer: clone, move and swap")
{
    CountScope counts;
    HeapScope heap;
    RingBuffer<Tracked, CountingHeap> a;
    a.reserve(8);
    fill_wrapped(a);
    RingBuffer<Tracked, CountingHeap> b = a.clone();
    CHECK(holds(b, {0, 1, 2, 3, 4, 5, 6, 7}));
    RingBuffer<Tracked, CountingHeap> c(ge::move(a));
    CHECK(a.empty());
    CHECK(a.capacity() == 0);
    CHECK(holds(c, {0, 1, 2, 3, 4, 5, 6, 7}));
    b.pop_back();
    c.swap(b);
    CHECK(c.size() == 7);
    CHECK(b.size() == 8);
    a = ge::move(b);
    CHECK(holds(a, {0, 1, 2, 3, 4, 5, 6, 7}));
    CHECK(g_counts.live == 15);
}

TEST_CASE("FixedRingBuffer: holds N elements inside the object; moving moves them")
{
    CountScope counts;
    ge::FixedRingBuffer<Tracked, 4> ring;
    for (int i = 0; i < 4; ++i) {
        ring.push_back(i);
    }
    CHECK(ring.capacity() == 4);
    CHECK(ring.full());
    const auto* object = reinterpret_cast<const unsigned char*>(&ring);
    const auto* front = reinterpret_cast<const unsigned char*>(&ring.front());
    CHECK((front >= object && front < object + sizeof(ring)));
    ring.pop_front();
    ring.push_back(4);  // wraps inside the buffer
    CHECK(holds(ring, {1, 2, 3, 4}));
    ge::FixedRingBuffer<Tracked, 4> moved(ge::move(ring));
    CHECK(holds(moved, {1, 2, 3, 4}));
    CHECK(ring.empty());
    CHECK(g_counts.live == 4);

    // An inline buffer that is not a power of two: the largest power that fits.
    ge::RingBuffer<int, ge::InlineAlloc<6 * sizeof(int), alignof(int)>> small;
    small.push_back(1);
    CHECK(small.capacity() == 4);
}

TEST_CASE("RingBuffer: over-aligned elements")
{
    struct alignas(64) Wide {
        float lanes[16];
    };
    RingBuffer<Wide> ring;
    for (int i = 0; i < 9; ++i) {
        ring.push_front(Wide{{static_cast<float>(i)}});
    }
    CHECK(reinterpret_cast<std::uintptr_t>(&ring.back()) % 64 == 0);
    CHECK(ring.front().lanes[0] == 8.0f);
}

#if GE_ENABLE_ASSERTS
TEST_CASE("RingBuffer: indices and preconditions are checked; overflowing is fatal")
{
    RingBuffer<int> ring;
    ring.push_back(1);
    GE_EXPECT_DEATH(static_cast<void>(ring[1]), "RingBuffer index 1 out of range (size 1)");
    GE_EXPECT_DEATH(ring.pop_front(2), "RingBuffer::pop_front(2) (size 1)");
    GE_EXPECT_DEATH(RingBuffer<int>().pop_front(), "RingBuffer::pop_front() on an empty ring");
    GE_EXPECT_DEATH(RingBuffer<int>().pop_back(), "RingBuffer::pop_back() on an empty ring");
    GE_EXPECT_DEATH(static_cast<void>(RingBuffer<int>().front()), "RingBuffer::front() on an empty ring");
    GE_EXPECT_DEATH(static_cast<void>(RingBuffer<int>().back()), "RingBuffer::back() on an empty ring");
    GE_EXPECT_DEATH(ring.reserve(~usize{0}), "RingBuffer: more elements than the address space can hold");

    ge::FixedRingBuffer<int, 2> two;
    two.push_back(1);
    two.push_back(2);
    GE_EXPECT_DEATH(two.push_back(3), "FixedAlloc: cannot allocate");
}
#endif
