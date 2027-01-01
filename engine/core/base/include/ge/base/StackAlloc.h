#pragma once

// Stack allocator (F2.5): bump allocation with markers. Everything allocated after a
// marker goes at once when the arena pops back to it.
//
//   ge::StackArena scratch(ge::MemoryTag::jobs);    // owns its memory
//   {
//       const ge::StackScope scope(scratch);        // push
//       ge::Array<Hit, ge::StackAlloc> hits{ge::StackAlloc(scratch)};
//       ...                                          // allocations, growth
//   }                                                // pop: all of it gone
//
// StackArena owns its memory (F2.7): one range of address space, 1 GB by default,
// reserved on first use and committed as blocks need it, counted against the arena's tag
// (F2.2). The memory stays when a scope is popped, so a steady workload makes system
// calls only at the start; reset() keeps at most kKeepBytes of it. The range comes from
// the page allocator that os::initialize() installs: an arena can be built earlier, but
// not used, and must be gone before os::shutdown(). Needing more than the range is fatal.
//
// Large pages are an opt-in per arena (D20), for one that is large and read in a random
// order: fewer TLB misses. The arena then takes its whole range as memory on first use,
// so give it the size it needs, not the default. Where the process has no large pages
// (os::large_page_kind()) it gets ordinary ones; large_pages() tells.
//
//   ge::StackArena level(ge::MemoryTag::core, 256 * 1024 * 1024, ge::ArenaPages::large);
//
// Scratch memory (F6.9). Every job has an arena of its own, and so has every engine thread
// for the code outside jobs; ScratchAlloc is the policy that uses it:
//
//   ge::Array<Hit, ge::ScratchAlloc> hits;          // in a job: gone when the job ends
//
//   const ge::StackScope scope(ge::scratch_arena()); // gone at the end of the scope
//   void* block = ge::scratch_arena().allocate(size, align);
//
// It moves with the job, so a block stays valid across jobs::wait(). Nobody else may keep
// one past the end of the job, or grow or free a container of it: hand results to other jobs
// in memory of the code that waits for them, or in frame memory (FrameAlloc). Code outside
// jobs has no end that would free anything, so there, open a StackScope first.
//
// Above kKeepBytes per job, use the heap or frame memory: the arena gives the rest back when
// the job ends, and the next such job pays for it again, with ten times the heap's cost.
//
// Rules.
// - Scopes end in reverse order: pop(marker) takes the innermost open marker of
//   this arena (checked in Debug and Development).
// - deallocate frees only the newest block (a container growing or freeing the
//   last thing it allocated); any other block is freed when its scope is popped.
// - try_grow_in_place grows only the newest block (D7's address rule), and only one
//   allocated inside the innermost scope: push() makes earlier blocks ungrowable
//   until that scope is popped, so a pop never cuts into a block that grew.
// - One arena is used by one thread at a time; nothing is locked. A job's scratch arena
//   moves with its fiber, which is fine.
// - Popping invalidates every block allocated after the marker. In ASan builds that
//   memory is poisoned, so a use after the pop is reported; Debug builds overwrite it
//   (MemoryDebug.h).
// - Running out of memory is fatal (D20), as everywhere in the engine.
//
// The inline path of allocate and of a pop is a few
// instructions (plan 2.1: linear allocation, inline path, at most 2 ns). ASan builds
// take the out-of-line path every time, to poison and unpoison.

#include "ge/base/Allocator.h"
#include "ge/base/Assert.h"
#include "ge/base/Compiler.h"
#include "ge/base/FiberContext.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Types.h"
#include "ge/base/api.h"
#include "ge/base/detail/PageRegion.h"

namespace ge {

class StackArena;

enum class ArenaPages : u8 {
    normal,
    large,  // if the process can use them
};

// A position in a StackArena, from push(). Only pop() reads it.
struct StackMarker {
    char* cursor;
    char* last;
    u32 depth;
#if GE_ENABLE_ASSERTS
    const StackArena* arena;
#endif
};

class StackArena : NonMovable {
public:
    static constexpr usize kDefaultReserveBytes = usize{1} << 30;
    static constexpr usize kKeepBytes = usize{1} << 20;

