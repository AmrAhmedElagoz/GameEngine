// The page-allocator hook (F2.7). See ge/base/PageAllocator.h.

#include "ge/base/PageAllocator.h"

#include <atomic>

#include "ge/base/Assert.h"
#include "ge/base/Bits.h"
#include "ge/base/FiberContext.h"
#include "memory/FrameArena.h"
#include "memory/PageAllocatorInternal.h"

namespace ge {
namespace {

// Written only while no other engine thread runs (install and uninstall rules), and
// published by g_page_hooks_installed: a thread that sees it set sees the hooks.
constinit PageAllocatorHooks g_page_hooks{};
constinit std::atomic<bool> g_page_hooks_installed{false};

// Alive reservations. Relaxed: counts, read for logs and the uninstall check.
constinit std::atomic<i64> g_page_reservations{0};
constinit std::atomic<i64> g_page_reserved_bytes{0};

// Asserts that a hook is installed; with asserts compiled out, returns whether one is.
bool page_hooks_installed(const char* caller) noexcept
{
    const bool is = g_page_hooks_installed.load(std::memory_order_acquire);
    GE_ASSERT(is, "{}: no page allocator is installed (os::initialize() installs it, F5.1)", caller);
    return is;
}

void count_page_reservation(usize size) noexcept
{
    g_page_reservations.fetch_add(1, std::memory_order_relaxed);
    g_page_reserved_bytes.fetch_add(static_cast<i64>(size), std::memory_order_relaxed);
}

}  // namespace

void install_page_allocator(const PageAllocatorHooks& hooks) noexcept
{
    GE_ASSERT(!g_page_hooks_installed.load(std::memory_order_relaxed),
              "install_page_allocator: a page allocator is installed already");
    GE_ASSERT(hooks.reserve != nullptr && hooks.commit != nullptr && hooks.decommit != nullptr
                  && hooks.release != nullptr && hooks.protect != nullptr && hooks.allocate_large_pages != nullptr,
              "install_page_allocator: every function must be set");
    GE_ASSERT(has_single_bit(hooks.reserve_granularity) && hooks.reserve_granularity >= kPageSize,
              "install_page_allocator: reserve granularity {} is not a power of two of at least a page",
              hooks.reserve_granularity);
    GE_ASSERT(
        hooks.large_page_size == 0 || (has_single_bit(hooks.large_page_size) && hooks.large_page_size > kPageSize),
        "install_page_allocator: large page size {} is not 0 or a power of two above a page", hooks.large_page_size);
    g_page_hooks = hooks;
    g_page_hooks_installed.store(true, std::memory_order_release);
}

void uninstall_page_allocator() noexcept
{
    GE_ASSERT(g_page_hooks_installed.load(std::memory_order_relaxed), "uninstall_page_allocator: none is installed");
    // The main thread's frame memory: its on_thread_exit() comes later, without a hook.
    FiberContext* const context = current_fiber_context();
    if (context != nullptr && context->frame_arena != nullptr) {
        detail::release_frame_arena(static_cast<detail::FrameArena&>(*context->frame_arena));
    }
    GE_ASSERT(g_page_reservations.load(std::memory_order_relaxed) == 0,
              "uninstall_page_allocator: {} reservations ({} bytes) are still alive; release them first",
              g_page_reservations.load(std::memory_order_relaxed),
              g_page_reserved_bytes.load(std::memory_order_relaxed));
    g_page_hooks_installed.store(false, std::memory_order_release);
    g_page_hooks = PageAllocatorHooks{};
}

#if GE_MEMORY_DETAIL
const PageAllocatorHooks& detail::page_allocator_hooks() noexcept
{
    return g_page_hooks;
}
#endif

bool page_allocator_installed() noexcept
{
    return g_page_hooks_installed.load(std::memory_order_acquire);
}

Result<void*> page_reserve(usize size) noexcept
{
    if (!page_hooks_installed("page_reserve")) [[unlikely]] {
        return unexpected(ErrorCode::unsupported);
    }
    Result<void*> range = g_page_hooks.reserve(size);
    if (range) {
        count_page_reservation(size);
    }
    return range;
}

Result<void> page_commit(void* address, usize size) noexcept
{
    if (!page_hooks_installed("page_commit")) [[unlikely]] {
        return unexpected(ErrorCode::unsupported);
    }
    return g_page_hooks.commit(address, size);
}

void page_decommit(void* address, usize size) noexcept
{
    if (page_hooks_installed("page_decommit")) [[likely]] {
        g_page_hooks.decommit(address, size);
    }
}

void page_release(void* address, usize size) noexcept
{
    if (page_hooks_installed("page_release")) [[likely]] {
        g_page_hooks.release(address, size);
        g_page_reservations.fetch_sub(1, std::memory_order_relaxed);
        g_page_reserved_bytes.fetch_sub(static_cast<i64>(size), std::memory_order_relaxed);
    }
}

Result<void> page_protect(void* address, usize size, PageAccess access) noexcept
{
    if (!page_hooks_installed("page_protect")) [[unlikely]] {
        return unexpected(ErrorCode::unsupported);
    }
    return g_page_hooks.protect(address, size, access);
}

Result<void*> page_allocate_large(usize size) noexcept
{
    if (!page_hooks_installed("page_allocate_large")) [[unlikely]] {
        return unexpected(ErrorCode::unsupported);
    }
    if (g_page_hooks.large_page_size == 0) {
        return unexpected(ErrorCode::unsupported);
    }
    Result<void*> range = g_page_hooks.allocate_large_pages(size);
    if (range) {
        count_page_reservation(size);
    }
    return range;
}

usize page_reserve_granularity() noexcept
{
    return page_hooks_installed("page_reserve_granularity") ? g_page_hooks.reserve_granularity : 0;
}

usize large_page_size() noexcept
{
    return page_hooks_installed("large_page_size") ? g_page_hooks.large_page_size : 0;
}

PageReservationStats page_reservation_stats() noexcept
{
    return {g_page_reservations.load(std::memory_order_relaxed), g_page_reserved_bytes.load(std::memory_order_relaxed)};
}

}  // namespace ge
