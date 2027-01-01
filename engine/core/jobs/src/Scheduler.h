#pragma once

// The job scheduler's state (F6). See ge/jobs/Jobs.h.
//
// In it: the workers and the main thread (F6.2), the fibers they run on (F6.3), the
// queues and the loop that runs jobs (F6.4), waiting (F6.5), idle threads (F6.6),
// main-thread jobs (F6.7), a context per fiber and Mutex (F6.8), scratch memory (F6.9),
// threads that are not the scheduler's (F6.10), the frame task graph (F6.11), what it tells
// about itself (F6.12), and a shutdown that waits for jobs that wait (F6.13).
//
//   Scheduler.cpp  initialize() and shutdown()
//   Run.cpp        run(), finding and running jobs, spinning, sleeping and waking
//   Wait.cpp       counters, wait(), switching between fibers, Mutex, parallel_for()
//   TaskGraph.cpp  the stages of a frame
//   Instrument.cpp statistics, the profiler's job events, the watchdog
//
// Which fiber runs what. Every thread that runs jobs is in run_worker(), on a small
// fiber, and small jobs run on that same stack. When one of them waits, its fiber keeps
// job and loop, and the thread goes on in the loop of another small fiber. When the job
// can go on, some thread gives up its own fiber for that one, and with it the loop below
// the job. A large job has a fiber to itself; the loop that started it, or that goes on
// with it, waits on its small fiber until the job returns or waits.

#include <atomic>
#include <chrono>
#if defined(_MSC_VER) && !defined(__clang__)
#    include <intrin.h>
#endif

#include "FiberPool.h"
#include "Instrument.h"
#include "JobQueue.h"
#include "Waiter.h"
#include "ge/base/Assert.h"
#include "ge/base/Compiler.h"
#include "ge/base/FiberContext.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Profile.h"
#include "ge/base/Types.h"
#include "ge/os/Fiber.h"
#include "ge/os/Thread.h"

namespace ge::jobs::detail {

// The order in which a thread looks for jobs: Worker::search_order picks the row, and
// Worker::search_count says how many of its priorities the thread takes at all.
inline constexpr u8 kSearchOrder[2][kPriorities] = {
    {static_cast<u8>(Priority::high), static_cast<u8>(Priority::normal), static_cast<u8>(Priority::low)},
    {static_cast<u8>(Priority::normal), static_cast<u8>(Priority::low), static_cast<u8>(Priority::high)},
};

// How long a thread without jobs looks for new ones before it sleeps. A sleeping thread
// takes 1 to 100 us to wake, the longer it slept the more; one that spins starts a job
// after 0.3 us. Measured (jobs/KT.md, 2027-01-01): shorter spins miss the gaps between a
// frame's loops, and longer ones only cost power (1.6 % of the machine at 60 Hz).
inline constexpr u64 kSpinNanoseconds = 200'000;

// Free small fibers that each thread keeps for itself. Measured (jobs/KT.md, 2026-12-31):
// when every thread takes and frees fibers all the time, 4 cost a tenth of none; with a
// microsecond of work in between, 8 are no faster than 4.
inline constexpr u32 kCachedSmallFibers = 4;
static_assert(kMaxFibers + (kMaxWorkers + 1) * (1 + kCachedSmallFibers) <= FiberPool::kMaxFibers);

// How often in a row shutdown() waits Scheduler::shutdown_wait_ns for a job that waits, before
// it gives up. Short waits and not one long one: a clock can run on while the computer sleeps.
inline constexpr u32 kShutdownWaits = 10;

// std::chrono until os has its clock (F5.9).
[[nodiscard]] inline u64 now_ns() noexcept
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

// A thread that runs jobs: worker 0 is the main thread, the others are the scheduler's
// own. Each worker's data is written by its own thread, except wake_word.
struct alignas(GE_FALSE_SHARING_SIZE) Worker : NonMovable {
    os::Fiber thread_fiber;  // the thread's own stack, to come back to from job fibers
    os::Thread thread;       // empty for the main thread
    FiberCache small_fibers;
    FiberCache large_fibers;
    // The thread's own context, for its own stack, and what of it every fiber gets that runs
    // on this thread.
    FiberContext* thread_context = nullptr;
    ge::detail::MemoryCounters* memory_counters = nullptr;
    ge::detail::FrameArenaHot* frame_arena = nullptr;
    u32 index = 0;
    bool takes_background_first = false;  // on an efficiency core: normal and low priority first
    u8 search_order = 0;
    // The main thread takes no low-priority jobs: it could not go on with the frame before
    // a long one ends.
    u8 search_count = kPriorities;

