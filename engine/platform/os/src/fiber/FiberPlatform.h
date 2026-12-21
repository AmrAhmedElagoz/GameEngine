#pragma once

// What fibers need from the OS (F5.8). Implemented in src/linux/FiberPlatform.cpp
// and src/windows/FiberPlatform.cpp.

#include "ge/base/Result.h"
#include "ge/base/Types.h"

namespace ge::os::detail {

inline constexpr usize kPageSize = 4096;  // x86-64, both OSes

// Windows: stack the kernel keeps for exception handlers when a fiber's stack
// overflows (what SetThreadStackGuarantee sets for a thread). The default, 0, keeps
// a page or two. The exception frame alone is 2 to 4 KB, depending on the CPU's vector
// registers, and if it does not fit the process dies without running any handler.
inline constexpr u32 kFiberStackGuarantee = 32 * 1024;

struct FiberStack {
    u8* low = nullptr;  // usable part, page-aligned
    usize size = 0;
    u8* region = nullptr;  // start of the whole reservation, guard included
};

// Reserves a stack with at least size usable bytes (rounded up to whole pages) and
// a guard directly below it. Fails with out_of_memory and the OS's code.
Result<FiberStack> allocate_fiber_stack(usize size) noexcept;

// Frees a stack from its usable part, as allocate_fiber_stack returned it.
void free_fiber_stack(const u8* low, usize size) noexcept;

// Identifies the calling thread, for GE_ASSERT only. Never a value the compiler
// may remember across a fiber switch (pthread_self is one, see Fiber.h).
u32 current_thread_token() noexcept;

}  // namespace ge::os::detail
