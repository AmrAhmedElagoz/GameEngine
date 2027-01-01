// F6.2: jobs::initialize() and jobs::shutdown(): the workers start, sleep and stop, and
// the main thread is as it was afterwards.

#include <doctest/doctest.h>

#include <chrono>

#include "Scheduler.h"
#include "ge/base/FiberContext.h"
#include "ge/base/MemoryTag.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/SystemInfo.h"
#include "ge/os/Thread.h"
#include "ge/test/DeathTest.h"

#if !defined(_WIN32)
#    include <filesystem>
#    include <fstream>
#    include <sched.h>
#    include <string>
#    include <sys/resource.h>
#    include <unistd.h>
#    include <vector>
#endif

using ge::u32;
using ge::jobs::JobsDesc;

namespace {

struct JobsTestOs {
    JobsTestOs()
    {
        REQUIRE(
            ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
    }
    // Asserts that no engine thread is left, so every test checks that the workers ended.
    ~JobsTestOs() { ge::os::shutdown(); }
};

ge::i64 jobs_test_bytes()
{
    return ge::memory_tag_stats(ge::MemoryTag::jobs).bytes;
}

}  // namespace

TEST_CASE("jobs: initialize and shutdown, twice; the main thread and the jobs memory are as before")
{
    const JobsTestOs os;
    const ge::i64 bytes = jobs_test_bytes();
    ge::FiberContext* const context = ge::current_fiber_context();
    CHECK_FALSE(ge::jobs::is_initialized());
    CHECK(ge::jobs::worker_count() == 0);
    for (int round = 0; round < 2; ++round) {
        REQUIRE(ge::jobs::initialize());
        CHECK(ge::jobs::is_initialized());
        CHECK(ge::jobs::worker_count() >= 1);
        CHECK(ge::jobs::worker_count() <= ge::os::cpu_topology().usable_count);
        CHECK(ge::current_fiber_context() == context);
        CHECK(jobs_test_bytes() > bytes);
        ge::jobs::shutdown();
        CHECK_FALSE(ge::jobs::is_initialized());
        CHECK(ge::jobs::worker_count() == 0);
        CHECK(jobs_test_bytes() == bytes);
        CHECK(ge::current_fiber_context() == context);
    }
    ge::jobs::shutdown();  // does nothing
}

TEST_CASE("jobs: shutdown never loses a wake, also at the moment a worker goes to sleep")
{
    // A lost wake hangs here. The delay sweeps over the time a worker needs to start and
    // fall asleep, so that some wakes come between its last check and its sleep.
    const JobsTestOs os;
    SUBCASE("asleep at once")
    {
        ge::jobs::detail::g_scheduler.spin_ns = 0;
    }
    SUBCASE("after a short spin")
    {
        ge::jobs::detail::g_scheduler.spin_ns = 1;
    }
    for (u32 round = 0; round < 3000; ++round) {
        REQUIRE(ge::jobs::initialize(
            {.workers = 1 + round % 4, .small_fibers = 0, .large_fibers = 0, .queue_capacity = 64}));
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < std::chrono::nanoseconds(round % 1000 * 100)) {
        }
        ge::jobs::shutdown();
    }
    ge::jobs::detail::g_scheduler.spin_ns = ge::jobs::detail::kSpinNanoseconds;
}

TEST_CASE("jobs: JobsDesc::workers is used as given, up to kMaxWorkers")
{
    const JobsTestOs os;
    REQUIRE(ge::jobs::initialize({.workers = 3}));
    CHECK(ge::jobs::worker_count() == 3);
    ge::jobs::shutdown();

    REQUIRE(ge::jobs::initialize({.workers = 40, .pin_workers = true}));  // more than most machines have
    CHECK(ge::jobs::worker_count() == 40);
    ge::jobs::shutdown();

    const ge::Result<void> too_many = ge::jobs::initialize({.workers = ge::jobs::kMaxWorkers + 1});
    REQUIRE_FALSE(too_many);
    CHECK(too_many.error().code == ge::ErrorCode::invalid_argument);
    CHECK_FALSE(ge::jobs::is_initialized());
}

