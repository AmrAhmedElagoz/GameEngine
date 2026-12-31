#pragma once

// Pool allocators (F2.6): blocks of one size, freed in any order.
//
//   ge::Pool pool(ge::MemoryTag::core, sizeof(Emitter), alignof(Emitter));
//   auto* emitter = new (pool.allocate()) Emitter{...};
//   ...
//   emitter->~Emitter();
//   pool.deallocate(emitter);
//
// | Pool          | one thread at a time | grows, 64 KB at a time                      |
// | SharedPool    | any thread, no lock  | a fixed number of blocks, more is fatal;    |
// |               |                      | its own header, SharedPool.h                |
// | PoolAlloc     | the container policy over either: one pointer                      |
//
// Which one. A pool keeps blocks of one type next to each other and reuses the last
// one freed, which is still in the cache. SharedPool is for a bounded number of blocks
// that several threads allocate and free; it is not a faster heap (mimalloc has a cache
// per thread and needs no locked instruction there).
//
// Rules.
// - A block goes back to the pool it came from. Debug and Development check that it was
//   not freed twice and, for Pool, that nobody wrote to its first 16 bytes while it was
//   free; SharedPool also checks that the block is its own.
// - Memory goes back to the heap only when the pool is destroyed. Every block must have
//   been freed by then (checked in Debug and Development), or dropped by Pool::reset().
// - A block is not cleared, neither when it is allocated nor when it is freed.
// - In ASan builds a free block is poisoned, and so is the padding after a block, so a
//   use after the free or past the end is reported.
// - Running out of memory is fatal (D20), as everywhere in the engine.
//
// Cost: Pool's allocate and deallocate are a few instructions, inlined (plan 2.1: at
// most 5 ns for the pair).

#include <cstddef>

#include "ge/base/Allocator.h"
#include "ge/base/Bits.h"
#include "ge/base/Compiler.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Types.h"
#include "ge/base/api.h"

namespace ge {

namespace detail {

struct PoolChunk;  // a heap block that holds a Pool's blocks (src/memory/Pool.cpp)

// What a free block holds: Pool's list goes through the blocks themselves.
struct PoolFreeBlock {
    PoolFreeBlock* next;
};

// The distance between two blocks: room for the link, and every block aligned.
[[nodiscard]] constexpr usize pool_stride(usize block_size, usize block_align) noexcept
{
    const usize align = block_align > alignof(PoolFreeBlock) ? block_align : alignof(PoolFreeBlock);
    const usize size = block_size > sizeof(PoolFreeBlock) ? block_size : sizeof(PoolFreeBlock);
    return align_up(size, align);
}

}  // namespace detail

// --- Pool: one thread at a time ---------------------------------------------------------

class Pool : NonMovable {
public:
    static constexpr usize kDefaultChunkBytes = 64 * usize{1024};

    // Takes no memory until the first allocation. A chunk holds as many blocks as fit
    // in chunk_bytes, at least one. block_align is a power of two.
    constexpr Pool(MemoryTag tag, usize block_size, usize block_align = alignof(std::max_align_t),
                   usize chunk_bytes = kDefaultChunkBytes) noexcept
        : m_stride(detail::pool_stride(block_size, block_align)),
          m_block_size(block_size),
          m_block_align(block_align),
          m_chunk_bytes(chunk_bytes),
          m_tag(tag)
    {
    }
    GE_BASE_API ~Pool();

    // One block of block_size() bytes. Never null.
    [[nodiscard]] GE_FORCEINLINE void* allocate() noexcept
    {
#if !GE_ASAN && !GE_ENABLE_ASSERTS
        if (detail::PoolFreeBlock* block = m_free) [[likely]] {
            m_free = block->next;
            return block;
        }
        if (m_cursor != m_limit) [[likely]] {  // a block nobody has used yet
            char* block = m_cursor;
            m_cursor = block + m_stride;
            return block;
        }
#endif
        return allocate_slow();
    }

    GE_FORCEINLINE void deallocate(void* ptr) noexcept
    {
#if !GE_ASAN && !GE_ENABLE_ASSERTS
        auto* block = static_cast<detail::PoolFreeBlock*>(ptr);
        block->next = m_free;
        m_free = block;
#else
        deallocate_checked(ptr);
#endif
    }

    // Frees every block at once and keeps the memory. For blocks that need no destructor.
    GE_BASE_API void reset() noexcept;

    [[nodiscard]] constexpr usize block_size() const noexcept { return m_block_size; }
    [[nodiscard]] constexpr usize block_align() const noexcept { return m_block_align; }
    [[nodiscard]] constexpr MemoryTag tag() const noexcept { return m_tag; }

private:
    [[nodiscard]] GE_BASE_API void* allocate_slow() noexcept;
    GE_BASE_API void deallocate_checked(void* ptr) noexcept;
    void use_chunk(detail::PoolChunk* chunk) noexcept;
    [[nodiscard]] usize blocks_per_chunk() const noexcept;
    [[nodiscard]] usize chunk_data_offset() const noexcept;

    // The hot state first.
    detail::PoolFreeBlock* m_free = nullptr;  // freed blocks, the last one freed first
    char* m_cursor = nullptr;                 // the current chunk's blocks from here on were never used
    char* m_limit = nullptr;                  // the end of the current chunk's blocks
    usize m_stride;
    detail::PoolChunk* m_chunk = nullptr;  // the current chunk; null before the first allocation
    detail::PoolChunk* m_first = nullptr;  // every chunk, oldest first; those after m_chunk are unused
    usize m_block_size;
    usize m_block_align;
    usize m_chunk_bytes;
    MemoryTag m_tag;
};

// --- The policy for containers --------------------------------------------------------------
//
//   ge::Array<Order, ge::PoolAlloc<>> orders{ge::PoolAlloc(pool)};  // at most a block's worth
//
// A pointer to the pool, so it is not stateless and has no default. Every allocation
// takes a whole block, and one that does not fit in a block is fatal: reserve() what the
// container needs instead of letting it grow. The pool must outlive the container.
template <class PoolType = Pool>
class PoolAlloc {
public:
    explicit PoolAlloc(PoolType& pool) noexcept : m_pool(&pool) {}

    [[nodiscard]] GE_FORCEINLINE void* allocate(usize size, usize align) noexcept
    {
        if (size > m_pool->block_size() || align > m_pool->block_align()) [[unlikely]] {
            detail::allocation_failed("PoolAlloc", size, align);
        }
        return m_pool->allocate();
    }
    GE_FORCEINLINE void deallocate(void* ptr, usize) noexcept { m_pool->deallocate(ptr); }
    [[nodiscard]] GE_FORCEINLINE bool try_grow_in_place(void*, usize, usize new_size) noexcept
    {
        return new_size <= m_pool->block_size();
    }
    [[nodiscard]] static constexpr bool can_transfer(const void*) noexcept { return true; }
    [[nodiscard]] PoolType& pool() const noexcept { return *m_pool; }

private:
    PoolType* m_pool;
};

static_assert(Allocator<PoolAlloc<Pool>>);

}  // namespace ge
