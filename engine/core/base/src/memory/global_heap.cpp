// Engine heap entry points behind the global operator new/delete (F0.3).
// See ge/base/detail/global_heap.h.

#include "ge/base/detail/global_heap.h"

#if GE_REPLACE_NEW_DELETE

#    include <cstdio>
#    include <cstdlib>

#    include <mimalloc.h>

// mimalloc's minimum alignment covers every operator new without an explicit
// alignment, so heap_new needs no aligned call.
static_assert(__STDCPP_DEFAULT_NEW_ALIGNMENT__ <= 16, "mi_malloc guarantees 16-byte alignment");

namespace ge::detail {
namespace {

// Out of memory is fatal (D20): no operator new throws or returns null.
// TODO(F1.2): report through the engine's fatal handler once it exists.
[[noreturn]] void out_of_memory(std::size_t size, std::size_t alignment) noexcept
{
    std::fprintf(stderr, "Fatal: out of memory (requested %zu bytes, alignment %zu)\n", size, alignment);
    std::abort();
}

}  // namespace

void* heap_new(std::size_t size) noexcept
{
    void* ptr = mi_malloc(size);
    if (ptr == nullptr) [[unlikely]] {
        out_of_memory(size, __STDCPP_DEFAULT_NEW_ALIGNMENT__);
    }
    return ptr;
}

void* heap_new_aligned(std::size_t size, std::size_t alignment) noexcept
{
    void* ptr = mi_malloc_aligned(size, alignment);
    if (ptr == nullptr) [[unlikely]] {
        out_of_memory(size, alignment);
    }
    return ptr;
}

void heap_delete(void* ptr) noexcept
{
    mi_free(ptr);  // also frees mi_malloc_aligned blocks
}

bool heap_owns(const void* ptr) noexcept
{
    return mi_any_heap_contains(ptr);
}

}  // namespace ge::detail

#endif  // GE_REPLACE_NEW_DELETE
