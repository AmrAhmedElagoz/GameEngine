// Virtual memory on Linux (F5.10). See ge/os/VirtualMemory.h.
//
//   reserve    mmap(PROT_NONE, MAP_NORESERVE): address space, no memory, no charge
//   commit     mprotect(read-write): pages are taken when first touched
//   decommit   mmap(MAP_FIXED, PROT_NONE) over the range: one call that drops the
//              pages and makes access fault
//   large      transparent huge pages through madvise(MADV_HUGEPAGE), not hugetlbfs,
//              which needs a pool that root sets up

#include "ge/os/VirtualMemory.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "ge/base/Assert.h"

namespace ge::os {
namespace {

constexpr int kReserveFlags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;

[[maybe_unused]] bool is_page_multiple(const void* address, usize size)  // asserts only
{
    return reinterpret_cast<usize>(address) % kPageSize == 0 && size % kPageSize == 0;
}

// decommit() and release() stop on failure. ENOMEM is not a bug in the caller: the
// process has as many mappings as Linux allows, so the message says which limit.
[[noreturn]] void stop(int code, const char* at_map_limit, const char* otherwise)
{
    ge::detail::fatal_error(code == ENOMEM ? at_map_limit : otherwise);
}

// Reads a small sysfs file into buffer; false if it cannot.
bool read_file(const char* path, char* buffer, usize capacity)
{
    const int file = open(path, O_RDONLY | O_CLOEXEC);
    if (file < 0) {
        return false;
    }
    const ssize_t length = read(file, buffer, capacity - 1);
    close(file);
    if (length <= 0) {
        return false;
    }
    buffer[length] = 0;
    return true;
}

// Transparent huge pages are usable if the kernel has them on for "always" or
// "madvise" (the selected value is in brackets).
usize find_large_page_size()
{
    char text[128];
    if (!read_file("/sys/kernel/mm/transparent_hugepage/enabled", text, sizeof(text))
        || (std::strstr(text, "[always]") == nullptr && std::strstr(text, "[madvise]") == nullptr)) {
        return 0;
    }
    if (!read_file("/sys/kernel/mm/transparent_hugepage/hpage_pmd_size", text, sizeof(text))) {
        return 0;
    }
    usize size = 0;
    for (const char* c = text; *c >= '0' && *c <= '9'; ++c) {
        size = size * 10 + static_cast<usize>(*c - '0');
    }
    // A power of two and a multiple of the page size, or it is not usable.
    return size >= kPageSize && (size & (size - 1)) == 0 ? size : 0;
}

}  // namespace

Result<void*> reserve(usize size) noexcept
{
    GE_ASSERT(size > 0);
    void* range = mmap(nullptr, size, PROT_NONE, kReserveFlags, -1, 0);
    if (range == MAP_FAILED) {
        return unexpected(ErrorCode::out_of_memory, errno);
    }
    return range;
}

Result<void> commit(void* address, usize size) noexcept
{
    GE_ASSERT(is_page_multiple(address, size), "commit({}, {}): not whole pages", address, size);
    if (mprotect(address, size, PROT_READ | PROT_WRITE) != 0) {
        const int code = errno;
        return unexpected(code == ENOMEM ? ErrorCode::out_of_memory : ErrorCode::invalid_argument, code);
    }
    return {};
}

void decommit(void* address, usize size) noexcept
{
    GE_ASSERT(is_page_multiple(address, size), "decommit({}, {}): not whole pages", address, size);
    if (mmap(address, size, PROT_NONE, kReserveFlags | MAP_FIXED, -1, 0) == MAP_FAILED) {
        stop(errno,
             "GE: os::decommit failed: the process reached vm.max_map_count, Linux's limit on memory "
             "mappings (65530 by default; raise it with sysctl)\n",
             "GE: os::decommit failed: the range is not reserved memory\n");
    }
}

void release(void* address, usize size) noexcept
{
    GE_ASSERT(reinterpret_cast<usize>(address) % kReserveGranularity == 0, "release({}): not a reservation", address);
    if (munmap(address, size) != 0) {
        stop(errno,
             "GE: os::release failed: the process reached vm.max_map_count, Linux's limit on memory "
             "mappings (65530 by default; raise it with sysctl)\n",
             "GE: os::release failed: the range is not reserved memory\n");
    }
}

Result<void> protect(void* address, usize size, PageAccess access) noexcept
{
    GE_ASSERT(is_page_multiple(address, size), "protect({}, {}): not whole pages", address, size);
    const int flags = access == PageAccess::read_write ? PROT_READ | PROT_WRITE
        : access == PageAccess::read                   ? PROT_READ
                                                       : PROT_NONE;
    if (mprotect(address, size, flags) != 0) {
        const int code = errno;
        return unexpected(code == ENOMEM ? ErrorCode::out_of_memory : ErrorCode::invalid_argument, code);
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
    return large_page_size() != 0 ? LargePageKind::transparent : LargePageKind::none;
}

Result<void*> allocate_large_pages(usize size) noexcept
{
    const usize large = large_page_size();
    if (large == 0) {
        return unexpected(ErrorCode::unsupported);
    }
    GE_ASSERT(size > 0 && size % large == 0, "allocate_large_pages({}): not a multiple of {}", size, large);
    // The kernel uses large pages only for aligned ones: map one large page more and
    // unmap the ends.
    const usize mapped = size + large;
    void* range = mmap(nullptr, mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (range == MAP_FAILED) {
        return unexpected(ErrorCode::out_of_memory, errno);
    }
    const usize start = reinterpret_cast<usize>(range);
    const usize aligned = (start + large - 1) & ~(large - 1);
    if (aligned > start) {
        munmap(range, aligned - start);
    }
    const usize tail = start + mapped - (aligned + size);
    if (tail > 0) {
        munmap(reinterpret_cast<void*>(aligned + size), tail);
    }
    auto* block = reinterpret_cast<void*>(aligned);
    madvise(block, size, MADV_HUGEPAGE);  // a request: without it the block is still usable
    return block;
}

}  // namespace ge::os
