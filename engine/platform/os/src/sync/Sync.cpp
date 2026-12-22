// Locks and signals on the futex, the same on both OSes except for Mutex on Windows
// (F5.7). See ge/os/Sync.h.

#include "ge/os/Sync.h"

#include <chrono>

#include <immintrin.h>

#include "ge/base/Assert.h"
#include "ge/os/Futex.h"
#include "ge/os/Thread.h"

namespace ge::os {
namespace {

// How often a waiter looks again before it sleeps. Short on purpose: spinning longer
// makes a busy lock slower, because the waiters keep taking its cache line from the
// owner (measured in tests/performance/os/lock_benchmark.cpp). A pause is about 40 to
// 140 cycles, depending on the CPU.
constexpr u32 kSpinPauses = 10;

// Reads value until done(value) or the spins run out. Returns the last value read.
template <class Done>
u32 spin_until(const std::atomic<u32>& value, Done done) noexcept
{
    u32 current = value.load(std::memory_order_relaxed);
    for (u32 i = 0; i < kSpinPauses && !done(current); ++i) {
        _mm_pause();
        current = value.load(std::memory_order_relaxed);
    }
    return current;
}

}  // namespace

// --- Mutex ------------------------------------------------------------------------

#if !defined(_WIN32)  // on Windows: src/windows/Mutex.cpp

void Mutex::lock_contended() noexcept
{
    // Stop spinning at kContended too: others are asleep already, so this lock is busy.
    const auto worth_a_try = [](u32 state) { return state != kLocked; };

    if (spin_until(m_state, worth_a_try) == kUnlocked && try_lock()) {
        return;
    }
    // From here on, take the lock as kContended: this thread cannot know whether another
    // one is asleep, so its unlock() must wake. At worst that is one wake too many.
    while (m_state.exchange(kContended, std::memory_order_acquire) != kUnlocked) {
        futex_wait(m_state, kContended);
        spin_until(m_state, worth_a_try);
    }
}

#endif

// --- SpinLock ---------------------------------------------------------------------

void SpinLock::lock_contended() noexcept
{
    constexpr u32 kMostPauses = 32;
    u32 pauses = 1;
    do {
        // Only read while the lock is taken, so that the waiters share its cache line.
        while (m_locked.load(std::memory_order_relaxed) != 0) {
            if (pauses > kMostPauses) {
                this_thread::yield();
                continue;
            }
            for (u32 i = 0; i < pauses; ++i) {
                _mm_pause();
            }
            pauses *= 2;
        }
    } while (!try_lock());
}

// --- RWLock -----------------------------------------------------------------------
// m_state holds everything that decides who may enter:
//   bits 0-14   the readers inside; all ones means a writer is inside
//   bit 15      readers may be asleep, on m_state
//   bits 16-31  how many writers are waiting; they sleep on m_writer_signal
// The writers are counted, not only flagged, so an unlock knows that there really is one
// to wake. It can then wake that one alone, while the count keeps readers out.

namespace {

constexpr u32 kReader = 1;
constexpr u32 kHolders = (u32{1} << 15) - 1;
constexpr u32 kWriter = kHolders;
constexpr u32 kReadersAsleep = u32{1} << 15;
constexpr u32 kWaitingWriter = u32{1} << 16;

constexpr bool is_free(u32 state) noexcept
{
    return (state & kHolders) == 0;
}
constexpr bool has_waiting_writer(u32 state) noexcept
{
    return state >= kWaitingWriter;
}
constexpr bool can_read(u32 state) noexcept
{
    return !has_waiting_writer(state) && (state & kHolders) < kWriter - 1;
}

}  // namespace

bool RWLock::try_lock() noexcept
{
    u32 state = m_state.load(std::memory_order_relaxed);
    while (is_free(state)) {
        if (m_state.compare_exchange_weak(state, state | kWriter, std::memory_order_acquire,
                                          std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

void RWLock::lock() noexcept
{
    if (try_lock()) {
        return;
    }
    m_state.fetch_add(kWaitingWriter, std::memory_order_relaxed);
    for (;;) {
        // The signal is read before the state: an unlock after that changes the signal, and
        // the wait below returns at once.
        const u32 signal = m_writer_signal.load(std::memory_order_acquire);
        u32 state = spin_until(m_state, is_free);
        while (is_free(state)) {
            if (m_state.compare_exchange_weak(state, (state - kWaitingWriter) | kWriter, std::memory_order_acquire,
                                              std::memory_order_relaxed)) {
                return;
            }
        }
        futex_wait(m_writer_signal, signal);
    }
}

bool RWLock::try_lock_shared() noexcept
{
    u32 state = m_state.load(std::memory_order_relaxed);
    while (can_read(state)) {
        if (m_state.compare_exchange_weak(state, state + kReader, std::memory_order_acquire,
                                          std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

void RWLock::lock_shared() noexcept
{
    while (!try_lock_shared()) {
        u32 state = spin_until(m_state, can_read);
        if (can_read(state)) {
            continue;
        }
        if ((state & kReadersAsleep) == 0
            && !m_state.compare_exchange_weak(state, state | kReadersAsleep, std::memory_order_relaxed)) {
            continue;
        }
        futex_wait(m_state, state | kReadersAsleep);
    }
}

// Called by the unlock that left the lock free, with the state it left behind.
void RWLock::wake_next(u32 state) noexcept
{
    if (has_waiting_writer(state)) {
        m_writer_signal.fetch_add(1, std::memory_order_release);
        futex_wake(m_writer_signal, 1);
    } else if ((state & kReadersAsleep) != 0) {
        // A reader that is only about to sleep notices too: the state it expects has changed.
        m_state.fetch_and(~kReadersAsleep, std::memory_order_relaxed);
        futex_wake_all(m_state);
    }
}

void RWLock::unlock() noexcept
{
    const u32 before = m_state.fetch_sub(kWriter, std::memory_order_release);
    GE_ASSERT((before & kHolders) == kWriter, "RWLock::unlock() without lock()");
    wake_next(before - kWriter);
}

void RWLock::unlock_shared() noexcept
{
    const u32 before = m_state.fetch_sub(kReader, std::memory_order_release);
    GE_ASSERT(!is_free(before) && (before & kHolders) != kWriter, "RWLock::unlock_shared() without lock_shared()");
    if (is_free(before - kReader)) {
        wake_next(before - kReader);
    }
}

// --- ConditionVariable -----------------------------------------------------------
// The sequence is read and the waiter counted while the mutex is held. A notify that comes
// after the mutex is released therefore sees the count and changes the sequence, and the
// wait returns.

void ConditionVariable::wait(Mutex& mutex) noexcept
{
    const u32 sequence = m_sequence.load(std::memory_order_relaxed);
    m_waiters.fetch_add(1, std::memory_order_relaxed);
    mutex.unlock();
    futex_wait(m_sequence, sequence);
    m_waiters.fetch_sub(1, std::memory_order_relaxed);
    mutex.lock();
}

bool ConditionVariable::wait_for(Mutex& mutex, u64 timeout_ns) noexcept
{
    const u32 sequence = m_sequence.load(std::memory_order_relaxed);
    m_waiters.fetch_add(1, std::memory_order_relaxed);
    mutex.unlock();
    const bool in_time = futex_wait_for(m_sequence, sequence, timeout_ns);
    m_waiters.fetch_sub(1, std::memory_order_relaxed);
    mutex.lock();
    return in_time;
}

// --- Semaphore --------------------------------------------------------------------
// release() adds first and looks for waiters second; acquire() counts itself as a waiter
// first and looks at the count second (in the futex). All four are sequentially
// consistent, so at least one side sees the other and no wake is lost.

bool Semaphore::try_acquire() noexcept
{
    u32 count = m_count.load(std::memory_order_relaxed);
    while (count != 0) {
        if (m_count.compare_exchange_weak(count, count - 1, std::memory_order_acquire, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

void Semaphore::acquire() noexcept
{
    const auto has_some = [](u32 count) { return count != 0; };

    spin_until(m_count, has_some);
    while (!try_acquire()) {
        m_waiters.fetch_add(1, std::memory_order_seq_cst);
        futex_wait(m_count, 0);
        m_waiters.fetch_sub(1, std::memory_order_seq_cst);
    }
}

bool Semaphore::try_acquire_for(u64 timeout_ns) noexcept
{
    if (try_acquire()) {
        return true;
    }
    // The engine's own clock comes with F5.9.
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start = Clock::now();
    for (;;) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
        if (static_cast<u64>(elapsed) >= timeout_ns) {
            return try_acquire();
        }
        m_waiters.fetch_add(1, std::memory_order_seq_cst);
        futex_wait_for(m_count, 0, timeout_ns - static_cast<u64>(elapsed));
        m_waiters.fetch_sub(1, std::memory_order_seq_cst);
        if (try_acquire()) {
            return true;
        }
    }
}

void Semaphore::release(u32 count) noexcept
{
    const u32 before = m_count.fetch_add(count, std::memory_order_seq_cst);
    GE_ASSERT(before + count >= before, "Semaphore count overflow");
    if (m_waiters.load(std::memory_order_seq_cst) != 0) {
        futex_wake(m_count, count);
    }
}

}  // namespace ge::os
