#pragma once

// SparseSet<Alloc> (F3.4, D6): a set of u32 ids (entity indices) with O(1)
// insert, erase and lookup, whose ids are kept packed in one array: the storage
// the ECS (phase 3) builds its component pools on.
//
//   ge::SparseSet<> movers;                          // the heap, tag containers
//   ge::Array<Velocity> velocities;                  // a value per id, in the same order
//   if (movers.insert(entity).inserted) { velocities.push_back(v); }
//   velocities[movers.index_of(entity)].dx += 1;
//   const ge::u32 slot = movers.erase(entity);       // the last id moved into slot:
//   if (slot != movers.kNotFound) {                  // do the same to the values
//       velocities.erase_unordered(slot);
//   }
//   for (const ge::u32 id : movers.ids()) { ... }    // packed, in dense order
//
// - Two parts: the dense array of ids, and a sparse index from id to dense
//   position. The index is paged (kPageSize ids per page) and a page is
//   allocated the first time an id in it is inserted, so a set of a few large ids
//   costs a few pages, not an index as large as the largest id. Lookups read the
//   page table, the page, and nothing else. A page is 1024 ids, 4 KB (one OS
//   page): measured against 2048 and 4096, it makes a scattered set (one id in 16)
//   insert 1.8x faster, and a half-full one 6 % slower (2026-12-25). The page table
//   is 8 bytes per 1024 ids up to the largest id.
// - erase moves the last id into the erased one's place and returns that place,
//   so a parallel array follows with erase_unordered (or a move and a pop).
//   The dense order is insertion order until the first erase, then unspecified.
// - Ids are any u32 but kNotFound (~0u), which means "no id".
// - Move-only; clone() copies. Never allocates while empty. The policy may be
//   stateless or a reference (AllocatorRef, StackAlloc), not one with an inline
//   buffer: the set takes three kinds of block from it. Every block goes through
//   it, so tags count it.
// - Checked in Debug and Development (GE_CONTAINER_CHECK_, Span.h): the reserved
//   id, and indices into ids(). Running out of memory is fatal (D20).
// - Its own storage, not Array<u32>: Array.h is 48.5 to 49 ms of front end on its
//   own, at plan 2.2's 50 ms budget.

#include <cstring>
#include <type_traits>

#include "ge/base/Allocator.h"
#include "ge/base/Compiler.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Relocate.h"
#include "ge/base/Span.h"
#include "ge/base/Types.h"
#include "ge/base/Utility.h"

namespace ge {

template <Allocator Alloc = HeapAlloc<MemoryTag::containers>>
    requires(!requires { Alloc::kInlineBytes; })
class SparseSet {
public:
    static constexpr u32 kNotFound = ~u32{0};
    static constexpr u32 kPageBits = 10;
    static constexpr u32 kPageSize = u32{1} << kPageBits;  // ids per index page (4 KB)
    static constexpr bool kTriviallyRelocatable = TriviallyRelocatable<Alloc>;

    // What insert returns: the id's dense index, and whether this call added it.
    struct Inserted {
        u32 index;
        bool inserted;
    };

    SparseSet() noexcept = default;
    explicit SparseSet(Alloc alloc) noexcept : m_alloc(ge::move(alloc)) {}

    SparseSet(const SparseSet&) = delete;
    SparseSet& operator=(const SparseSet&) = delete;

    SparseSet(SparseSet&& other) noexcept : m_alloc(ge::move(other.m_alloc)) { take(other); }
    SparseSet& operator=(SparseSet&& other) noexcept
    {
        if (this != &other) {
            release();
            m_alloc = ge::move(other.m_alloc);
            take(other);
        }
        return *this;
    }

    ~SparseSet() { release(); }

    // A copy of the ids, in the same dense order, and of the policy. Allocates.
    [[nodiscard]] SparseSet clone() const noexcept
    {
        Alloc alloc = m_alloc;
        SparseSet copy(ge::move(alloc));
        copy.reserve(m_size);
        for (u32 i = 0; i < m_size; ++i) {
            copy.insert(m_dense[i]);
        }
        return copy;
    }

    // --- Access -----------------------------------------------------------------------

    [[nodiscard]] u32 size() const noexcept { return m_size; }
    [[nodiscard]] bool empty() const noexcept { return m_size == 0; }

    [[nodiscard]] bool contains(u32 id) const noexcept { return index_of(id) != kNotFound; }

    // id's position in ids(), or kNotFound.
    [[nodiscard]] u32 index_of(u32 id) const noexcept
    {
        const u32 page = id >> kPageBits;
        if (page >= m_page_count || m_pages[page] == nullptr) {
            return kNotFound;
        }
        return m_pages[page][id & (kPageSize - 1)];
    }

    // The ids, packed; erase reorders them.
    [[nodiscard]] Span<const u32> ids() const noexcept { return {m_dense, m_size}; }
    [[nodiscard]] const u32* begin() const noexcept { return m_dense; }
    [[nodiscard]] const u32* end() const noexcept { return m_dense + m_size; }
    [[nodiscard]] u32 operator[](u32 index) const noexcept
    {
        GE_CONTAINER_CHECK_(index < m_size, "SparseSet index {} out of range (size {})", index, m_size);
        return m_dense[index];
    }

    [[nodiscard]] Alloc& allocator() noexcept { return m_alloc; }
    [[nodiscard]] const Alloc& allocator() const noexcept { return m_alloc; }

    // --- Changing ---------------------------------------------------------------------

    // Adds id at the end of ids(), unless it is there.
    Inserted insert(u32 id) noexcept
    {
        GE_CONTAINER_CHECK_(id != kNotFound, "SparseSet: id {} is reserved (kNotFound)", id);
        u32* slot = index_slot(id);
        if (*slot != kNotFound) {
            return {*slot, false};
        }
        if (GE_UNLIKELY(m_size == m_capacity)) {
            grow_dense(m_size + 1);
        }
        m_dense[m_size] = id;
        *slot = m_size;
        return {m_size++, true};
    }

