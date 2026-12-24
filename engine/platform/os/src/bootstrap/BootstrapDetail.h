#pragma once

// The OS-specific parts of os::initialize() and os::shutdown() (F5.1), in
// src/linux/Bootstrap.cpp and src/windows/Bootstrap.cpp. The order and the undo
// logic are in src/bootstrap/Bootstrap.cpp.

#include "ge/base/Log.h"
#include "ge/base/Result.h"
#include "ge/base/Types.h"

namespace ge::os::detail {

// --- The console ----------------------------------------------------------------------

// Whether stderr is a terminal that shows ANSI colors, and NO_COLOR is unset or empty.
// Windows turns on the console's escape-sequence processing for it, and
// restore_console() turns it off again if it was off.
bool enable_console_colors() noexcept;
void restore_console() noexcept;

// --- The debugger -----------------------------------------------------------------------

// base's assert hook: breaks into a debugger if one is attached (Linux: the tracer in
// /proc/self/status; Windows: IsDebuggerPresent). Otherwise does nothing.
void break_if_debugger_attached() noexcept;

// Windows: a log sink that copies each line to the debugger's output window while a
// debugger is attached (OutputDebugStringW); true. Linux: none, false.
bool debugger_log_sink(LogSink& out) noexcept;

// --- The log file -----------------------------------------------------------------------
// Until F5.5's files exist. Each line is one write at the end of the file, unbuffered:
// a crash loses nothing that was already written, and the writer thread is the only
// caller (base calls a sink on one thread at a time).

struct LogFile {
    u64 handle = 0;  // the descriptor + 1 (Linux) or the HANDLE (Windows); 0: not open
};

// Opens a UTF-8 path for appending, creating the file if missing. Errors: io_error
// (with the OS's code), invalid_argument (not valid UTF-8, Windows).
Result<void> open_log_file(const char* path, LogFile& out) noexcept;
void write_log_file(const LogFile& file, const char* text, usize length) noexcept;
void close_log_file(LogFile& file) noexcept;

// --- The profiler -----------------------------------------------------------------------

// Before profiler_start(). Windows under Wine: sets TRACY_NO_SYS_TRACE=1 unless it is
// set, because Tracy's system tracing calls an ETW function Wine lacks and the process
// aborts (ge/base/Profile.h). Elsewhere nothing.
void prepare_profiler() noexcept;

}  // namespace ge::os::detail
