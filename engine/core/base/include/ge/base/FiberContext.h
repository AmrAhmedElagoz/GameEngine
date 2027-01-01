#pragma once

// Per-fiber context (F1.6; D11, R4, R15).
//
// Every fiber (and every engine thread that is not running one) has a small
// context: the memory-tag scope and counter slot (F2.2), the frame arena (F2.4), the
// scratch arena (F6.9) and the log context (F1.4). One thread-local pointer says which
// context the code running on this thread belongs to; the job scheduler sets it on every
// switch (F6.8).
//
// Rules (also in base's KT.md):
//   - Reach the pointer only through current_fiber_context() and
//     set_current_fiber_context(). A job can resume on another thread after
//     wait(), and a compiler may reuse a thread-local address it computed
//     before the switch; these accessors never let it (see below).
//   - A job may keep its own FiberContext* across wait(): the context moves
//     with the fiber. Anything per-thread must be read again after wait().
//   - A null pointer (threads the engine did not create, code before main())
//     means tag Unknown and no scratch allocator.
//
// How the accessors work (R15). In the static Clang and GCC builds they are one
// inline asm volatile statement that computes the thread-local address and
// loads or stores the pointer itself, so no address can outlive a switch, at
// the cost of an ordinary thread-local access. CMake puts one of three
// ge/base/detail/FiberContextAccess.h headers on ge_base's include path:
//   abi/sysv   System V x86-64, Clang and GCC: initial-exec TLS (%fs), valid
//              because the executable and libge_base load at startup; never
//              in a module loaded at run time (hot reload)
//   abi/win64  Windows x64, clang-cl: gs:[0x58], _tls_index, SECREL32
//   abi/call   the MSVC build (no x64 inline assembly) and the shared build (a
//              DLL cannot export a thread_local, and each DLL has its own TLS
//              index): a call to ge_fiber_context_get / _set, exported by ge_base

#include "ge/base/Compiler.h"
#include "ge/base/Types.h"
#include "ge/base/api.h"

namespace ge {

class StackArena;  // ge/base/StackAlloc.h

// Memory tag ids: MemoryTag values (ge/base/MemoryTag.h) as integers; 0 is Unknown.
using MemoryTagId = u16;
inline constexpr MemoryTagId kMemoryTagUnknown = 0;

namespace detail {
struct MemoryCounters;  // a counter slot (F2.2, src/memory/MemoryCounters.h)
struct FrameArenaHot;   // a thread's frame arena (F2.4, ge/base/detail/FrameArena.h)
}  // namespace detail

// Log context of the code running on a fiber (F1.4).
struct LogContext {
    const char* prefix = nullptr;  // LogPrefixScope's text, or none
    // The order stamp of the last message logged with this context. The next one
    // is stamped later, so a job's messages stay in order when it moves to
    // another thread, whatever the clock's resolution (src/log/Log.cpp).
    u64 last_stamp = 0;
};

struct FiberContext {
    // The innermost tag scope's tag, so a tag lookup is one load. Each
    // MemoryTagScope keeps the tag it replaced and puts it back (F2.2).
    MemoryTagId memory_tag = kMemoryTagUnknown;

    // The running thread's memory counters (F2.2): a thread's own context gets them from
    // attach_memory_counters(); the job scheduler sets a fiber's like frame_arena. Null
    // without a slot (allocations then count into the shared atomic bucket).
    detail::MemoryCounters* memory_counters = nullptr;

    // The frame arena FrameAlloc allocates from (F2.4): the running thread's. A
    // thread's own context gets its thread's in on_thread_start(); the job scheduler
    // points a fiber's context at the arena of the worker it runs on, on every switch
    // (F6.8), so a job that moved allocates from its new thread's arena. Null: no
    // frame allocation here (fatal).
    detail::FrameArenaHot* frame_arena = nullptr;

    // What ScratchAlloc and scratch_arena() use (F6.9, ge/base/StackAlloc.h). A job's moves
    // with it; a thread's own context has one of the thread. Null: no scratch memory here
    // (asserted).
    StackArena* scratch_allocator = nullptr;

    // The job system's data of the running thread, set by jobs like frame_arena (F6.4).
    // Null on threads that are not workers, and before jobs::initialize().
    void* job_worker = nullptr;
    LogContext log;

    // For the profiler (F6.12, ge/base/Profile.h). The name of this fiber's track in the
    // viewer, or null for a thread's own context. The pointer tells fibers apart: it differs
    // between them, and stays valid until the profiler has stopped.
    const char* profiler_name = nullptr;
    // The connection to a viewer that knows that this fiber runs on its present thread.
    u64 profiler_connection = 0;
    // The number of the job that runs, while jobs records job events (F6.12); 0: none, or one
    // that began before.
    u64 profiler_job = 0;
};

}  // namespace ge

extern "C" {

// The thread-local pointer. Fixed C name: the inline accessors name it inside
// their asm text. Defined once, in nolto/FiberContext.cpp, with GE_USED and
// constinit (every thread starts with null; no thread-local wrapper call).
// Never read or write it directly.
extern constinit thread_local ge::FiberContext* ge_current_fiber_context;

// Out-of-line accessors, exported by ge_base and compiled without LTO
// (nolto/FiberContextCalls.cpp): the accessors of the abi/call header, and
// available in every build.
[[nodiscard]] GE_BASE_API ge::FiberContext* ge_fiber_context_get() noexcept;
GE_BASE_API void ge_fiber_context_set(ge::FiberContext* context) noexcept;

}  // extern "C"

#include "ge/base/detail/FiberContextAccess.h"  // abi/sysv, abi/win64 or abi/call

namespace ge {

// The context of the code running on this thread, or null.
[[nodiscard]] GE_FORCEINLINE FiberContext* current_fiber_context() noexcept
{
    return detail::fiber_context_load();
}

// The scheduler's store on every switch (F6.8), and the thread start hook's.
GE_FORCEINLINE void set_current_fiber_context(FiberContext* context) noexcept
{
    detail::fiber_context_store(context);
}

// The memory tag allocations are counted against: the innermost tag scope's,
// or Unknown without a context.
[[nodiscard]] GE_FORCEINLINE MemoryTagId current_memory_tag() noexcept
{
    const FiberContext* context = current_fiber_context();
    return context != nullptr ? context->memory_tag : kMemoryTagUnknown;
}

}  // namespace ge
