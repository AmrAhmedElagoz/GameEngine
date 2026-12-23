// F3.1: Array<T, Alloc>, SmallVector and FixedArray (D7).
//
// Element counting (Tracked) checks that every constructed element is destroyed
// exactly once; a counting policy (CountingHeap) checks that every byte comes
// back and that each free passes the size the block was allocated or last grown
// with (the contract of Allocator.h).

#include <doctest/doctest.h>

#include <cstdint>
#include <type_traits>
#include <unordered_map>

#include "ge/base/Allocator.h"
#include "ge/base/Array.h"
#include "ge/test/DeathTest.h"

using ge::Array;
using ge::usize;

namespace {

// --- Element and allocator probes -----------------------------------------------

struct Counts {
    int live = 0;
    int moves = 0;
    int copies = 0;
};
Counts g_counts;

struct Tracked {
    int value = 0;

    Tracked(int v = 0) noexcept : value(v) { ++g_counts.live; }
    Tracked(const Tracked& other) noexcept : value(other.value)
    {
        ++g_counts.live;
        ++g_counts.copies;
    }
    Tracked(Tracked&& other) noexcept : value(other.value)
    {
        other.value = -1;
        ++g_counts.live;
        ++g_counts.moves;
    }
    Tracked& operator=(const Tracked& other) noexcept
    {
        value = other.value;
        ++g_counts.copies;
        return *this;
    }
    Tracked& operator=(Tracked&& other) noexcept
    {
        value = other.value;
        other.value = -1;
        ++g_counts.moves;
        return *this;
    }
    ~Tracked()
    {
        value = -2;
        --g_counts.live;
    }
};

// The same element, opted in to trivial relocation.
struct Relocated : Tracked {
    static constexpr bool kTriviallyRelocatable = true;
    using Tracked::Tracked;
};

// Starts each test from zero, and checks at the end that nothing leaked.
struct CountScope {
    CountScope() { g_counts = {}; }
    ~CountScope() { CHECK(g_counts.live == 0); }
};

// A stateless heap policy that counts bytes and blocks, and checks the size
// passed to every free.
struct CountingHeap {
    static inline std::unordered_map<void*, usize>* blocks = nullptr;
    static inline ge::isize bytes = 0;

