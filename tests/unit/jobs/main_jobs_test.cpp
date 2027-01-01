// F6.7: run_on_main() and run_main_jobs(): main-thread jobs run on the main thread, in order
// and before other jobs, and stay there when they wait.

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
using ge::jobs::JobDecl;
using ge::jobs::JobsDesc;
using ge::jobs::JobStack;
using ge::jobs::Priority;
using ge::jobs::detail::CounterAccess;
using ge::jobs::detail::current_worker;
using ge::jobs::detail::g_scheduler;
using ge::jobs::detail::kSpinNanoseconds;

namespace {

// spin_ns: as in run_test.cpp.
struct MainTestJobs {
    explicit MainTestJobs(const JobsDesc& desc = {}, u64 spin_ns = kSpinNanoseconds)
    {
        g_scheduler.spin_ns = spin_ns;
        REQUIRE(
            ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
        REQUIRE(ge::jobs::initialize(desc));
    }
    ~MainTestJobs()
    {
        ge::jobs::shutdown();
        g_scheduler.spin_ns = kSpinNanoseconds;
        ge::os::shutdown();
    }
};

// Not wait(): the main thread runs no job meanwhile.
template <class Condition>
void main_test_until(const Condition& condition)
{
    while (!condition()) {
        ge::os::this_thread::yield();
    }
}

bool main_test_has_waiter(Counter& counter)
{
    const u32 state = CounterAccess::state(counter).load(std::memory_order_acquire);
    return (state & CounterAccess::kHasWaiters) != 0 && (state & CounterAccess::kLocked) == 0;
}

// Runs fn on a thread that is not one of the scheduler's.
template <class Fn>
class MainTestThread {
public:
    explicit MainTestThread(const Fn& fn) : m_fn(fn)
    {
        REQUIRE(m_thread.create({.entry = [](void* data) { static_cast<MainTestThread*>(data)->m_fn(); },
                                 .user_data = this,
                                 .name = "elsewhere"}));
    }
    ~MainTestThread() { m_thread.join(); }
    MainTestThread(const MainTestThread&) = delete;
    MainTestThread& operator=(const MainTestThread&) = delete;

private:
    Fn m_fn;
    ge::os::Thread m_thread;
};

// Keeps the workers busy, so that only the main thread can run a job.
struct MainTestGate {
    std::atomic<u32> inside{0};
    std::atomic<bool> open{false};
    Counter counter;

    explicit MainTestGate(u32 workers)
    {
        for (u32 i = 0; i < workers; ++i) {
            ge::jobs::run(
                [this] {
                    ++inside;
                    main_test_until([this] { return open.load(); });
                },
                &counter);
        }
        main_test_until([this, workers] { return inside == workers; });
    }
    ~MainTestGate()
    {
        open = true;
        main_test_until([this] { return counter.value() == 0; });
    }
    MainTestGate(const MainTestGate&) = delete;
    MainTestGate& operator=(const MainTestGate&) = delete;
};

// Which jobs ran, in order, and how many of them not on the main thread.
struct MainTestLog {
    const u32 main_thread = ge::os::this_thread::id();
    u32 count = 0;
    u32 entries[64] = {};
    std::atomic<u32> elsewhere{0};

