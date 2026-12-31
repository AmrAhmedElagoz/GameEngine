#pragma once

// The job scheduler's state (F6). See ge/jobs/Jobs.h.
//
// So far: the workers and the main thread (F6.2), and the fibers they run on (F6.3).
// The workers sleep until shutdown(); the queues (F6.4) and waiting (F6.5) come next.

#include <atomic>

#include "FiberPool.h"
#include "ge/base/Compiler.h"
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
    bool takes_background_first = false;  // on an efficiency core: normal and low priority first (F6.4)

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

    std::atomic<bool> stopping{false};
    std::atomic<bool> initialized{false};
};

}  // namespace ge::jobs::detail
