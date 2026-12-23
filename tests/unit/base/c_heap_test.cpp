// The C-style heap (ge/base/Allocator.h): heap_malloc, heap_calloc, heap_realloc and
// heap_free, for C libraries that free without a size (SDL, F5.1). Each block is
// counted against its tag by its usable size, so the free takes back exactly what the
// allocation counted.
//
// Other tests in this program allocate too, so every check compares totals before
// and after, for a tag base itself does not use (platform).

#include <doctest/doctest.h>

#include <cstring>
#include <thread>

#include "ge/base/Allocator.h"
#include "ge/base/Bits.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/ThreadHooks.h"
#include "ge/test/DeathTest.h"

using ge::i64;
using ge::MemoryTag;
using ge::MemoryTagStats;
using ge::usize;

namespace {

constexpr MemoryTag kTag = MemoryTag::platform;

MemoryTagStats stats()
{
    return ge::memory_tag_stats(kTag);
}

bool same(const MemoryTagStats& a, const MemoryTagStats& b)
{
    return a.bytes == b.bytes && a.blocks == b.blocks;
}

bool all_bytes(const void* ptr, usize size, unsigned char value)
{
    const auto* bytes = static_cast<const unsigned char*>(ptr);
    for (usize i = 0; i < size; ++i) {
        if (bytes[i] != value) {
            return false;
        }
    }
    return true;
}

}  // namespace

TEST_CASE("heap_malloc counts a block by its usable size, and heap_free takes the same back")
{
    const MemoryTagStats before = stats();
    void* block = ge::heap_malloc(100, kTag);
    REQUIRE(block != nullptr);
    CHECK(ge::is_aligned(block, alignof(std::max_align_t)));
    std::memset(block, 0xAB, 100);  // the whole size asked for is writable

    const MemoryTagStats now = stats();
    CHECK(now.bytes - before.bytes >= 100);  // usable size: the size class, at least what was asked for
    CHECK(now.bytes - before.bytes < 200);
    CHECK(now.blocks - before.blocks == 1);

    ge::heap_free(block, kTag);
    CHECK(same(stats(), before));
}

TEST_CASE("heap_malloc(0) and heap_calloc of nothing return a block of their own")
{
    const MemoryTagStats before = stats();
    void* a = ge::heap_malloc(0, kTag);
    void* b = ge::heap_calloc(0, 16, kTag);
    void* c = ge::heap_calloc(16, 0, kTag);
    CHECK(a != nullptr);
    CHECK(b != nullptr);
    CHECK(c != nullptr);
    CHECK(a != b);
    CHECK(b != c);
    CHECK(stats().blocks - before.blocks == 3);
    ge::heap_free(a, kTag);
    ge::heap_free(b, kTag);
    ge::heap_free(c, kTag);
    CHECK(same(stats(), before));
}

TEST_CASE("heap_calloc zeroes the block, and returns null when count * size overflows")
{
    const MemoryTagStats before = stats();

    // A block that held something else first, so zeroes are calloc's work.
    void* dirty = ge::heap_malloc(4096, kTag);
    std::memset(dirty, 0xFF, 4096);
    ge::heap_free(dirty, kTag);

    void* block = ge::heap_calloc(512, 8, kTag);
    REQUIRE(block != nullptr);
    CHECK(all_bytes(block, 4096, 0));
    CHECK(stats().blocks - before.blocks == 1);
    ge::heap_free(block, kTag);

    const usize half = usize{1} << (sizeof(usize) * 4);
    CHECK(ge::heap_calloc(half, half, kTag) == nullptr);  // 2^64: overflows
    CHECK(same(stats(), before));                         // and counts nothing
}

TEST_CASE("heap_realloc keeps the contents and counts only the block it returns")
{
    const MemoryTagStats before = stats();

    void* block = ge::heap_realloc(nullptr, 64, kTag);  // null: a new block, as heap_malloc
    REQUIRE(block != nullptr);
    std::memset(block, 0x5A, 64);
    CHECK(stats().blocks - before.blocks == 1);

    block = ge::heap_realloc(block, 100000, kTag);  // grows, most likely to a new address
    REQUIRE(block != nullptr);
    CHECK(all_bytes(block, 64, 0x5A));
    MemoryTagStats now = stats();
    CHECK(now.blocks - before.blocks == 1);
    CHECK(now.bytes - before.bytes >= 100000);

    block = ge::heap_realloc(block, 32, kTag);  // shrinks
    REQUIRE(block != nullptr);
    CHECK(all_bytes(block, 32, 0x5A));
    now = stats();
    CHECK(now.blocks - before.blocks == 1);
    CHECK(now.bytes - before.bytes < 100000);

    block = ge::heap_realloc(block, 0, kTag);  // size 0 is taken as 1: still a block, never a free
    CHECK(block != nullptr);
    CHECK(stats().blocks - before.blocks == 1);

    ge::heap_free(block, kTag);
    CHECK(same(stats(), before));
}

TEST_CASE("heap_free(nullptr) does nothing")
{
    const MemoryTagStats before = stats();
    ge::heap_free(nullptr, kTag);
    CHECK(same(stats(), before));
}

TEST_CASE("a block from a thread the engine did not create, freed on an engine thread, leaves the totals right")
{
    // SDL allocates on threads of its own, which have no engine context.
    const MemoryTagStats before = stats();
    void* block = nullptr;
    std::thread foreign([&] { block = ge::heap_malloc(300, kTag); });
    foreign.join();
    CHECK(stats().blocks - before.blocks == 1);

    std::thread engine([&] {
        ge::on_thread_start("frees");
        block = ge::heap_realloc(block, 600, kTag);
        ge::heap_free(block, kTag);
        ge::on_thread_exit();
    });
    engine.join();
    CHECK(same(stats(), before));
}

#if !defined(GE_TEST_SANITIZED)  // ASan and TSan stop on an impossible size themselves
TEST_CASE("out of memory in the C-style heap stops the program, as everywhere in the engine")
{
    const usize impossible = usize{1} << 62;
    GE_EXPECT_DEATH(static_cast<void>(ge::heap_malloc(impossible, kTag)), "heap_malloc: cannot allocate");
    GE_EXPECT_DEATH(static_cast<void>(ge::heap_calloc(1, impossible, kTag)), "heap_calloc: cannot allocate");
    void* block = ge::heap_malloc(16, kTag);
    GE_EXPECT_DEATH(static_cast<void>(ge::heap_realloc(block, impossible, kTag)), "heap_realloc: cannot allocate");
    ge::heap_free(block, kTag);
}
#endif
