// F2.6: the pool allocators (Pool, SharedPool, PoolAlloc; ge/base/PoolAlloc.h,
// ge/base/SharedPool.h). Blocks that are aligned and separate, reuse of the last one
// freed, chunks, reset(), memory counted against the pool's tag, ASan poisoning, the
// checks (freed twice, written while free, still in use at the end, not the pool's), a
// fixed capacity, and SharedPool with many threads: no block is ever handed out twice,
// and none is lost.
//
// The tags' byte counts are process-wide totals, so each case uses a tag the other
// tests in this binary do not allocate under while it runs (strings), and checks
// differences.

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <thread>
#include <vector>

#include "ge/base/Array.h"
#include "ge/base/Bits.h"
#include "ge/base/FiberContext.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/PoolAlloc.h"
#include "ge/base/SharedPool.h"
#include "ge/base/ThreadHooks.h"
#include "ge/base/detail/FrameArena.h"
#include "ge/test/DeathTest.h"

#if GE_ASAN
#    include <sanitizer/asan_interface.h>
#endif

using ge::Pool;
using ge::PoolAlloc;
using ge::SharedPool;
using ge::u32;
using ge::usize;

namespace {

constexpr ge::MemoryTag kTag = ge::MemoryTag::strings;

using PoolInts = ge::Array<int, PoolAlloc<>>;

ge::i64 tag_bytes()
{
    return ge::memory_tag_stats(kTag).bytes;
}

}  // namespace

