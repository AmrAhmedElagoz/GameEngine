// Virtual memory (F5.10).

#include <doctest/doctest.h>

#include <cstring>

#include "ge/base/Compiler.h"
#include "ge/os/VirtualMemory.h"
#include "ge/test/DeathTest.h"

#if defined(_WIN32)
#    include <windows.h>
#else
#    include <setjmp.h>  // NOLINT(modernize-deprecated-headers): POSIX sigsetjmp, not in <csetjmp>
#    include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX sigaction, not in <csignal>
#    include <unistd.h>

#    include <cstdio>
#    include <cstdlib>
#endif

using ge::u8;
using ge::usize;
using ge::os::kPageSize;
using ge::os::kReserveGranularity;
using ge::os::PageAccess;

namespace {

enum class Access : u8 { read, write };

volatile u8 g_sink = 0;

#if defined(_WIN32)

// clang-cl's __try catches a fault inside a function it calls, not one in its own
// block (that needs /EHa), so the access is a call of its own.
GE_NOINLINE void touch(volatile u8* address, Access access)
{
    if (access == Access::read) {
        g_sink = *address;
    } else {
        *address = 1;
    }
}

GE_NOINLINE bool touch_faults(volatile u8* address, Access access)
{
    __try {
        touch(address, access);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                 : EXCEPTION_CONTINUE_SEARCH) {
        return true;
    }
    return false;
}

#else

sigjmp_buf g_jump;

void on_fault(int)
{
    siglongjmp(g_jump, 1);
}

GE_NOINLINE bool touch_faults(volatile u8* address, Access access)
{
    struct sigaction action{};
    action.sa_handler = &on_fault;
    struct sigaction old_segv{};
    struct sigaction old_bus{};
    sigaction(SIGSEGV, &action, &old_segv);
    sigaction(SIGBUS, &action, &old_bus);
    bool faulted = true;
    if (sigsetjmp(g_jump, 1) == 0) {
        if (access == Access::read) {
            g_sink = *address;
        } else {
            *address = 1;
        }
        faulted = false;
    }
    sigaction(SIGSEGV, &old_segv, nullptr);
    sigaction(SIGBUS, &old_bus, nullptr);
    return faulted;
}

// Lines in /proc/self/maps: one per mapping.
usize mapping_count()
{
    FILE* maps = std::fopen("/proc/self/maps", "r");
    if (maps == nullptr) {
        return 0;
    }
    usize lines = 0;
    for (int c = std::fgetc(maps); c != EOF; c = std::fgetc(maps)) {
        lines += c == '\n' ? 1u : 0u;
    }
    std::fclose(maps);
    return lines;
}

#endif

bool faults(void* address, Access access)
{
    return touch_faults(static_cast<volatile u8*>(address), access);
}

bool all_zero(const u8* bytes, usize size)
{
    for (usize i = 0; i < size; ++i) {
        if (bytes[i] != 0) {
            return false;
        }
    }
    return true;
}

}  // namespace

TEST_CASE("virtual memory: page constants")
{
    static_assert(kPageSize == 4096);
    static_assert(kReserveGranularity % kPageSize == 0);
#if defined(_WIN32)
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    CHECK(info.dwPageSize == kPageSize);
    CHECK(info.dwAllocationGranularity == kReserveGranularity);
#else
    CHECK(static_cast<usize>(sysconf(_SC_PAGESIZE)) == kPageSize);
#endif
}

TEST_CASE("virtual memory: committed pages read as zero, keep their contents, and read as zero after decommit")
{
    constexpr usize kReserved = 1024 * usize{1024};
    constexpr usize kCommitted = 64 * usize{1024};
    ge::Result<void*> range = ge::os::reserve(kReserved);
    REQUIRE(range.has_value());
    auto* base = static_cast<u8*>(*range);
    CHECK(reinterpret_cast<usize>(base) % kReserveGranularity == 0);

    REQUIRE(ge::os::commit(base, kCommitted).has_value());
    CHECK(all_zero(base, kCommitted));
    std::memset(base, 0xAB, kCommitted);

    REQUIRE(ge::os::commit(base, kCommitted).has_value());  // again: contents stay
    CHECK(base[0] == 0xAB);
    CHECK(base[kCommitted - 1] == 0xAB);

    ge::os::decommit(base, kCommitted);
    REQUIRE(ge::os::commit(base, kCommitted).has_value());
    CHECK(all_zero(base, kCommitted));

    ge::os::release(base, kReserved);
}

TEST_CASE("virtual memory: reserved, decommitted and protected pages fault")
{
    constexpr usize kSize = 4 * kPageSize;
    ge::Result<void*> range = ge::os::reserve(kSize);
    REQUIRE(range.has_value());
    auto* base = static_cast<u8*>(*range);

    CHECK(faults(base, Access::read));  // reserved only
    REQUIRE(ge::os::commit(base, 2 * kPageSize).has_value());
    CHECK_FALSE(faults(base, Access::write));
    CHECK(faults(base + 2 * kPageSize, Access::read));  // the next page is still a guard

    REQUIRE(ge::os::protect(base, kPageSize, PageAccess::read).has_value());
    CHECK_FALSE(faults(base, Access::read));
    CHECK(faults(base, Access::write));
    REQUIRE(ge::os::protect(base, kPageSize, PageAccess::none).has_value());
    CHECK(faults(base, Access::read));
    REQUIRE(ge::os::protect(base, kPageSize, PageAccess::read_write).has_value());
    CHECK_FALSE(faults(base, Access::write));

    ge::os::decommit(base + kPageSize, kPageSize);
    CHECK(faults(base + kPageSize, Access::read));
    CHECK_FALSE(faults(base, Access::read));

    ge::os::release(base, kSize);
}

