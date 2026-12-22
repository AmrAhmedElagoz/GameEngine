#pragma once

// Per-fiber context accessors, System V x86-64, Clang and GCC, static build
// (F1.6, R15). Included by ge/base/FiberContext.h only.
//
// Initial-exec TLS: the variable's offset from the thread pointer comes from
// the GOT (@gottpoff, relaxed to a constant when linked into an executable) and
// the access goes through %fs, so the thread pointer is read by the access
// itself. asm volatile keeps the compiler from merging it with an earlier
// access or deleting it. Valid only in binaries loaded at startup.

#include "ge/base/Compiler.h"

namespace ge {
struct FiberContext;
}

namespace ge::detail {

[[nodiscard]] GE_FORCEINLINE FiberContext* fiber_context_load() noexcept
{
    FiberContext* context;
    asm volatile("movq ge_current_fiber_context@gottpoff(%%rip), %0\n\t"
                 "movq %%fs:(%0), %0"
                 : "=r"(context));
    return context;
}

GE_FORCEINLINE void fiber_context_store(FiberContext* context) noexcept
{
    void* offset;
    asm volatile("movq ge_current_fiber_context@gottpoff(%%rip), %0\n\t"
                 "movq %1, %%fs:(%0)"
                 : "=&r"(offset)
                 : "r"(context));
}

}  // namespace ge::detail
