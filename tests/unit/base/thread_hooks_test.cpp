// The thread start and exit hooks (ge/base/ThreadHooks.h): each engine thread gets
// FTZ/DAZ and a default context of its own, and loses the context at exit. Death
// tests for misuse (Debug and Development, where asserts are on).

#include <doctest/doctest.h>

#include <xmmintrin.h>

#include <atomic>
#include <cstring>
#include <thread>

#include "ge/base/FiberContext.h"
#include "ge/base/ThreadHooks.h"
#include "ge/test/DeathTest.h"

using ge::FiberContext;

namespace {

constexpr unsigned kFtzDaz = 0x8040u;
constexpr unsigned kRoundTowardZero = 0x6000u;

struct Seen {
    FiberContext* before = reinterpret_cast<FiberContext*>(1);
    FiberContext* during = nullptr;
    FiberContext* after = reinterpret_cast<FiberContext*>(1);
    ge::MemoryTagId tag = 99;
    bool has_counters = false;
    void* scratch = reinterpret_cast<void*>(1);
    unsigned mxcsr = 0;
};

}  // namespace

TEST_CASE("on_thread_start gives a thread FTZ/DAZ and its own context; on_thread_exit takes the context away")
{
    Seen seen;
    std::thread thread([&] {
        _mm_setcsr(0x1F80u | kRoundTowardZero);  // FTZ/DAZ off; a rounding mode the hook must keep
        seen.before = ge::current_fiber_context();

        char name[16] = {};
        std::memcpy(name, "worker 3", sizeof("worker 3"));
        ge::on_thread_start(name);
        std::memset(name, 'x', sizeof(name) - 1);  // the name is needed only during the call

        seen.during = ge::current_fiber_context();
        seen.tag = ge::current_memory_tag();
        seen.has_counters = seen.during != nullptr && seen.during->memory_counters != nullptr;
        seen.scratch = seen.during != nullptr ? seen.during->scratch_allocator : nullptr;
        seen.mxcsr = _mm_getcsr();

        ge::on_thread_exit();
        seen.after = ge::current_fiber_context();
    });
    thread.join();

    CHECK(seen.before == nullptr);
    REQUIRE(seen.during != nullptr);
    CHECK(seen.tag == ge::kMemoryTagUnknown);
    CHECK(seen.has_counters);  // F2.2: a counter slot of its own
    CHECK(seen.scratch == nullptr);
    CHECK((seen.mxcsr & kFtzDaz) == kFtzDaz);
    CHECK((seen.mxcsr & 0x6000u) == kRoundTowardZero);
    CHECK(seen.after == nullptr);
}

TEST_CASE("each thread gets a default context of its own, and starts it fresh")
{
    std::atomic<int> started{0};
    FiberContext* contexts[2] = {};
    auto run = [&](int index) {
        ge::on_thread_start("worker");
        FiberContext* context = ge::current_fiber_context();
        context->memory_tag = static_cast<ge::MemoryTagId>(10 + index);
        contexts[index] = context;
        started.fetch_add(1);
        while (started.load() != 2) {  // both alive at once, so neither slot is reused
            std::this_thread::yield();
        }
        CHECK(ge::current_memory_tag() == 10 + index);  // the other thread's write did not land here
        ge::on_thread_exit();
    };
    std::thread a(run, 0);
    std::thread b(run, 1);
    a.join();
    b.join();
    CHECK(contexts[0] != nullptr);
    CHECK(contexts[1] != nullptr);
    CHECK(contexts[0] != contexts[1]);

    // A thread starts with an empty context even if the previous owner of its slot
    // left values in it.
    ge::MemoryTagId tag = 99;
    std::thread fresh([&] {
        ge::on_thread_start("fresh");
        tag = ge::current_memory_tag();
        ge::on_thread_exit();
    });
    fresh.join();
    CHECK(tag == ge::kMemoryTagUnknown);
}

TEST_CASE("the scheduler's own context is set again before on_thread_exit")
{
    FiberContext* restored = nullptr;
    std::thread thread([&] {
        ge::on_thread_start("worker");
        FiberContext* own = ge::current_fiber_context();  // what the scheduler saves
        FiberContext job;
        ge::set_current_fiber_context(&job);  // running a job
        ge::set_current_fiber_context(own);   // back on the thread's own fiber
        restored = ge::current_fiber_context();
        ge::on_thread_exit();
    });
    thread.join();
    CHECK(restored != nullptr);
}

#if GE_ENABLE_ASSERTS
// Each statement runs only in its own child process, on the test's main thread,
// whose context is null.
TEST_CASE("misuse of the thread hooks stops the program")
{
    GE_EXPECT_DEATH(
        {
            ge::on_thread_start("main");
            ge::on_thread_start("main");
        },
        "called twice on this thread");
    GE_EXPECT_DEATH(ge::on_thread_exit(), "never ran on_thread_start()");
    GE_EXPECT_DEATH(
        {
            ge::on_thread_start("main");
            static FiberContext job;
            ge::set_current_fiber_context(&job);
            ge::on_thread_exit();
        },
        "still on a fiber's context");
    GE_EXPECT_DEATH(ge::on_thread_start(nullptr), "needs a name");
}
#endif
