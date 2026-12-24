#pragma once

// Logging (F1.4; D3, D11, R5).
//
//   // In a header, once per category (the export macro only if other modules use it):
//   GE_DECLARE_LOG_CATEGORY(render, GE_RENDER_API);
//   // In one .cpp file, with the level it starts at:
//   GE_DEFINE_LOG_CATEGORY(render, info);
//
//   GE_LOG(render, warning, "texture {} is {} x {}", name, width, height);
//   g_log_category_render.set_level(ge::LogLevel::trace);   // at run time
//
// Levels, most severe first: fatal, error, warning, info, debug, trace. A
// category passes every level up to its own; fatal always passes. A fatal
// message is written and flushed, then the process stops like a failed assert
// (call stack, debugger, abort; exit code kAssertExitCode in death-test mode).
//
// Cost. A disabled level costs one load and one compare at the call site. An
// enabled call formats the message on the calling thread, at once, into that
// thread's own ring buffer: no lock, no heap allocation. The writer thread
// drains the rings to the sinks (console, the file sink os installs, any sink
// added with add_log_sink). A message is at most 1 KiB of text; a longer one
// is cut, ending with " [cut]". If a thread logs faster than the writer drains
// and its ring fills, the thread waits: no message is dropped.
//
// Order. Every message is stamped with the steady clock when it is published,
// and the writer merges the rings by stamp: a thread's messages stay in order,
// and so do a job's when it moves to another thread (the stamp is kept in the
// per-fiber context, F1.6). Messages from different threads come out in time
// order, except that two stamped within one clock tick of each other (1 ns on
// bare-metal Linux, 100 ns on Windows and under Hyper-V) may come out in either
// order, even if one thread signalled the other in between. There is no shared
// counter, so threads that log at once do not slow each other down.
//
// Threads. Engine threads get a ring from the thread start hook (ThreadHooks.h).
// Other threads (SDL's, a library's, or an engine thread before its start hook)
// share one ring, behind a lock. Before os starts the writer, and after it stops,
// messages go straight to the sinks on the calling thread: the console (stderr)
// until os adds others.
//
// Log context. A LogPrefixScope puts a prefix in front of every message logged
// in its scope, in the per-fiber context (F1.6), so it follows a job across
// threads.
//
// Sinks must not log: a message logged inside a sink goes to stderr directly.
//
// The writer's controls (its wait hooks, run, stop) are in ge/base/LogWriter.h.
// This header stays without <atomic>, for its front-end budget (plan 2.2).

#include <fmt/base.h>

#include "ge/base/Compiler.h"
#include "ge/base/FiberContext.h"
#include "ge/base/Types.h"
#include "ge/base/api.h"
#include "ge/base/detail/RelaxedAtomic.h"

namespace ge {

enum class LogLevel : u8 {
    fatal,
    error,
    warning,
    info,
    debug,
    trace,
};

// "fatal", "error", "warning", "info", "debug" or "trace".
[[nodiscard]] GE_BASE_API const char* log_level_name(LogLevel level) noexcept;

// A log category: a name and the most verbose level it lets through. Defined
// with GE_DEFINE_LOG_CATEGORY; constant-initialized, so usable before main().
class LogCategory {
public:
    constexpr LogCategory(const char* name, LogLevel level) noexcept : m_name(name), m_level(static_cast<u8>(level)) {}
    LogCategory(const LogCategory&) = delete;
    LogCategory& operator=(const LogCategory&) = delete;

    [[nodiscard]] const char* name() const noexcept { return m_name; }
    [[nodiscard]] LogLevel level() const noexcept { return static_cast<LogLevel>(detail::relaxed_load(m_level)); }
    // Any thread, any time; other threads see the change soon, not at once.
    void set_level(LogLevel level) noexcept { detail::relaxed_store(m_level, static_cast<u8>(level)); }

