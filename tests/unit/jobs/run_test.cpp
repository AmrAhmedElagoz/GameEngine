// F6.4: jobs::run(): every job runs once, in the order of its priority, on the stack it
// asked for, and no worker sleeps while a job waits for one.

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <vector>

#include <immintrin.h>

#include "Scheduler.h"
#include "ge/base/Compiler.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/SystemInfo.h"
#include "ge/os/Thread.h"
#include "ge/test/DeathTest.h"

using ge::u32;
using ge::u64;
using ge::usize;
using ge::jobs::Counter;
using ge::jobs::JobDecl;
using ge::jobs::JobOptions;
using ge::jobs::JobsDesc;
using ge::jobs::JobStack;
using ge::jobs::Priority;

namespace {

// How long threads without jobs spin before they sleep. The tests that aim at the moment a
// thread falls asleep use no spin, or the shortest: one round of a few microseconds.
constexpr u64 kRunTestNoSpin = 0;
constexpr u64 kRunTestShortSpin = 1;
constexpr u64 kRunTestEndlessSpin = 3'600'000'000'000;

struct RunTestJobs {
    explicit RunTestJobs(const JobsDesc& desc = {}, u64 spin_ns = ge::jobs::detail::kSpinNanoseconds)
    {
        ge::jobs::detail::g_scheduler.spin_ns = spin_ns;
        REQUIRE(
            ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
        REQUIRE(ge::jobs::initialize(desc));
    }
    ~RunTestJobs()
    {
        ge::jobs::shutdown();
        ge::jobs::detail::g_scheduler.spin_ns = ge::jobs::detail::kSpinNanoseconds;
        ge::os::shutdown();
    }
};

// Not wait(), so that the main thread runs none of the jobs. A lost job or wake ends the
// test here, not in a hang.
template <class Condition>
[[nodiscard]] bool run_test_until(const Condition& condition)
{
    const auto start = std::chrono::steady_clock::now();
    for (u32 i = 0; !condition(); ++i) {
        if (i % 1024 == 1023) {
            ge::os::this_thread::yield();
            if (std::chrono::steady_clock::now() - start > std::chrono::seconds(20)) {
                return false;
            }
        }
        _mm_pause();
    }
    return true;
}

[[nodiscard]] bool run_test_finished(const Counter& counter)
{
    return run_test_until([&] { return counter.value() == 0; });
}

// The tests that aim at a moment repeat many times, which takes a fraction of a second. On
// an overloaded machine every round can wait for the OS: then fewer have to do.
class RunTestTime {
public:
    [[nodiscard]] bool is_up() const { return std::chrono::steady_clock::now() - m_start > std::chrono::seconds(2); }

private:
    std::chrono::steady_clock::time_point m_start = std::chrono::steady_clock::now();
};

// Keeps a worker busy until opened.
struct RunTestGate {
    std::atomic<u32> inside{0};
    std::atomic<bool> open{false};

    void pass()
    {
        ++inside;
        while (!open.load(std::memory_order_acquire)) {
            ge::os::this_thread::yield();
        }
    }
};

// Writes down in which order jobs ran.
struct RunTestLog {
    std::atomic<u32> count{0};
    u32 entries[64] = {};

    void add(u32 entry) { entries[count.fetch_add(1)] = entry; }
};

void run_test_spin(u64 nanoseconds)
{
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::nanoseconds(nanoseconds)) {
    }
}

// Runs fn on a thread that is not one of the workers.
template <class Fn>
void run_test_elsewhere(const Fn& fn)
{
    ge::os::Thread thread;
    REQUIRE(thread.create({.entry = [](void* data) { (*static_cast<const Fn*>(data))(); },
                           .user_data = const_cast<Fn*>(&fn),
                           .name = "elsewhere"}));
    thread.join();
}

}  // namespace

