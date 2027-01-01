#pragma once

// The fibers that jobs run on (F6.3), created at startup and reused. The scheduler has
// one pool per JobStack, because a stack's size is fixed when it is created.
//
//   FiberPool pool;
//   Result<void> created = pool.create({.entry = &loop, .waiting = 128, .threads = 16});
//   JobFiber& fiber = pool.take(cache);                       // never fails: see below
//   os::switch_fiber(self.fiber, fiber.fiber, message);
//   ...                                                       // later, on any thread:
//   pool.put(cache, fiber);
//
// How many fibers. Each thread always runs on one of its own, and a waiting job keeps
// its fiber until it goes on. create() therefore adds a fiber per thread to the number
// asked for, so that number is how many jobs can wait at once, on 4 cores as on 64.
// One more is a fatal error that names the pool.
//
// Free fibers are kept in two places:
//   - Each thread's FiberCache, which only that thread touches: a few plain
//     instructions. The fiber put back last is taken first, because its stack is still
//     in the thread's CPU cache.
//   - The shared list, for a thread whose cache is empty or full: a stack of fiber
//     numbers without a lock. Its head packs a tag that changes on every take, the
//     number of free fibers and the first one, in one 64-bit word; the tag has the same
//     job as SharedPool's (ge/base/SharedPool.h).
// A fiber in one thread's cache is out of reach for the others, so create() also adds
// what the caches can hold. No thread ever runs out because another one keeps spares.
//
// Rule: put a fiber back only once the switch away from it has finished, that is, from
// the code that was switched to (ge/os/Fiber.h).

#include <atomic>

#include "Waiter.h"
#include "ge/base/Assert.h"
#include "ge/base/Compiler.h"
#include "ge/base/FiberContext.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Result.h"
#include "ge/base/StackAlloc.h"
#include "ge/base/Types.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Fiber.h"

namespace ge::jobs::detail {

struct JobSlot;

// Stack that every fiber has on top of what its jobs were promised. wait() runs a job
// inline only while the fiber is still within it (R33), so that job, too, finds all of its
// own; it also limits how deep such jobs nest. Only pages that are used take memory.
inline constexpr usize kInlineStack = 16 * usize{1024};

// Aligned to 128 bytes because neighbors run on different threads.
struct alignas(GE_FALSE_SHARING_SIZE) JobFiber : NonMovable {
    os::Fiber fiber;
    // For the code on this fiber (F6.8): a job's own memory tag, log prefix and scratch arena,
    // and the order of its messages. What belongs to the thread is set on every switch
    // (enter_context() in Scheduler.h).
    FiberContext context;
    // No memory before its first block (F6.9). From then on the fiber keeps up to 1 MiB of it:
    // giving it back after every job would cost more than the job.
    StackArena scratch{MemoryTag::jobs};
    // The next free fiber's number while this one is free. Atomic because a slow
    // thread may still read it after another one took the fiber (FiberPool::take_shared).
    std::atomic<u32> next_free{0};
    JobStack stack = JobStack::small;  // which pool it goes back to
    // A main-thread job runs on it, perhaps below an inline one: only the main thread may go
    // on with it (F6.7).
    bool on_main = false;

    // For wait() (F6.5).
    const void* inline_limit = nullptr;  // no job runs inline with the stack below this
    const JobSlot* job = nullptr;        // the job that runs on this fiber
    Waiter waiter;                       // while the job is parked

    JobFiber() noexcept { context.scratch_allocator = &scratch; }
};

struct FiberPoolDesc {
    os::FiberEntry entry = nullptr;  // required; user_data is the JobFiber
    JobStack stack = JobStack::small;
    usize stack_size = 64 * usize{1024};  // as os::FiberDesc; create() adds kInlineStack
    u32 waiting = 0;                      // how many of its jobs can wait at once
    u32 threads = 1;                      // workers and the main thread
    u32 cached_per_thread = 0;            // free fibers a FiberCache keeps at most
};

// A thread's own free fibers of one pool.
struct FiberCache {
    static constexpr u32 kEmpty = 0xffff;

    u32 first = kEmpty;
    u32 count = 0;
};

class FiberPool : NonMovable {
public:
    // The most fibers in one pool: their numbers have 16 bits, and one means none.
    static constexpr u32 kMaxFibers = 0xffff;

    constexpr FiberPool() noexcept = default;

