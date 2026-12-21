// F1.6, D11: a fiber that moves to another thread sees the new thread's context
// pointer, through both the read and the write. This is the case the accessors
// exist for: a compiler may keep a thread-local address (on Windows, the TLS
// array pointer) computed before the switch and use it after, which would read
// and write the old thread's slot. Runs in every configuration, so also with
// ThinLTO (Profile, Shipping).
//
// Test-only fibers: the vendored Boost.Context fcontext on Linux, Win32 fibers
// on Windows. The engine's own switch comes with F5.8. Not in sanitizer builds:
// a bare switch has no ASan/TSan annotations.

#include <doctest/doctest.h>

#include <thread>

#include "ge/base/FiberContext.h"

#if defined(_WIN32)
#    include <windows.h>
#    define GE_TEST_FIBERS 1
#elif GE_TEST_HAS_FCONTEXT
#    define GE_TEST_FIBERS 1
#else
#    define GE_TEST_FIBERS 0
#endif
#if GE_TEST_SANITIZED
#    undef GE_TEST_FIBERS
#    define GE_TEST_FIBERS 0
#endif

#if GE_TEST_FIBERS

using ge::FiberContext;

namespace {

struct Migration {
    FiberContext* before = nullptr;               // read on thread A
    FiberContext* after = nullptr;                // read on thread B, inline accessor
    FiberContext* after_out_of_line = nullptr;    // read on thread B, out-of-line
    FiberContext* to_write = nullptr;             // written on thread B
};

// The fiber body: read, suspend (resumed on the other thread), read, write.
// suspend() is the only thing between the reads, like wait() in a job.
template <class Suspend>
void fiber_body(Migration& m, Suspend&& suspend)
{
    m.before = ge::current_fiber_context();
    suspend();
    m.after = ge::current_fiber_context();
    m.after_out_of_line = ge_fiber_context_get();
    ge::set_current_fiber_context(m.to_write);
}

#    if defined(_WIN32)

struct Win32Fiber {
    Migration* migration = nullptr;
    void* caller = nullptr;  // the fiber to switch back to; set before each switch in
};

void WINAPI win32_entry(void* parameter)
{
    auto* fiber = static_cast<Win32Fiber*>(parameter);
    fiber_body(*fiber->migration, [&] { SwitchToFiber(fiber->caller); });
    SwitchToFiber(fiber->caller);  // never resumed again
}

void run_migration(FiberContext& on_a, FiberContext& on_b, Migration& m, FiberContext*& a_after,
                   FiberContext*& b_after)
{
    Win32Fiber state{&m, nullptr};
    void* fiber = nullptr;
    std::thread a([&] {
        state.caller = ConvertThreadToFiber(nullptr);
        ge::set_current_fiber_context(&on_a);
        fiber = CreateFiber(64 * 1024, &win32_entry, &state);
        SwitchToFiber(fiber);
        a_after = ge::current_fiber_context();
        ConvertFiberToThread();
    });
    a.join();
    std::thread b([&] {
        state.caller = ConvertThreadToFiber(nullptr);
        ge::set_current_fiber_context(&on_b);
        SwitchToFiber(fiber);
        b_after = ge::current_fiber_context();
        ConvertFiberToThread();
        DeleteFiber(fiber);
    });
    b.join();
}

#    else  // fcontext

extern "C" {
using fcontext_t = void*;
struct transfer_t {
    fcontext_t fctx;
    void* data;
};
transfer_t jump_fcontext(fcontext_t to, void* data);
fcontext_t make_fcontext(void* stack_top, std::size_t size, void (*entry)(transfer_t));
}

void fcontext_entry(transfer_t t)
{
    auto* m = static_cast<Migration*>(t.data);
    fiber_body(*m, [&] { t = jump_fcontext(t.fctx, nullptr); });
    jump_fcontext(t.fctx, nullptr);  // never resumed again
}

void run_migration(FiberContext& on_a, FiberContext& on_b, Migration& m, FiberContext*& a_after,
                   FiberContext*& b_after)
{
    alignas(64) static unsigned char stack[64 * 1024];
    fcontext_t fiber = nullptr;
    std::thread a([&] {
        ge::set_current_fiber_context(&on_a);
        fiber = make_fcontext(stack + sizeof(stack), sizeof(stack), &fcontext_entry);
        fiber = jump_fcontext(fiber, &m).fctx;
        a_after = ge::current_fiber_context();
    });
    a.join();
    std::thread b([&] {
        ge::set_current_fiber_context(&on_b);
        jump_fcontext(fiber, nullptr);
        b_after = ge::current_fiber_context();
    });
    b.join();
}

#    endif

}  // namespace

TEST_CASE("a fiber resumed on another thread reads and writes that thread's context")
{
    FiberContext on_a;
    FiberContext on_b;
    FiberContext written;
    Migration m;
    m.to_write = &written;
    FiberContext* a_after = nullptr;
    FiberContext* b_after = nullptr;

    run_migration(on_a, on_b, m, a_after, b_after);

    CHECK(m.before == &on_a);
    CHECK(m.after == &on_b);              // inline read after the switch
    CHECK(m.after_out_of_line == &on_b);  // out-of-line read after the switch
    CHECK(b_after == &written);           // the write went to thread B's slot
    CHECK(a_after == &on_a);              // and not to thread A's
}

#else

TEST_CASE("fiber migration: not run in this build" * doctest::skip())
{
}

#endif
