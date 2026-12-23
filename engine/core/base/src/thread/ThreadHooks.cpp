// Thread start and exit hooks (F1.6; D10, D11). See ge/base/ThreadHooks.h.

#include "ge/base/ThreadHooks.h"

#include <xmmintrin.h>  // _mm_getcsr / _mm_setcsr

#include "ge/base/Assert.h"
#include "ge/base/FiberContext.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Profile.h"
#include "log/LogInternal.h"

namespace ge {
namespace {

// The thread's default context. Constant-initialized and trivially destructible, so
// it needs no thread-local wrapper call and nothing runs for it at thread exit.
constinit thread_local FiberContext t_thread_context{};

// D10: MXCSR bits 15 (flush to zero) and 6 (denormals are zero). The same bits as
// the main thread's (baseline/cpu_check.cpp) and every new fiber's (os, F5.8).
constexpr unsigned kFtzDaz = 0x8040u;

}  // namespace

void on_thread_start(const char* name) noexcept
{
    GE_ASSERT(name != nullptr, "on_thread_start() needs a name");
    GE_ASSERT(current_fiber_context() == nullptr,
              "on_thread_start() called twice on this thread, or after a context was set on it");

    _mm_setcsr(_mm_getcsr() | kFtzDaz);

    t_thread_context = FiberContext{};
    // F2.2: a counter slot, before anything here allocates (the log ring below). With
    // every slot taken the thread counts into the shared bucket.
    static_cast<void>(attach_memory_counters(t_thread_context));
    set_current_fiber_context(&t_thread_context);

    detail::log_thread_start(name);  // F1.4: the thread's log ring and its name in log lines
    profiler_set_thread_name(name);  // F1.5: the name in the Tracy viewer, if the profiler runs
}

void on_thread_exit() noexcept
{
    GE_ASSERT(current_fiber_context() == &t_thread_context,
              "on_thread_exit() on a thread without its own context: it never ran on_thread_start(), or it is "
              "still on a fiber's context (switch back to the thread's own fiber and context first)");

    detail::log_thread_exit();                 // the writer empties and frees the ring
    detach_memory_counters(t_thread_context);  // F2.2: the thread's counts into the totals
    set_current_fiber_context(nullptr);
}

}  // namespace ge
