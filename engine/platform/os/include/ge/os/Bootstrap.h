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
//   1. Reads the process's CPUs (SystemInfo.h) before anything narrows a thread's
//      affinity (Thread.h).
//   2. Opens desc.log_file and adds it to base's log sinks. It is the one step before
//      Tracy that can fail, and Tracy runs only once per process (ge/base/Profile.h).
//   3. Starts Tracy if desc.start_profiler (F1.5; it is built with
//      TRACY_MANUAL_LIFETIME) and the app has not started it itself, before any engine
//      thread exists, so every thread has its name in the viewer.
//   4. The main thread: base's thread start hook (MXCSR and the x87 control word, its
//      fiber context, log ring, frame arena and tag counters) and os's part of it (the
//      alternate signal stack on Linux; the name and the stack guarantee on Windows),
//      as os::Thread does for every other engine thread.
//   5. base's hooks: asserts print the call stack (StackTrace.h) and break into an
//      attached debugger; the log writer sleeps on the futex (Futex.h); base's page
//      allocator goes to VirtualMemory.h (F2.7); in Debug and Development, the leak
//      report gets its call stacks (ge/base/MemoryDebug.h, F2.8).
//   6. Logging: console colors when stderr is a terminal that shows them (and NO_COLOR
//      is not set), the debugger's output window on Windows while a debugger is
//      attached, and the writer thread (an os::Thread named "log writer").
//   7. SDL3, for video, events and gamepads only, if desc.video or desc.gamepads. Its
//      allocations go to base's C-style heap under the platform tag (D20).
//   8. Logs the build, the OS, the CPU and its topology, memory, the large page kind
//      (VirtualMemory.h) and the video backend SDL picked (D15).
//
// shutdown() undoes these in reverse order. It also samples the memory peaks
// (MemoryTag.h) and uninstalls the page allocator, which asserts that every
// reservation made through base was released. The leak report's call stack hooks stay
// installed, because the report runs after shutdown().
//
// Rules
//   - Once per process, on the main thread, before any other engine thread starts;
//     shutdown() on the same thread, after every other engine thread has been joined
//     (asserted). The program may start again after shutdown(); tests do. Tracy does
//     not start a second time: the second run is without the profiler.
//   - If a step fails, initialize() undoes the steps before it and returns the error:
//     the program is as before the call, and may try again with other options. If the
//     failing step was SDL (the last one), Tracy stays off and the leak report's hooks
//     stay installed.
//   - Without initialize(), base still works on its own: log lines go straight to
//     stderr from the thread that logs, and asserts print no call stack.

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

    // A UTF-8 path; every log line is appended to it, one write per line, so a crash
    // loses nothing already logged. Null: no log file. The file is created if missing.
    // Until F5.5's files exist, os writes it with its own small code (open/write,
    // CreateFileW/WriteFile).
    const char* log_file = nullptr;
};

// See above. Errors: unsupported (no display with video on, or SDL refused a
// subsystem; the reason is logged), io_error (log_file cannot be opened; the OS's code
// is in os_code), invalid_argument (log_file is not valid UTF-8), busy (base's log
// sinks are all taken).
[[nodiscard]] GE_OS_API Result<void> initialize(const OsDesc& desc = {}) noexcept;

// Undoes initialize(): SDL, the log writer (after writing everything already logged),
// the sinks and hooks os added, the main thread's exit hook (its tag counters go into
// the totals), Tracy if initialize() started it, the log file. Does nothing if not
// initialized.
GE_OS_API void shutdown() noexcept;

[[nodiscard]] GE_OS_API bool is_initialized() noexcept;

}  // namespace ge::os
