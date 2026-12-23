#pragma once

// Internal entry points of the failure path (F1.2), for other parts of ge_base.

namespace ge::detail {

// After a fatal log message was written and flushed (src/log/Log.cpp): prints
// the call stack and stops exactly like a failed assert, without a report of
// its own.
[[noreturn]] void stop_after_fatal_log() noexcept;

}  // namespace ge::detail
