// F2.1 (D7): the allocator policy contract, with usage examples. ExampleArray
// below is the shape F3.1's Array is expected to take: written only against
// the contract, it works with every policy. Not the real Array (stream C).

#include <doctest/doctest.h>

#include <cstdint>
#include <type_traits>

#include "ge/base/Allocator.h"
#include "ge/base/Utility.h"
#include "ge/test/DeathTest.h"

using ge::usize;

namespace {

// --- How a container uses a policy ----------------------------------------------

template <class T, ge::Allocator Alloc = ge::HeapAlloc<>>
class ExampleArray {
public:
    ExampleArray() = default;
    explicit ExampleArray(Alloc alloc) : m_alloc(ge::move(alloc)) {}
    ExampleArray(const ExampleArray&) = delete;
    ExampleArray& operator=(const ExampleArray&) = delete;

    // Move: steal the block if the moved-to allocator can free it; otherwise
    // (an inline block) move the elements into storage of the new allocator.
    ExampleArray(ExampleArray&& other) noexcept : m_alloc(ge::move(other.m_alloc))
    {
        if (other.m_data == nullptr) {
            return;
        }
        if (other.m_alloc.can_transfer(other.m_data)) {
            m_data = other.m_data;
            m_size = other.m_size;
            m_capacity = other.m_capacity;
            other.m_data = nullptr;
            other.m_size = other.m_capacity = 0;
        } else {
            reserve(other.m_size);
            for (usize i = 0; i < other.m_size; ++i) {
                ::new (static_cast<void*>(m_data + i)) T(ge::move(other.m_data[i]));
            }
            m_size = other.m_size;
            other.clear_and_free();
        }
    }

    ~ExampleArray() { clear_and_free(); }

    void push_back(const T& value)
    {
        if (m_size == m_capacity) {
            reserve(m_capacity == 0 ? first_capacity() : m_capacity * 2);
        }
        ::new (static_cast<void*>(m_data + m_size)) T(value);
        ++m_size;
    }

    void reserve(usize capacity)
    {
        if (capacity <= m_capacity) {
            return;
        }
        // In place first: the heap (same size class), an inline block, or the
        // last block of a bump arena can grow without a copy.
        if (m_data != nullptr && m_alloc.try_grow_in_place(m_data, m_capacity * sizeof(T), capacity * sizeof(T))) {
            m_capacity = capacity;
            ++m_grown_in_place;
            return;
        }
        T* data = static_cast<T*>(m_alloc.allocate(capacity * sizeof(T), alignof(T)));
        for (usize i = 0; i < m_size; ++i) {
            ::new (static_cast<void*>(data + i)) T(ge::move(m_data[i]));
            m_data[i].~T();
        }
        if (m_data != nullptr) {
            m_alloc.deallocate(m_data, m_capacity * sizeof(T));  // the size goes back with the block
        }
        m_data = data;
        m_capacity = capacity;
    }

    [[nodiscard]] usize size() const { return m_size; }
    [[nodiscard]] const T* data() const { return m_data; }
    [[nodiscard]] const T& operator[](usize i) const { return m_data[i]; }
    [[nodiscard]] usize grown_in_place() const { return m_grown_in_place; }

private:
    // A policy with an inline buffer (kInlineBytes) gives the whole buffer at
    // once: the array never grows inside it, so doubling cannot overshoot a
    // FixedAlloc (8 -> 16 elements with room for 10 would be fatal).
    static constexpr usize first_capacity()
    {
        if constexpr (requires { Alloc::kInlineBytes; }) {
            if constexpr (Alloc::kInlineBytes / sizeof(T) > 0) {
                return Alloc::kInlineBytes / sizeof(T);
            }
        }
        return 4;
    }

    void clear_and_free()
    {
        for (usize i = 0; i < m_size; ++i) {
            m_data[i].~T();
        }
        if (m_data != nullptr) {
            m_alloc.deallocate(m_data, m_capacity * sizeof(T));
        }
        m_data = nullptr;
        m_size = m_capacity = 0;
    }

