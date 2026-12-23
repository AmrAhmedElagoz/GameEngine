// F5.7: ge/os/Sync.h. The TSan and ASan builds run these too, and give them most of
// their value: a lock that does not order memory passes on x86 but not under TSan.

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <type_traits>
#include <vector>

#include "ge/os/Sync.h"
#include "ge/os/Thread.h"
#include "ge/test/DeathTest.h"

using ge::u32;
using ge::u64;
using ge::os::ConditionVariable;
using ge::os::Mutex;
using ge::os::RWLock;
using ge::os::ScopedLock;
using ge::os::ScopedSharedLock;
using ge::os::Semaphore;
using ge::os::SpinLock;

// What the header promises: small, and globals without setup or cleanup.
#if defined(_WIN32)
static_assert(sizeof(Mutex) == sizeof(void*));  // an SRWLOCK
#else
static_assert(sizeof(Mutex) == 4);
#endif
static_assert(sizeof(SpinLock) == 4);
static_assert(sizeof(RWLock) == 8 && sizeof(ConditionVariable) == 8 && sizeof(Semaphore) == 8);
static_assert(std::is_trivially_destructible_v<Mutex> && std::is_trivially_destructible_v<SpinLock>
              && std::is_trivially_destructible_v<RWLock> && std::is_trivially_destructible_v<ConditionVariable>
              && std::is_trivially_destructible_v<Semaphore>);

namespace {

constexpr u64 kMillisecond = 1'000'000;
constexpr u32 kThreads = 6;
constexpr u32 kRounds = 20'000;

constinit Mutex g_mutex;
constinit SpinLock g_spin_lock;
constinit RWLock g_rw_lock;
constinit ConditionVariable g_condition;
constinit Semaphore g_semaphore{2};

// Runs body(0) to body(count - 1), each on its own thread.
template <class Body>
void run_threads(u32 count, Body body)
{
    std::vector<std::thread> threads;
    threads.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        threads.emplace_back(body, i);
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
}

template <class Function>
auto on_another_thread(Function function)
{
    decltype(function()) result{};
    std::thread([&] { result = function(); }).join();
    return result;
}

template <class Lock>
void check_exclusive(Lock& lock)
{
    CHECK(lock.try_lock());
    CHECK_FALSE(on_another_thread([&] { return lock.try_lock(); }));
    lock.unlock();

    u64 counter = 0;  // not atomic: the lock guards it
    run_threads(kThreads, [&](u32) {
        for (u32 i = 0; i < kRounds; ++i) {
            ScopedLock guard(lock);
            ++counter;
        }
    });
    CHECK(counter == u64{kThreads} * kRounds);
    CHECK(lock.try_lock());  // free again
    lock.unlock();
}

}  // namespace

TEST_CASE("Mutex, SpinLock and RWLock let one thread in at a time")
{
    SUBCASE("Mutex")
    {
        check_exclusive(g_mutex);
    }
    SUBCASE("SpinLock")
    {
        check_exclusive(g_spin_lock);
    }
    SUBCASE("RWLock")
    {
        check_exclusive(g_rw_lock);
    }
}

TEST_CASE("Mutex: threads that sleep are woken")
{
    Mutex mutex;
    u32 entered = 0;
    mutex.lock();
    std::vector<std::thread> threads;
    threads.reserve(4);
    for (u32 i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            ScopedLock lock(mutex);
            ++entered;
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));  // far longer than they spin
    CHECK(entered == 0);
    mutex.unlock();
    for (std::thread& thread : threads) {
        thread.join();
    }
    CHECK(entered == 4);
}

TEST_CASE("Mutex: the last owner may destroy it")
{
    // unlock() must not touch the mutex once the next owner can have it (ASan, TSan).
    struct Shared {
        Mutex mutex;
        u32 references = 2;
    };
    for (u32 i = 0; i < 2'000; ++i) {
        auto* shared = new Shared;
        run_threads(2, [shared](u32) {
            shared->mutex.lock();
            const bool last = --shared->references == 0;
            shared->mutex.unlock();
            if (last) {
                delete shared;
            }
        });
    }
}

TEST_CASE("RWLock: readers share, writers do not")
{
    RWLock lock;
    lock.lock_shared();
    CHECK(on_another_thread([&] {
        const bool shared = lock.try_lock_shared();
        if (shared) {
            lock.unlock_shared();
        }
        return shared;
    }));
    CHECK_FALSE(on_another_thread([&] { return lock.try_lock(); }));
    lock.unlock_shared();

    lock.lock();
    CHECK_FALSE(on_another_thread([&] { return lock.try_lock_shared(); }));
    lock.unlock();
}