TEST_CASE("run: functions and lambdas run once each, with their data")
{
    const RunTestJobs jobs;
    Counter counter;

    int values[100] = {};
    JobDecl decls[100];
    for (int i = 0; i < 100; ++i) {
        decls[i] = {.entry = [](void* data) { *static_cast<int*>(data) += 1; },
                    .data = &values[i],
                    .options = {.priority = static_cast<Priority>(i % 3)}};
    }
    ge::jobs::run(ge::Span<const JobDecl>(decls, 100), &counter);
    ge::jobs::run(decls[7], &counter);
    ge::jobs::run(ge::Span<const JobDecl>(), &counter);  // does nothing
    REQUIRE(run_test_finished(counter));
    for (int i = 0; i < 100; ++i) {
        CHECK(values[i] == (i == 7 ? 2 : 1));
    }

    // The largest capture, and one that needs 16-byte alignment.
    struct Full {
        std::atomic<u64>* sum;
        u64 parts[5];
    };
    struct alignas(16) Aligned {
        std::atomic<u64>* sum;
    };
    std::atomic<u64> sum{0};
    const Full full{&sum, {1, 2, 3, 4, 5}};
    const Aligned aligned{&sum};
    static_assert(sizeof(full) == ge::jobs::kInlineCaptureBytes);
    for (int i = 0; i < 100; ++i) {
        ge::jobs::run([full] { *full.sum += full.parts[0] + full.parts[1] * full.parts[4] + full.parts[2]; }, &counter);
        ge::jobs::run([aligned] { *aligned.sum += reinterpret_cast<std::uintptr_t>(&aligned) % 16 == 0 ? 1000 : 0; },
                      &counter);
    }
    REQUIRE(run_test_finished(counter));
    CHECK(sum == 100 * (1 + 2 * 5 + 3) + 100 * 1000);

    std::atomic<bool> ran{false};
    ge::jobs::run([&ran] { ran = true; });  // without a counter
    CHECK(run_test_until([&] { return ran.load(); }));
}

TEST_CASE("run: high before normal before low, whoever queued them")
{
    const RunTestJobs jobs({.workers = 1});
    RunTestGate gate;
    RunTestLog log;
    Counter counter;
    const auto add = [&](Priority priority, u32 entry) {
        ge::jobs::run([&log, entry] { log.add(entry); }, &counter, {.priority = priority});
    };
    // The worker's own jobs, the main thread's, and another thread's, all while the one
    // worker is busy.
    ge::jobs::run(
        [&] {
            add(Priority::low, 30);
            add(Priority::low, 31);
            add(Priority::normal, 20);
            add(Priority::normal, 21);
            gate.pass();
        },
        &counter);
    REQUIRE(run_test_until([&] { return gate.inside == 1; }));
    add(Priority::low, 32);
    add(Priority::normal, 22);
    add(Priority::high, 10);
    add(Priority::high, 11);
    run_test_elsewhere([&] {
        add(Priority::low, 33);
        add(Priority::high, 12);
        add(Priority::high, 13);
        add(Priority::normal, 23);
    });
    gate.open = true;
    REQUIRE(run_test_finished(counter));
    // Per priority: the injected ones, the oldest first; the worker's own, the newest
    // first; then the main thread's, stolen, the oldest first.
    const u32 expected[] = {12, 13, 10, 11, 23, 21, 20, 22, 33, 31, 30, 32};
    REQUIRE(log.count == 12);
    for (u32 i = 0; i < 12; ++i) {
        CAPTURE(i);
        CHECK(log.entries[i] == expected[i]);
    }
}

TEST_CASE("run: on an efficiency core, normal and low come before high")
{
    if (!ge::os::cpu_topology().is_hybrid()) {
        return;
    }
    const RunTestJobs jobs;
    // Every worker waits in a gate of its own; then one efficiency core's gate opens.
    const u32 workers = ge::jobs::worker_count();
    std::vector<RunTestGate> gates(workers + 1);
    std::atomic<u32> efficiency_worker{0};
    Counter counter;
    const auto wait_in_gate = [&] {
        const ge::jobs::detail::Worker& self = *ge::jobs::detail::current_worker();
        if (self.takes_background_first) {
            efficiency_worker = self.index;
        }
        gates[self.index].pass();
    };
    for (u32 i = 0; i < workers; ++i) {
        ge::jobs::run([&wait_in_gate] { wait_in_gate(); }, &counter);
    }
    REQUIRE(run_test_until([&] {
        u32 inside = 0;
        for (const RunTestGate& gate : gates) {
            inside += gate.inside;
        }
        return inside == workers;
    }));
    RunTestLog log;
    Counter ordered;
    for (const Priority priority : {Priority::high, Priority::low, Priority::normal}) {
        ge::jobs::run([&log, priority] { log.add(static_cast<u32>(priority)); }, &ordered, {.priority = priority});
    }
    if (efficiency_worker != 0) {  // none if this process may only use performance cores
        gates[efficiency_worker].open = true;
        CHECK(run_test_finished(ordered));
        CHECK(log.entries[0] == static_cast<u32>(Priority::normal));
        CHECK(log.entries[1] == static_cast<u32>(Priority::low));
        CHECK(log.entries[2] == static_cast<u32>(Priority::high));
    }
    for (RunTestGate& gate : gates) {
        gate.open = true;
    }
    CHECK(run_test_finished(counter));
    CHECK(run_test_finished(ordered));
}

