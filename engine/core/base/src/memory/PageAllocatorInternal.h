#pragma once

// Private to base: the installed page allocator itself, for guard pages (F2.8), which
// keep using it after it was uninstalled.

#include "ge/base/MemoryTag.h"
#include "ge/base/PageAllocator.h"

namespace ge::detail {

#if GE_MEMORY_DETAIL
[[nodiscard]] const PageAllocatorHooks& page_allocator_hooks() noexcept;
#endif

}  // namespace ge::detail
