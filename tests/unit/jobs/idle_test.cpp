// F6.6: threads without jobs: they spin for a while, and then sleep. Who gets a new job, and
// that a job that comes while a thread changes from one to the other is not missed (more of
// that in run_test.cpp and wait_test.cpp, with short spins).

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>

#include <immintrin.h>

#include "Scheduler.h"
#include "ge/base/Bits.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Thread.h"

using ge::u32;
using ge::u64;
using ge::jobs::Counter;
using ge::jobs::JobsDesc;
using ge::jobs::detail::current_worker;
using ge::jobs::detail::g_scheduler;
using ge::jobs::detail::kSpinNanoseconds;

namespace {

// An hour: the threads spin until the test is over.
constexpr u64 kIdleTestForever = 3'600'000'000'000;

struct IdleTestJobs {
    IdleTestJobs(const JobsDesc& desc, u64 spin_ns)
    {
        g_scheduler.spin_ns = spin_ns;
        REQUIRE(
            ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
        REQUIRE(ge::jobs::initialize(desc));
    }
    ~IdleTestJobs()
    {
        ge::jobs::shutdown();
        g_scheduler.spin_ns = kSpinNanoseconds;
        ge::os::shutdown();
    }
};

template <class Condition>
void idle_test_until(const Condition& condition)
{
    while (!condition()) {
        ge::os::this_thread::yield();
    }
}

// Keeps the jobs inside until opened, and knows which threads they are on.
struct IdleTestGate {
    std::atomic<u64> threads{0};
    std::atomic<bool> open{false};

