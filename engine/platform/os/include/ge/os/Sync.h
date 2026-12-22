#pragma once

// Locks and signals between threads (F5.7).
//
//   ge::os::Mutex mutex;
//   { ge::os::ScopedLock lock(mutex); ... }      // unlocks at the end of the scope
//
// | Type              | Use it for                                                   |
// | Mutex             | the default                                                  |
// | SpinLock          | a few instructions, never a call that can block              |
// | RWLock            | long reads, rare writes; a Mutex is faster for short ones    |
// | ConditionVariable | waiting until state guarded by a Mutex changes               |
// | Semaphore         | counting: N items ready, N slots free                        |
//
// Rules
//   - These block the thread, not the fiber. Never hold a lock across jobs::wait():
//     another job on the same worker may want the same lock, and the worker would
//     wait for itself. Jobs that need to wait use jobs::Mutex (F6.8).
//   - The thread that locks is the one that unlocks. No lock is recursive: locking
//     twice on one thread hangs.
//   - Nothing here is fair. A running thread may take a lock before one that has
//     been waiting longer.
//
// All of them are 4 or 8 bytes, need no setup or cleanup, and work as constinit
// globals. They are built on the futex (ge/os/Futex.h), the same way on both OSes,
// with one exception: on Windows, Mutex is an SRWLOCK, which was faster there when
// threads compete. Their uncontended path is inlined and makes no call, except for
// Mutex on Windows. None is aligned to a cache line: put a hot lock next to the data
// it guards, on a line of its own.

#include <atomic>

#include "ge/base/Compiler.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Types.h"
#include "ge/os/Futex.h"
#include "ge/os/api.h"

namespace ge::os {

#if defined(_WIN32)

// An SRWLOCK. Used on Windows because our own lock lost to it there whenever threads
// compete (tests/performance/os/lock_benchmark.cpp, in CI): SRWLOCK lets the thread
// that unlocks take the lock again at once, so a busy lock rarely changes hands.
class Mutex : NonMovable {
public:
    constexpr Mutex() noexcept = default;

    GE_OS_API void lock() noexcept;
    [[nodiscard]] GE_OS_API bool try_lock() noexcept;
    // The next owner may destroy the mutex as soon as this has released it.
    GE_OS_API void unlock() noexcept;

private:
    void* m_lock = nullptr;  // the SRWLOCK: one pointer, zero when free
};

#else

// Spins briefly when contended, then sleeps.
class Mutex : NonMovable {
public:
    constexpr Mutex() noexcept = default;

    void lock() noexcept
    {
        if (GE_UNLIKELY(!try_lock())) {
            lock_contended();
        }
    }

    [[nodiscard]] bool try_lock() noexcept
    {
        u32 expected = kUnlocked;
        return m_state.compare_exchange_strong(expected, kLocked, std::memory_order_acquire,
                                               std::memory_order_relaxed);
    }

    // Once this has released the lock it never reads the mutex again, so the next
    // owner may destroy it.
    void unlock() noexcept
    {
        if (GE_UNLIKELY(m_state.exchange(kUnlocked, std::memory_order_release) == kContended)) {
            futex_wake(m_state, 1);
        }
    }

private:
    static constexpr u32 kUnlocked = 0;
    static constexpr u32 kLocked = 1;
    static constexpr u32 kContended = 2;  // locked, and a thread may be asleep

    GE_NOINLINE GE_OS_API void lock_contended() noexcept;

    std::atomic<u32> m_state{kUnlocked};
};

#endif

// Cheaper to unlock than a Mutex (a plain store), but a waiter keeps its CPU busy. It
// backs off with the CPU's pause instruction up to a limit, then yields between tries,
// in case the owner is not running. Never use it between threads of different
// priority: the waiter can keep the owner from running.
class SpinLock : NonMovable {
public:
    constexpr SpinLock() noexcept = default;

    void lock() noexcept
    {
        if (GE_UNLIKELY(!try_lock())) {
            lock_contended();
        }
    }

    [[nodiscard]] bool try_lock() noexcept { return m_locked.exchange(1, std::memory_order_acquire) == 0; }

    void unlock() noexcept { m_locked.store(0, std::memory_order_release); }

private:
    GE_NOINLINE GE_OS_API void lock_contended() noexcept;

