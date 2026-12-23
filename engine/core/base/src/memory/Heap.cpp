// The engine heap behind HeapAlloc (F2.1; tag counting F2.2). See ge/base/Allocator.h.
//
// mimalloc normally (D20). The system allocator in sanitizer builds
// (GE_ALLOCATOR=system), so ASan and TSan see every allocation. Both count every
// block against its tag (ge/base/MemoryTag.h) and report it to Tracy in the tag's
// memory pool.

#include "ge/base/Allocator.h"

#include <cstdio>
#include <cstdlib>

#include "ge/base/MemoryTag.h"
#include "ge/base/Profile.h"
#include "memory/MemoryCounters.h"

#if GE_ALLOCATOR_MIMALLOC
#    include <mimalloc.h>
#endif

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

// After the block exists: counted, then reported to Tracy.
GE_FORCEINLINE void on_allocated([[maybe_unused]] void* ptr, usize size, MemoryTag tag) noexcept
{
    count_memory(tag, static_cast<i64>(size), 1);
    GE_PROFILE_ALLOC_NAMED(ptr, size, memory_tag_name(tag));
}

// Before the block is released, so another thread cannot reuse the address first.
GE_FORCEINLINE void on_freeing([[maybe_unused]] void* ptr, usize size, MemoryTag tag) noexcept
{
    GE_PROFILE_FREE_NAMED(ptr, memory_tag_name(tag));
    count_memory(tag, -static_cast<i64>(size), -1);
}

}  // namespace

void allocation_failed(const char* allocator, usize size, usize align) noexcept
{
    char text[160];
    std::snprintf(text, sizeof(text), "Fatal: %s: cannot allocate %zu bytes (alignment %zu)", allocator, size, align);
    fatal_error(text);  // like a failed assert: hooks, stack, death-test mode
}

#if GE_ALLOCATOR_MIMALLOC

void* heap_allocate(usize size, usize align, MemoryTag tag) noexcept
{
    GE_ASSERT(size > 0 && has_single_bit(align), "heap_allocate({}, {})", size, align);
    void* ptr = align <= kHeapAlignment ? mi_malloc(size) : mi_malloc_aligned(size, align);
    if (ptr == nullptr) [[unlikely]] {
        allocation_failed("HeapAlloc", size, align);
    }
    on_allocated(ptr, size, tag);
    return opaque_block(ptr);
}

void heap_deallocate(void* ptr, usize size, MemoryTag tag) noexcept
{
    on_freeing(ptr, size, tag);
    mi_free_sized(ptr, size);  // the size makes the free cheaper (D7)
}

bool heap_try_grow(void* ptr, usize old_size, usize new_size, MemoryTag tag) noexcept
{
    // Succeeds while the new size fits the block's size class.
    if (mi_expand(ptr, new_size) == nullptr) {
        return false;
    }
    count_memory(tag, static_cast<i64>(new_size) - static_cast<i64>(old_size), 0);
    // Tracy has no resize event: the block is reported freed and allocated again.
    GE_PROFILE_FREE_NAMED(ptr, memory_tag_name(tag));
    GE_PROFILE_ALLOC_NAMED(ptr, new_size, memory_tag_name(tag));
    return true;
}

#else  // system allocator (sanitizer builds)

void* heap_allocate(usize size, usize align, MemoryTag tag) noexcept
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
    on_allocated(ptr, size, tag);
    return opaque_block(ptr);
}

void heap_deallocate(void* ptr, usize size, MemoryTag tag) noexcept
{
    on_freeing(ptr, size, tag);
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