    // Removes id: the last id moves into its place. Returns that place (id's old
    // index), so a parallel array can do the same; kNotFound if id was not there.
    u32 erase(u32 id) noexcept
    {
        const u32 page = id >> kPageBits;
        if (page >= m_page_count || m_pages[page] == nullptr) {
            return kNotFound;
        }
        u32& slot = m_pages[page][id & (kPageSize - 1)];
        const u32 index = slot;
        if (index == kNotFound) {
            return kNotFound;
        }
        const u32 last = m_dense[--m_size];
        m_dense[index] = last;
        m_pages[last >> kPageBits][last & (kPageSize - 1)] = index;
        slot = kNotFound;  // after the line above: last may be id itself
        return index;
    }

    // Removes every id (O(size)); keeps the memory.
    void clear() noexcept
    {
        for (u32 i = 0; i < m_size; ++i) {
            const u32 id = m_dense[i];
            m_pages[id >> kPageBits][id & (kPageSize - 1)] = kNotFound;
        }
        m_size = 0;
    }

    // Makes room in ids() for count ids in total (the index grows as ids come).
    void reserve(u32 count) noexcept
    {
        if (count > m_capacity) {
            grow_dense(count);
        }
    }

    void swap(SparseSet& other) noexcept
    {
        SparseSet tmp(ge::move(other));
        other = ge::move(*this);
        *this = ge::move(tmp);
    }

private:
    static constexpr u32 kFirstCapacity = GE_CACHE_LINE / sizeof(u32);

    // The index entry for id, with its page allocated (to kNotFound) if needed.
    [[nodiscard]] u32* index_slot(u32 id) noexcept
    {
        const u32 page = id >> kPageBits;
        if (GE_UNLIKELY(page >= m_page_count || m_pages[page] == nullptr)) {
            add_page(page);
        }
        return &m_pages[page][id & (kPageSize - 1)];
    }

    // Not inlined: the callers' fast paths stay small.
    GE_NOINLINE void add_page(u32 page) noexcept
    {
        if (page >= m_page_count) {
            // The page table holds a pointer per page, grown to cover page.
            u32 count = m_page_count == 0 ? 8 : m_page_count;
            while (count <= page) {
                count = count * 2 > count ? count * 2 : page + 1;
            }
            auto** table = static_cast<u32**>(m_alloc.allocate(count * sizeof(u32*), alignof(u32*)));
            for (u32 i = 0; i < m_page_count; ++i) {
                table[i] = m_pages[i];
            }
            for (u32 i = m_page_count; i < count; ++i) {
                table[i] = nullptr;
            }
            if (m_pages != nullptr) {
                m_alloc.deallocate(static_cast<void*>(m_pages), m_page_count * sizeof(u32*));
            }
            m_pages = table;
            m_page_count = count;
        }
        auto* entries = static_cast<u32*>(m_alloc.allocate(kPageSize * sizeof(u32), alignof(u32)));
        std::memset(entries, 0xff, kPageSize * sizeof(u32));  // every entry kNotFound
        m_pages[page] = entries;
    }

    // Grows the dense array to at least count ids: doubles, in place if the policy can.
    GE_NOINLINE void grow_dense(u32 count) noexcept
    {
        u32 capacity = m_capacity == 0 ? kFirstCapacity : m_capacity * 2 > m_capacity ? m_capacity * 2 : kNotFound;
        capacity = capacity > count ? capacity : count;
        if (m_dense != nullptr
            && m_alloc.try_grow_in_place(m_dense, m_capacity * sizeof(u32), usize{capacity} * sizeof(u32))) {
            m_capacity = capacity;
            return;
        }
        auto* dense = static_cast<u32*>(m_alloc.allocate(usize{capacity} * sizeof(u32), alignof(u32)));
        if (m_size != 0) {
            std::memcpy(dense, m_dense, m_size * sizeof(u32));
        }
        if (m_dense != nullptr) {
            m_alloc.deallocate(m_dense, m_capacity * sizeof(u32));
        }
        m_dense = dense;
        m_capacity = capacity;
    }

    // Takes other's storage; this set is empty and already has other's policy.
    void take(SparseSet& other) noexcept
    {
        m_dense = other.m_dense;
        m_size = other.m_size;
        m_capacity = other.m_capacity;
        m_pages = other.m_pages;
        m_page_count = other.m_page_count;
        other.m_dense = nullptr;
        other.m_size = 0;
        other.m_capacity = 0;
        other.m_pages = nullptr;
        other.m_page_count = 0;
    }

    // Frees everything; the set is empty after.
    void release() noexcept
    {
        for (u32 i = 0; i < m_page_count; ++i) {
            if (m_pages[i] != nullptr) {
                m_alloc.deallocate(m_pages[i], kPageSize * sizeof(u32));
            }
        }
        if (m_pages != nullptr) {
            m_alloc.deallocate(static_cast<void*>(m_pages), m_page_count * sizeof(u32*));
        }
        if (m_dense != nullptr) {
            m_alloc.deallocate(m_dense, m_capacity * sizeof(u32));
        }
        m_dense = nullptr;
        m_size = 0;
        m_capacity = 0;
        m_pages = nullptr;
        m_page_count = 0;
    }

    u32* m_dense = nullptr;  // the ids, packed
    u32 m_size = 0;
    u32 m_capacity = 0;
    u32** m_pages = nullptr;  // the index's page table; a null entry: no page yet
    u32 m_page_count = 0;
    GE_NO_UNIQUE_ADDRESS Alloc m_alloc;
};

}  // namespace ge
