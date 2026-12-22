#pragma once

// Per-fiber context accessors, Windows x64, clang-cl, static build (F1.6, R15).
// Included by ge/base/FiberContext.h only.
//
// The sequence clang-cl itself emits for a thread_local: the TLS array from
// gs:[0x58], this module's slot from _tls_index, then the variable's offset in
// the .tls section (a SECREL32 relocation). The whole access is one asm
// volatile statement, so no TLS-array pointer read before a fiber switch is
// reused after it. Prototyped in week 2: links and runs in a ThinLTO build.

#include "ge/base/Compiler.h"

namespace ge {
struct FiberContext;
}

namespace ge::detail {

[[nodiscard]] GE_FORCEINLINE FiberContext* fiber_context_load() noexcept
{
    FiberContext* context;
    unsigned int index;
    asm volatile("movl _tls_index(%%rip), %k1\n\t"
                 "movq %%gs:0x58, %0\n\t"
                 "movq (%0,%q1,8), %0\n\t"
                 "movq ge_current_fiber_context@SECREL32(%0), %0"
                 : "=&r"(context), "=&r"(index));
    return context;
}

GE_FORCEINLINE void fiber_context_store(FiberContext* context) noexcept
{
    void* block;
    unsigned int index;
    asm volatile("movl _tls_index(%%rip), %k1\n\t"
                 "movq %%gs:0x58, %0\n\t"
                 "movq (%0,%q1,8), %0\n\t"
                 "movq %2, ge_current_fiber_context@SECREL32(%0)"
                 : "=&r"(block), "=&r"(index)
                 : "r"(context));
}

}  // namespace ge::detail