    JobFiber* running = nullptr;     // the fiber this thread is on; null: its own stack
    JobFiber* loop_fiber = nullptr;  // the small one that runs run_worker()

    // The main thread's own code, when it waits. ready ends run_worker().
    Waiter waiter;
    const void* inline_limit = nullptr;   // as JobFiber's, for the main thread's own stack
    const JobSlot* inline_job = nullptr;  // the job that wait() runs on that stack
    // run_main_jobs(): how many jobs of main_jobs run_worker() still takes, though ready is set.
    u32 main_jobs_left = 0;
    bool in_frame = false;  // the main thread's own code is in TaskGraph::run_frame()

    WorkerCounters counters;
    u64 numbered_jobs = 0;  // JobZone

    JobDeque deques[kPriorities];  // this thread's jobs, by priority

    // What the thread sleeps on. One per worker, so that a wake can pick the worker
    // (F6.1 review). Changed before every wake; written by other threads.
    alignas(GE_FALSE_SHARING_SIZE) std::atomic<u32> wake_word{0};
};

struct Scheduler {
    // Set by initialize() before the threads start, and constant until they are joined.
    Worker* workers = nullptr;  // worker_count + 1: the main thread first
    u32 worker_count = 0;       // without the main thread
    u32 main_thread_id = 0;

    FiberPool small_fibers;
    FiberPool large_fibers;

    u64* slots = nullptr;  // the memory of all queues
    u32 queue_capacity = 0;
    u32 mask_words = 0;  // how many of ThreadMask's words the threads need

    InjectionQueue injected[kPriorities];
    // Main-thread jobs, and those among them that waited and can go on. Any thread adds, only
    // the main thread takes, before all other jobs: nobody else can run these.
    InjectionQueue main_jobs;
    // Which threads' deques may hold jobs of each priority. A set bit can be out of date:
    // whoever then finds the deque empty clears it. A clear bit never hides a job for
    // longer than another thread needs to put it back (steal_from() in Run.cpp).
    ThreadMask has_jobs[kPriorities];
    // Threads that spin: each one only watches its own bit. Whoever clears it has given the
    // thread a job to look for, without a system call. One word for 64 threads, so a loop
    // starts all of them with one write.
    ThreadMask spinning;
    // Threads that sleep, or are about to and will look at has_jobs once more. Whoever
    // clears a thread's bit wakes it. No thread is in both masks.
    ThreadMask sleeping;

    // Constant, but for the unit tests: they set it before initialize().
    u64 spin_ns = kSpinNanoseconds;
    u64 shutdown_wait_ns = 1'000'000'000;
#if GE_ENABLE_ASSERTS
    Watchdog watchdog;
#endif
    // MemoryTag::jobs before initialize(): shutdown() has to bring it back to that.
    i64 memory_before = 0;
    // For worker_stats(): when initialize() was called, and how long a tick is, once measured.
    ClockPair started;
    std::atomic<f64> ns_per_tick{0.0};

    std::atomic<bool> stopping{false};
    std::atomic<bool> initialized{false};

