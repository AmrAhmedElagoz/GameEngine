// Stack arenas (F2.5): StackArena's slow paths. See ge/base/StackAlloc.h.
//
// Chunks form one list, oldest first. The arena bumps in m_chunk; the chunks before it
// hold live blocks, the ones after it are empty and kept for reuse. A pop moves m_chunk
// back to the marker's chunk: standard chunks above it stay in the list (empty), a
// chunk made for one oversized request is freed.

#include "ge/base/StackAlloc.h"

#include <cstddef>
#include <new>

#include "ge/base/Assert.h"
#include "ge/base/Bits.h"

#if GE_ASAN
#    include <sanitizer/asan_interface.h>
#endif

namespace ge {

namespace detail {

// A chunk's header; its data follows. 16 bytes, so the data keeps the heap block's
// 16-byte alignment.
struct StackChunk {
    StackChunk* next = nullptr;
    usize size = 0;  // bytes of data
};
static_assert(sizeof(StackChunk) == 16, "a chunk's data must start 16-byte aligned");

}  // namespace detail

namespace {

using detail::StackChunk;

constexpr usize kStackChunkAlign = alignof(std::max_align_t);

char* stack_chunk_data(StackChunk* chunk) noexcept
{
    return reinterpret_cast<char*>(chunk + 1);
}

char* stack_chunk_end(StackChunk* chunk) noexcept
{
    return stack_chunk_data(chunk) + chunk->size;
}

// ASan builds: memory no block uses is poisoned, so a use after a pop is reported.
void stack_poison([[maybe_unused]] void* ptr, [[maybe_unused]] usize size) noexcept
{
#if GE_ASAN
    ASAN_POISON_MEMORY_REGION(ptr, size);
#endif
}

void stack_unpoison([[maybe_unused]] void* ptr, [[maybe_unused]] usize size) noexcept
{
#if GE_ASAN
    ASAN_UNPOISON_MEMORY_REGION(ptr, size);
#endif
}

StackChunk* stack_new_chunk(usize data_size, MemoryTag tag) noexcept
{
    void* block = detail::heap_allocate(sizeof(StackChunk) + data_size, kStackChunkAlign, tag);
    auto* chunk = new (block) StackChunk{nullptr, data_size};
    stack_poison(stack_chunk_data(chunk), data_size);
    return chunk;
}

void stack_free_chunk(StackChunk* chunk, MemoryTag tag) noexcept
{
    stack_unpoison(stack_chunk_data(chunk), chunk->size);
    detail::heap_deallocate(chunk, sizeof(StackChunk) + chunk->size, tag);
}

}  // namespace

StackArena::~StackArena()
{
    GE_ASSERT(m_depth == 0, "StackArena destroyed with {} scope(s) still open", m_depth);
    while (m_first != nullptr) {
        StackChunk* next = m_first->next;
        stack_free_chunk(m_first, m_tag);
        m_first = next;
    }
}

void* StackArena::allocate_slow(usize size, usize align) noexcept
{
    GE_ASSERT(size > 0 && has_single_bit(align), "StackArena::allocate({}, {})", size, align);
    const usize standard = m_chunk_bytes - sizeof(StackChunk);
    auto bump = [this](usize bytes, usize alignment) noexcept -> char* {
        if (m_cursor == nullptr) {
            return nullptr;  // no chunk yet, or reset
        }
        char* block = align_up(m_cursor, alignment);
        if (block > m_limit || bytes > static_cast<usize>(m_limit - block)) {
            return nullptr;
        }
        m_cursor = block + bytes;
        m_last = block;
        stack_unpoison(block, bytes);
        return block;
    };
    if (char* block = bump(size, align)) {
        return block;  // ASan builds come here for every allocation
    }

    // The kept chunks above the current one, then a new one at the end of the list.
    // A kept chunk too small for this block stays empty below it until the next pop.
    for (StackChunk* next = m_chunk != nullptr ? m_chunk->next : m_first; next != nullptr; next = next->next) {
        m_chunk = next;
        m_cursor = stack_chunk_data(next);
        m_limit = stack_chunk_end(next);
        if (char* block = bump(size, align)) {
            return block;
        }
    }
    if (size > standard * 1024 * 1024) [[unlikely]] {  // past any real use; keeps the sum below from wrapping
        detail::allocation_failed("StackArena", size, align);
    }
    const usize needed = align_up(size + align, kStackChunkAlign);
    StackChunk* chunk = stack_new_chunk(needed > standard ? needed : standard, m_tag);
    if (m_chunk != nullptr) {
        m_chunk->next = chunk;  // m_chunk is the last chunk here
    } else {
        m_first = chunk;
    }
    m_chunk = chunk;
    m_cursor = stack_chunk_data(chunk);
    m_limit = stack_chunk_end(chunk);
    char* block = bump(size, align);
    GE_ASSERT(block != nullptr, "StackArena: a new chunk of {} bytes did not fit {} bytes", chunk->size, size);
    return block;
}

void StackArena::deallocate_slow(void* ptr, usize size) noexcept
{
    if (ptr == m_last && static_cast<char*>(ptr) + size == m_cursor) {
        m_cursor = m_last;
        m_last = nullptr;
        stack_poison(ptr, size);
    }
}

bool StackArena::try_grow_slow(void* ptr, usize old_size, usize new_size) noexcept
{
    char* block = static_cast<char*>(ptr);
    if (ptr != m_last || block + old_size != m_cursor || new_size > static_cast<usize>(m_limit - block)) {
        return false;
    }
    if (new_size > old_size) {
        stack_unpoison(block + old_size, new_size - old_size);
    } else {
        stack_poison(block + new_size, old_size - new_size);
    }
    m_cursor = block + new_size;
    return true;
}

// Moves the arena back to cursor in chunk (null: before the first chunk). Every chunk
// above it, up to the current one, is emptied: standard ones stay, oversized ones go.
void StackArena::rewind(StackChunk* chunk, char* cursor) noexcept
{
    if (chunk != m_chunk) {
        const usize standard = m_chunk_bytes - sizeof(StackChunk);
        // Chunks past the current one are empty already. (No current chunk with a
        // marker in a chunk only happens after a misuse the asserts report.)
        StackChunk* const stop = m_chunk != nullptr ? m_chunk->next : nullptr;
        StackChunk** link = chunk != nullptr ? &chunk->next : &m_first;
        while (*link != stop) {
            StackChunk* above = *link;
            if (above->size > standard) {
                *link = above->next;
                stack_free_chunk(above, m_tag);
            } else {
                stack_poison(stack_chunk_data(above), above->size);
                link = &above->next;
            }
        }
    }
    m_chunk = chunk;
    m_cursor = cursor;
    m_limit = chunk != nullptr ? stack_chunk_end(chunk) : nullptr;
    if (chunk != nullptr) {
        stack_poison(cursor, static_cast<usize>(m_limit - cursor));
    }
}

void StackArena::pop_slow(const StackMarker& marker) noexcept
{
#if GE_ENABLE_ASSERTS
    GE_ASSERT(marker.arena == this, "StackArena::pop: the marker belongs to another arena");
#endif
    GE_ASSERT(marker.depth == m_depth,
              "StackArena::pop: popping scope {} while scope {} is open (scopes end in reverse order)", marker.depth,
              m_depth);
    rewind(marker.chunk, marker.cursor);
    m_last = marker.last;
    m_depth = marker.depth - 1;
}

void StackArena::reset() noexcept
{
    GE_ASSERT(m_depth == 0, "StackArena::reset with {} scope(s) still open", m_depth);
    if (m_chunk != nullptr) {
        rewind(nullptr, nullptr);
    }
    m_last = nullptr;
    m_depth = 0;
}

}  // namespace ge