TEST_CASE("run: a worker that always has jobs of its own still takes another thread's")
{
    const RunTestJobs jobs({.workers = 1});
    struct Chain {
        std::atomic<bool> stop{false};
        Counter counter;
        void next()
        {
            if (!stop) {
                ge::jobs::run([this] { next(); }, &counter);
            }
        }
    } chain;
    chain.next();
    std::atomic<bool> ran{false};
    run_test_elsewhere([&] { ge::jobs::run([&ran] { ran = true; }); });
    CHECK(run_test_until([&] { return ran.load(); }));
    chain.stop = true;
    CHECK(run_test_finished(chain.counter));
}

namespace {

// As many jobs as workers, each of which waits until all of them run: this only ends if
// every worker takes one. Where from: the main thread, a worker or another thread.
void run_test_all_workers_come(u32 workers, int rounds, int from, u64 spin_ns)
{
    const RunTestJobs jobs({.workers = workers, .small_fibers = 0, .large_fibers = 0, .queue_capacity = 128}, spin_ns);
    // Each round starts a little later after the last one, in steps of 10 ns: so some jobs
    // come between a worker's last look at the queues and its sleep. With a short spin that
    // is later, and the steps are longer.
    const u64 step = spin_ns == kRunTestShortSpin ? 50 : 10;
    const RunTestTime time;
    for (int round = 0; round < rounds && !time.is_up(); ++round) {
        std::atomic<u32> arrived{0};
        std::atomic<bool> give_up{false};
        Counter counter;
        const auto meet = [&, workers] {
            ++arrived;
            while (arrived.load(std::memory_order_relaxed) < workers && !give_up.load(std::memory_order_relaxed)) {
                ge::os::this_thread::yield();
            }
        };
        const auto queue = [&](u32 count) {
            if (round % 2 == 0) {  // all at once
                using Meet = decltype(meet);
                std::vector<JobDecl> decls(count);
                for (JobDecl& decl : decls) {
                    decl = {.entry = [](void* data) { (*static_cast<const Meet*>(data))(); },
                            .data = const_cast<void*>(static_cast<const void*>(&meet)),
                            .options = {}};
                }
                ge::jobs::run(ge::Span<const JobDecl>(decls.data(), count), &counter);
                return;
            }
            for (u32 i = 0; i < count; ++i) {
                ge::jobs::run([&meet] { meet(); }, &counter, {.priority = static_cast<Priority>(i % 3)});
            }
        };
        if (from == 0) {
            queue(workers);
        } else if (from == 1) {
            ge::jobs::run(
                [&] {
                    queue(workers - 1);
                    meet();
                },
                &counter);
        } else {
            run_test_elsewhere([&] { queue(workers); });
        }
        const bool all_came = run_test_finished(counter);
        give_up = true;
        REQUIRE(run_test_finished(counter));
        CHECK_MESSAGE(all_came, "round ", round, ": ", arrived.load(), " of ", workers, " workers came");
        if (!all_came) {
            return;
        }
        run_test_spin(static_cast<u64>(round) / 2 % 300 * step);
    }
}

}  // namespace

