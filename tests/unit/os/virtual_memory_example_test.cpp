// F5.10: how ge/os/VirtualMemory.h is meant to be used.

#include <doctest/doctest.h>

#include <initializer_list>

#include "ge/base/Assert.h"
#include "ge/os/VirtualMemory.h"

using ge::u8;
using ge::usize;

namespace {

// --- An arena (F2.7): reserve once, commit as it grows -----------------------------

class Arena {
public:
    static constexpr usize kReserved = usize{4} << 30;       // 4 GB of address space
    static constexpr usize kCommitStep = 256 * usize{1024};  // commit in chunks, not pages

    bool create()
    {
        ge::Result<void*> range = ge::os::reserve(kReserved);
        if (!range) {
            return false;
        }
        m_base = static_cast<u8*>(*range);
        return true;
    }

    void* allocate(usize size)
    {
        const usize end = m_used + size;
        if (end > m_committed) {
            const usize grow = (end - m_committed + kCommitStep - 1) / kCommitStep * kCommitStep;
            if (m_committed + grow > kReserved || !ge::os::commit(m_base + m_committed, grow)) {
                return nullptr;  // F2: fatal, out of memory
            }
            m_committed += grow;
        }
        void* block = m_base + m_used;
        m_used = end;
        return block;
    }

    // Keeps the first step's pages, gives the rest back.
    void reset()
    {
        if (m_committed > kCommitStep) {
            ge::os::decommit(m_base + kCommitStep, m_committed - kCommitStep);
            m_committed = kCommitStep;
        }
        m_used = 0;
    }

    void destroy()
    {
        ge::os::release(m_base, kReserved);
        m_base = nullptr;
    }

private:
    u8* m_base = nullptr;
    usize m_used = 0;
    usize m_committed = 0;
};

// --- A guarded block (F2.8): an overrun faults on the next page --------------------

usize guarded_total(usize size)
{
    return ((size + ge::os::kPageSize - 1) / ge::os::kPageSize + 1) * ge::os::kPageSize;
}

void* allocate_guarded(usize size)
{
    const usize pages = (size + ge::os::kPageSize - 1) / ge::os::kPageSize;
    const usize total = (pages + 1) * ge::os::kPageSize;  // + the guard page
    ge::Result<void*> range = ge::os::reserve(total);
    if (!range) {
        return nullptr;
    }
    auto* base = static_cast<u8*>(*range);
    if (!ge::os::commit(base, pages * ge::os::kPageSize)) {  // the guard stays reserved
        ge::os::release(base, total);
        return nullptr;
    }
    // Put the block's end against the guard page, so the first byte too many faults.
    return base + pages * ge::os::kPageSize - size;
}

// --- Large pages: only when the user asked for them (D20) --------------------------

// size must be a multiple of the large page size, which a real pool would round to.
void* allocate_pool(usize size, bool large_pages_setting)
{
    const usize large = ge::os::large_page_size();
    if (large_pages_setting && large != 0 && size % large == 0) {
        ge::Result<void*> pool = ge::os::allocate_large_pages(size);
        if (pool) {
            return *pool;
        }  // no contiguous memory left: fall back to small pages
    }
    ge::Result<void*> range = ge::os::reserve(size);
    if (!range || !ge::os::commit(*range, size)) {
        return nullptr;
    }
    return *range;
}

}  // namespace

TEST_CASE("virtual memory example")
{
    static_assert(ge::os::kReserveGranularity % ge::os::kPageSize == 0);

    Arena arena;
    REQUIRE(arena.create());
    CHECK(arena.allocate(1000) != nullptr);
    arena.reset();
    arena.destroy();

    void* guarded = allocate_guarded(100);
    REQUIRE(guarded != nullptr);
    auto* guarded_base = reinterpret_cast<u8*>(reinterpret_cast<usize>(guarded) / ge::os::kPageSize
                                               * ge::os::kPageSize);
    ge::os::release(guarded_base, guarded_total(100));

    for (const bool large_pages : {false, true}) {
        constexpr usize kPool = 8 * usize{1024} * 1024;
        void* pool = allocate_pool(kPool, large_pages);
        REQUIRE(pool != nullptr);
        ge::os::release(pool, kPool);
    }

    ge::Result<void*> read_only = ge::os::reserve(ge::os::kPageSize);
    REQUIRE(read_only);
    REQUIRE(ge::os::commit(*read_only, ge::os::kPageSize));
    CHECK(ge::os::protect(*read_only, ge::os::kPageSize, ge::os::PageAccess::read));
    ge::os::release(*read_only, ge::os::kPageSize);
}
