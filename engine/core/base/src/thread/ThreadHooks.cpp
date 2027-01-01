// Thread start and exit hooks (F1.6; D10, D11). See ge/base/ThreadHooks.h.

#include "ge/base/ThreadHooks.h"

#include <new>

#include "ge/base/Assert.h"
#include "ge/base/FiberContext.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Profile.h"
#include "ge/base/StackAlloc.h"
#include "log/LogInternal.h"
#include "memory/FrameArena.h"
#include "memory/MemoryCounters.h"

// D10: the engine's floating-point mode (MXCSR and the x87 control word) for the
// calling thread, the same as the main thread's. It lives with the CPU check
// (baseline/cpu_check.cpp), the one file in base allowed OS macros (R18), because the
// x87 default differs by OS. Fibers run with their thread's mode, so every engine
// thread must have exactly the same.
extern "C" void ge_cpu_check_apply_float_mode();

namespace ge {
namespace {

// The thread's default context. Constant-initialized and trivially destructible, so
// it needs no thread-local wrapper call and nothing runs for it at thread exit.
constinit thread_local FiberContext t_thread_context{};

// The thread's frame arena (F2.4), the same kind of storage. It holds no memory until
// the thread's first frame allocation.
constinit thread_local detail::FrameArena t_frame_arena{};

// The scratch arena (F6.9) of the thread's code outside jobs. Bytes, because StackArena has a
// destructor, and a thread_local with one needs a wrapper call and runs code at thread exit.
// on_thread_start() makes the arena, and after release_thread_arenas() it owns nothing.
alignas(StackArena) constinit thread_local unsigned char t_scratch_arena[sizeof(StackArena)]{};

}  // namespace

void on_thread_start(const char* name) noexcept
{
    GE_ASSERT(name != nullptr, "on_thread_start() needs a name");
    GE_ASSERT(current_fiber_context() == nullptr,
              "on_thread_start() called twice on this thread, or after a context was set on it");

    ge_cpu_check_apply_float_mode();

    t_thread_context = FiberContext{};
    // F2.2: a counter slot, before anything here allocates (the log ring below). With
    // every slot taken the thread counts into the shared bucket.
    static_cast<void>(attach_memory_counters(t_thread_context));
    t_frame_arena = detail::FrameArena{};
    t_frame_arena.thread_slot = detail::memory_counters_index(t_thread_context);  // F2.6
    t_thread_context.frame_arena = &t_frame_arena;  // F2.4: FrameAlloc on this thread
    t_thread_context.scratch_allocator = ::new (static_cast<void*>(t_scratch_arena)) StackArena(MemoryTag::core);
    set_current_fiber_context(&t_thread_context);

    detail::log_thread_start(name);  // F1.4: the thread's log ring and its name in log lines
    profiler_set_thread_name(name);  // F1.5: the name in the Tracy viewer, if the profiler runs
}

void on_thread_exit() noexcept
{
    GE_ASSERT(current_fiber_context() == &t_thread_context,
              "on_thread_exit() on a thread without its own context: it never ran on_thread_start(), or it is "
              "still on a fiber's context (switch back to the thread's own fiber and context first)");

    detail::log_thread_exit();                        // the writer empties and frees the ring
    detail::release_thread_arenas(t_thread_context);  // F2.4, F6.9: their memory, counted in this thread's slot
    detach_memory_counters(t_thread_context);         // F2.2: the thread's counts into the totals
    set_current_fiber_context(nullptr);
}

}  // namespace ge
