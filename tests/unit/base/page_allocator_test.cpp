// The page-allocator hook (ge/base/PageAllocator.h, F2.7): base's page_* calls go
// through the hook os installs, reservations are counted, and misuse is asserted.
// A fake hook stands in for os: it records the calls and hands out made-up
// addresses, which nothing touches.

#include <doctest/doctest.h>

#include "ge/base/PageAllocator.h"
#include "ge/test/DeathTest.h"

using ge::ErrorCode;
using ge::PageAccess;
using ge::Result;
using ge::usize;

namespace {

struct Calls {
    int reserve = 0;
    int commit = 0;
    int decommit = 0;
    int release = 0;
    int protect = 0;
    int large = 0;
    usize last_size = 0;
    void* last_address = nullptr;
    PageAccess last_access = PageAccess::read_write;
    bool fail_reserve = false;
    usize next = 0x100000;
};
Calls g_calls;

Result<void*> fake_reserve(usize size) noexcept
{
    ++g_calls.reserve;
    g_calls.last_size = size;
    if (g_calls.fail_reserve) {
        return ge::unexpected(ErrorCode::out_of_memory);
    }
    void* address = reinterpret_cast<void*>(g_calls.next);
    g_calls.next += size;
    return address;
}

Result<void> fake_commit(void* address, usize size) noexcept
{
    ++g_calls.commit;
    g_calls.last_address = address;
    g_calls.last_size = size;
    return {};
}

void fake_decommit(void* address, usize size) noexcept
{
    ++g_calls.decommit;
    g_calls.last_address = address;
    g_calls.last_size = size;
}

void fake_release(void* address, usize size) noexcept
{
    ++g_calls.release;
    g_calls.last_address = address;
    g_calls.last_size = size;
}

Result<void> fake_protect(void* address, usize size, PageAccess access) noexcept
{
    ++g_calls.protect;
    g_calls.last_address = address;
    g_calls.last_size = size;
    g_calls.last_access = access;
    return {};
}

Result<void*> fake_large(usize size) noexcept
{
    ++g_calls.large;
    g_calls.last_size = size;
    return reinterpret_cast<void*>(usize{0x40000000});
}

ge::PageAllocatorHooks fake_hooks(usize large_page_size = 0)
{
    return {
        .reserve = &fake_reserve,
        .commit = &fake_commit,
        .decommit = &fake_decommit,
        .release = &fake_release,
        .protect = &fake_protect,
        .allocate_large_pages = &fake_large,
        .reserve_granularity = 64 * usize{1024},
        .large_page_size = large_page_size,
    };
}

// Installs the fake for one test case, and takes it out again.
struct FakeInstalled {
    explicit FakeInstalled(usize large_page_size = 0)
    {
        g_calls = Calls{};
        ge::install_page_allocator(fake_hooks(large_page_size));
    }
    ~FakeInstalled() { ge::uninstall_page_allocator(); }
    FakeInstalled(const FakeInstalled&) = delete;
    FakeInstalled& operator=(const FakeInstalled&) = delete;
};

}  // namespace

TEST_CASE("page_* calls go through the installed hook, and reservations are counted")
{
    REQUIRE_FALSE(ge::page_allocator_installed());  // base's tests never start os
    {
        const FakeInstalled fake;
        CHECK(ge::page_allocator_installed());
        CHECK(ge::page_reserve_granularity() == 64 * usize{1024});
        CHECK(ge::large_page_size() == 0);

        const Result<void*> range = ge::page_reserve(usize{1} << 20);
        REQUIRE(range.has_value());
        CHECK(g_calls.reserve == 1);
        CHECK(g_calls.last_size == usize{1} << 20);
        CHECK(ge::page_reservation_stats().count == 1);
        CHECK(ge::page_reservation_stats().bytes == ge::i64{1} << 20);

        CHECK(ge::page_commit(*range, 8 * ge::kPageSize).has_value());
        CHECK(g_calls.commit == 1);
        CHECK(g_calls.last_address == *range);
        CHECK(g_calls.last_size == 8 * ge::kPageSize);

        CHECK(ge::page_protect(*range, ge::kPageSize, PageAccess::none).has_value());
        CHECK(g_calls.protect == 1);
        CHECK(g_calls.last_access == PageAccess::none);

        ge::page_decommit(*range, 8 * ge::kPageSize);
        CHECK(g_calls.decommit == 1);

        ge::page_release(*range, usize{1} << 20);
        CHECK(g_calls.release == 1);
        CHECK(g_calls.last_address == *range);
        CHECK(ge::page_reservation_stats().count == 0);
        CHECK(ge::page_reservation_stats().bytes == 0);
    }
    CHECK_FALSE(ge::page_allocator_installed());
}

