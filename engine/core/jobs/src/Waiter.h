#pragma once

// Who waits for a Counter (F6.5) or a Mutex (F6.8). See ge/jobs/Jobs.h; the code is in
// Wait.cpp.
//
// A Counter's one atomic word holds three things:
//
//   bits 0-29  the count
//   bit 30     locked: somebody is reading or changing the list of waiters
//   bit 31     has waiters: the list is not empty, or is about to be
//
// They share a word so that a done() learns all it has to know from its own decrement. If
// that brought the count to 0, and there is a waiter, and nobody holds the lock, the
// waiters are its to wake, and until then the counter stays. In every other case it must
// not touch the counter again, not even to read it: whoever sees the 0, the lock's holder
// too, may let a waiter return that destroys it.

//
// A Mutex's word has a bit for the lock itself, and the same two bits for its list. Whoever
// holds the lock takes the next waiter off the list before giving the lock up, both with one
// write, and never touches the mutex afterwards: the next owner may destroy it. So a list is
// only ever changed while the mutex is locked.

#include <atomic>

#include "ge/base/Types.h"
#include "ge/jobs/Jobs.h"

namespace ge::jobs::detail {

struct JobFiber;
struct Worker;

// For the watchdog (F6.12): what the waiting code waits for, and where. Atomic, because the
// watchdog reads it while the code may go on. Debug and Development.
struct WaitNote {
    std::atomic<const void*> object{nullptr};  // the Counter or Mutex; null: it does not wait
    std::atomic<bool> is_mutex{false};
    std::atomic<u64> function{0};  // the job's; 0: the main thread's own code
    std::atomic<u64> site{0};      // the return address of wait() or lock()
};

// One entry of a counter's or mutex's list: a job's fiber, the main thread's own code, or a thread
// that is not the scheduler's. It lives in the JobFiber, in the Worker or on that thread's
// stack, so there is no pool of them that could run out.
struct Waiter {
    Waiter* next = nullptr;
    // What to do when it can go on. At most one is set; none means a thread that
    // sleeps on ready.
    JobFiber* fiber = nullptr;      // queue it
    Worker* main_thread = nullptr;  // set ready; its loop returns to its own code
    std::atomic<u32> ready{0};
#if GE_ENABLE_ASSERTS
    WaitNote note;
#endif
};

struct CounterAccess {
    static constexpr u32 kCount = Counter::kCountMask;
    static constexpr u32 kLocked = 1U << 30;
    static constexpr u32 kHasWaiters = 1U << 31;
    static_assert((kCount & (kLocked | kHasWaiters)) == 0);

    [[nodiscard]] static std::atomic<u32>& state(Counter& counter) noexcept { return counter.m_state; }
    [[nodiscard]] static Waiter*& waiters(Counter& counter) noexcept { return counter.m_waiters; }
};

struct MutexAccess {
    static constexpr u32 kLocked = Mutex::kLocked;
    static constexpr u32 kListLocked = 2;  // somebody is reading or changing the list
    static constexpr u32 kHasWaiters = 4;  // the list is not empty, or is about to be

    [[nodiscard]] static std::atomic<u32>& state(Mutex& mutex) noexcept { return mutex.m_state; }
    // The list is a ring: this is its last waiter, whose next is the first. So both ends are
    // within reach with one pointer.
    [[nodiscard]] static Waiter* last(Mutex& mutex) noexcept { return static_cast<Waiter*>(mutex.m_waiters); }
    static void set_last(Mutex& mutex, Waiter* waiter) noexcept { mutex.m_waiters = waiter; }
};

// Takes the waiters off a counter and lets them go on. Only for the done() that has just
// brought the count to 0, with waiters there and the lock free.
// looks_next: the caller is a worker's loop, or returns to it, and looks for a job next.
void wake_waiters(Counter& counter, bool looks_next) noexcept;

// Counter::done(), for the scheduler's own use.
inline void finish(Counter& counter, u32 count, bool looks_next) noexcept
{
    // Release, for what the counted work wrote; acquire, for the list of waiters.
    const u32 before = CounterAccess::state(counter).fetch_sub(count, std::memory_order_acq_rel);
    GE_ASSERT((before & CounterAccess::kCount) >= count, "Counter::done() called more often than add()");
    if (before == (count | CounterAccess::kHasWaiters)) [[unlikely]] {
        wake_waiters(counter, looks_next);
    }
}

}  // namespace ge::jobs::detail
