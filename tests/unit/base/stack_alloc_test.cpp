// F2.5: the stack allocator (StackArena, StackScope, StackAlloc; ge/base/StackAlloc.h).
// Bump allocation, pops back to a marker, nested scopes, freeing and growing only the
// newest block (and never one from before the innermost scope), one contiguous range
// committed as it is needed and kept across pops (F2.7), large pages, memory counted
// against the arena's tag, ASan poisoning after a pop, and the scope-order checks. The
// memory comes from test_pages.h. Also scratch memory outside jobs (F6.9): scratch_arena()
// and ScratchAlloc on a thread of the engine; in jobs: tests/unit/jobs/scratch_test.cpp.
//
// The tags' byte counts are process-wide totals, so each case uses a tag the other
// tests in this binary do not allocate under while it runs (strings), on this thread,
// and checks differences.

#include <doctest/doctest.h>

#include <cstring>
#include <thread>

#include "ge/base/Array.h"
#include "ge/base/Bits.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/StackAlloc.h"
#include "ge/base/ThreadHooks.h"
#include "ge/test/DeathTest.h"
#include "test_pages.h"

#if GE_ASAN
#    include <sanitizer/asan_interface.h>
#endif

using ge::StackAlloc;
using ge::StackArena;
using ge::StackScope;
using ge::usize;
using ge::test::TestPages;

namespace {

constexpr ge::MemoryTag kTag = ge::MemoryTag::strings;

ge::i64 tag_bytes()
{
    return ge::memory_tag_stats(kTag).bytes;
}

}  // namespace

