#pragma once

// The job scheduler's state (F6). See ge/jobs/Jobs.h.
//
// So far: the workers and the main thread (F6.2), the fibers they run on (F6.3), and the
// queues and the loop that runs jobs (F6.4). Waiting (F6.5) comes next.
//
//   Scheduler.cpp  initialize() and shutdown()
//   Run.cpp        run(), finding and running jobs, sleeping and waking

#include <atomic>

#include "FiberPool.h"
#include "JobQueue.h"
#include "ge/base/Compiler.h"
#include "ge/base/FiberContext.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Types.h"
#include "ge/os/Fiber.h"
#include "ge/os/Thread.h"

namespace ge::jobs::detail {

// A thread that runs jobs: worker 0 is the main thread, the others are the scheduler's
// own. Each worker's data is written by its own thread, except wake_word.
struct alignas(GE_FALSE_SHARING_SIZE) Worker : NonMovable {
    os::Fiber thread_fiber;  // the thread's own stack, to come back to from job fibers
    os::Thread thread;       // empty for the main thread
    FiberCache small_fibers;
    FiberCache large_fibers;
    u32 index = 0;
    bool takes_background_first = false;  // on an efficiency core: normal and low priority first
    JobFiber* loop_fiber = nullptr;       // runs run_worker(); a large fiber returns to it

    // This thread's jobs, by priority. The main thread's are all stolen, until it can
    // wait (F6.5).
    JobDeque deques[kPriorities];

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
    // Which threads' deques may hold jobs of each priority. A set bit can be out of date:
    // whoever then finds the deque empty clears it. A clear bit never hides a job for
    // longer than another thread needs to put it back (steal_from() in Run.cpp).
    ThreadMask has_jobs[kPriorities];
    // Workers that sleep, or are about to and will look at has_jobs once more. Whoever
    // clears a worker's bit wakes it.
    ThreadMask sleeping;

    std::atomic<bool> stopping{false};
    std::atomic<bool> initialized{false};
};

extern constinit Scheduler g_scheduler;

// The Worker of the running thread, or null if it is not one of the scheduler's. A job
// asks again after everything that can move it to another thread.
[[nodiscard]] inline Worker* current_worker() noexcept
{
    const FiberContext* const context = current_fiber_context();
    return context != nullptr ? static_cast<Worker*>(context->job_worker) : nullptr;
}

// A worker's loop, on the fiber self: runs jobs, and sleeps while there are none. Returns
// after shutdown() set stopping, once no queue has a job left.
void run_worker(Worker& worker, JobFiber& self) noexcept;

// The entry of the large fibers. message is the JobSlot to run.
void large_fiber_main(void* user_data, void* message);

}  // namespace ge::jobs::detail