    [[nodiscard]] void* allocate(usize size, usize align) noexcept
    {
        void* ptr = ge::HeapAlloc<>{}.allocate(size, align);
        (*blocks)[ptr] = size;
        bytes += static_cast<ge::isize>(size);
        return ptr;
    }
    void deallocate(void* ptr, usize size) noexcept
    {
        const auto it = blocks->find(ptr);
        REQUIRE(it != blocks->end());
        CHECK(it->second == size);
        blocks->erase(it);
        bytes -= static_cast<ge::isize>(size);
        ge::HeapAlloc<>{}.deallocate(ptr, size);
    }
    [[nodiscard]] bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept
    {
        CHECK((*blocks)[ptr] == old_size);
        if (!ge::HeapAlloc<>{}.try_grow_in_place(ptr, old_size, new_size)) {
            return false;
        }
        (*blocks)[ptr] = new_size;
        bytes += static_cast<ge::isize>(new_size - old_size);
        return true;
    }
    [[nodiscard]] static constexpr bool can_transfer(const void*) noexcept { return true; }
};

// Installs the counting heap's table; checks at the end that every block came back.
struct HeapScope {
    std::unordered_map<void*, usize> table;
    HeapScope()
    {
        CountingHeap::blocks = &table;
        CountingHeap::bytes = 0;
    }
    ~HeapScope()
    {
        CHECK(table.empty());
        CHECK(CountingHeap::bytes == 0);
        CountingHeap::blocks = nullptr;
    }
};

bool inside(const void* ptr, const void* object, usize size)
{
    const auto p = reinterpret_cast<std::uintptr_t>(ptr);
    const auto o = reinterpret_cast<std::uintptr_t>(object);
    return p >= o && p < o + size;
}

int value_of(int v)
{
    return v;
}
int value_of(const Tracked& t)
{
    return t.value;
}

template <class A>
void fill(A& array, int count)
{
    for (int i = 0; i < count; ++i) {
        array.push_back(i);
    }
}

template <class A>
bool holds_sequence(const A& array, int count)
{
    if (array.size() != static_cast<usize>(count)) {
        return false;
    }
    for (int i = 0; i < count; ++i) {
        if (value_of(array[static_cast<usize>(i)]) != i) {
            return false;
        }
    }
    return true;
}

// --- Compile-time checks ------------------------------------------------------------

// D7: three pointers with a stateless policy, on every compiler (GE_NO_UNIQUE_ADDRESS).
static_assert(sizeof(Array<int>) == 3 * sizeof(void*));
static_assert(sizeof(Array<int, ge::FrameAlloc>) == 3 * sizeof(void*));
static_assert(sizeof(Array<int, CountingHeap>) == 3 * sizeof(void*));
static_assert(sizeof(Array<int, ge::AllocatorRef>) == 4 * sizeof(void*));

// The default policy counts against the containers tag.
static_assert(std::is_same_v<Array<int>, Array<int, ge::HeapAlloc<ge::MemoryTag::containers>>>);

// Trivial relocation: numbers and opted-in types yes; a type with its own move
// constructor no; arrays yes, unless their policy keeps an inline buffer.
static_assert(ge::TriviallyRelocatable<int> && ge::TriviallyRelocatable<Relocated>);
static_assert(!ge::TriviallyRelocatable<Tracked>);
static_assert(ge::TriviallyRelocatable<Array<Tracked>> && ge::TriviallyRelocatable<Array<int, ge::AllocatorRef>>);
static_assert(!ge::TriviallyRelocatable<ge::SmallVector<int, 4>> && !ge::TriviallyRelocatable<ge::FixedArray<int, 4>>);

// Copying is explicit.
static_assert(!std::is_copy_constructible_v<Array<int>> && !std::is_copy_assignable_v<Array<int>>);
static_assert(std::is_nothrow_move_constructible_v<Array<int>> && std::is_nothrow_move_assignable_v<Array<int>>);

// An array of the type being declared.
struct Node {
    Array<Node> children;
    int id = 0;
};

}  // namespace

// --- Tests -------------------------------------------------------------------------

TEST_CASE("Array: an empty array never allocates")
{
    HeapScope heap;
    Array<int, CountingHeap> a;
    CHECK(a.empty());
    CHECK(a.data() == nullptr);
    CHECK(a.capacity() == 0);
    Array<int, CountingHeap> b(ge::move(a));
    a.clear();
    a.shrink_to_fit();
    a.reserve(0);
    a.resize(0);
    a.append({});
    b = ge::move(a);
    CHECK(heap.table.empty());
}

TEST_CASE("Array: push_back, access, pop_back; the first block fills a cache line, then the capacity doubles")
{
    Array<int> a;
    a.push_back(7);
    CHECK(a.size() == 1);
    CHECK(a.capacity() == 64 / sizeof(int));
    CHECK(a.front() == 7);
    CHECK(a.back() == 7);
    fill(a, 16);  // 17 elements
    CHECK(a.capacity() == 2 * (64 / sizeof(int)));
    CHECK(a[16] == 15);
    a.pop_back();
    CHECK(a.size() == 16);
    CHECK(a.back() == 14);

    struct Big {
        char bytes[100];
    };
    Array<Big> big;
    big.push_back({});
    CHECK(big.capacity() == 4);  // at least 4 elements

    int sum = 0;
    for (int v : a) {
        sum += v;
    }
    CHECK(sum == 7 + (0 + 14) * 15 / 2);
}

TEST_CASE("Array: growth keeps every element; relocatable elements are moved with memcpy")
{
    CountScope counts;
    {
        Array<Tracked> moved_one_by_one;
        fill(moved_one_by_one, 100);
        CHECK(holds_sequence(moved_one_by_one, 100));
        CHECK(g_counts.live == 100);
        CHECK(g_counts.moves > 0);  // growth: a move constructor per element
    }
    CHECK(g_counts.live == 0);
    g_counts = {};
    {
        Array<Relocated> memcpy_grown;
        for (int i = 0; i < 100; ++i) {
            memcpy_grown.emplace_back(i);
        }
        CHECK(holds_sequence(memcpy_grown, 100));
        CHECK(g_counts.live == 100);
        CHECK(g_counts.moves == 0);
        CHECK(g_counts.copies == 0);
    }
}

