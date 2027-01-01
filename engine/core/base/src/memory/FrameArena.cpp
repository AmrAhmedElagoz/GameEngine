// Frame arenas (F2.4): FrameAlloc's slow paths (see ge/base/Allocator.h), and the end of a
// thread's arenas.

#include "memory/FrameArena.h"

#include <atomic>

#include "ge/base/Assert.h"
#include "ge/base/FiberContext.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/StackAlloc.h"
#include "memory/MemoryFill.h"
#include "memory/PageRegion.h"

namespace ge::detail {

// A plain u64 (see detail/FrameArena.h); std::atomic_ref needs it 8-byte aligned.
alignas(std::atomic_ref<u64>::required_alignment) constinit u64 g_frame_index = 0;

namespace {

constexpr MemoryTag kFrameTag = MemoryTag::core;

// A buffer keeps its memory, so a steady frame makes no system call. Every
// kFrameTrimInterval frames it gives back what none of them needed, if that is more than
// half: one huge frame (loading a level) must not hold its memory for good.
constexpr u32 kFrameTrimInterval = 256;

FrameBuffer& frame_active_buffer(FrameArena& arena) noexcept
{
    return arena.buffers[arena.frame % kFramesInFlight];
}

// Empties the buffer of this frame and makes it active.
void frame_begin_buffer(FrameArena& arena, u64 frame) noexcept
{
    if (arena.started && arena.cursor != nullptr) {
        FrameBuffer& last = frame_active_buffer(arena);
        const auto used = static_cast<usize>(arena.cursor - last.region.base);
        last.peak = last.peak > used ? last.peak : used;
#if GE_MEMORY_FILL
        last.used = used;
#endif
    }
    arena.frame = frame;
    arena.started = true;
    arena.last = nullptr;
    FrameBuffer& buffer = frame_active_buffer(arena);
    PageRegion& region = buffer.region;
#if GE_MEMORY_FILL
    fill_freed(region.base, buffer.used);  // before the trim: used is never past peak
    buffer.used = 0;
#endif
    if (++buffer.frames == kFrameTrimInterval) {
        if (region.committed / 2 > buffer.peak) {
            page_region_trim(region, buffer.peak, kFrameTag);
        }
        buffer.frames = 0;
        buffer.peak = 0;
    }
    page_region_poison(region.base, region.committed);
    arena.cursor = region.base;  // null until the buffer's first block
    arena.limit = region.base + region.committed;
}

// Commits what a block at align needs. False if the buffer cannot hold it.
bool frame_make_room(FrameArena& arena, usize size, usize align) noexcept
{
    PageRegion& region = frame_active_buffer(arena).region;
    if (region.base == nullptr) {
        if (!page_region_open(region, kPageRegionReserve, false, kFrameTag)) {
            return false;
        }
        arena.cursor = region.base;
    }
    const bool fits = page_region_commit(region, page_region_end(region, arena.cursor, size, align), kFrameTag);
    arena.limit = region.base + region.committed;
    return fits;
}

FrameArena& frame_calling_arena() noexcept
{
    FiberContext* context = current_fiber_context();
    if (context == nullptr || context->frame_arena == nullptr) [[unlikely]] {
        fatal_error("Fatal: FrameAlloc on a thread without a frame arena: frame memory is for engine threads and the "
                    "fibers they run (on_thread_start gives a thread its arena)");
    }
    return static_cast<FrameArena&>(*context->frame_arena);
}

}  // namespace

void* frame_allocate_slow(usize size, usize align) noexcept
{
    GE_ASSERT(size > 0 && has_single_bit(align), "FrameAlloc::allocate({}, {})", size, align);
    FrameArena& arena = frame_calling_arena();
    const u64 frame = relaxed_load(g_frame_index);
    if (!arena.started || arena.frame != frame) {
        frame_begin_buffer(arena, frame);
    }
    if (!frame_make_room(arena, size, align)) [[unlikely]] {
        allocation_failed("FrameAlloc (1 GB per thread and frame)", size, align);
    }
    char* block = align_up(arena.cursor, align);
    arena.cursor = block + size;
    arena.last = block;
    page_region_unpoison(block, size);
    return block;
}

bool frame_try_grow_slow(void* ptr, usize old_size, usize new_size) noexcept
{
    FiberContext* context = current_fiber_context();
    if (context == nullptr || context->frame_arena == nullptr) {
        return false;
    }
    auto& arena = static_cast<FrameArena&>(*context->frame_arena);
    // started: an arena that was never used has last == nullptr, and so may ptr be.
    if (!arena.started || ptr != arena.last || arena.frame != relaxed_load(g_frame_index)) {
        return false;
    }
    char* block = static_cast<char*>(ptr);
    if (new_size > static_cast<usize>(arena.limit - block)) {
        PageRegion& region = frame_active_buffer(arena).region;
        if (!page_region_commit(region, page_region_end(region, block, new_size, 1), kFrameTag)) {
            return false;
        }
        arena.limit = region.base + region.committed;
    }
    if (new_size > old_size) {
        page_region_unpoison(block + old_size, new_size - old_size);
    } else {
        page_region_poison(block + new_size, old_size - new_size);
    }
    arena.cursor = block + new_size;
    return true;
}

void release_thread_arenas(FiberContext& context) noexcept
{
    if (context.frame_arena != nullptr) {
        auto& arena = static_cast<FrameArena&>(*context.frame_arena);
        for (FrameBuffer& buffer : arena.buffers) {
            page_region_close(buffer.region, kFrameTag);
        }
        const u32 thread_slot = arena.thread_slot;  // the thread's, not the memory's
        arena = FrameArena{};
        arena.thread_slot = thread_slot;
    }
    if (StackArena* const scratch = context.scratch_allocator; scratch != nullptr) {
        // Else it grows for as long as the thread runs: unlike a job's, nothing empties it.
        GE_ASSERT(scratch->used_bytes() == 0,
                  "a thread ends with {} bytes of scratch memory in use: code outside jobs must open a StackScope on "
                  "scratch_arena() before it allocates",
                  scratch->used_bytes());
        scratch->release();
    }
}

}  // namespace ge::detail

namespace ge {

u64 advance_frame() noexcept
{
    return std::atomic_ref<u64>(detail::g_frame_index).fetch_add(1, std::memory_order_relaxed) + 1;
}

}  // namespace ge
