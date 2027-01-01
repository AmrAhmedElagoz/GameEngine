// F6.3: the pool of fibers that jobs run on. Tested through the private header, since no
// job can run yet; workers_test.cpp covers initialize() with the pools.

#include <doctest/doctest.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <vector>

#include "FiberPool.h"
#include "ge/base/MemoryTag.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Fiber.h"
#include "ge/os/Thread.h"
#include "ge/test/DeathTest.h"

using ge::u32;
using ge::usize;
using ge::jobs::JobStack;
using ge::jobs::detail::FiberCache;
using ge::jobs::detail::FiberPool;
using ge::jobs::detail::FiberPoolDesc;
using ge::jobs::detail::JobFiber;

namespace {

constexpr usize kFiberTestKiB = 1024;

// Each switch to the fiber passes the fiber to come back to, and runs one round: it
// counts, and checks a value on its own stack that another fiber or thread must not touch.
struct FiberTestRound {
    ge::os::Fiber* caller = nullptr;
    u32 rounds_on_this_fiber = 0;
    bool stack_intact = true;
};

void fiber_test_main(void* user_data, void* message)
{
    JobFiber& self = *static_cast<JobFiber*>(user_data);
    volatile u32 rounds = 0;
    volatile unsigned char block[2048];
    for (usize i = 0; i < sizeof(block); ++i) {
        block[i] = static_cast<unsigned char>(i);
    }
    for (;;) {
        FiberTestRound& round = *static_cast<FiberTestRound*>(message);
        rounds = rounds + 1;
        round.rounds_on_this_fiber = rounds;
        for (usize i = 0; i < sizeof(block); i += 61) {
            round.stack_intact = round.stack_intact && block[i] == static_cast<unsigned char>(i);
        }
        message = ge::os::switch_fiber(self.fiber, *round.caller);
    }
}

FiberPoolDesc fiber_test_desc(u32 waiting, u32 threads, u32 cached)
{
    return {.entry = &fiber_test_main, .waiting = waiting, .threads = threads, .cached_per_thread = cached};
}

ge::i64 fiber_test_bytes()
{
    return ge::memory_tag_stats(ge::MemoryTag::jobs).bytes;
}

}  // namespace

TEST_CASE("fiber pool: its size is the waiting jobs, one fiber per thread and the threads' caches")
{
    const ge::i64 bytes = fiber_test_bytes();
    FiberPool pool;
    pool.destroy();  // does nothing
    for (int round = 0; round < 2; ++round) {
        REQUIRE(pool.create(fiber_test_desc(10, 4, 2)));
        CHECK(pool.fiber_count() == 10 + 4 + 4 * 2);
        CHECK(fiber_test_bytes() > bytes);
        pool.destroy();
        CHECK(pool.fiber_count() == 0);
        CHECK(fiber_test_bytes() == bytes);
    }
}

TEST_CASE("fiber pool: each fiber is handed out once, with its stack class and size")
{
    FiberPool pool;
    REQUIRE(pool.create({.entry = &fiber_test_main,
                         .stack = JobStack::large,
                         .stack_size = 256 * kFiberTestKiB,
                         .waiting = 5,
                         .threads = 1,
                         .cached_per_thread = 0}));
    FiberCache cache;
    std::vector<JobFiber*> taken;
    for (u32 i = 0; i < pool.fiber_count(); ++i) {
        JobFiber& fiber = pool.take(cache);
        for (const JobFiber* other : taken) {
            CHECK(other != &fiber);
        }
        CHECK(fiber.stack == JobStack::large);
        const ge::os::FiberStackBounds bounds = fiber.fiber.stack_bounds();
        CHECK(static_cast<const char*>(bounds.high) - static_cast<const char*>(bounds.low)
              >= static_cast<std::ptrdiff_t>(256 * kFiberTestKiB));
        taken.push_back(&fiber);
    }
    for (JobFiber* fiber : taken) {
        pool.put(cache, *fiber);
    }
    pool.destroy();  // nothing cached: no flush needed
}