    T* m_data = nullptr;
    usize m_size = 0;
    usize m_capacity = 0;
    usize m_grown_in_place = 0;  // instrumentation for these tests only
    GE_NO_UNIQUE_ADDRESS Alloc m_alloc;
};

// D7's size rule, on the real layout (data, size, capacity + the policy): a
// stateless policy adds nothing, on every compiler, the MSVC ABI included.
template <class Alloc>
struct ArrayLayout {
    void* data;
    usize size;
    usize capacity;
    GE_NO_UNIQUE_ADDRESS Alloc alloc;
};
static_assert(sizeof(ArrayLayout<ge::HeapAlloc<>>) == 3 * sizeof(void*));
static_assert(sizeof(ArrayLayout<ge::HeapAlloc<ge::MemoryTag::containers>>) == 3 * sizeof(void*));
static_assert(sizeof(ArrayLayout<ge::FrameAlloc>) == 3 * sizeof(void*));
static_assert(sizeof(ArrayLayout<ge::AllocatorRef>) == 4 * sizeof(void*));

// kInlineBytes: on the inline policies only, optional in the concept; detected
// the way F3's containers detect it.
template <class A>
concept HasInlineBytes = requires { A::kInlineBytes; };
static_assert(ge::InlineAlloc<40>::kInlineBytes == 40 && ge::FixedAlloc<24, 8>::kInlineBytes == 24);
static_assert(HasInlineBytes<ge::InlineAlloc<40>> && HasInlineBytes<ge::FixedAlloc<24, 8>>);
static_assert(!HasInlineBytes<ge::HeapAlloc<>> && !HasInlineBytes<ge::FrameAlloc> && !HasInlineBytes<ge::AllocatorRef>);

// A counting IAllocator for AllocatorRef.
class CountingAllocator final : public ge::IAllocator {
public:
    void* allocate(usize size, usize align) noexcept override
    {
        ++allocations;
        return ge::default_allocator().allocate(size, align);
    }
    void deallocate(void* ptr, usize size) noexcept override
    {
        ++frees;
        ge::default_allocator().deallocate(ptr, size);
    }
    bool try_grow_in_place(void*, usize, usize) noexcept override { return false; }
    int allocations = 0;
    int frees = 0;
};

bool inside(const void* ptr, const void* object, usize object_size)
{
    const auto p = reinterpret_cast<std::uintptr_t>(ptr);
    const auto o = reinterpret_cast<std::uintptr_t>(object);
    return p >= o && p < o + object_size;
}

template <class Alloc>
void fill_and_check(ExampleArray<int, Alloc>& array, int count)
{
    for (int i = 0; i < count; ++i) {
        array.push_back(i * 3);
    }
    REQUIRE(array.size() == static_cast<usize>(count));
    for (int i = 0; i < count; ++i) {
        CHECK(array[static_cast<usize>(i)] == i * 3);
    }
}

}  // namespace

TEST_CASE("HeapAlloc: aligned blocks, sized free, growth in place within the block")
{
    ge::HeapAlloc<ge::MemoryTag::containers> heap;
    for (usize align : {usize{8}, usize{16}, usize{64}, usize{4096}}) {
        void* block = heap.allocate(100, align);
        CHECK(ge::is_aligned(block, align));
        heap.deallocate(block, 100);
    }
    // Growing in place may or may not succeed (mimalloc: within the block's
    // size class, never with its debug padding; the system allocator: never).
    // The contract: on success the block is usable at the new size, and the
    // size passed back on free is the grown one.
    auto* block = static_cast<unsigned char*>(heap.allocate(100, 8));
    usize size = 100;
    if (heap.try_grow_in_place(block, 100, 104)) {
        size = 104;
    }
    for (usize i = 0; i < size; ++i) {
        block[i] = static_cast<unsigned char>(i);
    }
    CHECK_FALSE(heap.try_grow_in_place(block, size, usize{1} << 20));
    heap.deallocate(block, size);
}

TEST_CASE("InlineAlloc: one block inline, then the heap; inline blocks are not transferable")
{
    ge::InlineAlloc<64, 16> alloc;
    void* first = alloc.allocate(48, 8);
    CHECK(inside(first, &alloc, sizeof(alloc)));
    CHECK_FALSE(alloc.can_transfer(first));
    CHECK(alloc.try_grow_in_place(first, 48, 64));
    CHECK_FALSE(alloc.try_grow_in_place(first, 64, 65));

    void* second = alloc.allocate(16, 8);  // inline block taken: heap
    CHECK_FALSE(inside(second, &alloc, sizeof(alloc)));
    CHECK(alloc.can_transfer(second));
    void* aligned = alloc.allocate(16, 64);  // stronger alignment than the block's: heap
    CHECK(ge::is_aligned(aligned, 64));
    alloc.deallocate(aligned, 16);
    alloc.deallocate(second, 16);

    alloc.deallocate(first, 64);
    CHECK(alloc.allocate(32, 8) == first);  // freed: inline again
    alloc.deallocate(first, 32);

    ge::InlineAlloc<64, 16> copy = alloc;  // a copy starts empty
    void* other = copy.allocate(8, 8);
    CHECK(inside(other, &copy, sizeof(copy)));
    copy.deallocate(other, 8);
}

