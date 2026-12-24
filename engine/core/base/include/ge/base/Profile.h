#pragma once

// Profiling markers (F1.5; D1, D11, D17, D20, D21, R2, R17), built on Tracy's C API.
//
//   void update()
//   {
//       GE_PROFILE_SCOPE;                    // a zone named after the function
//       { GE_PROFILE_SCOPE_N("physics"); }   // a zone with its own name (a string literal)
//   }
//   GE_PROFILE_FRAME;                        // once per frame, after the frame's work
//   GE_PROFILE_THREAD_NAME("audio");         // engine threads are named by on_thread_start()
//
// Lifetime. Tracy is built with TRACY_MANUAL_LIFETIME: it does nothing until
// profiler_start() and is gone after profiler_stop(). Startup calls them at its
// point in the startup order (os::initialize() and os::shutdown(), F5.1); until then
// every marker is a no-op, so code may be profiled before the profiler exists.
// Tracy runs at most once per process: no start after a stop.
// profiler_stop() runs after every other thread has stopped: a thread still
// inside a marker would use freed profiler state.
//
// Cost. Tracy is built with TRACY_ON_DEMAND. Before profiler_start(), a marker
// costs one load and one branch. Once the profiler runs, with no Tracy viewer
// connected, a zone costs a call that checks the connection and buffers
// nothing (budget: 20 ns, Profile). With profiling compiled out (Shipping,
// GE_ENABLE_PROFILING not set), every macro expands to nothing and its
// arguments are not evaluated; no Tracy symbol reaches the binary.
//
// Memory events. GE_PROFILE_ALLOC / GE_PROFILE_FREE report allocations to the
// viewer's memory view; the engine heap and operator new/delete emit them. They
// are off by default, switched on and off at run time with
// set_profiler_memory_events(): with them off an allocation pays one load and one
// branch, and benchmarks keep them off. The _NAMED forms put a block in a named
// pool: the engine heap uses one pool per memory tag (F2.2), operator new the
// unnamed one. Report a free before the memory is released, and an allocation
// after it is made: in the other order another thread could reuse the address in
// between. A free the viewer never saw
// allocated (memory events switched on mid-run) is ignored in on-demand mode.
//
// Fibers. The job scheduler wraps each fiber switch in GE_PROFILE_FIBER_LEAVE and
// GE_PROFILE_FIBER_ENTER(name) (F6.12), so zones follow a job to another thread.
// The name pointer identifies the fiber: it must stay valid while the profiler
// runs, and differ between fibers.

#include <atomic>

#include "ge/base/Compiler.h"
#include "ge/base/Types.h"
#include "ge/base/api.h"

#if GE_ENABLE_PROFILING
#    if !defined(TRACY_ENABLE) || !defined(TRACY_MANUAL_LIFETIME) || !defined(TRACY_FIBERS)
#        error "Tracy's defines do not match the engine configuration (R17): link ge::base"
#    endif
#    include <tracy/TracyC.h>
#endif

namespace ge {

// Starts Tracy: its threads and its listening socket. Any thread; a second call
// while it runs does nothing. Returns whether the profiler runs. It does not start,
// with a warning in the log:
//   - after profiler_stop(): Tracy runs at most once per process, because its startup
//     sets up only the calling thread's state, and a restart is untested. A program
//     that starts and stops the platform layer again (tests) runs the second time
//     without the profiler;
//   - on a CPU without an invariant TSC (some virtual machines): Tracy would end the
//     process there. A failed start of this kind may be tried again. The environment variable
// TRACY_NO_INVARIANT_CHECK=1 starts it anyway, with timings that may drift.
// With admin rights (Windows) or as root (Linux) Tracy also starts system
// tracing: the kernel logger or perf, for context switches and sampling.
// TRACY_NO_SYS_TRACE=1 turns that off; tests and benchmarks set it, and Wine
// needs it (Tracy calls an ETW function Wine lacks, and the process aborts).
// Without profiling compiled in, does nothing and returns false.
GE_BASE_API bool profiler_start() noexcept;
// Stops Tracy and frees its state, for good: profiler_start() refuses to start it
// again. Call it after every other thread has stopped. A Tracy viewer that is
// connected loses the connection.
GE_BASE_API void profiler_stop() noexcept;
[[nodiscard]] GE_BASE_API bool profiler_running() noexcept;

// Memory events (GE_PROFILE_ALLOC / GE_PROFILE_FREE): off by default. Any thread,
// any time, before or after profiler_start().
GE_BASE_API void set_profiler_memory_events(bool enabled) noexcept;
[[nodiscard]] GE_BASE_API bool profiler_memory_events() noexcept;

// The name the Tracy viewer shows for the calling thread. Ignored while the
// profiler is not running. Also renames the thread for debuggers (Tracy does both).
GE_BASE_API void profiler_set_thread_name(const char* name) noexcept;

#if GE_ENABLE_PROFILING

namespace detail {

inline constexpr u8 kProfilerRunning = 1;
inline constexpr u8 kProfilerMemory = 2;

// kProfilerRunning | kProfilerMemory. Acquire loads: a thread that sees the
// profiler running also sees the state profiler_start() created (plain loads on
// x86-64).
extern GE_BASE_API std::atomic<u8> g_profiler_state;

GE_FORCEINLINE bool profiler_on() noexcept
{
    return (g_profiler_state.load(std::memory_order_acquire) & kProfilerRunning) != 0;
}

GE_FORCEINLINE bool profiler_memory_on() noexcept
{
    constexpr u8 both = kProfilerRunning | kProfilerMemory;
    return (g_profiler_state.load(std::memory_order_acquire) & both) == both;
}

// One zone: begun when constructed, ended when destroyed. Use GE_PROFILE_SCOPE.
class ProfileZone {
public:
    GE_FORCEINLINE explicit ProfileZone(const ___tracy_source_location_data* site) noexcept
    {
        if (profiler_on()) {
            m_zone = ___tracy_emit_zone_begin(site, 1);
        }
    }
    GE_FORCEINLINE ~ProfileZone()
    {
        // active is 0 when the profiler was off or no viewer was connected.
        if (m_zone.active != 0 && profiler_on()) {
            ___tracy_emit_zone_end(m_zone);
        }
    }
    ProfileZone(const ProfileZone&) = delete;
    ProfileZone& operator=(const ProfileZone&) = delete;

private:
    TracyCZoneCtx m_zone{};
};

}  // namespace detail

#endif  // GE_ENABLE_PROFILING

}  // namespace ge

