// Frame arenas (F2.4): FrameAlloc's slow paths. See ge/base/Allocator.h.

#include "memory/FrameArena.h"

#include <atomic>
#include <cstddef>
#include <new>

#include "ge/base/Assert.h"
#include "ge/base/FiberContext.h"
#include "ge/base/MemoryTag.h"

#if GE_ASAN
#    include <sanitizer/asan_interface.h>
#endif

namespace ge::detail {

// A plain u64 (see detail/FrameArena.h); std::atomic_ref needs it 8-byte aligned.
alignas(std::atomic_ref<u64>::required_alignment) constinit u64 g_frame_index = 0;

// A chunk's header; its data follows. 16 bytes, so the data keeps the heap block's
// 16-byte alignment.
struct FrameChunk {
    FrameChunk* next = nullptr;
    usize size = 0;  // bytes of data
};
static_assert(sizeof(FrameChunk) == 16, "a chunk's data must start 16-byte aligned");

namespace {

constexpr usize kFrameChunkBytes = 64 * usize{1024};  // a standard chunk, header included
constexpr usize kFrameChunkData = kFrameChunkBytes - sizeof(FrameChunk);
constexpr usize kFrameChunkAlign = alignof(std::max_align_t);

char* frame_chunk_data(FrameChunk* chunk) noexcept
{
    return reinterpret_cast<char*>(chunk + 1);
}

// ASan builds: memory no block uses is poisoned, so a use after its frame is reported.
void frame_poison([[maybe_unused]] void* ptr, [[maybe_unused]] usize size) noexcept
{
#if GE_ASAN
    ASAN_POISON_MEMORY_REGION(ptr, size);
#endif
}

void frame_unpoison([[maybe_unused]] void* ptr, [[maybe_unused]] usize size) noexcept
{
#if GE_ASAN
    ASAN_UNPOISON_MEMORY_REGION(ptr, size);
#endif
}

FrameChunk* frame_new_chunk(usize data_size) noexcept
{
    void* block = heap_allocate(sizeof(FrameChunk) + data_size, kFrameChunkAlign, MemoryTag::core);
    auto* chunk = new (block) FrameChunk{nullptr, data_size};
    frame_poison(frame_chunk_data(chunk), data_size);
    return chunk;
}

void frame_free_chunk(FrameChunk* chunk) noexcept
{
    frame_unpoison(frame_chunk_data(chunk), chunk->size);
    heap_deallocate(chunk, sizeof(FrameChunk) + chunk->size, MemoryTag::core);
}

void frame_use_chunk(FrameArena& arena, FrameChunk* chunk) noexcept
{
    arena.current = chunk;
    arena.cursor = frame_chunk_data(chunk);
    arena.limit = arena.cursor + chunk->size;
}

// Empties the buffer of this frame and makes it active. Standard chunks stay, for
// the frames to come; a chunk made for one big request goes.
void frame_begin_buffer(FrameArena& arena, u64 frame) noexcept
{
    FrameChunk** link = &arena.buffers[frame % kFramesInFlight];
    while (*link != nullptr) {
        FrameChunk* chunk = *link;
        if (chunk->size > kFrameChunkData) {
            *link = chunk->next;
            frame_free_chunk(chunk);
        } else {
            frame_poison(frame_chunk_data(chunk), chunk->size);
            link = &chunk->next;
        }
    }
    FrameChunk* first = arena.buffers[frame % kFramesInFlight];
    if (first != nullptr) {
        frame_use_chunk(arena, first);
    } else {
        arena.current = nullptr;
        arena.cursor = nullptr;
        arena.limit = nullptr;
    }
    arena.last = nullptr;
    arena.frame = frame;
    arena.started = true;
}

// The bump in the current chunk, or null if the block does not fit.
char* frame_bump(FrameArena& arena, usize size, usize align) noexcept
{
    char* block = align_up(arena.cursor, align);
    if (block > arena.limit || size > static_cast<usize>(arena.limit - block)) {
        return nullptr;
    }
    arena.cursor = block + size;
    arena.last = block;
    frame_unpoison(block, size);
    return block;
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
    if (char* block = frame_bump(arena, size, align)) {
        return block;
    }

    // The buffer's next kept chunks, then a new one at the end of its list.
    while (arena.current != nullptr && arena.current->next != nullptr) {
        frame_use_chunk(arena, arena.current->next);
        if (char* block = frame_bump(arena, size, align)) {
            return block;
        }
    }
    if (size > kFrameChunkData * 1024 * 1024) [[unlikely]] {  // past any real frame; keeps the sum below from wrapping
        allocation_failed("FrameAlloc", size, align);
    }
    const usize needed = align_up(size + align, kFrameChunkAlign);
    FrameChunk* chunk = frame_new_chunk(needed > kFrameChunkData ? needed : kFrameChunkData);
    if (arena.current != nullptr) {
        arena.current->next = chunk;
    } else {
        arena.buffers[frame % kFramesInFlight] = chunk;
    }
    frame_use_chunk(arena, chunk);
    char* block = frame_bump(arena, size, align);
    GE_ASSERT(block != nullptr, "FrameAlloc: a new chunk of {} bytes did not fit {} bytes", chunk->size, size);
    return block;
}

bool frame_try_grow_slow(void* ptr, usize old_size, usize new_size) noexcept
{
    FiberContext* context = current_fiber_context();
    FrameArenaHot* arena = context != nullptr ? context->frame_arena : nullptr;
    if (arena == nullptr || ptr != arena->last || arena->frame != relaxed_load(g_frame_index)) {
        return false;
    }
    char* block = static_cast<char*>(ptr);
    if (new_size > static_cast<usize>(arena->limit - block)) {
        return false;
    }
    if (new_size > old_size) {
        frame_unpoison(block + old_size, new_size - old_size);
    } else {
        frame_poison(block + new_size, old_size - new_size);
    }
    arena->cursor = block + new_size;
    return true;
}

void release_frame_arena(FrameArena& arena) noexcept
{
    for (FrameChunk*& first : arena.buffers) {
        while (first != nullptr) {
            FrameChunk* next = first->next;
            frame_free_chunk(first);
            first = next;
        }
    }
    arena = FrameArena{};
}

}  // namespace ge::detail

namespace ge {

u64 advance_frame() noexcept
{
    return std::atomic_ref<u64>(detail::g_frame_index).fetch_add(1, std::memory_order_relaxed) + 1;
}

}  // namespace ge
