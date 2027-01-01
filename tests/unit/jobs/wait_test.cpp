// F6.5: wait(), run_and_wait() and parallel_for(): a waiter goes on when its counter is at
// 0 and not before, its thread works meanwhile, and nobody touches the counter afterwards.

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <memory>
#include <new>
#include <vector>

#include <immintrin.h>

#include "Scheduler.h"
#include "ge/base/Compiler.h"
#include "ge/base/Log.h"
#include "ge/base/MemoryTag.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Thread.h"
#include "ge/test/DeathTest.h"

using ge::u32;
using ge::u64;
using ge::usize;
using ge::jobs::Counter;
using ge::jobs::JobDecl;
using ge::jobs::JobRange;
using ge::jobs::JobsDesc;
using ge::jobs::JobStack;
using ge::jobs::Priority;
using ge::jobs::detail::CounterAccess;
using ge::jobs::detail::current_worker;

namespace {

// spin_ns: as in run_test.cpp.
struct WaitTestJobs {
    explicit WaitTestJobs(const JobsDesc& desc = {}, u64 spin_ns = ge::jobs::detail::kSpinNanoseconds)
    {
        ge::jobs::detail::g_scheduler.spin_ns = spin_ns;
        REQUIRE(
            ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
        REQUIRE(ge::jobs::initialize(desc));
    }
    ~WaitTestJobs()
    {
        ge::jobs::shutdown();
        ge::jobs::detail::g_scheduler.spin_ns = ge::jobs::detail::kSpinNanoseconds;
        ge::os::shutdown();
    }
};

// For what cannot be waited for with a counter: something that happens inside a job.
template <class Condition>
void wait_test_until(const Condition& condition)
{
    while (!condition()) {
        ge::os::this_thread::yield();
    }
}

// Tests that aim at a moment repeat many times; on an overloaded machine fewer have to do.
class WaitTestTime {
public:
    [[nodiscard]] bool is_up() const { return std::chrono::steady_clock::now() - m_start > std::chrono::seconds(2); }

private:
    std::chrono::steady_clock::time_point m_start = std::chrono::steady_clock::now();
};

void wait_test_spin(u32 pauses)
{
    for (u32 i = 0; i < pauses; ++i) {
        _mm_pause();
    }
}

// Somebody is on the counter's list, and the list is not being changed.
bool wait_test_has_waiter(Counter& counter)
{
    const u32 state = CounterAccess::state(counter).load(std::memory_order_acquire);
    return (state & CounterAccess::kHasWaiters) != 0 && (state & CounterAccess::kLocked) == 0;
}

// Runs fn on a thread that is not one of the scheduler's.
template <class Fn>
class WaitTestThread {
public:
    explicit WaitTestThread(const Fn& fn) : m_fn(fn)
    {
        REQUIRE(m_thread.create({.entry = [](void* data) { static_cast<WaitTestThread*>(data)->m_fn(); },
                                 .user_data = this,
                                 .name = "elsewhere"}));
    }
    ~WaitTestThread() { m_thread.join(); }
    WaitTestThread(const WaitTestThread&) = delete;
    WaitTestThread& operator=(const WaitTestThread&) = delete;

private:
    Fn m_fn;
    ge::os::Thread m_thread;
};

// Which jobs ran, in order.
struct WaitTestLog {
    std::atomic<u32> count{0};
    u32 entries[64] = {};