    void add(u32 entry)
    {
        elsewhere += ge::os::this_thread::id() == main_thread ? 0 : 1;
        entries[count++] = entry;
    }
};

}  // namespace

TEST_CASE("main jobs: run at run_main_jobs(), in the order they were queued, and not before")
{
    const MainTestJobs jobs({.workers = 2});
    MainTestLog log;
    Counter all;
    ge::jobs::run_main_jobs();  // nothing to do
    for (u32 round = 0; round < 100; ++round) {
        log.count = 0;
        // From the main thread, a job and another thread; the last as a JobDecl.
        ge::jobs::run_on_main([&log] { log.add(1); }, &all);
        Counter queued;
        ge::jobs::run([&] { ge::jobs::run_on_main([&log] { log.add(2); }, &all); }, &queued);
        main_test_until([&] { return queued.value() == 0; });
        {
            const MainTestThread elsewhere([&] {
                ge::jobs::run_on_main({.entry = [](void* data) { static_cast<MainTestLog*>(data)->add(3); },
                                       .data = &log,
                                       .options = {.priority = Priority::high}},  // no effect
                                      &all);
            });
        }
        CHECK(all.value() == 3);
        CHECK(log.count == 0);
        ge::jobs::run_main_jobs();
        CHECK(all.value() == 0);
        REQUIRE(log.count == 3);
        for (u32 i = 0; i < 3; ++i) {
            CHECK(log.entries[i] == i + 1);
        }
        CHECK(log.elsewhere == 0);
        CHECK(current_worker()->running == nullptr);
    }
}

TEST_CASE("main jobs: run_main_jobs() runs no other jobs, and leaves those queued meanwhile for the next call")
{
    const MainTestJobs jobs({.workers = 1});
    MainTestLog log;
    u32 ran_other = 0;
    Counter all;
    {
        const MainTestGate gate(1);
        ge::jobs::run([&ran_other] { ++ran_other; }, &all);
        ge::jobs::run_on_main(
            [&] {
                log.add(1);
                ge::jobs::run_on_main([&log] { log.add(3); }, &all);
            },
            &all);
        ge::jobs::run_on_main([&log] { log.add(2); }, &all);
        ge::jobs::run_main_jobs();
        CHECK(log.count == 2);
        CHECK(ran_other == 0);
        ge::jobs::run_main_jobs();
        CHECK(log.count == 3);
        CHECK(ran_other == 0);
    }
    for (u32 i = 0; i < log.count; ++i) {
        CHECK(log.entries[i] == i + 1);
    }
    ge::jobs::wait(all);
}

TEST_CASE("main jobs: the waiting main thread runs them before all others")
{
    const MainTestJobs jobs({.workers = 1});
    const MainTestGate gate(1);
    MainTestLog log;
    Counter all;
    {
        const MainTestThread elsewhere([&] {
            ge::jobs::run([&log] { log.add(3); }, &all, {.priority = Priority::high});
            ge::jobs::run_on_main([&log] { log.add(1); }, &all);
            ge::jobs::run_on_main([&log] { log.add(2); }, &all);
        });
    }
    ge::jobs::wait(all);
    REQUIRE(log.count == 3);
    for (u32 i = 0; i < 3; ++i) {
        CHECK(log.entries[i] == i + 1);
    }
    CHECK(log.elsewhere == 0);
}

namespace {

// A main-thread job on either stack that waits for event.
struct MainTestWaiter {
    Counter event;
    std::atomic<u32> before{0};
    std::atomic<u32> after{0};
    bool intact = false;
    bool large = false;

