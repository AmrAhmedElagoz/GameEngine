// F2.5: the stack allocator (StackArena, StackScope, StackAlloc; ge/base/StackAlloc.h).
// Bump allocation, pops back to a marker, nested scopes, freeing and growing only the
// newest block (and never one from before the innermost scope), chunks kept across
// pops, oversized chunks freed, memory counted against the arena's tag, ASan poisoning
// after a pop, and the scope-order checks.
//
// The tags' byte counts are process-wide totals, so each case uses a tag the other
// tests in this binary do not allocate under while it runs (strings), on this thread,
// and checks differences.

#include <doctest/doctest.h>

#include <cstring>

#include "ge/base/Array.h"
#include "ge/base/Bits.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/StackAlloc.h"
#include "ge/base/ThreadHooks.h"
#include "ge/test/DeathTest.h"

#if GE_ASAN
#    include <sanitizer/asan_interface.h>
#endif

using ge::StackAlloc;
using ge::StackArena;
using ge::StackScope;
using ge::usize;

namespace {

constexpr ge::MemoryTag kTag = ge::MemoryTag::strings;

ge::i64 tag_bytes()
{
    return ge::memory_tag_stats(kTag).bytes;
}

}  // namespace

TEST_CASE("stack blocks are aligned, separate and writable, and take no memory before the first")
{
    const ge::i64 before = tag_bytes();
    StackArena arena(kTag);
    CHECK(tag_bytes() == before);
    constexpr usize kAligns[] = {1, 8, 16, 64, 4096};
    char* previous_end = nullptr;
    for (const usize align : kAligns) {
        auto* block = static_cast<char*>(arena.allocate(100, align));
        REQUIRE(block != nullptr);
        CHECK(ge::is_aligned(block, align));
        if (previous_end != nullptr) {
            CHECK(block >= previous_end);
        }
        std::memset(block, 0x5A, 100);
        previous_end = block + 100;
    }
    CHECK(tag_bytes() > before);
}

TEST_CASE("a pop frees everything allocated after its push; the next block reuses the memory")
{
    StackArena arena(kTag);
    void* outer = arena.allocate(64, 16);
    void* first_inside = nullptr;
    {
        const StackScope scope(arena);
        CHECK(arena.depth() == 1);
        first_inside = arena.allocate(256, 16);
        static_cast<void>(arena.allocate(1000, 8));
    }
    CHECK(arena.depth() == 0);
    CHECK(arena.allocate(256, 16) == first_inside);  // the scope's memory, again
    CHECK(outer != first_inside);
}

TEST_CASE("nested scopes: an inner pop keeps the outer scope's blocks")
{
    StackArena arena(kTag);
    const ge::StackMarker outer = arena.push();
    auto* kept = static_cast<int*>(arena.allocate(sizeof(int) * 4, alignof(int)));
    kept[0] = 11;
    kept[3] = 44;
    void* inner_block = nullptr;
    {
        const StackScope inner(arena);
        CHECK(arena.depth() == 2);
        inner_block = arena.allocate(128, 16);
        std::memset(inner_block, 0, 128);
    }
    CHECK(kept[0] == 11);
    CHECK(kept[3] == 44);
    CHECK(arena.allocate(128, 16) == inner_block);
    arena.pop(outer);
    CHECK(arena.depth() == 0);
    CHECK(arena.allocate(sizeof(int) * 4, alignof(int)) == kept);
}

TEST_CASE("deallocate frees only the newest block")
{
    StackArena arena(kTag);
    void* a = arena.allocate(64, 16);
    void* b = arena.allocate(64, 16);
    arena.deallocate(a, 64);             // not the newest: stays until a pop
    CHECK(arena.allocate(64, 16) != a);  // a third block, after b
    void* c = arena.allocate(32, 16);
    arena.deallocate(c, 32);  // the newest: freed
    CHECK(arena.allocate(32, 16) == c);
    CHECK(b != c);
}

TEST_CASE("only the newest block grows in place, and not one from before the innermost scope")
{
    StackArena arena(kTag);
    void* older = arena.allocate(64, 16);
    void* newest = arena.allocate(64, 16);
    CHECK_FALSE(arena.try_grow_in_place(older, 64, 128));
    CHECK(arena.try_grow_in_place(newest, 64, 512));
    CHECK(arena.try_grow_in_place(newest, 512, 32));  // shrinking is growing too
    CHECK(arena.allocate(16, 16) == static_cast<char*>(newest) + 32);

    void* outer = arena.allocate(64, 16);
    {
        const StackScope scope(arena);
        // outer was the newest block, but the pop would cut into it if it grew here.
        CHECK_FALSE(arena.try_grow_in_place(outer, 64, 128));
        arena.deallocate(outer, 64);  // not freed either
        void* inside = arena.allocate(64, 16);
        CHECK(inside != outer);
        CHECK(arena.try_grow_in_place(inside, 64, 128));
    }
    CHECK(arena.try_grow_in_place(outer, 64, 128));  // the pop gave it back its place
}

