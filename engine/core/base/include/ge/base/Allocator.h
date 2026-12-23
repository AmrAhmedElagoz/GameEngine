#pragma once

// Allocator policies (F2.1, D7). Reviewed by stream C, which builds F3 on it.
//
// Containers take their allocator as a template parameter, Array<T, Alloc =
// HeapAlloc<>>, and store it with GE_NO_UNIQUE_ADDRESS, so a stateless policy
// takes no space and inlines fully: a frame allocation is a few instructions,
// not a virtual call. IAllocator / AllocatorRef keep runtime choice available.
//
// --- The policy contract (concept ge::Allocator) -------------------------------
//
//   void* allocate(usize size, usize align) noexcept
//       size > 0; align a power of two. Never returns null: running out of
//       memory (or of a fixed buffer) is fatal (D20), so containers need no
//       null checks.
//   void deallocate(void* ptr, usize size) noexcept
//       size is the size the block was allocated (or last grown) with. Passing
//       it lets pool and stack allocators work without headers, and lets the
//       heap free faster (mi_free_sized).
//   bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept
//       Grows the block without moving it, or returns false and changes
//       nothing; the container then allocates, moves and frees. A bump
//       allocator grows only its current last block, checked by address, so a
//       pointer from another arena, e.g. after a fiber moved to another thread,
//       returns false (D7).
//   bool can_transfer(const void* ptr) const noexcept
//       Whether a block this allocator handed out can be freed by a move-
//       constructed copy of the allocator. Containers ask it on move: true (the
//       heap, every stateless policy) means steal the pointer; false (a block
//       inside InlineAlloc's or FixedAlloc's own buffer) means move the
//       elements into storage from the new allocator. Not in the plan's
//       contract; added so containers can move without knowing the policy.
//   static constexpr usize kInlineBytes                         (optional)
//       Only on the policies with an inline buffer (InlineAlloc, FixedAlloc):
//       the buffer's size. A growing container detects it with requires and
//       takes the whole buffer on its first allocation, so it never grows
//       inside the buffer. Doubling would fail there: past the buffer
//       try_grow_in_place returns false, and while the block is in use the next
//       allocate goes to the fallback (InlineAlloc) or is fatal (FixedAlloc).
//
// Copying or moving a policy object never copies an inline buffer's contents:
// a copy starts empty. Containers move their elements themselves.
//
// | Policy                      | State           | Notes                                          |
// | HeapAlloc<Tag>              | none            | mimalloc (D20), counted against Tag (F2.2)     |
// | InlineAlloc<Bytes, Align>   | inline buffer   | one block inline, then the heap; moving a      |
// |                             |                 | container that uses it is O(n) and invalidates |
// |                             |                 | pointers                                       |
// | FixedAlloc<Bytes, Align>    | inline buffer   | one block inline; exceeding it is fatal        |
// | FrameAlloc                  | none            | this thread's frame arena (F2.4); free is a    |
// |                             |                 | no-op, memory lives until the frame ends       |
// | AllocatorRef                | IAllocator*     | runtime choice: one virtual call per operation |

#include <cstddef>
#include <type_traits>

#include "ge/base/Assert.h"
#include "ge/base/Bits.h"
#include "ge/base/Compiler.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Types.h"
#include "ge/base/Utility.h"
#include "ge/base/api.h"

