#pragma once

// What FrameAlloc's inline path reads (F2.4). See ge/base/Allocator.h. The rest of a
// thread's frame arena (its chunks and buffers) is private to base
// (src/memory/FrameArena.h).

#include <atomic>

#include "ge/base/Types.h"
#include "ge/base/api.h"

namespace ge::detail {

// The bump state of the chunk a frame arena allocates from now.
struct FrameArenaHot {
    char* cursor = nullptr;  // the next free byte
    char* limit = nullptr;   // the end of the chunk
    char* last = nullptr;    // the start of the last block, the only one that can grow (D7)
    u64 frame = 0;           // the frame the active buffer belongs to
};

// The current frame (advance_frame()). Read relaxed: work for a new frame reaches
// other threads through the job system, whose hand-off orders it after the increment.
extern GE_BASE_API std::atomic<u64> g_frame_index;

}  // namespace ge::detail
