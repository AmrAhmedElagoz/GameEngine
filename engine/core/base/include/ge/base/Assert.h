#pragma once

// Asserts (F1.2; D4, D21).
//
//   GE_ASSERT(index < size);
//   GE_ASSERT(index < size, "index {} out of range {}", index, size);
//   GE_VERIFY(file.close());              // the call runs in every build
//   if (!GE_ENSURE(texture != nullptr, "missing {}", name)) { return; }
//   GE_UNREACHABLE("unknown mode {}", static_cast<int>(mode));
//
// | Macro          | Debug, Development                | Profile, Shipping                 |
// | GE_ASSERT      | checks; a failure stops           | compiled out, cond not evaluated  |
// | GE_VERIFY      | checks; a failure stops           | cond evaluated, not checked       |
// | GE_ENSURE      | reports once per site, continues  | cond evaluated, not reported      |
// | GE_UNREACHABLE | a failure stops                   | optimizer hint (undefined if hit) |
// GE_ENSURE always returns its condition, so it can guard a recovery path.
//
// Profile checks exactly what Shipping checks (D21): GE_ENABLE_ASSERTS, from
// ge::build_config, is 1 only in Debug and Development.
//
// A failed GE_ASSERT, GE_VERIFY or GE_UNREACHABLE never returns, even in tests
// (D4): it reports the failure (below), prints the call stack and breaks into an attached debugger through
// the hooks os installs (F5), then calls abort(), so the crash handler runs. In
// death-test mode it skips the debugger and exits with kAssertExitCode (D5).
// The report names the macro, the expression, the file and line, and the message.
// It goes through the log (F1.4), after everything logged before it: to the
// console (stderr) and every sink os adds.
//
// The check costs one compare and branch; the failure path is a cold,
// non-inlined call. Messages use {fmt} format strings, checked at compile time,
// and are formatted into a stack buffer: no heap allocation.

#include <fmt/base.h>

#include "ge/base/Compiler.h"
#include "ge/base/Types.h"
#include "ge/base/api.h"

namespace ge {

// Exit code of a failed assert in death-test mode (D5).
inline constexpr int kAssertExitCode = 70;

// What os plugs in (F5). Null members keep the default behavior.
struct AssertHooks {
    // Replaces where a finished report goes. Default: the log's sinks (F1.4),
    // after the log is flushed.
    void (*write)(const char* text, usize length) = nullptr;
    // Prints the failing thread's call stack (F5.14). Default: none.
    void (*print_stack)() = nullptr;
    // Breaks into the debugger if one is attached. Default: none.
    void (*break_if_debugger_attached)() = nullptr;
};

GE_BASE_API void set_assert_hooks(const AssertHooks& hooks) noexcept;

// Death-test mode (D5): a failed assert skips the debugger and exits with
// kAssertExitCode. Set by the test runner in the child process.
GE_BASE_API void set_assert_death_test_mode(bool enabled) noexcept;

// A failed GE_ENSURE: where, and the formatted message (null-terminated).
struct EnsureReport {
    const char* expression;
    const char* file;
    int line;
    const char* message;  // empty if none
};

// Replaces what a failed GE_ENSURE does. Default: on the first failure at a call
// site, write the report and the stack and break into an attached debugger;
// then continue. An installed handler (tests record and continue) sees every
// failure. Returns the previous handler; null restores the default.
using EnsureHandler = void (*)(const EnsureReport& report);
GE_BASE_API EnsureHandler set_ensure_handler(EnsureHandler handler) noexcept;

namespace detail {

struct AssertSite {
    const char* macro;       // "GE_ASSERT", ...
    const char* expression;  // the condition as written
    const char* file;
    int line;
};

// A GE_ENSURE call site; reported is set on its first failure.
struct EnsureSite {
    AssertSite site;
    int reported;
};

// The failure paths exist only where the checks do (Debug, Development): a
// Profile or Shipping binary, shared libraries included, has none of them (D21,
// checked by build.symbol_policy).
#if GE_ENABLE_ASSERTS
[[noreturn]] GE_COLD GE_NOINLINE GE_BASE_API void assert_failed(const AssertSite& site) noexcept;
[[noreturn]] GE_COLD GE_NOINLINE GE_BASE_API void assert_failed_message(const AssertSite& site, fmt::string_view format,
                                                                        fmt::format_args args) noexcept;

// Message arguments are taken by value: a reference would make the caller keep
// them in memory, so the hot path would spill registers before the check even
// passes. Pass large or move-only values as something cheap (a pointer, a
// string view).
template <class... Args>
[[noreturn]] GE_COLD GE_NOINLINE void assert_failed(const AssertSite& site, fmt::format_string<Args...> format,
                                                    Args... args) noexcept
{
    assert_failed_message(site, format.get(), fmt::make_format_args(args...));
}
#endif  // GE_ENABLE_ASSERTS

// A fatal error that is not an assert (out of memory, a fixed buffer
// exceeded): writes the text and the stack and stops like a failed assert, in
// every configuration, honoring death-test mode.
[[noreturn]] GE_COLD GE_NOINLINE GE_BASE_API void fatal_error(const char* text) noexcept;

#if GE_ENABLE_ASSERTS
GE_COLD GE_NOINLINE GE_BASE_API bool ensure_failed(EnsureSite& site) noexcept;
GE_COLD GE_NOINLINE GE_BASE_API bool ensure_failed_message(EnsureSite& site, fmt::string_view format,
                                                           fmt::format_args args) noexcept;

template <class... Args>
GE_COLD GE_NOINLINE bool ensure_failed(EnsureSite& site, fmt::format_string<Args...> format, Args... args) noexcept
{
    return ensure_failed_message(site, format.get(), fmt::make_format_args(args...));
}
#endif  // GE_ENABLE_ASSERTS

// Keeps a disabled assert's message arguments "used" without evaluating them.
template <class... Args>
constexpr void assert_unused(const Args&...) noexcept
{
}

}  // namespace detail
}  // namespace ge

