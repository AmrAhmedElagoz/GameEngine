// F2.4: the frame allocator (FrameAlloc, ge/base/Allocator.h). Bump allocation from
// the running thread's arena, growth of the last block only (D7), N-buffered reuse
// after kFramesInFlight frames, memory kept from frame to frame and given back after a
// huge one (F2.7), ASan poisoning of emptied memory, and the fatal errors: a thread
// without an arena, no page allocator, more than a buffer's range. The memory comes from
// test_pages.h.
//
// Each case runs on an engine thread of its own (on_thread_start gives it a fresh
// arena). The frame index is global and only grows, so checks are relative to it.

#include <doctest/doctest.h>

#include <atomic>
#include <cstring>
#include <thread>

#include "ge/base/Allocator.h"
#include "ge/base/Array.h"
#include "ge/base/Bits.h"
#include "ge/base/FiberContext.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/PageAllocator.h"
#include "ge/base/ThreadHooks.h"
#include "ge/base/detail/FrameArena.h"
#include "ge/test/DeathTest.h"
#include "test_pages.h"

#if GE_ASAN
#    include <sanitizer/asan_interface.h>
#endif

using ge::FrameAlloc;
using ge::usize;
using ge::test::TestPages;

namespace {

template <class Body>
void on_engine_thread(Body body)
{
    std::thread thread([&] {
        ge::on_thread_start("frame");
        body();
        ge::on_thread_exit();
    });
    thread.join();
}

void advance_frames(ge::u32 count)
{
    for (ge::u32 i = 0; i < count; ++i) {
        static_cast<void>(ge::advance_frame());
    }
}

}  // namespace

TEST_CASE("frame blocks are separate, aligned and writable")
{
    const TestPages pages;
    on_engine_thread([] {
        FrameAlloc frame;
        constexpr usize kAligns[] = {1, 8, 16, 64, 4096};
        char* previous_end = nullptr;
        for (const usize align : kAligns) {
            auto* block = static_cast<char*>(frame.allocate(100, align));
            REQUIRE(block != nullptr);
            CHECK(ge::is_aligned(block, align));
            if (previous_end != nullptr) {
                CHECK(block >= previous_end);  // bump: after the previous block
            }
            std::memset(block, 0x7E, 100);
            previous_end = block + 100;
        }
    });
}

TEST_CASE("only the last block grows in place, and only in its own frame")
{
    const TestPages pages;
    on_engine_thread([] {
        FrameAlloc frame;
        void* first = frame.allocate(64, 16);
        CHECK(frame.try_grow_in_place(first, 64, 256));  // the last block: grows
        auto* second = static_cast<char*>(frame.allocate(32, 1));
        CHECK(second >= static_cast<char*>(first) + 256);       // after the grown block
        CHECK_FALSE(frame.try_grow_in_place(first, 256, 512));  // no longer the last
        CHECK(frame.try_grow_in_place(second, 32, 48));
        CHECK_FALSE(frame.try_grow_in_place(second, 48, usize{1} << 30));  // past the buffer's range

        static_cast<void>(ge::advance_frame());
        CHECK_FALSE(frame.try_grow_in_place(second, 48, 64));  // a block of the previous frame
    });
}

TEST_CASE("a block of the previous frame stays intact; its memory is reused kFramesInFlight frames later")
{
    const TestPages pages;
    on_engine_thread([] {
        FrameAlloc frame;
        static_cast<void>(ge::advance_frame());  // start from a frame of this test's own
        auto* kept = static_cast<unsigned char*>(frame.allocate(1000, 16));
        std::memset(kept, 0x5A, 1000);

        // The next frame uses the other buffer: the first frame's block is untouched.
        static_cast<void>(ge::advance_frame());
        for (int i = 0; i < 200; ++i) {
            std::memset(frame.allocate(1000, 16), 0xFF, 1000);
        }
#if !GE_ASAN
        bool intact = true;
        for (usize i = 0; i < 1000; ++i) {
            intact = intact && kept[i] == 0x5A;
        }
        CHECK(intact);
#endif

        // kFramesInFlight frames after its frame, the buffer is emptied and reused.
        advance_frames(ge::kFramesInFlight - 1);
        void* again = frame.allocate(1000, 16);
        CHECK(again == kept);
    });
}

