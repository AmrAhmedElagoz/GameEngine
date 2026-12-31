#pragma once

// The page-allocator hook (F2.7; D20): how base reaches the OS's virtual memory.
//
// base cannot call the OS (layers; R18), so os fills this struct with its own
// virtual-memory functions (VirtualMemory.h, F5.10) and installs it from
// os::initialize() (F5.1), before any arena exists, and uninstalls it from
// os::shutdown(). base's arenas (F2.7) reserve and commit through the page_*
// functions below, never through the hook directly. (Guard pages, F2.8, keep the hook:
// guarded blocks may outlive os::shutdown().)
//
//   // os, inside initialize():
//   ge::install_page_allocator({
//       .reserve = &ge::os::reserve,
//       .commit = &ge::os::commit,
//       .decommit = &ge::os::decommit,
//       .release = &ge::os::release,
//       .protect = &protect_pages,  // converts ge::PageAccess to os's own enum
//       .allocate_large_pages = &ge::os::allocate_large_pages,
//       .reserve_granularity = ge::os::kReserveGranularity,
//       .large_page_size = ge::os::large_page_size(),
//   });
//
//   // base, in an arena:
//   ge::Result<void*> range = ge::page_reserve(usize{1} << 30);
//
// Rules
//   - The functions keep the meaning os's have (VirtualMemory.h): sizes and addresses
//     in whole pages; release() takes exactly what reserve() or allocate_large_pages()
//     returned and was asked for; decommit and release stop the program on failure.
//   - Install once, on the main thread, before any other engine thread starts;
//     uninstall after every other engine thread has been joined and every reservation
//     released (asserted). Then it may be installed again (tests do).
//   - A page_* call while no hook is installed asserts; with asserts compiled out
//     (Shipping), page_reserve and page_allocate_large return unsupported. So frame
//     memory and StackArena work only between os::initialize() and os::shutdown().
//   - Not for hot paths: each call is a system call. Arenas reserve once and commit in
//     growing steps.

#include "ge/base/Result.h"
#include "ge/base/Types.h"
#include "ge/base/api.h"

namespace ge {

// x86-64 only (D10), so known at compile time; arenas round with it. The reserve
// granularity differs by OS (64 KB on Windows), so it comes with the hook.
inline constexpr usize kPageSize = 4096;

// The values match os::PageAccess.
enum class PageAccess : u8 {
    none,  // any access faults: a guard page
    read,
    read_write,  // what commit gives
};

struct PageAllocatorHooks {
    Result<void*> (*reserve)(usize size) noexcept = nullptr;
    Result<void> (*commit)(void* address, usize size) noexcept = nullptr;
    void (*decommit)(void* address, usize size) noexcept = nullptr;
    void (*release)(void* address, usize size) noexcept = nullptr;
    Result<void> (*protect)(void* address, usize size, PageAccess access) noexcept = nullptr;
    // Reserves and commits in large pages; released with release.
    Result<void*> (*allocate_large_pages)(usize size) noexcept = nullptr;

    usize reserve_granularity = 0;  // a power of two, at least kPageSize
    usize large_page_size = 0;      // 0: this process cannot use large pages
};

// Every function pointer must be set (asserted).
GE_BASE_API void install_page_allocator(const PageAllocatorHooks& hooks) noexcept;
// Releases the calling thread's frame memory (F2.4), then asserts that no reservation is
// left: every StackArena must be gone.
GE_BASE_API void uninstall_page_allocator() noexcept;
[[nodiscard]] GE_BASE_API bool page_allocator_installed() noexcept;

// Through the installed hook. The reservation counts (below) follow reserve,
// allocate_large and release.
[[nodiscard]] GE_BASE_API Result<void*> page_reserve(usize size) noexcept;
[[nodiscard]] GE_BASE_API Result<void> page_commit(void* address, usize size) noexcept;
GE_BASE_API void page_decommit(void* address, usize size) noexcept;
GE_BASE_API void page_release(void* address, usize size) noexcept;
[[nodiscard]] GE_BASE_API Result<void> page_protect(void* address, usize size, PageAccess access) noexcept;
// Fails with unsupported when the hook's large_page_size is 0.
[[nodiscard]] GE_BASE_API Result<void*> page_allocate_large(usize size) noexcept;

// From the installed hook; asserts when none is installed.
[[nodiscard]] GE_BASE_API usize page_reserve_granularity() noexcept;
[[nodiscard]] GE_BASE_API usize large_page_size() noexcept;

// Reservations alive now, and the address space they hold (sizes as asked for).
// For the startup and shutdown logs.
struct PageReservationStats {
    i64 count = 0;
    i64 bytes = 0;
};
[[nodiscard]] GE_BASE_API PageReservationStats page_reservation_stats() noexcept;

}  // namespace ge