// The failure call, with an optional format string and arguments. The site is
// a temporary built on the cold path only: no static, so asserts work inside
// constexpr functions (a static there needs C++23).
#define GE_ASSERT_FAIL_(macro, expr, ...) \
    ::ge::detail::assert_failed(::ge::detail::AssertSite{macro, expr, __FILE__, __LINE__} __VA_OPT__(, ) __VA_ARGS__)

#if GE_ENABLE_ASSERTS

#    define GE_ASSERT(cond, ...)                                  \
        do {                                                      \
            if (GE_UNLIKELY(!(cond))) {                           \
                GE_ASSERT_FAIL_("GE_ASSERT", #cond, __VA_ARGS__); \
            }                                                     \
        } while (false)

#    define GE_VERIFY(cond, ...)                                  \
        do {                                                      \
            if (GE_UNLIKELY(!(cond))) {                           \
                GE_ASSERT_FAIL_("GE_VERIFY", #cond, __VA_ARGS__); \
            }                                                     \
        } while (false)

#    define GE_UNREACHABLE(...) GE_ASSERT_FAIL_("GE_UNREACHABLE", "unreachable code reached", __VA_ARGS__)

// An expression: true if cond holds; on the first failure at this site it
// reports, then every failure returns false. The lambda only holds the site
// (constant-initialized, no guard); the work is in the cold ensure_failed.
#    define GE_ENSURE(cond, ...)                                                                         \
        (GE_LIKELY(static_cast<bool>(cond)) || [&]() noexcept {                                          \
            static ::ge::detail::EnsureSite ge_ensure_site{{"GE_ENSURE", #cond, __FILE__, __LINE__}, 0}; \
            return ::ge::detail::ensure_failed(ge_ensure_site __VA_OPT__(, ) __VA_ARGS__);               \
        }())

#else  // Profile, Shipping: checks compiled out (D21)

#    define GE_ASSERT(cond, ...)                          \
        do {                                              \
            if constexpr (false) {                        \
                static_cast<void>(cond);                  \
                ::ge::detail::assert_unused(__VA_ARGS__); \
            }                                             \
        } while (false)

#    define GE_VERIFY(cond, ...)                          \
        do {                                              \
            static_cast<void>(cond);                      \
            if constexpr (false) {                        \
                ::ge::detail::assert_unused(__VA_ARGS__); \
            }                                             \
        } while (false)

#    if GE_COMPILER_MSVC
#        define GE_UNREACHABLE_HINT_() __assume(0)
#    else
#        define GE_UNREACHABLE_HINT_() __builtin_unreachable()
#    endif
#    define GE_UNREACHABLE(...)                           \
        do {                                              \
            if constexpr (false) {                        \
                ::ge::detail::assert_unused(__VA_ARGS__); \
            }                                             \
            GE_UNREACHABLE_HINT_();                       \
        } while (false)

#    define GE_ENSURE(cond, ...) (static_cast<bool>(cond))

#endif
