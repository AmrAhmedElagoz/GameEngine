#pragma once

// Page regions (F2.7), private to base: what the frame arenas (F2.4) and StackArena
// (F2.5) keep their blocks in. One contiguous range each, so a block never has to move
// because a chunk ended, and an arena's newest block can grow as long as it likes.
//
// Every function here that reserves, commits or decommits is a system call, so an arena
// keeps what it has committed from one use to the next.
//
// The committed bytes are counted against the arena's memory tag (F2.2), and a region
// is one block. In ASan builds memory becomes poisoned when it is committed and is
// unpoisoned before it goes back; the arena unpoisons the blocks it hands out.

#include "ge/base/MemoryTag.h"
#include "ge/base/Types.h"
#include "ge/base/detail/PageRegion.h"

namespace ge::detail {

// Address space, not memory: more than an arena is expected to need, because a region
// cannot grow past it.
inline constexpr usize kPageRegionReserve = usize{1} << 30;

// Reserves size bytes, rounded up. With large_pages it takes size bytes of memory in
// large pages at once; if the process cannot have them, the region gets ordinary pages,
// committed as usual. False if the OS has no address space left.
[[nodiscard]] bool page_region_open(PageRegion& region, usize size, bool large_pages, MemoryTag tag) noexcept;

// Makes the first size bytes usable, and some more, so that growing in small steps takes
// few calls. False if size is past the reservation or the OS has no memory.
[[nodiscard]] bool page_region_commit(PageRegion& region, usize size, MemoryTag tag) noexcept;

// Gives the memory past the first keep bytes back to the OS (rounded up). Nothing
// happens in a region of large pages.
void page_region_trim(PageRegion& region, usize keep, MemoryTag tag) noexcept;

// Releases the region and empties the struct. No effect on an empty one.
void page_region_close(PageRegion& region, MemoryTag tag) noexcept;

// ASan builds: memory no block uses is poisoned, so using it is reported.
void page_region_poison(void* ptr, usize size) noexcept;
void page_region_unpoison(void* ptr, usize size) noexcept;

// block + size for a block at align in the region, seen from its base; the largest
// usize if that is past anything a region can hold. cursor is the next free byte, or
// null in a region that is not open.
[[nodiscard]] usize page_region_end(const PageRegion& region, const char* cursor, usize size, usize align) noexcept;

}  // namespace ge::detail
