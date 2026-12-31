// The leak report and the call stacks behind it (F2.8). See ge/base/MemoryDebug.h.
//
// Recorded blocks are in a table with a fixed number of places: buckets of 8, a cache
// line of addresses, and each address has two buckets it may be in. A block takes a free
// place with a compare-exchange and leaves it with a store, so there is no lock on the
// allocation path. Whether a block is recorded depends only on its address, so freeing
// one that was not is as cheap as allocating it.

#include "memory/HeapDebug.h"

#if GE_MEMORY_DETAIL

#    include <algorithm>
#    include <cstdint>
#    include <cstdlib>
#    include <cstring>

#    include "ge/base/Log.h"

namespace ge::memory_debug {

constinit std::atomic<u32> g_heap_watch{0};

namespace {

constexpr u32 kBucketPlaces = 8;
constexpr u32 kBuckets = kMaxRecordedBlocks / kBucketPlaces;
constexpr u32 kMaxReportedPlaces = 32;  // call stacks printed by one report

struct RecordedBlock {
    u64 size;
    MemoryTag tag;
    u32 frame_count;
    u64 frames[kMaxRecordedFrames];
};

struct BlockTable {
    // Null: free. kPlaceTaken: being filled in. Else the block at blocks[same index].
    std::atomic<std::uintptr_t> addresses[kMaxRecordedBlocks];
    RecordedBlock blocks[kMaxRecordedBlocks];
};
constexpr std::uintptr_t kPlaceTaken = 1;

constinit std::atomic<BlockTable*> g_table{nullptr};  // kept once allocated
constinit std::atomic<u32> g_one_in{0};
constinit std::atomic<u64> g_not_recorded{0};  // picked, but no place was free
constinit MemoryStats g_leak_baseline{};
constinit std::atomic<decltype(CallStackHooks::capture)> g_capture{nullptr};
constinit std::atomic<decltype(CallStackHooks::format)> g_format{nullptr};

u64 leak_address_hash(std::uintptr_t address) noexcept
{
    u64 x = address >> 3;
    x = (x ^ (x >> 33)) * 0xFF51'AFD7'ED55'8CCD;
    x = (x ^ (x >> 33)) * 0xC4CE'B9FE'1A85'EC53;
    return x ^ (x >> 33);
}

// The upper half of the hash picks the blocks, the lower half their buckets.
bool leak_picked(u64 hash, u32 one_in) noexcept
{
    return ((hash >> 32) * one_in) >> 32 == 0;
}

u32 leak_bucket(u64 hash, u32 choice) noexcept
{
    return static_cast<u32>(hash >> (choice * 13)) % kBuckets * kBucketPlaces;
}
static_assert(kBuckets == 1u << 13);

// The place of a recorded block, or kMaxRecordedBlocks. The caller owns the block, so
// it has seen the store that recorded it.
u32 find_recorded(const BlockTable& table, std::uintptr_t address, u64 hash) noexcept
{
    for (u32 choice = 0; choice < 2; ++choice) {
        const u32 bucket = leak_bucket(hash, choice);
        for (u32 place = bucket; place < bucket + kBucketPlaces; ++place) {
            if (table.addresses[place].load(std::memory_order_relaxed) == address) {
                return place;
            }
        }
    }
    return kMaxRecordedBlocks;
}

// Orders blocks so that those from one place in the code are neighbors.
int compare_places(const RecordedBlock& a, const RecordedBlock& b) noexcept
{
    if (a.tag != b.tag) {
        return a.tag < b.tag ? -1 : 1;
    }
    if (a.frame_count != b.frame_count) {
        return a.frame_count < b.frame_count ? -1 : 1;
    }
    return std::memcmp(a.frames, b.frames, a.frame_count * sizeof(u64));
}

struct LeakPlace {
    u32 block;  // one of them
    u32 count;
    u64 bytes;
};

const char* plural_s(i64 count) noexcept
{
    return count == 1 ? "" : "s";
}

void log_leak_place(const BlockTable& table, const LeakPlace& place, char* text, usize capacity) noexcept
{
    const RecordedBlock& block = table.blocks[place.block];
    const auto format = g_format.load(std::memory_order_acquire);
    if (block.frame_count == 0 || format == nullptr) {
        GE_LOG(core, warning, "{} bytes in {} block{} ({}), allocated before call stacks were available", place.bytes,
               place.count, plural_s(place.count), memory_tag_name(block.tag));
        return;
    }
    GE_LOG(core, warning, "{} bytes in {} block{} ({}), allocated at:", place.bytes, place.count, plural_s(place.count),
           memory_tag_name(block.tag));
    text[format(block.frames, block.frame_count, text, capacity)] = '\0';
    for (char* line = text; *line != '\0';) {
        char* const end = line + std::strcspn(line, "\n");
        const bool more = *end != '\0';
        *end = '\0';
        GE_LOG(core, warning, "  {}", static_cast<const char*>(line));
        line = more ? end + 1 : end;
    }
}

void log_recorded_blocks(const BlockTable& table, u32 one_in) noexcept
{
    constexpr usize kTextBytes = 32 * usize{1024};
    // malloc: the engine heap would count these.
    auto* const found = static_cast<u32*>(std::malloc(kMaxRecordedBlocks * sizeof(u32)));
    auto* const places = static_cast<LeakPlace*>(std::malloc(kMaxRecordedBlocks * sizeof(LeakPlace)));
    auto* const text = static_cast<char*>(std::malloc(kTextBytes));
    u32 count = 0;
    if (found != nullptr && places != nullptr && text != nullptr) {
        for (u32 i = 0; i < kMaxRecordedBlocks; ++i) {
            if (table.addresses[i].load(std::memory_order_acquire) > kPlaceTaken) {
                found[count++] = i;
            }
        }
        std::sort(found, found + count,
                  [&table](u32 a, u32 b) { return compare_places(table.blocks[a], table.blocks[b]) < 0; });
        u32 place_count = 0;
        for (u32 i = 0; i < count; ++i) {
            const RecordedBlock& block = table.blocks[found[i]];
            if (i == 0 || compare_places(table.blocks[found[i - 1]], block) != 0) {
                places[place_count++] = LeakPlace{found[i], 0, 0};
            }
            ++places[place_count - 1].count;
            places[place_count - 1].bytes += block.size;
        }
        std::sort(places, places + place_count, [](const LeakPlace& a, const LeakPlace& b) {
            return a.bytes != b.bytes ? a.bytes > b.bytes : a.block < b.block;
        });
        if (one_in > 1 && place_count > 0) {
            GE_LOG(core, warning, "call stacks of about one block in {}:", one_in);
        }
        const u32 shown = place_count < kMaxReportedPlaces ? place_count : kMaxReportedPlaces;
        for (u32 i = 0; i < shown; ++i) {
            log_leak_place(table, places[i], text, kTextBytes);
        }
        if (shown < place_count) {
            GE_LOG(core, warning, "... and {} more places in the code", place_count - shown);
        }
    }
    std::free(text);
    std::free(places);
    std::free(found);
    if (const u64 missed = g_not_recorded.load(std::memory_order_relaxed); missed != 0) {
        GE_LOG(core, warning,
               "{} blocks had no room for their call stack: more than about {} were alive; record fewer "
               "(call_stacks_one_in)",
               missed, kMaxRecordedBlocks);
    }
}

}  // namespace

void record_block(void* ptr, usize size, MemoryTag tag) noexcept
{
    const u32 one_in = g_one_in.load(std::memory_order_relaxed);
    BlockTable* const table = g_table.load(std::memory_order_acquire);
    const auto address = reinterpret_cast<std::uintptr_t>(ptr);
    const u64 hash = leak_address_hash(address);
    if (one_in == 0 || table == nullptr || !leak_picked(hash, one_in)) {
        return;
    }
    for (u32 choice = 0; choice < 2; ++choice) {
        const u32 bucket = leak_bucket(hash, choice);
        for (u32 place = bucket; place < bucket + kBucketPlaces; ++place) {
            std::uintptr_t free_place = 0;
            if (table->addresses[place].load(std::memory_order_relaxed) == 0
                && table->addresses[place].compare_exchange_strong(free_place, kPlaceTaken, std::memory_order_acquire,
                                                                   std::memory_order_relaxed)) {
                RecordedBlock& block = table->blocks[place];
                block.size = size;
                block.tag = tag;
                const auto capture = g_capture.load(std::memory_order_acquire);
                // 2: this function, and the heap function it was called from.
                block.frame_count = capture != nullptr ? capture(block.frames, kMaxRecordedFrames, 2) : 0;
                table->addresses[place].store(address, std::memory_order_release);
                return;
            }
        }
    }
    g_not_recorded.fetch_add(1, std::memory_order_relaxed);
}

void forget_block(void* ptr) noexcept
{
    BlockTable* const table = g_table.load(std::memory_order_acquire);
    if (table == nullptr) {
        return;
    }
    const auto address = reinterpret_cast<std::uintptr_t>(ptr);
    const u32 place = find_recorded(*table, address, leak_address_hash(address));
    if (place != kMaxRecordedBlocks) {
        table->addresses[place].store(0, std::memory_order_release);
    }
}

void resize_block(void* ptr, usize size) noexcept
{
    BlockTable* const table = g_table.load(std::memory_order_acquire);
    if (table == nullptr) {
        return;
    }
    const auto address = reinterpret_cast<std::uintptr_t>(ptr);
    const u32 place = find_recorded(*table, address, leak_address_hash(address));
    if (place != kMaxRecordedBlocks) {
        table->blocks[place].size = size;
    }
}

void set_call_stack_hooks(const CallStackHooks& hooks) noexcept
{
    g_format.store(hooks.format, std::memory_order_release);
    g_capture.store(hooks.capture, std::memory_order_release);
}

void begin_leak_check(const LeakCheckOptions& options) noexcept
{
    g_heap_watch.fetch_and(~kWatchCallStacks, std::memory_order_relaxed);
    g_one_in.store(0, std::memory_order_relaxed);
    g_not_recorded.store(0, std::memory_order_relaxed);
    BlockTable* table = g_table.load(std::memory_order_acquire);
    if (table != nullptr) {
        for (std::atomic<std::uintptr_t>& address : table->addresses) {
            address.store(0, std::memory_order_relaxed);
        }
    }
    if (options.call_stacks_one_in != 0) {
        if (table == nullptr) {
            // 14 MB, taken as places are used. Zero is a table of free places. Not from
            // the engine heap, which would count it.
            static_assert(std::is_trivially_destructible_v<BlockTable>);
            table = static_cast<BlockTable*>(std::calloc(1, sizeof(BlockTable)));
            g_table.store(table, std::memory_order_release);
        }
        if (table != nullptr) {
            g_one_in.store(options.call_stacks_one_in, std::memory_order_relaxed);
            g_heap_watch.fetch_or(kWatchCallStacks, std::memory_order_release);
        } else {
            GE_LOG(core, warning, "leak check: no memory for call stacks");
        }
    }
    g_leak_baseline = memory_stats();
}

LeakReport report_leaks() noexcept
{
    const MemoryStats now = memory_stats();
    LeakReport report;
    i64 blocks[kMemoryTagCount];
    i64 bytes[kMemoryTagCount];
    for (usize tag = 0; tag < kMemoryTagCount; ++tag) {
        blocks[tag] = now.tags[tag].blocks - g_leak_baseline.tags[tag].blocks;
        bytes[tag] = now.tags[tag].bytes - g_leak_baseline.tags[tag].bytes;
        // Without one more block, more bytes are a block from before the check that grew.
        if (blocks[tag] > 0) {
            report.blocks += blocks[tag];
            report.bytes += bytes[tag];
        }
    }
    if (report.blocks == 0) {
        GE_LOG(core, info, "no memory leaks");
        return report;
    }
    GE_LOG(core, warning, "memory leaks: {} block{}, {} bytes not freed", report.blocks, plural_s(report.blocks),
           report.bytes);
    for (usize tag = 0; tag < kMemoryTagCount; ++tag) {
        if (blocks[tag] > 0) {
            GE_LOG(core, warning, "  {}: {} block{}, {} bytes", memory_tag_name(static_cast<MemoryTag>(tag)),
                   blocks[tag], plural_s(blocks[tag]), bytes[tag]);
        }
    }

    const u32 one_in = g_one_in.exchange(0, std::memory_order_relaxed);  // not the report's own blocks
    const BlockTable* const table = g_table.load(std::memory_order_acquire);
    if (one_in != 0 && table != nullptr) {
        log_recorded_blocks(*table, one_in);
        // Looking up names allocates, and keeps some of it: not a leak of the program.
        const MemoryStats after = memory_stats();
        for (usize tag = 0; tag < kMemoryTagCount; ++tag) {
            g_leak_baseline.tags[tag].blocks += after.tags[tag].blocks - now.tags[tag].blocks;
            g_leak_baseline.tags[tag].bytes += after.tags[tag].bytes - now.tags[tag].bytes;
        }
        g_one_in.store(one_in, std::memory_order_relaxed);
    } else {
        GE_LOG(core, warning, "to see where: begin_leak_check({{.call_stacks_one_in = 1}})");
    }
    return report;
}

}  // namespace ge::memory_debug

#endif  // GE_MEMORY_DETAIL