    // How many calls of threads that are not the scheduler's are under way (OutsideCall).
    alignas(GE_FALSE_SHARING_SIZE) std::atomic<u32> outside_calls{0};
};

// Exported for the unit tests only.
GE_JOBS_API extern constinit Scheduler g_scheduler;

// The Worker of the running thread, or null if it is not one of the scheduler's. A job
// asks again after everything that can move it to another thread.
[[nodiscard]] inline Worker* current_worker() noexcept
{
    const FiberContext* const context = current_fiber_context();
    return context != nullptr ? static_cast<Worker*>(context->job_worker) : nullptr;
}

// Around every part of a call that uses the scheduler after it has let somebody else go on:
// a done(), run() or unlock() still wakes threads when the main thread may already be in
// shutdown(), which joins the workers, but not the I/O thread. It begins before the write
// that lets them go on, so shutdown() sees it. Never around a sleep: that would hold up
// shutdown().
class OutsideCall : NonMovable {
public:
    explicit OutsideCall(const Worker* caller) noexcept : m_outside(caller == nullptr)
    {
        if (m_outside) {
            g_scheduler.outside_calls.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ~OutsideCall()
    {
        if (m_outside) {
            g_scheduler.outside_calls.fetch_sub(1, std::memory_order_release);
        }
    }

private:
    bool m_outside;
};

// In everything that touches another thread's Worker: a missing OutsideCall shows at once,
// and not in the one run in which shutdown() comes at the wrong moment.
inline void check_scheduler_stays() noexcept
{
    GE_ASSERT(current_worker() != nullptr || g_scheduler.outside_calls.load(std::memory_order_relaxed) != 0,
              "a thread that is not the scheduler's wakes another one without an OutsideCall");
}

// --- Run.cpp ------------------------------------------------------------------------------

// The entries of the fibers. message is a Handover.
void small_fiber_main(void* user_data, void* message);
void large_fiber_main(void* user_data, void* message);

// Queues count copies of a job, on this thread's own queue if it has one, without waking
// anybody.
void push_copies(const JobSlot& job, u32 count) noexcept;

// Queues a main-thread job, or one that can go on, and has the main thread look for it if it
// is idle.
void push_on_main(const JobSlot& job) noexcept;

// Has up to count idle threads look for jobs: those that spin first, then sleeping ones.
void wake(Scheduler& scheduler, u32 count) noexcept;
void wake_if_asleep(Scheduler& scheduler, Worker& worker) noexcept;

// Runs the main thread's loop on a job fiber until it returns (run_worker() in Run.cpp).
void run_loop_on_main() noexcept;

// True if the main thread would find a job. Not in its own queues, where only it adds any.
[[nodiscard]] bool main_may_find_job(const Scheduler& scheduler) noexcept;

// For shutdown(), on the main thread's own stack: sleeps until there may be a job for it.
// False if there was none for kShutdownWaits waits. Exported for the unit tests only.
[[nodiscard]] GE_JOBS_API bool wait_for_last_job(Scheduler& scheduler) noexcept;

// True if any thread but except may have a job of this priority in its queue, or the
// injection queue has one.
[[nodiscard]] bool may_have_jobs(const Scheduler& scheduler, u32 priority, u32 except) noexcept;

// A job's own tag and prefix. Scopes put back what they found, so a fiber has none of them
// left when a job ends, and there is nothing to reset.
[[nodiscard]] inline bool is_clean(const FiberContext& context) noexcept
{
    return context.memory_tag == kMemoryTagUnknown && context.log.prefix == nullptr;
}

// The end of a job that has returned. Its scratch memory is free by then: nobody who waited
// for the job may find it still readable by luck. looks_next: as in wake_waiters().
inline void finish_job(const JobSlot& job, bool looks_next) noexcept
{
    GE_ASSERT(is_clean(*current_fiber_context()), "a job ended with a MemoryTagScope or LogPrefixScope open");
    if (Counter* const counter = job.counter(); counter != nullptr) {
        finish(*counter, 1, looks_next);
    }
}

// Runs a job that has the fiber self to itself, unlike those that wait() runs.
inline void call_and_finish(JobFiber& self, const JobSlot& job)
{
    const JobZone zone(job);
    job.call();
    self.scratch.reset();
    finish_job(job, true);
}

// --- Wait.cpp -----------------------------------------------------------------------------

// What a fiber leaves to the code it switches to, because it cannot do it itself before
// it is off its stack. Passed as os::switch_fiber()'s message.
struct Handover {
    JobFiber* fiber = nullptr;     // the one that switched away; null: nothing to do
    Counter* counter = nullptr;    // park it there, or
    Mutex* mutex = nullptr;        // there; neither: put it back into its pool
    bool first = false;            // on the mutex's list: before all others
    const JobSlot* job = nullptr;  // for a large fiber: the job to run
#if GE_ENABLE_ASSERTS
    u64 site = 0;  // WaitNote::site
#endif
};

// Makes to's context the current one of this thread, just before the switch to it.
GE_FORCEINLINE void enter_context(Worker& worker, JobFiber& to) noexcept
{
    FiberContext& context = to.context;
    context.memory_counters = worker.memory_counters;
    context.frame_arena = worker.frame_arena;
    context.job_worker = &worker;
    GE_PROFILE_FIBER_SWITCH(context);
    set_current_fiber_context(&context);
}

// Every switch from job fibers and to them. Returns when from is resumed, for a job on any
// thread: worker is out of date then.
void switch_to(Worker& worker, os::Fiber& from, JobFiber& to, Handover& handover) noexcept;

// The first thing to do after every switch, with the message it received.
void finish_switch(void* message) noexcept;

// Where the function that this is in returns to.
[[nodiscard]] GE_FORCEINLINE u64 return_address() noexcept
{
#if defined(_MSC_VER) && !defined(__clang__)
    return reinterpret_cast<u64>(_ReturnAddress());
#else
    return reinterpret_cast<u64>(__builtin_return_address(0));
#endif
}

// About where the caller's stack pointer is. Not the address of a local variable: under
// ASan that can be elsewhere.
[[nodiscard]] GE_FORCEINLINE const void* stack_position() noexcept
{
#if defined(_MSC_VER) && !defined(__clang__)
    return _AddressOfReturnAddress();
#else
    return __builtin_frame_address(0);
#endif
}

}  // namespace ge::jobs::detail
