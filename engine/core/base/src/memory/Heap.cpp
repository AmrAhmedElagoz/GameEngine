// The engine heap behind HeapAlloc (F2.1; tag counting F2.2), and the C-style heap for
// libraries that free without a size (F2.3, for SDL). See ge/base/Allocator.h.
//
// mimalloc normally (D20). The system allocator in sanitizer builds
// (GE_ALLOCATOR=system), so ASan and TSan see every allocation. Both count every
// block against its tag (ge/base/MemoryTag.h) and report it to Tracy in the tag's
// memory pool.

#include "ge/base/Allocator.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ge/base/MemoryTag.h"
#include "ge/base/Profile.h"
#include "memory/HeapDebug.h"
#include "memory/MemoryCounters.h"

#if GE_ALLOCATOR_MIMALLOC
#    include <mimalloc.h>
#elif !defined(_MSC_VER)
#    include <malloc.h>  // malloc_usable_size (glibc; ASan and TSan intercept it)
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
#if GE_MEMORY_DETAIL
    if (memory_debug::heap_watched(memory_debug::kWatchCallStacks)) [[unlikely]] {
        memory_debug::record_block(ptr, size, tag);
    }
#endif
}

// Before the block is released, so another thread cannot reuse the address first.
GE_FORCEINLINE void on_freeing([[maybe_unused]] void* ptr, usize size, MemoryTag tag) noexcept
{
#if GE_MEMORY_DETAIL
    if (memory_debug::heap_watched(memory_debug::kWatchCallStacks)) [[unlikely]] {
        memory_debug::forget_block(ptr);
    }
#endif
    GE_PROFILE_FREE_NAMED(ptr, memory_tag_name(tag));
    count_memory(tag, -static_cast<i64>(size), -1);
}

// Guard pages (F2.8). Null, false: the block is the heap's own, always in Profile and
// Shipping.
GE_FORCEINLINE void* guarded_allocate([[maybe_unused]] usize size, [[maybe_unused]] usize align,
                                      [[maybe_unused]] MemoryTag tag) noexcept
{
#if GE_MEMORY_DETAIL
    if (memory_debug::heap_watched(memory_debug::kWatchGuardPages)) [[unlikely]] {
        return memory_debug::guard_allocate(size, align, tag);
    }
#endif
    return nullptr;
}

GE_FORCEINLINE bool is_guarded([[maybe_unused]] const void* ptr) noexcept
{
#if GE_MEMORY_DETAIL
    return memory_debug::heap_watched(memory_debug::kWatchGuardPages) && memory_debug::guard_owns(ptr);
#else
    return false;
#endif
}

GE_FORCEINLINE bool guarded_free([[maybe_unused]] void* ptr) noexcept
{
#if GE_MEMORY_DETAIL
    if (is_guarded(ptr)) [[unlikely]] {
        memory_debug::guard_free(ptr);
        return true;
    }
#endif
    return false;
}

// Before a block is freed with its size: a wrong one is a container's bookkeeping gone
// wrong. A block can be larger than what was asked for, never smaller.
GE_FORCEINLINE void check_freed_size([[maybe_unused]] void* ptr, [[maybe_unused]] usize size) noexcept
{
#if GE_MEMORY_DETAIL
    if (is_guarded(ptr)) [[unlikely]] {
        GE_ASSERT(size == memory_debug::guard_size(ptr), "HeapAlloc: freeing {} bytes at {}, a block of {}", size, ptr,
                  memory_debug::guard_size(ptr));
        return;
    }
#    if GE_ALLOCATOR_MIMALLOC
    GE_ASSERT(size <= mi_usable_size(ptr), "HeapAlloc: freeing {} bytes at {}, a block of at most {}", size, ptr,
              mi_usable_size(ptr));
#    endif
#endif
}

}  // namespace

void allocation_failed(const char* allocator, usize size, usize align) noexcept
{
    char text[160];
    std::snprintf(text, sizeof(text), "Fatal: %s: cannot allocate %zu bytes (alignment %zu)", allocator, size, align);
    fatal_error(text);  // like a failed assert: hooks, stack, death-test mode
}

