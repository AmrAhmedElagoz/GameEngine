#pragma once

// Debug builds overwrite memory an allocator takes back (F2.8), private to base. See
// ge/base/MemoryDebug.h. GE_MEMORY_FILL is in ge/base/MemoryTag.h.

#include <cstring>

#include "ge/base/Compiler.h"
#include "ge/base/MemoryDebug.h"
#include "ge/base/Types.h"

namespace ge::detail {

GE_FORCEINLINE void fill_freed([[maybe_unused]] void* ptr, [[maybe_unused]] usize size) noexcept
{
#if GE_MEMORY_FILL
    if (size != 0) {
        std::memset(ptr, memory_debug::kFreedFill, size);
    }
#endif
}

}  // namespace ge::detail