TEST_CASE("fiber pool: make_room leaves room for one more in a full cache, and other caches alone")
{
    for (const u32 cached : {0U, 1U, 4U}) {
        FiberPool pool;
        REQUIRE(pool.create(fiber_test_desc(16, 1, cached)));
        FiberCache cache;
        pool.make_room(cache);  // empty
        CHECK(cache.count == 0);
        JobFiber* fibers[4];
        for (u32 i = 0; i < cached; ++i) {
            fibers[i] = &pool.take(cache);
        }
        for (u32 i = 0; i < cached; ++i) {
            pool.make_room(cache);
            CHECK(cache.count == i);
            pool.put(cache, *fibers[i]);
        }
        pool.make_room(cache);
        CHECK(cache.count == cached / 2);
        pool.flush(cache);
        pool.destroy();
    }
}

TEST_CASE("fiber pool: the fiber put back last is taken first; a full cache gives up its oldest")
{
    FiberPool pool;
    REQUIRE(pool.create(fiber_test_desc(16, 1, 4)));
    FiberCache cache;
    JobFiber* fibers[5];
    for (JobFiber*& fiber : fibers) {
        fiber = &pool.take(cache);
    }
    for (u32 i = 0; i < 4; ++i) {
        pool.put(cache, *fibers[i]);
    }
    CHECK(cache.count == 4);
    for (u32 i = 4; i-- > 0;) {
        CHECK(&pool.take(cache) == fibers[i]);
    }
    CHECK(cache.count == 0);

    for (JobFiber* fiber : fibers) {
        pool.put(cache, *fiber);
    }
    CHECK(cache.count == 2);  // the fifth did not fit: the two newest stay
    CHECK(&pool.take(cache) == fibers[4]);
    CHECK(&pool.take(cache) == fibers[3]);
    CHECK(cache.count == 0);
    pool.put(cache, *fibers[3]);
    pool.put(cache, *fibers[4]);
    pool.flush(cache);
    CHECK(cache.count == 0);
    pool.flush(cache);  // does nothing
    pool.destroy();
}

TEST_CASE("fiber pool: spares in every other thread's cache never leave a job without a fiber")
{
    constexpr u32 kWaiting = 6;
    constexpr u32 kThreads = 5;
    constexpr u32 kCached = 4;
    FiberPool pool;
    REQUIRE(pool.create(fiber_test_desc(kWaiting, kThreads, kCached)));

    // Every thread runs on a fiber of its own, and all but the first have a full cache.
    FiberCache caches[kThreads];
    JobFiber* running[kThreads];
    for (u32 i = 1; i < kThreads; ++i) {
        JobFiber* spares[kCached];
        for (JobFiber*& spare : spares) {
            spare = &pool.take(caches[i]);
        }
        for (JobFiber* spare : spares) {
            pool.put(caches[i], *spare);
        }
        CHECK(caches[i].count == kCached);
    }
    for (u32 i = 1; i < kThreads; ++i) {
        FiberCache none;
        running[i] = &pool.take(none);
    }
    running[0] = &pool.take(caches[0]);
    JobFiber* waiting[kWaiting];
    for (JobFiber*& fiber : waiting) {
        fiber = &pool.take(caches[0]);
    }

    for (JobFiber* fiber : waiting) {
        pool.put(caches[0], *fiber);
    }
    for (u32 i = 0; i < kThreads; ++i) {
        pool.put(caches[i], *running[i]);
        pool.flush(caches[i]);
    }
    pool.destroy();
}

TEST_CASE("fiber pool: the high-water mark is the number of waiting jobs the run needed")
{
    FiberPool pool;
    REQUIRE(pool.create(fiber_test_desc(8, 2, 0)));
    CHECK(pool.high_water_mark().capacity == 8);
    CHECK(pool.high_water_mark().peak == 0);
    FiberCache cache;
    std::vector<JobFiber*> taken;
    const auto take = [&](u32 count) {
        for (u32 i = 0; i < count; ++i) {
            taken.push_back(&pool.take(cache));
        }
    };
    const auto put_all = [&] {
        for (JobFiber* fiber : taken) {
            pool.put(cache, *fiber);
        }
        taken.clear();
    };
#if defined(GE_BUILD_SHIPPING)
    constexpr u32 kPeak = 0;
#else
    constexpr u32 kPeak = 3;
#endif
    take(2);  // the threads' own
    CHECK(pool.high_water_mark().peak == 0);
    take(3);
    CHECK(pool.high_water_mark().peak == kPeak);
    put_all();
    take(4);
    CHECK(pool.high_water_mark().peak == kPeak);  // stays at the most so far
    put_all();
    pool.destroy();
    REQUIRE(pool.create(fiber_test_desc(8, 2, 0)));
    CHECK(pool.high_water_mark().peak == 0);
    pool.destroy();
}

