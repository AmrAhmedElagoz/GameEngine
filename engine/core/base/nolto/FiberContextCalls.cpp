// Out-of-line per-fiber context accessors (F1.6, R15): a NO_LTO_SOURCES file of
// ge_base (engine/core/base/CMakeLists.txt), exported.
//
// Compiled without LTO and never inlined, so callers see only a call: they
// cannot keep a thread-local address from before a fiber switch, and must call
// again after it. Inside one call there is no switch, so a plain thread-local
// access is correct here; this needs no assembly, so the MSVC build (no x64
// inline assembly) uses the same file.

#include "ge/base/FiberContext.h"

extern "C" {

GE_NOINLINE ge::FiberContext* ge_fiber_context_get() noexcept
{
    return ge_current_fiber_context;
}

GE_NOINLINE void ge_fiber_context_set(ge::FiberContext* context) noexcept
{
    ge_current_fiber_context = context;
}

}  // extern "C"
