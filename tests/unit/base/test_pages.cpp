#include "test_pages.h"

#include <atomic>
#include <cstdlib>

#include "ge/base/PageAllocator.h"

#if defined(_WIN32)
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    include <windows.h>
#else
#    include <sys/mman.h>
#endif

namespace ge::test {
namespace {

TestPageCalls g_test_page_calls;

// Threads with arenas of their own commit at the same time; the counts are atomic for
// them, and read by the test between threads.
void test_pages_count(int& count)
{
    std::atomic_ref<int>(count).fetch_add(1, std::memory_order_relaxed);
}

void* test_pages_map(usize size, bool usable)
{
#if defined(_WIN32)
    return VirtualAlloc(nullptr, size, usable ? MEM_RESERVE | MEM_COMMIT : MEM_RESERVE,
                        usable ? PAGE_READWRITE : PAGE_NOACCESS);
#else
    void* range = mmap(nullptr, size, usable ? PROT_READ | PROT_WRITE : PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return range != MAP_FAILED ? range : nullptr;
#endif
}

Result<void*> test_pages_reserve(usize size) noexcept
{
    test_pages_count(g_test_page_calls.reserve);
    void* range = test_pages_map(size, false);
    if (range == nullptr) {
        return unexpected(ErrorCode::out_of_memory);
    }
    return range;
}

Result<void> test_pages_commit(void* address, usize size) noexcept
{
    test_pages_count(g_test_page_calls.commit);
    if (size > g_test_page_calls.commit_limit) {
        return unexpected(ErrorCode::out_of_memory);
    }
#if defined(_WIN32)
    const bool done = VirtualAlloc(address, size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    const bool done = mprotect(address, size, PROT_READ | PROT_WRITE) == 0;
#endif
    if (!done) {
        return unexpected(ErrorCode::out_of_memory);
    }
    return {};
}

void test_pages_decommit(void* address, usize size) noexcept
{
    test_pages_count(g_test_page_calls.decommit);
#if defined(_WIN32)
    VirtualFree(address, size, MEM_DECOMMIT);
#else
    if (mmap(address, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED) {
        std::abort();
    }
#endif
}

void test_pages_release(void* address, [[maybe_unused]] usize size) noexcept
{
    test_pages_count(g_test_page_calls.release);
#if defined(_WIN32)
    VirtualFree(address, 0, MEM_RELEASE);
#else
    munmap(address, size);
#endif
}

Result<void> test_pages_protect(void*, usize, PageAccess) noexcept
{
    return unexpected(ErrorCode::unsupported);
}

Result<void*> test_pages_large(usize size) noexcept
{
    test_pages_count(g_test_page_calls.large);
    void* range = test_pages_map(size, true);
    if (range == nullptr) {
        return unexpected(ErrorCode::out_of_memory);
    }
    return range;
}

}  // namespace

TestPages::TestPages(usize large_page_size)
{
    g_test_page_calls = TestPageCalls{};
    PageAllocatorHooks hooks;
    hooks.reserve = &test_pages_reserve;
    hooks.commit = &test_pages_commit;
    hooks.decommit = &test_pages_decommit;
    hooks.release = &test_pages_release;
    hooks.protect = &test_pages_protect;
    hooks.allocate_large_pages = &test_pages_large;
    hooks.reserve_granularity = 64 * usize{1024};
    hooks.large_page_size = large_page_size;
    install_page_allocator(hooks);
}

TestPages::~TestPages()
{
    uninstall_page_allocator();
}

TestPageCalls& TestPages::calls()
{
    return g_test_page_calls;
}

}  // namespace ge::test
