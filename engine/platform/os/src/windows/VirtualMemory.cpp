// Virtual memory on Windows (F5.10). See ge/os/VirtualMemory.h.
//
//   reserve    VirtualAlloc(MEM_RESERVE, PAGE_NOACCESS)
//   commit     VirtualAlloc(MEM_COMMIT, PAGE_READWRITE): charged against the commit
//              limit now, so it can fail
//   decommit   VirtualFree(MEM_DECOMMIT)
//   large      VirtualAlloc(MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES), which needs the
//              "Lock pages in memory" privilege enabled in the process token

#include "ge/os/VirtualMemory.h"

#include <windows.h>

#include "ge/base/Assert.h"

namespace ge::os {
namespace {

[[maybe_unused]] bool is_page_multiple(const void* address, usize size)  // asserts only
{
    return reinterpret_cast<usize>(address) % kPageSize == 0 && size % kPageSize == 0;
}

ErrorCode error_code(DWORD error)
{
    switch (error) {
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
    case ERROR_COMMITMENT_LIMIT:
    case ERROR_NO_SYSTEM_RESOURCES:
        return ErrorCode::out_of_memory;
    case ERROR_PRIVILEGE_NOT_HELD:
        return ErrorCode::permission_denied;
    default:
        return ErrorCode::invalid_argument;
    }
}

// Enables "Lock pages in memory" (SeLockMemoryPrivilege) in the process token. Only
// works if the account holds it; users do not by default.
bool enable_lock_memory_privilege()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_PRIVILEGES privileges{};
    privileges.PrivilegeCount = 1;
    privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool enabled = LookupPrivilegeValueW(nullptr, L"SeLockMemoryPrivilege", &privileges.Privileges[0].Luid)
                   && AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr, nullptr);
    // AdjustTokenPrivileges succeeds without the privilege, and says so here.
    enabled = enabled && GetLastError() != ERROR_NOT_ALL_ASSIGNED;
    CloseHandle(token);
    return enabled;
}

usize find_large_page_size()
{
    const usize size = GetLargePageMinimum();
    return size != 0 && enable_lock_memory_privilege() ? size : 0;
}

}  // namespace

Result<void*> reserve(usize size) noexcept
{
    GE_ASSERT(size > 0);
    void* range = VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS);
    if (range == nullptr) {
        // The size is the only argument: a size larger than the address space is
        // ERROR_INVALID_PARAMETER, which here means the space is too small.
        const DWORD error = GetLastError();
        return unexpected(ErrorCode::out_of_memory, static_cast<i32>(error));
    }
    return range;
}

Result<void> commit(void* address, usize size) noexcept
{
    GE_ASSERT(is_page_multiple(address, size), "commit({}, {}): not whole pages", address, size);
    if (VirtualAlloc(address, size, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
        const DWORD error = GetLastError();
        return unexpected(error_code(error), static_cast<i32>(error));
    }
    return {};
}

void decommit(void* address, usize size) noexcept
{
    GE_ASSERT(is_page_multiple(address, size), "decommit({}, {}): not whole pages", address, size);
    if (!VirtualFree(address, size, MEM_DECOMMIT)) {
        ge::detail::fatal_error("GE: os::decommit failed: the range is not reserved memory\n");
    }
}

void release(void* address, usize size) noexcept
{
    GE_ASSERT(reinterpret_cast<usize>(address) % kReserveGranularity == 0, "release({}): not a reservation", address);
    (void)size;  // Windows frees the whole reservation by its start
    if (!VirtualFree(address, 0, MEM_RELEASE)) {
        ge::detail::fatal_error("GE: os::release failed: the address is not the start of a reservation\n");
    }
}

Result<void> protect(void* address, usize size, PageAccess access) noexcept
{
    GE_ASSERT(is_page_multiple(address, size), "protect({}, {}): not whole pages", address, size);
    const DWORD flags = access == PageAccess::read_write ? PAGE_READWRITE
                        : access == PageAccess::read     ? PAGE_READONLY
                                                         : PAGE_NOACCESS;
    DWORD old_flags = 0;
    if (!VirtualProtect(address, size, flags, &old_flags)) {
        const DWORD error = GetLastError();
        return unexpected(error_code(error), static_cast<i32>(error));
    }
    return {};
}

usize large_page_size() noexcept
{
    static const usize size = find_large_page_size();
    return size;
}

LargePageKind large_page_kind() noexcept
{
    return large_page_size() != 0 ? LargePageKind::locked : LargePageKind::none;
}

Result<void*> allocate_large_pages(usize size) noexcept
{
    const usize large = large_page_size();
    if (large == 0) {
        return unexpected(ErrorCode::unsupported);
    }
    GE_ASSERT(size > 0 && size % large == 0, "allocate_large_pages({}): not a multiple of {}", size, large);
    void* block = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
    if (block == nullptr) {
        const DWORD error = GetLastError();
        return unexpected(error_code(error), static_cast<i32>(error));
    }
    return block;  // large-page allocations are aligned to the large page size
}

}  // namespace ge::os
