// Memory tags (F2.2): names, counter slots, the shared bucket, totals and sampled
// peaks. See ge/base/MemoryTag.h.
//
// Everything here is constant-initialized, so allocations before main() (which
// count into the shared bucket) and reads before main() work in any order.
//
// g_mutex guards claiming and freeing slots, g_slot_end and the peaks. Readers take
// it too, so a slot's counts move into the bucket either wholly before or wholly
// after a read, never halfway. Writers on the allocation path never take it.

#include "ge/base/MemoryTag.h"

#include <mutex>

#include "memory/MemoryCounters.h"

namespace ge {
namespace detail {
namespace {

constinit MemoryCounters g_slots[kMaxMemoryCounterSlots];
constinit bool g_slot_used[kMaxMemoryCounterSlots] = {};
constinit usize g_slot_end = 0;  // one past the highest slot ever claimed: readers stop there

// Counts without a slot, and the counts of every detached slot.
constinit MemoryCounters g_shared;

constinit i64 g_peaks[kMemoryTagCount + 1] = {};  // per tag, then the sum

std::mutex g_mutex;

// Caller holds g_mutex.
MemoryTagStats total_locked(usize tag) noexcept
{
    MemoryTagStats stats;
    stats.bytes = g_shared.tags[tag].bytes.load(std::memory_order_relaxed);
    stats.blocks = g_shared.tags[tag].blocks.load(std::memory_order_relaxed);
    for (usize slot = 0; slot < g_slot_end; ++slot) {
        stats.bytes += g_slots[slot].tags[tag].bytes.load(std::memory_order_relaxed);
        stats.blocks += g_slots[slot].tags[tag].blocks.load(std::memory_order_relaxed);
    }
    stats.peak_bytes = g_peaks[tag];
    return stats;
}

// Caller holds g_mutex.
MemoryStats stats_locked() noexcept
{
    MemoryStats stats;
    for (usize tag = 0; tag < kMemoryTagCount; ++tag) {
        stats.tags[tag] = total_locked(tag);
        stats.all.bytes += stats.tags[tag].bytes;
        stats.all.blocks += stats.tags[tag].blocks;
    }
    stats.all.peak_bytes = g_peaks[kMemoryTagCount];
    return stats;
}

}  // namespace

void count_memory_shared(MemoryTag tag, i64 bytes, i64 blocks) noexcept
{
    TagCounter& counter = g_shared.tags[static_cast<usize>(tag)];
    counter.bytes.fetch_add(bytes, std::memory_order_relaxed);
    counter.blocks.fetch_add(blocks, std::memory_order_relaxed);
}

}  // namespace detail

const char* memory_tag_name(MemoryTag tag) noexcept
{
    static constexpr const char* kNames[] = {"unknown", "core", "platform", "jobs", "containers", "strings", "log"};
    static_assert(sizeof(kNames) / sizeof(kNames[0]) == kMemoryTagCount, "one name per MemoryTag");
    const auto index = static_cast<usize>(tag);
    GE_ASSERT(index < kMemoryTagCount, "memory_tag_name({}): not a tag", index);
    return index < kMemoryTagCount ? kNames[index] : "invalid";
}

u32 detail::memory_counters_index(const FiberContext& context) noexcept
{
    return context.memory_counters != nullptr ? static_cast<u32>(context.memory_counters - detail::g_slots) : 0;
}

bool attach_memory_counters(FiberContext& context) noexcept
{
    GE_ASSERT(context.memory_counters == nullptr, "attach_memory_counters: the context has a slot already");
    const std::scoped_lock lock(detail::g_mutex);
    for (usize slot = 0; slot < kMaxMemoryCounterSlots; ++slot) {
        if (!detail::g_slot_used[slot]) {
            detail::g_slot_used[slot] = true;
            if (slot >= detail::g_slot_end) {
                detail::g_slot_end = slot + 1;
            }
            context.memory_counters = &detail::g_slots[slot];  // zero: detach left it so
            return true;
        }
    }
    return false;  // counts into the shared bucket
}

void detach_memory_counters(FiberContext& context) noexcept
{
    detail::MemoryCounters* counters = context.memory_counters;
    if (counters == nullptr) {
        return;
    }
    const std::scoped_lock lock(detail::g_mutex);
    for (usize tag = 0; tag < kMemoryTagCount; ++tag) {
        detail::TagCounter& from = counters->tags[tag];
        detail::TagCounter& into = detail::g_shared.tags[tag];
        into.bytes.fetch_add(from.bytes.load(std::memory_order_relaxed), std::memory_order_relaxed);
        into.blocks.fetch_add(from.blocks.load(std::memory_order_relaxed), std::memory_order_relaxed);
        from.bytes.store(0, std::memory_order_relaxed);
        from.blocks.store(0, std::memory_order_relaxed);
    }
    detail::g_slot_used[static_cast<usize>(counters - detail::g_slots)] = false;
    context.memory_counters = nullptr;
}

MemoryTagStats memory_tag_stats(MemoryTag tag) noexcept
{
    const auto index = static_cast<usize>(tag);
    GE_ASSERT(index < kMemoryTagCount, "memory_tag_stats({}): not a tag", index);
    if (index >= kMemoryTagCount) {
        return {};
    }
    const std::scoped_lock lock(detail::g_mutex);
    return detail::total_locked(index);
}

MemoryStats memory_stats() noexcept
{
    const std::scoped_lock lock(detail::g_mutex);
    return detail::stats_locked();
}

MemoryStats sample_memory_peaks() noexcept
{
    const std::scoped_lock lock(detail::g_mutex);
    MemoryStats stats = detail::stats_locked();
    for (usize tag = 0; tag < kMemoryTagCount; ++tag) {
        if (stats.tags[tag].bytes > detail::g_peaks[tag]) {
            detail::g_peaks[tag] = stats.tags[tag].bytes;
        }
        stats.tags[tag].peak_bytes = detail::g_peaks[tag];
    }
    if (stats.all.bytes > detail::g_peaks[kMemoryTagCount]) {
        detail::g_peaks[kMemoryTagCount] = stats.all.bytes;
    }
    stats.all.peak_bytes = detail::g_peaks[kMemoryTagCount];
    return stats;
}

}  // namespace ge
