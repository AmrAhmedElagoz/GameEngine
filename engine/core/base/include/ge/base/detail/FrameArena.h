#pragma once

// What FrameAlloc's inline path reads (F2.4). See ge/base/Allocator.h. The rest of a
// thread's frame arena (its buffers) is private to base
// (src/memory/FrameArena.h). No <atomic> here: Allocator.h includes this header and
// must stay within its front-end budget (plan 2.2), so g_frame_index is a plain u64
// accessed only through relaxed_load (and std::atomic_ref in FrameArena.cpp).

#include "ge/base/Types.h"
#include "ge/base/api.h"
#include "ge/base/detail/RelaxedAtomic.h"

namespace ge::detail {

// The bump state of the buffer a frame arena allocates from now.
struct FrameArenaHot {
    char* cursor = nullptr;  // the next free byte
    char* limit = nullptr;   // the end of the buffer's committed memory
    char* last = nullptr;    // the start of the last block, the only one that can grow (D7)
    u64 frame = 0;           // the frame the active buffer belongs to
    u32 thread_slot = 0;     // the thread's number, for SharedPool (F2.6): small, and no two
                             // running engine threads share one (0 also when none was left)
};

// The current frame (advance_frame()). Atomic, but a plain u64: read it only with
// relaxed_load. Read relaxed: work for a new frame reaches other threads through the
// job system, whose hand-off orders it after the increment.
extern GE_BASE_API u64 g_frame_index;

}  // namespace ge::detail
