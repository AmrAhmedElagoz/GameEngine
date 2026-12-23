#pragma once

// Which sanitizer this build runs under, and how much larger stacks must be for it
// (D11). Fibers and threads both use it, so stacks grow the same way everywhere.

#include "ge/base/Types.h"

#if defined(__has_feature)
#    if __has_feature(address_sanitizer)
#        define GE_OS_ASAN 1
#    endif
#    if __has_feature(thread_sanitizer)
#        define GE_OS_TSAN 1
#    endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(GE_OS_ASAN)  // GCC
#    define GE_OS_ASAN 1
#endif
#if defined(__SANITIZE_THREAD__) && !defined(GE_OS_TSAN)
#    define GE_OS_TSAN 1
#endif
#if !defined(GE_OS_ASAN)
#    define GE_OS_ASAN 0
#endif
#if !defined(GE_OS_TSAN)
#    define GE_OS_TSAN 0
#endif

namespace ge::os::detail {

// D11: stacks are 4x larger under ASan, 2x under TSan. Interfaces take the size a
// normal build needs; only Fiber::create() and Thread::create() multiply.
#if GE_OS_ASAN
inline constexpr usize kSanitizerStackScale = 4;
#elif GE_OS_TSAN
inline constexpr usize kSanitizerStackScale = 2;
#else
inline constexpr usize kSanitizerStackScale = 1;
#endif

}  // namespace ge::os::detail
