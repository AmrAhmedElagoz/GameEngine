#pragma once

// Per-fiber context accessors through a call (F1.6, R15): the MSVC build, which
// has no x64 inline assembly, and the shared build, where a DLL cannot export a
// thread_local and each DLL has its own TLS index. Included by
// ge/base/FiberContext.h only, after it declares the two functions.
//
// The functions are exported by ge_base and compiled without LTO, so a caller
// never sees inside them and must call again after every fiber switch. One call
// per access: acceptable in these development and compatibility builds, which
// no budget is measured on.

#include "ge/base/Compiler.h"

namespace ge::detail {

[[nodiscard]] GE_FORCEINLINE FiberContext* fiber_context_load() noexcept
{
    return ge_fiber_context_get();
}

GE_FORCEINLINE void fiber_context_store(FiberContext* context) noexcept
{
    ge_fiber_context_set(context);
}

}  // namespace ge::detail
