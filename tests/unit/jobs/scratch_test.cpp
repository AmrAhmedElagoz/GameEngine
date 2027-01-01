// F6.9: every job has scratch memory of its own, which moves with it when it waits and is
// free when it ends; what wait() and parallel_for() run on the caller's fiber leaves the
// caller's alone.

#include <doctest/doctest.h>

#include <atomic>
#include <cstring>
#include <thread>

#include "Scheduler.h"
#include "ge/base/Array.h"
#include "ge/base/MemoryDebug.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/StackAlloc.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Thread.h"
#include "ge/test/DeathTest.h"

#if GE_ASAN
#    include <sanitizer/asan_interface.h>
#endif

using ge::MemoryTag;
using ge::ScratchAlloc;
using ge::StackArena;
using ge::StackScope;
using ge::u32;
using ge::usize;
using ge::jobs::Counter;
using ge::jobs::JobRange;
using ge::jobs::JobsDesc;
using ge::jobs::JobStack;
using ge::jobs::detail::current_worker;

namespace {

struct ScratchTestJobs {
    explicit ScratchTestJobs(const JobsDesc& desc)
    {
        REQUIRE(
            ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
        REQUIRE(ge::jobs::initialize(desc));
    }
    ~ScratchTestJobs()
    {
        ge::jobs::shutdown();
        ge::os::shutdown();
    }
};

// Not wait(): the main thread runs no job meanwhile.
template <class Condition>
void scratch_test_until(const Condition& condition)
{
    while (!condition()) {
        ge::os::this_thread::yield();
    }
}

[[nodiscard]] bool scratch_test_parked(Counter& counter)
{
    using ge::jobs::detail::CounterAccess;
    const u32 state = CounterAccess::state(counter).load(std::memory_order_acquire);
    return (state & CounterAccess::kHasWaiters) != 0 && (state & CounterAccess::kLocked) == 0;
}

[[nodiscard]] char* scratch_test_block(usize size, int value)
{
    void* const block = ge::scratch_arena().allocate(size, 16);
    std::memset(block, value, size);
    return static_cast<char*>(block);
}

[[nodiscard]] bool scratch_test_holds(const char* block, usize size, int value)
{
    for (usize i = 0; i < size; ++i) {
        if (block[i] != static_cast<char>(value)) {
            return false;
        }
    }
    return true;
}

// Forks down to depth 0; every job checks at its end that what it wrote before is there.
void scratch_test_fork(u32 depth, u32 seed, std::atomic<u32>& wrong)
{
    const usize used = ge::scratch_arena().used_bytes();
    ge::Array<u32, ScratchAlloc> values;
    for (u32 i = 0; i < 40 + seed % 100; ++i) {
        values.push_back(seed + i);
    }
    if (depth != 0) {
        Counter children;
        for (u32 i = 1; i <= 3; ++i) {
            ge::jobs::run([depth, child = seed * 5 + i, &wrong] { scratch_test_fork(depth - 1, child, wrong); },
                          &children);
        }
        ge::jobs::wait(children);
        values.push_back(seed + 40 + seed % 100);
    }
    bool right = ge::scratch_arena().used_bytes() > used;
    for (u32 i = 0; i < values.size(); ++i) {
        right = right && values[i] == seed + i;
    }
    wrong += right ? 0 : 1;
}

}  // namespace

TEST_CASE("scratch: a job's blocks go with it to another thread, and are free when it ends")
{
    const ScratchTestJobs jobs({.workers = 2});
    for (const JobStack stack : {JobStack::small, JobStack::large}) {
        CAPTURE(static_cast<u32>(stack));
        Counter event;
        event.add();
        Counter all;
        std::atomic<u32> from{0};
        std::atomic<bool> release{false};
        u32 to = 0;
        bool empty = false;
        bool kept = false;
        bool grown = false;
        StackArena* arena = nullptr;
        const auto body = [&] {
            arena = &ge::scratch_arena();
            empty = arena->used_bytes() == 0 && arena->tag() == MemoryTag::jobs;
            const StackScope scope(*arena);
            const char* const block = scratch_test_block(1000, 1);
            ge::Array<u32, ScratchAlloc> values;
            values.push_back(7);
            const u32* const data = values.data();
            from = current_worker()->index;
            ge::jobs::wait(event);
            to = current_worker()->index;
            kept = &ge::scratch_arena() == arena && scratch_test_holds(block, 1000, 1) && values[0] == 7;
            for (u32 i = 0; i < 100'000; ++i) {
                values.push_back(i);
            }
            grown = values.data() == data && values[100'000] == 99'999;
        };
        ge::jobs::run([&body] { body(); }, &all, {.stack = stack});
        scratch_test_until([&] { return scratch_test_parked(event); });
        // Keeps the worker that it was on, so that the other one goes on with it.
        Counter blocker;
        std::atomic<u32> blocked[2] = {};
        for (std::atomic<u32>& worker : blocked) {
            ge::jobs::run(
                [&] {
                    worker = current_worker()->index;
                    scratch_test_until([&] { return release.load() || (worker != from && event.value() == 0); });
                },
                &blocker);
        }
        scratch_test_until([&] { return blocked[0] != 0 && blocked[1] != 0; });
        event.done();
        scratch_test_until([&] { return all.value() == 0; });
        release = true;
        scratch_test_until([&] { return blocker.value() == 0; });
        CHECK(from != to);
        CHECK(empty);
        CHECK(kept);
        CHECK(grown);
        CHECK(arena->used_bytes() == 0);
    }
}

TEST_CASE("scratch: every kind of job starts without any, and its memory is used again")
{
    const ScratchTestJobs jobs({.workers = 1});
    StackArena* arenas[3] = {};
    for (u32 round = 0; round < 100; ++round) {
        u32 wrong = 0;
        u32 kind = 0;
        const auto job = [&] {
            StackArena& arena = ge::scratch_arena();
            wrong += arena.used_bytes() == 0 && arena.depth() == 0 ? 0 : 1;
            static_cast<void>(scratch_test_block(10'000, 2));
            arenas[kind] = &arena;
        };
        Counter counter;
        const auto finish = [&] { scratch_test_until([&] { return counter.value() == 0; }); };
        ge::jobs::run(job, &counter);
        finish();
        kind = 1;
        ge::jobs::run(job, &counter, {.stack = JobStack::large});
        finish();
        kind = 2;
        ge::jobs::run_on_main(job, &counter);
        ge::jobs::run_main_jobs();
        finish();
        REQUIRE(wrong == 0);
    }
    for (const StackArena* arena : arenas) {
        CHECK(arena->used_bytes() == 0);
    }
    CHECK(arenas[0] != arenas[1]);
    CHECK(arenas[0] != arenas[2]);
}

TEST_CASE("scratch: a job's memory is gone before anybody who waits for it goes on")
{
    const ScratchTestJobs jobs({.workers = 1});
    for (const bool runs_inline : {false, true}) {
        CAPTURE(runs_inline);
        const char* block = nullptr;
        Counter counter;
        const auto job = [&] { block = scratch_test_block(256, 3); };
        bool gone = true;
        const auto check = [&] {
#if GE_ASAN
            gone = __asan_address_is_poisoned(block) != 0 && __asan_address_is_poisoned(block + 255) != 0;
#elif GE_MEMORY_FILL
            gone = scratch_test_holds(block, 256, ge::memory_debug::kFreedFill);
#endif
        };
        // This thread sees the count change while the worker goes on, and then reads the block:
        // TSan reports it if the worker writes there only now (Debug builds fill freed memory).
        if (runs_inline) {
            std::atomic<bool> queued{false};
            Counter outer;
            ge::jobs::run(
                [&] {
                    ge::jobs::run(job, &counter);
                    queued = true;
                    ge::jobs::wait(counter);
                },
                &outer);
            scratch_test_until([&] { return queued.load() && counter.value() == 0; });
            check();
            scratch_test_until([&] { return outer.value() == 0; });
        } else {
            ge::jobs::run(job, &counter);
            scratch_test_until([&] { return counter.value() == 0; });
            check();
        }
        CHECK(block != nullptr);
        CHECK(gone);
    }
}

TEST_CASE("scratch: jobs that run inline in wait() use the memory after the waiter's, and give it back")
{
    const ScratchTestJobs jobs({.workers = 1});
    Counter event;
    event.add();
    Counter all;
    u32 inline_jobs = 0;
    const char* blocks[3] = {};
    bool kept = false;
    bool back = false;
    bool grows = false;
    bool other_kept = false;
    const auto waiter = [&] {
        StackArena& arena = ge::scratch_arena();
        const char* const first = scratch_test_block(100, 4);
        void* const newest = arena.allocate(64, 16);
        const usize used = arena.used_bytes();
        for (const bool parks : {false, true}) {
            Counter mine;
            for (u32 i = 0; i < 3; ++i) {
                ge::jobs::run(
                    [&, i, parks] {
                        inline_jobs += &ge::scratch_arena() == &arena ? 1 : 0;
                        const char* const own = scratch_test_block(5000, 5);
                        if (!parks) {
                            blocks[i] = own;
                        } else if (i == 1) {
                            ge::jobs::wait(event);  // parks the waiter with it
                            other_kept = scratch_test_holds(own, 5000, 5);
                        }
                    },
                    &mine);
            }
            ge::jobs::wait(mine);
        }
        kept = scratch_test_holds(first, 100, 4);
        back = arena.used_bytes() == used && arena.depth() == 0;
        // Still the newest block, as if nothing had run in between.
        grows = arena.try_grow_in_place(newest, 64, 5000);
    };
    ge::jobs::run([&waiter] { waiter(); }, &all);
    scratch_test_until([&] { return scratch_test_parked(event); });
    event.done();
    scratch_test_until([&] { return all.value() == 0; });
    CHECK(inline_jobs >= 5);  // the last may have run while the waiter was parked
    CHECK(blocks[0] != nullptr);
    CHECK(blocks[0] == blocks[1]);
    CHECK(blocks[0] == blocks[2]);
    CHECK(kept);
    CHECK(other_kept);
    CHECK(back);
    CHECK(grows);
}

TEST_CASE("scratch: the main thread's own code has some, and the jobs it runs leave it alone")
{
    const ScratchTestJobs jobs({.workers = 1});
    std::atomic<bool> open{false};  // keeps the worker, so that this thread runs the jobs
    std::atomic<bool> busy{false};
    Counter gate;
    ge::jobs::run(
        [&] {
            busy = true;
            scratch_test_until([&] { return open.load(); });
        },
        &gate);
    scratch_test_until([&] { return busy.load(); });
    StackArena& arena = ge::scratch_arena();
    CHECK(arena.used_bytes() == 0);
    {
        const StackScope scope(arena);
        const char* const block = scratch_test_block(1000, 6);
        const usize used = arena.used_bytes();
        u32 on_own_stack = 0;
        const auto job = [&] {
            on_own_stack += &ge::scratch_arena() == &arena ? 1 : 0;
            static_cast<void>(scratch_test_block(5000, 7));
        };
        Counter counter;
        ge::jobs::run(job, &counter);
        ge::jobs::wait(counter);
        CHECK(on_own_stack == 1);
        ge::jobs::run_on_main(job, &counter);
        ge::jobs::run(job, &counter, {.stack = JobStack::large});
        ge::jobs::wait(counter);  // on fibers
        CHECK(on_own_stack == 1);
        CHECK(arena.used_bytes() == used);
        CHECK(scratch_test_holds(block, 1000, 6));
    }
    CHECK(arena.used_bytes() == 0);
    open = true;
    scratch_test_until([&] { return gate.value() == 0; });
}

TEST_CASE("scratch: each batch of parallel_for gives back what it used")
{
    const ScratchTestJobs jobs({.workers = 3});
    std::atomic<u32> wrong{0};
    const auto loop = [&wrong](StackArena* mine) {
        const usize before = mine != nullptr ? mine->used_bytes() : 0;
        ge::jobs::parallel_for(2000, 1, [&](JobRange range) {
            if (ge::current_fiber_context() == nullptr) {
                return;  // the thread without one that calls it below
            }
            StackArena& arena = ge::scratch_arena();
            const usize used = arena.used_bytes();
            if (used != (&arena == mine ? before : 0)) {
                ++wrong;
            }
            ge::Array<u32, ScratchAlloc> first;
            ge::Array<u32, ScratchAlloc> second;
            for (u32 i = 0; i < 100; ++i) {
                first.push_back(range.batch);
                second.push_back(range.batch + 1);
            }
            wrong += first[99] == range.batch && second[0] == range.batch + 1 ? 0 : 1;
        });
        if (mine != nullptr && mine->used_bytes() != before) {
            ++wrong;
        }
    };
    {
        StackArena& arena = ge::scratch_arena();
        const StackScope scope(arena);
        const char* const block = scratch_test_block(500, 8);
        loop(&arena);
        CHECK(scratch_test_holds(block, 500, 8));
    }
    Counter all;
    ge::jobs::run(
        [&] {
            const char* const block = scratch_test_block(500, 9);
            loop(&ge::scratch_arena());
            wrong += scratch_test_holds(block, 500, 9) ? 0 : 1;
        },
        &all);
    ge::jobs::wait(all);
    std::thread([&loop] { loop(nullptr); }).join();
    CHECK(wrong == 0);
}

TEST_CASE("scratch: jobs that fork and wait on all threads never see each other's")
{
    const ScratchTestJobs jobs({.workers = 4});
    std::atomic<u32> wrong{0};
    for (u32 round = 0; round < 10; ++round) {
        Counter all;
        for (u32 i = 0; i < 4; ++i) {
            ge::jobs::run([&wrong, i] { scratch_test_fork(4, i, wrong); }, &all);
        }
        ge::jobs::wait(all);
    }
    CHECK(wrong == 0);
}

TEST_CASE("scratch: a fiber keeps little of a large job's memory, and shutdown gives all back")
{
    const ge::i64 before = ge::memory_tag_stats(MemoryTag::jobs).bytes;
    for (u32 round = 0; round < 2; ++round) {
        {
            const ScratchTestJobs jobs({.workers = 1});
            const auto bytes = [] { return ge::memory_tag_stats(MemoryTag::jobs).bytes; };
            const ge::i64 idle = bytes();
            constexpr usize kBig = 8 * StackArena::kKeepBytes;
            ge::i64 during = 0;
            Counter counter;
            ge::jobs::run(
                [&] {
                    static_cast<void>(scratch_test_block(kBig, 1));
                    during = bytes() - idle;
                },
                &counter);
            scratch_test_until([&] { return counter.value() == 0; });
            CHECK(during >= static_cast<ge::i64>(kBig));
            CHECK(bytes() - idle == static_cast<ge::i64>(StackArena::kKeepBytes));
        }
        CHECK(ge::memory_tag_stats(MemoryTag::jobs).bytes == before);
    }
}

#if GE_ENABLE_ASSERTS
namespace {

void scratch_test_scope_left_open(bool runs_inline)
{
    const ScratchTestJobs jobs({.workers = 1});
    Counter counter;
    const auto job = [] { static_cast<void>(ge::scratch_arena().push()); };
    ge::jobs::run(
        [&] {
            if (runs_inline) {
                Counter inner;
                ge::jobs::run(job, &inner);
                ge::jobs::wait(inner);
            } else {
                job();
            }
        },
        &counter);
    scratch_test_until([&] { return counter.value() == 0; });
}

void scratch_test_use_of_another_jobs()
{
    const ScratchTestJobs jobs({.workers = 2});
    Counter counter;
    ge::jobs::run(
        [&] {
            ge::Array<u32, ScratchAlloc> values;
            Counter inner;
            ge::jobs::run([&values] { values.push_back(1); }, &inner);
            scratch_test_until([&] { return inner.value() == 0; });  // so the other worker runs it
        },
        &counter);
    scratch_test_until([&] { return counter.value() == 0; });
}

}  // namespace

TEST_CASE("scratch: a scope left open and a container of another job are asserted")
{
    GE_EXPECT_DEATH(scratch_test_scope_left_open(false), "StackArena::reset with 1 scope(s) still open");
    GE_EXPECT_DEATH(scratch_test_scope_left_open(true), "popping scope 1 while scope 2 is open");
    GE_EXPECT_DEATH(scratch_test_use_of_another_jobs(), "grown or freed by another job or thread");
}
#endif  // GE_ENABLE_ASSERTS