TEST_CASE("Array: arrays of arrays grow without touching the inner elements")
{
    CountScope counts;
    Array<Array<Tracked>> outer;
    for (int i = 0; i < 50; ++i) {
        Array<Tracked>& inner = outer.emplace_back();
        for (int v = 0; v < 3; ++v) {
            inner.emplace_back(v);
        }
    }
    CHECK(g_counts.moves == 0);  // inner blocks moved as three words each
    CHECK(holds_sequence(outer[49], 3));

    Node root;
    root.children.resize(3);
    root.children[1].children.push_back(Node{{}, 5});
    CHECK(root.children[1].children[0].id == 5);
}

TEST_CASE("Array: arguments may be elements of the same array, also when it grows")
{
    CountScope counts;
    Array<Tracked> a;
    fill(a, static_cast<int>(64 / sizeof(Tracked)));  // exactly full
    REQUIRE(a.size() == a.capacity());
    a.push_back(a[3]);
    CHECK(a.back().value == 3);

    fill(a, static_cast<int>(a.capacity() - a.size()));  // full again
    a.emplace_back(a[5]);
    CHECK(a.back().value == 5);

    Array<Tracked> b = {1, 2, 3};
    b.shrink_to_fit();
    REQUIRE(b.size() == b.capacity());
    b.append(b);  // grows; copies its own elements
    REQUIRE(b.size() == 6);
    CHECK(b[3].value == 1);
    CHECK(b[5].value == 3);

    b.shrink_to_fit();
    b.resize(10, b[0]);
    CHECK(b[9].value == 1);

    b.insert(0, b[5]);
    CHECK(b[0].value == 3);
    b.insert(b.size(), b[0]);
    CHECK(b.back().value == 3);
}

TEST_CASE("Array: insert, erase, erase_unordered")
{
    CountScope counts;
    auto check = [](const auto& array, std::initializer_list<int> expected) {
        REQUIRE(array.size() == expected.size());
        usize i = 0;
        for (int v : expected) {
            CHECK(value_of(array[i]) == v);
            ++i;
        }
    };

    Array<int> numbers = {1, 2, 3, 4, 5};
    numbers.insert(0, 0);
    numbers.insert(3, 99);
    numbers.insert(numbers.size(), 6);
    check(numbers, {0, 1, 2, 99, 3, 4, 5, 6});
    numbers.erase(3);
    numbers.erase(0, 2);
    check(numbers, {2, 3, 4, 5, 6});
    numbers.erase_unordered(0);
    check(numbers, {6, 3, 4, 5});
    numbers.erase_unordered(3);
    check(numbers, {6, 3, 4});
    numbers.erase(0, numbers.size());
    CHECK(numbers.empty());

    Array<Tracked> tracked = {1, 2, 3, 4};
    tracked.shrink_to_fit();
    tracked.insert(1, Tracked(10));  // at capacity: one pass into a new block
    check(tracked, {1, 10, 2, 3, 4});
    tracked.insert(0, Tracked(20));  // room left: shifts up
    check(tracked, {20, 1, 10, 2, 3, 4});
    tracked.erase(1, 2);
    check(tracked, {20, 2, 3, 4});
    tracked.erase_unordered(1);
    check(tracked, {20, 4, 3});
    CHECK(g_counts.live == 3);

    Array<Relocated> relocated = {1, 2, 3, 4};
    relocated.insert(2, Relocated(9));
    relocated.erase(0);
    check(relocated, {2, 9, 3, 4});
}