    void pass()
    {
        threads |= u64{1} << current_worker()->index;
        idle_test_until([this] { return open.load(); });
    }
};

// Runs fn on a thread that is not one of the scheduler's.
template <class Fn>
class IdleTestThread {
public:
    explicit IdleTestThread(const Fn& fn) : m_fn(fn)
    {
        REQUIRE(m_thread.create({.entry = [](void* data) { static_cast<IdleTestThread*>(data)->m_fn(); },
                                 .user_data = this,
                                 .name = "elsewhere"}));
    }
    ~IdleTestThread() { m_thread.join(); }
    IdleTestThread(const IdleTestThread&) = delete;
    IdleTestThread& operator=(const IdleTestThread&) = delete;

private:
    Fn m_fn;
    ge::os::Thread m_thread;
};

u64 idle_test_spinning()
{
    return g_scheduler.spinning.words[0].load();
}

u64 idle_test_sleeping()
{
    return g_scheduler.sleeping.words[0].load();
}

}  // namespace

TEST_CASE("idle: new jobs go to as many spinning threads as there are jobs, the lowest-numbered first")
{
    // All at once. One by one, a thread that empties the queue just as the next job comes may
    // call one more. A thread's bit is also visible just before its last look at the queues:
    // if the jobs come then, it finds them by itself, and that round says nothing.
    const IdleTestJobs jobs({.workers = 4}, kIdleTestForever);
    u32 undisturbed = 0;
    for (u32 round = 0; round < 200; ++round) {
        idle_test_until([] { return idle_test_spinning() == 0b11110; });
        IdleTestGate gate;
        Counter counter;
        const ge::jobs::JobDecl decl{
            .entry = [](void* data) { static_cast<IdleTestGate*>(data)->pass(); }, .data = &gate, .options = {}};
        const ge::jobs::JobDecl both[] = {decl, decl};
        ge::jobs::run(both, &counter);
        const u64 left = idle_test_spinning();
        idle_test_until([&] { return ge::popcount(gate.threads.load()) == 2; });
        if (left == 0b11000 && gate.threads == 0b00110 && idle_test_spinning() == 0b11000) {
            ++undisturbed;
        }
        CHECK(idle_test_sleeping() == 0);
        gate.open = true;
        idle_test_until([&] { return counter.value() == 0; });
    }
    CHECK(undisturbed > 100);
}

TEST_CASE("idle: a spinning thread is chosen before a sleeping one")
{
    // Worker 2 has just had a job and spins; worker 1, which would come first, sleeps. On a
    // busy machine worker 2 can fall asleep before the job comes, so that round says nothing.
    const IdleTestJobs jobs({.workers = 2}, 20'000'000);
    u32 rounds = 0;
    for (u32 tries = 0; rounds < 5 && tries < 200; ++tries) {
        IdleTestGate first;
        IdleTestGate second;
        Counter counter;
        ge::jobs::run([&first] { first.pass(); }, &counter);
        ge::jobs::run([&second] { second.pass(); }, &counter);
        idle_test_until([&] { return (first.threads | second.threads) == 0b110; });
        IdleTestGate& of_worker_1 = first.threads == 0b010 ? first : second;
        IdleTestGate& of_worker_2 = first.threads == 0b010 ? second : first;
        of_worker_1.open = true;
        idle_test_until([] { return idle_test_sleeping() == 0b010; });
        of_worker_2.open = true;
        idle_test_until([&] { return counter.value() == 0; });
        idle_test_until([] { return ((idle_test_spinning() | idle_test_sleeping()) & 0b100) != 0; });
        u32 on = 0;
        ge::jobs::run([&on] { on = current_worker()->index; }, &counter);
        const bool woke_worker_1 = (idle_test_sleeping() & 0b010) == 0;
        idle_test_until([&] { return counter.value() == 0; });
        if (!woke_worker_1) {
            CHECK(on == 2);
            ++rounds;
        }
    }
    CHECK(rounds == 5);
}

TEST_CASE("idle: a thread that looked for a job in vain spins again")
{
    const IdleTestJobs jobs({.workers = 1}, kIdleTestForever);
    u32 ran = 0;
    for (u32 round = 0; round < 20'000; ++round) {
        // The main thread often takes back its own job first.
        Counter counter;
        ge::jobs::run([&ran] { ++ran; }, &counter);
        ge::jobs::wait(counter);
    }
    CHECK(ran == 20'000);
    idle_test_until([] { return idle_test_spinning() == 0b10; });
    CHECK(idle_test_sleeping() == 0);
}

TEST_CASE("idle: a thread that runs a job does not count as idle, also if it found it as its spin began")
{
    // Worker 1 is claimed for the job, and worker 2, which has just finished one, can be
    // faster. Then nobody but worker 2 itself takes back its bit.
    const IdleTestJobs jobs({.workers = 2}, kIdleTestForever);
    std::atomic<u32> counted{0};
    const auto start = std::chrono::steady_clock::now();
    for (u32 round = 0; round < 60'000 && std::chrono::steady_clock::now() - start < std::chrono::seconds(2); ++round) {
        Counter counter;
        for (u32 i = 0; i < 4; ++i) {
            ge::jobs::run(
                [&counted] {
                    for (u32 look = 0; look < 20; ++look) {
                        _mm_pause();
                    }
                    counted += (idle_test_spinning() >> current_worker()->index) & 1;
                },
                &counter);
        }
        idle_test_until([&] { return counter.value() == 0; });
    }
    CHECK(counted == 0);
}

TEST_CASE("idle: the main thread spins while it waits; it takes a job only if no worker is idle")
{
    const IdleTestJobs jobs({.workers = 1}, kIdleTestForever);
    Counter event;
    u32 with_worker = 99;
    u32 without_worker = 99;
    IdleTestGate gate;
    Counter held;
    event.add(2);
    {
        const IdleTestThread elsewhere([&] {
            idle_test_until([] { return idle_test_spinning() == 0b11; });
            ge::jobs::run([&] {
                with_worker = current_worker()->index;
                event.done();
            });
            idle_test_until([&] { return event.value() == 1 && idle_test_spinning() == 0b11; });
            ge::jobs::run([&] { gate.pass(); }, &held);
            idle_test_until([&] { return gate.threads == 0b10; });
            CHECK(idle_test_spinning() == 0b01);
            ge::jobs::run([&] {
                without_worker = current_worker()->index;
                event.done();
            });
        });
        ge::jobs::wait(event);
        CHECK(idle_test_spinning() == 0);  // its own code is no idle thread
        CHECK(idle_test_sleeping() == 0);
        gate.open = true;
        ge::jobs::wait(held);
    }
    CHECK(with_worker == 1);
    CHECK(without_worker == 0);
}

TEST_CASE("idle: the main thread stops spinning as soon as its counter is at 0")
{
    const IdleTestJobs jobs({.workers = 1}, kIdleTestForever);
    for (u32 round = 0; round < 200; ++round) {
        Counter event;
        event.add();
        const IdleTestThread elsewhere([&] {
            idle_test_until([] { return (idle_test_spinning() & 1) != 0; });
            event.done();
        });
        ge::jobs::wait(event);
        CHECK((idle_test_spinning() & 1) == 0);
    }
}

TEST_CASE("idle: shutdown does not wait for the end of a spin")
{
    for (u32 round = 0; round < 20; ++round) {
        const IdleTestJobs jobs({.workers = 4}, kIdleTestForever);
        idle_test_until([] { return idle_test_spinning() == 0b11110; });
    }
    CHECK(true);  // it would take an hour
}