namespace {

// Threads that take fibers, run them, pass some on to each other and put them back.
struct FiberTestCrowd {
    static constexpr u32 kThreads = 6;
    static constexpr u32 kHeld = 5;

    FiberPool pool;
    const JobFiber* first = nullptr;             // the pool's fibers are an array
    std::unique_ptr<std::atomic<u32>[]> in_use;  // per fiber: 1 while a thread has it
    std::atomic<JobFiber*> passed[kThreads] = {};
    std::atomic<u32> faults{0};
    std::atomic<u32> rounds{0};
    u32 steps = 0;
};

struct FiberTestThread {
    FiberTestCrowd* crowd = nullptr;
    u32 number = 0;
    ge::os::Thread thread;
};

void fiber_test_thread(void* user_data)
{
    auto& [crowd, number, thread] = *static_cast<FiberTestThread*>(user_data);
    ge::os::Fiber self;
    if (!self.adopt_thread()) {
        ++crowd->faults;
        return;
    }
    FiberCache cache;
    JobFiber* held[FiberTestCrowd::kHeld];
    u32 count = 0;
    u32 random = 99 + number;
    const auto run_round = [&](JobFiber& fiber) {
        FiberTestRound round{.caller = &self};
        ge::os::switch_fiber(self, fiber.fiber, &round);
        if (!round.stack_intact || round.rounds_on_this_fiber == 0) {
            ++crowd->faults;
        }
        ++crowd->rounds;
    };
    const auto in_use = [&](const JobFiber& fiber) -> std::atomic<u32>& {
        return crowd->in_use[&fiber - crowd->first];
    };
    const auto put = [&](JobFiber& fiber) {
        run_round(fiber);
        in_use(fiber).store(0, std::memory_order_relaxed);
        crowd->pool.put(cache, fiber);
    };
    for (u32 step = 0; step < crowd->steps; ++step) {
        random = random * 1664525 + 1013904223;
        const u32 bits = random >> 16;
        if (count < FiberTestCrowd::kHeld && (count == 0 || (bits & 1) != 0)) {
            JobFiber& fiber = crowd->pool.take(cache);
            if (in_use(fiber).exchange(1, std::memory_order_relaxed) != 0) {
                ++crowd->faults;  // two threads have the same fiber
            }
            run_round(fiber);
            held[count++] = &fiber;
        } else {
            JobFiber* fiber = held[--count];
            if ((bits & 2) != 0) {  // another thread puts it back
                fiber = crowd->passed[(bits >> 2) % FiberTestCrowd::kThreads].exchange(fiber);
            }
            if (fiber != nullptr) {
                put(*fiber);
            }
        }
    }
    while (count != 0) {
        put(*held[--count]);
    }
    if (JobFiber* const left = crowd->passed[number].exchange(nullptr); left != nullptr) {
        put(*left);
    }
    crowd->pool.flush(cache);
    self.destroy();
}

void fiber_test_run_crowd(u32 cached, u32 steps)
{
    FiberTestCrowd crowd;
    crowd.steps = steps;
    // Waiting: what the threads hold, less the one that counts as a thread's own, and what
    // is being passed on.
    REQUIRE(crowd.pool.create(
        fiber_test_desc(FiberTestCrowd::kThreads * FiberTestCrowd::kHeld, FiberTestCrowd::kThreads, cached)));
    crowd.in_use = std::make_unique<std::atomic<u32>[]>(crowd.pool.fiber_count());
    FiberCache cache;
    JobFiber& first = crowd.pool.take(cache);  // a new pool hands out its first fiber first
    crowd.first = &first;
    crowd.pool.put(cache, first);
    crowd.pool.flush(cache);

    FiberTestThread threads[FiberTestCrowd::kThreads];
    for (u32 i = 0; i < FiberTestCrowd::kThreads; ++i) {
        threads[i].crowd = &crowd;
        threads[i].number = i;
        REQUIRE(threads[i].thread.create({.entry = &fiber_test_thread, .user_data = &threads[i], .name = "crowd"}));
    }
    for (FiberTestThread& thread : threads) {
        thread.thread.join();
    }
    CHECK(crowd.faults == 0);
    CHECK(crowd.rounds > steps);
    for (std::atomic<JobFiber*>& passed : crowd.passed) {  // passed to a thread that had ended
        if (JobFiber* const fiber = passed.load(); fiber != nullptr) {
            crowd.pool.put(cache, *fiber);
        }
    }
    crowd.pool.flush(cache);
    // Every fiber is back, each once.
    std::vector<JobFiber*> all(crowd.pool.fiber_count());
    for (JobFiber*& fiber : all) {
        fiber = &crowd.pool.take(cache);
    }
    for (JobFiber* fiber : all) {
        crowd.pool.put(cache, *fiber);
    }
    crowd.pool.flush(cache);
    crowd.pool.destroy();
}

}  // namespace

