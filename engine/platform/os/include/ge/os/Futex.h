#pragma once

// Futex: sleep until a 32-bit value changes (F5.7).
//
// The lowest-level way to block a thread, and what the job system's idle workers
// sleep on (F6.6). Locks, condition variables and semaphores are in ge/os/Sync.h;
// prefer those unless you need the value itself.
//
//   std::atomic<ge::u32> ready{0};
//   // waiting thread
//   while (ready.load(std::memory_order_acquire) == 0) { ge::os::futex_wait(ready, 0); }
//   // waking thread
//   ready.store(1, std::memory_order_release);
//   ge::os::futex_wake_all(ready);
//
// Rules
//   - Change the value first, then wake. A wake without a change can be lost: it
//     does nothing for a thread that has read the value but is not asleep yet.
//   - Every wait can return early, with the value unchanged. Always wait in a loop
//     that checks the value again.
//   - The calls order no memory. Use acquire and release on the value itself.
//   - A wait blocks the thread, not the fiber: in a job it stops the whole worker.
//     Jobs wait with jobs::wait().
//   - Waking is a system call on Linux even when nobody waits. On hot paths, count
//     the waiting threads and wake only if there are any; the example
//     (tests/build/api_draft/threads_example.cpp) shows how to do it safely.
//
// Implemented with futex (process-private) on Linux and WaitOnAddress on Windows.
// Both compare the value and go to sleep as one step, so no wake is lost in between.

#include <atomic>

#include "ge/base/Types.h"
#include "ge/os/api.h"

namespace ge::os {

// Sleeps if value still equals expected; returns at once if it does not.
GE_OS_API void futex_wait(const std::atomic<u32>& value, u32 expected) noexcept;

// The same with a time limit. Returns false only if the time ran out, and never
// before. The limit is coarse: Windows rounds it up to whole milliseconds and wakes
// on a timer tick, which can be 16 ms apart, so it can run late. For precise waits,
// see F5.9.
GE_OS_API bool futex_wait_for(const std::atomic<u32>& value, u32 expected, u64 timeout_ns) noexcept;

// Wakes up to count of the threads waiting on value. Uses only the address and never
// reads the value, so it is fine if a waiter has already seen the change and freed
// the memory; at worst, someone who waits on a reused address wakes early.
GE_OS_API void futex_wake(const std::atomic<u32>& value, u32 count) noexcept;
GE_OS_API void futex_wake_all(const std::atomic<u32>& value) noexcept;

static_assert(sizeof(std::atomic<u32>) == sizeof(u32) && std::atomic<u32>::is_always_lock_free,
              "the OS waits on the plain 32-bit value");

}  // namespace ge::os
