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
// StackArena owns the memory: 64 KB heap chunks (by default) counted against its tag
// (F2.2), taken on first use and kept when popped, so a steady workload reaches the
// heap only at the start. A request bigger than a chunk gets a chunk of its own,
// freed when a pop goes below it. F2.7 may move the chunks onto a page arena; the API
// stays.
//
// Rules.
// - Scopes end in reverse order: pop(marker) takes the innermost open marker of
//   this arena (checked in Debug and Development).
// - deallocate frees only the newest block (a container growing or freeing the
//   last thing it allocated); any other block is freed when its scope is popped.
// - try_grow_in_place grows only the newest block (D7's address rule), and only one
//   allocated inside the innermost scope: push() makes earlier blocks ungrowable
//   until that scope is popped, so a pop never cuts into a block that grew.
// - One arena is used by one thread at a time; nothing is locked. A per-fiber
//   scratch arena (F6.9) moves with its fiber, which is fine.
// - Popping invalidates every block allocated after the marker. In ASan builds that
//   memory is poisoned, so a use after the pop is reported.
// - Running out of memory is fatal (D20), as everywhere in the engine.
//
// The inline path of allocate and of a pop that stays in the same chunk is a few
// instructions (plan 2.1: linear allocation, inline path, at most 2 ns). ASan builds
// take the out-of-line path every time, to poison and unpoison.

#include "ge/base/Allocator.h"
#include "ge/base/Compiler.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Types.h"
#include "ge/base/api.h"

namespace ge {

class StackArena;

namespace detail {
struct StackChunk;  // a heap block of stack memory (src/memory/StackArena.cpp)
}  // namespace detail

// A position in a StackArena, from push(). Only pop() reads it.
struct StackMarker {
    detail::StackChunk* chunk;
    char* cursor;
    char* last;
    u32 depth;
#if GE_ENABLE_ASSERTS
    const StackArena* arena;
#endif
};

class StackArena : NonMovable {
public:
    static constexpr usize kDefaultChunkBytes = 64 * usize{1024};

    // Takes no memory until the first allocation. chunk_bytes includes a 16-byte
    // header and is rounded up to 16.
    constexpr explicit StackArena(MemoryTag tag, usize chunk_bytes = kDefaultChunkBytes) noexcept
        : m_chunk_bytes(chunk_bytes < 256 ? 256 : (chunk_bytes + 15) & ~usize{15}), m_tag(tag)
    {
    }
    // Frees every chunk. No scope may be open.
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
#if GE_ASAN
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
        if (ptr != m_last || block + old_size != m_cursor || new_size > static_cast<usize>(m_limit - block)) {
            return false;
        }
        m_cursor = block + new_size;
        return true;
#endif
    }

    // Opens a scope: returns where the arena is now.
    [[nodiscard]] GE_FORCEINLINE StackMarker push() noexcept
    {
        StackMarker marker{};
        marker.chunk = m_chunk;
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
#if !GE_ASAN
        bool inline_pop = marker.chunk == m_chunk && marker.depth == m_depth;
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

    // Frees everything; no scope may be open.
    GE_BASE_API void reset() noexcept;

    [[nodiscard]] MemoryTag tag() const noexcept { return m_tag; }
    // Open scopes.
    [[nodiscard]] u32 depth() const noexcept { return m_depth; }

private:
    [[nodiscard]] GE_BASE_API void* allocate_slow(usize size, usize align) noexcept;
    GE_BASE_API void deallocate_slow(void* ptr, usize size) noexcept;
    [[nodiscard]] GE_BASE_API bool try_grow_slow(void* ptr, usize old_size, usize new_size) noexcept;
    GE_BASE_API void pop_slow(const StackMarker& marker) noexcept;
    void rewind(detail::StackChunk* chunk, char* cursor) noexcept;

    // The hot state first: the chunk being bumped in.
    char* m_cursor = nullptr;               // the next free byte
    char* m_limit = nullptr;                // the end of the current chunk
    char* m_last = nullptr;                 // the newest block, the only one that can grow or be freed
    detail::StackChunk* m_chunk = nullptr;  // the current chunk; null before the first allocation
    detail::StackChunk* m_first = nullptr;  // every chunk, oldest first; those after m_chunk are empty
    u32 m_depth = 0;
    usize m_chunk_bytes;
    MemoryTag m_tag;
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

static_assert(Allocator<StackAlloc>);

}  // namespace ge