TEST_CASE("jobs: fibers and stacks out of range are refused; without memory for the stacks nothing starts")
{
    const JobsTestOs os;
    const ge::i64 bytes = jobs_test_bytes();
    const auto fails_with = [&](const JobsDesc& desc, ge::ErrorCode code) {
        const ge::Result<void> started = ge::jobs::initialize(desc);
        REQUIRE_FALSE(started);
        CHECK(started.error().code == code);
        CHECK_FALSE(ge::jobs::is_initialized());
        CHECK(jobs_test_bytes() == bytes);
    };
    fails_with({.small_fibers = ge::jobs::kMaxFibers + 1}, ge::ErrorCode::invalid_argument);
    fails_with({.large_fibers = ge::jobs::kMaxFibers + 1}, ge::ErrorCode::invalid_argument);
    fails_with({.small_stack = ge::jobs::kMinFiberStack - 1}, ge::ErrorCode::invalid_argument);
    fails_with({.small_stack = ge::usize{65536}, .large_stack = ge::usize{32768}}, ge::ErrorCode::invalid_argument);
    // The small fibers fit, the large ones do not: more than the address space.
    fails_with({.workers = 2, .large_stack = ge::usize{1} << 48}, ge::ErrorCode::out_of_memory);

    REQUIRE(ge::jobs::initialize({.workers = 2, .small_fibers = 0, .large_fibers = 0}));  // enough to run
    ge::jobs::shutdown();
}

#if !defined(_WIN32)

namespace {

struct JobsTestThread {
    std::string name;
    cpu_set_t cpus;
};

// This process's threads named "worker ...".
std::vector<JobsTestThread> jobs_test_workers()
{
    std::vector<JobsTestThread> workers;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task")) {
        std::ifstream file(entry.path() / "comm");
        JobsTestThread thread;
        std::getline(file, thread.name);
        if (thread.name.starts_with("worker ")) {
            const auto tid = static_cast<pid_t>(std::stol(entry.path().filename().string()));
            CPU_ZERO(&thread.cpus);
            if (sched_getaffinity(tid, sizeof(thread.cpus), &thread.cpus) == 0) {  // else it has just ended
                workers.push_back(thread);
            }
        }
    }
    return workers;
}

// Waits until there are exactly count: a thread names itself, so its name may come a
// little after initialize() returned, and the kernel lists a thread for a moment after
// it was joined.
std::vector<JobsTestThread> jobs_test_wait_for_workers(u32 count)
{
    std::vector<JobsTestThread> workers = jobs_test_workers();
    for (int i = 0; i < 5000 && workers.size() != count; ++i) {
        ge::os::this_thread::sleep(1'000'000);
        workers = jobs_test_workers();
    }
    return workers;
}

}  // namespace

TEST_CASE("jobs: the workers' names and CPUs, as the OS sees them")
{
    const JobsTestOs os;
    const ge::os::CpuTopology& topology = ge::os::cpu_topology();
    cpu_set_t main_before;
    REQUIRE(sched_getaffinity(0, sizeof(main_before), &main_before) == 0);

    SUBCASE("default: on their own kind of core")
    {
        REQUIRE(ge::jobs::initialize());
        const auto workers = jobs_test_wait_for_workers(ge::jobs::worker_count());
        CHECK(workers.size() == ge::jobs::worker_count());
        for (const JobsTestThread& worker : workers) {
            CAPTURE(worker.name);
            if (worker.name.ends_with(" E")) {
                CHECK(topology.is_hybrid());
                const ge::os::CpuSet efficiency = topology.cpus_of_kind(ge::os::CoreKind::efficiency);
                for (u32 cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
                    CHECK_FALSE((CPU_ISSET(cpu, &worker.cpus) && !efficiency.contains(cpu)));
                }
            }
        }
    }
    SUBCASE("pinned: one CPU each, all different")
    {
        REQUIRE(ge::jobs::initialize({.pin_workers = true}));
        const auto workers = jobs_test_wait_for_workers(ge::jobs::worker_count());
        CHECK(workers.size() == ge::jobs::worker_count());
        cpu_set_t taken;
        CPU_ZERO(&taken);
        for (const JobsTestThread& worker : workers) {
            CAPTURE(worker.name);
            CHECK(CPU_COUNT(&worker.cpus) == 1);
            cpu_set_t shared;
            CPU_AND(&shared, &taken, &worker.cpus);
            CHECK(CPU_COUNT(&shared) == 0);
            CPU_OR(&taken, &taken, &worker.cpus);
        }
    }
    cpu_set_t main_during;
    REQUIRE(sched_getaffinity(0, sizeof(main_during), &main_during) == 0);
    CHECK(CPU_EQUAL(&main_before, &main_during));
    ge::jobs::shutdown();
    CHECK(jobs_test_wait_for_workers(0).empty());
}

