#pragma once

// SharedPool (F2.6): a pool that any thread may use, without a lock. Pool, the rules for
// both and the container policy are in ge/base/PoolAlloc.h; this is a header of its own
// because it needs <atomic>, which is most of what it costs to include.
//
//   ge::SharedPool requests(ge::MemoryTag::platform, sizeof(Request), 1024);
//   auto* request = new (requests.allocate()) Request{...};
//   ...                                  // any thread may free it
//   request->~Request();
//   requests.deallocate(request);
//
// Cost: one locked instruction for allocate and one for deallocate, and about 2 KB for the
// pool itself.
//
// There are kLists free lists. A thread uses the list of its own number, and looks into
// the others only when that one is empty and every block was handed out once. With a
// single list all threads would write one word, which takes hundreds of ns per block
// when they do it at the same time (base/KT.md). Threads the engine did not create share
// the first list.
//
// A list is a stack of block numbers. Its head packs the first free block's number with
// a tag that changes on every allocation, in one 64-bit word, so a thread that was
// interrupted halfway through an allocation cannot mistake a list that changed and
// changed back for the one it read (the ABA problem): that would take exactly a multiple
// of 2^32 allocations in between. Block numbers leave room for a 32-bit tag; pointers
// would leave 16 bits, which wraps in under a millisecond.
//
// The links are beside the blocks, not inside them: a slow thread may still read the
// link of a block that another thread already owns and writes to.

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "ge/base/Allocator.h"
#include "ge/base/Compiler.h"
#include "ge/base/FiberContext.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/PoolAlloc.h"
#include "ge/base/Types.h"
#include "ge/base/api.h"
#include "ge/base/detail/FrameArena.h"

namespace ge {

class SharedPool : NonMovable {
public:
    // Takes the memory for all blocks at once; the OS provides a page when it is first
    // touched. One more allocation than capacity is fatal. Give block_align
    // GE_FALSE_SHARING_SIZE when different threads write neighboring blocks all the time.
    GE_BASE_API SharedPool(MemoryTag tag, usize block_size, u32 capacity,
                           usize block_align = alignof(std::max_align_t)) noexcept;
    // No other thread may use the pool any more.
    GE_BASE_API ~SharedPool();

    // One block of block_size() bytes. Never null. What the thread that freed the block
    // wrote before that is visible to the caller.
    [[nodiscard]] void* allocate() noexcept
    {
        const u32 own = own_list();
        u64 head = m_lists[own].head.load(std::memory_order_acquire);
        const u32 index = pop(m_lists[own], head);
        return index != kNoBlock ? hand_out(index) : allocate_slow(own);
    }

    void deallocate(void* ptr) noexcept
    {
        const u32 index = index_of(ptr);
#if GE_ASAN || GE_ENABLE_ASSERTS
        check_deallocate(ptr, index);
#endif
        std::atomic<u64>& list = m_lists[own_list()].head;
        u64 head = list.load(std::memory_order_relaxed);
        u64 freed = 0;
        do {
            m_links[index].store(static_cast<u32>(head), std::memory_order_relaxed);
            freed = (head & ~u64{0xffff'ffff}) | index;
        } while (!list.compare_exchange_weak(head, freed, std::memory_order_release, std::memory_order_relaxed));
    }

    [[nodiscard]] u32 capacity() const noexcept { return m_capacity; }
    [[nodiscard]] usize block_size() const noexcept { return m_block_size; }
    [[nodiscard]] usize block_align() const noexcept { return m_block_align; }
    [[nodiscard]] MemoryTag tag() const noexcept { return m_tag; }

private:
    static constexpr u32 kNoBlock = 0xffff'ffff;    // the end of the list
    static constexpr u32 kAllocated = 0xffff'fffe;  // Debug, Development: the link of a block in use

    static constexpr u32 kLists = 16;  // a power of two

    struct alignas(GE_FALSE_SHARING_SIZE) FreeList {
        std::atomic<u64> head{kNoBlock};  // tag << 32 | first free block
    };

    // The running thread's own list. Only a hint, any list is correct: a job may free on
    // another thread than it allocated on.
    [[nodiscard]] static GE_FORCEINLINE u32 own_list() noexcept
    {
        const FiberContext* context = current_fiber_context();
        const detail::FrameArenaHot* thread = context != nullptr ? context->frame_arena : nullptr;
        return thread != nullptr ? thread->thread_slot & (kLists - 1) : 0;
    }

    // Takes list's first block; head is the list's head as just read. kNoBlock if the list
    // is empty; head is then the value that said so.
    [[nodiscard]] GE_FORCEINLINE u32 pop(FreeList& list, u64& head) noexcept
    {
        while (static_cast<u32>(head) != kNoBlock) [[likely]] {
            const u32 index = static_cast<u32>(head);
            // Stale if another thread took the block meanwhile; then the tag differs
            // and the exchange fails.
            const u32 next = m_links[index].load(std::memory_order_relaxed);
            const u64 rest = (((head >> 32) + 1) << 32) | next;
            // Also a release: whoever sees this list empty sees what this thread freed
            // into another list before. allocate_slow() relies on it.
            if (list.head.compare_exchange_weak(head, rest, std::memory_order_acq_rel, std::memory_order_acquire))
                [[likely]] {
                return index;
            }
        }
        return kNoBlock;
    }

    // Exact division by the stride: a shift by its power of two, then a multiplication
    // by the inverse of its odd part (mod 2^64). A pointer that is not one of the
    // pool's gives a number past the capacity, or does not map back to itself.
    [[nodiscard]] u32 index_of(const void* ptr) const noexcept
    {
        const usize offset = reinterpret_cast<std::uintptr_t>(ptr) - reinterpret_cast<std::uintptr_t>(m_blocks);
        const usize index = (offset >> m_stride_shift) * m_stride_inverse;
        return index < m_capacity ? static_cast<u32>(index) : kNoBlock;
    }

    [[nodiscard]] void* hand_out(u32 index) noexcept
    {
#if GE_ASAN || GE_ENABLE_ASSERTS
        mark_allocated(index);
#endif
        return m_blocks + index * m_stride;
    }

    [[nodiscard]] GE_BASE_API void* allocate_slow(u32 own) noexcept;
    [[nodiscard]] u32 first_use(u32 used) const noexcept;
    GE_BASE_API void mark_allocated(u32 index) noexcept;
    GE_BASE_API void check_deallocate(void* ptr, u32 index) noexcept;
    [[nodiscard]] usize memory_bytes() const noexcept;
    [[nodiscard]] usize memory_align() const noexcept;

    // Read by every thread, written only by the constructor.
    std::atomic<u32>* m_links = nullptr;  // for each free block, the next one's number
    char* m_blocks = nullptr;
    usize m_stride;
    usize m_stride_inverse = 1;
    u32 m_stride_shift = 0;
    u32 m_capacity;
    usize m_block_size;
    usize m_block_align;
    MemoryTag m_tag;

    // Each on lines of its own.
    FreeList m_lists[kLists];
    alignas(GE_FALSE_SHARING_SIZE) std::atomic<u32> m_used{0};  // blocks handed out at least once
};

static_assert(Allocator<PoolAlloc<SharedPool>>);

}  // namespace ge