TEST_CASE("a failed reserve counts nothing and passes the error on")
{
    const FakeInstalled fake;
    g_calls.fail_reserve = true;
    const Result<void*> range = ge::page_reserve(ge::kPageSize);
    REQUIRE_FALSE(range.has_value());
    CHECK(range.error().code == ErrorCode::out_of_memory);
    CHECK(ge::page_reservation_stats().count == 0);
}

TEST_CASE("large pages: unsupported without a large page size, counted like a reserve with one")
{
    {
        const FakeInstalled fake;  // large_page_size 0
        const Result<void*> none = ge::page_allocate_large(usize{2} << 20);
        REQUIRE_FALSE(none.has_value());
        CHECK(none.error().code == ErrorCode::unsupported);
        CHECK(g_calls.large == 0);  // the hook is not asked
    }
    {
        const FakeInstalled fake(usize{2} << 20);
        CHECK(ge::large_page_size() == usize{2} << 20);
        const Result<void*> range = ge::page_allocate_large(usize{4} << 20);
        REQUIRE(range.has_value());
        CHECK(g_calls.large == 1);
        CHECK(ge::page_reservation_stats().count == 1);
        ge::page_release(*range, usize{4} << 20);
        CHECK(ge::page_reservation_stats().count == 0);
    }
}

TEST_CASE("the hook can be installed again after it was uninstalled")
{
    for (int round = 0; round < 2; ++round) {
        const FakeInstalled fake;
        const Result<void*> range = ge::page_reserve(ge::kPageSize);
        REQUIRE(range.has_value());
        ge::page_release(*range, ge::kPageSize);
    }
    CHECK_FALSE(ge::page_allocator_installed());
}

#if GE_ENABLE_ASSERTS

TEST_CASE("misuse of the page allocator is asserted")
{
    GE_EXPECT_DEATH(static_cast<void>(ge::page_reserve(ge::kPageSize)), "no page allocator is installed");
    GE_EXPECT_DEATH(ge::uninstall_page_allocator(), "none is installed");

    ge::PageAllocatorHooks missing = fake_hooks();
    missing.protect = nullptr;
    GE_EXPECT_DEATH(ge::install_page_allocator(missing), "every function must be set");

    ge::PageAllocatorHooks odd = fake_hooks();
    odd.reserve_granularity = 3 * ge::kPageSize;
    GE_EXPECT_DEATH(ge::install_page_allocator(odd), "reserve granularity");

    const FakeInstalled fake;
    GE_EXPECT_DEATH(ge::install_page_allocator(fake_hooks()), "installed already");

    // A reservation still alive when the hook goes away (in the child only; the
    // parent's reservation would outlive its FakeInstalled).
    GE_EXPECT_DEATH(
        {
            static_cast<void>(ge::page_reserve(ge::kPageSize));
            ge::uninstall_page_allocator();
        },
        "1 reservations (4096 bytes) are still alive");
}

#else

TEST_CASE("without asserts, a reserve before the hook is installed fails with unsupported")
{
    const Result<void*> range = ge::page_reserve(ge::kPageSize);
    REQUIRE_FALSE(range.has_value());
    CHECK(range.error().code == ErrorCode::unsupported);
    CHECK(ge::page_reservation_stats().count == 0);
}

#endif
