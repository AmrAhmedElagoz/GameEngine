// The thread start and exit hooks (ge/base/ThreadHooks.h): each engine thread gets
// the engine's floating-point mode and a default context of its own, and loses the context at exit. Death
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

// Every engine thread's MXCSR (D10): FTZ and DAZ on, every exception masked, round to
// nearest, no sticky flags.
constexpr unsigned kEngineMxcsr = 0x9FC0u;
// What the test thread starts from, all of it different: FTZ/DAZ off, round toward
// zero, the divide-by-zero exception unmasked (bit 9 clear). A hook that OR-ed bits in
// would keep the last two. The invalid-operation flag is set too.
constexpr unsigned kForeignMxcsr = (0x1F80u & ~0x0200u) | 0x6000u | 0x0001u;

// MSVC has no x64 inline assembly; there the engine leaves x87 alone.
#if GE_COMPILER_CLANG || GE_COMPILER_GCC
// Every engine thread's x87 control word (D10): the OS default, every exception masked,
// round to nearest; 64-bit precision on Linux, 53-bit on Windows.
#    if defined(_WIN32)
constexpr unsigned short kEngineX87 = 0x27Fu;
#    else
constexpr unsigned short kEngineX87 = 0x37Fu;
#    endif
// What the test thread starts from: round toward zero (bits 10-11) and 64-bit precision,
// exceptions still masked. Different from the engine's on both OSes.
constexpr unsigned short kForeignX87 = 0xF7Fu;

void set_x87(unsigned short control) noexcept
{
    asm volatile("fldcw %0" : : "m"(control));
}

unsigned short x87() noexcept
{
    unsigned short control = 0;
    asm volatile("fnstcw %0" : "=m"(control));
    return control;
}
#endif

struct Seen {
    FiberContext* before = reinterpret_cast<FiberContext*>(1);
    FiberContext* during = nullptr;
    FiberContext* after = reinterpret_cast<FiberContext*>(1);
    ge::MemoryTagId tag = 99;
    bool has_counters = false;
    void* scratch = reinterpret_cast<void*>(1);
    unsigned mxcsr = 0;
    unsigned short x87 = 0;
};

}  // namespace

TEST_CASE(
    "on_thread_start gives a thread the engine's floating-point mode and its own context; on_thread_exit takes the "
    "context away")
{
    Seen seen;
    std::thread thread([&] {
        _mm_setcsr(kForeignMxcsr);
#if GE_COMPILER_CLANG || GE_COMPILER_GCC
        set_x87(kForeignX87);
#endif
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
#if GE_COMPILER_CLANG || GE_COMPILER_GCC
        seen.x87 = x87();
#endif

        ge::on_thread_exit();
        seen.after = ge::current_fiber_context();
    });
    thread.join();

    CHECK(seen.before == nullptr);
    REQUIRE(seen.during != nullptr);
    CHECK(seen.tag == ge::kMemoryTagUnknown);
    CHECK(seen.has_counters);  // F2.2: a counter slot of its own
    CHECK(seen.scratch != nullptr);  // F6.9: a scratch arena of its own (stack_alloc_test.cpp)
    // The control bits; the sticky flags (bits 0-5) may have been raised since the hook.
    CHECK((seen.mxcsr & ~0x3Fu) == kEngineMxcsr);
#if GE_COMPILER_CLANG || GE_COMPILER_GCC
    CHECK(seen.x87 == kEngineX87);
#endif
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
