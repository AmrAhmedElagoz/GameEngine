// F6.10: threads that are not the scheduler's, like the I/O thread that os starts and keeps:
// their callbacks finish counters, and shutdown() waits until none of them is inside a call.

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstring>

#include "Scheduler.h"
#include "ge/base/FiberContext.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Sync.h"
#include "ge/os/Thread.h"

using ge::u32;
using ge::u64;
using ge::usize;
using ge::jobs::Counter;
using ge::jobs::JobRange;
using ge::jobs::JobsDesc;
using ge::jobs::detail::current_worker;
using ge::jobs::detail::g_scheduler;

namespace {

struct OutsideTestOs {
    OutsideTestOs()
    {
        REQUIRE(
            ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
    }
    ~OutsideTestOs() { ge::os::shutdown(); }
};

// shutdown() while another thread is there: the point of these tests. So no os in it.
struct OutsideTestJobs {
    explicit OutsideTestJobs(const JobsDesc& desc = {.workers = 1}) { REQUIRE(ge::jobs::initialize(desc)); }
    ~OutsideTestJobs() { ge::jobs::shutdown(); }
};

template <class Condition>
void outside_test_until(const Condition& condition)
{
    while (!condition()) {
        ge::os::this_thread::yield();
    }
}

[[nodiscard]] bool outside_test_has_waiter(ge::jobs::Mutex& mutex)
{
    using ge::jobs::detail::MutexAccess;
    return (MutexAccess::state(mutex).load(std::memory_order_relaxed) & MutexAccess::kHasWaiters) != 0;
}

[[nodiscard]] bool outside_test_has_waiter(Counter& counter)
{
    using ge::jobs::detail::CounterAccess;
    const u32 state = CounterAccess::state(counter).load(std::memory_order_acquire);
    return (state & CounterAccess::kHasWaiters) != 0 && (state & CounterAccess::kLocked) == 0;
}

// A thread that runs fn at every start(), and lives longer than the scheduler does.
template <class Fn>
class OutsideTestThread {
public:
    explicit OutsideTestThread(const Fn& fn) : m_fn(fn)
    {
        REQUIRE(m_thread.create({.entry = &main, .user_data = this, .name = "outside"}));
    }
    ~OutsideTestThread()
    {
        m_stop = true;
        m_thread.join();
    }
    OutsideTestThread(const OutsideTestThread&) = delete;
    OutsideTestThread& operator=(const OutsideTestThread&) = delete;

    void start() { m_busy.store(true, std::memory_order_release); }
    // Relaxed, here and below: more would hide from TSan what these tests are about, that
    // shutdown() itself comes after the end of every call.
    void finish()
    {
        outside_test_until([this] { return !m_busy.load(std::memory_order_relaxed); });
    }

private:
    static void main(void* data)
    {
        auto& self = *static_cast<OutsideTestThread*>(data);
        while (!self.m_stop) {
            if (self.m_busy.load(std::memory_order_acquire)) {
                self.m_fn();
                self.m_busy.store(false, std::memory_order_relaxed);
            }
            ge::os::this_thread::yield();
        }
    }

    const Fn& m_fn;
    std::atomic<bool> m_busy{false};
    std::atomic<bool> m_stop{false};
    ge::os::Thread m_thread;
};

// Starts and stops the scheduler many times. In between, body starts fn on the other thread
// and returns as soon as fn lets it, maybe long before fn returns.
// Idle threads sleep at once, so that the calls have some to wake.
template <class Fn, class Body>
void outside_test_rounds(const Fn& fn, const Body& body)
{
    g_scheduler.spin_ns = 0;
    const OutsideTestOs os;
    OutsideTestThread<Fn> thread(fn);
    const auto start = std::chrono::steady_clock::now();
    for (u32 round = 0; round < 300 && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500);
         ++round) {
        {
            const OutsideTestJobs jobs({.workers = 1 + round % 3, .small_fibers = 4, .large_fibers = 1});
            body(thread);
        }
        thread.finish();
    }
    g_scheduler.spin_ns = ge::jobs::detail::kSpinNanoseconds;
}

// What os::AsyncFile will be (F5.6), as far as it matters here: requests with a completion
// callback, a function and a pointer, which one thread of its own calls.
class OutsideTestIo {
public:
    struct Request {
        unsigned char* bytes = nullptr;
        usize size = 0;
        unsigned char value = 0;
        void (*on_done)(void* user_data) = nullptr;
        void* user_data = nullptr;
    };

    OutsideTestIo() { REQUIRE(m_thread.create({.entry = &main, .user_data = this, .name = "io"})); }
    ~OutsideTestIo()
    {
        m_stop = true;
        m_thread.join();
    }
    OutsideTestIo(const OutsideTestIo&) = delete;
    OutsideTestIo& operator=(const OutsideTestIo&) = delete;

    void read(const Request& request)
    {
        const ge::os::ScopedLock lock(m_mutex);
        REQUIRE(m_count < kMost);
        m_requests[(m_first + m_count++) % kMost] = request;
    }

private:
    static constexpr u32 kMost = 256;

