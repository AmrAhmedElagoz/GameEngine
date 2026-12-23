#pragma once

// Internal entry points of the log (F1.4), for other parts of ge_base.

#include "ge/base/Log.h"
#include "ge/base/Types.h"

namespace ge::detail {

// Thread start and exit hooks (src/thread/ThreadHooks.cpp): the calling
// thread's ring. The name is copied (up to 15 bytes).
void log_thread_start(const char* name) noexcept;
void log_thread_exit() noexcept;

// An assert or GE_ENSURE report (src/assert/Assert.cpp): flushes what was
// logged before it, then writes the text to every sink. Best effort and
// bounded: a writer that does not respond within about a second is skipped,
// and a sink that is busy on this thread (a failure inside a sink) is replaced
// by stderr.
void log_write_report(LogLevel level, const char* text, usize length) noexcept;

}  // namespace ge::detail