    void add(u32 entry) { entries[count.fetch_add(1)] = entry; }
};

}  // namespace

TEST_CASE("wait: returns when the jobs have run, sees what they wrote, and stays on the main thread")
{
    const WaitTestJobs jobs;
    const u32 main_thread = ge::os::this_thread::id();
    Counter counter;
    ge::jobs::wait(counter);  // at 0: returns at once
    int values[200] = {};     // not atomic: wait() is what makes them visible
    for (int round = 1; round <= 200; ++round) {
        for (int& value : values) {
            ge::jobs::run([&value] { ++value; }, &counter, {.priority = static_cast<Priority>(round % 3)});
        }
        ge::jobs::wait(counter);
        CHECK(counter.value() == 0);
        int wrong = 0;
        for (const int value : values) {
            wrong += value == round ? 0 : 1;
        }
        CHECK(wrong == 0);
        CHECK(ge::os::this_thread::id() == main_thread);
        CHECK(current_worker()->index == 0);
        CHECK(current_worker()->running == nullptr);
    }
}

TEST_CASE("wait: the worker of a waiting job runs others, in the same order as always")
{
    const WaitTestJobs jobs({.workers = 1});
    WaitTestLog log;
    Counter all;
    Counter event;
    event.add();
    // Low, so it comes back behind the normal job, and before the other low one, which is
    // the main thread's.
    ge::jobs::run(
        [&] {
            log.add(1);
            ge::jobs::wait(event);
            log.add(4);
        },
        &all, {.priority = Priority::low});
    wait_test_until([&] { return wait_test_has_waiter(event); });
    // Its worker is free. The next job keeps it until everything is queued.
    std::atomic<bool> queued{false};
    ge::jobs::run(
        [&] {
            log.add(2);
            wait_test_until([&] { return queued.load(); });
            event.done();
        },
        &all);
    wait_test_until([&] { return log.count == 2; });
    ge::jobs::run([&log] { log.add(3); }, &all);
    ge::jobs::run([&log] { log.add(5); }, &all, {.priority = Priority::low});
    queued = true;
    wait_test_until([&] { return all.value() == 0; });
    for (u32 i = 0; i < 5; ++i) {
        CAPTURE(i);
        CHECK(log.entries[i] == i + 1);
    }
}

TEST_CASE("wait: a job can go on on another thread, with its stack intact")
{
    const WaitTestJobs jobs({.workers = 2});
    for (const JobStack stack : {JobStack::small, JobStack::large}) {
        Counter event;
        event.add();
        Counter all;
        std::atomic<u32> before{0};
        std::atomic<u32> after{0};
        bool intact = false;
        ge::jobs::run(
            [&] {
                volatile unsigned char block[8192];
                for (usize i = 0; i < sizeof(block); ++i) {
                    block[i] = static_cast<unsigned char>(i * 7);
                }
                before = current_worker()->index;
                ge::jobs::wait(event);
                after = current_worker()->index;
                intact = true;
                for (usize i = 0; i < sizeof(block); ++i) {
                    intact = intact && block[i] == static_cast<unsigned char>(i * 7);
                }
            },
            &all, {.stack = stack});
        wait_test_until([&] { return wait_test_has_waiter(event); });
        // Two jobs that need both workers. The one on the first job's worker stays until that
        // job has gone on; the other one lets it.
        std::atomic<u32> inside{0};
        for (int i = 0; i < 2; ++i) {
            ge::jobs::run(
                [&] {
                    ++inside;
                    wait_test_until([&] { return inside == 2; });
                    if (current_worker()->index == before) {
                        wait_test_until([&] { return after != 0; });
                    } else {
                        event.done();
                    }
                },
                &all);
        }
        wait_test_until([&] { return all.value() == 0; });
        CHECK(before != 0);
        CHECK(after != 0);
        CHECK(before != after);
        CHECK(intact);
    }
}

TEST_CASE("wait: jobs that no thread has started run on the waiting fiber (R33)")
{
    // No fiber may wait, and none has to.
    const WaitTestJobs jobs({.workers = 1, .small_fibers = 0, .large_fibers = 0});
    WaitTestLog log;
    Counter all;
    u32 other_fibers = 0;
    ge::jobs::run(
        [&] {
            const auto* const fiber = current_worker()->running;
            Counter mine;
            for (u32 i = 1; i <= 3; ++i) {
                ge::jobs::run(
                    [&, i, fiber] {
                        log.add(i);
                        other_fibers += current_worker()->running == fiber ? 0 : 1;
                        // An inline job can do the same.
                        ge::jobs::run([&log, i] { log.add(10 * i); }, &mine);
                    },
                    &mine);
            }
            ge::jobs::wait(mine);
            log.add(100);
        },
        &all);
    wait_test_until([&] { return all.value() == 0; });
    CHECK(other_fibers == 0);
    const u32 expected[] = {3, 30, 2, 20, 1, 10, 100};  // the newest first
    REQUIRE(log.count == 7);
    for (u32 i = 0; i < 7; ++i) {
        CAPTURE(i);
        CHECK(log.entries[i] == expected[i]);
    }
}

TEST_CASE("wait: inline or not, a more urgent job of another thread comes first")
{
    const WaitTestJobs jobs({.workers = 1});
    WaitTestLog log;
    Counter all;
    std::atomic<u32> step{0};
    ge::jobs::run(
        [&] {
            Counter mine;
            for (u32 i = 2; i <= 4; ++i) {
                ge::jobs::run([&log, i] { log.add(i); }, &mine);
            }
            step = 1;
            wait_test_until([&] { return step == 2; });
            ge::jobs::wait(mine);
            log.add(5);
        },
        &all);
    wait_test_until([&] { return step == 1; });
    ge::jobs::run([&log] { log.add(1); }, &all, {.priority = Priority::high});
    step = 2;
    wait_test_until([&] { return all.value() == 0; });
    REQUIRE(log.count == 5);
    CHECK(log.entries[0] == 1);
    CHECK(log.entries[4] == 5);
}

TEST_CASE("wait: runs its own newest job inline only if that is one of the counter's")
{
    const WaitTestJobs jobs({.workers = 1});
    Counter all;
    bool newest_inline = false;
    bool other_inline = true;
    ge::jobs::run(
        [&] {
            const auto* const fiber = current_worker()->running;
            Counter others;
            Counter mine;
            ge::jobs::run([] {}, &others);
            ge::jobs::run([&newest_inline, fiber] { newest_inline = current_worker()->running == fiber; }, &mine);
            ge::jobs::wait(mine);
            ge::jobs::wait(others);
            ge::jobs::run([] {}, &mine);
            ge::jobs::run([&other_inline, fiber] { other_inline = current_worker()->running == fiber; }, &others);
            ge::jobs::wait(mine);
            ge::jobs::wait(others);
        },
        &all);
    wait_test_until([&] { return all.value() == 0; });
    CHECK(newest_inline);
    CHECK_FALSE(other_inline);
}

TEST_CASE("wait: a small job never runs a large one on its own stack")
{
    const WaitTestJobs jobs({.workers = 1, .small_fibers = 1, .large_fibers = 1});
    Counter all;
    u32 on_large = 0;
    ge::jobs::run(
        [&] {
            Counter mine;
            ge::jobs::run(
                [&] {
                    on_large += current_worker()->running->stack == JobStack::large ? 1 : 0;
                    // The other way round is fine: a small job on the large fiber.
                    const auto* const fiber = current_worker()->running;
                    Counter inner;
                    ge::jobs::run([&on_large, fiber] { on_large += current_worker()->running == fiber ? 1 : 0; },
                                  &inner);
                    ge::jobs::wait(inner);
                },
                &mine, {.stack = JobStack::large});
            ge::jobs::wait(mine);
        },
        &all);
    wait_test_until([&] { return all.value() == 0; });  // not wait(): the main thread could take one
    CHECK(on_large == 2);
}

namespace {

// A chain of jobs, each of which waits for the next.
struct WaitTestChain {
    usize promised = 0;
    std::atomic<u32> ran{0};
    std::atomic<u32> too_little{0};
    std::atomic<u32> inline_jobs{0};

