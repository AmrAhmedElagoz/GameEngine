// F2.2: memory tags. Names, tag scopes in the per-fiber context, counting through
// HeapAlloc into per-context slots and the shared bucket, totals across threads,
// sampled peaks, and slots for contexts the job system creates.
//
// Other tests in this program allocate too, so every check compares totals before
// and after, for tags base itself does not use (jobs, platform).

#include <doctest/doctest.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include "ge/base/Allocator.h"
#include "ge/base/FiberContext.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/ThreadHooks.h"
#include "ge/test/DeathTest.h"

using ge::FiberContext;
using ge::i64;
using ge::MemoryTag;
using ge::MemoryTagStats;
using ge::usize;

namespace {

using JobsHeap = ge::HeapAlloc<MemoryTag::jobs>;
using PlatformHeap = ge::HeapAlloc<MemoryTag::platform>;

// Runs body on a new engine thread (on_thread_start / on_thread_exit around it).
template <class Body>
void on_engine_thread(const char* name, Body body)
{
    std::thread thread([&] {
        ge::on_thread_start(name);
        body();
        ge::on_thread_exit();
    });
    thread.join();
}

// Runs body on a thread the engine did not create: null context.
template <class Body>
void on_foreign_thread(Body body)
{
    std::thread thread(body);
    thread.join();
}

bool same(const MemoryTagStats& a, const MemoryTagStats& b)
{
    return a.bytes == b.bytes && a.blocks == b.blocks;
}

}  // namespace

TEST_CASE("every tag has its own name, the same pointer each time")
{
    CHECK(std::strcmp(ge::memory_tag_name(MemoryTag::unknown), "unknown") == 0);
    CHECK(std::strcmp(ge::memory_tag_name(MemoryTag::jobs), "jobs") == 0);
    CHECK(std::strcmp(ge::memory_tag_name(MemoryTag::log), "log") == 0);
    for (usize a = 0; a < ge::kMemoryTagCount; ++a) {
        const char* name = ge::memory_tag_name(static_cast<MemoryTag>(a));
        REQUIRE(name != nullptr);
        CHECK(name[0] != '\0');
        CHECK(name == ge::memory_tag_name(static_cast<MemoryTag>(a)));  // Tracy tells pools apart by pointer
        for (usize b = a + 1; b < ge::kMemoryTagCount; ++b) {
            CHECK(std::strcmp(name, ge::memory_tag_name(static_cast<MemoryTag>(b))) != 0);
        }
    }
}

TEST_CASE("tag scopes nest and put the previous tag back")
{
    on_engine_thread("scopes", [] {
        CHECK(ge::current_memory_tag() == ge::kMemoryTagUnknown);
        {
            GE_MEMORY_TAG_SCOPE(MemoryTag::core);
            CHECK(ge::current_memory_tag() == static_cast<ge::MemoryTagId>(MemoryTag::core));
            {
                GE_MEMORY_TAG_SCOPE(MemoryTag::jobs);
                CHECK(ge::current_memory_tag() == static_cast<ge::MemoryTagId>(MemoryTag::jobs));
                GE_MEMORY_TAG_SCOPE(MemoryTag::log);  // two in one block
                CHECK(ge::current_memory_tag() == static_cast<ge::MemoryTagId>(MemoryTag::log));
            }
            CHECK(ge::current_memory_tag() == static_cast<ge::MemoryTagId>(MemoryTag::core));
        }
        CHECK(ge::current_memory_tag() == ge::kMemoryTagUnknown);
    });
}

TEST_CASE("without a context a tag scope does nothing")
{
    on_foreign_thread([] {
        GE_MEMORY_TAG_SCOPE(MemoryTag::jobs);
        CHECK(ge::current_memory_tag() == ge::kMemoryTagUnknown);
    });
}

TEST_CASE("a tag scope stays with its context when the job moves to another thread")
{
    // What the scheduler does: the context goes with the fiber, and the scope (on
    // the fiber's stack) ends on whichever thread the job resumed on.
    FiberContext job;
    job.memory_tag = static_cast<ge::MemoryTagId>(MemoryTag::core);
    std::optional<ge::MemoryTagScope> scope;

    on_foreign_thread([&] {
        ge::set_current_fiber_context(&job);
        scope.emplace(MemoryTag::jobs);
        ge::set_current_fiber_context(nullptr);  // switched away, job parked
    });
    on_foreign_thread([&] {
        ge::set_current_fiber_context(&job);  // resumed elsewhere
        CHECK(ge::current_memory_tag() == static_cast<ge::MemoryTagId>(MemoryTag::jobs));
        scope.reset();
        CHECK(ge::current_memory_tag() == static_cast<ge::MemoryTagId>(MemoryTag::core));
        ge::set_current_fiber_context(nullptr);
    });
}