TEST_CASE("a scope that spans chunks pops back across them; standard chunks are kept")
{
    StackArena arena(kTag, 4096);
    const ge::i64 start = tag_bytes();
    void* first = nullptr;
    {
        const StackScope scope(arena);
        first = arena.allocate(1000, 16);
        for (int i = 0; i < 40; ++i) {  // about ten chunks
            std::memset(arena.allocate(1000, 16), i, 1000);
        }
    }
    const ge::i64 after_first = tag_bytes();
    CHECK(after_first > start + 4096);
    for (int round = 0; round < 5; ++round) {
        const StackScope scope(arena);
        CHECK(arena.allocate(1000, 16) == first);
        for (int i = 0; i < 40; ++i) {
            static_cast<void>(arena.allocate(1000, 16));
        }
    }
    CHECK(tag_bytes() == after_first);  // the same chunks every round: no heap traffic
}

TEST_CASE("a request bigger than a chunk gets a chunk of its own, freed when popped")
{
    StackArena arena(kTag, 4096);
    static_cast<void>(arena.allocate(16, 16));
    const ge::i64 before = tag_bytes();
    {
        const StackScope scope(arena);
        constexpr usize kBig = 100 * usize{1024};
        auto* big = static_cast<char*>(arena.allocate(kBig, 64));
        std::memset(big, 1, kBig);
        CHECK(tag_bytes() - before >= static_cast<ge::i64>(kBig));
    }
    CHECK(tag_bytes() == before);
}

TEST_CASE("reset frees every block; destroying the arena gives its memory back")
{
    const ge::i64 before = tag_bytes();
    {
        StackArena arena(kTag, 4096);
        void* first = arena.allocate(100, 16);
        for (int i = 0; i < 20; ++i) {
            static_cast<void>(arena.allocate(1000, 16));
        }
        arena.reset();
        CHECK(arena.allocate(100, 16) == first);
        CHECK(tag_bytes() > before);
    }
    CHECK(tag_bytes() == before);
}

TEST_CASE("an Array on StackAlloc grows in place while it is the newest block, and is freed by the pop")
{
    StackArena arena(kTag);
    void* first_inside = nullptr;
    {
        const StackScope scope(arena);
        ge::Array<int, StackAlloc> values{StackAlloc(arena)};
        values.push_back(0);
        first_inside = values.data();
        const int* const data = values.data();
        for (int i = 1; i < 4000; ++i) {  // up to 16 KB: inside the first 64 KB chunk
            values.push_back(i);
        }
        CHECK(values.data() == data);  // every growth was in place
        bool right = true;
        for (int i = 0; i < 4000 && right; ++i) {
            right = values[static_cast<usize>(i)] == i;
        }
        CHECK(right);
    }
    CHECK(arena.allocate(16, 16) == first_inside);
}

#if GE_ASAN
TEST_CASE("ASan: memory freed by a pop is poisoned, a new block is not")
{
    StackArena arena(kTag);
    void* block = nullptr;
    {
        const StackScope scope(arena);
        block = arena.allocate(256, 16);
        CHECK_FALSE(__asan_address_is_poisoned(block));
        CHECK(__asan_address_is_poisoned(static_cast<char*>(block) + 512));  // not handed out yet
    }
    CHECK(__asan_address_is_poisoned(block));
    CHECK(__asan_address_is_poisoned(static_cast<char*>(block) + 255));
    void* again = arena.allocate(16, 16);
    CHECK(again == block);
    CHECK_FALSE(__asan_address_is_poisoned(again));
    CHECK(__asan_address_is_poisoned(static_cast<char*>(block) + 64));
}
#endif

#if GE_ENABLE_ASSERTS
TEST_CASE("scopes end in reverse order; a marker belongs to its arena")
{
    GE_EXPECT_DEATH(
        {
            StackArena arena(kTag);
            const ge::StackMarker outer = arena.push();
            const ge::StackMarker inner = arena.push();
            static_cast<void>(inner);
            arena.pop(outer);
        },
        "popping scope 1 while scope 2 is open");
    GE_EXPECT_DEATH(
        {
            StackArena one(kTag);
            StackArena two(kTag);
            static_cast<void>(two.push());
            const ge::StackMarker marker = one.push();
            two.pop(marker);
        },
        "the marker belongs to another arena");
    GE_EXPECT_DEATH(
        {
            StackArena arena(kTag);
            static_cast<void>(arena.push());
            arena.reset();
        },
        "StackArena::reset with 1 scope(s) still open");
}
#endif
