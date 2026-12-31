#pragma once

// Memory debugging (F2.8), private to base: what the heap (Heap.cpp, GlobalHeap.cpp)
// calls for each block. See ge/base/MemoryDebug.h. Everything is off until asked for;
// then g_heap_watch is not 0, and until then a block costs one load and one branch.

#include "ge/base/Compiler.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Types.h"

#if GE_MEMORY_DETAIL

#    include <atomic>

#    include "ge/base/MemoryDebug.h"

namespace ge::memory_debug {

// A bit stays set while a recorded or guarded block may still be freed.
inline constexpr u32 kWatchCallStacks = 1u << 0;
inline constexpr u32 kWatchGuardPages = 1u << 1;
extern std::atomic<u32> g_heap_watch;

[[nodiscard]] GE_FORCEINLINE bool heap_watched(u32 bits) noexcept
{
    return (g_heap_watch.load(std::memory_order_relaxed) & bits) != 0;
}

// --- Call stacks (LeakReport.cpp) ---------------------------------------------------------

// After the block exists; before it is released; after it grew in place.
GE_NOINLINE void record_block(void* ptr, usize size, MemoryTag tag) noexcept;
GE_NOINLINE void forget_block(void* ptr) noexcept;
GE_NOINLINE void resize_block(void* ptr, usize size) noexcept;

// --- Guard pages (GuardPages.cpp) ------------------------------------------------------------

// Null if tag has no guard pages, or this block cannot have them: use the ordinary heap.
[[nodiscard]] GE_NOINLINE void* guard_allocate(usize size, usize align, MemoryTag tag) noexcept;
[[nodiscard]] GE_NOINLINE bool guard_owns(const void* ptr) noexcept;
// Checks the bytes around the block, then makes its pages inaccessible.
GE_NOINLINE void guard_free(void* ptr) noexcept;
[[nodiscard]] GE_NOINLINE usize guard_size(const void* ptr) noexcept;

}  // namespace ge::memory_debug

#endif  // GE_MEMORY_DETAIL