namespace ge {

template <class A>
concept Allocator = std::is_nothrow_move_constructible_v<A>
    && requires(A& a, const A& ca, void* ptr, const void* cptr, usize n) {
           requires std::is_same_v<decltype(a.allocate(n, n)), void*>;
           requires noexcept(a.allocate(n, n));
           requires noexcept(a.deallocate(ptr, n));
           requires std::is_same_v<decltype(a.try_grow_in_place(ptr, n, n)), bool>;
           requires noexcept(a.try_grow_in_place(ptr, n, n));
           requires std::is_same_v<decltype(ca.can_transfer(cptr)), bool>;
           requires noexcept(ca.can_transfer(cptr));
       };

namespace detail {

// The engine heap behind HeapAlloc. Counts each block against tag (F2.2).
[[nodiscard]] GE_BASE_API void* heap_allocate(usize size, usize align, MemoryTag tag) noexcept;
GE_BASE_API void heap_deallocate(void* ptr, usize size, MemoryTag tag) noexcept;
[[nodiscard]] GE_BASE_API bool heap_try_grow(void* ptr, usize old_size, usize new_size, MemoryTag tag) noexcept;

// Out of memory, or a fixed buffer exceeded: reports and stops, in every
// configuration (D20), through fatal_error (Assert.h).
[[noreturn]] GE_COLD GE_NOINLINE GE_BASE_API void allocation_failed(const char* allocator, usize size,
                                                                    usize align) noexcept;

// The frame arena of the calling thread (F2.4). Declared only: FrameAlloc
// links once F2.4 lands.
[[nodiscard]] GE_BASE_API void* frame_allocate(usize size, usize align) noexcept;
[[nodiscard]] GE_BASE_API bool frame_try_grow(void* ptr, usize old_size, usize new_size) noexcept;

}  // namespace detail

// --- The C-style heap ----------------------------------------------------------------
//
// malloc, calloc, realloc and free over the engine heap, for C libraries that free
// without a size: SDL, through SDL_SetMemoryFunctions (F5.1). Engine code uses
// HeapAlloc or the containers instead, which pass the size and need no lookup.
//
// Each block is counted against tag (F2.2) by its usable size, which the allocator
// keeps (mi_usable_size; malloc_usable_size or _msize in sanitizer builds). So a block
// needs no header, the free counts exactly what the allocation counted, and the tag's
// bytes are a little above what was asked for. Give the same tag for a block's whole
// life: a library's wrappers fix it (SDL: MemoryTag::platform).
//
// Blocks are aligned to alignof(std::max_align_t) (16). A size of 0 is taken as 1,
// so neither heap_malloc nor heap_realloc returns null for it, and heap_realloc never
// frees. heap_free(nullptr) does nothing. Out of memory is fatal (D20), as everywhere
// in the engine; the one null result is heap_calloc with count * size overflowing.
// Any thread, with or without an engine context.
[[nodiscard]] GE_BASE_API void* heap_malloc(usize size, MemoryTag tag) noexcept;
[[nodiscard]] GE_BASE_API void* heap_calloc(usize count, usize size, MemoryTag tag) noexcept;
[[nodiscard]] GE_BASE_API void* heap_realloc(void* ptr, usize size, MemoryTag tag) noexcept;
GE_BASE_API void heap_free(void* ptr, MemoryTag tag) noexcept;

// --- HeapAlloc ------------------------------------------------------------------------

template <MemoryTag Tag = MemoryTag::unknown>
struct HeapAlloc {
    static_assert(Tag < MemoryTag::count, "MemoryTag::count is not a tag");

    [[nodiscard]] GE_FORCEINLINE void* allocate(usize size, usize align) noexcept
    {
        return detail::heap_allocate(size, align, Tag);
    }
    GE_FORCEINLINE void deallocate(void* ptr, usize size) noexcept { detail::heap_deallocate(ptr, size, Tag); }
    [[nodiscard]] GE_FORCEINLINE bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept
    {
        return detail::heap_try_grow(ptr, old_size, new_size, Tag);
    }
    [[nodiscard]] static constexpr bool can_transfer(const void*) noexcept { return true; }
};

// --- InlineAlloc / FixedAlloc ------------------------------------------------------
// One block of up to Bytes inside the allocator object. InlineAlloc falls back
// to Fallback (a stateless policy) for anything that doesn't fit or while the
// inline block is in use; FixedAlloc stops (allocation_failed).

namespace detail {

template <usize Bytes, usize Align>
class InlineBlock {
    static_assert(Bytes > 0, "an inline block needs at least one byte");
    static_assert(has_single_bit(Align), "alignment must be a power of two");

public:
    constexpr InlineBlock() noexcept = default;
    // A copy starts empty: the buffer belongs to this object. So assignment
    // copies nothing, and has no self-assignment case to handle.
    constexpr InlineBlock(const InlineBlock&) noexcept {}
    // NOLINTNEXTLINE(bugprone-unhandled-self-assignment): copies nothing on purpose, see above
    constexpr InlineBlock& operator=(const InlineBlock&) noexcept { return *this; }

    [[nodiscard]] GE_FORCEINLINE bool fits(usize size, usize align) const noexcept
    {
        return !m_in_use && size <= Bytes && align <= Align;
    }
    [[nodiscard]] GE_FORCEINLINE void* take() noexcept
    {
        m_in_use = true;
        return m_buffer;
    }
    [[nodiscard]] GE_FORCEINLINE bool owns(const void* ptr) const noexcept { return ptr == m_buffer; }
    GE_FORCEINLINE void release() noexcept { m_in_use = false; }

private:
    alignas(Align) unsigned char m_buffer[Bytes];  // not initialized
    bool m_in_use = false;
};

}  // namespace detail

template <usize Bytes, usize Align = alignof(std::max_align_t), class Fallback = HeapAlloc<>>
class InlineAlloc {
    static_assert(std::is_empty_v<Fallback>, "InlineAlloc's fallback must be a stateless policy");

public:
    static constexpr usize kInlineBytes = Bytes;

    [[nodiscard]] GE_FORCEINLINE void* allocate(usize size, usize align) noexcept
    {
        if (m_block.fits(size, align)) {
            return m_block.take();
        }
        return Fallback{}.allocate(size, align);
    }
    GE_FORCEINLINE void deallocate(void* ptr, usize size) noexcept
    {
        if (m_block.owns(ptr)) {
            m_block.release();
        } else {
            Fallback{}.deallocate(ptr, size);
        }
    }
    [[nodiscard]] GE_FORCEINLINE bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept
    {
        if (m_block.owns(ptr)) {
            return new_size <= Bytes;
        }
        return Fallback{}.try_grow_in_place(ptr, old_size, new_size);
    }
    [[nodiscard]] GE_FORCEINLINE bool can_transfer(const void* ptr) const noexcept { return !m_block.owns(ptr); }

private:
    detail::InlineBlock<Bytes, Align> m_block;
};

template <usize Bytes, usize Align = alignof(std::max_align_t)>
class FixedAlloc {
public:
    static constexpr usize kInlineBytes = Bytes;

