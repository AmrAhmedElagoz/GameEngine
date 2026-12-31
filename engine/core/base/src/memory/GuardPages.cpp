// Guard pages (F2.8). See ge/base/MemoryDebug.h.
//
// One range of address space, reserved on first use and never released, cut into slots of
// 2^k pages. Reserved memory cannot be accessed, so only the pages a block needs are
// committed, at the end of the slot but for its last page, which stays the guard:
//
//   | not committed | header, block, up to align - 1 bytes | guard |
//
// Freeing a block decommits its pages, which gives the memory back and makes any use of
// it fault. Freed slots wait in a queue per size and are not reused before
// kGuardQuarantine others were freed after them.
//
// The range is taken through the page allocator's hooks, but not counted as one of its
// reservations: guarded blocks may live longer than os::shutdown(), which asserts that
// no reservation is left. So this file keeps the hooks.

#include "memory/HeapDebug.h"

#if GE_MEMORY_DETAIL

#    include <cstdint>
#    include <cstdlib>
#    include <cstring>
#    include <mutex>

#    include "ge/base/Assert.h"
#    include "ge/base/Bits.h"
#    include "ge/base/Log.h"
#    include "ge/base/PageAllocator.h"
#    include "memory/PageAllocatorInternal.h"

namespace ge::memory_debug {
namespace {

constexpr usize kGuardRangeBytes = usize{1} << 36;
constexpr u32 kGuardRangePages = static_cast<u32>(kGuardRangeBytes / kPageSize);
constexpr usize kGuardMaxBlock = usize{1} << 30;  // larger ones are ordinary blocks
constexpr u32 kGuardSizes = 20;                   // 2^k pages; the largest block needs k = 19
constexpr u32 kGuardQuarantine = 1024;
constexpr u32 kNoSlot = ~u32{0};
constexpr unsigned char kGuardTailFill = 0xDE;  // the bytes between the block and the guard

// Right before the block, whatever its alignment, so it is read and written with memcpy.
// check is last: next to the block, so the first byte written before it is noticed.
struct GuardHeader {
    u64 size = 0;
    u32 slot = 0;   // the slot's first page in the range
    u32 pages = 0;  // in the slot, the guard included
    u64 check = 0;  // made from the block's address
};

u64 guard_check(const void* block) noexcept
{
    return reinterpret_cast<std::uintptr_t>(block) ^ u64 { 0x6A7D'B10C'6A7D'B10C };
}

struct GuardQueue {
    u32 first = kNoSlot;
    u32 last = kNoSlot;
    u32 count = 0;
};

// base is set once, under the lock, after the rest is ready; a thread that frees a
// guarded block got it from one that had seen base.
constinit std::atomic<char*> g_guard_base{nullptr};
constinit std::atomic<u32> g_guard_tags{0};
constinit PageAllocatorHooks g_guard_hooks{};
constinit u32* g_guard_next = nullptr;  // the queues' links, by first page / 2
constinit u32 g_guard_used_pages = 0;   // slots were never handed out from here on
constinit u32 g_guard_live = 0;
constinit bool g_guard_warned = false;
constinit GuardQueue g_guard_queues[kGuardSizes];
std::mutex g_guard_mutex;

static_assert(kMemoryTagCount <= 32, "one bit per tag in g_guard_tags");

// Both under g_guard_mutex.
u32 guard_dequeue(GuardQueue& queue) noexcept
{
    const u32 slot = queue.first;
    if (slot != kNoSlot) {
        queue.first = g_guard_next[slot / 2];
        --queue.count;
    }
    return slot;
}

void guard_enqueue(GuardQueue& queue, u32 slot) noexcept
{
    g_guard_next[slot / 2] = kNoSlot;
    if (queue.first == kNoSlot) {
        queue.first = slot;
    } else {
        g_guard_next[queue.last / 2] = slot;
    }
    queue.last = slot;
    ++queue.count;
}

u32 guard_take_slot(u32 pages) noexcept
{
    const std::scoped_lock lock(g_guard_mutex);
    if (g_guard_live == kMaxGuardedBlocks) {
        return kNoSlot;
    }
    GuardQueue& queue = g_guard_queues[countr_zero(pages)];
    u32 slot = kNoSlot;
    if (queue.count <= kGuardQuarantine && pages <= kGuardRangePages - g_guard_used_pages) {
        slot = g_guard_used_pages;
        g_guard_used_pages += pages;
    } else {
        slot = guard_dequeue(queue);  // sooner than kGuardQuarantine if the range is used up
    }
    g_guard_live += slot != kNoSlot ? 1 : 0;
    return slot;
}

void guard_return_slot(u32 slot, u32 pages) noexcept
{
    const std::scoped_lock lock(g_guard_mutex);
    guard_enqueue(g_guard_queues[countr_zero(pages)], slot);
    --g_guard_live;
}

GE_COLD void* guard_give_up(MemoryTag tag, usize size) noexcept
{
    bool warn = false;
    {
        const std::scoped_lock lock(g_guard_mutex);
        warn = !g_guard_warned;
        g_guard_warned = true;
    }
    if (warn) {
        GE_LOG(core, warning,
               "guard pages: a block of {} bytes ({}) gets none, and others may not either: at most {} blocks at a "
               "time have them, of less than 1 GB, while the OS has memory",
               size, memory_tag_name(tag), kMaxGuardedBlocks);
    }
    return nullptr;
}

GuardHeader guard_header(const void* block) noexcept
{
    GuardHeader header;
    std::memcpy(&header, static_cast<const char*>(block) - sizeof(GuardHeader), sizeof(GuardHeader));
    GE_ASSERT(header.check == guard_check(block),
              "guard pages: the bytes just before the block at {} were overwritten, or it is not the start of a block",
              block);
    return header;
}

char* guard_first_page(const void* block) noexcept
{
    const auto header = reinterpret_cast<std::uintptr_t>(block) - sizeof(GuardHeader);
    return reinterpret_cast<char*>(align_down<std::uintptr_t>(header, kPageSize));
}

}  // namespace

bool set_guard_pages(MemoryTag tag, bool enabled) noexcept
{
    GE_ASSERT(tag < MemoryTag::count, "set_guard_pages({}): not a tag", static_cast<u32>(tag));
    const u32 bit = 1u << static_cast<u32>(tag);
    if (!enabled) {
        g_guard_tags.fetch_and(~bit, std::memory_order_relaxed);
        return true;
    }
    const std::scoped_lock lock(g_guard_mutex);
    if (g_guard_base.load(std::memory_order_relaxed) == nullptr) {
        if (!page_allocator_installed()) {
            return false;
        }
        const PageAllocatorHooks& hooks = detail::page_allocator_hooks();
        // Not from the engine heap, which would count it. Pages are taken when touched.
        auto* next = static_cast<u32*>(std::calloc(kGuardRangePages / 2, sizeof(u32)));
        if (next == nullptr) {
            return false;
        }
        const Result<void*> range = hooks.reserve(kGuardRangeBytes);
        if (!range) {
            std::free(next);
            return false;
        }
        g_guard_next = next;
        g_guard_hooks = hooks;
        g_guard_base.store(static_cast<char*>(*range), std::memory_order_release);
    }
    g_guard_tags.fetch_or(bit, std::memory_order_release);
    g_heap_watch.fetch_or(kWatchGuardPages, std::memory_order_release);
    return true;
}

void* guard_allocate(usize size, usize align, MemoryTag tag) noexcept
{
    if ((g_guard_tags.load(std::memory_order_acquire) & (1u << static_cast<u32>(tag))) == 0) {
        return nullptr;
    }
    if (size > kGuardMaxBlock - sizeof(GuardHeader) || align > kGuardMaxBlock - sizeof(GuardHeader) - size)
        [[unlikely]] {
        return guard_give_up(tag, size);
    }
    const usize data_pages = align_up(size + align + sizeof(GuardHeader), kPageSize) / kPageSize;
    const u32 pages = bit_ceil(static_cast<u32>(data_pages) + 1);
    const u32 slot = guard_take_slot(pages);
    if (slot == kNoSlot) [[unlikely]] {
        return guard_give_up(tag, size);
    }
    char* const base = g_guard_base.load(std::memory_order_acquire);
    char* const guard = base + (static_cast<usize>(slot) + pages - 1) * kPageSize;
    char* const block = align_down(guard - size, align);
    char* const first = guard_first_page(block);
    if (!g_guard_hooks.commit(first, static_cast<usize>(guard - first))) [[unlikely]] {
        guard_return_slot(slot, pages);
        return guard_give_up(tag, size);
    }
    const GuardHeader header{size, slot, pages, guard_check(block)};
    std::memcpy(block - sizeof(GuardHeader), &header, sizeof(GuardHeader));
    std::memset(block, kNewFill, size);
    std::memset(block + size, kGuardTailFill, static_cast<usize>(guard - (block + size)));
    return block;
}

bool guard_owns(const void* ptr) noexcept
{
    const auto base = reinterpret_cast<std::uintptr_t>(g_guard_base.load(std::memory_order_acquire));
    return base != 0 && reinterpret_cast<std::uintptr_t>(ptr) - base < kGuardRangeBytes;
}

usize guard_size(const void* ptr) noexcept
{
    return guard_header(ptr).size;
}

void guard_free(void* ptr) noexcept
{
    const GuardHeader header = guard_header(ptr);
    char* const block = static_cast<char*>(ptr);
    char* const base = g_guard_base.load(std::memory_order_acquire);
    char* const guard = base + (static_cast<usize>(header.slot) + header.pages - 1) * kPageSize;
    for ([[maybe_unused]] const char* at = block + header.size; at != guard; ++at) {
        GE_ASSERT(static_cast<unsigned char>(*at) == kGuardTailFill,
                  "guard pages: byte {} of the block of {} bytes at {} was written to", at - block, header.size, ptr);
    }
    char* const first = guard_first_page(block);
    g_guard_hooks.decommit(first, static_cast<usize>(guard - first));
    guard_return_slot(header.slot, header.pages);
}

}  // namespace ge::memory_debug

#endif  // GE_MEMORY_DETAIL