TEST_CASE("jobs: when threads run out, initialize fails and undoes what it did")
{
    if (geteuid() == 0) {
        return;  // root has no thread limit
    }
    const JobsTestOs os;
    const ge::i64 bytes = jobs_test_bytes();
    rlimit before{};
    REQUIRE(getrlimit(RLIMIT_NPROC, &before) == 0);
    const auto start_with_limit = [&](rlim_t limit, u32 workers) {
        const rlimit lowered{.rlim_cur = limit, .rlim_max = before.rlim_max};
        REQUIRE(setrlimit(RLIMIT_NPROC, &lowered) == 0);
        const ge::Result<void> started = ge::jobs::initialize({.workers = workers});
        REQUIRE(setrlimit(RLIMIT_NPROC, &before) == 0);
        CHECK(started.has_value() == ge::jobs::is_initialized());
        ge::jobs::shutdown();
        CHECK(jobs_test_bytes() == bytes);
        return started;
    };

    // The limit counts all of the user's threads: find how many there are.
    rlim_t low = 1;  // one worker does not fit
    rlim_t high = before.rlim_max < 1'000'000 ? before.rlim_max : 1'000'000;
    const ge::Result<void> none = start_with_limit(low, 1);
    REQUIRE_FALSE(none);
    CHECK(none.error().code == ge::ErrorCode::out_of_memory);
    CHECK(none.error().os_code != 0);
    while (high - low > 1) {
        const rlim_t middle = low + (high - low) / 2;
        (start_with_limit(middle, 1) ? high : low) = middle;
    }
    // A few start, then the limit stops the rest. Many more than fit, because the user's
    // other programs start and end threads meanwhile.
    CHECK_FALSE(start_with_limit(high + 3, 1000));

    REQUIRE(ge::jobs::initialize({.workers = 2}));
    ge::jobs::shutdown();
}

#endif  // !defined(_WIN32)

#if GE_ENABLE_ASSERTS

namespace {

void jobs_test_without_os()
{
    static_cast<void>(ge::jobs::initialize());
}

void jobs_test_twice()
{
    const JobsTestOs os;
    static_cast<void>(ge::jobs::initialize({.workers = 1}));
    static_cast<void>(ge::jobs::initialize({.workers = 1}));
}

void jobs_test_shutdown_elsewhere()
{
    const JobsTestOs os;
    static_cast<void>(ge::jobs::initialize({.workers = 1}));
    ge::os::Thread other;
    static_cast<void>(other.create({.entry = [](void*) { ge::jobs::shutdown(); }}));
    other.join();
}

void jobs_test_os_first()
{
    static_cast<void>(ge::os::initialize({.start_profiler = false, .video = false, .gamepads = false}));
    static_cast<void>(ge::jobs::initialize({.workers = 2}));
    ge::os::shutdown();
}

}  // namespace

TEST_CASE("jobs: misuse of initialize and shutdown is asserted")
{
    GE_EXPECT_DEATH(jobs_test_without_os(), "before os::initialize()");
    GE_EXPECT_DEATH(jobs_test_twice(), "called twice");
    GE_EXPECT_DEATH(jobs_test_shutdown_elsewhere(), "must run on the thread that called jobs::initialize()");
    GE_EXPECT_DEATH(jobs_test_os_first(), "2 engine thread(s) not joined");
}

#endif  // GE_ENABLE_ASSERTS
