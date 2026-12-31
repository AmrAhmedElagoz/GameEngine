#pragma once

// Thread start and exit hooks (F1.6; D10, D11).
//
// base's part of setting up an engine thread. os::Thread calls them on every
// thread it creates; os::initialize() and os::shutdown() call them for the main
// thread (F5.1). Threads the engine did not create (SDL's, other libraries') never
// run them, so their context stays null (ge/base/FiberContext.h).
//
//   void thread_main(Thread& thread)        // os, on the new thread
//   {
//       ge::on_thread_start(thread.name);
//       thread.entry(thread.user_data);
//       ge::on_thread_exit();
//   }
//
// What base does in them so far:
//   - the thread's floating-point mode set (D10): MXCSR with FTZ/DAZ on, and the x87
//     control word. Every engine thread has exactly the same, since fibers run with
//     their thread's (D11);
//   - the thread's own default FiberContext made the current context (F1.6);
//   - the thread's log ring (F1.4; the name, cut to 15 bytes, appears in its log
//     lines; at exit the writer empties and frees the ring);
//   - the Tracy thread name (F1.5);
//   - the thread's frame arena (F2.4), for FrameAlloc; its memory is released at exit, so
//     no other thread may still read the thread's frame memory by then;
//   - a memory-tag counter slot, added into the totals at exit (F2.2).
// The OS part (the name debuggers show, the alternate signal stack, the stack
// guarantee, priority, affinity) is os's.
//
// Rules
//   - Once per thread, on that thread: on_thread_start() before any other engine
//     code runs on it, on_thread_exit() after the last. Misuse is asserted.
//   - A thread that runs fibers switches back to its own stack, and the scheduler
//     sets the thread's default context again, before on_thread_exit(). The
//     scheduler finds that context the usual way: current_fiber_context() before its
//     first switch.
//   - The default context lives until on_thread_exit(). Like every context, it is
//     reached only through the accessors in FiberContext.h.

#include "ge/base/api.h"

namespace ge {

// name: ASCII, for logs and Tracy. Needed only during the call: base copies what it
// keeps.
GE_BASE_API void on_thread_start(const char* name) noexcept;

// The context pointer is null afterwards, so anything the thread does later (the
// C++ runtime's thread-exit destructors, say) counts as tag Unknown.
GE_BASE_API void on_thread_exit() noexcept;

}  // namespace ge