TEST_CASE("HeapAlloc counts bytes and blocks against its tag; growth in place counts the difference")
{
    const MemoryTagStats before = ge::memory_tag_stats(MemoryTag::jobs);
    on_engine_thread("count", [&] {
        JobsHeap heap;
        void* a = heap.allocate(100, 8);
        void* b = heap.allocate(5000, 64);
        MemoryTagStats now = ge::memory_tag_stats(MemoryTag::jobs);
        CHECK(now.bytes - before.bytes == 5100);
        CHECK(now.blocks - before.blocks == 2);

        usize size_a = 100;
        if (heap.try_grow_in_place(a, 100, 104)) {  // may fail: see allocator_test.cpp
            size_a = 104;
        }
        CHECK_FALSE(heap.try_grow_in_place(a, size_a, usize{1} << 20));  // a failed grow counts nothing
        now = ge::memory_tag_stats(MemoryTag::jobs);
        CHECK(now.bytes - before.bytes == static_cast<i64>(5000 + size_a));
        CHECK(now.blocks - before.blocks == 2);

        heap.deallocate(a, size_a);
        heap.deallocate(b, 5000);
    });
    CHECK(same(ge::memory_tag_stats(MemoryTag::jobs), before));
}

TEST_CASE("a block freed on another thread, or after its thread exited, leaves the totals right")
{
    const MemoryTagStats before = ge::memory_tag_stats(MemoryTag::platform);
    constexpr int kBlocks = 64;
    std::vector<void*> blocks(kBlocks);

    // Allocated on one engine thread, which exits: its slot moves into the bucket.
    on_engine_thread("allocates", [&] {
        for (void*& block : blocks) {
            block = PlatformHeap{}.allocate(48, 16);
        }
    });
    MemoryTagStats now = ge::memory_tag_stats(MemoryTag::platform);
    CHECK(now.bytes - before.bytes == 48 * kBlocks);
    CHECK(now.blocks - before.blocks == kBlocks);

    // Half freed on another engine thread (its slot goes negative), half on a
    // thread without a context (the bucket).
    on_engine_thread("frees", [&] {
        for (int i = 0; i < kBlocks / 2; ++i) {
            PlatformHeap{}.deallocate(blocks[static_cast<usize>(i)], 48);
        }
        const MemoryTagStats half = ge::memory_tag_stats(MemoryTag::platform);
        CHECK(half.bytes - before.bytes == 48 * kBlocks / 2);
    });
    on_foreign_thread([&] {
        for (int i = kBlocks / 2; i < kBlocks; ++i) {
            PlatformHeap{}.deallocate(blocks[static_cast<usize>(i)], 48);
        }
    });
    CHECK(same(ge::memory_tag_stats(MemoryTag::platform), before));
}

TEST_CASE("threads without a context count into the shared bucket")
{
    const MemoryTagStats before = ge::memory_tag_stats(MemoryTag::jobs);
    void* block = nullptr;
    on_foreign_thread([&] { block = JobsHeap{}.allocate(256, 16); });
    const MemoryTagStats now = ge::memory_tag_stats(MemoryTag::jobs);
    CHECK(now.bytes - before.bytes == 256);
    CHECK(now.blocks - before.blocks == 1);
    JobsHeap{}.deallocate(block, 256);  // this test's thread has no context either
    CHECK(same(ge::memory_tag_stats(MemoryTag::jobs), before));
}

TEST_CASE("totals stay exact while many threads allocate, free and exit, and others read")
{
    const MemoryTagStats before = ge::memory_tag_stats(MemoryTag::jobs);
    constexpr int kThreads = 8;
    constexpr int kRounds = 5000;
    // A worker stops after its churn, still registered and holding blocks, until the
    // main thread has read once more. Without this stop, slow runs (TSan, SDE) saw
    // every worker finish before the first read, and nothing was read concurrently.
    std::atomic<int> churning{kThreads};
    std::atomic<bool> may_exit{false};
    std::atomic<int> running{kThreads};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([t, &churning, &may_exit, &running] {
            ge::on_thread_start("churn");
            void* held[8] = {};
            for (int round = 0; round < kRounds; ++round) {
                const auto index = static_cast<usize>(round % 8);
                const usize size = 16 + static_cast<usize>((round * 7 + t) % 200);
                if (held[index] != nullptr) {
                    JobsHeap{}.deallocate(held[index], 16 + static_cast<usize>(((round - 8) * 7 + t) % 200));
                }
                held[index] = JobsHeap{}.allocate(size, 16);
            }
            churning.fetch_sub(1, std::memory_order_release);
            while (!may_exit.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int round = kRounds - 8; round < kRounds; ++round) {
                JobsHeap{}.deallocate(held[static_cast<usize>(round % 8)],
                                      16 + static_cast<usize>((round * 7 + t) % 200));
            }
            ge::on_thread_exit();
            running.fetch_sub(1, std::memory_order_release);
        });
    }
    // Reads while they run: whatever they see, it must not crash or race (TSan).
    while (churning.load(std::memory_order_acquire) != 0) {
        static_cast<void>(ge::memory_stats());  // as many as fit in the churn
    }
    static_cast<void>(ge::memory_stats());  // always runs: every worker is live and holds blocks
    may_exit.store(true, std::memory_order_release);
    while (running.load(std::memory_order_acquire) != 0) {
        static_cast<void>(ge::memory_stats());  // while they free and exit
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    CHECK(same(ge::memory_tag_stats(MemoryTag::jobs), before));
}