    std::atomic<u32> m_locked{0};
};

// Many readers or one writer. Waiting writers go before readers that come after them, so
// a thread that already holds a shared lock must not take it again: with a writer waiting
// in between, both would hang. It also means that writers who never stop can keep readers
// out. Must outlive every unlock call, unlike a Mutex.
class RWLock : NonMovable {
public:
    constexpr RWLock() noexcept = default;

    GE_OS_API void lock() noexcept;
    [[nodiscard]] GE_OS_API bool try_lock() noexcept;
    GE_OS_API void unlock() noexcept;

    GE_OS_API void lock_shared() noexcept;
    [[nodiscard]] GE_OS_API bool try_lock_shared() noexcept;
    GE_OS_API void unlock_shared() noexcept;

private:
    void wake_next(u32 state) noexcept;

    std::atomic<u32> m_state{0};          // who is inside, and who waits
    std::atomic<u32> m_writer_signal{0};  // what waiting writers sleep on
};

// Locks for the length of a scope: Mutex, SpinLock, or RWLock for writing.
template <class Lock>
class ScopedLock : NonMovable {
public:
    [[nodiscard]] explicit ScopedLock(Lock& lock) noexcept : m_lock(lock) { m_lock.lock(); }
    ~ScopedLock() { m_lock.unlock(); }

private:
    Lock& m_lock;
};

// The same, for reading under an RWLock.
class ScopedSharedLock : NonMovable {
public:
    [[nodiscard]] explicit ScopedSharedLock(RWLock& lock) noexcept : m_lock(lock) { m_lock.lock_shared(); }
    ~ScopedSharedLock() { m_lock.unlock_shared(); }

private:
    RWLock& m_lock;
};

//   ge::os::ScopedLock lock(mutex);
//   while (queue_is_empty()) { has_items.wait(mutex); }
//
// Change the guarded state while holding the mutex; notify while holding it or after.
// Otherwise a notify can be lost. Notifying costs one load if nobody waits.
class ConditionVariable : NonMovable {
public:
    constexpr ConditionVariable() noexcept = default;

    // Unlocks mutex, sleeps until notified, and locks it again. Can also return
    // without a notify: always wait in a loop that checks the state. One
    // ConditionVariable is always used with the same mutex.
    GE_OS_API void wait(Mutex& mutex) noexcept;

    // The same with a time limit, as coarse as futex_wait_for()'s. Returns false if the
    // time ran out. The mutex is locked again either way.
    GE_OS_API bool wait_for(Mutex& mutex, u64 timeout_ns) noexcept;

    void notify_one() noexcept
    {
        if (has_waiters()) {
            m_sequence.fetch_add(1, std::memory_order_relaxed);
            futex_wake(m_sequence, 1);
        }
    }

    void notify_all() noexcept
    {
        if (has_waiters()) {
            m_sequence.fetch_add(1, std::memory_order_relaxed);
            futex_wake_all(m_sequence);
        }
    }

private:
    // Relaxed is enough: a waiter counts itself while it holds the mutex, so whoever
    // locks the mutex after it, to change the state, sees the count.
    [[nodiscard]] bool has_waiters() const noexcept { return m_waiters.load(std::memory_order_relaxed) != 0; }

    std::atomic<u32> m_sequence{0};  // changes with every notify; waiters sleep on it
    std::atomic<u32> m_waiters{0};
};

// A count that never goes below zero. Any thread may release, and a release makes what
// that thread wrote before it visible to the thread that acquires. Must outlive every
// release() call, not only the acquire() that it wakes.
class Semaphore : NonMovable {
public:
    constexpr explicit Semaphore(u32 initial_count = 0) noexcept : m_count(initial_count) {}

    // Takes one, waiting until there is one. Spins briefly, then sleeps.
    GE_OS_API void acquire() noexcept;
    [[nodiscard]] GE_OS_API bool try_acquire() noexcept;
    // False if the time ran out; as coarse as futex_wait_for()'s limit.
    [[nodiscard]] GE_OS_API bool try_acquire_for(u64 timeout_ns) noexcept;

    // Adds count and wakes up to that many waiting threads.
    GE_OS_API void release(u32 count = 1) noexcept;

private:
    std::atomic<u32> m_count;
    std::atomic<u32> m_waiters{0};
};

}  // namespace ge::os