TEST_CASE("pool blocks are aligned, separate and writable, and take no memory before the first")
{
    const ge::i64 before = tag_bytes();
    struct Shape {
        usize size;
        usize align;
    };
    for (const Shape shape : {Shape{1, 1}, Shape{8, 8}, Shape{12, 4}, Shape{24, 8}, Shape{64, 16}, Shape{100, 128},
                              Shape{4096, 4096}, Shape{100'000, 16}}) {
        CAPTURE(shape.size);
        Pool pool(kTag, shape.size, shape.align);
        CHECK(tag_bytes() == before);
        std::vector<char*> blocks;
        for (int i = 0; i < 300; ++i) {  // several chunks for the bigger shapes
            blocks.push_back(static_cast<char*>(pool.allocate()));
            std::memset(blocks.back(), i & 0xFF, shape.size);
        }
        bool right = true;
        for (usize i = 0; i < blocks.size(); ++i) {
            right = right && ge::is_aligned(blocks[i], shape.align)
                && blocks[i][0] == static_cast<char>(i & 0xFF)  // nobody wrote over it
                && blocks[i][shape.size - 1] == static_cast<char>(i & 0xFF);
        }
        CHECK(right);
        CHECK(tag_bytes() > before);
        for (char* block : blocks) {
            pool.deallocate(block);
        }
    }
    CHECK(tag_bytes() == before);  // destroying a pool gives its memory back
}

TEST_CASE("a pool reuses the last block freed first, and takes no memory for it")
{
    Pool pool(kTag, 48);
    void* a = pool.allocate();
    void* b = pool.allocate();
    void* c = pool.allocate();
    const ge::i64 bytes = tag_bytes();
    pool.deallocate(a);
    pool.deallocate(c);
    CHECK(pool.allocate() == c);
    CHECK(pool.allocate() == a);
    pool.deallocate(b);
    CHECK(pool.allocate() == b);
    CHECK(tag_bytes() == bytes);
    pool.reset();
}

TEST_CASE("a pool grows by chunks and keeps them; reset frees every block and uses them again")
{
    Pool pool(kTag, 256, 16, 4096);  // 15 blocks in a chunk
    const ge::i64 before = tag_bytes();
    void* first = pool.allocate();
    const ge::i64 one_chunk = tag_bytes() - before;
    CHECK(one_chunk <= 4096);
    for (int i = 1; i < 45; ++i) {
        static_cast<void>(pool.allocate());
    }
    CHECK(tag_bytes() - before == 3 * one_chunk);
    pool.reset();
    CHECK(tag_bytes() - before == 3 * one_chunk);
    CHECK(pool.allocate() == first);
    for (int i = 1; i < 45; ++i) {
        static_cast<void>(pool.allocate());
    }
    CHECK(tag_bytes() - before == 3 * one_chunk);
    static_cast<void>(pool.allocate());  // the 46th block needs a fourth
    CHECK(tag_bytes() - before == 4 * one_chunk);
    pool.reset();
}

TEST_CASE("blocks allocated and freed in a random order never overlap")
{
    Pool pool(kTag, sizeof(u32) * 4, alignof(u32), 1024);
    std::vector<u32*> live;
    u32 random = 12345;
    u32 stamp = 0;
    bool right = true;
    for (int i = 0; i < 20'000; ++i) {
        random = random * 1664525 + 1013904223;
        if (live.empty() || (random >> 16) % 100 < 52) {
            auto* block = static_cast<u32*>(pool.allocate());
            for (u32 k = 0; k < 4; ++k) {
                block[k] = stamp + k;
            }
            stamp += 4;
            live.push_back(block);
        } else {
            const usize at = (random >> 8) % live.size();
            u32* block = live[at];
            for (u32 k = 0; k < 4; ++k) {
                right = right && block[k] == block[0] + k;
            }
            pool.deallocate(block);
            live[at] = live.back();
            live.pop_back();
        }
    }
    CHECK(right);
    for (u32* block : live) {
        pool.deallocate(block);
    }
}

TEST_CASE("an Array on PoolAlloc lives in one block and grows inside it")
{
    Pool pool(kTag, sizeof(int) * 32, alignof(int));
    void* block = nullptr;
    {
        PoolInts values{PoolAlloc<>(pool)};
        for (int i = 0; i < 32; ++i) {
            values.push_back(i);
        }
        block = values.data();
        CHECK(values[31] == 31);
        const PoolInts moved = ge::move(values);
        CHECK(moved.data() == block);  // the block changes owner, nothing is copied
    }
    CHECK(pool.allocate() == block);
    pool.reset();
    GE_EXPECT_DEATH(
        {
            PoolInts values{PoolAlloc<>(pool)};
            values.reserve(33);
        },
        "PoolAlloc: cannot allocate 132 bytes");
}

TEST_CASE("a shared pool hands out exactly its capacity, and one more is fatal")
{
    const ge::i64 before = tag_bytes();
    // Strides with and without an odd factor: the block number is found by multiplying.
    for (const usize size : {usize{1}, usize{8}, usize{24}, usize{56}, usize{64}, usize{1000}, usize{4104}}) {
        CAPTURE(size);
        SharedPool pool(kTag, size, 100, 8);
        CHECK(tag_bytes() > before);  // all of it, up front
        std::vector<char*> blocks;
        for (int round = 0; round < 3; ++round) {
            for (int i = 0; i < 100; ++i) {
                blocks.push_back(static_cast<char*>(pool.allocate()));
                std::memset(blocks.back(), i, size);
            }
            bool right = true;
            for (int i = 0; i < 100; ++i) {
                const char* block = blocks[static_cast<usize>(i)];
                right = right && ge::is_aligned(block, 8) && block[0] == i && block[size - 1] == i;
            }
            CHECK(right);
            // Freed in another order than they were allocated in.
            for (usize i = 0; i < blocks.size(); ++i) {
                pool.deallocate(blocks[(i * 37) % 100]);
            }
            blocks.clear();
        }
    }
    CHECK(tag_bytes() == before);
    GE_EXPECT_DEATH(
        {
            SharedPool pool(kTag, 40, 2);
            static_cast<void>(pool.allocate());
            static_cast<void>(pool.allocate());
            static_cast<void>(pool.allocate());
        },
        "SharedPool, every block in use: cannot allocate 40 bytes");
}

TEST_CASE("a shared pool of any capacity hands out every block once")
{
    // The first round goes through first_use()'s order, which has whole and partial rows
    // and groups.
    for (const u32 capacity : {1u, 31u, 32u, 33u, 64u, 100u, 511u, 512u, 513u, 1300u}) {
        CAPTURE(capacity);
        SharedPool pool(kTag, 16, capacity);
        std::vector<char*> blocks;
        blocks.reserve(capacity);
        for (u32 i = 0; i < capacity; ++i) {
            blocks.push_back(static_cast<char*>(pool.allocate()));
        }
        std::sort(blocks.begin(), blocks.end());
        bool adjacent = true;  // all different, and none outside
        for (u32 i = 1; i < capacity; ++i) {
            adjacent = adjacent && blocks[i] - blocks[i - 1] == 16;
        }
        CHECK(adjacent);
        for (char* block : blocks) {
            pool.deallocate(block);
        }
    }
}

// As many blocks as the threads can hold at once, and no spare, so that a list is nearly
// always empty or one block long: the case where a wrong exchange (ABA) shows at once, as
// a block with two owners. A pool that lost a block, or found none although one was free,
// would stop the program. Threads the engine did not create all use one list; engine
// threads have one each. A thread that frees and allocates gets its own block back, so in
// the cases with "wander" the thread's number changes all the time, as it does for a job
// that waits and goes on on another worker. Then blocks move between the lists while a
// thread looks through them, and it must not conclude that there is none.
TEST_CASE("threads that share a pool never own the same block, and lose none")
{
#if defined(GE_TEST_SANITIZED)
    constexpr u32 kRounds = 5'000;
#else
    constexpr u32 kRounds = 50'000;
#endif
    struct Block {
        u32 plain;  // not atomic: TSan reports it if the pool does not order the owners
    };
    struct Case {
        u32 threads;
        u32 held;  // by each thread at once
        u32 spare;
        bool engine_threads;
        bool wander;
    };
    for (const Case what : {Case{8, 2, 0, false, false}, Case{8, 2, 64, false, false}, Case{8, 2, 0, true, false},
                            Case{2, 1, 0, true, true}, Case{3, 1, 0, true, true}, Case{8, 2, 0, true, true},
                            Case{8, 2, 64, true, true}}) {
        CAPTURE(what.threads);
        CAPTURE(what.held);
        CAPTURE(what.spare);
        CAPTURE(what.engine_threads);
        CAPTURE(what.wander);
        SharedPool pool(kTag, sizeof(Block), what.threads * what.held + what.spare, alignof(Block));
        // Who holds each block, by its number: not in the blocks, because a free block's
        // memory is the pool's (Debug overwrites it).
        std::vector<std::atomic<u32>> owners(pool.capacity());
        const char* first = nullptr;
        {
            std::vector<char*> all;
            all.reserve(pool.capacity());
            for (u32 i = 0; i < pool.capacity(); ++i) {
                all.push_back(static_cast<char*>(pool.allocate()));
            }
            first = *std::min_element(all.begin(), all.end());
            for (char* block : all) {
                pool.deallocate(block);
            }
        }
        const auto owner_of = [&owners, first](const Block* block) -> std::atomic<u32>& {
            constexpr usize kStride = ge::detail::pool_stride(sizeof(Block), alignof(Block));
            return owners[static_cast<usize>(reinterpret_cast<const char*>(block) - first) / kStride];
        };
        std::atomic<u32> wrong{0};
        std::vector<std::thread> threads;
        for (u32 id = 1; id <= what.threads; ++id) {
            threads.emplace_back([&pool, &wrong, &owner_of, what, id] {
                if (what.engine_threads) {
                    ge::on_thread_start("pool test");
                }
                u32 random = id;
                const auto wander = [&random, what] {
                    if (what.wander) {
                        random = random * 1664525 + 1013904223;
                        ge::current_fiber_context()->frame_arena->thread_slot = random >> 28;
                    }
                };
                for (u32 round = 0; round < kRounds; ++round) {
                    Block* held[2];
                    for (u32 i = 0; i < what.held; ++i) {
                        Block*& block = held[i];
                        block = static_cast<Block*>(pool.allocate());
                        if (owner_of(block).exchange(id, std::memory_order_relaxed) != 0) {
                            wrong.fetch_add(1);
                        }
                        block->plain = id;
                    }
                    for (u32 i = 0; i < what.held; ++i) {
                        Block* block = held[(i + round) % what.held];
                        if (block->plain != id || owner_of(block).exchange(0, std::memory_order_relaxed) != id) {
                            wrong.fetch_add(1);
                        }
                        wander();
                        pool.deallocate(block);
                        wander();
                    }
                }
                if (what.engine_threads) {
                    ge::on_thread_exit();
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        CHECK(wrong.load() == 0);
        std::vector<void*> all;
        all.reserve(pool.capacity());
        for (u32 i = 0; i < pool.capacity(); ++i) {  // every block is still there
            all.push_back(pool.allocate());
        }
        for (void* block : all) {
            pool.deallocate(block);
        }
    }
}

TEST_CASE("engine threads that run at the same time have different numbers, for a shared pool's lists")
{
    // Without this the pool still works, but every thread uses one list and it is slow.
    std::atomic<u32> ready{0};
    u32 numbers[4] = {};
    std::vector<std::thread> threads;
    for (u32& number : numbers) {
        threads.emplace_back([&ready, &number] {
            ge::on_thread_start("pool test");
            number = ge::current_fiber_context()->frame_arena->thread_slot;
            ready.fetch_add(1);
            while (ready.load() != 4) {  // until all four have theirs
                std::this_thread::yield();
            }
            ge::on_thread_exit();
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    std::sort(std::begin(numbers), std::end(numbers));
    CHECK(std::adjacent_find(std::begin(numbers), std::end(numbers)) == std::end(numbers));
    CHECK(numbers[3] < 16);  // small: the lowest free number is taken
}

#if GE_ASAN
TEST_CASE("ASan: a free block and the padding after a block are poisoned")
{
    Pool pool(kTag, 40, 16);  // 48 bytes apart
    auto* block = static_cast<char*>(pool.allocate());
    CHECK(__asan_region_is_poisoned(block, 40) == nullptr);
    CHECK(__asan_address_is_poisoned(block + 40));
    CHECK(__asan_address_is_poisoned(block + 48));  // the next block, not handed out yet
    pool.deallocate(block);
    CHECK(__asan_address_is_poisoned(block));
    CHECK(__asan_address_is_poisoned(block + 39));
    CHECK(pool.allocate() == block);
    CHECK(__asan_region_is_poisoned(block, 40) == nullptr);
    CHECK(__asan_address_is_poisoned(block + 40));
    pool.reset();
    CHECK(__asan_address_is_poisoned(block));

    SharedPool shared(kTag, 40, 4);
    auto* one = static_cast<char*>(shared.allocate());
    CHECK(__asan_region_is_poisoned(one, 40) == nullptr);
    CHECK(__asan_address_is_poisoned(one + 40));
    shared.deallocate(one);
    CHECK(__asan_address_is_poisoned(one));
}
#endif

#if GE_ENABLE_ASSERTS
TEST_CASE("a pool notices a block freed twice, written while free, foreign, or still in use")
{
    GE_EXPECT_DEATH(
        {
            Pool pool(kTag, 32);
            void* block = pool.allocate();
            pool.deallocate(block);
            pool.deallocate(block);
        },
        "Pool: a block of 32 bytes was freed twice");
#    if !GE_ASAN  // ASan reports the write itself
    GE_EXPECT_DEATH(
        {
            Pool pool(kTag, 32);
            void* block = pool.allocate();
            pool.deallocate(block);
            static_cast<char*>(block)[8] = 1;
            static_cast<void>(pool.allocate());
        },
        "Pool: a free block of 32 bytes was written to");
#    endif
    GE_EXPECT_DEATH(
        {
            const Pool pool(kTag, 32);
            Pool other(kTag, 32);
            static_cast<void>(other.allocate());
            static_cast<void>(other.allocate());
        },
        "Pool destroyed with 2 block(s) of 32 bytes still in use");
    GE_EXPECT_DEATH(
        {
            SharedPool pool(kTag, 32, 4);
            void* block = pool.allocate();
            pool.deallocate(block);
            pool.deallocate(block);
        },
        "SharedPool: a block of 32 bytes was freed twice");
    GE_EXPECT_DEATH(
        {
            SharedPool pool(kTag, 32, 4);
            static_cast<void>(pool.allocate());
        },
        "SharedPool destroyed with 1 block(s) of 32 bytes still in use");
    GE_EXPECT_DEATH(
        {
            SharedPool pool(kTag, 48, 4);
            auto* block = static_cast<char*>(pool.allocate());
            pool.deallocate(block + 16);  // inside a block, not its start
        },
        "SharedPool::deallocate: not a block of this pool");
    GE_EXPECT_DEATH(
        {
            SharedPool pool(kTag, 48, 4);
            SharedPool other(kTag, 48, 4);
            pool.deallocate(other.allocate());
        },
        "SharedPool::deallocate: not a block of this pool");
}
#endif
