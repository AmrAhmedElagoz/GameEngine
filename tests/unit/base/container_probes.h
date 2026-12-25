#pragma once

// Probes for the container tests (F3): element counting (Tracked) checks that
// every constructed element is destroyed exactly once; a counting policy
// (CountingHeap) checks that every byte comes back and that each free passes the
// size the block was allocated or last grown with (the contract of Allocator.h).
// Each test starts a CountScope and a HeapScope, which check at the end.

#include <doctest/doctest.h>

#include <unordered_map>

#include "ge/base/Allocator.h"
#include "ge/base/Types.h"

namespace ge_test {

using ge::usize;

struct Counts {
    int live = 0;
    int moves = 0;
    int copies = 0;
};
inline Counts g_counts;

struct Tracked {
    int value = 0;

    Tracked(int v = 0) noexcept : value(v) { ++g_counts.live; }
    Tracked(const Tracked& other) noexcept : value(other.value)
    {
        ++g_counts.live;
        ++g_counts.copies;
    }
    Tracked(Tracked&& other) noexcept : value(other.value)
    {
        other.value = -1;
        ++g_counts.live;
        ++g_counts.moves;
    }
    Tracked& operator=(const Tracked& other) noexcept
    {
        value = other.value;
        ++g_counts.copies;
        return *this;
    }
    Tracked& operator=(Tracked&& other) noexcept
    {
        value = other.value;
        other.value = -1;
        ++g_counts.moves;
        return *this;
    }
    ~Tracked()
    {
        value = -2;
        --g_counts.live;
    }
};

// The same element, opted in to trivial relocation.
struct Relocated : Tracked {
    static constexpr bool kTriviallyRelocatable = true;
    using Tracked::Tracked;
};

// Starts each test from zero, and checks at the end that nothing leaked.
struct CountScope {
    CountScope() { g_counts = {}; }
    ~CountScope() { CHECK(g_counts.live == 0); }
};

// A stateless heap policy that counts bytes and blocks, and checks the size
// passed to every free.
struct CountingHeap {
    static inline std::unordered_map<void*, usize>* blocks = nullptr;
    static inline ge::isize bytes = 0;

    [[nodiscard]] void* allocate(usize size, usize align) noexcept
    {
        void* ptr = ge::HeapAlloc<>{}.allocate(size, align);
        (*blocks)[ptr] = size;
        bytes += static_cast<ge::isize>(size);
        return ptr;
    }
    void deallocate(void* ptr, usize size) noexcept
    {
        const auto it = blocks->find(ptr);
        REQUIRE(it != blocks->end());
        CHECK(it->second == size);
        blocks->erase(it);
        bytes -= static_cast<ge::isize>(size);
        ge::HeapAlloc<>{}.deallocate(ptr, size);
    }
    [[nodiscard]] bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept
    {
        CHECK((*blocks)[ptr] == old_size);
        if (!ge::HeapAlloc<>{}.try_grow_in_place(ptr, old_size, new_size)) {
            return false;
        }
        (*blocks)[ptr] = new_size;
        bytes += static_cast<ge::isize>(new_size - old_size);
        return true;
    }
    [[nodiscard]] static constexpr bool can_transfer(const void*) noexcept { return true; }
};

// Installs the counting heap's table; checks at the end that every block came back.
struct HeapScope {
    std::unordered_map<void*, usize> table;
    HeapScope()
    {
        CountingHeap::blocks = &table;
        CountingHeap::bytes = 0;
    }
    ~HeapScope()
    {
        CHECK(table.empty());
        CHECK(CountingHeap::bytes == 0);
        CountingHeap::blocks = nullptr;
    }
};

}  // namespace ge_test
