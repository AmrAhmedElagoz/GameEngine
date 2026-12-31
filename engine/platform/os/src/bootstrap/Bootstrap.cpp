// os::initialize() and os::shutdown() (F5.1). See ge/os/Bootstrap.h. The OS-specific
// pieces are in src/linux/Bootstrap.cpp and src/windows/Bootstrap.cpp.
//
// Every step that can fail (the log file, SDL) is undone by stop_steps(), which
// shutdown() also uses, so a failed initialize() leaves the process as it found it,
// except for Tracy (it runs once per process, ge/base/Profile.h). That is why the log
// file is opened before Tracy starts; SDL comes last, after logging, so its error
// reaches every sink.

#include "ge/os/Bootstrap.h"

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_video.h>
#include <atomic>
#include <cstring>

#include "bootstrap/BootstrapDetail.h"
#include "ge/base/Allocator.h"
#include "ge/base/Assert.h"
#include "ge/base/Log.h"
#include "ge/base/LogWriter.h"
#include "ge/base/MemoryDebug.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/PageAllocator.h"
#include "ge/base/Profile.h"
#include "ge/base/ThreadHooks.h"
#include "ge/os/Futex.h"
#include "ge/os/StackTrace.h"
#include "ge/os/SystemInfo.h"
#include "ge/os/Thread.h"
#include "ge/os/VirtualMemory.h"
#include "thread/ThreadDetail.h"

namespace ge::os {

// os's log category: the startup lines and the platform layer's own messages.
GE_DECLARE_LOG_CATEGORY(os);
GE_DEFINE_LOG_CATEGORY(os, info);

namespace {

// What initialize() has done so far, so stop_steps() undoes exactly that. Touched only
// by the main thread, between initialize() and shutdown().
struct BootstrapState {
    const char* app_name = "ge";
    u32 main_thread_id = 0;

    detail::LogFile log_file;
    LogSink file_sink;
    LogSink debugger_sink;
    bool file_sink_added = false;
    bool debugger_sink_added = false;

