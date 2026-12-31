#pragma once

// A thread's frame arena (F2.4), private to base. FrameAlloc and its rules are in
// ge/base/Allocator.h; the hot part FiberContext points at is in
// ge/base/detail/FrameArena.h.

#include "ge/base/Allocator.h"
#include "ge/base/detail/FrameArena.h"
#include "ge/base/detail/PageRegion.h"

namespace ge::detail {

// The memory of one of the frames in flight.
struct FrameBuffer {
    PageRegion region;
    usize peak = 0;  // the most bytes a frame used since the last look (FrameArena.cpp)
    u32 frames = 0;  // frames since then
#if GE_MEMORY_FILL
    usize used = 0;  // by the frame it was last used for: overwritten when it is used again
#endif
};

// Constant-initialized and trivially destructible, so it can be a constinit
// thread_local (ThreadHooks.cpp) with no thread-local wrapper call.
struct FrameArena : FrameArenaHot {
    FrameBuffer buffers[kFramesInFlight] = {};
    bool started = false;  // a buffer is active: FrameArenaHot::frame is valid
};

// Releases the arena's memory and empties it; it may be used again. The thread's exit
// hook calls it, and uninstall_page_allocator() for the main thread: nothing may use the
// arena's blocks afterwards.
void release_frame_arena(FrameArena& arena) noexcept;

}  // namespace ge::detail
