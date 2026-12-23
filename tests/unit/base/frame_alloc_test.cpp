// F2.4: the frame allocator (FrameAlloc, ge/base/Allocator.h). Bump allocation from
// the running thread's arena, growth of the last block only (D7), N-buffered reuse
// after kFramesInFlight frames, chunks kept from frame to frame, ASan poisoning of
// emptied memory, and the fatal error on a thread without an arena.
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
#include "ge/base/MemoryTag.h"
#include "ge/base/ThreadHooks.h"
#include "ge/test/DeathTest.h"

#if GE_ASAN
#    include <sanitizer/asan_interface.h>
#endif

using ge::FrameAlloc;
using ge::usize;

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
    on_engine_thread([] {
        FrameAlloc frame;
        void* first = frame.allocate(64, 16);
        CHECK(frame.try_grow_in_place(first, 64, 256));  // the last block: grows
        auto* second = static_cast<char*>(frame.allocate(32, 1));
        CHECK(second >= static_cast<char*>(first) + 256);       // after the grown block
        CHECK_FALSE(frame.try_grow_in_place(first, 256, 512));  // no longer the last
        CHECK(frame.try_grow_in_place(second, 32, 48));
        CHECK_FALSE(frame.try_grow_in_place(second, 48, usize{1} << 30));  // past the chunk

        static_cast<void>(ge::advance_frame());
        CHECK_FALSE(frame.try_grow_in_place(second, 48, 64));  // a block of the previous frame
    });
}

TEST_CASE("a block of the previous frame stays intact; its memory is reused kFramesInFlight frames later")
{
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

TEST_CASE("chunks are kept from frame to frame: a steady frame does not reach the heap")
{
    on_engine_thread([] {
        FrameAlloc frame;
        auto run_frame = [&] {
            static_cast<void>(ge::advance_frame());
            for (int i = 0; i < 1000; ++i) {
                static_cast<void>(frame.allocate(200, 16));  // about 200 KB: several chunks
            }
        };
        for (ge::u32 i = 0; i < ge::kFramesInFlight; ++i) {
            run_frame();  // every buffer gets its chunks
        }
        const ge::MemoryTagStats before = ge::memory_tag_stats(ge::MemoryTag::core);
        for (int i = 0; i < 10; ++i) {
            run_frame();
        }
        const ge::MemoryTagStats after = ge::memory_tag_stats(ge::MemoryTag::core);
        CHECK(after.blocks == before.blocks);
        CHECK(after.bytes == before.bytes);
    });
}

TEST_CASE("a request bigger than a chunk gets a chunk of its own, freed when its buffer is emptied")
{
    on_engine_thread([] {
        FrameAlloc frame;
        static_cast<void>(ge::advance_frame());
        static_cast<void>(frame.allocate(64, 16));  // a standard chunk for this buffer
        const ge::MemoryTagStats before = ge::memory_tag_stats(ge::MemoryTag::core);

        const usize big = usize{1} << 20;
        auto* block = static_cast<char*>(frame.allocate(big, 64));
        CHECK(ge::is_aligned(block, 64));
        std::memset(block, 1, big);
        CHECK(ge::memory_tag_stats(ge::MemoryTag::core).bytes - before.bytes >= static_cast<ge::i64>(big));

        advance_frames(ge::kFramesInFlight);
        static_cast<void>(frame.allocate(64, 16));  // empties the buffer: the big chunk goes
        CHECK(ge::memory_tag_stats(ge::MemoryTag::core).bytes == before.bytes);
    });
}

TEST_CASE("a thread's frame memory goes back to the heap when the thread exits")
{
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