    bool profiler_started = false;  // by initialize(), so shutdown() stops it
    bool main_thread_started = false;
    bool hooks_installed = false;
    bool console_colors = false;
    bool writer_started = false;
    bool sdl_started = false;
};

constinit BootstrapState g_bootstrap{};

// The log writer's Thread is never destroyed. A process that ends without shutdown()
// (exit(), a fatal error, a death test) would otherwise run ~Thread on a thread that was
// never joined, which is fatal; on Windows a DLL's globals are destroyed even on _exit.
union LogWriterStorage {
    constexpr LogWriterStorage() noexcept : thread() {}
    ~LogWriterStorage() {}  // NOLINT(modernize-use-equals-default): must not destroy thread
    LogWriterStorage(const LogWriterStorage&) = delete;
    LogWriterStorage& operator=(const LogWriterStorage&) = delete;
    Thread thread;
};
constinit LogWriterStorage g_log_writer_storage;
Thread& g_log_writer = g_log_writer_storage.thread;
constinit std::atomic<bool> g_bootstrap_initialized{false};
// SDL_SetMemoryFunctions is called once per process: SDL may keep blocks across
// SDL_Quit(), and they must be freed by the same functions.
bool g_sdl_memory_routed = false;

// --- base's hooks -----------------------------------------------------------------------

void write_log_file_sink(void* user, const LogRecord&, const char* line, usize length) noexcept
{
    detail::write_log_file(*static_cast<const detail::LogFile*>(user), line, length);
}

void run_log_writer_thread(void*)
{
    run_log_writer();
}

// base's PageAccess has os's values, but is its own type.
Result<void> protect_pages(void* address, usize size, ge::PageAccess access) noexcept
{
    switch (access) {
    case ge::PageAccess::none: return protect(address, size, PageAccess::none);
    case ge::PageAccess::read: return protect(address, size, PageAccess::read);
    case ge::PageAccess::read_write: return protect(address, size, PageAccess::read_write);
    }
    return unexpected(ErrorCode::invalid_argument);
}

PageAllocatorHooks page_allocator_hooks() noexcept
{
    PageAllocatorHooks hooks;
    hooks.reserve = &reserve;
    hooks.commit = &commit;
    hooks.decommit = &decommit;
    hooks.release = &release;
    hooks.protect = &protect_pages;
    hooks.allocate_large_pages = &allocate_large_pages;
    hooks.reserve_granularity = kReserveGranularity;
    hooks.large_page_size = large_page_kind() == LargePageKind::none ? 0 : large_page_size();
    return hooks;
}

// --- SDL --------------------------------------------------------------------------------
// Its allocations go to the engine heap under the platform tag (D20). SDL's free and
// realloc pass no size: base's C-style heap counts by usable size.

void* SDLCALL sdl_heap_malloc(size_t size)
{
    return heap_malloc(size, MemoryTag::platform);
}

void* SDLCALL sdl_heap_calloc(size_t count, size_t size)
{
    return heap_calloc(count, size, MemoryTag::platform);
}

void* SDLCALL sdl_heap_realloc(void* block, size_t size)
{
    return heap_realloc(block, size, MemoryTag::platform);
}

void SDLCALL sdl_heap_free(void* block)
{
    heap_free(block, MemoryTag::platform);
}

Result<void> start_sdl(const OsDesc& desc, BootstrapState& state) noexcept
{
    if (!g_sdl_memory_routed) {
        if (!SDL_SetMemoryFunctions(&sdl_heap_malloc, &sdl_heap_calloc, &sdl_heap_realloc, &sdl_heap_free)) {
            GE_LOG(os, error, "SDL refused the engine's allocator: {}", SDL_GetError());
            return unexpected(ErrorCode::unsupported);
        }
        g_sdl_memory_routed = true;
    }
    SDL_SetAppMetadata(state.app_name, nullptr, nullptr);

    SDL_InitFlags flags = 0;
    if (desc.video) {
        flags |= SDL_INIT_VIDEO;  // with events
    }
    if (desc.gamepads) {
        flags |= SDL_INIT_GAMEPAD;  // with joysticks and events
    }
    if (!SDL_Init(flags)) {
        GE_LOG(os, error, "SDL could not start ({}{}{}): {}", desc.video ? "video" : "",
               desc.video && desc.gamepads ? ", " : "", desc.gamepads ? "gamepads" : "", SDL_GetError());
        SDL_Quit();  // whatever subsystems did start
        return unexpected(ErrorCode::unsupported);
    }
    state.sdl_started = true;
    return {};
}

// --- The startup log ----------------------------------------------------------------------

constexpr const char* kBuildName =
#if defined(GE_BUILD_DEBUG)
    "Debug";
#elif defined(GE_BUILD_DEVELOPMENT)
    "Development";
#elif defined(GE_BUILD_PROFILE)
    "Profile";
#else
    "Shipping";
#endif

constexpr u64 kMiB = u64{1024} * 1024;

const char* large_page_kind_name(LargePageKind kind) noexcept
{
    switch (kind) {
    case LargePageKind::locked: return "locked";
    case LargePageKind::transparent: return "transparent";
    case LargePageKind::none: break;
    }
    return "none";
}

void log_startup(const OsDesc& desc, const BootstrapState& state) noexcept
{
    const OsInfo& system = os_info();
    const CpuInfo& cpu = cpu_info();
    const CpuTopology& topology = cpu_topology();
    const MemoryStatus memory = memory_status();

    GE_LOG(os, info, "{}: {} build, profiler {}", state.app_name, kBuildName, profiler_running() ? "on" : "off");
    GE_LOG(os, info, "OS: {} ({}.{}.{}){}{}", system.name, system.major, system.minor, system.build,
           system.wine_version[0] != '\0' ? ", Wine " : "", system.wine_version);
    GE_LOG(os, info, "CPU: {}, {} cores ({} performance, {} efficiency, {} low-power), {} of {} logical CPUs usable",
           cpu.brand, topology.core_count, topology.performance_count, topology.efficiency_count,
           topology.low_power_count, topology.usable_count, topology.logical_count);
    if (topology.cpu_quota != 0) {
        GE_LOG(os, info, "CPU quota: {} CPUs' worth of time (a container's limit)", topology.cpu_quota);
    }

    char features[256] = {};
    usize length = 0;
    for (u32 i = 0; i < static_cast<u32>(CpuFeature::count); ++i) {
        const auto feature = static_cast<CpuFeature>(i);
        if (!cpu.features.has(feature)) {
            continue;
        }
        const char* const name = cpu_feature_name(feature);
        const usize name_length = std::strlen(name);
        if (length + name_length + 2 > sizeof(features)) {
            break;
        }
        if (length != 0) {
            features[length++] = ' ';
        }
        std::memcpy(features + length, name, name_length + 1);  // with its terminator
        length += name_length;
    }
    GE_LOG(os, info, "CPU features: {}", length != 0 ? features : "none of the optional ones");

    GE_LOG(os, info, "Memory: {} MiB, {} MiB available", memory.total / kMiB, memory.available / kMiB);
    const LargePageKind large_pages = large_page_kind();
    if (large_pages == LargePageKind::none) {
        GE_LOG(os, info, "Large pages: none");
    } else {
        GE_LOG(os, info, "Large pages: {}, {} KiB", large_page_kind_name(large_pages), large_page_size() / 1024);
    }

    const char* const video = desc.video && state.sdl_started ? SDL_GetCurrentVideoDriver() : nullptr;
    GE_LOG(os, info, "Video: {}; gamepads: {}", video != nullptr ? video : "off",
           desc.gamepads && state.sdl_started ? "on" : "off");
}

// --- Undo ---------------------------------------------------------------------------------

// Reverse order of initialize(). Every flag false: does nothing.
void stop_steps(BootstrapState& state) noexcept
{
    if (state.sdl_started) {
        SDL_Quit();
    }
    if (state.writer_started) {
        stop_log_writer();  // after writing everything already logged
        g_log_writer.join();
    }
    if (state.debugger_sink_added) {
        remove_log_sink(state.debugger_sink);
    }
    if (state.console_colors) {
        set_log_console_colors(false);
        detail::restore_console();
    }
    if (state.hooks_installed) {
        uninstall_page_allocator();  // asserts that every reservation was released
        set_log_wait_hooks({});
        set_assert_hooks({});
    }
    if (state.main_thread_started) {
        sample_memory_peaks();
        on_thread_exit();  // the main thread's counts into the totals
        detail::main_thread_os_exit();
    }
    if (state.profiler_started) {
        profiler_stop();  // no other engine thread runs, and SDL's have ended
    }
    // Last, so a message from the steps above still reaches the file.
    if (state.file_sink_added) {
        remove_log_sink(state.file_sink);
    }
    detail::close_log_file(state.log_file);
    state = BootstrapState{};
}

}  // namespace

Result<void> initialize(const OsDesc& desc) noexcept
{
    GE_ASSERT(!g_bootstrap_initialized.load(std::memory_order_relaxed),
              "os::initialize() called twice: call os::shutdown() first");
    if (g_bootstrap_initialized.load(std::memory_order_relaxed)) {
        return {};
    }
    BootstrapState& state = g_bootstrap;
    state = BootstrapState{};
    state.app_name = desc.app_name != nullptr ? desc.app_name : "ge";
    state.main_thread_id = this_thread::id();

    // 1. The process's CPUs (with the rest of the topology, for the startup log), read
    //    before anything narrows a thread's affinity (Thread.h).
    static_cast<void>(cpu_topology());

    // 2. The log file: it can fail, so before Tracy.
    if (desc.log_file != nullptr) {
        const Result<void> opened = detail::open_log_file(desc.log_file, state.log_file);
        if (!opened) {
            GE_LOG(os, error, "cannot open the log file \"{}\" (OS error {})", desc.log_file, opened.error().os_code);
            return opened;
        }
        state.file_sink = {.write = &write_log_file_sink, .user = &state.log_file};
        if (!add_log_sink(state.file_sink)) {
            GE_LOG(os, error, "no room for the log file's sink: base's sinks are all taken");
            stop_steps(state);
            return unexpected(ErrorCode::busy);
        }
        state.file_sink_added = true;
    }

    // 3. Tracy, before any engine thread exists, so every thread's name reaches the
    //    viewer. One the app started itself is left to the app.
    if (desc.start_profiler && !profiler_running()) {
        detail::prepare_profiler();
        state.profiler_started = profiler_start();
    }

    // 4. The main thread gets what os::Thread gives every other engine thread.
    detail::main_thread_os_start();
    on_thread_start("main");
    state.main_thread_started = true;

    // 5. base's hooks.
    set_assert_hooks(
        {.print_stack = &print_stack_trace, .break_if_debugger_attached = &detail::break_if_debugger_attached});
    set_log_wait_hooks({.wait = &futex_wait_for, .wake_all = &futex_wake_all});
    install_page_allocator(page_allocator_hooks());
#if GE_MEMORY_DETAIL
    // stop_steps() leaves these in: the leak report runs after shutdown().
    memory_debug::set_call_stack_hooks({.capture = &capture_stack_trace, .format = &format_stack_trace});
#endif
    state.hooks_installed = true;

    // 6. Logging: console colors, the debugger's window, the writer thread.
    state.console_colors = detail::enable_console_colors();
    if (state.console_colors) {
        set_log_console_colors(true);
    }
    if (detail::debugger_log_sink(state.debugger_sink)) {
        state.debugger_sink_added = add_log_sink(state.debugger_sink);
    }
    const Result<void> writer = g_log_writer.create({.entry = &run_log_writer_thread, .name = "log writer"});
    if (writer) {
        state.writer_started = true;
        // Until the writer runs, a stop_log_writer() would be lost: run_log_writer()
        // clears the request when it starts, and shutdown()'s join would never return.
        // So initialize() returns only once the writer runs (some microseconds).
        while (!log_writer_running()) {
            this_thread::yield();
        }
    } else {
        GE_LOG(os, warning, "no log writer thread (OS error {}): each thread writes its own messages",
               writer.error().os_code);
    }

    // 7. SDL: video, events and gamepads only.
    if (desc.video || desc.gamepads) {
        const Result<void> sdl = start_sdl(desc, state);
        if (!sdl) {
            stop_steps(state);
            return sdl;
        }
    }

    // 8. What a bug report needs first.
    log_startup(desc, state);

    g_bootstrap_initialized.store(true, std::memory_order_release);
    return {};
}

void shutdown() noexcept
{
    if (!g_bootstrap_initialized.load(std::memory_order_acquire)) {
        return;
    }
    BootstrapState& state = g_bootstrap;
    GE_ASSERT(this_thread::id() == state.main_thread_id,
              "os::shutdown() must run on the thread that called os::initialize()");
    [[maybe_unused]] const u32 own_threads = state.writer_started ? 1 : 0;
    [[maybe_unused]] const u32 live_threads = detail::live_thread_count();
    GE_ASSERT(live_threads == own_threads,
              "os::shutdown() with {} engine thread(s) not joined: join every os::Thread first",
              live_threads - own_threads);

    stop_steps(state);
    g_bootstrap_initialized.store(false, std::memory_order_release);
}

bool is_initialized() noexcept
{
    return g_bootstrap_initialized.load(std::memory_order_acquire);
}

}  // namespace ge::os