    // Takes nothing until the first allocation. reserve_bytes is address space, and the
    // most the arena can hold; it is rounded up to 64 KB or more.
    constexpr explicit StackArena(MemoryTag tag, usize reserve_bytes = kDefaultReserveBytes,
                                  ArenaPages pages = ArenaPages::normal) noexcept
        : m_reserve_bytes(reserve_bytes), m_tag(tag), m_pages(pages)
    {
    }
    // Releases the memory. No scope may be open.
    GE_BASE_API ~StackArena();

    [[nodiscard]] GE_FORCEINLINE void* allocate(usize size, usize align) noexcept
    {
#if !GE_ASAN
        char* block = align_up(m_cursor, align);
        if (block <= m_limit && size <= static_cast<usize>(m_limit - block)) [[likely]] {
            m_cursor = block + size;
            m_last = block;
            return block;
        }
#endif
        return allocate_slow(size, align);
    }

    GE_FORCEINLINE void deallocate(void* ptr, usize size) noexcept
    {
#if GE_ASAN || GE_MEMORY_FILL
        deallocate_slow(ptr, size);
#else
        if (ptr == m_last && static_cast<char*>(ptr) + size == m_cursor) {
            m_cursor = m_last;
            m_last = nullptr;
        }
#endif
    }

    [[nodiscard]] GE_FORCEINLINE bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept
    {
#if GE_ASAN
        return try_grow_slow(ptr, old_size, new_size);
#else
        char* block = static_cast<char*>(ptr);
        if (ptr != m_last || block + old_size != m_cursor) {
            return false;
        }
        if (new_size > static_cast<usize>(m_limit - block)) [[unlikely]] {
            return try_grow_slow(ptr, old_size, new_size);  // needs more memory committed
        }
        m_cursor = block + new_size;
        return true;
#endif
    }

    // Opens a scope: returns where the arena is now.
    [[nodiscard]] GE_FORCEINLINE StackMarker push() noexcept
    {
        StackMarker marker{};
        marker.cursor = m_cursor;
        marker.last = m_last;
        marker.depth = ++m_depth;
#if GE_ENABLE_ASSERTS
        marker.arena = this;
#endif
        m_last = nullptr;  // blocks from before the scope may not grow inside it
        return marker;
    }

    // Closes the innermost scope: frees everything allocated since its push().
    GE_FORCEINLINE void pop(const StackMarker& marker) noexcept
    {
#if !GE_ASAN && !GE_MEMORY_FILL
        // No cursor: the marker is from before the arena had memory.
        bool inline_pop = marker.cursor != nullptr && marker.depth == m_depth;
#    if GE_ENABLE_ASSERTS
        inline_pop = inline_pop && marker.arena == this;
#    endif
        if (inline_pop) [[likely]] {
            m_cursor = marker.cursor;
            m_last = marker.last;
            --m_depth;
            return;
        }
#endif
        pop_slow(marker);
    }

    // Frees everything and gives memory beyond kKeepBytes back to the OS (not large
    // pages). No scope may be open.
    GE_FORCEINLINE void reset() noexcept
    {
#if !GE_ASAN && !GE_MEMORY_FILL
        if (m_region.committed <= kKeepBytes) [[likely]] {
            GE_ASSERT(m_depth == 0, "StackArena::reset with {} scope(s) still open", m_depth);
            m_cursor = m_region.base;
            m_last = nullptr;
            m_depth = 0;
            return;
        }
#endif
        reset_slow();
    }

    // Frees everything and gives all of the memory back; the arena may be used again. No
    // scope may be open.
    GE_BASE_API void release() noexcept;