TEST_CASE("try_grow_in_place only grows a block this allocator owns (D7 address rule)")
{
    ge::FixedAlloc<128> a;
    ge::FixedAlloc<128> b;
    void* from_a = a.allocate(32, 8);
    void* from_b = b.allocate(32, 8);
    CHECK(a.try_grow_in_place(from_a, 32, 128));
    CHECK_FALSE(a.try_grow_in_place(from_b, 32, 64));  // another arena's block
    CHECK_FALSE(b.try_grow_in_place(from_a, 32, 64));
    a.deallocate(from_a, 128);
    b.deallocate(from_b, 32);
}

TEST_CASE("one array implementation works with every implemented policy")
{
    ExampleArray<int> heap_array;
    fill_and_check(heap_array, 1000);

    ExampleArray<int, ge::InlineAlloc<16 * sizeof(int), alignof(int)>> small;
    fill_and_check(small, 16);  // fits inline: never touches the heap
    CHECK(inside(small.data(), &small, sizeof(small)));
    CHECK(small.grown_in_place() == 0);  // the whole buffer at the first push (kInlineBytes)

    ExampleArray<int, ge::InlineAlloc<16 * sizeof(int), alignof(int)>> spills;
    fill_and_check(spills, 20);  // past the inline block: falls back to the heap
    CHECK_FALSE(inside(spills.data(), &spills, sizeof(spills)));

    ExampleArray<int, ge::FixedAlloc<64 * sizeof(int), alignof(int)>> fixed;
    fill_and_check(fixed, 64);
    CHECK(inside(fixed.data(), &fixed, sizeof(fixed)));

    // Room for 10: doubling from 4 would reach 8, then ask for 16 at the 9th push
    // and stop the program; with kInlineBytes the first push takes all 10.
    ExampleArray<int, ge::FixedAlloc<10 * sizeof(int), alignof(int)>> ten;
    fill_and_check(ten, 10);
    CHECK(inside(ten.data(), &ten, sizeof(ten)));

    CountingAllocator counting;
    {
        ExampleArray<int, ge::AllocatorRef> by_reference{ge::AllocatorRef(counting)};
        fill_and_check(by_reference, 100);
        CHECK(counting.allocations > 0);
    }
    CHECK(counting.frees == counting.allocations);
}

TEST_CASE("moving an array steals a heap block and moves an inline one")
{
    ExampleArray<int, ge::InlineAlloc<8 * sizeof(int), alignof(int)>> inline_source;
    fill_and_check(inline_source, 6);
    const int* inline_data = inline_source.data();
    ExampleArray<int, ge::InlineAlloc<8 * sizeof(int), alignof(int)>> inline_moved(ge::move(inline_source));
    CHECK(inline_moved.data() != inline_data);  // O(n): elements moved, pointers invalidated (D7)
    CHECK(inside(inline_moved.data(), &inline_moved, sizeof(inline_moved)));
    CHECK(inline_moved[5] == 15);

    ExampleArray<int> heap_source;
    fill_and_check(heap_source, 50);
    const int* heap_data = heap_source.data();
    ExampleArray<int> heap_moved(ge::move(heap_source));
    CHECK(heap_moved.data() == heap_data);  // O(1): the block changed owner
    CHECK(heap_source.data() == nullptr);
}

TEST_CASE("AllocatorRef defaults to the engine heap")
{
    ge::AllocatorRef ref;
    CHECK(&ref.allocator() == &ge::default_allocator());
    void* block = ref.allocate(256, 32);
    CHECK(ge::is_aligned(block, 32));
    ref.deallocate(block, 256);
}

#if GE_ENABLE_ASSERTS
TEST_CASE("exceeding a FixedAlloc stops the program")
{
    ge::FixedAlloc<64> fixed;
    GE_EXPECT_DEATH(static_cast<void>(fixed.allocate(65, 8)), "FixedAlloc: cannot allocate 65 bytes");
}
#endif