TEST_CASE("a steady frame makes no system call and takes no more memory")
{
    TestPages pages;
    on_engine_thread([&] {
        FrameAlloc frame;
        auto run_frame = [&] {
            static_cast<void>(ge::advance_frame());
            for (int i = 0; i < 1000; ++i) {
                // About 1.1 MB, which commits 2 MB: spare memory, but too little to give back.
                static_cast<void>(frame.allocate(1100, 16));
            }
        };
        for (ge::u32 i = 0; i < ge::kFramesInFlight; ++i) {
            run_frame();  // every buffer gets its memory
        }
        CHECK(pages.calls().reserve == static_cast<int>(ge::kFramesInFlight));
        const int calls = pages.calls().total();
        const ge::MemoryTagStats before = ge::memory_tag_stats(ge::MemoryTag::core);
        for (int i = 0; i < 2000; ++i) {  // past several looks for memory to give back
            run_frame();
        }
        const ge::MemoryTagStats after = ge::memory_tag_stats(ge::MemoryTag::core);
        CHECK(after.blocks == before.blocks);
        CHECK(after.bytes == before.bytes);
        CHECK(pages.calls().total() == calls);
    });
}

TEST_CASE("the last block grows in place far past the committed memory")
{
    TestPages pages;
    on_engine_thread([&] {
        FrameAlloc frame;
        static_cast<void>(ge::advance_frame());
        auto* block = static_cast<char*>(frame.allocate(16, 16));
        block[0] = 7;
        constexpr usize kBig = 10 * usize{1024} * 1024;
        REQUIRE(frame.try_grow_in_place(block, 16, kBig));
        CHECK(block[0] == 7);
        block[kBig - 1] = 9;  // committed: a fault otherwise
        CHECK(frame.allocate(1, 1) == block + kBig);

        pages.calls().commit_limit = 0;  // no memory: the block stays as it is
        void* last = frame.allocate(16, 16);
        CHECK_FALSE(frame.try_grow_in_place(last, 16, 2 * kBig));
        CHECK(frame.allocate(1, 1) == static_cast<char*>(last) + 16);
        pages.calls().commit_limit = ~usize{0};
    });
}

TEST_CASE("the memory of one huge frame goes back after a while; what the other frames need stays")
{
    const TestPages pages;
    on_engine_thread([] {
        FrameAlloc frame;
        constexpr usize kHuge = 32 * usize{1024} * 1024;
        constexpr usize kUsual = 300 * usize{1024};
        const ge::i64 before = ge::memory_tag_stats(ge::MemoryTag::core).bytes;
        const auto bytes = [before] { return ge::memory_tag_stats(ge::MemoryTag::core).bytes - before; };
        static_cast<void>(ge::advance_frame());
        std::memset(frame.allocate(kHuge, 16), 1, kHuge);
        CHECK(bytes() >= static_cast<ge::i64>(kHuge));
        for (int i = 0; i < 1200; ++i) {  // each buffer: two looks, the second without the huge frame
            static_cast<void>(ge::advance_frame());
            auto* block = static_cast<char*>(frame.allocate(kUsual, 16));
            block[0] = 1;
            block[kUsual - 1] = 1;
        }
        CHECK(bytes() >= static_cast<ge::i64>(kUsual * ge::kFramesInFlight));
        CHECK(bytes() <= static_cast<ge::i64>(2 * kUsual * ge::kFramesInFlight));
    });
}

TEST_CASE("uninstalling the page allocator releases the calling thread's frame memory")
{
    // os::shutdown() uninstalls it before the main thread's on_thread_exit().
    std::atomic<bool> first_runs{false};
    std::atomic<bool> done{false};
    std::thread first([&] {  // takes the lowest thread number
        ge::on_thread_start("first");
        first_runs.store(true);
        while (!done.load()) {
            std::this_thread::yield();
        }
        ge::on_thread_exit();
    });
    while (!first_runs.load()) {
        std::this_thread::yield();
    }
    std::thread thread([] {
        ge::on_thread_start("frame");
        const ge::u32 number = ge::current_fiber_context()->frame_arena->thread_slot;
        CHECK(number != 0);  // or the check below would prove nothing
        for (int round = 0; round < 2; ++round) {
            const TestPages pages;
            std::memset(FrameAlloc{}.allocate(1000, 16), 1, 1000);
            CHECK(ge::page_reservation_stats().count == 1);
        }
        CHECK(ge::page_reservation_stats().count == 0);
        CHECK(ge::current_fiber_context()->frame_arena->thread_slot == number);  // F2.6 still needs it
        ge::on_thread_exit();
    });
    thread.join();
    done.store(true);
    first.join();
}