    static void main(void* data)
    {
        auto& self = *static_cast<OutsideTestIo*>(data);
        while (!self.m_stop) {
            Request request;
            {
                const ge::os::ScopedLock lock(self.m_mutex);
                if (self.m_count != 0) {
                    request = self.m_requests[self.m_first++ % kMost];
                    --self.m_count;
                }
            }
            if (request.on_done == nullptr) {
                ge::os::this_thread::yield();
                continue;
            }
            std::memset(request.bytes, request.value, request.size);
            request.on_done(request.user_data);
        }
    }

    ge::os::Mutex m_mutex;
    Request m_requests[kMost] = {};
    u32 m_first = 0;
    u32 m_count = 0;
    std::atomic<bool> m_stop{false};
    ge::os::Thread m_thread;
};

[[nodiscard]] bool outside_test_all(const unsigned char* bytes, usize size, unsigned char value)
{
    for (usize i = 0; i < size; ++i) {
        if (bytes[i] != value) {
            return false;
        }
    }
    return true;
}

}  // namespace

TEST_CASE("outside: jobs wait for reads of an I/O thread and see the bytes")
{
    const OutsideTestOs os;
    OutsideTestIo io;
    const OutsideTestJobs jobs({.workers = 3});
    std::atomic<u32> wrong{0};
    const auto read_and_check = [&](u32 seed) {
        constexpr u32 kReads = 4;
        constexpr usize kSize = 512;
        unsigned char bytes[kReads][kSize] = {};
        // On the stack, gone right after wait(): the last done() must not touch it again.
        Counter reads;
        for (u32 i = 0; i < kReads; ++i) {
            reads.add();
            io.read({.bytes = bytes[i],
                     .size = kSize,
                     .value = static_cast<unsigned char>(seed + i + 1),
                     .on_done = &Counter::done_callback,
                     .user_data = &reads});
        }
        ge::jobs::wait(reads);
        for (u32 i = 0; i < kReads; ++i) {
            wrong += outside_test_all(bytes[i], kSize, static_cast<unsigned char>(seed + i + 1)) ? 0 : 1;
        }
    };
    for (u32 round = 0; round < 30; ++round) {
        Counter all;
        for (u32 i = 0; i < 24; ++i) {
            ge::jobs::run([&read_and_check, seed = round + i * 7] { read_and_check(seed); }, &all);
        }
        read_and_check(round);  // the main thread's own code, too
        ge::jobs::wait(all);
    }
    CHECK(wrong == 0);
}

TEST_CASE("outside: a callback may queue jobs")
{
    const OutsideTestOs os;
    OutsideTestIo io;
    const OutsideTestJobs jobs({.workers = 2});
    struct Load {
        unsigned char bytes[256] = {};
        Counter done;
        bool right = false;
        bool on_worker = false;
    } load;
    load.done.add();
    io.read({.bytes = load.bytes,
             .size = sizeof(load.bytes),
             .value = 9,
             .on_done =
                 [](void* data) {
                     auto* const self = static_cast<Load*>(data);
                     ge::jobs::run(
                         [self] {
                             self->right = outside_test_all(self->bytes, sizeof(self->bytes), 9);
                             self->on_worker = current_worker() != nullptr;
                         },
                         &self->done);
                     self->done.done();
                 },
             .user_data = &load});
    ge::jobs::wait(load.done);
    CHECK(load.right);
    CHECK(load.on_worker);
}

// In each of these, shutdown() begins while the other thread may still be inside its call.
// TSan reports it if the scheduler is freed without waiting for that.

TEST_CASE("outside: shutdown waits for a done() that is still running")
{
    Counter counter;
    outside_test_rounds([&] { counter.done(); },
                        [&](auto& thread) {
                            counter.add();
                            thread.start();
                            ge::jobs::wait(counter);
                        });
    // And for one that lets a job go on.
    Counter io;
    outside_test_rounds([&] { io.done(); },
                        [&](auto& thread) {
                            io.add();
                            std::atomic<bool> ran{false};
                            ge::jobs::run([&] {
                                ge::jobs::wait(io);
                                ran = true;
                            });
                            thread.start();
                            outside_test_until([&] { return ran.load(); });
                        });
}

TEST_CASE("outside: a job that a done() lets go on last still runs before shutdown")
{
    // The newest waiter goes on first: the main thread, and only then the job, which nobody
    // waits for.
    Counter io;
    std::atomic<u32> ran{0};
    u32 rounds = 0;
    outside_test_rounds([&] { io.done(); },
                        [&](auto& thread) {
                            ++rounds;
                            io.add();
                            ge::jobs::run([&] {
                                ge::jobs::wait(io);
                                ++ran;
                            });
                            outside_test_until([&] { return outside_test_has_waiter(io); });
                            thread.start();
                            ge::jobs::wait(io);
                        });
    CHECK(rounds > 0);
    CHECK(ran == rounds);
}