#if GE_ALLOCATOR_MIMALLOC

// The definitions are always_inline (not GE_FORCEINLINE, whose `inline` would drop
// the out-of-line definition other files and the shared build call): with LTO they
// are inlined into every caller, in Profile as in Shipping (D21; without it, ThinLTO
// inlined them in Shipping only, Tracy's events making Profile's body bigger).
// Correct in a job that moves threads only with the mimalloc patch (Allocator.h).
// Clang only: GCC warns on an always_inline function that is not inline, and GCC and
// MSVC keep mimalloc out of LTO (third_party/CMakeLists.txt), so its fast path is a
// call there anyway; their LTO decides about these two functions.
#    if GE_COMPILER_CLANG
#        define GE_HEAP_INLINE_ __attribute__((always_inline))
#    else
#        define GE_HEAP_INLINE_
#    endif

GE_HEAP_INLINE_ void* heap_allocate(usize size, usize align, MemoryTag tag) noexcept
{
    GE_ASSERT(size > 0 && has_single_bit(align), "heap_allocate({}, {})", size, align);
    void* ptr = guarded_allocate(size, align, tag);
    if (ptr == nullptr) [[likely]] {
        ptr = align <= kHeapAlignment ? mi_malloc(size) : mi_malloc_aligned(size, align);
    }
    if (ptr == nullptr) [[unlikely]] {
        allocation_failed("HeapAlloc", size, align);
    }
    on_allocated(ptr, size, tag);
    return opaque_block(ptr);
}

GE_HEAP_INLINE_ void heap_deallocate(void* ptr, usize size, MemoryTag tag) noexcept
{
    check_freed_size(ptr, size);
    on_freeing(ptr, size, tag);
    if (guarded_free(ptr)) [[unlikely]] {
        return;
    }
    mi_free_sized(ptr, size);  // the size makes the free cheaper (D7)
}

#    undef GE_HEAP_INLINE_

bool heap_try_grow(void* ptr, usize old_size, usize new_size, MemoryTag tag) noexcept
{
    // Succeeds while the new size fits the block's size class.
    if (is_guarded(ptr) || mi_expand(ptr, new_size) == nullptr) {
        return false;
    }
#    if GE_MEMORY_DETAIL
    if (memory_debug::heap_watched(memory_debug::kWatchCallStacks)) [[unlikely]] {
        memory_debug::resize_block(ptr, new_size);
    }
#    endif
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
    void* ptr = guarded_allocate(size, align, tag);
    if (ptr == nullptr) [[likely]] {
#    if defined(_MSC_VER)
        ptr = _aligned_malloc(size, align <= kHeapAlignment ? kHeapAlignment : align);
#    else
        ptr = align <= kHeapAlignment ? std::malloc(size) : std::aligned_alloc(align, align_up(size, align));
#    endif
    }
    if (ptr == nullptr) [[unlikely]] {
        allocation_failed("HeapAlloc", size, align);
    }
    on_allocated(ptr, size, tag);
    return opaque_block(ptr);
}

