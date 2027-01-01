// F6.13: jobs::shutdown() with work left: it waits for the jobs that wait, gives up on those
// that never go on, and leaves no memory behind.

#include <doctest/doctest.h>

#include <atomic>

#include "Scheduler.h"
#include "ge/base/Allocator.h"
#include "ge/base/Compiler.h"
#include "ge/base/MemoryTag.h"
#include "ge/jobs/Jobs.h"
#include "ge/jobs/TaskGraph.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Thread.h"
#include "ge/test/DeathTest.h"

#if defined(__linux__) && !GE_ASAN
#    include <fstream>
#endif

using ge::MemoryTag;
using ge::u32;
using ge::u64;
using ge::usize;
using ge::jobs::Counter;
using ge::jobs::JobsDesc;
using ge::jobs::JobStack;
using ge::jobs::detail::g_scheduler;

namespace {

struct ShutdownTestOs {
    ShutdownTestOs()
    {
        REQUIRE(
            ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
    }
    ~ShutdownTestOs() { ge::os::shutdown(); }
};

// How long shutdown() waits for a job, kShutdownWaits times in a row, before it gives up.
struct ShutdownTestWait {
    explicit ShutdownTestWait(u64 ns) : normal(g_scheduler.shutdown_wait_ns) { g_scheduler.shutdown_wait_ns = ns; }
    ~ShutdownTestWait() { g_scheduler.shutdown_wait_ns = normal; }
    u64 normal;
};

// So long that a test hangs if shutdown() sleeps through a job.
constexpr u64 kShutdownTestForever = 3600 * u64{1'000'000'000};
constexpr u64 kShutdownTestMs = 1'000'000;

template <class Condition>
void shutdown_test_until(const Condition& condition)
{
    while (!condition()) {
        ge::os::this_thread::yield();
    }
}

[[nodiscard]] ge::i64 shutdown_test_bytes()
{
    return ge::memory_tag_stats(MemoryTag::jobs).bytes;
}

// shutdown() has joined the workers, and sleeps.
[[nodiscard]] bool shutdown_test_sleeps()
{
    return g_scheduler.stopping.load() && g_scheduler.sleeping.test(0);
}

[[nodiscard]] bool shutdown_test_has_waiter(Counter& counter)
{
    using ge::jobs::detail::CounterAccess;
    const u32 state = CounterAccess::state(counter).load(std::memory_order_acquire);
    return (state & CounterAccess::kHasWaiters) != 0 && (state & CounterAccess::kLocked) == 0;
}

// A thread that is not the scheduler's, and runs fn once.
template <class Fn>
class ShutdownTestThread {
public:
    explicit ShutdownTestThread(const Fn& fn) : m_fn(fn)
    {
        REQUIRE(m_thread.create({.entry = [](void* self) { static_cast<ShutdownTestThread*>(self)->m_fn(); },
                                 .user_data = this,
                                 .name = "outside"}));
    }
    ~ShutdownTestThread() { m_thread.join(); }
    ShutdownTestThread(const ShutdownTestThread&) = delete;
    ShutdownTestThread& operator=(const ShutdownTestThread&) = delete;

private:
    Fn m_fn;
    ge::os::Thread m_thread;
};

}  // namespace

TEST_CASE("shutdown: waits for jobs of every kind that wait for another thread")
{
    const ShutdownTestOs os;
    const ShutdownTestWait wait(kShutdownTestForever);
    const ge::i64 bytes = shutdown_test_bytes();
    const u32 main_thread = ge::os::this_thread::id();
    for (u32 round = 0; round < 20; ++round) {
        REQUIRE(ge::jobs::initialize({.workers = 1 + round % 3}));
        Counter io;
        io.add();
        ge::jobs::Mutex mutex;
        std::atomic<bool> locked{false};
        std::atomic<u32> parked{0};
        std::atomic<u32> ran{0};
        std::atomic<u32> wrong{0};
        const ShutdownTestThread device([&] {
            mutex.lock();
            locked = true;
            shutdown_test_until([] { return shutdown_test_sleeps(); });
            io.done();
            mutex.unlock();
        });
        shutdown_test_until([&] { return locked.load(); });
        for (u32 i = 0; i < 3; ++i) {
            ge::jobs::run(
                [&] {
                    ++parked;
                    ge::jobs::wait(io);
                    // And what it starts then, low priority too.
                    Counter more;
                    ge::jobs::run([&ran] { ++ran; }, &more, {.priority = ge::jobs::Priority::low});
                    ge::jobs::run([&ran] { ++ran; }, nullptr, {.stack = JobStack::large});
                    ge::jobs::wait(more);
                    ++ran;
                },
                nullptr, {.stack = i == 0 ? JobStack::large : JobStack::small});
        }
        ge::jobs::run([&] {
            ++parked;
            const ge::jobs::ScopedLock lock(mutex);
            ++ran;
        });
        shutdown_test_until([&] { return parked == 4; });
        ge::jobs::run_on_main([&] {
            ge::jobs::wait(io);
            wrong += ge::os::this_thread::id() == main_thread ? 0 : 1;
            ++ran;
        });
        ge::jobs::shutdown();
        CHECK(ran == 3 * 3 + 1 + 1);
        CHECK(wrong == 0);
        CHECK_FALSE(ge::jobs::is_initialized());
        CHECK(shutdown_test_bytes() == bytes);
    }
}

TEST_CASE("shutdown: runs what another thread queues while it runs the last jobs")
{
    // The call has begun when the main thread finds nothing more, and queues only then.
    const ShutdownTestOs os;
    std::atomic<bool> starts{false};
    std::atomic<bool> inside{false};
    std::atomic<bool> ran{false};
    const ShutdownTestThread device([&] {
        shutdown_test_until([&] { return starts.load(); });
        const ge::jobs::detail::OutsideCall outside(ge::jobs::detail::current_worker());
        inside = true;
        ge::os::this_thread::sleep(20 * kShutdownTestMs);
        ge::jobs::run([&ran] { ran = true; }, nullptr, {.priority = ge::jobs::Priority::low});
    });
    REQUIRE(ge::jobs::initialize({.workers = 1}));
    ge::jobs::run_on_main([&] {
        starts = true;
        shutdown_test_until([&] { return inside.load(); });
    });
    ge::jobs::shutdown();
    CHECK(ran);
}

TEST_CASE("shutdown: a done() at any moment of it lets the last job go on")
{
    // The delay sweeps over the time that shutdown() takes until it sleeps.
    const ShutdownTestOs os;
    const ShutdownTestWait wait(kShutdownTestForever);
    for (u32 round = 0; round < 500; ++round) {
        REQUIRE(ge::jobs::initialize(
            {.workers = 1 + round % 2, .small_fibers = 4, .large_fibers = 0, .queue_capacity = 64}));
        Counter io;
        io.add();
        std::atomic<bool> begins{false};
        bool ran = false;
        const ShutdownTestThread device([&] {
            shutdown_test_until([&] { return begins.load(); });
            const u64 end = ge::jobs::detail::now_ns() + u64{round} * 400;
            while (ge::jobs::detail::now_ns() < end) {
            }
            io.done();
        });
        ge::jobs::run([&] {
            ge::jobs::wait(io);
            ran = true;
        });
        begins = true;
        ge::jobs::shutdown();
        CHECK(ran);
    }
}

TEST_CASE("shutdown: a job that comes just before it sleeps is seen")
{
    // The gap in the test above is 100 ns wide, so it meets it once in many thousand runs.
    const ShutdownTestOs os;
    const ShutdownTestWait wait(kShutdownTestForever);
    REQUIRE(ge::jobs::initialize({.workers = 1}));
    bool ran = false;
    {
        const ShutdownTestThread device([&ran] { ge::jobs::run_on_main([&ran] { ran = true; }); });
    }
    CHECK(ge::jobs::detail::wait_for_last_job(g_scheduler));
    CHECK_FALSE(ran);
    ge::jobs::shutdown();
    CHECK(ran);
}

TEST_CASE("shutdown: many short waits may take longer together than it waits for one")
{
    const ShutdownTestOs os;
    const ShutdownTestWait wait(40 * kShutdownTestMs);
    // The only job, so each kind of fiber has to count by itself.
    JobStack stack = JobStack::small;
    SUBCASE("small stack")
    {
    }
    SUBCASE("large stack")
    {
        stack = JobStack::large;
    }
    REQUIRE(ge::jobs::initialize({.workers = 1}));
    constexpr u32 kReads = 5;
    Counter reads[kReads];
    for (Counter& read : reads) {
        read.add();
    }
    u32 finished = 0;
    const ShutdownTestThread device([&reads] {
        for (Counter& read : reads) {
            ge::os::this_thread::sleep(100 * kShutdownTestMs);
            read.done();
        }
    });
    ge::jobs::run(
        [&] {
            for (Counter& read : reads) {
                ge::jobs::wait(read);
                ++finished;
            }
        },
        nullptr, {.stack = stack});
    ge::jobs::shutdown();
    CHECK(finished == kReads);
}

TEST_CASE("shutdown: only memory that came after initialize() counts as left behind")
{
    const ShutdownTestOs os;
    ge::HeapAlloc<MemoryTag::jobs> heap;
    void* const before = heap.allocate(64, 16);
    REQUIRE(ge::jobs::initialize({.workers = 1}));
    SUBCASE("still there")
    {
        ge::jobs::shutdown();
        heap.deallocate(before, 64);
    }
    SUBCASE("freed meanwhile")
    {
        heap.deallocate(before, 64);
        ge::jobs::shutdown();
    }
    CHECK_FALSE(ge::jobs::is_initialized());
}

#if defined(__linux__) && !GE_ASAN  // ASan keeps freed memory, and shadow stacks of fibers

TEST_CASE("shutdown: the stacks are gone, not only the memory that was used")
{
    const ShutdownTestOs os;
    const auto pages = [] {
        usize total = 0;
        std::ifstream("/proc/self/statm") >> total;
        return total;
    };
    const auto round = [] {
        REQUIRE(ge::jobs::initialize({.workers = 2}));
        Counter done;
        ge::jobs::run([] {}, &done);
        ge::jobs::wait(done);
        ge::jobs::shutdown();
    };
    usize stacks = pages();
    REQUIRE(ge::jobs::initialize({.workers = 2}));
    stacks = pages() - stacks;
    ge::jobs::shutdown();
    for (u32 i = 0; i < 3; ++i) {  // what the C library and the heap keep for the next time
        round();
    }
    const usize before = pages();
    for (u32 i = 0; i < 20; ++i) {
        round();
    }
    const usize after = pages();
    CHECK(after < before + stacks);  // 20 times as much if it kept them
}

#endif

// --- Jobs that never go on, and misuse ----------------------------------------------------

#if GE_ENABLE_ASSERTS

namespace {

GE_NOINLINE void shutdown_test_stuck_job(Counter& never)
{
    ge::jobs::wait(never);
    GE_COMPILER_BARRIER();  // not a tail call: the log names this function
}

void shutdown_test_stuck()
{
    const ShutdownTestWait wait(kShutdownTestMs);
    REQUIRE(ge::jobs::initialize({.workers = 1}));
    static Counter never;
    never.add();
    ge::jobs::run([] { shutdown_test_stuck_job(never); });
    shutdown_test_until([] { return shutdown_test_has_waiter(never); });
    ge::jobs::shutdown();
}

void shutdown_test_memory()
{
    REQUIRE(ge::jobs::initialize({.workers = 1}));
    static_cast<void>(ge::HeapAlloc<MemoryTag::jobs>{}.allocate(64, 16));
    ge::jobs::shutdown();
}

void shutdown_test_in_job()
{
    REQUIRE(ge::jobs::initialize({.workers = 1}));
    ge::jobs::run_on_main([] { ge::jobs::shutdown(); });
    ge::jobs::run_main_jobs();
}

void shutdown_test_in_stage()
{
    REQUIRE(ge::jobs::initialize({.workers = 1}));
    ge::jobs::TaskGraph graph;
    graph.add_stage("quit", {}, [](const ge::jobs::FrameInfo&) { ge::jobs::shutdown(); }, {.on_main = true});
    graph.run_frame(1);
}

}  // namespace

TEST_CASE("shutdown: a job that never goes on is fatal, and the log says which one and where")
{
    const ShutdownTestOs os;
    GE_EXPECT_DEATH(shutdown_test_stuck(), "jobs::shutdown(): 1 job(s) still wait, see the log");
    GE_EXPECT_DEATH(shutdown_test_stuck(), "shutdown_test_stuck_job");
}

TEST_CASE("shutdown: memory left behind, or a call from a job or a stage, is asserted")
{
    const ShutdownTestOs os;
    GE_EXPECT_DEATH(shutdown_test_memory(), "MemoryTag::jobs holds 64 bytes more");
    GE_EXPECT_DEATH(shutdown_test_in_job(), "not for a job or a stage");
    GE_EXPECT_DEATH(shutdown_test_in_stage(), "not for a job or a stage");
}

#else

TEST_CASE("shutdown: a job that never goes on is left behind, unharmed, and a second call finishes it")
{
    const ShutdownTestOs os;
    const ShutdownTestWait wait(kShutdownTestMs);
    const ge::i64 bytes = shutdown_test_bytes();
    REQUIRE(ge::jobs::initialize({.workers = 2}));
    Counter late;
    late.add();
    u32 items = 0;
    bool ran = false;
    ge::jobs::run([&] {
        ge::jobs::wait(late);
        ge::jobs::parallel_for(10, 1, [&items](ge::jobs::JobRange) { ++items; });  // one thread is left
        ran = true;
    });
    shutdown_test_until([&] { return shutdown_test_has_waiter(late); });
    ge::jobs::shutdown();
    CHECK_FALSE(ge::jobs::is_initialized());
    CHECK(ge::jobs::worker_count() == 0);
    CHECK(ge::jobs::initialize().error().code == ge::ErrorCode::busy);
    {
        const ShutdownTestThread device([&late] { late.done(); });
    }
    CHECK_FALSE(ran);
    ge::jobs::shutdown();
    CHECK(ran);
    CHECK(items == 10);
    CHECK(shutdown_test_bytes() == bytes);
    REQUIRE(ge::jobs::initialize());
    ge::jobs::shutdown();
}

#endif