TEST_CASE("a thread's frame memory goes back when the thread exits")
{
    const TestPages pages;
    const ge::MemoryTagStats before = ge::memory_tag_stats(ge::MemoryTag::core);
    on_engine_thread([] {
        FrameAlloc frame;
        for (int i = 0; i < 1000; ++i) {
            static_cast<void>(frame.allocate(500, 16));
        }
        CHECK(ge::memory_tag_stats(ge::MemoryTag::core).blocks > 0);
    });
    const ge::MemoryTagStats after = ge::memory_tag_stats(ge::MemoryTag::core);
    CHECK(after.bytes == before.bytes);
    CHECK(after.blocks == before.blocks);
}

TEST_CASE("an Array on FrameAlloc grows in place and keeps its elements")
{
    const TestPages pages;
    on_engine_thread([] {
        ge::Array<int, FrameAlloc> values;
        for (int i = 0; i < 20000; ++i) {
            values.push_back(i);
        }
        bool right = values.size() == 20000;
        for (int i = 0; i < 20000 && right; ++i) {
            right = values[static_cast<usize>(i)] == i;
        }
        CHECK(right);
    });
}

TEST_CASE("after a job moved to another thread, its block is not that thread's last, and does not grow")
{
    const TestPages pages;
    // Thread A stays alive (its arena keeps the block) while thread B, where the job
    // would now run, tries to grow it.
    std::atomic<void*> block{nullptr};
    std::atomic<bool> tried{false};
    bool grew = true;
    std::thread a([&] {
        ge::on_thread_start("frame a");
        block.store(FrameAlloc{}.allocate(64, 16));
        while (!tried.load()) {
            std::this_thread::yield();
        }
        ge::on_thread_exit();
    });
    std::thread b([&] {
        ge::on_thread_start("frame b");
        while (block.load() == nullptr) {
            std::this_thread::yield();
        }
        static_cast<void>(FrameAlloc{}.allocate(64, 16));  // this thread's own last block
        grew = FrameAlloc{}.try_grow_in_place(block.load(), 64, 128);
        tried.store(true);
        ge::on_thread_exit();
    });
    a.join();
    b.join();
    CHECK_FALSE(grew);
}

#if GE_ASAN
TEST_CASE("ASan: memory of an emptied frame buffer is poisoned, a new block is not")
{
    const TestPages pages;
    on_engine_thread([] {
        FrameAlloc frame;
        static_cast<void>(ge::advance_frame());
        void* block = frame.allocate(256, 16);
        CHECK_FALSE(__asan_address_is_poisoned(block));
        CHECK(__asan_address_is_poisoned(static_cast<char*>(block) + 512));  // not handed out yet

        advance_frames(ge::kFramesInFlight);
        void* other = frame.allocate(16, 16);  // empties the buffer, then takes its start
        CHECK(other == block);
        CHECK(__asan_address_is_poisoned(static_cast<char*>(block) + 64));  // the old block's rest
    });
}
#endif

TEST_CASE("FrameAlloc on a thread without a frame arena stops the program")
{
    // A thread the engine did not create has no context, so no arena.
    GE_EXPECT_DEATH(
        {
            std::thread foreign([] { static_cast<void>(FrameAlloc{}.allocate(16, 16)); });
            foreign.join();
        },
        "FrameAlloc on a thread without a frame arena");
}

TEST_CASE("a frame that needs more than a buffer's range stops the program")
{
    const TestPages pages;
    GE_EXPECT_DEATH(
        { on_engine_thread([] { static_cast<void>(FrameAlloc{}.allocate((usize{1} << 30) + 1, 16)); }); },
        "FrameAlloc (1 GB per thread and frame): cannot allocate 1073741825 bytes");
}

#if GE_ENABLE_ASSERTS
TEST_CASE("frame memory without a page allocator says who installs it")
{
    GE_EXPECT_DEATH(
        { on_engine_thread([] { static_cast<void>(FrameAlloc{}.allocate(16, 16)); }); },
        "no page allocator is installed (os::initialize() installs it");
}
#endif