    [[nodiscard]] GE_FORCEINLINE void* allocate(usize size, usize align) noexcept
    {
        if (GE_UNLIKELY(!m_block.fits(size, align))) {
            detail::allocation_failed("FixedAlloc", size, align);
        }
        return m_block.take();
    }
    GE_FORCEINLINE void deallocate(void* ptr, usize) noexcept
    {
        GE_ASSERT(m_block.owns(ptr), "FixedAlloc: freeing a block it does not own");
        m_block.release();
    }
    [[nodiscard]] GE_FORCEINLINE bool try_grow_in_place(void* ptr, usize, usize new_size) noexcept
    {
        return m_block.owns(ptr) && new_size <= Bytes;
    }
    [[nodiscard]] static constexpr bool can_transfer(const void*) noexcept { return false; }

private:
    detail::InlineBlock<Bytes, Align> m_block;
};

// --- FrameAlloc ----------------------------------------------------------------------
// The calling thread's frame arena (F2.4): N-buffered, reset when its frame
// ends. Interface only until F2.4: the inline path must meet the 2 ns budget,
// and how it reaches the thread's arena follows the F1.6 accessor rule. Debug
// builds tag blocks with the frame index and assert on use after the frame.

struct FrameAlloc {
    [[nodiscard]] GE_FORCEINLINE void* allocate(usize size, usize align) noexcept
    {
        return detail::frame_allocate(size, align);
    }
    GE_FORCEINLINE void deallocate(void*, usize) noexcept {}
    [[nodiscard]] GE_FORCEINLINE bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept
    {
        return detail::frame_try_grow(ptr, old_size, new_size);
    }
    [[nodiscard]] static constexpr bool can_transfer(const void*) noexcept { return true; }
};

// --- Runtime choice -------------------------------------------------------------
// The same contract behind a virtual interface. Not deleted through this type.

class IAllocator {
public:
    [[nodiscard]] virtual void* allocate(usize size, usize align) noexcept = 0;
    virtual void deallocate(void* ptr, usize size) noexcept = 0;
    [[nodiscard]] virtual bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept = 0;

protected:
    IAllocator() = default;
    IAllocator(const IAllocator&) = default;
    IAllocator& operator=(const IAllocator&) = default;
    ~IAllocator() = default;
};

// Any policy as an IAllocator.
template <Allocator Policy>
class PolicyAllocator final : public IAllocator {
public:
    constexpr PolicyAllocator() noexcept = default;
    constexpr explicit PolicyAllocator(Policy policy) noexcept : m_policy(ge::move(policy)) {}

    [[nodiscard]] void* allocate(usize size, usize align) noexcept override { return m_policy.allocate(size, align); }
    void deallocate(void* ptr, usize size) noexcept override { m_policy.deallocate(ptr, size); }
    [[nodiscard]] bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept override
    {
        return m_policy.try_grow_in_place(ptr, old_size, new_size);
    }

private:
    GE_NO_UNIQUE_ADDRESS Policy m_policy;
};

// HeapAlloc<MemoryTag::unknown> as an IAllocator; usable before main().
[[nodiscard]] GE_BASE_API IAllocator& default_allocator() noexcept;

// A policy that forwards to an IAllocator: one pointer, one virtual call per
// operation. The IAllocator must outlive every block it handed out.
class AllocatorRef {
public:
    AllocatorRef() noexcept : m_allocator(&default_allocator()) {}
    AllocatorRef(IAllocator& allocator) noexcept : m_allocator(&allocator) {}

    [[nodiscard]] void* allocate(usize size, usize align) noexcept { return m_allocator->allocate(size, align); }
    void deallocate(void* ptr, usize size) noexcept { m_allocator->deallocate(ptr, size); }
    [[nodiscard]] bool try_grow_in_place(void* ptr, usize old_size, usize new_size) noexcept
    {
        return m_allocator->try_grow_in_place(ptr, old_size, new_size);
    }
    [[nodiscard]] static constexpr bool can_transfer(const void*) noexcept { return true; }
    [[nodiscard]] IAllocator& allocator() const noexcept { return *m_allocator; }

private:
    IAllocator* m_allocator;
};

static_assert(Allocator<HeapAlloc<>>);
static_assert(Allocator<InlineAlloc<64>>);
static_assert(Allocator<FixedAlloc<64>>);
static_assert(Allocator<FrameAlloc>);
static_assert(Allocator<AllocatorRef>);
static_assert(std::is_empty_v<HeapAlloc<>> && std::is_empty_v<FrameAlloc>);

}  // namespace ge