    // Creates the fibers, all of them suspended at entry. Fails with out_of_memory and
    // the OS's code, or invalid_argument for more than kMaxFibers; the pool is then
    // empty.
    //
    // This and the other functions defined in FiberPool.cpp are exported for the unit
    // test only: in the shared build it could not call them otherwise.
    GE_JOBS_API Result<void> create(const FiberPoolDesc& desc) noexcept;

    // Fibers that are not in the shared list: those in use, and those in a FiberCache. Exact
    // only while no other thread takes or puts one.
    [[nodiscard]] u32 fibers_away() const noexcept
    {
        return m_fiber_count - free_of(m_free.load(std::memory_order_acquire));
    }

    // Frees the fibers and their stacks. All must be back in the shared list: put back
    // and flushed. Does nothing if the pool is empty.
    GE_JOBS_API void destroy() noexcept;

    // A free fiber, suspended at entry or where it was when it was put back.
    [[nodiscard]] JobFiber& take(FiberCache& cache) noexcept
    {
        u32 index = cache.first;
        if (index != FiberCache::kEmpty) [[likely]] {
            cache.first = m_fibers[index].next_free.load(std::memory_order_relaxed);
            --cache.count;
        } else {
            index = take_shared();
        }
        JobFiber& fiber = m_fibers[index];
#if GE_ENABLE_ASSERTS
        fiber.next_free.store(kInUse, std::memory_order_relaxed);
#endif
        return fiber;
    }

    // Makes sure that the cache has room for one more fiber. A thread that is about to go
    // on with a waiting fiber calls this, because for a moment it holds one fiber more than
    // create() counts on: its own, which it can put back only after the switch.
    void make_room(FiberCache& cache) noexcept
    {
        if (cache.count != 0 && cache.count == m_cached_per_thread) {
            spill(cache, m_cached_per_thread / 2);
        }
    }

    // On any thread, with that thread's cache.
    void put(FiberCache& cache, JobFiber& fiber) noexcept
    {
        const auto index = static_cast<u32>(&fiber - m_fibers);
        GE_ASSERT(index < m_fiber_count, "a fiber was put back into the wrong pool");
#if GE_ENABLE_ASSERTS
        GE_ASSERT(fiber.next_free.load(std::memory_order_relaxed) == kInUse, "a fiber was put back twice");
#endif
        fiber.next_free.store(cache.first, std::memory_order_relaxed);
        cache.first = index;
        if (++cache.count > m_cached_per_thread) {
            spill(cache, m_cached_per_thread / 2);
        }
    }

    // Moves the cache's fibers to the shared list, before the thread ends.
    void flush(FiberCache& cache) noexcept
    {
        if (cache.count != 0) {
            spill(cache, 0);
        }
    }

    // peak: the smallest FiberPoolDesc::waiting with which the run so far would have
    // had enough fibers. Always 0 in Shipping.
    [[nodiscard]] GE_JOBS_API HighWaterMark high_water_mark() const noexcept;

    [[nodiscard]] u32 fiber_count() const noexcept { return m_fiber_count; }
    [[nodiscard]] JobFiber& fiber(u32 index) const noexcept { return m_fibers[index]; }

private:
    static constexpr u32 kInUse = 0xffff'ffff;  // Debug, Development: next_free of a fiber in use

    // The shared list's head: tag << 32 | free fibers << 16 | first free fiber.
    static constexpr u64 kOneTag = u64{1} << 32;
    static constexpr u64 kOneFree = u64{1} << 16;
    [[nodiscard]] static constexpr u32 first_of(u64 head) noexcept { return static_cast<u32>(head & 0xffff); }
    [[nodiscard]] static constexpr u32 free_of(u64 head) noexcept { return static_cast<u32>(head >> 16 & 0xffff); }

    [[nodiscard]] GE_JOBS_API u32 take_shared() noexcept;
    // Keeps the keep fibers that were put back last and moves the others to the shared list.
    GE_JOBS_API void spill(FiberCache& cache, u32 keep) noexcept;
    [[noreturn]] void out_of_fibers() const noexcept;

    // Constant between create() and destroy().
    JobFiber* m_fibers = nullptr;
    u32 m_fiber_count = 0;
    u32 m_cached_per_thread = 0;
    u32 m_waiting = 0;
    usize m_stack_size = 0;

    alignas(GE_FALSE_SHARING_SIZE) std::atomic<u64> m_free{FiberCache::kEmpty};
    // The fewest free fibers the shared list ever had. On the head's cache line, which
    // take_shared() has just written.
    std::atomic<u32> m_fewest_free{0};
};

}  // namespace ge::jobs::detail