    // Bytes in use: from the arena's start to the end of the newest block.
    [[nodiscard]] usize used_bytes() const noexcept { return static_cast<usize>(m_cursor - m_region.base); }
    [[nodiscard]] MemoryTag tag() const noexcept { return m_tag; }
    // Open scopes.
    [[nodiscard]] u32 depth() const noexcept { return m_depth; }
    // Whether the memory is in large pages; false before the first allocation.
    [[nodiscard]] bool large_pages() const noexcept { return m_region.large_pages; }

private:
    [[nodiscard]] GE_BASE_API void* allocate_slow(usize size, usize align) noexcept;
    GE_BASE_API void deallocate_slow(void* ptr, usize size) noexcept;
    [[nodiscard]] GE_BASE_API bool try_grow_slow(void* ptr, usize old_size, usize new_size) noexcept;
    GE_BASE_API void pop_slow(const StackMarker& marker) noexcept;
    GE_BASE_API void reset_slow() noexcept;
    void rewind(char* cursor) noexcept;

    // The hot state first.
    char* m_cursor = nullptr;  // the next free byte; null before the first allocation
    char* m_limit = nullptr;   // the end of the committed memory
    char* m_last = nullptr;    // the newest block, the only one that can grow or be freed
    u32 m_depth = 0;
    detail::PageRegion m_region;
    usize m_reserve_bytes;
    MemoryTag m_tag;
    ArenaPages m_pages;
};

// Pushes on construction, pops on destruction.
class StackScope : NonMovable {
public:
    explicit StackScope(StackArena& arena) noexcept : m_arena(arena), m_marker(arena.push()) {}
    ~StackScope() { m_arena.pop(m_marker); }

private:
    StackArena& m_arena;
    StackMarker m_marker;
};

// The policy for containers: a pointer to the arena, so it is not stateless and has no
// default. The arena must outlive the container's blocks, and the container must be
// gone (or empty) before the scope it allocated in is popped.
class StackAlloc {
public:
    explicit StackAlloc(StackArena& arena) noexcept : m_arena(&arena) {}

    [[nodiscard]] GE_FORCEINLINE void* allocate(usize size, usize align) noexcept
    {
        return m_arena->allocate(size, align);
    }
    GE_FORCEINLINE void deallocate(void* ptr, usize size) noexcept { m_arena->deallocate(ptr, size); }
    [[nodiscard]] GE_FORCEINLINE bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept
    {
        return m_arena->try_grow_in_place(ptr, old_size, new_size);
    }
    [[nodiscard]] static constexpr bool can_transfer(const void*) noexcept { return true; }
    [[nodiscard]] StackArena& arena() const noexcept { return *m_arena; }

private:
    StackArena* m_arena;
};

// --- Scratch memory -----------------------------------------------------------------------

// The arena of the running job or, outside jobs, of this engine thread. Ask once per
// function rather than per block: it reads the context. Asserts on a thread that the engine
// did not create, which has none.
[[nodiscard]] GE_FORCEINLINE StackArena& scratch_arena() noexcept
{
    const FiberContext* const context = current_fiber_context();
    GE_ASSERT(context != nullptr && context->scratch_allocator != nullptr,
              "scratch memory on a thread without any: it is for engine threads and the jobs they run");
    return *context->scratch_allocator;
}

// StackAlloc on the arena of the job that makes the container. Only that job uses it
// (asserted in Debug and Development).
class ScratchAlloc {
public:
    ScratchAlloc() noexcept : m_arena(&scratch_arena()) {}

    [[nodiscard]] GE_FORCEINLINE void* allocate(usize size, usize align) noexcept
    {
        check_owner();
        return m_arena->allocate(size, align);
    }
    GE_FORCEINLINE void deallocate(void* ptr, usize size) noexcept
    {
        check_owner();
        m_arena->deallocate(ptr, size);
    }
    [[nodiscard]] GE_FORCEINLINE bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept
    {
        check_owner();
        return m_arena->try_grow_in_place(ptr, old_size, new_size);
    }
    [[nodiscard]] static constexpr bool can_transfer(const void*) noexcept { return true; }
    [[nodiscard]] StackArena& arena() const noexcept { return *m_arena; }

private:
    GE_FORCEINLINE void check_owner() const noexcept
    {
        GE_ASSERT(
            m_arena == &scratch_arena(),
            "a container with ScratchAlloc was grown or freed by another job or thread than the one that made it");
    }

    StackArena* m_arena;
};

static_assert(Allocator<StackAlloc>);
static_assert(Allocator<ScratchAlloc>);

}  // namespace ge