TEST_CASE("RWLock: a waiting writer goes before new readers")
{
    RWLock lock;
    lock.lock_shared();
    std::atomic<bool> written{false};
    std::thread writer([&] {
        ScopedLock guard(lock);
        written.store(true);
    });
    while (lock.try_lock_shared()) {  // until the writer waits
        lock.unlock_shared();
        ge::os::this_thread::yield();
    }
    CHECK_FALSE(written.load());
    std::thread reader([&] {
        ScopedSharedLock guard(lock);
        CHECK(written.load());
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));  // let the reader fall asleep
    lock.unlock_shared();
    writer.join();
    reader.join();
    CHECK(written.load());
}

TEST_CASE("RWLock: readers never see half a write")
{
    for (const u32 write_every : {2u, 16u, 256u}) {
        CAPTURE(write_every);
        RWLock lock;
        u64 first = 0;
        u64 second = 0;
        std::atomic<u32> torn{0};
        run_threads(kThreads, [&](u32) {
            for (u32 i = 0; i < kRounds; ++i) {
                if (i % write_every == 0) {
                    ScopedLock guard(lock);
                    ++first;
                    ++second;
                } else {
                    ScopedSharedLock guard(lock);
                    if (first != second) {
                        torn.fetch_add(1);
                    }
                }
            }
        });
        CHECK(torn.load() == 0);
        CHECK(first == second);
        CHECK(lock.try_lock());  // free again
        lock.unlock();
    }
}

#if GE_ENABLE_ASSERTS
TEST_CASE("RWLock: a wrong unlock asserts")
{
    RWLock lock;
    GE_EXPECT_DEATH(lock.unlock(), "RWLock::unlock() without lock()");
    GE_EXPECT_DEATH(lock.unlock_shared(), "RWLock::unlock_shared() without lock_shared()");
}
#endif

TEST_CASE("ConditionVariable: threads take turns")
{
    constexpr u32 kTurns = 2'000;
    Mutex mutex;
    ConditionVariable changed;
    u32 turn = 0;
    u32 taken = 0;
    run_threads(kThreads, [&](u32 me) {
        for (u32 i = 0; i < kTurns; ++i) {
            ScopedLock lock(mutex);
            while (turn != me) {
                changed.wait(mutex);
            }
            turn = (me + 1) % kThreads;
            ++taken;
            changed.notify_all();
        }
    });
    CHECK(taken == kThreads * kTurns);
}

TEST_CASE("ConditionVariable: notify_one after the unlock loses nothing")
{
    Mutex mutex;
    ConditionVariable has_items;
    u32 items = 0;
    std::atomic<u32> consumed{0};
    run_threads(kThreads, [&](u32 me) {
        for (u32 i = 0; i < kRounds; ++i) {
            if (me % 2 == 0) {
                {
                    ScopedLock lock(mutex);
                    ++items;
                }
                has_items.notify_one();
            } else {
                ScopedLock lock(mutex);
                while (items == 0) {
                    has_items.wait(mutex);
                }
                --items;
                consumed.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });
    CHECK(items == 0);
    CHECK(consumed.load() == kThreads / 2 * kRounds);
}

TEST_CASE("ConditionVariable: wait_for gives up, and holds the mutex again")
{
    ScopedLock lock(g_mutex);
    while (g_condition.wait_for(g_mutex, 5 * kMillisecond)) {  // an early return is allowed
    }
    CHECK_FALSE(on_another_thread([] { return g_mutex.try_lock(); }));
}

TEST_CASE("Semaphore counts")
{
    CHECK(g_semaphore.try_acquire());
    CHECK(g_semaphore.try_acquire());
    CHECK_FALSE(g_semaphore.try_acquire());
    const auto start = std::chrono::steady_clock::now();
    CHECK_FALSE(g_semaphore.try_acquire_for(5 * kMillisecond));
    CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(5));
    g_semaphore.release(2);
    g_semaphore.acquire();
    CHECK(g_semaphore.try_acquire_for(60'000 * kMillisecond));
    g_semaphore.release(2);
}

TEST_CASE("Semaphore: try_acquire_for is woken by a release")
{
    Semaphore ready;
    std::thread other([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ready.release();
    });
    CHECK(ready.try_acquire_for(60'000 * kMillisecond));
    other.join();
}

TEST_CASE("Semaphore: a bounded queue loses no item and no wake")
{
    constexpr u32 kCapacity = 8;
    Semaphore items;
    Semaphore space{kCapacity};
    Mutex mutex;
    u32 queued = 0;
    u32 most = 0;
    run_threads(kThreads, [&](u32 me) {
        for (u32 i = 0; i < kRounds; ++i) {
            const bool producer = me % 2 == 0;
            (producer ? space : items).acquire();
            {
                ScopedLock lock(mutex);
                queued += producer ? 1u : ~u32{0};
                most = most < queued ? queued : most;
            }
            (producer ? items : space).release();
        }
    });
    CHECK(queued == 0);
    CHECK(most <= kCapacity);
}