TEST_CASE("fiber pool: many threads take, run, pass on and put back fibers")
{
    fiber_test_run_crowd(4, 20'000);
    fiber_test_run_crowd(0, 20'000);  // everything through the shared list
}

TEST_CASE("fiber pool: when stacks run out, create fails and leaves the pool empty")
{
    const ge::i64 bytes = fiber_test_bytes();
    FiberPool pool;
    FiberPoolDesc desc = fiber_test_desc(8, 1, 0);
#if defined(_WIN32)
    // More than the address space. Not less: Wine keeps a byte for every page of a
    // reservation, and runs out of memory before it refuses one.
    desc.stack_size = usize{1} << 48;
#else
    desc.stack_size = usize{1} << 45;  // a few fit into the address space at most
#endif
    const ge::Result<void> created = pool.create(desc);
    REQUIRE_FALSE(created);
    CHECK(created.error().code == ge::ErrorCode::out_of_memory);
    CHECK(created.error().os_code != 0);
    CHECK(pool.fiber_count() == 0);
    CHECK(fiber_test_bytes() == bytes);

    const ge::Result<void> too_many = pool.create(fiber_test_desc(FiberPool::kMaxFibers, 1, 0));
    REQUIRE_FALSE(too_many);
    CHECK(too_many.error().code == ge::ErrorCode::invalid_argument);

    REQUIRE(pool.create(fiber_test_desc(8, 1, 0)));
    pool.destroy();
}

namespace {

void fiber_test_take_too_many(JobStack stack, usize stack_size)
{
    FiberPool pool;
    static_cast<void>(pool.create({.entry = &fiber_test_main,
                                   .stack = stack,
                                   .stack_size = stack_size,
                                   .waiting = 3,
                                   .threads = 1,
                                   .cached_per_thread = 0}));
    FiberCache cache;
    for (int i = 0; i < 3 + 1 + 1; ++i) {
        static_cast<void>(pool.take(cache));
    }
}

#if GE_ENABLE_ASSERTS

void fiber_test_put_twice()
{
    FiberPool pool;
    static_cast<void>(pool.create(fiber_test_desc(4, 1, 4)));
    FiberCache cache;
    JobFiber& fiber = pool.take(cache);
    pool.put(cache, fiber);
    pool.put(cache, fiber);
}

void fiber_test_wrong_pool()
{
    FiberPool pool;
    FiberPool other;
    static_cast<void>(pool.create(fiber_test_desc(4, 1, 4)));
    static_cast<void>(other.create(fiber_test_desc(4, 1, 4)));
    FiberCache cache;
    other.put(cache, pool.take(cache));
}

void fiber_test_destroy_in_use()
{
    FiberPool pool;
    static_cast<void>(pool.create(fiber_test_desc(4, 1, 4)));
    FiberCache cache;
    static_cast<void>(pool.take(cache));
    pool.destroy();
}

#endif  // GE_ENABLE_ASSERTS

}  // namespace

TEST_CASE("fiber pool: running out is fatal in every configuration and names the pool")
{
    GE_EXPECT_DEATH(fiber_test_take_too_many(JobStack::small, 64 * kFiberTestKiB),
                    "out of small fibers (64 KiB stacks): more than 3 jobs");
    GE_EXPECT_DEATH(fiber_test_take_too_many(JobStack::large, 512 * kFiberTestKiB), "Raise JobsDesc::large_fibers");
}

#if GE_ENABLE_ASSERTS
TEST_CASE("fiber pool: misuse is asserted")
{
    GE_EXPECT_DEATH(fiber_test_put_twice(), "put back twice");
    GE_EXPECT_DEATH(fiber_test_wrong_pool(), "into the wrong pool");
    GE_EXPECT_DEATH(fiber_test_destroy_in_use(), "while a job still ran or waited");
}
#endif  // GE_ENABLE_ASSERTS