TEST_CASE("stack blocks are aligned, separate and writable, and take no memory before the first")
{
    const TestPages pages;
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
    const TestPages pages;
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
    const TestPages pages;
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
    const TestPages pages;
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
    const TestPages pages;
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

TEST_CASE("the memory is one range: blocks follow each other, and pops and pushes make no system call")
{
    TestPages pages;
    StackArena arena(kTag);
    auto* first = static_cast<char*>(arena.allocate(1000, 8));
    char* last = first;
    {
        const StackScope scope(arena);
        for (int i = 1; i <= 4000; ++i) {  // 4 MB
            last = static_cast<char*>(arena.allocate(1000, 8));
            std::memset(last, i & 0xFF, 1000);
        }
        CHECK(last == first + usize{4000} * 1000);
    }
    CHECK(pages.calls().reserve == 1);
    CHECK(pages.calls().commit < 12);  // each step doubles the memory, then adds 2 MB
    const int calls = pages.calls().total();
    const ge::i64 bytes = tag_bytes();
    for (int round = 0; round < 5; ++round) {
        const StackScope scope(arena);
        for (int i = 1; i <= 4000; ++i) {
            last = static_cast<char*>(arena.allocate(1000, 8));
        }
    }
    CHECK(last == first + usize{4000} * 1000);
    CHECK(pages.calls().total() == calls);
    CHECK(tag_bytes() == bytes);
}

TEST_CASE("a block whose alignment pushes it past the committed memory gets its memory")
{
    const TestPages pages;
    StackArena arena(kTag);
    static_cast<void>(arena.allocate(64 * usize{1024} - 50, 1));  // 50 bytes short of the first step
    auto* block = static_cast<char*>(arena.allocate(50, 4096));
    std::memset(block, 1, 50);
    CHECK(ge::is_aligned(block, 4096));
    block = static_cast<char*>(arena.allocate(50, usize{1} << 20));  // more than the range itself is aligned to
    std::memset(block, 1, 50);
    CHECK(ge::is_aligned(block, usize{1} << 20));
}

TEST_CASE("the newest block grows in place far past the committed memory")
{
    TestPages pages;
    StackArena arena(kTag);
    auto* block = static_cast<char*>(arena.allocate(16, 16));
    block[0] = 7;
    constexpr usize kBig = 10 * usize{1024} * 1024;
    REQUIRE(arena.try_grow_in_place(block, 16, kBig));
    CHECK(block[0] == 7);
    block[kBig - 1] = 9;  // committed: a fault otherwise
    CHECK(arena.allocate(1, 1) == block + kBig);

    // No memory: the block stays as it is.
    pages.calls().commit_limit = 0;
    void* newest = arena.allocate(16, 16);
    CHECK_FALSE(arena.try_grow_in_place(newest, 16, 2 * kBig));
    CHECK(arena.allocate(1, 1) == static_cast<char*>(newest) + 16);
}

TEST_CASE("a marker from before the arena's first block pops back to its start")
{
    const TestPages pages;
    StackArena arena(kTag);
    void* first = nullptr;
    {
        const StackScope scope(arena);
        first = arena.allocate(100, 16);
        static_cast<void>(arena.allocate(usize{1} << 20, 16));
    }
    CHECK(arena.allocate(100, 16) == first);
}

TEST_CASE("reset frees every block and keeps at most kKeepBytes; destroying the arena gives the rest back")
{
    TestPages pages;
    const ge::i64 before = tag_bytes();
    {
        StackArena arena(kTag);
        void* first = arena.allocate(100, 16);
        arena.reset();
        CHECK(pages.calls().decommit == 0);  // little memory: kept
        CHECK(arena.allocate(100, 16) == first);

        constexpr usize kBig = 8 * StackArena::kKeepBytes;
        std::memset(arena.allocate(kBig, 16), 1, kBig);
        CHECK(tag_bytes() - before > static_cast<ge::i64>(kBig));
        arena.reset();
        CHECK(pages.calls().decommit == 1);
        CHECK(tag_bytes() - before == static_cast<ge::i64>(StackArena::kKeepBytes));
        CHECK(arena.allocate(100, 16) == first);
        std::memset(arena.allocate(kBig, 16), 2, kBig);  // and it is committed again
    }
    CHECK(tag_bytes() == before);
    CHECK(pages.calls().release == 1);
}

TEST_CASE("release gives all memory back, and the arena starts again with the next block")
{
    TestPages pages;
    const ge::i64 before = tag_bytes();
    StackArena arena(kTag);
    arena.release();  // nothing to give back
    for (int round = 1; round <= 2; ++round) {
        CHECK(arena.used_bytes() == 0);
        std::memset(arena.allocate(100'000, 16), 1, 100'000);
        CHECK(arena.used_bytes() == 100'000);
        arena.release();
        CHECK(arena.used_bytes() == 0);
        CHECK(pages.calls().release == round);
        CHECK(tag_bytes() == before);
    }
}

TEST_CASE("every engine thread has a scratch arena, and gives its memory back when it ends")
{
    TestPages pages;
    const auto run = [](auto&& body) {
        std::thread thread([&body] {
            ge::on_thread_start("scratch");
            body();
            ge::on_thread_exit();
        });
        thread.join();
    };
    run([] { static_cast<void>(ge::scratch_arena()); });
    CHECK(pages.calls().total() == 0);          // no memory before the first block
    for (int round = 1; round <= 2; ++round) {  // the second may get the first one's thread_local
        run([] {
            StackArena& arena = ge::scratch_arena();
            CHECK(arena.used_bytes() == 0);
            {
                const StackScope scope(arena);
                ge::Array<int, ge::ScratchAlloc> first;
                ge::Array<int, ge::ScratchAlloc> second;
                for (int i = 0; i < 1000; ++i) {
                    first.push_back(i);
                    second.push_back(-i);
                }
                CHECK(first.allocator().arena().depth() == 1);
                CHECK(first[999] == 999);
                CHECK(second[999] == -999);
                CHECK(arena.used_bytes() >= 2000 * sizeof(int));
            }
            CHECK(arena.used_bytes() == 0);
        });
        CHECK(pages.calls().reserve == round);
        CHECK(pages.calls().release == round);
    }
}

TEST_CASE("an arena holds what it was made for, to the last byte, and no more")
{
    constexpr usize kReserve = 256 * usize{1024};
    TestPages pages;
    {
        StackArena arena(kTag, kReserve);
        std::memset(arena.allocate(kReserve, 16), 1, kReserve);
    }
    {
        // Only just enough memory left: the extra the arena would like is refused.
        StackArena arena(kTag, kReserve);
        static_cast<void>(arena.allocate(128 * usize{1024}, 16));  // the next step would be as much again
        pages.calls().commit_limit = 64 * usize{1024};
        std::memset(arena.allocate(64 * usize{1024}, 16), 1, 64 * usize{1024});
        pages.calls().commit_limit = ~usize{0};
    }
    GE_EXPECT_DEATH(
        {
            StackArena arena(kTag, kReserve);
            static_cast<void>(arena.allocate(kReserve, 16));
            static_cast<void>(arena.allocate(1, 1));
        },
        "StackArena, past the end of its range: cannot allocate 1 bytes");
    GE_EXPECT_DEATH(
        {
            StackArena arena(kTag);
            static_cast<void>(arena.allocate(~usize{0} - 100, 16));
        },
        "StackArena, past the end of its range: cannot allocate");
    GE_EXPECT_DEATH(
        {
            StackArena arena(kTag);
            pages.calls().commit_limit = 0;
            static_cast<void>(arena.allocate(100, 16));
        },
        "StackArena: cannot allocate 100 bytes");
}

TEST_CASE("large pages: all the memory at once, and ordinary pages where there are none")
{
    constexpr usize kLarge = 2 * usize{1024} * 1024;
    const ge::i64 before = tag_bytes();
    {
        TestPages pages(kLarge);
        StackArena arena(kTag, kLarge + 1, ge::ArenaPages::large);
        CHECK_FALSE(arena.large_pages());  // nothing yet
        std::memset(arena.allocate(2 * kLarge, 16), 1, 2 * kLarge);
        CHECK(arena.large_pages());
        CHECK(tag_bytes() - before == static_cast<ge::i64>(2 * kLarge));
        arena.reset();  // large pages cannot be given back in part
        CHECK(pages.calls().large == 1);
        CHECK(pages.calls().total() == 1);
        std::memset(arena.allocate(2 * kLarge, 16), 1, 2 * kLarge);
    }
    {
        TestPages pages(0);
        StackArena arena(kTag, kLarge, ge::ArenaPages::large);
        std::memset(arena.allocate(kLarge, 16), 1, kLarge);
        CHECK_FALSE(arena.large_pages());
        CHECK(pages.calls().large == 0);
    }
    CHECK(tag_bytes() == before);
}

TEST_CASE("an Array on StackAlloc grows in place while it is the newest block, and is freed by the pop")
{
    const TestPages pages;
    StackArena arena(kTag);
    void* first_inside = nullptr;
    {
        const StackScope scope(arena);
        ge::Array<int, StackAlloc> values{StackAlloc(arena)};
        values.push_back(0);
        first_inside = values.data();
        const int* const data = values.data();
        for (int i = 1; i < 100'000; ++i) {
            values.push_back(i);
        }
        CHECK(values.data() == data);  // every growth was in place
        bool right = true;
        for (int i = 0; i < 100'000 && right; ++i) {
            right = values[static_cast<usize>(i)] == i;
        }
        CHECK(right);
    }
    CHECK(arena.allocate(16, 16) == first_inside);
}

#if GE_ASAN
TEST_CASE("ASan: memory freed by a pop is poisoned, a new block is not")
{
    const TestPages pages;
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
    const TestPages pages;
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

namespace {

void stack_test_use_of_another_threads()
{
    ge::on_thread_start("main");
    ge::Array<int, ge::ScratchAlloc> values;
    std::thread other([&values] {
        ge::on_thread_start("other");
        values.push_back(1);
    });
    other.join();
}

}  // namespace

TEST_CASE("misuse of scratch memory is asserted")
{
    const TestPages pages;
    GE_EXPECT_DEATH(static_cast<void>(ge::scratch_arena()), "scratch memory on a thread without any");
    GE_EXPECT_DEATH(
        {
            ge::on_thread_start("main");
            static_cast<void>(ge::scratch_arena().allocate(100, 16));
            ge::on_thread_exit();
        },
        "a thread ends with 100 bytes of scratch memory in use");
    GE_EXPECT_DEATH(stack_test_use_of_another_threads(), "grown or freed by another job or thread than the one that");
}
#endif