void heap_deallocate(void* ptr, usize size, MemoryTag tag) noexcept
{
    check_freed_size(ptr, size);
    on_freeing(ptr, size, tag);
    if (guarded_free(ptr)) [[unlikely]] {
        return;
    }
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

// --- The C-style heap ----------------------------------------------------------------

namespace {

// The allocator's own malloc family, and the usable size it records for a block.
#if GE_ALLOCATOR_MIMALLOC
void* c_malloc(usize size) noexcept
{
    return mi_malloc(size);
}
void* c_calloc(usize size) noexcept
{
    return mi_calloc(1, size);
}
void* c_realloc(void* ptr, usize size) noexcept
{
    return mi_realloc(ptr, size);
}
void c_free(void* ptr) noexcept
{
    mi_free(ptr);
}
usize usable_size(void* ptr) noexcept
{
    return mi_usable_size(ptr);
}
#else
void* c_malloc(usize size) noexcept
{
    return std::malloc(size);
}
void* c_calloc(usize size) noexcept
{
    return std::calloc(1, size);
}
void* c_realloc(void* ptr, usize size) noexcept
{
    return std::realloc(ptr, size);
}
void c_free(void* ptr) noexcept
{
    std::free(ptr);
}
usize usable_size(void* ptr) noexcept
{
#    if defined(_MSC_VER)
    return _msize(ptr);
#    else
    return malloc_usable_size(ptr);
#    endif
}
#endif

// What a block of the C-style heap is counted with.
usize block_size(void* ptr) noexcept
{
#if GE_MEMORY_DETAIL
    if (is_guarded(ptr)) [[unlikely]] {
        return memory_debug::guard_size(ptr);
    }
#endif
    return usable_size(ptr);
}

}  // namespace

}  // namespace detail

void* heap_malloc(usize size, MemoryTag tag) noexcept
{
    size = size != 0 ? size : 1;
    void* ptr = detail::guarded_allocate(size, detail::kHeapAlignment, tag);
    if (ptr == nullptr) [[likely]] {
        ptr = detail::c_malloc(size);
    }
    if (ptr == nullptr) [[unlikely]] {
        detail::allocation_failed("heap_malloc", size, detail::kHeapAlignment);
    }
    detail::on_allocated(ptr, detail::block_size(ptr), tag);
    return ptr;
}

void* heap_calloc(usize count, usize size, MemoryTag tag) noexcept
{
    if (size != 0 && count > ~usize{0} / size) {
        return nullptr;  // count * size overflows: no such block, as calloc
    }
    usize bytes = count * size;
    bytes = bytes != 0 ? bytes : 1;
    void* ptr = detail::guarded_allocate(bytes, detail::kHeapAlignment, tag);
    if (ptr != nullptr) [[unlikely]] {
        std::memset(ptr, 0, bytes);
    } else {
        ptr = detail::c_calloc(bytes);
    }
    if (ptr == nullptr) [[unlikely]] {
        detail::allocation_failed("heap_calloc", bytes, detail::kHeapAlignment);
    }
    detail::on_allocated(ptr, detail::block_size(ptr), tag);
    return ptr;
}

void* heap_realloc(void* ptr, usize size, MemoryTag tag) noexcept
{
    if (ptr == nullptr) {
        return heap_malloc(size, tag);
    }
    size = size != 0 ? size : 1;
#if GE_MEMORY_DETAIL
    // From or to guard pages: always another block.
    if (memory_debug::heap_watched(memory_debug::kWatchGuardPages)) [[unlikely]] {
        void* other = heap_malloc(size, tag);
        const usize old_size = detail::block_size(ptr);
        std::memcpy(other, ptr, old_size < size ? old_size : size);
        heap_free(ptr, tag);
        return other;
    }
#endif
    // Reported freed first: once realloc returns, another thread may get the old
    // address. A failed realloc keeps the block, but out of memory stops the program.
    detail::on_freeing(ptr, detail::usable_size(ptr), tag);
    void* moved = detail::c_realloc(ptr, size);
    if (moved == nullptr) [[unlikely]] {
        detail::allocation_failed("heap_realloc", size, detail::kHeapAlignment);
    }
    detail::on_allocated(moved, detail::usable_size(moved), tag);
    return moved;
}

void heap_free(void* ptr, MemoryTag tag) noexcept
{
    if (ptr == nullptr) {
        return;
    }
    detail::on_freeing(ptr, detail::block_size(ptr), tag);
    if (detail::guarded_free(ptr)) [[unlikely]] {
        return;
    }
    detail::c_free(ptr);
}

namespace {
constinit PolicyAllocator<HeapAlloc<>> g_default_allocator;
}  // namespace

IAllocator& default_allocator() noexcept
{
    return g_default_allocator;
}

}  // namespace ge