TEST_CASE("run: a job queued at the very moment the only worker becomes idle")
{
    // The job reports before it ends, so the main thread can queue the next one before,
    // while and after the worker looks for the last time and falls asleep.
    u64 spin_ns = 0;
    u64 step = 4;
    SUBCASE("asleep at once")
    {
        spin_ns = kRunTestNoSpin;
    }
    SUBCASE("after a short spin")
    {
        spin_ns = kRunTestShortSpin;
        step = 40;
    }
    SUBCASE("it only spins, so this is the moment it starts to")
    {
        spin_ns = kRunTestEndlessSpin;
    }
    const RunTestJobs jobs({.workers = 1, .small_fibers = 0, .large_fibers = 0, .queue_capacity = 64}, spin_ns);
    std::atomic<u32> ran{0};
    Counter counter;
    const RunTestTime time;
    for (u32 round = 0; round < 60'000 && !time.is_up(); ++round) {
        ge::jobs::run(
            [&ran] {
                ++ran;
                run_test_spin(300);
            },
            &counter);
        if (!run_test_until([&] { return ran == round + 1; })) {
            FAIL_CHECK("the job of round ", round, " never ran");
            break;
        }
        run_test_spin(step * (round % 300));
    }
    ge::jobs::run([] {}, &counter);  // wakes the worker if the loop above found it asleep
    CHECK(run_test_finished(counter));
}

TEST_CASE("run: a worker without jobs says so, and nobody looks into its queues in vain")
{
    const RunTestJobs jobs({.workers = 1}, kRunTestNoSpin);
    const auto& scheduler = ge::jobs::detail::g_scheduler;
    Counter counter;
    // From a job, so that they are in the worker's own queues. Nobody else takes the low one.
    ge::jobs::run(
        [&counter] {
            for (const Priority priority : {Priority::high, Priority::normal, Priority::low}) {
                ge::jobs::run([] {}, &counter, {.priority = priority});
            }
        },
        &counter);
    REQUIRE(run_test_finished(counter));
    REQUIRE(run_test_until([&] { return scheduler.sleeping.words[0].load() == 0b10; }));
    for (const auto& has_jobs : scheduler.has_jobs) {
        CHECK((has_jobs.words[0].load() & 0b10) == 0);
    }
}

TEST_CASE("run: no worker sleeps while a job waits for one")
{
    SUBCASE("from the main thread")
    {
        run_test_all_workers_come(4, 3000, 0, kRunTestNoSpin);
    }
    SUBCASE("from the main thread, after a short spin")
    {
        run_test_all_workers_come(4, 6000, 0, kRunTestShortSpin);
    }
    SUBCASE("from the main thread, and they only spin")
    {
        run_test_all_workers_come(4, 6000, 0, kRunTestEndlessSpin);
    }
    SUBCASE("from the main thread, with some spinning and some asleep")
    {
        run_test_all_workers_come(4, 3000, 0, 20'000);
    }
    SUBCASE("from a job")
    {
        run_test_all_workers_come(4, 3000, 1, kRunTestShortSpin);
    }
    SUBCASE("from another thread")
    {
        run_test_all_workers_come(3, 300, 2, kRunTestShortSpin);
    }
    SUBCASE("more than 64 threads")
    {
        run_test_all_workers_come(70, 20, 0, kRunTestNoSpin);
    }
    SUBCASE("more than 64 threads, spinning")
    {
        run_test_all_workers_come(70, 20, 0, ge::jobs::detail::kSpinNanoseconds);
    }
}

#if !defined(_WIN32)
TEST_CASE("run: workers without jobs use no CPU time")
{
    const RunTestJobs jobs({.workers = 4});
    Counter counter;
    for (int i = 0; i < 1000; ++i) {
        ge::jobs::run([&counter] { ge::jobs::run([] {}, &counter); }, &counter,
                      {.priority = static_cast<Priority>(i % 3)});
    }
    REQUIRE(run_test_finished(counter));
    ge::os::this_thread::sleep(20'000'000);
    const auto cpu_ms = [] {
        timespec time{};
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &time);
        return time.tv_sec * 1000 + time.tv_nsec / 1'000'000;
    };
    const auto before = cpu_ms();
    ge::os::this_thread::sleep(200'000'000);
    CHECK(cpu_ms() - before < 60);  // one worker that kept looking would use 200
}
#endif

