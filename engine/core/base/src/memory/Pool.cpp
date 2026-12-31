// Pool allocators (F2.6): the slow paths and the checks. See ge/base/PoolAlloc.h
// and ge/base/SharedPool.h.
//
// Pool. Chunks form one list, oldest first. Blocks come from the free list, else from
// the current chunk's never used ones, else from the next chunk: a chunk that reset()
// left unused, or a new one. So a new chunk's blocks are not touched (or linked) before
// they are needed.
//
// SharedPool. One heap block: the links, then the blocks. Never used blocks are counted
// off with m_used; every other free block is in one of the lists.

#include <atomic>
#include <cstdint>
#include <new>

#include "ge/base/Assert.h"
#include "ge/base/PoolAlloc.h"
#include "ge/base/SharedPool.h"
#include "memory/MemoryFill.h"

#if GE_ASAN
#    include <sanitizer/asan_interface.h>
#endif

namespace ge {

namespace detail {

// A chunk's header; its blocks follow, at Pool::chunk_data_offset().
struct PoolChunk {
    PoolChunk* next = nullptr;
};

}  // namespace detail

namespace {

using detail::PoolChunk;
using detail::PoolFreeBlock;

// ASan builds: free blocks and the padding between blocks are poisoned.
void pool_poison([[maybe_unused]] void* ptr, [[maybe_unused]] usize size) noexcept
{
#if GE_ASAN
    ASAN_POISON_MEMORY_REGION(ptr, size);
#endif
}

void pool_unpoison([[maybe_unused]] void* ptr, [[maybe_unused]] usize size) noexcept
{
#if GE_ASAN
    ASAN_UNPOISON_MEMORY_REGION(ptr, size);
#endif
}

#if GE_ENABLE_ASSERTS
// Debug and Development: a free block's second word holds this, made from the block's
// address, so a block that is freed twice or written to while it is free is noticed.
// Blocks smaller than 16 bytes have no room for it.
struct GuardedFreeBlock {
    PoolFreeBlock link;
    std::uintptr_t guard;
};

std::uintptr_t pool_guard(const void* block) noexcept
{
    return reinterpret_cast<std::uintptr_t>(block) ^ std::uintptr_t{0xF4EE'B10C'F4EE'B10C};
}
#endif

// Blocks start on a cache line, so a 64-byte block never lies across two.
usize pool_memory_align(usize block_align) noexcept
{
    return block_align > GE_CACHE_LINE ? block_align : GE_CACHE_LINE;
}

}  // namespace

// --- Pool -------------------------------------------------------------------------------

usize Pool::chunk_data_offset() const noexcept
{
    static_assert(sizeof(PoolChunk) <= GE_CACHE_LINE);
    return pool_memory_align(m_block_align);
}

usize Pool::blocks_per_chunk() const noexcept
{
    const usize offset = chunk_data_offset();
    const usize fit = m_chunk_bytes > offset ? (m_chunk_bytes - offset) / m_stride : 0;
    return fit > 0 ? fit : 1;
}

void Pool::use_chunk(PoolChunk* chunk) noexcept
{
    m_chunk = chunk;
    m_cursor = reinterpret_cast<char*>(chunk) + chunk_data_offset();
    m_limit = m_cursor + blocks_per_chunk() * m_stride;
}

Pool::~Pool()
{
#if GE_ENABLE_ASSERTS
    // Blocks handed out at least once, minus the free ones.
    usize live = 0;
    if (m_chunk != nullptr) {
        for (const PoolChunk* chunk = m_first; chunk != m_chunk; chunk = chunk->next) {
            live += blocks_per_chunk();
        }
        live += blocks_per_chunk() - static_cast<usize>(m_limit - m_cursor) / m_stride;
    }
    for (PoolFreeBlock* block = m_free; block != nullptr;) {
        pool_unpoison(block, sizeof(PoolFreeBlock));
        block = block->next;
        --live;
    }
    GE_ASSERT(live == 0, "Pool destroyed with {} block(s) of {} bytes still in use", live, m_block_size);
#endif
    const usize bytes = chunk_data_offset() + blocks_per_chunk() * m_stride;
    while (m_first != nullptr) {
        PoolChunk* next = m_first->next;
        pool_unpoison(m_first, bytes);
        detail::heap_deallocate(m_first, bytes, m_tag);
        m_first = next;
    }
}

void* Pool::allocate_slow() noexcept
{
    // Debug, Development and ASan builds come here for every allocation.
    if (PoolFreeBlock* block = m_free) {
        pool_unpoison(block, m_block_size > sizeof(PoolFreeBlock) ? m_block_size : sizeof(PoolFreeBlock));
        m_free = block->next;
#if GE_ENABLE_ASSERTS
        if (m_stride >= sizeof(GuardedFreeBlock)) {
            pool_unpoison(block, sizeof(GuardedFreeBlock));
            auto* guarded = reinterpret_cast<GuardedFreeBlock*>(block);
            GE_ASSERT(guarded->guard == pool_guard(block), "Pool: a free block of {} bytes was written to",
                      m_block_size);
            guarded->guard = 0;  // it is not a free block any more
        }
#endif
        pool_poison(block, m_stride);
        pool_unpoison(block, m_block_size);
        return block;
    }
    if (m_cursor == m_limit) {
        PoolChunk* chunk = m_chunk != nullptr ? m_chunk->next : m_first;
        if (chunk == nullptr) {
            // Checked here and not in the constructor: a formatted assert in the header
            // costs every file that includes it about 10 ms.
            GE_ASSERT(m_block_size > 0 && has_single_bit(m_block_align), "Pool: block size {}, alignment {}",
                      m_block_size, m_block_align);
            // Past any real use; keeps the sizes from wrapping.
            if (m_stride > usize{1} << 40 || m_chunk_bytes > usize{1} << 40) [[unlikely]] {
                detail::allocation_failed("Pool", m_block_size, m_block_align);
            }
            const usize bytes = chunk_data_offset() + blocks_per_chunk() * m_stride;
            chunk = new (detail::heap_allocate(bytes, pool_memory_align(m_block_align), m_tag)) PoolChunk{};
            pool_poison(reinterpret_cast<char*>(chunk) + chunk_data_offset(), bytes - chunk_data_offset());
            if (m_chunk != nullptr) {
                m_chunk->next = chunk;  // m_chunk is the last chunk here
            } else {
                m_first = chunk;
            }
        }
        use_chunk(chunk);
    }
    char* block = m_cursor;
    m_cursor = block + m_stride;
    pool_unpoison(block, m_block_size);
#if GE_ENABLE_ASSERTS
    if (m_stride >= sizeof(GuardedFreeBlock)) {
        // The heap's leftovers, or a guard from before a reset(), are not a guard.
        pool_unpoison(block, sizeof(GuardedFreeBlock));
        reinterpret_cast<GuardedFreeBlock*>(block)->guard = 0;
        pool_poison(block, m_stride);
        pool_unpoison(block, m_block_size);
    }
#endif
    return block;
}

void Pool::deallocate_checked(void* ptr) noexcept
{
    GE_ASSERT(ptr != nullptr && is_aligned(ptr, m_block_align), "Pool::deallocate: not a block of this pool");
    pool_unpoison(ptr, m_stride);
    auto* block = static_cast<PoolFreeBlock*>(ptr);
#if GE_ENABLE_ASSERTS
    if (m_stride >= sizeof(GuardedFreeBlock)) {
        auto* guarded = static_cast<GuardedFreeBlock*>(ptr);
        GE_ASSERT(guarded->guard != pool_guard(ptr), "Pool: a block of {} bytes was freed twice", m_block_size);
        guarded->guard = pool_guard(ptr);
        detail::fill_freed(guarded + 1,
                           m_block_size > sizeof(GuardedFreeBlock) ? m_block_size - sizeof(GuardedFreeBlock) : 0);
    }
#endif
    block->next = m_free;
    m_free = block;
    pool_poison(ptr, m_stride);
}

void Pool::reset() noexcept
{
    m_free = nullptr;
    m_cursor = nullptr;
    m_limit = nullptr;
    m_chunk = nullptr;
#if GE_ASAN || GE_MEMORY_FILL
    const usize blocks_bytes = blocks_per_chunk() * m_stride;
    for (PoolChunk* chunk = m_first; chunk != nullptr; chunk = chunk->next) {
        detail::fill_freed(reinterpret_cast<char*>(chunk) + chunk_data_offset(), blocks_bytes);
        pool_poison(reinterpret_cast<char*>(chunk) + chunk_data_offset(), blocks_bytes);
    }
#endif
}

// --- SharedPool -------------------------------------------------------------------------

usize SharedPool::memory_align() const noexcept
{
    return pool_memory_align(m_block_align);
}

usize SharedPool::memory_bytes() const noexcept
{
    return align_up(m_capacity * sizeof(std::atomic<u32>), memory_align()) + m_capacity * m_stride;
}

SharedPool::SharedPool(MemoryTag tag, usize block_size, u32 capacity, usize block_align) noexcept
    : m_stride(detail::pool_stride(block_size, block_align)),
      m_capacity(capacity),
      m_block_size(block_size),
      m_block_align(block_align),
      m_tag(tag)
{
    GE_ASSERT(block_size > 0 && has_single_bit(block_align), "SharedPool: block size {}, alignment {}", block_size,
              block_align);
    GE_ASSERT(capacity > 0 && capacity < kAllocated, "SharedPool: capacity {}", capacity);
    // Past any real use; keeps the sizes from wrapping.
    if (m_stride > (usize{1} << 46) / m_capacity) [[unlikely]] {
        detail::allocation_failed("SharedPool", m_block_size, m_block_align);
    }

    m_stride_shift = static_cast<u32>(countr_zero(m_stride));
    const usize odd = m_stride >> m_stride_shift;
    // Newton's method: odd is its own inverse to 3 bits, and each step doubles them.
    m_stride_inverse = odd;
    for (int bits = 3; bits < 64; bits *= 2) {
        m_stride_inverse *= 2 - odd * m_stride_inverse;
    }

    void* memory = detail::heap_allocate(memory_bytes(), memory_align(), m_tag);
    m_links = static_cast<std::atomic<u32>*>(memory);
    for (u32 i = 0; i < m_capacity; ++i) {
        new (&m_links[i]) std::atomic<u32>(kNoBlock);
    }
    m_blocks = static_cast<char*>(memory) + align_up(m_capacity * sizeof(std::atomic<u32>), memory_align());
    pool_poison(m_blocks, m_capacity * m_stride);
}

SharedPool::~SharedPool()
{
#if GE_ENABLE_ASSERTS
    u32 live = m_used.load(std::memory_order_acquire);
    for (const FreeList& list : m_lists) {
        for (u32 i = static_cast<u32>(list.head.load(std::memory_order_acquire)); i != kNoBlock;
             i = m_links[i].load(std::memory_order_relaxed)) {
            --live;
        }
    }
    GE_ASSERT(live == 0, "SharedPool destroyed with {} block(s) of {} bytes still in use", live, m_block_size);
#endif
    pool_unpoison(m_blocks, m_capacity * m_stride);
    detail::heap_deallocate(m_links, memory_bytes(), m_tag);
}

// The number of the block that is handed out used-th. Not simply used: threads that start
// at the same time would get neighbors, whose links share a cache line. In each group of
// 512 blocks the order goes down the columns of a table with 32 blocks (128 bytes of
// links) in a row, so 16 blocks in a row have links on 16 different lines. Only a group,
// so that a pool that is never full does not touch all its pages.
u32 SharedPool::first_use(u32 used) const noexcept
{
    constexpr u32 kGroup = 512;
    constexpr u32 kColumns = GE_FALSE_SHARING_SIZE / sizeof(std::atomic<u32>);
    const u32 group = used - used % kGroup;
    const u32 size = m_capacity - group < kGroup ? m_capacity - group : kGroup;
    const u32 rows = (size + kColumns - 1) / kColumns;
    const u32 last_row = size - (rows - 1) * kColumns;  // blocks in it: columns with all the rows
    const u32 at = used - group;
    if (at < last_row * rows) {
        return group + (at % rows) * kColumns + at / rows;
    }
    const u32 rest = at - last_row * rows;
    return group + (rest % (rows - 1)) * kColumns + last_row + rest / (rows - 1);
}

// The thread's own list is empty: a block that was never used, else one from another list.
void* SharedPool::allocate_slow(u32 own) noexcept
{
    u32 used = m_used.load(std::memory_order_acquire);
    while (used < m_capacity) {
        if (m_used.compare_exchange_weak(used, used + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return hand_out(first_use(used));
        }
    }
    // None is left, and none ever will be: from here on every free block is in a list.
    // Finding each list empty in turn does not mean that all were at one moment: a block
    // can move from a list not looked at yet to one that was. So look twice. A head that
    // is empty both times with the same tag was empty in between, so if all are, there
    // was a moment when every block was in use.
    u64 seen[kLists];
    for (;;) {
        for (u32 i = 0; i < kLists; ++i) {
            const u32 list = (own + i) & (kLists - 1);
            seen[list] = m_lists[list].head.load(std::memory_order_acquire);
            const u32 index = pop(m_lists[list], seen[list]);
            if (index != kNoBlock) {
                return hand_out(index);
            }
        }
        bool unchanged = true;
        for (u32 i = 0; i < kLists; ++i) {
            unchanged = unchanged && m_lists[i].head.load(std::memory_order_acquire) == seen[i];
        }
        if (unchanged) [[unlikely]] {
            detail::allocation_failed("SharedPool, every block in use", m_block_size, m_block_align);
        }
    }
}

void SharedPool::mark_allocated(u32 index) noexcept
{
#if GE_ENABLE_ASSERTS
    m_links[index].store(kAllocated, std::memory_order_relaxed);
#endif
    pool_unpoison(m_blocks + index * m_stride, m_block_size);
}

void SharedPool::check_deallocate(void* ptr, u32 index) noexcept
{
    GE_ASSERT(index != kNoBlock && m_blocks + index * m_stride == ptr,
              "SharedPool::deallocate: not a block of this pool");
#if GE_ENABLE_ASSERTS
    // An exchange, so of two threads that free one block at the same time one is caught.
    GE_ASSERT(m_links[index].exchange(kNoBlock, std::memory_order_relaxed) == kAllocated,
              "SharedPool: a block of {} bytes was freed twice", m_block_size);
#endif
    detail::fill_freed(ptr, m_block_size);
    pool_poison(ptr, m_stride);
}

}  // namespace ge