TEST_CASE("Array: resize, resize_for_overwrite, clear, reserve, shrink_to_fit")
{
    CountScope counts;
    HeapScope heap;

    Array<int, CountingHeap> numbers;
    numbers.resize(5);
    CHECK(numbers.size() == 5);
    CHECK(numbers[4] == 0);  // value-initialized
    numbers.resize(8, 3);
    CHECK(numbers[7] == 3);
    numbers.resize(2);
    CHECK(numbers.size() == 2);
    numbers.resize_for_overwrite(20);
    CHECK(numbers.size() == 20);

    numbers.reserve(100);
    CHECK(numbers.capacity() >= 100);
    numbers.clear();
    CHECK(numbers.empty());
    CHECK(numbers.capacity() >= 100);  // clear keeps the block

    fill(numbers, 3);
    numbers.shrink_to_fit();
    CHECK(numbers.capacity() == 3);
    CHECK(holds_sequence(numbers, 3));
    numbers.clear();
    numbers.shrink_to_fit();
    CHECK(numbers.capacity() == 0);
    CHECK(numbers.data() == nullptr);
    CHECK(heap.table.empty());

    Array<int> exact;
    exact.reserve(100);
    CHECK(exact.capacity() == 100);  // reserve asks for exactly that much

    Array<Tracked> tracked;
    tracked.resize(10);
    CHECK(g_counts.live == 10);
    tracked.resize(4);
    CHECK(g_counts.live == 4);
    tracked.clear();
    CHECK(g_counts.live == 0);
}

TEST_CASE("Array: copies are explicit: clone, from a span, from a list, assign")
{
    CountScope counts;
    Array<Tracked> a = {1, 2, 3};
    Array<Tracked> b = a.clone();
    b[0].value = 100;
    CHECK(a[0].value == 1);
    CHECK(b.size() == 3);

    const int raw[] = {4, 5};
    Array<int> from_span{ge::Span<const int>(raw)};
    CHECK(from_span.size() == 2);
    CHECK(from_span[1] == 5);

    Array<Tracked> c;
    c.assign(a);
    CHECK(c.size() == 3);
    CHECK(c[2].value == 3);
    c.assign({});
    CHECK(c.empty());

    ge::SmallVector<int, 4> small = {1, 2};
    ge::SmallVector<int, 4> small_copy = small.clone();
    CHECK(inside(small_copy.data(), &small_copy, sizeof(small_copy)));  // its own inline buffer
    CHECK(small_copy[1] == 2);
}

TEST_CASE("Array: moving steals a heap block and moves an inline one")
{
    CountScope counts;
    HeapScope heap;

    Array<Tracked, CountingHeap> a = {1, 2, 3};
    const Tracked* block = a.data();
    Array<Tracked, CountingHeap> b(ge::move(a));
    CHECK(b.data() == block);
    CHECK(a.empty());
    CHECK(a.data() == nullptr);
    CHECK(a.capacity() == 0);

    Array<Tracked, CountingHeap> c = {7};
    c = ge::move(b);  // frees c's block, takes b's
    CHECK(c.data() == block);
    CHECK(heap.table.size() == 1);

    Array<Tracked, CountingHeap>* self = &c;
    c = ge::move(*self);
    CHECK(c.size() == 3);

    using Small = ge::SmallVector<Tracked, 4, CountingHeap>;
    Small inline_source = {1, 2, 3};
    Small inline_target(ge::move(inline_source));
    CHECK(inside(inline_target.data(), &inline_target, sizeof(inline_target)));
    CHECK(inline_source.empty());
    CHECK(value_of(inline_target[2]) == 3);
    CHECK(g_counts.live == 3 + 3);

    Small spilled;
    fill(spilled, 6);
    const Tracked* heap_block = spilled.data();
    Small spilled_target(ge::move(spilled));
    CHECK(spilled_target.data() == heap_block);  // a heap block is stolen

    inline_target.swap(spilled_target);
    CHECK(inline_target.data() == heap_block);
    CHECK(inside(spilled_target.data(), &spilled_target, sizeof(spilled_target)));
    CHECK(holds_sequence(inline_target, 6));
    CHECK(spilled_target.size() == 3);

    ge::FixedArray<int, 4> fixed = {1, 2};
    ge::FixedArray<int, 4> fixed_target;
    fixed_target = ge::move(fixed);
    CHECK(fixed.empty());
    CHECK(fixed_target.size() == 2);
    CHECK(inside(fixed_target.data(), &fixed_target, sizeof(fixed_target)));
}