#if GE_ENABLE_PROFILING

#    define GE_PROFILE_CONCAT_INNER_(a, b) a##b
#    define GE_PROFILE_CONCAT_(a, b) GE_PROFILE_CONCAT_INNER_(a, b)

// The call site's source location: constant, so no guard and nothing to
// initialize at run time. Tracy keeps its address.
#    define GE_PROFILE_ZONE_(name)                                                                     \
        static constexpr ___tracy_source_location_data GE_PROFILE_CONCAT_(ge_profile_site_, __LINE__){ \
            name, __func__, __FILE__, static_cast<uint32_t>(__LINE__), 0};                             \
        const ::ge::detail::ProfileZone GE_PROFILE_CONCAT_(ge_profile_zone_, __LINE__)                 \
        {                                                                                              \
            &GE_PROFILE_CONCAT_(ge_profile_site_, __LINE__)                                            \
        }

#    define GE_PROFILE_SCOPE GE_PROFILE_ZONE_(nullptr)
#    define GE_PROFILE_SCOPE_N(name) GE_PROFILE_ZONE_(name)

#    define GE_PROFILE_FRAME                       \
        do {                                       \
            if (::ge::detail::profiler_on()) {     \
                ___tracy_emit_frame_mark(nullptr); \
            }                                      \
        } while (false)

#    define GE_PROFILE_THREAD_NAME(name) ::ge::profiler_set_thread_name(name)

#    define GE_PROFILE_ALLOC(ptr, size)                    \
        do {                                               \
            if (::ge::detail::profiler_memory_on()) {      \
                ___tracy_emit_memory_alloc((ptr), (size)); \
            }                                              \
        } while (false)
#    define GE_PROFILE_FREE(ptr)                      \
        do {                                          \
            if (::ge::detail::profiler_memory_on()) { \
                ___tracy_emit_memory_free(ptr);       \
            }                                         \
        } while (false)

// The same in a named memory pool (one per memory tag, F2.2). name: a pointer that
// stays valid while the profiler runs; a block is freed in the pool it was made in.
#    define GE_PROFILE_ALLOC_NAMED(ptr, size, name)                    \
        do {                                                           \
            if (::ge::detail::profiler_memory_on()) {                  \
                ___tracy_emit_memory_alloc_named((ptr), (size), name); \
            }                                                          \
        } while (false)
#    define GE_PROFILE_FREE_NAMED(ptr, name)                  \
        do {                                                  \
            if (::ge::detail::profiler_memory_on()) {         \
                ___tracy_emit_memory_free_named((ptr), name); \
            }                                                 \
        } while (false)

#    define GE_PROFILE_FIBER_ENTER(name)       \
        do {                                   \
            if (::ge::detail::profiler_on()) { \
                ___tracy_fiber_enter(name);    \
            }                                  \
        } while (false)
#    define GE_PROFILE_FIBER_LEAVE             \
        do {                                   \
            if (::ge::detail::profiler_on()) { \
                ___tracy_fiber_leave();        \
            }                                  \
        } while (false)

#else  // profiling compiled out (Shipping)

#    define GE_PROFILE_SCOPE static_cast<void>(0)
#    define GE_PROFILE_SCOPE_N(name) static_cast<void>(0)
#    define GE_PROFILE_FRAME static_cast<void>(0)
#    define GE_PROFILE_THREAD_NAME(name) static_cast<void>(0)
#    define GE_PROFILE_ALLOC(ptr, size) static_cast<void>(0)
#    define GE_PROFILE_FREE(ptr) static_cast<void>(0)
#    define GE_PROFILE_ALLOC_NAMED(ptr, size, name) static_cast<void>(0)
#    define GE_PROFILE_FREE_NAMED(ptr, name) static_cast<void>(0)
#    define GE_PROFILE_FIBER_ENTER(name) static_cast<void>(0)
#    define GE_PROFILE_FIBER_LEAVE static_cast<void>(0)

#endif