TEST_CASE("memory_stats adds up the tags; the peak is sampled")
{
    on_engine_thread("peaks", [] {
        const ge::MemoryStats start = ge::sample_memory_peaks();
        i64 bytes = 0;
        i64 blocks = 0;
        for (const MemoryTagStats& tag : start.tags) {
            bytes += tag.bytes;
            blocks += tag.blocks;
            CHECK(tag.peak_bytes >= tag.bytes);
        }
        CHECK(start.all.bytes == bytes);
        CHECK(start.all.blocks == blocks);
        CHECK(start.all.peak_bytes >= start.all.bytes);

        constexpr usize kBig = usize{1} << 20;
        void* big = JobsHeap{}.allocate(kBig, 64);
        JobsHeap{}.deallocate(big, kBig);
        // Allocated and freed between two samples: the peak misses it.
        const i64 jobs_peak = start.tags[static_cast<usize>(MemoryTag::jobs)].peak_bytes;
        CHECK(ge::sample_memory_peaks().tags[static_cast<usize>(MemoryTag::jobs)].peak_bytes == jobs_peak);

        big = JobsHeap{}.allocate(kBig, 64);
        const ge::MemoryStats during = ge::sample_memory_peaks();
        JobsHeap{}.deallocate(big, kBig);
        const ge::MemoryStats after = ge::sample_memory_peaks();
        const MemoryTagStats& jobs_during = during.tags[static_cast<usize>(MemoryTag::jobs)];
        const MemoryTagStats& jobs_after = after.tags[static_cast<usize>(MemoryTag::jobs)];
        CHECK(jobs_during.peak_bytes >= jobs_during.bytes);
        CHECK(jobs_during.bytes >= static_cast<i64>(kBig));
        CHECK(jobs_after.peak_bytes == jobs_during.peak_bytes);  // kept after the free
        CHECK(jobs_after.bytes == jobs_during.bytes - static_cast<i64>(kBig));
        CHECK(after.all.peak_bytes >= during.all.bytes);
        CHECK(ge::memory_stats().all.peak_bytes == after.all.peak_bytes);  // reading does not sample
    });
}

TEST_CASE("a fiber's context gets a slot like a thread's; with every slot taken it counts into the bucket")
{
    // What the job system does for its pooled fibers.
    const MemoryTagStats before = ge::memory_tag_stats(MemoryTag::jobs);
    auto contexts = std::make_unique<FiberContext[]>(ge::kMaxMemoryCounterSlots + 1);
    usize attached = 0;
    for (usize i = 0; i <= ge::kMaxMemoryCounterSlots; ++i) {
        if (ge::attach_memory_counters(contexts[i])) {
            CHECK(contexts[i].memory_counters != nullptr);
            ++attached;
        } else {
            CHECK(contexts[i].memory_counters == nullptr);
        }
    }
    CHECK(attached <= ge::kMaxMemoryCounterSlots);
    FiberContext& with_slot = contexts[0];
    FiberContext& without_slot = contexts[ge::kMaxMemoryCounterSlots];
    REQUIRE(with_slot.memory_counters != nullptr);
    REQUIRE(without_slot.memory_counters == nullptr);

    void* a = nullptr;
    void* b = nullptr;
    on_foreign_thread([&] {
        ge::set_current_fiber_context(&with_slot);
        a = JobsHeap{}.allocate(64, 16);
        ge::set_current_fiber_context(&without_slot);
        b = JobsHeap{}.allocate(32, 16);
        ge::set_current_fiber_context(nullptr);
    });
    MemoryTagStats now = ge::memory_tag_stats(MemoryTag::jobs);
    CHECK(now.bytes - before.bytes == 96);

    for (usize i = 0; i <= ge::kMaxMemoryCounterSlots; ++i) {
        ge::detach_memory_counters(contexts[i]);  // the slot's counts move into the bucket
        CHECK(contexts[i].memory_counters == nullptr);
    }
    now = ge::memory_tag_stats(MemoryTag::jobs);
    CHECK(now.bytes - before.bytes == 96);
    CHECK(now.blocks - before.blocks == 2);

    // A freed slot is handed out again empty.
    FiberContext reused;
    REQUIRE(ge::attach_memory_counters(reused));
    on_foreign_thread([&] {
        ge::set_current_fiber_context(&reused);
        JobsHeap{}.deallocate(a, 64);
        JobsHeap{}.deallocate(b, 32);
        ge::set_current_fiber_context(nullptr);
    });
    CHECK(same(ge::memory_tag_stats(MemoryTag::jobs), before));
    ge::detach_memory_counters(reused);
    CHECK(same(ge::memory_tag_stats(MemoryTag::jobs), before));
}

#if GE_ENABLE_ASSERTS
TEST_CASE("tag scopes that end out of order stop the program")
{
    GE_EXPECT_DEATH(
        {
            static FiberContext context;
            ge::set_current_fiber_context(&context);
            auto* outer = new ge::MemoryTagScope(MemoryTag::core);
            auto* inner = new ge::MemoryTagScope(MemoryTag::jobs);
            delete outer;  // before inner
            delete inner;
        },
        "ended out of order");
}
#endif
