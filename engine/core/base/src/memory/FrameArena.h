#pragma once

// A thread's frame arena (F2.4), private to base. FrameAlloc and its rules are in
// ge/base/Allocator.h; the hot part FiberContext points at is in
// ge/base/detail/FrameArena.h.

#include "ge/base/Allocator.h"
#include "ge/base/detail/FrameArena.h"

namespace ge::detail {

struct FrameChunk;  // a heap block of frame memory, in one buffer's list (FrameArena.cpp)

// Constant-initialized and trivially destructible, so it can be a constinit
// thread_local (ThreadHooks.cpp) with no thread-local wrapper call.
struct FrameArena : FrameArenaHot {
    FrameChunk* current = nullptr;              // the chunk the hot state bumps in
    FrameChunk* buffers[kFramesInFlight] = {};  // each buffer's chunks, kept from frame to frame
    bool started = false;                       // a buffer is active: FrameArenaHot::frame is valid
};

// Frees every chunk and empties the arena. The thread's exit hook calls it: nothing may
// use the arena's blocks afterwards.
void release_frame_arena(FrameArena& arena) noexcept;

}  // namespace ge::detail
