#pragma once

// Fibers (F5.8; D11).
//
// A fiber is a stack plus saved registers. Switching to one suspends the code
// that is running and continues the other where it last stopped, on the same
// thread. The job system (F6) is built on this; other code should use jobs.
//
//   ge::os::Fiber worker;                       // stands for this thread's own stack
//   ge::Result<void> adopted = worker.adopt_thread();
//   ge::os::Fiber job;
//   ge::Result<void> created = job.create({.entry = &job_main, .user_data = &state});
//   if (!adopted || !created) { ... }
//   ge::os::switch_fiber(worker, job);          // runs job_main until it switches back
//
// The full example, with a job that moves between threads, is
// tests/unit/os/fiber_example_test.cpp.
//
// Rules
//   - One thread runs a fiber at a time. A suspended fiber may be resumed on any
//     thread, except an adopted one: that is a thread's own stack, so only that
//     thread may resume it.
//   - A fiber is suspended only once the switch away from it has finished, which
//     is after switch_fiber() has left it. Never publish a fiber (a wait list, a
//     queue, the pool of free fibers) before switching away: another thread could
//     resume it while its registers are still being saved. That includes a fiber
//     that has finished its job. Pass it as the message instead, and let the code
//     that receives the message publish it. Publish with release and take with
//     acquire order.
//   - The receiver reads everything it needs from the message before it publishes
//     the fiber. From then on the fiber may be running on another thread, and a
//     message that lives on its stack or in its per-fiber struct may change.
//   - A fiber can come back from switch_fiber() on another thread. Never keep a
//     thread_local value or address, errno, or a held os::Mutex across it
//     (jobs' KT.md, Gotchas). The same goes for std::this_thread::get_id() and
//     pthread_self(): glibc declares them const, so an optimized build reuses the
//     old thread's ID even when the code asks again.
//   - The switch does not touch the per-fiber context (ge/base/FiberContext.h) or
//     Tracy: the scheduler sets the context pointer and emits the markers around
//     every switch (F6.8, F6.12), so the bare switch can be measured (2.1).
//
// What a switch saves: the callee-saved registers and the stack pointer; on
// Windows also XMM6-15 and the TIB stack fields. Not the floating-point mode: a
// fiber runs with the mode of the thread it is on, and every engine thread has the
// same (D10: FTZ/DAZ on, round to nearest, all exceptions masked, the OS's default
// x87 control word). So:
//   - Never change the rounding mode, FTZ/DAZ or the exception masks and switch
//     away before putting them back. Debug and Development assert it: a fiber must
//     come back from switch_fiber() with the control bits it left with.
//   - The sticky exception flags belong to the thread, not the fiber, like errno:
//     never read them across a switch.
//
// Backends: GE_FIBER_BACKEND (CMake) picks the implementation; this header is the
// same for all of them. There is one, fcontext (Boost.Context's assembly), on both
// OSes; the name "own" is reserved for an engine assembly switch, if one is ever
// needed (D11).

#include "ge/base/Compiler.h"
#include "ge/base/Error.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Result.h"
#include "ge/base/Types.h"
#include "ge/os/api.h"

namespace ge::os {

// The function a fiber runs. message is what the first switch_fiber() to the
// fiber passed. It must never return: a fiber has no caller to return to. It ends
// by switching away for good; returning is a fatal error in every configuration.
using FiberEntry = void (*)(void* user_data, void* message);

struct FiberDesc {
    FiberEntry entry = nullptr;  // required
    void* user_data = nullptr;

    // Usable stack bytes, rounded up to whole pages; the guard below is extra.
    // Write the size a normal build needs: create() enlarges it in sanitizer
    // builds (D11: 4x under ASan, 2x under TSan), and nothing else should.
    usize stack_size = 64 * usize{1024};

    // Shown in TSan reports. Must stay valid as long as the fiber.
    const char* name = "fiber";
};

// The usable stack, lowest address first. The stack grows down towards low, and
// the guard is directly below it: touching it raises SIGSEGV on Linux (the handler
// needs an alternate signal stack) and STATUS_STACK_OVERFLOW on Windows.
struct FiberStackBounds {
    const void* low = nullptr;
    const void* high = nullptr;
};

namespace detail {
struct FiberAccess;  // the backends' view of Fiber's members (src/fiber/)
}

// Holds a fiber and owns its stack. Cannot be moved: a suspended fiber is resumed
// through its address. Exactly one cache line, so switches on different threads
// never share one; put it first in the scheduler's own per-fiber struct.
class alignas(GE_CACHE_LINE) Fiber : NonMovable {
public:
    constexpr Fiber() noexcept = default;  // empty: no stack, nothing to switch to
    GE_OS_API ~Fiber();                    // destroy()

    // Allocates the stack and prepares the fiber, suspended at its entry. The
    // fiber must be empty. Makes system calls: create fibers at startup and reuse
    // them from a pool (F6.3). Fails with out_of_memory and the OS's code.
    GE_OS_API Result<void> create(const FiberDesc& desc) noexcept;

    // Makes this fiber stand for the calling thread's own stack, so the thread can
    // switch to other fibers and be switched back to. It is running, not
    // suspended. Once per thread; the fiber must be empty.
    GE_OS_API Result<void> adopt_thread() noexcept;

    // Back to empty; does nothing if already empty.
    //   Created fiber: must not be running; any thread. Frees the stack without
    //   unwinding it: destructors of objects still on it do not run.
    //   Adopted thread: call it on that thread, while this fiber is running. The
    //   thread keeps running normally.
    // Debug and Development assert both: that a created fiber is not running (its
    // last switch has finished), and that an adopted thread's fiber is running and
    // destroyed on its own thread. The destructor checks the same.
    GE_OS_API void destroy() noexcept;

    [[nodiscard]] bool is_empty() const noexcept { return m_kind == Kind::empty; }

    // Both null if the fiber is empty or an adopted thread.
    [[nodiscard]] FiberStackBounds stack_bounds() const noexcept { return {m_stack_low, m_stack_low + m_stack_size}; }

private:
    friend struct detail::FiberAccess;

    enum class Kind : u8 { empty, created, adopted_thread };
    enum class State : u8 { suspended, running };

    void* m_context = nullptr;      // saved stack pointer, or the backend's handle
    void* m_message = nullptr;      // handed over by the switch to this fiber
    Fiber* m_resumed_by = nullptr;  // the fiber that switch suspended
    const u8* m_stack_low = nullptr;
    usize m_stack_size = 0;
    void* m_tool_state[2] = {};  // ASan's fake stack; TSan's or valgrind's handle
    u32 m_thread_id = 0;         // adopted thread only: the thread it belongs to
    Kind m_kind = Kind::empty;
    State m_state = State::suspended;  // kept only where GE_ENABLE_ASSERTS is on
};

static_assert(sizeof(Fiber) == GE_CACHE_LINE, "Fiber must stay one cache line");

// Suspends from, the fiber this code is running on, and continues to. Returns when
// something switches back to from, possibly on another thread, with the message
// that switch passed (null by default).
//
// Debug and Development assert that from is running, that to is suspended (its
// last switch has finished), and that an adopted thread is resumed on its own
// thread. Profile and Shipping check nothing.
GE_OS_API void* switch_fiber(Fiber& from, Fiber& to, void* message = nullptr) noexcept;

// "fcontext" (later also "own", "win32", "ucontext"): for logs and benchmarks.
[[nodiscard]] GE_OS_API const char* fiber_backend_name() noexcept;

}  // namespace ge::os
