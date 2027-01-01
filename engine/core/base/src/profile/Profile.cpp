// Profiling markers: the profiler's lifetime and switches (F1.5; R17), zones, and fibers
// (F6.12). See ge/base/Profile.h.

#include "ge/base/Profile.h"

#if GE_ENABLE_PROFILING
#    include <client/TracyProfiler.hpp>  // ConnectionId(), which the C API does not have
#    include <cstdlib>
#    include <cstring>
#    include <mutex>

#    if defined(_MSC_VER)
#        include <intrin.h>  // __cpuid (MSVC, clang-cl)
#    else
#        include <cpuid.h>  // __get_cpuid (Clang, GCC)
#    endif

#    include "ge/base/Log.h"
#endif

namespace ge {

#if GE_ENABLE_PROFILING

namespace detail {
constinit std::atomic<u8> g_profiler_state{0};
constinit std::atomic<ProfilerProbe*> g_profiler_probe{nullptr};
}  // namespace detail

namespace {

using detail::g_profiler_probe;
using detail::ProfilerEvent;
using detail::ProfilerProbe;

// Which viewer is connected, by a number that no other connection of this process has, or 0.
// Only while the profiler runs.
GE_FORCEINLINE u64 current_connection() noexcept
{
    if (const ProfilerProbe* const probe = g_profiler_probe.load(std::memory_order_acquire); probe != nullptr)
        [[unlikely]] {
        return probe->connection.load(std::memory_order_acquire);
    }
#    if defined(TRACY_ON_DEMAND)
    const tracy::Profiler& profiler = tracy::GetProfiler();
    return profiler.IsConnected() ? profiler.ConnectionId() : 0;
#    else
    return 1;  // it records from the start, for whoever connects first
#    endif
}

// True if a test took the event.
bool give_to_probe(ProfilerEvent event, const char* name, u64 zone) noexcept
{
    const ProfilerProbe* const probe = g_profiler_probe.load(std::memory_order_acquire);
    if (probe == nullptr) [[likely]] {
        return false;
    }
    probe->on_event(event, name, zone);
    return true;
}

void enter_fiber(FiberContext& fiber, u64 connection) noexcept
{
    fiber.profiler_connection = connection;
    if (!give_to_probe(ProfilerEvent::fiber_enter, fiber.profiler_name, 0)) {
        ___tracy_fiber_enter(fiber.profiler_name);
    }
}

// Before anything that belongs on the running fiber's track.
void announce_fiber(u64 connection) noexcept
{
    FiberContext* const context = current_fiber_context();
    if (context != nullptr && context->profiler_name != nullptr && context->profiler_connection != connection) {
        enter_fiber(*context, connection);
    }
}

// Start and stop only: cold, and never taken by a marker.
std::mutex g_lifetime_mutex;

// Set by the first stop, under the mutex. Tracy is started at most once per process:
// its startup sets up only the calling thread's producer state, so a second start
// after a stop would leave other threads' state from the first run (untested in
// Tracy, and not something to find out in a capture).
bool g_profiler_stopped = false;

// Tracy reads time with RDTSC and calls exit(1) in its startup when the TSC is
// not invariant (CPUID 0x80000007, EDX bit 8). Checked here first, so a Profile
// build on such a machine runs without the profiler instead of ending.
bool tsc_is_invariant() noexcept
{
    // Tracy's own override. The CRT deprecates getenv; _dupenv_s copies the value.
#    if defined(_MSC_VER)
    char* skip = nullptr;
    usize skip_length = 0;
    const bool skip_check = _dupenv_s(&skip, &skip_length, "TRACY_NO_INVARIANT_CHECK") == 0 && skip != nullptr
        && skip[0] == '1';
    std::free(skip);
#    else
    const char* skip = std::getenv("TRACY_NO_INVARIANT_CHECK");
    const bool skip_check = skip != nullptr && skip[0] == '1';
#    endif
    if (skip_check) {
        return true;
    }
#    if defined(_MSC_VER)
    int regs[4] = {};
    __cpuid(regs, static_cast<int>(0x80000000u));
    if (static_cast<unsigned>(regs[0]) < 0x80000007u) {
        return false;
    }
    __cpuid(regs, static_cast<int>(0x80000007u));
    return (static_cast<unsigned>(regs[3]) & (1u << 8)) != 0;
#    else
    unsigned eax = 0;
    unsigned ebx = 0;
    unsigned ecx = 0;
    unsigned edx = 0;
    // __get_cpuid checks the highest extended leaf itself.
    if (__get_cpuid(0x80000007u, &eax, &ebx, &ecx, &edx) == 0) {
        return false;
    }
    return (edx & (1u << 8)) != 0;
#    endif
}

}  // namespace

TracyCZoneCtx detail::profile_zone_begin(const ___tracy_source_location_data* site, const char* name) noexcept
{
    const u64 connection = current_connection();
    if (connection == 0) [[likely]] {
        return {};
    }
    announce_fiber(connection);
    if (g_profiler_probe.load(std::memory_order_acquire) != nullptr) {
        static constinit std::atomic<u32> numbers{0};
        TracyCZoneCtx zone{};
        zone.id = numbers.fetch_add(1, std::memory_order_relaxed) + 1;
        zone.active = 1;
        give_to_probe(ProfilerEvent::zone_begin, name != nullptr ? name : site->name, zone.id);
        return zone;
    }
    if (name == nullptr) {
        return ___tracy_emit_zone_begin(site, 1);
    }
    // A source location of its own, which the viewer frees: the name's memory may not outlive
    // the recording, and zones are told apart by their source location.
    return ___tracy_emit_zone_begin_alloc(___tracy_alloc_srcloc_name(site->line, site->file, std::strlen(site->file),
                                                                     site->function, std::strlen(site->function), name,
                                                                     std::strlen(name), site->color),
                                          1);
}

void detail::profile_zone_end(TracyCZoneCtx zone) noexcept
{
    if (!give_to_probe(ProfilerEvent::zone_end, nullptr, zone.id)) {
        ___tracy_emit_zone_end(zone);
    }
}

void detail::profile_zone_value(TracyCZoneCtx zone, u64 value) noexcept
{
    if (!give_to_probe(ProfilerEvent::zone_value, nullptr, value)) {
        ___tracy_emit_zone_value(zone, value);
    }
}

void detail::profile_zone_text(TracyCZoneCtx zone, const char* text) noexcept
{
    if (!give_to_probe(ProfilerEvent::zone_text, text, zone.id)) {
        ___tracy_emit_zone_text(zone, text, std::strlen(text));
    }
}

void detail::profile_fiber_switch(FiberContext& to) noexcept
{
    const u64 connection = current_connection();
    if (connection == 0) [[likely]] {
        return;
    }
    if (to.profiler_name != nullptr) {
        enter_fiber(to, connection);  // ends the other fiber's turn on this thread, too
        return;
    }
    const FiberContext* const from = current_fiber_context();
    if (from != nullptr && from->profiler_name != nullptr && from->profiler_connection == connection
        && !give_to_probe(ProfilerEvent::fiber_leave, from->profiler_name, 0)) {
        ___tracy_fiber_leave();
    }
}

bool profiler_connected() noexcept
{
    return detail::profiler_on() && current_connection() != 0;
}

void profiler_message(const char* text) noexcept
{
    if (!detail::profiler_on()) {
        return;
    }
    const u64 connection = current_connection();
    if (connection == 0) {
        return;
    }
    announce_fiber(connection);
    if (!give_to_probe(ProfilerEvent::message, text, 0)) {
        ___tracy_emit_logString(TracyMessageSeverityInfo, 0, 0, std::strlen(text), text);
    }
}

bool profiler_start() noexcept
{
    const std::scoped_lock lock(g_lifetime_mutex);
    if (detail::profiler_on()) {
        return true;
    }
    if (g_profiler_stopped) {
        GE_LOG(core, warning, "profiler not started: it already ran and stopped in this process (Tracy starts once)");
        return false;
    }
    if (!tsc_is_invariant()) {
        GE_LOG(core, warning,
               "profiler not started: this CPU has no invariant TSC (set TRACY_NO_INVARIANT_CHECK=1 to start it "
               "anyway)");
        return false;
    }
    ___tracy_startup_profiler();
    // Release: a thread that sees the bit also sees what the startup created.
    detail::g_profiler_state.fetch_or(detail::kProfilerRunning, std::memory_order_release);
    return true;
}

void profiler_stop() noexcept
{
    const std::scoped_lock lock(g_lifetime_mutex);
    if (!detail::profiler_on()) {
        return;
    }
    // Markers stop calling Tracy first. Other threads must already have stopped
    // (Profile.h); Tracy's own threads are joined by the shutdown.
    detail::g_profiler_state.fetch_and(static_cast<u8>(~detail::kProfilerRunning), std::memory_order_acq_rel);
    ___tracy_shutdown_profiler();
    g_profiler_stopped = true;
}

bool profiler_running() noexcept
{
    return detail::profiler_on();
}

void set_profiler_memory_events(bool enabled) noexcept
{
    if (enabled) {
        detail::g_profiler_state.fetch_or(detail::kProfilerMemory, std::memory_order_relaxed);
    } else {
        detail::g_profiler_state.fetch_and(static_cast<u8>(~detail::kProfilerMemory), std::memory_order_relaxed);
    }
}

bool profiler_memory_events() noexcept
{
    return (detail::g_profiler_state.load(std::memory_order_relaxed) & detail::kProfilerMemory) != 0;
}

void profiler_set_thread_name(const char* name) noexcept
{
    // Tracy keeps the names in memory its shutdown frees, so only while it runs.
    if (name != nullptr && detail::profiler_on()) {
        ___tracy_set_thread_name(name);
    }
}

#else  // profiling compiled out (Shipping): no Tracy call, so no Tracy code is linked

bool profiler_start() noexcept
{
    return false;
}
void profiler_stop() noexcept
{
}
bool profiler_running() noexcept
{
    return false;
}
void set_profiler_memory_events(bool) noexcept
{
}
bool profiler_memory_events() noexcept
{
    return false;
}
void profiler_set_thread_name(const char*) noexcept
{
}
bool profiler_connected() noexcept
{
    return false;
}
void profiler_message(const char*) noexcept
{
}

#endif

}  // namespace ge
