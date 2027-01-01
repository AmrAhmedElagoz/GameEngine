#pragma once

// Memory tag counters (F2.2), internal: the counting on the allocation path. See
// ge/base/MemoryTag.h for the model; src/memory/MemoryTag.cpp owns the slots.

#include <atomic>

#include "ge/base/Compiler.h"
#include "ge/base/FiberContext.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Types.h"

namespace ge::detail {

struct TagCounter {
    std::atomic<i64> bytes{0};
    std::atomic<i64> blocks{0};
};

// One slot. One writer, its thread, whichever context that runs (MemoryTag.h), so it
// counts with a relaxed load and store, never a locked instruction; readers load.
// GE_FALSE_SHARING_SIZE apart (a 128-byte line pair, or more), so two threads never
// write the same line or the two halves of one prefetched pair.
struct alignas(GE_FALSE_SHARING_SIZE) MemoryCounters {
    TagCounter tags[kMemoryTagCount];
};
static_assert(sizeof(MemoryCounters) % GE_FALSE_SHARING_SIZE == 0);

// The index of context's slot, 0 without one. on_thread_start() uses it as the thread's
// number: the lowest free slot is taken first, so threads get small, different ones.
[[nodiscard]] u32 memory_counters_index(const FiberContext& context) noexcept;

// Counts without a slot: atomic adds into the shared bucket.
GE_NOINLINE void count_memory_shared(MemoryTag tag, i64 bytes, i64 blocks) noexcept;

// The allocation path: bytes and blocks are added (negative on a free). One read of
// the context pointer (the F1.6 accessor, safe across fiber switches), one of its
// slot, then a load and a store per counter.
GE_FORCEINLINE void count_memory(MemoryTag tag, i64 bytes, i64 blocks) noexcept
{
    const FiberContext* context = current_fiber_context();
    MemoryCounters* counters = context != nullptr ? context->memory_counters : nullptr;
    if (GE_LIKELY(counters != nullptr)) {
        TagCounter& counter = counters->tags[static_cast<usize>(tag)];
        counter.bytes.store(counter.bytes.load(std::memory_order_relaxed) + bytes, std::memory_order_relaxed);
        counter.blocks.store(counter.blocks.load(std::memory_order_relaxed) + blocks, std::memory_order_relaxed);
    } else {
        count_memory_shared(tag, bytes, blocks);
    }
}

}  // namespace ge::detail
