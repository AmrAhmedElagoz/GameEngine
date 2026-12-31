// Engine heap entry points behind the global operator new/delete (F0.3; counted
// per tag, F2.3). See ge/base/detail/GlobalHeap.h.

#include "ge/base/detail/GlobalHeap.h"

#include "ge/base/Allocator.h"
#include "ge/base/Assert.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Profile.h"
#include "memory/HeapDebug.h"
#include "memory/MemoryCounters.h"

#if GE_REPLACE_NEW_DELETE

#    include <mimalloc.h>

// mimalloc's minimum alignment covers every operator new without an explicit
// alignment, so heap_new needs no aligned call.
static_assert(__STDCPP_DEFAULT_NEW_ALIGNMENT__ <= 16, "mi_malloc guarantees 16-byte alignment");

namespace ge::detail {
namespace {

// Out of memory is fatal (D20): no operator new throws or returns null.
[[noreturn]] void out_of_memory(std::size_t size, std::size_t alignment) noexcept
{
    allocation_failed("operator new", size, alignment);
}

#    if GE_MEMORY_DETAIL

// Debug and Development (D21): every block starts with room for this header, right
// before the pointer operator new returns, so operator delete counts the block
// against the tag that allocated it, whatever scope is active at the delete (R16).
// The room is max(16, alignment) bytes, so the pointer keeps its alignment.
struct OperatorNewHeader {
    u64 size = 0;    // bytes asked for
    u32 offset = 0;  // from the start of mimalloc's block to the pointer returned
    u16 tag = 0;     // MemoryTag
    u16 magic = 0;   // kOperatorNewMagic while the block is alive
};
static_assert(sizeof(OperatorNewHeader) == 16, "the header fills the 16 bytes before the block");

constexpr u16 kOperatorNewMagic = 0x4E57;  // "NW"

OperatorNewHeader* operator_new_header(void* ptr) noexcept
{
    return static_cast<OperatorNewHeader*>(ptr) - 1;
}

GE_FORCEINLINE void* operator_new_block(std::size_t size, std::size_t alignment) noexcept
{
    const std::size_t offset = alignment > sizeof(OperatorNewHeader) ? alignment : sizeof(OperatorNewHeader);
    if (size > ~std::size_t{0} - offset) [[unlikely]] {
        out_of_memory(size, alignment);
    }
    const auto tag = static_cast<MemoryTag>(current_memory_tag());
    void* block = nullptr;
    if (memory_debug::heap_watched(memory_debug::kWatchGuardPages)) [[unlikely]] {
        block = memory_debug::guard_allocate(size + offset, alignment, tag);
    }
    if (block == nullptr) [[likely]] {
        block = alignment <= 16 ? mi_malloc(size + offset) : mi_malloc_aligned(size + offset, alignment);
    }
    if (block == nullptr) [[unlikely]] {
        out_of_memory(size, alignment);
    }
    void* ptr = static_cast<char*>(block) + offset;
    *operator_new_header(ptr) = OperatorNewHeader{size, static_cast<u32>(offset), static_cast<u16>(tag),
                                                  kOperatorNewMagic};
    count_memory(tag, static_cast<i64>(size), 1);
    GE_PROFILE_ALLOC_NAMED(ptr, size, memory_tag_name(tag));  // F1.5: after the block exists
    if (memory_debug::heap_watched(memory_debug::kWatchCallStacks)) [[unlikely]] {
        memory_debug::record_block(ptr, size, tag);
    }
    return ptr;
}

GE_FORCEINLINE void operator_delete_block(void* ptr) noexcept
{
    if (ptr == nullptr) {
        return;
    }
    OperatorNewHeader* header = operator_new_header(ptr);
    GE_ASSERT(header->magic == kOperatorNewMagic,
              "operator delete: {} is not a live block from operator new (deleted twice, never allocated by it, or "
              "the 16 bytes before it were overwritten)",
              ptr);
    const auto tag = static_cast<MemoryTag>(header->tag);
    if (memory_debug::heap_watched(memory_debug::kWatchCallStacks)) [[unlikely]] {
        memory_debug::forget_block(ptr);
    }
    GE_PROFILE_FREE_NAMED(ptr, memory_tag_name(tag));  // F1.5: before the address can be reused
    count_memory(tag, -static_cast<i64>(header->size), -1);
    header->magic = 0;  // a second delete of the same pointer asserts (while the memory is not reused)
    void* block = static_cast<char*>(ptr) - header->offset;
    if (memory_debug::heap_watched(memory_debug::kWatchGuardPages) && memory_debug::guard_owns(block)) [[unlikely]] {
        memory_debug::guard_free(block);
        return;
    }
    mi_free(block);
}

#    else

// Profile and Shipping: no header. A block is counted under MemoryTag::unknown by its
// usable size, which mimalloc keeps, so operator delete takes back exactly what
// operator new counted.
GE_FORCEINLINE void* operator_new_block(std::size_t size, std::size_t alignment) noexcept
{
    void* ptr = alignment <= 16 ? mi_malloc(size) : mi_malloc_aligned(size, alignment);
    if (ptr == nullptr) [[unlikely]] {
        out_of_memory(size, alignment);
    }
    count_memory(MemoryTag::unknown, static_cast<i64>(mi_usable_size(ptr)), 1);
    GE_PROFILE_ALLOC_NAMED(ptr, size, memory_tag_name(MemoryTag::unknown));
    return ptr;
}

GE_FORCEINLINE void operator_delete_block(void* ptr) noexcept
{
    if (ptr == nullptr) {
        return;
    }
    GE_PROFILE_FREE_NAMED(ptr, memory_tag_name(MemoryTag::unknown));
    count_memory(MemoryTag::unknown, -static_cast<i64>(mi_usable_size(ptr)), -1);
    mi_free(ptr);  // also frees mi_malloc_aligned blocks
}

#    endif

}  // namespace

// The helpers above are inlined here, so mimalloc's thread-local reads stay inside these
// GE_NOINLINE entry points (build.binary_policy checks it).
void* heap_new(std::size_t size) noexcept
{
    return operator_new_block(size, __STDCPP_DEFAULT_NEW_ALIGNMENT__);
}

void* heap_new_aligned(std::size_t size, std::size_t alignment) noexcept
{
    return operator_new_block(size, alignment);
}

void heap_delete(void* ptr) noexcept
{
    operator_delete_block(ptr);
}

bool heap_owns(const void* ptr) noexcept
{
    return mi_any_heap_contains(ptr);
}

}  // namespace ge::detail

#endif  // GE_REPLACE_NEW_DELETE
