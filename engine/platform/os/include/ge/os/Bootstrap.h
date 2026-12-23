#pragma once

// Starting and stopping the platform layer (F5.1).
//
// base works on its own from the first instruction (memory, logging to stderr,
// asserts without a call stack). os::initialize() plugs the OS into it and opens the
// platform layer; os::shutdown() undoes it. Startup order (plan, section 5): base's
// CPU check (before main) -> os::initialize() -> jobs (F6) -> the app; shutdown in
// reverse.
//
//   int main()
//   {
//       const ge::Result<void> started = ge::os::initialize({.app_name = "sandbox"});
//       if (!started) {
//           return 1;  // already logged to stderr
//       }
//       ...                        // jobs, windows, the frame loop
//       ge::os::shutdown();
//   }
//
// What initialize() does, in this order:
//   1. Starts Tracy if desc.start_profiler (F1.5; it is built with
//      TRACY_MANUAL_LIFETIME), before any thread is created, so every thread has its
//      name in the viewer.
//   2. The main thread: base's thread start hook (FTZ/DAZ, the x87 control word, its
//      fiber context, log ring and tag counters) and os's part of it (the name, the
//      alternate signal stack on Linux, the stack guarantee on Windows), as
//      os::Thread does for every other engine thread. Reads the process's CPUs before
//      anything narrows a thread's affinity (Thread.h).
//   3. base's hooks: asserts print the call stack (StackTrace.h) and break into an
//      attached debugger; the log writer sleeps on the futex; the page allocator
//      (VirtualMemory.h), once base defines its hook (F2.7).
//   4. Logging: the writer thread (an os::Thread named "log"), console colors when
//      stderr is a terminal that shows them, the debugger's output window on Windows
//      when a debugger is attached, and desc.log_file.
//   5. SDL3, for video, events and gamepads only, after SDL_SetMemoryFunctions routes
//      its allocations through the engine allocator (D20, tag platform).
//   6. Logs the CPU, topology, memory and OS (SystemInfo.h), the large page kind
//      (VirtualMemory.h) and the video backend SDL picked (D15).
//
// Rules
//   - Once per process, on the main thread, before any other engine thread starts;
//     shutdown() on the same thread, after every other engine thread has been joined
//     (asserted). The program may start again after shutdown(); tests do.
//   - If a step fails, initialize() undoes the steps before it and returns the error:
//     the program is as before the call, and may try again with other options.

#include "ge/base/Result.h"
#include "ge/base/Types.h"
#include "ge/os/api.h"

namespace ge::os {

struct OsDesc {
    // Shown by the OS for the app (SDL's app metadata) and in the first log line.
    const char* app_name = "ge";

    // Tracy, on demand (F1.5). Off for tests and tools that never want a viewer.
    bool start_profiler = true;

    // SDL's video subsystem. Off for dedicated servers, tools and tests without a
    // display: then windows (F5.2) cannot be created. With it on and no display,
    // initialize() fails with unsupported.
    bool video = true;

    // SDL's gamepad subsystem (F5.4). Off for servers and tools.
    bool gamepads = true;

    // A UTF-8 path; every log line is appended to it. Null: no log file. The file is
    // created if missing. Until F5.5's files exist, os writes it with its own small
    // code (open/write, CreateFileW/WriteFile).
    const char* log_file = nullptr;
};

// See above. Errors: unsupported (no display with video on, or SDL refused a
// subsystem), io_error (log_file cannot be opened), out_of_memory.
[[nodiscard]] GE_OS_API Result<void> initialize(const OsDesc& desc = {}) noexcept;

// Undoes initialize(): SDL, the log writer (after writing everything already logged),
// the sinks and hooks os added, the main thread's exit hook (its tag counters go into
// the totals), Tracy if initialize() started it. Does nothing if not initialized.
GE_OS_API void shutdown() noexcept;

[[nodiscard]] GE_OS_API bool is_initialized() noexcept;

}  // namespace ge::os
