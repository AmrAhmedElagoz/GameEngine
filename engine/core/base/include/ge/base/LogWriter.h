#pragma once

// The log writer's controls (F1.4), for os and for tests that run a writer.
// Everything else about logging is in ge/base/Log.h. Kept apart because the wait
// hooks take std::atomic, and <atomic> alone would put Log.h over its front-end
// budget (plan 2.2).
//
//   // os::initialize(), on the main thread
//   ge::set_log_wait_hooks({&os::futex_wait_for, &os::futex_wake_all});
//   writer = os::Thread("log writer", [] { ge::run_log_writer(); });
//   // os::shutdown(), after every other engine thread has stopped
//   ge::stop_log_writer();
//   writer.join();

#include <atomic>

#include "ge/base/Types.h"
#include "ge/base/api.h"

namespace ge {

// How the writer and waiting threads sleep, installed by os before it starts
// the writer (os::futex_wait_for and os::futex_wake_all fit). Null members keep
// the defaults: a wait sleeps about a millisecond, a wake does nothing.
struct LogWaitHooks {
    // Sleeps while value equals expected, at most timeout_ns; may return early.
    bool (*wait)(const std::atomic<u32>& value, u32 expected, u64 timeout_ns) noexcept = nullptr;
    void (*wake_all)(const std::atomic<u32>& value) noexcept = nullptr;
};
GE_BASE_API void set_log_wait_hooks(const LogWaitHooks& hooks) noexcept;

// The writer thread's body, for os: run it on an os::Thread (so the thread
// start hook runs), after set_log_wait_hooks. It returns once stop_log_writer()
// is called, after writing everything already logged.
GE_BASE_API void run_log_writer() noexcept;
// Asks the writer to finish; then join its thread. Call it after every other
// engine thread has stopped logging (os::shutdown does): a message logged while
// the writer stops can stay in its ring until that thread exits.
// A stop that comes before the writer thread reaches run_log_writer() is kept:
// the writer writes what is logged and returns at once. So a stop with no writer
// at all also carries over to the next writer; stop only a writer you started.
GE_BASE_API void stop_log_writer() noexcept;
// True from the start of run_log_writer() until it stops.
[[nodiscard]] GE_BASE_API bool log_writer_running() noexcept;

}  // namespace ge
