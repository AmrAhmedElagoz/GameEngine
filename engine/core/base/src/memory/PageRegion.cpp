// Page regions (F2.7). See src/memory/PageRegion.h.

#include "memory/PageRegion.h"

#include <cstdint>

#include "ge/base/Assert.h"
#include "ge/base/Bits.h"
#include "ge/base/PageAllocator.h"
#include "memory/MemoryCounters.h"

#if GE_ASAN
#    include <sanitizer/asan_interface.h>
#endif

namespace ge::detail {
namespace {

// The unit of commit and decommit. The first commit takes one; each later one doubles
// the region, up to kPageRegionMaxStep more at a time.
constexpr usize kPageRegionStep = 64 * usize{1024};
constexpr usize kPageRegionMaxStep = 2 * usize{1024} * 1024;

}  // namespace

void page_region_poison([[maybe_unused]] void* ptr, [[maybe_unused]] usize size) noexcept
{
#if GE_ASAN
    ASAN_POISON_MEMORY_REGION(ptr, size);
#endif
}

void page_region_unpoison([[maybe_unused]] void* ptr, [[maybe_unused]] usize size) noexcept
{
#if GE_ASAN
    ASAN_UNPOISON_MEMORY_REGION(ptr, size);
#endif
}

bool page_region_open(PageRegion& region, usize size, bool large_pages, MemoryTag tag) noexcept
{
    GE_ASSERT(region.base == nullptr, "page_region_open: the region is open already");
    if (size > usize{1} << 46) [[unlikely]] {  // past the address space; keeps the rounding from wrapping
        return false;
    }
    if (large_pages && page_allocator_installed() && large_page_size() != 0) {
        const usize bytes = align_up(size, large_page_size());
        if (const Result<void*> range = page_allocate_large(bytes)) {
            region = {static_cast<char*>(*range), bytes, bytes, true};
            page_region_poison(region.base, bytes);
            count_memory(tag, static_cast<i64>(bytes), 1);
            return true;
        }
    }
    const usize granularity = page_reserve_granularity();  // asserts that a hook is installed
    const usize bytes = align_up(size, granularity > kPageRegionStep ? granularity : kPageRegionStep);
    const Result<void*> range = page_reserve(bytes);
    if (!range) {
        return false;
    }
    region = {static_cast<char*>(*range), 0, bytes, false};
    count_memory(tag, 0, 1);
    return true;
}

bool page_region_commit(PageRegion& region, usize size, MemoryTag tag) noexcept
{
    if (size <= region.committed) {
        return true;
    }
    if (size > region.reserved) {
        return false;
    }
    usize step = region.committed;
    step = step < kPageRegionStep ? kPageRegionStep : step > kPageRegionMaxStep ? kPageRegionMaxStep : step;
    usize target = align_up(size, kPageRegionStep);  // within the reservation, a multiple of the step too
    const usize minimum = target;
    target = target > region.committed + step ? target : region.committed + step;
    target = target < region.reserved ? target : region.reserved;

    char* const from = region.base + region.committed;
    if (!page_commit(from, target - region.committed)) {
        // Windows charges memory now, so near the limit the extra step can be too much.
        target = minimum;
        if (!page_commit(from, target - region.committed)) {
            return false;
        }
    }
    page_region_poison(from, target - region.committed);
    count_memory(tag, static_cast<i64>(target - region.committed), 0);
    region.committed = target;
    return true;
}

void page_region_trim(PageRegion& region, usize keep, MemoryTag tag) noexcept
{
    keep = align_up(keep, kPageRegionStep);
    if (region.large_pages || keep >= region.committed) {
        return;
    }
    const usize bytes = region.committed - keep;
    page_region_unpoison(region.base + keep, bytes);
    page_decommit(region.base + keep, bytes);
    count_memory(tag, -static_cast<i64>(bytes), 0);
    region.committed = keep;
}

void page_region_close(PageRegion& region, MemoryTag tag) noexcept
{
    if (region.base == nullptr) {
        return;
    }
    page_region_unpoison(region.base, region.committed);
    page_release(region.base, region.reserved);
    count_memory(tag, -static_cast<i64>(region.committed), -1);
    region = PageRegion{};
}

usize page_region_end(const PageRegion& region, const char* cursor, usize size, usize align) noexcept
{
    constexpr usize kTooMuch = usize{1} << 46;
    if (size > kTooMuch || align > kTooMuch) [[unlikely]] {
        return ~usize{0};
    }
    // From addresses, not offsets: align can be larger than the base's own alignment.
    const auto base = reinterpret_cast<std::uintptr_t>(region.base);
    const auto from = cursor != nullptr ? reinterpret_cast<std::uintptr_t>(cursor) : base;
    return align_up(from, align) + size - base;
}

}  // namespace ge::detail
