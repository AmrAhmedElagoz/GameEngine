#pragma once

// The page allocator for benchmarks that use frame or stack arenas (F2.7): os's own
// functions, as os::initialize() installs them, but without its log writer thread, which
// would disturb the timing.

#include "ge/base/PageAllocator.h"
#include "ge/os/VirtualMemory.h"

namespace ge::bench {

inline Result<void> protect_pages(void* address, usize size, PageAccess access) noexcept
{
    return os::protect(address, size, static_cast<os::PageAccess>(access));  // the same values
}

inline void install_os_pages() noexcept
{
    PageAllocatorHooks hooks;
    hooks.reserve = &os::reserve;
    hooks.commit = &os::commit;
    hooks.decommit = &os::decommit;
    hooks.release = &os::release;
    hooks.protect = &protect_pages;
    hooks.allocate_large_pages = &os::allocate_large_pages;
    hooks.reserve_granularity = os::kReserveGranularity;
    hooks.large_page_size = os::large_page_size();
    install_page_allocator(hooks);
}

}  // namespace ge::bench