namespace {

// Uses count * 16 KiB of stack.
GE_NOINLINE u32 run_test_deep(u32 count, const volatile unsigned char* above)
{
    // above keeps the compiler from turning the recursion into a loop with one block.
    volatile unsigned char block[16 * 1024];
    for (usize i = 0; i < sizeof(block); i += 1024) {
        block[i] = static_cast<unsigned char>(count);
    }
    const u32 below = count > 1 ? run_test_deep(count - 1, block) : 0;
    const bool intact = above == nullptr || above[1024] == static_cast<unsigned char>(count + 1);
    return below + (intact && block[1024] == static_cast<unsigned char>(count) ? 1 : 0);
}

}  // namespace

TEST_CASE("run: jobs with a large stack, more at once than JobsDesc::large_fibers, that queue others")
{
    const RunTestJobs jobs({.workers = 4, .large_fibers = 0});
    Counter counter;
    std::atomic<u32> good{0};
    std::atomic<u32> small{0};
    for (u32 round = 0; round < 50; ++round) {
        for (u32 i = 0; i < 8; ++i) {
            ge::jobs::run(
                [&] {
                    if (run_test_deep(20, nullptr) == 20) {  // 320 KiB
                        ++good;
                    }
                    ge::jobs::run([&small] { ++small; }, &counter);
                },
                &counter, {.priority = static_cast<Priority>(i % 3), .stack = JobStack::large});
        }
        REQUIRE(run_test_finished(counter));
    }
    CHECK(good == 400);
    CHECK(small == 400);
}

namespace {

// A tree of jobs: each adds its number and queues its children, which follow from it.
struct RunTestTree {
    std::atomic<u64> sum{0};
    std::atomic<u32> count{0};
    Counter counter;

    void grow(u32 number, u32 depth)
    {
        ge::jobs::run([this, number, depth] { visit(number, depth); }, &counter,
                      {.priority = static_cast<Priority>(number % 3),
                       .stack = number % 16 == 0 ? JobStack::large : JobStack::small});
    }
    void visit(u32 number, u32 depth)
    {
        sum.fetch_add(u64{number} * number, std::memory_order_relaxed);
        count.fetch_add(1, std::memory_order_relaxed);
        for (u32 child = 1; depth != 0 && child <= 3; ++child) {
            grow(number * 3 + child, depth - 1);
        }
    }
};

constexpr u32 kRunTestDepth = 8;  // 9841 jobs per tree

u64 run_test_tree_sum(u32 number, u32 depth)
{
    u64 sum = u64{number} * number;
    for (u32 child = 1; depth != 0 && child <= 3; ++child) {
        sum += run_test_tree_sum(number * 3 + child, depth - 1);
    }
    return sum;
}

}  // namespace

TEST_CASE("run: trees of jobs from several threads give the same sum as one thread")
{
    const RunTestJobs jobs;
    const u64 expected = run_test_tree_sum(0, kRunTestDepth);
    for (int round = 0; round < 5; ++round) {
        RunTestTree trees[3];
        trees[0].grow(0, kRunTestDepth);
        run_test_elsewhere([&] {
            trees[1].grow(0, kRunTestDepth);
            trees[2].grow(0, kRunTestDepth);
        });
        for (const RunTestTree& tree : trees) {
            REQUIRE(run_test_finished(tree.counter));
            CHECK(tree.sum == expected);
            CHECK(tree.count == 9841);
        }
    }
}

TEST_CASE("run: shutdown runs what is still queued, and what those jobs queue")
{
    for (int round = 0; round < 20; ++round) {
        RunTestTree tree;
        std::atomic<u32> injected{0};
        {
            const RunTestJobs jobs({.workers = 1 + static_cast<u32>(round) % 4});
            tree.grow(0, kRunTestDepth - 2);
            run_test_elsewhere([&] {
                for (int i = 0; i < 100; ++i) {
                    ge::jobs::run([&injected] { ++injected; }, nullptr, {.priority = Priority::low});
                }
            });
        }
        CHECK(tree.counter.value() == 0);
        CHECK(tree.sum == run_test_tree_sum(0, kRunTestDepth - 2));
        CHECK(injected == 100);
    }
}