    void queue(JobStack stack, Counter& counter)
    {
        event.add();
        ge::jobs::run_on_main({.entry = [](void* data) { static_cast<MainTestWaiter*>(data)->body(); },
                               .data = this,
                               .options = {.stack = stack}},
                              &counter);
    }

private:
    void body()
    {
        volatile unsigned char block[4096];
        for (u32 i = 0; i < sizeof(block); ++i) {
            block[i] = static_cast<unsigned char>(i * 7);
        }
        large = current_worker()->running->stack == JobStack::large;
        before = ge::os::this_thread::id();
        ge::jobs::wait(event);
        after = ge::os::this_thread::id();
        intact = true;
        for (u32 i = 0; i < sizeof(block); ++i) {
            intact = intact && block[i] == static_cast<unsigned char>(i * 7);
        }
    }
};

}  // namespace

TEST_CASE("main jobs: one that waits does not hold up run_main_jobs(), and goes on on the main thread")
{
    const MainTestJobs jobs({.workers = 2});
    const u32 main_thread = ge::os::this_thread::id();
    for (u32 round = 0; round < 400; ++round) {
        CAPTURE(round);
        const JobStack stack = round % 2 == 0 ? JobStack::small : JobStack::large;
        MainTestWaiter waiter;
        Counter all;
        waiter.queue(stack, all);
        u32 behind = 0;
        ge::jobs::run_on_main([&behind] { ++behind; }, &all);
        ge::jobs::run_main_jobs();
        CHECK(waiter.before == main_thread);
        CHECK(behind == 1);
        CHECK(main_test_has_waiter(waiter.event));
        ge::jobs::run_main_jobs();  // nothing it could go on with

        // Three ways to let it go on, and two to have the main thread do it.
        const auto finish = [&] { waiter.event.done(); };
        Counter finished;
        if (round % 3 == 0) {
            finish();
        } else if (round % 3 == 1) {
            ge::jobs::run([&finish] { finish(); }, &finished);
            main_test_until([&] { return finished.value() == 0; });
        } else {
            const MainTestThread elsewhere(finish);
        }
        for (u32 i = 0; i < 20; ++i) {  // idle workers would take it if they could
            _mm_pause();
        }
        CHECK(waiter.after == 0);
        if (round % 4 < 2) {
            ge::jobs::run_main_jobs();
        } else {
            ge::jobs::wait(all);
        }
        CHECK(all.value() == 0);
        CHECK(waiter.after == main_thread);
        CHECK(waiter.intact);
        CHECK(waiter.large == (stack == JobStack::large));
        CHECK(current_worker()->running == nullptr);
    }
}

TEST_CASE("main jobs: an ordinary job that runs inline in one, and waits, does not take it to a worker")
{
    const MainTestJobs jobs({.workers = 2});
    const u32 main_thread = ge::os::this_thread::id();
    for (u32 round = 0; round < 200; ++round) {
        Counter event;
        event.add();
        Counter all;
        bool is_inline = false;
        u32 inner_after = 0;
        std::atomic<u32> outer_after{0};
        {
            const MainTestGate gate(2);
            ge::jobs::run_on_main(
                [&] {
                    const auto* const fiber = current_worker()->running;
                    Counter mine;
                    ge::jobs::run(
                        [&, fiber] {
                            is_inline = current_worker()->running == fiber;
                            ge::jobs::wait(event);
                            inner_after = ge::os::this_thread::id();
                        },
                        &mine);
                    ge::jobs::wait(mine);
                    outer_after = ge::os::this_thread::id();
                },
                &all);
            ge::jobs::run_main_jobs();
        }
        CHECK(is_inline);
        event.done();  // the workers are free now
        for (u32 i = 0; i < 100; ++i) {
            _mm_pause();
        }
        ge::jobs::wait(all);
        CHECK(inner_after == main_thread);
        CHECK(outer_after == main_thread);
    }
}

TEST_CASE("main jobs: a fiber that ran one is free for every thread again")
{
    const MainTestJobs jobs({.workers = 1});
    const u32 main_thread = ge::os::this_thread::id();
    for (const JobStack stack : {JobStack::small, JobStack::large}) {
        // The main thread runs both on the same fiber: the main-thread job, and an ordinary one
        // that waits. The second can go on on the worker while the main thread is busy here.
        Counter event;
        event.add();
        Counter first;
        first.add();
        Counter all;
        std::atomic<u32> after{0};
        {
            const MainTestGate gate(1);
            ge::jobs::run_on_main({.entry = [](void*) {}, .data = nullptr, .options = {.stack = stack}}, &all);
            ge::jobs::run(
                [&] {
                    first.done();
                    ge::jobs::wait(event);
                    after = ge::os::this_thread::id();
                },
                &all, {.stack = stack});
            ge::jobs::wait(first);
        }
        event.done();
        main_test_until([&] { return all.value() == 0; });
        CHECK(after != 0);
        CHECK(after != main_thread);
    }
}

TEST_CASE("main jobs: reach the main thread whether it spins, sleeps or is between the two")
{
    u64 spin_ns = 0;
    SUBCASE("asleep at once")
    {
        spin_ns = 0;
    }
    SUBCASE("after a short spin")
    {
        spin_ns = 1;
    }
    SUBCASE("it only spins")
    {
        spin_ns = 3'600'000'000'000;
    }
    const MainTestJobs jobs({.workers = 2}, spin_ns);
    const u32 main_thread = ge::os::this_thread::id();
    std::atomic<u32> elsewhere{0};
    Counter all;
    // A lost wake is a hang: nothing else wakes the main thread.
    const auto ask = [&] {
        const auto start = std::chrono::steady_clock::now();
        for (u32 round = 0; round < 20'000 && std::chrono::steady_clock::now() - start < std::chrono::seconds(1);
             ++round) {
            Counter answered;
            ge::jobs::run_on_main([&] { elsewhere += ge::os::this_thread::id() == main_thread ? 0 : 1; }, &answered);
            ge::jobs::wait(answered);
            for (u32 i = 0; i < round % 200; ++i) {
                _mm_pause();
            }
        }
    };
    ge::jobs::run([&ask] { ask(); }, &all);
    ge::jobs::wait(all);
    all.add();
    const MainTestThread thread([&] {
        ask();
        all.done();
    });
    ge::jobs::wait(all);
    CHECK(elsewhere == 0);
}

TEST_CASE("main jobs: disturb no idle worker")
{
    const MainTestJobs jobs({.workers = 2}, 3'600'000'000'000);
    const auto spinning = [] { return g_scheduler.spinning.words[0].load(); };
    Counter all;
    all.add();
    u32 on = 99;
    u64 during = 0;
    const MainTestThread elsewhere([&] {
        main_test_until([&] { return spinning() == 0b111; });
        ge::jobs::run_on_main([&] {
            on = current_worker()->index;
            during = spinning();
            all.done();
        });
    });
    ge::jobs::wait(all);
    CHECK(on == 0);
    CHECK(during == 0b110);
}

TEST_CASE("main jobs: one that can go on wakes no worker")
{
    const MainTestJobs jobs({.workers = 2}, 0);
    const auto asleep = [] { return g_scheduler.sleeping.words[0].load(); };
    Counter event;
    event.add();
    Counter all;
    ge::jobs::run_on_main([&event] { ge::jobs::wait(event); }, &all);
    ge::jobs::run_main_jobs();
    main_test_until([&] { return asleep() == 0b110; });
    event.done();
    CHECK(asleep() == 0b110);
    ge::jobs::run_main_jobs();
    CHECK(all.value() == 0);
}

TEST_CASE("main jobs: none is lost while the main thread runs out of jobs")
{
    u64 spin_ns = 0;
    SUBCASE("and goes to sleep")
    {
        spin_ns = 0;
    }
    SUBCASE("and starts to spin")
    {
        spin_ns = 3'600'000'000'000;
    }
    const MainTestJobs jobs({.workers = 1}, spin_ns);
    Counter all;
    all.add();
    const MainTestThread elsewhere([&] {
        // The second job comes at every moment from before the first one runs to after the main
        // thread is idle again. If it is lost, this hangs: nothing else wakes the main thread.
        const auto start = std::chrono::steady_clock::now();
        for (u32 round = 0; round < 200'000 && std::chrono::steady_clock::now() - start < std::chrono::seconds(1);
             ++round) {
            std::atomic<u32> ran{0};
            ge::jobs::run_on_main([&ran] { ++ran; });
            if (round % 2 == 0) {
                while (ran.load() == 0) {
                }
            }
            for (u32 i = 0; i < round / 2 % 64; ++i) {
                static_cast<void>(ran.load());
            }
            ge::jobs::run_on_main([&ran] { ++ran; });
            while (ran.load() != 2) {
                _mm_pause();
            }
        }
        all.done();
    });
    ge::jobs::wait(all);
    CHECK(all.value() == 0);
}

TEST_CASE("main jobs: mixed with jobs, loops and waits from everywhere")
{
    const MainTestJobs jobs({.workers = 4});
    const u32 main_thread = ge::os::this_thread::id();
    std::atomic<u32> wrong{0};
    std::atomic<u32> ran{0};
    std::atomic<u32> items{0};
    const auto check = [&] { wrong += ge::os::this_thread::id() == main_thread ? 0 : 1; };
    const auto start = std::chrono::steady_clock::now();
    u32 rounds = 0;
    for (; rounds < 300 && std::chrono::steady_clock::now() - start < std::chrono::seconds(2); ++rounds) {
        Counter all;
        for (u32 i = 0; i < 20; ++i) {
            ge::jobs::run(
                [&, i] {
                    Counter mine;
                    ge::jobs::run_on_main(
                        [&] {
                            check();
                            ge::jobs::parallel_for(8, 1, [&](ge::jobs::JobRange) { ++items; });
                            check();
                            Counter inner;
                            ge::jobs::run([&ran] { ++ran; }, &inner);
                            ge::jobs::run_on_main([&] { check(); }, &inner);
                            ge::jobs::wait(inner);
                            check();
                        },
                        &mine);
                    if (i % 2 == 0) {
                        ge::jobs::wait(mine);
                    } else {
                        Counter own;
                        ge::jobs::run([&ran] { ++ran; }, &own);
                        ge::jobs::wait(own);
                        ge::jobs::wait(mine);
                    }
                    ++ran;
                },
                &all,
                {.priority = static_cast<Priority>(i % 3), .stack = i % 5 == 0 ? JobStack::large : JobStack::small});
        }
        if (rounds % 2 == 0) {
            while (all.value() != 0) {  // a main thread that never waits
                ge::jobs::run_main_jobs();
            }
        } else {
            ge::jobs::wait(all);
        }
    }
    CHECK(wrong == 0);
    CHECK(items == rounds * 20 * 8);
    CHECK(ran == rounds * (20 + 20 + 10));
}

TEST_CASE("main jobs: shutdown runs those that are left, and everything they start")
{
    for (u32 round = 0; round < 100; ++round) {
        std::atomic<u32> ran{0};
        std::atomic<u32> wrong{0};
        const u32 main_thread = ge::os::this_thread::id();
        const auto on_main = [&] {
            ++ran;
            wrong += ge::os::this_thread::id() == main_thread ? 0 : 1;
        };
        // Outlive shutdown(), which runs the last of the jobs.
        Counter event;
        Counter answered;
        {
            const MainTestJobs jobs({.workers = 1 + round % 3});
            ge::jobs::run_on_main([&] {
                on_main();
                // Nobody but the main thread is left to run these, low priority or not.
                ge::jobs::run([&ran] { ++ran; }, nullptr, {.priority = Priority::low});
                ge::jobs::run([&ran] { ++ran; }, &event, {.stack = JobStack::large});
                ge::jobs::wait(event);
                on_main();
            });
            ge::jobs::run([&] {
                ge::jobs::run_on_main([&] { on_main(); }, &answered);
                ge::jobs::wait(answered);
                ++ran;
            });
        }
        CHECK(ran == 6);
        CHECK(wrong == 0);
        CHECK(event.value() == 0);
    }
}

namespace {

void main_test_overfill()
{
    const MainTestJobs jobs({.workers = 1, .queue_capacity = 4});
    for (u32 i = 0; i < 5; ++i) {
        ge::jobs::run_on_main([] {});
    }
}

#if GE_ENABLE_ASSERTS

void main_test_run_in_job(bool on_main)
{
    const MainTestJobs jobs({.workers = 1});
    Counter counter;
    if (on_main) {
        ge::jobs::run_on_main([] { ge::jobs::run_main_jobs(); }, &counter);
        ge::jobs::run_main_jobs();
    } else {
        ge::jobs::run([] { ge::jobs::run_main_jobs(); }, &counter);
        main_test_until([&] { return counter.value() == 0; });
    }
}

void main_test_no_entry()
{
    const MainTestJobs jobs({.workers = 1});
    ge::jobs::run_on_main(JobDecl{});
}

#endif  // GE_ENABLE_ASSERTS

}  // namespace

TEST_CASE("main jobs: a full queue is fatal in every configuration, and named")
{
    GE_EXPECT_DEATH(main_test_overfill(), "queue of main-thread jobs is full: it holds 4 jobs");
}

#if GE_ENABLE_ASSERTS
TEST_CASE("main jobs: misuse is asserted")
{
    GE_EXPECT_DEATH(main_test_run_in_job(true), "for the main thread's own code");
    GE_EXPECT_DEATH(main_test_run_in_job(false), "for the main thread's own code");
    GE_EXPECT_DEATH(main_test_no_entry(), "JobDecl::entry is required");
    GE_EXPECT_DEATH(ge::jobs::run_on_main([] {}), "before jobs::initialize()");
    GE_EXPECT_DEATH(ge::jobs::run_main_jobs(), "before jobs::initialize()");
}
#endif  // GE_ENABLE_ASSERTS