TEST_CASE("SmallVector: inline up to N, then the heap; shrink_to_fit moves back inline")
{
    HeapScope heap;
    ge::SmallVector<int, 8, CountingHeap> small;
    small.push_back(0);
    CHECK(small.capacity() == 8);  // the whole inline buffer at once
    for (int i = 1; i < 8; ++i) {
        small.push_back(i);
    }
    CHECK(inside(small.data(), &small, sizeof(small)));
    CHECK(heap.table.empty());

    small.push_back(8);  // the 9th spills
    CHECK(heap.table.size() == 1);
    CHECK(small.capacity() == 16);
    CHECK(!inside(small.data(), &small, sizeof(small)));

    small.resize(5);
    small.shrink_to_fit();  // 5 fit inline again
    CHECK(inside(small.data(), &small, sizeof(small)));
    CHECK(small.capacity() == 8);
    CHECK(heap.table.empty());
    CHECK(small[4] == 4);
}

TEST_CASE("FixedArray: holds N elements inside the object")
{
    ge::FixedArray<int, 10> ten;
    fill(ten, 10);
    CHECK(holds_sequence(ten, 10));
    CHECK(ten.capacity() == 10);
    CHECK(inside(ten.data(), &ten, sizeof(ten)));
}

TEST_CASE("Array: every byte comes back, through a policy and through AllocatorRef")
{
    CountScope counts;
    {
        HeapScope heap;
        Array<Tracked, CountingHeap> a;
        fill(a, 1000);
        a.erase(10, 500);
        a.shrink_to_fit();
        a.insert(3, Tracked(1));
        Array<Tracked, CountingHeap> b = a.clone();
        b.append(a);
        b.resize(2000);
        a = ge::move(b);
        CHECK(heap.table.size() == 1);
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
        Array<int, ge::AllocatorRef> by_reference{ge::AllocatorRef(counting)};
        fill(by_reference, 100);
        CHECK(counting.live_bytes >= 100 * sizeof(int));
        Array<int, ge::AllocatorRef> moved(ge::move(by_reference));
        CHECK(&moved.allocator().allocator() == &counting);
    }
    CHECK(counting.live_bytes == 0);
}

TEST_CASE("Array: over-aligned elements")
{
    struct alignas(64) Wide {
        float lanes[16];
    };
    Array<Wide> wide;
    for (int i = 0; i < 20; ++i) {
        wide.push_back(Wide{{static_cast<float>(i)}});
    }
    CHECK(reinterpret_cast<std::uintptr_t>(wide.data()) % 64 == 0);
    CHECK(wide[19].lanes[0] == 19.0f);

    ge::SmallVector<Wide, 2> small;
    small.push_back({});
    CHECK(reinterpret_cast<std::uintptr_t>(small.data()) % 64 == 0);
}

#if GE_ENABLE_ASSERTS
TEST_CASE("Array: indices and preconditions are checked; overflowing is fatal")
{
    Array<int> a = {1, 2, 3};
    GE_EXPECT_DEATH(static_cast<void>(a[3]), "Array index 3 out of range (size 3)");
    GE_EXPECT_DEATH(a.insert(4, 0), "Array::insert at 4 (size 3)");
    GE_EXPECT_DEATH(a.erase(2, 2), "Array::erase(2, 2) (size 3)");
    GE_EXPECT_DEATH(Array<int>().pop_back(), "Array::pop_back() on an empty array");
    GE_EXPECT_DEATH(a.assign(a), "Array::assign from its own elements");
    GE_EXPECT_DEATH(a.reserve(~usize{0}), "Array: more elements than the address space can hold");

    ge::FixedArray<int, 10> ten;
    fill(ten, 10);
    GE_EXPECT_DEATH(ten.push_back(10), "FixedAlloc: cannot allocate");
}
#endif