TEST_CASE("run: shutdown right after run(), at the moment the worker goes to sleep")
{
    u64 step = 4;
    SUBCASE("asleep at once")
    {
        ge::jobs::detail::g_scheduler.spin_ns = kRunTestNoSpin;
    }
    SUBCASE("after a short spin")
    {
        ge::jobs::detail::g_scheduler.spin_ns = kRunTestShortSpin;
        step = 40;
    }
    REQUIRE(ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
    const RunTestTime time;
    for (u32 round = 0; round < 2000 && !time.is_up(); ++round) {
        std::atomic<u32> ran{0};
        REQUIRE(ge::jobs::initialize({.workers = 1, .small_fibers = 0, .large_fibers = 0, .queue_capacity = 4}));
        ge::jobs::run([&ran] {
            ++ran;
            run_test_spin(300);
        });
        const bool first_ran = run_test_until([&] { return ran == 1; });
        run_test_spin(step * (round % 300));
        ge::jobs::run([&ran] { ++ran; });
        ge::jobs::shutdown();
        CHECK(first_ran);
        CHECK(ran == 2);
        CHECK(ge::jobs::detail::current_worker() == nullptr);
    }
    ge::jobs::detail::g_scheduler.spin_ns = ge::jobs::detail::kSpinNanoseconds;
    ge::os::shutdown();
}

TEST_CASE("run: JobsDesc::queue_capacity is rounded up to a power of two, and checked")
{
    {
        const RunTestJobs jobs({.workers = 1, .queue_capacity = 5});
        RunTestGate gate;
        Counter counter;
        ge::jobs::run([&gate] { gate.pass(); }, &counter);
        REQUIRE(run_test_until([&] { return gate.inside == 1; }));
        for (int i = 0; i < 8; ++i) {
            ge::jobs::run([] {}, &counter);
            ge::jobs::run([] {}, &counter, {.priority = Priority::high});  // a queue of its own
        }
        gate.open = true;
        CHECK(run_test_finished(counter));
    }
    REQUIRE(ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
    for (const u32 capacity : {0U, ge::jobs::kMaxQueueCapacity + 1}) {
        const ge::Result<void> started = ge::jobs::initialize({.queue_capacity = capacity});
        REQUIRE_FALSE(started);
        CHECK(started.error().code == ge::ErrorCode::invalid_argument);
    }
    ge::os::shutdown();
}

namespace {

void run_test_overfill(bool elsewhere)
{
    const RunTestJobs jobs({.workers = 1, .queue_capacity = 4});
    RunTestGate gate;
    ge::jobs::run([&gate] { gate.pass(); });
    static_cast<void>(run_test_until([&] { return gate.inside == 1; }));
    const auto fill = [] {
        for (int i = 0; i < 5; ++i) {
            ge::jobs::run([] {}, nullptr, {.priority = Priority::low});
        }
    };
    if (elsewhere) {
        run_test_elsewhere(fill);
    } else {
        fill();
    }
}

#if GE_ENABLE_ASSERTS

void run_test_before_initialize()
{
    ge::jobs::run([] {});
}

void run_test_counter_in_use()
{
    Counter counter;
    counter.add(2);
}

void run_test_done_too_often()
{
    Counter counter;
    counter.add(1);
    counter.done(2);
}

void run_test_no_entry()
{
    const RunTestJobs jobs({.workers = 1});
    ge::jobs::run(JobDecl{});
}

#endif  // GE_ENABLE_ASSERTS

}  // namespace

TEST_CASE("run: a full queue is fatal in every configuration, and named")
{
    GE_EXPECT_DEATH(run_test_overfill(false), "queue of this thread is full: it holds 4 jobs of low priority");
    GE_EXPECT_DEATH(run_test_overfill(true), "injection queue is full: it holds 4 jobs of low priority");
}

#if GE_ENABLE_ASSERTS
TEST_CASE("run: misuse is asserted")
{
    GE_EXPECT_DEATH(run_test_before_initialize(), "before jobs::initialize()");
    GE_EXPECT_DEATH(run_test_counter_in_use(), "destroyed while 2 of its jobs");
    GE_EXPECT_DEATH(run_test_done_too_often(), "more often than add()");
    GE_EXPECT_DEATH(run_test_no_entry(), "JobDecl::entry is required");
}
#endif  // GE_ENABLE_ASSERTS