    // The call-site check: one load and one compare.
    [[nodiscard]] GE_FORCEINLINE bool enabled(LogLevel level) const noexcept
    {
        return static_cast<u8>(level) <= detail::relaxed_load(m_level);
    }

private:
    const char* m_name;
    u8 m_level;  // atomic: read and written only through relaxed_load and relaxed_store
};

// One message, as a sink sees it. Pointers are valid only during the call.
struct LogRecord {
    u64 sequence;  // the order key: the steady-clock stamp in ns (not unique across threads)
    u64 time_ns;   // since logging started (the same stamp)
    LogLevel level;
    const char* category;     // category name
    const char* file;         // where it was logged ("" for an assert report)
    int line;                 //
    const char* thread_name;  // from the thread start hook; "-" for other threads
    const char* text;         // the message, null-terminated; prefix included
    usize text_length;
};

// A sink. write gets the record and the line the console prints (no colors,
// ends with '\n'). Called on the writer thread, or on the logging thread while
// no writer runs; never on two threads at once. flush is optional.
struct LogSink {
    void (*write)(void* user, const LogRecord& record, const char* line, usize line_length) noexcept = nullptr;
    void (*flush)(void* user) noexcept = nullptr;
    void* user = nullptr;
};

// Up to 8 sinks besides the console. add returns false when full. remove finds
// the sink by write and user; once it returns, the sink is not called again.
GE_BASE_API bool add_log_sink(const LogSink& sink) noexcept;
GE_BASE_API void remove_log_sink(const LogSink& sink) noexcept;

// The built-in console sink (stderr). On by default, without colors; os turns
// colors on when stderr is a terminal that shows them.
GE_BASE_API void set_log_console_enabled(bool enabled) noexcept;
GE_BASE_API void set_log_console_colors(bool enabled) noexcept;

// Waits until every message logged before the call has reached the sinks, then
// flushes them.
GE_BASE_API void flush_log() noexcept;

// Puts "[prefix] " in front of every message logged in this scope by the code
// running on this fiber (or engine thread). Does nothing on a thread without a
// context. The text must outlive the scope.
class LogPrefixScope {
public:
    explicit LogPrefixScope(const char* prefix) noexcept : m_context(current_fiber_context())
    {
        if (m_context != nullptr) {
            m_previous = m_context->log.prefix;
            m_context->log.prefix = prefix;
        }
    }
    ~LogPrefixScope()
    {
        if (m_context != nullptr) {
            m_context->log.prefix = m_previous;
        }
    }
    LogPrefixScope(const LogPrefixScope&) = delete;
    LogPrefixScope& operator=(const LogPrefixScope&) = delete;

private:
    FiberContext* m_context;  // the context moves with the fiber, so it may be kept
    const char* m_previous = nullptr;
};

namespace detail {

// A GE_LOG call site. Constant: no guard, no initialization at run time. The
// category is passed separately, because the address of a category imported
// from a DLL is not a constant.
struct LogSite {
    LogLevel level;
    int line;
    const char* file;
    const char* format;  // for deferred formatting later; the call passes it checked
};

GE_NOINLINE GE_BASE_API void log_message(const LogCategory& category, const LogSite& site, fmt::string_view format,
                                         fmt::format_args args) noexcept;

template <class... Args>
GE_FORCEINLINE void log_call(const LogCategory& category, const LogSite& site, fmt::format_string<Args...> format,
                             const Args&... args) noexcept
{
    log_message(category, site, format.get(), fmt::make_format_args(args...));
}

}  // namespace detail

// The category everything in base logs to.
#define GE_LOG_CATEGORY_(Name) g_log_category_##Name
#define GE_DECLARE_LOG_CATEGORY(Name, ...) extern __VA_ARGS__ ::ge::LogCategory GE_LOG_CATEGORY_(Name)
#define GE_DEFINE_LOG_CATEGORY(Name, Level)            \
    constinit ::ge::LogCategory GE_LOG_CATEGORY_(Name) \
    {                                                  \
        #Name, ::ge::LogLevel::Level                   \
    }

GE_DECLARE_LOG_CATEGORY(core, GE_BASE_API);

}  // namespace ge

// GE_LOG(category, level, format, args...): format is a string literal, checked
// against the arguments at compile time.
#define GE_LOG(Category, Level, format, ...)                                                                       \
    do {                                                                                                           \
        if (GE_LOG_CATEGORY_(Category).enabled(::ge::LogLevel::Level)) {                                           \
            static constexpr ::ge::detail::LogSite ge_log_site{::ge::LogLevel::Level, __LINE__, __FILE__, format}; \
            ::ge::detail::log_call(GE_LOG_CATEGORY_(Category), ge_log_site, format __VA_OPT__(, ) __VA_ARGS__);    \
        }                                                                                                          \
    } while (false)
