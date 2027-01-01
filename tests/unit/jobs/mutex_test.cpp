// F6.8: jobs::Mutex: one owner at a time, also across wait() and on other threads; who waits
// for it parks and goes on; and nobody touches it after unlock().

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>

#include <immintrin.h>

#include "Scheduler.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Thread.h"
#include "ge/test/DeathTest.h"

using ge::u32;
using ge::u64;
using ge::jobs::Counter;
using ge::jobs::JobsDesc;
using ge::jobs::JobStack;
using ge::jobs::Mutex;
using ge::jobs::Priority;
using ge::jobs::ScopedLock;
using ge::jobs::detail::CounterAccess;
using ge::jobs::detail::current_worker;
using ge::jobs::detail::MutexAccess;

namespace {

struct MutexTestJobs {
    explicit MutexTestJobs(const JobsDesc& desc)
    {
        REQUIRE(
            ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
        REQUIRE(ge::jobs::initialize(desc));
    }
    ~MutexTestJobs()
    {
        ge::jobs::shutdown();
        ge::os::shutdown();
    }
};

// Not wait(): the main thread runs no job meanwhile.
template <class Condition>
void mutex_test_until(const Condition& condition)
{
    while (!condition()) {
        ge::os::this_thread::yield();
    }
}

// How many wait for it; 0 if it is not locked. As in the scheduler, the list is only taken
// while the mutex is locked: then nobody else changes the word until it is given back.
u32 mutex_test_waiters(Mutex& mutex)
{
    std::atomic<u32>& state = MutexAccess::state(mutex);
    for (;;) {
        u32 seen = state.load();
        if ((seen & MutexAccess::kLocked) == 0) {
            return 0;
        }
        if ((seen & MutexAccess::kListLocked) == 0
            && state.compare_exchange_weak(seen, seen | MutexAccess::kListLocked)) {
            u32 count = 0;
            if (const ge::jobs::detail::Waiter* const last = MutexAccess::last(mutex); last != nullptr) {
                const ge::jobs::detail::Waiter* waiter = last;
                do {
                    ++count;
                    waiter = waiter->next;
                } while (waiter != last);
            }
            state.store(seen);
            return count;
        }
        ge::os::this_thread::yield();
    }
}

// Runs fn on a thread that is not one of the scheduler's.
template <class Fn>
class MutexTestThread {
public:
    explicit MutexTestThread(const Fn& fn) : m_fn(fn)
    {
        REQUIRE(m_thread.create({.entry = [](void* data) { static_cast<MutexTestThread*>(data)->m_fn(); },
                                 .user_data = this,
                                 .name = "elsewhere"}));
    }
    ~MutexTestThread() { m_thread.join(); }
    MutexTestThread(const MutexTestThread&) = delete;
    MutexTestThread& operator=(const MutexTestThread&) = delete;

private:
    Fn m_fn;
    ge::os::Thread m_thread;
};

}  // namespace

TEST_CASE("mutex: try_lock and unlock")
{
    Mutex mutex;  // needs no job system as long as nobody waits
    CHECK(mutex.try_lock());
    CHECK_FALSE(mutex.try_lock());
    mutex.unlock();
    mutex.lock();
    CHECK_FALSE(mutex.try_lock());
    mutex.unlock();
    {
        const ScopedLock lock(mutex);
        CHECK_FALSE(mutex.try_lock());
    }
    CHECK(mutex.try_lock());
    mutex.unlock();
}

TEST_CASE("mutex: a job that waits for it gives up its thread, and the lock holds across wait()")
{
    for (const JobStack stack : {JobStack::small, JobStack::large}) {
        const MutexTestJobs jobs({.workers = 1});
        Mutex mutex;
        Counter event;
        event.add();
        Counter all;
        u32 order[8] = {};
        u32 count = 0;
        ge::jobs::run(
            [&] {
                const ScopedLock lock(mutex);
                order[count++] = 1;
                ge::jobs::wait(event);
                order[count++] = 2;
            },
            &all, {.stack = stack});
        for (u32 i = 0; i < 3; ++i) {
            ge::jobs::run(
                [&, i] {
                    const ScopedLock lock(mutex);
                    order[count++] = 3 + i;
                },
                &all, {.stack = stack});
            mutex_test_until([&] { return mutex_test_waiters(mutex) == i + 1; });
        }
        // The only worker is free, though three jobs wait for the lock.
        Counter other;
        ge::jobs::run([] {}, &other);
        mutex_test_until([&] { return other.value() == 0; });
        CHECK(all.value() == 4);
        event.done();
        mutex_test_until([&] { return all.value() == 0; });
        for (u32 i = 0; i < 5; ++i) {
            CHECK(order[i] == i + 1);  // who waited first goes first if nobody else comes
        }
        CHECK(mutex.try_lock());  // nobody is left on the list
        mutex.unlock();
    }
}

TEST_CASE("mutex: who waited and finds it taken again stays first")
{
    const MutexTestJobs jobs({.workers = 1});
    Mutex mutex;
    Counter events[2];
    events[0].add();
    events[1].add();
    Counter all;
    u32 order[2] = {};
    u32 count = 0;
    ge::jobs::run(
        [&] {
            mutex.lock();
            ge::jobs::wait(events[0]);
            mutex.unlock();  // lets the first go on, which needs this thread for that
            mutex.lock();
            ge::jobs::wait(events[1]);
            mutex.unlock();
        },
        &all);
    for (u32 i = 0; i < 2; ++i) {
        ge::jobs::run(
            [&, i] {
                const ScopedLock lock(mutex);
                order[count++] = i + 1;
            },
            &all);
        mutex_test_until([&] { return mutex_test_waiters(mutex) == i + 1; });
    }
    events[0].done();
    // The first has been off the list and is back.
    mutex_test_until([&] { return (CounterAccess::state(events[1]).load() & CounterAccess::kHasWaiters) != 0; });
    mutex_test_until([&] { return mutex_test_waiters(mutex) == 2; });
    events[1].done();
    mutex_test_until([&] { return all.value() == 0; });
    CHECK(order[0] == 1);
    CHECK(order[1] == 2);
}

TEST_CASE("mutex: the main thread and other threads may lock it, too")
{
    const MutexTestJobs jobs({.workers = 1});
    const u32 main_thread = ge::os::this_thread::id();
    Mutex mutex;
    Counter event;
    event.add();
    Counter all;
    std::atomic<bool> taken{false};
    ge::jobs::run(
        [&] {
            const ScopedLock lock(mutex);
            taken = true;
            ge::jobs::wait(event);
        },
        &all);
    mutex_test_until([&] { return taken.load(); });
    bool ran = false;
    {
        const MutexTestThread elsewhere([&] {
            const ScopedLock lock(mutex);
            CHECK(event.value() == 0);
        });
        mutex_test_until([&] { return mutex_test_waiters(mutex) == 1; });
        // Meanwhile the main thread runs jobs: nobody else ends the wait.
        ge::jobs::run_on_main([&] {
            ran = true;
            event.done();
        });
        mutex.lock();
        CHECK(ran);
        CHECK(ge::os::this_thread::id() == main_thread);
        CHECK(current_worker()->running == nullptr);
        mutex.unlock();
    }
    ge::jobs::wait(all);
    // And a main-thread job stays one.
    Counter again;
    again.add();
    taken = false;
    ge::jobs::run(
        [&] {
            const ScopedLock lock(mutex);
            taken = true;
            ge::jobs::wait(again);
        },
        &all);
    mutex_test_until([&] { return taken.load(); });
    u32 on = 0;
    ge::jobs::run_on_main(
        [&] {
            const ScopedLock lock(mutex);
            on = ge::os::this_thread::id();
        },
        &all);
    ge::jobs::run_main_jobs();
    CHECK(mutex_test_waiters(mutex) == 1);
    again.done();
    ge::jobs::wait(all);
    CHECK(on == main_thread);
}

TEST_CASE("mutex: unlock() has a thread look for the job that waited")
{
    const MutexTestJobs jobs({.workers = 1});
    Mutex mutex;
    for (u32 round = 0; round < 20; ++round) {
        Counter all;
        mutex.lock();
        ge::jobs::run([&mutex] { const ScopedLock lock(mutex); }, &all);
        mutex_test_until([&] { return mutex_test_waiters(mutex) == 1; });
        if (round % 2 == 0) {  // until the worker is asleep, or while it still spins
            mutex_test_until([] { return ge::jobs::detail::g_scheduler.sleeping.words[0].load() == 0b10; });
        }
        mutex.unlock();
        mutex_test_until([&] { return all.value() == 0; });  // this thread runs no job
    }
}

TEST_CASE("mutex: one owner at a time, from everywhere, with and without wait()")
{
    const MutexTestJobs jobs({.workers = 4, .small_fibers = 512, .large_fibers = 64});
    Mutex mutex;
    u64 sum = 0;  // not atomic: TSan sees every gap
    u32 inside = 0;
    u32 wrong = 0;
    u32 total = 0;
    const auto locked = [&](bool waits) {
        const ScopedLock lock(mutex);
        wrong += inside++ == 0 ? 0 : 1;
        ++sum;
        if (waits) {
            Counter inner;
            ge::jobs::run([] { _mm_pause(); }, &inner, {.priority = Priority::high});
            ge::jobs::wait(inner);
        }
        wrong += --inside == 0 ? 0 : 1;
    };
    const auto start = std::chrono::steady_clock::now();
    for (u32 round = 0; round < 60 && std::chrono::steady_clock::now() - start < std::chrono::seconds(2); ++round) {
        Counter all;
        for (u32 i = 0; i < 64; ++i) {
            ge::jobs::run(
                [&locked, i] {
                    for (u32 k = 0; k < 20; ++k) {
                        locked((i + k) % 8 == 0);
                    }
                },
                &all, {.stack = i % 8 == 0 ? JobStack::large : JobStack::small});
        }
        const MutexTestThread elsewhere([&] {
            for (u32 k = 0; k < 20; ++k) {
                locked(false);
            }
        });
        for (u32 k = 0; k < 20; ++k) {
            locked(k % 4 == 0);
        }
        ge::jobs::wait(all);
        total += 64 * 20 + 20 + 20;
        if (round % 2 == 0) {
            ge::jobs::run_main_jobs();
        }
        const ScopedLock lock(mutex);  // elsewhere may still be at it
        CHECK(wrong == 0);
    }
    const ScopedLock lock(mutex);
    CHECK(sum == total);
}

TEST_CASE("mutex: the next owner may destroy it as soon as it has the lock")
{
    // As in an object with a mutex and a count of its users.
    struct Shared {
        Mutex mutex;
        u32 users = 3;
    };
    const MutexTestJobs jobs({.workers = 4});
    const auto start = std::chrono::steady_clock::now();
    for (u32 round = 0; round < 5000 && std::chrono::steady_clock::now() - start < std::chrono::seconds(1); ++round) {
        auto* const shared = new Shared;
        Counter all;
        for (u32 i = 0; i < 3; ++i) {
            ge::jobs::run(
                [shared, round] {
                    shared->mutex.lock();
                    for (u32 k = 0; k < round % 200; ++k) {
                        _mm_pause();
                    }
                    const bool last = --shared->users == 0;
                    shared->mutex.unlock();
                    if (last) {
                        delete shared;
                    }
                },
                &all);
        }
        ge::jobs::wait(all);
    }
    CHECK(true);
}

#if GE_ENABLE_ASSERTS
namespace {

void mutex_test_in_job(void (*body)(Mutex&))
{
    const MutexTestJobs jobs({.workers = 1});
    Mutex mutex;
    Counter counter;
    ge::jobs::run([&mutex, body] { body(mutex); }, &counter);
    mutex_test_until([&] { return counter.value() == 0; });
}

void mutex_test_destroy_locked()
{
    Mutex mutex;
    mutex.lock();
}

}  // namespace

TEST_CASE("mutex: misuse is asserted")
{
    GE_EXPECT_DEATH(mutex_test_in_job([](Mutex& mutex) {
                        mutex.lock();
                        mutex.lock();
                    }),
                    "a jobs::Mutex that it holds already");
    GE_EXPECT_DEATH(mutex_test_in_job([](Mutex& mutex) {
                        const ScopedLock lock(mutex);
                        Counter inner;
                        ge::jobs::run([&mutex] { const ScopedLock again(mutex); }, &inner);
                        ge::jobs::wait(inner);
                    }),
                    "or that a job holds which waits for it");
    GE_EXPECT_DEATH(mutex_test_in_job([](Mutex& mutex) {
                        mutex.lock();
                        Counter inner;
                        ge::jobs::run([&mutex] { mutex.unlock(); }, &inner, {.stack = JobStack::large});
                        ge::jobs::wait(inner);
                    }),
                    "unlocked by another job");
    GE_EXPECT_DEATH(mutex_test_in_job([](Mutex& mutex) { mutex.unlock(); }), "unlock() without a lock()");
    GE_EXPECT_DEATH(mutex_test_destroy_locked(), "destroyed while it was locked");
}
#endif  // GE_ENABLE_ASSERTS
