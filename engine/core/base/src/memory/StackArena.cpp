// Stack arenas (F2.5): StackArena's slow paths. See ge/base/StackAlloc.h; the memory is
// a page region (F2.7, src/memory/PageRegion.h).

#include "ge/base/Assert.h"
#include "ge/base/Bits.h"
#include "ge/base/StackAlloc.h"
#include "memory/MemoryFill.h"
#include "memory/PageRegion.h"

namespace ge {

StackArena::~StackArena()
{
    GE_ASSERT(m_depth == 0, "StackArena destroyed with {} scope(s) still open", m_depth);
    detail::page_region_close(m_region, m_tag);
}

void StackArena::release() noexcept
{
    GE_ASSERT(m_depth == 0, "StackArena::release with {} scope(s) still open", m_depth);
    detail::page_region_close(m_region, m_tag);
    m_cursor = nullptr;
    m_limit = nullptr;
    m_last = nullptr;
    m_depth = 0;
}

// ASan builds come here for every allocation, and with Debug builds (F2.8's fill) for
// every free and pop.
void* StackArena::allocate_slow(usize size, usize align) noexcept
{
    GE_ASSERT(size > 0 && has_single_bit(align), "StackArena::allocate({}, {})", size, align);
    if (m_region.base == nullptr) {
        if (!detail::page_region_open(m_region, m_reserve_bytes, m_pages == ArenaPages::large, m_tag)) [[unlikely]] {
            detail::allocation_failed("StackArena, reserving its range", m_reserve_bytes, align);
        }
        m_cursor = m_region.base;
    }
    if (!detail::page_region_commit(m_region, detail::page_region_end(m_region, m_cursor, size, align), m_tag))
        [[unlikely]] {
        detail::allocation_failed(size > m_region.reserved - static_cast<usize>(m_cursor - m_region.base)
                                      ? "StackArena, past the end of its range"
                                      : "StackArena",
                                  size, align);
    }
    m_limit = m_region.base + m_region.committed;
    char* block = align_up(m_cursor, align);
    m_cursor = block + size;
    m_last = block;
    detail::page_region_unpoison(block, size);
    return block;
}

void StackArena::deallocate_slow(void* ptr, usize size) noexcept
{
    if (ptr == m_last && static_cast<char*>(ptr) + size == m_cursor) {
        m_cursor = m_last;
        m_last = nullptr;
        detail::fill_freed(ptr, size);
        detail::page_region_poison(ptr, size);
    }
}

bool StackArena::try_grow_slow(void* ptr, usize old_size, usize new_size) noexcept
{
    char* block = static_cast<char*>(ptr);
    if (ptr == nullptr || ptr != m_last || block + old_size != m_cursor) {
        return false;
    }
    if (!detail::page_region_commit(m_region, detail::page_region_end(m_region, block, new_size, 1), m_tag)) {
        return false;
    }
    m_limit = m_region.base + m_region.committed;
    if (new_size > old_size) {
        detail::page_region_unpoison(block + old_size, new_size - old_size);
    } else {
        detail::page_region_poison(block + new_size, old_size - new_size);
    }
    m_cursor = block + new_size;
    return true;
}

// Moves the arena back to cursor; null means its start. What follows m_cursor is poisoned
// already, since it was committed or freed.
void StackArena::rewind(char* cursor) noexcept
{
    if (cursor == nullptr) {
        cursor = m_region.base;
    }
    if (cursor != nullptr) {
        const auto freed = static_cast<usize>(m_cursor - cursor);
        detail::fill_freed(cursor, freed);
        detail::page_region_poison(cursor, freed);
    }
    m_cursor = cursor;
}

void StackArena::pop_slow(const StackMarker& marker) noexcept
{
#if GE_ENABLE_ASSERTS
    GE_ASSERT(marker.arena == this, "StackArena::pop: the marker belongs to another arena");
#endif
    GE_ASSERT(marker.depth == m_depth,
              "StackArena::pop: popping scope {} while scope {} is open (scopes end in reverse order)", marker.depth,
              m_depth);
    rewind(marker.cursor);
    m_last = marker.last;
    m_depth = marker.depth - 1;
}

void StackArena::reset_slow() noexcept
{
    GE_ASSERT(m_depth == 0, "StackArena::reset with {} scope(s) still open", m_depth);
    rewind(nullptr);
    detail::page_region_trim(m_region, kKeepBytes, m_tag);
    m_limit = m_region.base + m_region.committed;
    m_last = nullptr;
    m_depth = 0;
}

}  // namespace ge