    void next(u32 left)
    {
        const auto& fiber = *current_worker()->running;
        const auto* const low = static_cast<const char*>(fiber.fiber.stack_bounds().low);
        const auto* const here = static_cast<const char*>(ge::jobs::detail::stack_position());
        too_little += here - low < static_cast<std::ptrdiff_t>(promised) - 1024 ? 1 : 0;  // the scheduler's frames
        ++ran;
        if (left == 0) {
            return;
        }
        Counter counter;
        ge::jobs::run(
            [this, left, parent = &fiber] {
                inline_jobs += current_worker()->running == parent ? 1 : 0;
                next(left - 1);
            },
            &counter);
        ge::jobs::wait(counter);
    }
};

}  // namespace

TEST_CASE("wait: however deep inline jobs nest, each has the whole stack it was promised")
{
    for (const usize stack : {ge::jobs::kMinFiberStack, 64 * usize{1024}}) {
        const WaitTestJobs jobs({.workers = 1, .small_fibers = 300, .small_stack = stack});
        WaitTestChain chain;
        chain.promised = stack;
        Counter counter;
        ge::jobs::run([&chain] { chain.next(300); }, &counter);
        wait_test_until([&] { return counter.value() == 0; });
        CHECK(chain.ran == 301);
        CHECK(chain.too_little == 0);
        CHECK(chain.inline_jobs > 100);
        CHECK(chain.inline_jobs < 300);
    }
}

TEST_CASE("wait: the main thread runs its own jobs and those of others, but no low ones of others")
{
    const WaitTestJobs jobs({.workers = 1});
    const u32 main_thread = ge::os::this_thread::id();
    std::atomic<bool> open{false};
    std::atomic<u32> inside{0};
    Counter gate;
    ge::jobs::run(
        [&] {
            ++inside;
            wait_test_until([&] { return open.load(); });
        },
        &gate);
    wait_test_until([&] { return inside == 1; });

    // The only worker is busy, so all of this is the main thread's.
    std::atomic<u32> on_main{0};
    const auto count = [&] { on_main += ge::os::this_thread::id() == main_thread ? 1 : 0; };
    Counter own;
    for (u32 i = 0; i < 3; ++i) {
        ge::jobs::run([&count] { count(); }, &own, {.priority = static_cast<Priority>(i)});
    }
    ge::jobs::wait(own);
    CHECK(on_main == 3);

    Counter injected;
    Counter low;
    std::atomic<u32> low_thread{0};
    {
        const WaitTestThread elsewhere([&] {
            ge::jobs::run([&low_thread] { low_thread = ge::os::this_thread::id(); }, &low, {.priority = Priority::low});
            ge::jobs::run([&count] { count(); }, &injected);
            ge::jobs::run([&count] { count(); }, &injected, {.stack = JobStack::large});
            ge::jobs::run([&count] { count(); }, &injected, {.priority = Priority::high});
        });
    }
    ge::jobs::wait(injected);
    CHECK(on_main == 6);
    CHECK(low.value() == 1);

    // It sleeps, and the worker takes the low one once it can.
    const WaitTestThread opener([&] {
        ge::os::this_thread::sleep(20'000'000);
        open = true;
    });
    ge::jobs::wait(low);
    CHECK(low_thread != 0);
    CHECK(low_thread != main_thread);
    ge::jobs::wait(gate);
}

TEST_CASE("wait: a job that waits on the main thread moves to a worker once the main thread goes on")
{
    const WaitTestJobs jobs({.workers = 1});
    std::atomic<bool> open{false};
    std::atomic<u32> inside{0};
    Counter all;
    ge::jobs::run(
        [&] {
            ++inside;
            wait_test_until([&] { return open.load(); });
        },
        &all);
    wait_test_until([&] { return inside == 1; });
    Counter event;
    event.add();
    Counter first;
    first.add();
    u32 before = 99;
    std::atomic<u32> after{99};
    ge::jobs::run(
        [&] {
            before = current_worker()->index;
            first.done();  // the main thread may go on, but only once this job waits
            ge::jobs::wait(event);
            after = current_worker()->index;
        },
        &all);
    ge::jobs::wait(first);
    CHECK(before == 0);
    CHECK(current_worker()->running == nullptr);
    open = true;
    event.done();  // on the main thread, which does not look for jobs afterwards
    wait_test_until([&] { return all.value() == 0; });
    CHECK(after == 1);
}

TEST_CASE("wait: a job that can go on is not left behind when the main thread goes on, too")
{
    const WaitTestJobs jobs({.workers = 1});
    auto& sleeping = ge::jobs::detail::g_scheduler.sleeping;
    for (int round = 0; round < 20; ++round) {
        Counter all;
        Counter event;
        event.add();
        std::atomic<u32> on_main{99};
        ge::jobs::run([&event] { ge::jobs::wait(event); }, &all);
        wait_test_until([&] { return wait_test_has_waiter(event); });
        std::atomic<bool> open{false};
        std::atomic<u32> inside{0};
        ge::jobs::run(
            [&] {
                ++inside;
                wait_test_until([&] { return open.load(); });
            },
            &all);
        wait_test_until([&] { return inside == 1; });
        // The worker is busy, so the main thread runs this one. Its end lets both go on, the
        // first job and the main thread, while the worker sleeps.
        Counter first;
        first.add();
        ge::jobs::run(
            [&] {
                on_main = current_worker()->index;
                open = true;
                wait_test_until([&] { return sleeping.test(1); });
                first.done();
            },
            &event);
        event.done();
        ge::jobs::wait(first);
        wait_test_until([&] { return all.value() == 0; });
        CHECK(on_main == 0);
    }
}

TEST_CASE("wait: a sleeping main thread is woken for a job, but only if no worker sleeps")
{
    const WaitTestJobs jobs({.workers = 1});
    auto& sleeping = ge::jobs::detail::g_scheduler.sleeping;
    Counter event;
    event.add(2);
    u32 with_worker = 99;
    u32 without_worker = 99;
    Counter gate;
    {
        const WaitTestThread elsewhere([&] {
            wait_test_until([&] { return sleeping.test(0) && sleeping.test(1); });
            ge::jobs::run([&] {
                with_worker = current_worker()->index;
                event.done();
            });
            std::atomic<bool> open{false};
            std::atomic<u32> inside{0};
            wait_test_until([&] { return event.value() == 1 && sleeping.test(1); });
            ge::jobs::run(
                [&] {
                    ++inside;
                    wait_test_until([&] { return open.load(); });
                },
                &gate);
            wait_test_until([&] { return inside == 1 && sleeping.test(0); });
            ge::jobs::run([&] {
                without_worker = current_worker()->index;
                event.done();
            });
            wait_test_until([&] { return event.value() == 0; });
            open = true;
            ge::jobs::wait(gate);
        });
        ge::jobs::wait(event);
    }
    CHECK(with_worker == 1);
    CHECK(without_worker == 0);
}

TEST_CASE("wait: a counter can be used again, and keeps nobody from before")
{
    const WaitTestJobs jobs({.workers = 2});
    Counter event;
    for (u32 round = 0; round < 100; ++round) {
        Counter all;
        event.add();
        // Another kind of waiter each time.
        const auto wait_for_event = [&event] { ge::jobs::wait(event); };
        if (round % 3 == 0) {
            const WaitTestThread elsewhere(wait_for_event);
            wait_test_until([&] { return wait_test_has_waiter(event); });
            event.done();
        } else {
            for (u32 i = 0; i < round % 3; ++i) {
                ge::jobs::run([&event] { ge::jobs::wait(event); }, &all,
                              {.stack = round % 2 == 0 ? JobStack::large : JobStack::small});
            }
            wait_test_until([&] { return wait_test_has_waiter(event); });
            event.done();
        }
        ge::jobs::wait(all);
        CHECK(CounterAccess::state(event) == 0);
        CHECK(CounterAccess::waiters(event) == nullptr);
    }
}

TEST_CASE("wait: jobs, the main thread and other threads can wait for one counter")
{
    const WaitTestJobs jobs({.workers = 3});
    const WaitTestTime time;
    for (u32 round = 0; round < 300 && !time.is_up(); ++round) {
        Counter event;
        Counter waiters;
        int value = 0;
        std::atomic<u32> good{0};
        event.add(3);
        for (u32 i = 0; i < 20; ++i) {
            ge::jobs::run(
                [&] {
                    ge::jobs::wait(event);
                    good += value == 42 ? 1 : 0;
                },
                &waiters,
                {.priority = static_cast<Priority>(i % 3), .stack = i % 5 == 0 ? JobStack::large : JobStack::small});
        }
        {
            const auto wait_elsewhere = [&] {
                ge::jobs::wait(event);
                good += value == 42 ? 1 : 0;
            };
            const WaitTestThread first(wait_elsewhere);
            const WaitTestThread second(wait_elsewhere);
            const WaitTestThread finisher([&] {
                wait_test_spin(round * 20);
                event.done(2);
                value = 42;
                event.done();
            });
            ge::jobs::wait(event);
            good += value == 42 ? 1 : 0;
        }
        ge::jobs::wait(waiters);
        CHECK(good == 23);
    }
}

TEST_CASE("Counter::done() on a thread that is not a worker: the job goes on, but not on that thread")
{
    // The way of an I/O completion (F6.10).
    const WaitTestJobs jobs({.workers = 2});
    const WaitTestTime time;
    for (u32 round = 0; round < 200 && !time.is_up(); ++round) {
        Counter io;
        io.add();
        Counter all;
        int bytes = 0;
        int seen = 0;
        u32 thread = 0;
        std::atomic<u32> io_thread{0};
        ge::jobs::run(
            [&] {
                ge::jobs::wait(io);
                seen = bytes;
                thread = ge::os::this_thread::id();
            },
            &all);
        {
            const WaitTestThread elsewhere([&] {
                io_thread = ge::os::this_thread::id();
                wait_test_spin(round * 30);
                bytes = 7;
                io.done();
                CHECK(current_worker() == nullptr);
            });
            ge::jobs::wait(all);
        }
        CHECK(seen == 7);
        CHECK(thread != io_thread);
    }
}

namespace {

// Memory for a counter that is destroyed and written over as soon as wait() returns: a
// done() that still touched it would change the pattern, or hang.
class WaitTestShortLived {
public:
    Counter& create() { return *::new (static_cast<void*>(m_bytes)) Counter; }
    void destroy(Counter& counter)
    {
        counter.~Counter();
        std::memset(m_bytes, 0xe5, sizeof(m_bytes));
    }
    [[nodiscard]] bool is_untouched() const
    {
        bool same = true;
        for (const unsigned char byte : m_bytes) {
            same = same && byte == 0xe5;
        }
        return same;
    }

private:
    alignas(Counter) unsigned char m_bytes[sizeof(Counter)] = {};
};

// Two jobs or threads finish the counter at about the moment somebody starts to wait.
template <class Finish>
u32 wait_test_meet(u32 round, const Finish& finish)
{
    // Kept for some rounds, so that a late write is seen.
    static WaitTestShortLived memory[8];
    static std::atomic<u32> next{0};
    WaitTestShortLived& here = memory[next.fetch_add(1) % 8];
    Counter& counter = here.create();
    counter.add(2);
    finish(counter, round % 97);
    finish(counter, round % 61);
    wait_test_spin(round % 113);
    ge::jobs::wait(counter);
    here.destroy(counter);
    u32 touched = 0;
    for (u32 i = 1; i < 8; ++i) {
        const WaitTestShortLived& earlier = memory[(static_cast<u32>(&here - memory) + 8 - i) % 8];
        touched += round < 8 || earlier.is_untouched() ? 0 : 1;
    }
    return touched;
}

}  // namespace

TEST_CASE("wait: the last done() at any moment of wait(), and the counter destroyed right after")
{
    u64 spin_ns = 0;
    SUBCASE("threads spin first")
    {
        spin_ns = ge::jobs::detail::kSpinNanoseconds;
    }
    SUBCASE("threads sleep at once")
    {
        spin_ns = 0;
    }
    const WaitTestJobs jobs({.workers = 3}, spin_ns);
    const auto finish = [](Counter& counter, u32 pauses) {
        ge::jobs::run([&counter, pauses] {
            wait_test_spin(pauses);
            counter.done();
        });
    };
    constexpr u32 kRounds = 30'000;
    u32 touched = 0;
    SUBCASE("the main thread waits")
    {
        const WaitTestTime time;
        for (u32 round = 0; round < kRounds && !time.is_up(); ++round) {
            touched += wait_test_meet(round, finish);
        }
    }
    SUBCASE("a job waits")
    {
        Counter all;
        ge::jobs::run(
            [&] {
                const WaitTestTime time;
                for (u32 round = 0; round < kRounds && !time.is_up(); ++round) {
                    touched += wait_test_meet(round, finish);
                }
            },
            &all);
        wait_test_until([&] { return all.value() == 0; });
    }
    SUBCASE("a job on a large stack waits")
    {
        Counter all;
        ge::jobs::run(
            [&] {
                const WaitTestTime time;
                for (u32 round = 0; round < kRounds && !time.is_up(); ++round) {
                    touched += wait_test_meet(round, finish);
                }
            },
            &all, {.stack = JobStack::large});
        wait_test_until([&] { return all.value() == 0; });
    }
    SUBCASE("another thread waits")
    {
        const WaitTestThread elsewhere([&] {
            const WaitTestTime time;
            for (u32 round = 0; round < kRounds && !time.is_up(); ++round) {
                touched += wait_test_meet(round, finish);
            }
        });
    }
    CHECK(touched == 0);
}

namespace {

u64 wait_test_fib(u32 n)
{
    if (n < 2) {
        return n;
    }
    u64 left = 0;
    u64 right = 0;
    Counter counter;
    ge::jobs::run([&left, n] { left = wait_test_fib(n - 1); }, &counter);
    ge::jobs::run([&right, n] { right = wait_test_fib(n - 2); }, &counter);
    ge::jobs::wait(counter);
    return left + right;
}

// The same shape with every priority and both stacks.
u64 wait_test_mixed(u32 number, u32 depth)
{
    u64 sums[3] = {};
    if (depth != 0) {
        Counter counter;
        for (u32 i = 0; i < 3; ++i) {
            const u32 child = number * 3 + i + 1;
            ge::jobs::run([&sum = sums[i], child, depth] { sum = wait_test_mixed(child, depth - 1); }, &counter,
                          {.priority = static_cast<Priority>(child % 3),
                           .stack = child % 7 == 0 ? JobStack::large : JobStack::small});
        }
        ge::jobs::wait(counter);
    }
    return number + sums[0] + sums[1] + sums[2];
}

u64 wait_test_mixed_alone(u32 number, u32 depth)
{
    u64 sum = number;
    for (u32 i = 0; depth != 0 && i < 3; ++i) {
        sum += wait_test_mixed_alone(number * 3 + i + 1, depth - 1);
    }
    return sum;
}

}  // namespace

TEST_CASE("wait: recursive fork and join stays within the default number of fibers")
{
    const WaitTestJobs jobs;
    CHECK(wait_test_fib(20) == 6765);  // from the main thread
    u64 result = 0;
    Counter counter;
    ge::jobs::run([&result] { result = wait_test_fib(20); }, &counter);
    ge::jobs::wait(counter);
    CHECK(result == 6765);
}

TEST_CASE("wait: fork and join with every priority and both stack sizes")
{
    for (const u32 workers : {1U, 2U, 4U, 15U}) {
        CAPTURE(workers);
        const WaitTestJobs jobs({.workers = workers, .small_fibers = 2000, .large_fibers = 500});
        for (int round = 0; round < 3; ++round) {
            CHECK(wait_test_mixed(0, 7) == wait_test_mixed_alone(0, 7));
        }
    }
}

TEST_CASE("run_and_wait: all jobs have run when it returns")
{
    const WaitTestJobs jobs;
    ge::jobs::run_and_wait({});
    int values[300] = {};
    JobDecl decls[300];
    for (int i = 0; i < 300; ++i) {
        decls[i] = {.entry = [](void* data) { *static_cast<int*>(data) += 1; }, .data = &values[i], .options = {}};
    }
    const auto all = [&] { ge::jobs::run_and_wait(ge::Span<const JobDecl>(decls, 300)); };
    all();
    Counter counter;
    ge::jobs::run([&all] { all(); }, &counter);
    ge::jobs::wait(counter);
    {
        const WaitTestThread elsewhere(all);
    }
    int wrong = 0;
    for (const int value : values) {
        wrong += value == 3 ? 0 : 1;
    }
    CHECK(wrong == 0);
}

TEST_CASE("parallel_for: every item once, in the batches that batch_count() promises")
{
    const WaitTestJobs jobs({.workers = 4, .queue_capacity = 8});  // far fewer slots than batches
    const auto check = [](u32 count, u32 batch_size, Priority priority) {
        const auto items = std::make_unique<std::atomic<u32>[]>(count + 1);
        std::atomic<u32> batches{0};
        std::atomic<u32> wrong{0};
        ge::jobs::parallel_for(
            count, batch_size,
            [&](JobRange range) {
                ++batches;
                const u32 left = count - range.begin;
                wrong += range.begin == range.batch * batch_size ? 0 : 1;
                wrong += range.end - range.begin == (left < batch_size ? left : batch_size) ? 0 : 1;
                for (u32 i = range.begin; i < range.end; ++i) {
                    ++items[i];
                }
            },
            priority);
        for (u32 i = 0; i < count; ++i) {
            wrong += items[i] == 1 ? 0 : 1;
        }
        CAPTURE(count);
        CAPTURE(batch_size);
        CHECK(wrong == 0);
        CHECK(batches == ge::jobs::batch_count(count, batch_size));
    };
    const auto check_all = [&] {
        for (const u32 count : {0U, 1U, 63U, 64U, 65U, 1000U, 100'000U}) {
            for (const u32 batch_size : {1U, 7U, 64U, 1'000'000U, 0xffff'ffffU}) {
                check(count, batch_size, static_cast<Priority>(count % 3));
            }
        }
    };
    SUBCASE("on the main thread")
    {
        check_all();
    }
    SUBCASE("in a job")
    {
        Counter counter;
        ge::jobs::run([&] { check_all(); }, &counter);
        ge::jobs::wait(counter);
    }
    SUBCASE("on another thread")
    {
        const WaitTestThread elsewhere(check_all);
    }
}

TEST_CASE("parallel_for: the last items before 2^32")
{
    const WaitTestJobs jobs({.workers = 4});
    std::atomic<u64> items{0};
    std::atomic<u32> last_end{0};
    ge::jobs::parallel_for(0xffff'ffff, 0x1000'0000, [&](JobRange range) {
        items += range.end - range.begin;
        if (range.batch == 15) {
            last_end = range.end;
        }
    });
    CHECK(items == 0xffff'ffff);
    CHECK(last_end == 0xffff'ffff);
}

TEST_CASE("parallel_for: all threads take part, and loops can be nested")
{
    const WaitTestJobs jobs({.workers = 3});
    // Four batches that wait for each other need the three workers and the caller.
    std::atomic<u32> arrived{0};
    ge::jobs::parallel_for(4, 1, [&](JobRange) {
        ++arrived;
        wait_test_until([&] { return arrived == 4; });
    });
    CHECK(arrived == 4);

    std::atomic<u32> items{0};
    ge::jobs::parallel_for(40, 1, [&](JobRange) {
        ge::jobs::parallel_for(100, 9, [&](JobRange range) { items += range.end - range.begin; });
    });
    CHECK(items == 4000);
}

TEST_CASE("wait: at the moment the main thread goes to sleep")
{
    // One job, that ends anywhere between the main thread's first look and its sleep.
    u64 spin_ns = 99;
    SUBCASE("asleep at once")
    {
        spin_ns = 0;
    }
    SUBCASE("after a short spin")
    {
        spin_ns = 1;
    }
    const WaitTestJobs jobs({.workers = 1}, spin_ns);
    const WaitTestTime time;
    for (u32 round = 0; round < 60'000 && !time.is_up(); ++round) {
        std::atomic<bool> started{false};
        Counter counter;
        ge::jobs::run(
            [&started, round] {
                started = true;
                wait_test_spin(round % 200);
            },
            &counter);
        while (!started) {
            _mm_pause();
        }
        ge::jobs::wait(counter);
    }
    CHECK(true);  // a lost wake is a hang
}

#if !defined(_WIN32)
TEST_CASE("wait: a waiting main thread and a waiting job use no CPU time")
{
    const WaitTestJobs jobs({.workers = 4});
    Counter event;
    event.add();
    Counter all;
    ge::jobs::run([&event] { ge::jobs::wait(event); }, &all);
    std::atomic<long> used_ms{-1};
    const WaitTestThread elsewhere([&] {
        const auto cpu_ms = [] {
            timespec time{};
            clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &time);
            return time.tv_sec * 1000 + time.tv_nsec / 1'000'000;
        };
        ge::os::this_thread::sleep(20'000'000);
        const long before = cpu_ms();
        ge::os::this_thread::sleep(200'000'000);
        used_ms = cpu_ms() - before;
        event.done();
    });
    ge::jobs::wait(all);
    CHECK(used_ms >= 0);
    CHECK(used_ms < 60);
}
#endif

namespace {

void wait_test_too_many(JobStack stack)
{
    const WaitTestJobs jobs({.workers = 1, .small_fibers = 3, .large_fibers = 3});
    Counter event;
    event.add();
    // Three, and all that the two threads could use or keep for themselves.
    for (int i = 0; i < 3 + 2 * 5 + 1; ++i) {
        ge::jobs::run([&event] { ge::jobs::wait(event); }, nullptr, {.stack = stack});
    }
    ge::os::this_thread::sleep(10'000'000'000);
}

#if GE_ENABLE_ASSERTS

void wait_test_own_counter(bool on_main)
{
    const WaitTestJobs jobs({.workers = 1});
    Counter counter;
    if (on_main) {
        // The worker is busy, so the job runs inline, on the main thread's own stack.
        ge::jobs::run([] { ge::os::this_thread::sleep(1'000'000'000); });
        ge::os::this_thread::sleep(10'000'000);
    }
    ge::jobs::run([&counter] { ge::jobs::wait(counter); }, &counter);
    if (!on_main) {
        ge::os::this_thread::sleep(1'000'000'000);
    }
    ge::jobs::wait(counter);
}

void wait_test_open_scope(bool tag)
{
    const WaitTestJobs jobs({.workers = 1});
    Counter counter;
    ge::jobs::run(
        [tag] {
            Counter none;
            if (tag) {
                const ge::MemoryTagScope scope(ge::MemoryTag::jobs);
                ge::jobs::wait(none);
            } else {
                const ge::LogPrefixScope scope("job");
                ge::jobs::wait(none);
            }
        },
        &counter);
    wait_test_until([&] { return counter.value() == 0; });
}

void wait_test_too_high()
{
    Counter counter;
    counter.add((1U << 30) - 1);
    counter.add(1);
}

void wait_test_destroy_waited_for()
{
    // As if done() had not told the waiter yet.
    Counter counter;
    CounterAccess::state(counter).store(CounterAccess::kHasWaiters);
}

#endif  // GE_ENABLE_ASSERTS

}  // namespace

TEST_CASE("wait: more waiting jobs than fibers is fatal in every configuration, and named")
{
    GE_EXPECT_DEATH(wait_test_too_many(JobStack::small), "out of small fibers (64 KiB stacks): more than 3 jobs");
    GE_EXPECT_DEATH(wait_test_too_many(JobStack::large), "out of large fibers (512 KiB stacks): more than 3 jobs");
}

#if GE_ENABLE_ASSERTS
TEST_CASE("wait: misuse is asserted")
{
    GE_EXPECT_DEATH(wait_test_own_counter(false), "waits for the counter that counts itself");
    GE_EXPECT_DEATH(wait_test_own_counter(true), "waits for the counter that counts itself");
    GE_EXPECT_DEATH(wait_test_open_scope(true), "with a MemoryTagScope or LogPrefixScope open");
    GE_EXPECT_DEATH(wait_test_open_scope(false), "with a MemoryTagScope or LogPrefixScope open");
    GE_EXPECT_DEATH(wait_test_too_high(), "counts at most 1073741823");
    GE_EXPECT_DEATH(wait_test_destroy_waited_for(), "destroyed while somebody waited");
}
#endif  // GE_ENABLE_ASSERTS