TEST_CASE("virtual memory: a large reservation takes no memory, an impossible one fails")
{
    constexpr usize kHuge = usize{64} << 30;  // 64 GB of address space
    ge::Result<void*> range = ge::os::reserve(kHuge);
    REQUIRE(range.has_value());
    ge::os::release(*range, kHuge);

    ge::Result<void*> impossible = ge::os::reserve(usize{1} << 62);
    REQUIRE_FALSE(impossible.has_value());
    CHECK(impossible.error().code == ge::ErrorCode::out_of_memory);
}

TEST_CASE("virtual memory: large pages, if this process can have them")
{
    const usize large = ge::os::large_page_size();
    const ge::os::LargePageKind kind = ge::os::large_page_kind();
    if (large == 0) {
        CHECK(kind == ge::os::LargePageKind::none);
        ge::Result<void*> none = ge::os::allocate_large_pages(2 * usize{1024} * 1024);
        REQUIRE_FALSE(none.has_value());
        CHECK(none.error().code == ge::ErrorCode::unsupported);
        MESSAGE("no large pages for this process");
        return;
    }
#if defined(_WIN32)
    CHECK(kind == ge::os::LargePageKind::locked);
#else
    CHECK(kind == ge::os::LargePageKind::transparent);
#endif
    CHECK(large % kPageSize == 0);
    ge::Result<void*> block = ge::os::allocate_large_pages(2 * large);
    if (!block.has_value()) {
        MESSAGE("large pages refused: no contiguous memory left");  // Windows, after long uptime
        return;
    }
    auto* bytes = static_cast<u8*>(*block);
    CHECK(reinterpret_cast<usize>(bytes) % large == 0);
    bytes[0] = 1;
    bytes[2 * large - 1] = 2;
    CHECK(bytes[0] + bytes[2 * large - 1] == 3);
    ge::os::release(bytes, 2 * large);
}

#if !defined(_WIN32)

TEST_CASE("virtual memory: commits next to each other merge into one mapping")
{
    constexpr usize kPages = 64;
    ge::Result<void*> range = ge::os::reserve(kPages * kPageSize);
    REQUIRE(range.has_value());
    auto* base = static_cast<u8*>(*range);
    const usize before = mapping_count();
    for (usize i = 0; i < kPages / 2; ++i) {
        REQUIRE(ge::os::commit(base + i * kPageSize, kPageSize).has_value());
    }
    // One committed mapping and one reserved one where there was one: not one per page.
    CHECK(mapping_count() <= before + 2);
    ge::os::release(base, kPages * kPageSize);
}

namespace {

// The process's limit on mappings, or 0 if it cannot be read. 65530 by default, but
// often raised: GitHub's Ubuntu runners set 262144.
usize max_map_count()
{
    FILE* file = std::fopen("/proc/sys/vm/max_map_count", "r");
    if (file == nullptr) {
        return 0;
    }
    char text[32] = {};
    const bool read = std::fgets(text, sizeof(text), file) != nullptr;
    std::fclose(file);
    if (!read) {
        return 0;
    }
    char* end = nullptr;
    const unsigned long long limit = std::strtoull(text, &end, 10);
    // Not a number, or something other than the line's end after it.
    if (end == text || (*end != '\n' && *end != '\0')) {
        return 0;
    }
    return static_cast<usize>(limit);
}

// Above this the test would take too long and too much kernel memory.
constexpr usize kMostMappingsToTry = usize{1} << 20;

// Splits a reservation into mappings until Linux refuses, then decommits a page inside
// a mapping, which needs one more split.
[[noreturn]] void decommit_at_map_limit()
{
    // Every second page changes access, so each split adds two mappings at most; the
    // spare pages leave one whole mapping at the end.
    const usize pages = 2 * max_map_count() + 1024;
    ge::Result<void*> range = ge::os::reserve(pages * kPageSize);
    if (!range.has_value()) {
        std::fputs("reserve failed\n", stderr);
        std::abort();
    }
    auto* base = static_cast<u8*>(*range);
    usize page = 0;
    bool refused = false;
    for (; page + 16 < pages; page += 2) {
        ge::Result<void> changed = ge::os::protect(base + page * kPageSize, kPageSize, PageAccess::read);
        if (!changed.has_value()) {
            if (changed.error().code != ge::ErrorCode::out_of_memory) {
                std::fputs("protect failed with the wrong error\n", stderr);
                std::abort();
            }
            std::fputs("protect failed with out_of_memory\n", stderr);
            refused = true;
            break;
        }
    }
    if (!refused) {
        std::fputs("protect never reached vm.max_map_count\n", stderr);
        std::abort();
    }
    // The pages past the last split are one mapping: decommitting one in the middle splits it.
    ge::os::decommit(base + (page + 8) * kPageSize, kPageSize);
    std::fputs("decommit did not stop\n", stderr);
    std::abort();
}

}  // namespace

TEST_CASE("virtual memory: at vm.max_map_count, protect fails and decommit says why it stops")
{
    const usize limit = max_map_count();
    if (limit == 0 || limit > kMostMappingsToTry) {
        MESSAGE("skipped: vm.max_map_count is " << limit);
        return;
    }
    GE_EXPECT_DEATH(decommit_at_map_limit(), "vm.max_map_count");
}

#endif