TEST_CASE("outside: shutdown waits for a run() that is still running")
{
    std::atomic<bool> ran{false};
    outside_test_rounds([&] { ge::jobs::run([&ran] { ran = true; }); },
                        [&](auto& thread) {
                            ran = false;
                            thread.start();
                            outside_test_until([&] { return ran.load(); });
                        });
    const ge::jobs::JobDecl decl = {
        .entry = [](void* data) { *static_cast<std::atomic<bool>*>(data) = true; }, .data = &ran, .options = {}};
    outside_test_rounds([&] { ge::jobs::run(decl); },
                        [&](auto& thread) {
                            ran = false;
                            thread.start();
                            outside_test_until([&] { return ran.load(); });
                        });
}

TEST_CASE("outside: shutdown waits for a run_on_main() that is still running")
{
    std::atomic<bool> ran{false};
    const auto body = [&](auto& thread) {
        ran = false;
        thread.start();
        while (!ran) {
            ge::jobs::run_main_jobs();
        }
    };
    outside_test_rounds([&] { ge::jobs::run_on_main([&ran] { ran = true; }); }, body);
    const ge::jobs::JobDecl decl = {
        .entry = [](void* data) { *static_cast<std::atomic<bool>*>(data) = true; }, .data = &ran, .options = {}};
    outside_test_rounds([&] { ge::jobs::run_on_main(decl); }, body);
}

TEST_CASE("outside: shutdown waits for a parallel_for() that is still waking threads")
{
    std::atomic<u32> ran{0};
    outside_test_rounds([&] { ge::jobs::parallel_for(8, 1, [&ran](JobRange) { ++ran; }); },
                        [&](auto& thread) {
                            ran = 0;
                            thread.start();
                            outside_test_until([&] { return ran == 8; });
                        });
}

TEST_CASE("outside: shutdown waits for a Mutex::unlock() that is still running")
{
    ge::jobs::Mutex mutex;
    std::atomic<bool> locked{false};
    outside_test_rounds(
        [&] {
            mutex.lock();
            locked = true;
            outside_test_until([&] { return outside_test_has_waiter(mutex); });
            mutex.unlock();
        },
        [&](auto& thread) {
            locked = false;
            thread.start();
            outside_test_until([&] { return locked.load(); });
            const ge::jobs::ScopedLock lock(mutex);
        });
}

TEST_CASE("outside: shutdown runs what a call that had begun before it still queues")
{
    const OutsideTestOs os;
    std::atomic<bool> inside{false};
    std::atomic<bool> ran{false};
    const auto call = [&] {
        const ge::jobs::detail::OutsideCall outside(current_worker());
        inside = true;
        ge::os::this_thread::sleep(20'000'000);  // the workers would be gone by then
        ge::jobs::run([&ran] { ran = true; });
    };
    OutsideTestThread thread(call);
    {
        const OutsideTestJobs jobs;
        CHECK(g_scheduler.outside_calls == 0);
        thread.start();
        outside_test_until([&] { return inside.load(); });
        CHECK(g_scheduler.outside_calls == 1);
    }
    CHECK(ran);
    thread.finish();
    CHECK(g_scheduler.outside_calls == 0);
}

TEST_CASE("outside: shutdown waits for a call that begins while it runs the last jobs")
{
    const OutsideTestOs os;
    std::atomic<bool> inside{false};
    std::atomic<bool> left{false};
    const auto call = [&] {
        const ge::jobs::detail::OutsideCall outside(current_worker());
        inside = true;
        ge::os::this_thread::sleep(20'000'000);
        left = true;
    };
    OutsideTestThread thread(call);
    {
        const OutsideTestJobs jobs;
        std::atomic<bool> running{false};
        ge::jobs::run([&] {
            running = true;
            outside_test_until([] { return g_scheduler.stopping.load(); });
            thread.start();
            outside_test_until([&] { return inside.load(); });
        });
        outside_test_until([&] { return running.load(); });
        ge::jobs::shutdown();  // here, because the job uses running
        CHECK(left);
    }
    thread.finish();
}

TEST_CASE("outside: threads that wait for the same counter let each other go on")
{
    // A thread that comes onto the list while the last done() is at work wakes the others.
    const OutsideTestOs os;
    const OutsideTestJobs jobs({.workers = 2});
    Counter counter;
    std::atomic<u32> waiting{0};
    const auto wait = [&] {
        ++waiting;
        ge::jobs::wait(counter);
    };
    OutsideTestThread first(wait);
    OutsideTestThread second(wait);
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(300)) {
        waiting = 0;
        counter.add();
        Counter job;
        ge::jobs::run([&] { ge::jobs::wait(counter); }, &job);
        first.start();
        second.start();
        outside_test_until([&] { return waiting == 2; });
        counter.done();
        first.finish();
        second.finish();
        outside_test_until([&] { return ge::jobs::detail::CounterAccess::state(counter) == 0; });
        // Else the jobs pile up on a busy machine, until more wait than there are fibers.
        outside_test_until([&] { return ge::jobs::detail::CounterAccess::state(job) == 0; });
    }
    CHECK(counter.value() == 0);
}
