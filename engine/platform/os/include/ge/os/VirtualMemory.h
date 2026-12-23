#pragma once

// Virtual memory (F5.10; D20).
//
// Address space first, memory later: reserve a large range once, then commit pages
// as they are needed. For allocators (F2.7 arenas, F2.8 guard pages) and fiber
// stacks; other code allocates through base. base reaches these through its
// page-allocator hook, which os::initialize() installs (F5.1) before any arena exists.
//
//   ge::Result<void*> range = ge::os::reserve(1024 * 1024 * 1024);     // 1 GB, no memory yet
//   if (!range) { ... }
//   ge::Result<void> ready = ge::os::commit(*range, 64 * 1024);         // the first 64 KB
//   ...
//   ge::os::release(*range, 1024 * 1024 * 1024);
//
// Rules
//   - Addresses and sizes are multiples of kPageSize; a reserve's size is rounded up
//     to kReserveGranularity. release() takes exactly what reserve() returned and was
//     asked for, never part of a range.
//   - Committed pages read as zero the first time, and again after decommit().
//   - Pages that are reserved but not committed, decommitted, or protected with
//     PageAccess::none fault on any access: that is what a guard page is.
//   - All of it is thread-safe, and each call is a system call: commit in chunks, not
//     page by page.
//
// Linux overcommits: commit() only grants access, memory is taken when a page is
// first touched, and running out kills the process instead of failing commit().
// Windows charges committed pages at commit(), which then fails with out_of_memory.
// Linux also caps the number of mappings per process (vm.max_map_count, 65530 by
// default): every change of access in the middle of a range splits a mapping, and
// neighbors with the same access merge again. At the cap, commit() and protect() fail
// with out_of_memory, and decommit() stops the program with a message that names
// vm.max_map_count.

#include "ge/base/Result.h"
#include "ge/base/Types.h"
#include "ge/os/api.h"

namespace ge::os {

// x86-64 only (D10), so both are known at compile time.
inline constexpr usize kPageSize = 4096;
#if defined(_WIN32)
inline constexpr usize kReserveGranularity = 64 * usize{1024};  // VirtualAlloc's steps
#else
inline constexpr usize kReserveGranularity = kPageSize;
#endif

enum class PageAccess : u8 {
    none,  // any access faults
    read,
    read_write,  // what commit() gives
};

// Reserves size bytes of address space, no memory, no access. The start is a
// multiple of kReserveGranularity. Fails with out_of_memory when the address space is
// used up.
GE_OS_API Result<void*> reserve(usize size) noexcept;

// Gives the pages read and write access, backed by memory (see Linux above).
// Committing pages that are committed already leaves their contents alone.
GE_OS_API Result<void> commit(void* address, usize size) noexcept;

// Returns the pages' memory to the OS. They stay reserved, with no access, and read
// as zero once committed again. A failure stops the program, in every configuration.
GE_OS_API void decommit(void* address, usize size) noexcept;

// Frees a whole reservation. address and size are what reserve() returned and was
// asked for. A failure stops the program, in every configuration.
GE_OS_API void release(void* address, usize size) noexcept;

// Changes the access of committed pages.
GE_OS_API Result<void> protect(void* address, usize size, PageAccess access) noexcept;

// --- Large pages (D20: a runtime opt-in, off by default and in every benchmark) -----

enum class LargePageKind : u8 {
    none,         // this process cannot use large pages
    locked,       // Windows: locked in memory, never paged out
    transparent,  // Linux: transparent huge pages, a request to the kernel
};

// What large pages this process gets, for the startup log (F5.1). Asks the OS once
// and keeps the answer, like large_page_size().
GE_OS_API LargePageKind large_page_kind() noexcept;

// The large page size this process can use, or 0 if it cannot. 2 MB on most machines.
// Asks the OS once and keeps the answer.
//   - Windows: needs the "Lock pages in memory" privilege, which users do not have by
//     default; os enables it in the process token if the account holds it.
//   - Linux: transparent huge pages, if the kernel has them on for "madvise" or
//     "always" (/sys/kernel/mm/transparent_hugepage/enabled); no setup needed.
GE_OS_API usize large_page_size() noexcept;

// Reserves and commits size bytes (a multiple of large_page_size()) in large pages,
// read-write. The start is a multiple of large_page_size(). Release it with
// release(); decommit() and protect() do not apply. Fails with unsupported if
// large_page_size() is 0.
//   - Windows: the pages are locked in memory and never paged out. Fails with
//     out_of_memory when no contiguous physical memory is left, which gets likelier
//     the longer the machine has run.
//   - Linux: a request, not a promise: the kernel backs what it can with large pages
//     and the rest with small ones, and it can split them later.
GE_OS_API Result<void*> allocate_large_pages(usize size) noexcept;

}  // namespace ge::os
