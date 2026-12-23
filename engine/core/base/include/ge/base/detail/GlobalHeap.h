#pragma once

// Engine heap entry points behind the global operator new/delete (F0.3; D13,
// D20, R16).
//
// Internal. Engine code allocates through the allocator API (F2), never through
// these functions. The ge_new_delete OBJECT library (new_delete/new_delete.cpp)
// forwards every replaceable operator new/delete form here, so all modules, all
// executables and, on Linux, libstdc++ allocate from the one engine heap.
//
// Until F2.3 these are a thin layer over mimalloc. F2.3 adds the tag-and-size
// header (R16) behind the same functions.
//
// Defined only when GE_REPLACE_NEW_DELETE is 1, i.e. not in sanitizer builds,
// where the sanitizers' own operator new must see every allocation (D20).

#include <cstddef>

#include "ge/base/Compiler.h"
#include "ge/base/api.h"

namespace ge::detail {

// Never return null: out of memory is fatal (D20). A size of 0 gives a unique
// pointer, as operator new requires. heap_new's alignment is 16, the default
// new alignment; heap_new_aligned takes a power of two.
//
// Never inlined, so mimalloc's thread-local reads stay inside them and out of any
// job that might move to another thread (see heap_allocate, ge/base/Allocator.h).
[[nodiscard]] GE_NOINLINE GE_BASE_API void* heap_new(std::size_t size) noexcept;
[[nodiscard]] GE_NOINLINE GE_BASE_API void* heap_new_aligned(std::size_t size, std::size_t alignment) noexcept;

// Frees memory from either function; null is allowed.
GE_NOINLINE GE_BASE_API void heap_delete(void* ptr) noexcept;

// For tests: whether ptr came from the engine heap. Slow.
[[nodiscard]] GE_BASE_API bool heap_owns(const void* ptr) noexcept;

}  // namespace ge::detail
