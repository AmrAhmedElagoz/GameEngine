// The engine heap behind HeapAlloc (F2.1 draft; F2.3 adds tag counting).
// See ge/base/Allocator.h.
//
// mimalloc normally (D20). The system allocator in sanitizer builds
// (GE_ALLOCATOR=system), so ASan and TSan see every allocation.

#include "ge/base/Allocator.h"

#include <cstdio>
#include <cstdlib>

#include "ge/base/FiberContext.h"
#include "ge/base/Profile.h"

#if GE_ALLOCATOR_MIMALLOC
#    include <mimalloc.h>
#endif

static_assert(static_cast<ge::MemoryTagId>(ge::MemoryTag::unknown) == ge::kMemoryTagUnknown,
              "MemoryTag::unknown must be the per-fiber context's Unknown tag");

namespace ge {
namespace detail {
namespace {

// The heap's own alignment: mimalloc's minimum, and what malloc guarantees.
constexpr usize kHeapAlignment = alignof(std::max_align_t);

// A block's size is not fixed at allocation: try_grow_in_place can make it
// larger. mi_malloc / malloc are declared alloc_size, so once LTO inlines this
// file into a caller the compiler would believe the block keeps its first size,
// and warn about (or optimize away) writes into the grown part (GCC: "writing 1
// byte into a region of size 0"). The empty asm hides where the pointer came
// from; it emits no instruction.
GE_FORCEINLINE void* opaque_block(void* ptr) noexcept
{
#if GE_COMPILER_CLANG || GE_COMPILER_GCC
    asm("" : "+r"(ptr));
#endif
    return ptr;
}

}  // namespace

void allocation_failed(const char* allocator, usize size, usize align) noexcept
{
    char text[160];
    std::snprintf(text, sizeof(text), "Fatal: %s: cannot allocate %zu bytes (alignment %zu)", allocator, size, align);
    fatal_error(text);  // like a failed assert: hooks, stack, death-test mode
}

#if GE_ALLOCATOR_MIMALLOC

void* heap_allocate(usize size, usize align, MemoryTag) noexcept
{
    GE_ASSERT(size > 0 && has_single_bit(align), "heap_allocate({}, {})", size, align);
    void* ptr = align <= kHeapAlignment ? mi_malloc(size) : mi_malloc_aligned(size, align);
    if (ptr == nullptr) [[unlikely]] {
        allocation_failed("HeapAlloc", size, align);
    }
    GE_PROFILE_ALLOC(ptr, size);  // F1.5: after the block exists
    return opaque_block(ptr);
}

void heap_deallocate(void* ptr, usize size, MemoryTag) noexcept
{
    GE_PROFILE_FREE(ptr);      // F1.5: before the address can be reused
    mi_free_sized(ptr, size);  // the size makes the free cheaper (D7)
}

bool heap_try_grow(void* ptr, usize, usize new_size, MemoryTag) noexcept
{
    // Succeeds while the new size fits the block's size class.
    if (mi_expand(ptr, new_size) == nullptr) {
        return false;
    }
    // Tracy has no resize event: the block is reported freed and allocated again.
    GE_PROFILE_FREE(ptr);
    GE_PROFILE_ALLOC(ptr, new_size);
    return true;
}

#else  // system allocator (sanitizer builds)

void* heap_allocate(usize size, usize align, MemoryTag) noexcept
{
    GE_ASSERT(size > 0 && has_single_bit(align), "heap_allocate({}, {})", size, align);
#    if defined(_MSC_VER)
    void* ptr = _aligned_malloc(size, align <= kHeapAlignment ? kHeapAlignment : align);
#    else
    void* ptr = align <= kHeapAlignment ? std::malloc(size) : std::aligned_alloc(align, align_up(size, align));
#    endif
    if (ptr == nullptr) [[unlikely]] {
        allocation_failed("HeapAlloc", size, align);
    }
    GE_PROFILE_ALLOC(ptr, size);  // F1.5: after the block exists
    return opaque_block(ptr);
}

void heap_deallocate(void* ptr, usize, MemoryTag) noexcept
{
    GE_PROFILE_FREE(ptr);
#    if defined(_MSC_VER)
    _aligned_free(ptr);
#    else
    std::free(ptr);
#    endif
}

bool heap_try_grow(void*, usize, usize, MemoryTag) noexcept
{
    return false;  // sanitizers see every reallocation
}

#endif

}  // namespace detail

namespace {
constinit PolicyAllocator<HeapAlloc<>> g_default_allocator;
}  // namespace

IAllocator& default_allocator() noexcept
{
    return g_default_allocator;
}

}  // namespace ge
