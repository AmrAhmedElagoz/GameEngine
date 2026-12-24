// Logging (F1.4). See ge/base/Log.h.
//
// Rings. Every engine thread owns one ring of kRingCapacity bytes: the thread
// writes, the writer thread reads (one producer, one consumer, no lock). Other
// threads share g_shared_ring and take turns with g_shared_mutex. An entry is
// an EntryHeader, the text and a '\0', 8-byte aligned, and never wraps: if the
// end of the ring has no room for the largest entry, the producer fills it with
// a padding entry (or leaves it, if not even a header fits) and starts at 0.
// write_pos and read_pos count bytes and only grow; offset = pos % capacity.
//
// Order. Each entry carries a stamp: the steady clock (CLOCK_MONOTONIC, QPC),
// read by the producer just before it publishes the entry, after an LFENCE (no
// earlier instruction is still running), and raised above the stamp of the
// previous message logged with the same per-fiber context. A pass of the
// writer first reads the clock (limit), then an LFENCE, then each ring's
// write_pos, and writes only entries stamped below the limit, merged by stamp
// (equal stamps: in ring order). There is no shared counter, so threads that
// log at once share no cache line (a fetch_add on one cost 184 ns per message
// at 16 threads; base/KT.md, 2026-12-24).
//
// Why a job's messages never come out of order. A job logs A, then (on this or
// another thread, after wait()) B, with the same context. (1) stamp_A <
// stamp_B: B's stamp is raised above A's through the context, whatever the
// clock's resolution. (2) A pass that writes B also sees A: B is written only
// if stamp_B < limit. stamp_B is at least the clock value B read, so B read
// the clock before the writer did (the clock is monotonic across CPUs). B's
// LFENCE ran only after every earlier load had completed, including the one
// that handed the job over, so A's write_pos store was already visible then.
// The writer's LFENCE keeps its ring loads after its clock read, so it sees A.
// (3) Each ring is read in order, so per-thread order holds too.
//
// What this does not promise: two threads with their own contexts, one
// signalling the other between their messages, come out in either order when
// both stamps fall in the same clock tick (1 ns on bare-metal Linux, 100 ns on
// Windows and under Hyper-V). Entries at or above the limit wait for the next
// pass.
//
// Lock order: g_registry_mutex before g_sink_mutex; never the other way.

#include "log/LogInternal.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <thread>

#include <emmintrin.h>  // _mm_lfence (SSE2: every x86-64 CPU)

#include <fmt/format.h>

#include "assert/AssertInternal.h"
#include "ge/base/Allocator.h"
#include "ge/base/Assert.h"
#include "ge/base/Bits.h"
#include "ge/base/FiberContext.h"
#include "ge/base/LogWriter.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Utility.h"

namespace ge {

GE_DEFINE_LOG_CATEGORY(core, info);

namespace {

constexpr usize kRingCapacity = 64 * usize{1024};
constexpr usize kMaxText = 1024;  // bytes of text in one message, prefix and cut mark included
constexpr usize kMaxPrefix = 128;
constexpr usize kThreadNameCapacity = 16;  // 15 bytes and '\0'
constexpr usize kMaxRings = 256;
constexpr usize kMaxSinks = 8;
constexpr usize kLineCapacity = kMaxText + 256;
constexpr u32 kPadding = 0xFFFFFFFFu;     // EntryHeader::text_length of a padding entry
constexpr u64 kWriterIdleNs = 2'000'000;  // the writer looks at the rings at least every 2 ms
constexpr u64 kWaitStepNs = 1'000'000;    // waiting producers and flushes look again every 1 ms
constexpr int kReportWaitSteps = 1000;    // an assert report waits at most about a second
constexpr usize kWakeBatch = 64;          // a long pass wakes waiting producers this often
constexpr char kCutMark[] = " [cut]";
constexpr usize kCutMarkLength = sizeof(kCutMark) - 1;

struct EntryHeader {
    u64 stamp;  // the order key and the time: steady clock, ns, absolute
    const LogCategory* category;
    const detail::LogSite* site;
    u32 size;         // the whole entry, header included, a multiple of 8
    u32 text_length;  // kPadding: padding up to the end of the ring
};
static_assert(sizeof(EntryHeader) % 8 == 0, "entries stay 8-byte aligned");

constexpr usize kMaxEntry = align_up(sizeof(EntryHeader) + kMaxText + 1, usize{8});
static_assert(kRingCapacity % 8 == 0 && kMaxEntry * 8 <= kRingCapacity, "a ring holds several of the largest entries");

struct LogRing {
    alignas(GE_FALSE_SHARING_SIZE) std::atomic<u64> write_pos{0};     // written by the producer
    u64 cached_read_pos = 0;                                          // the producer's last look at read_pos
    alignas(GE_FALSE_SHARING_SIZE) std::atomic<u64> read_pos{0};      // written by the consumer
    alignas(GE_FALSE_SHARING_SIZE) std::atomic<bool> retired{false};  // the thread exited; the writer frees the ring
    char thread_name[kThreadNameCapacity] = {};
    alignas(8) unsigned char data[kRingCapacity];
};

// Ring slots of engine threads. Claimed and cleared under g_registry_mutex; the
// writer reads them without it (only the writer, or a thread under the mutex
// while no writer runs, frees a ring).
constinit std::atomic<LogRing*> g_rings[kMaxRings] = {};
LogRing g_shared_ring;  // threads without a ring of their own
std::mutex g_registry_mutex;
std::mutex g_shared_mutex;
std::mutex g_sink_mutex;  // the sinks, and everything that calls them

LogSink g_sinks[kMaxSinks];
usize g_sink_count = 0;
constinit std::atomic<bool> g_console_enabled{true};
constinit std::atomic<bool> g_console_colors{false};

LogWaitHooks g_wait_hooks;  // set while no writer runs

constinit std::atomic<bool> g_writer_running{false};
constinit std::atomic<bool> g_stop_requested{false};
constinit std::atomic<u32> g_writer_wake{0};  // bumped to wake the writer
constinit std::atomic<u32> g_progress{0};     // bumped by the writer when someone waits for it
constinit std::atomic<u32> g_waiters{0};      // producers waiting for space, flushes waiting for the writer

constinit thread_local LogRing* t_ring = nullptr;
constinit thread_local char t_thread_name[kThreadNameCapacity] = {};
constinit thread_local bool t_is_writer = false;
constinit thread_local bool t_in_sink = false;  // inside emit(): a sink that logs goes to stderr
constinit thread_local bool t_draining = false;

// --- Time ---------------------------------------------------------------------------

u64 now_ns() noexcept
{
    return static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// Log time 0. Set by this file's dynamic initialization at the latest; a
// message from an earlier static initializer shows time 0.
u64 start_ns() noexcept
{
    static const u64 start = now_ns();
    return start;
}
[[maybe_unused]] const u64 g_start_at_initialization = start_ns();

u64 since_start(u64 time) noexcept
{
    const u64 start = start_ns();
    return time > start ? time - start : 0;
}

// A producer's stamp for an entry it is about to publish (see Order above):
// the clock, read only after every earlier instruction has completed, and
// later than the previous message logged with this context.
u64 publish_stamp(FiberContext* context) noexcept
{
    GE_COMPILER_BARRIER();
    _mm_lfence();
    u64 stamp = now_ns();
    if (context != nullptr) {
        if (stamp <= context->log.last_stamp) {
            stamp = context->log.last_stamp + 1;
        }
        context->log.last_stamp = stamp;
    }
    return stamp;
}

// The writer's limit for one pass: the clock, read before any ring.
u64 writer_limit() noexcept
{
    const u64 limit = now_ns();
    _mm_lfence();
    GE_COMPILER_BARRIER();
    return limit;
}

// --- Waiting --------------------------------------------------------------------------

void wait_for(const std::atomic<u32>& value, u32 expected, u64 timeout_ns) noexcept
{
    if (g_wait_hooks.wait != nullptr) {
        static_cast<void>(g_wait_hooks.wait(value, expected, timeout_ns));
        return;
    }
    if (value.load(std::memory_order_acquire) == expected) {
        std::this_thread::sleep_for(std::chrono::nanoseconds(ge::min(timeout_ns, kWaitStepNs)));
    }
}

void wake_all(const std::atomic<u32>& value) noexcept
{
    if (g_wait_hooks.wake_all != nullptr) {
        g_wait_hooks.wake_all(value);
    }
}

void wake_writer() noexcept
{
    g_writer_wake.fetch_add(1, std::memory_order_release);
    wake_all(g_writer_wake);
}

void wake_waiters() noexcept
{
    if (g_waiters.load(std::memory_order_seq_cst) != 0) {
        g_progress.fetch_add(1, std::memory_order_release);
        wake_all(g_progress);
    }
}

// --- Text ---------------------------------------------------------------------------

// Cuts text to at most capacity bytes without splitting a UTF-8 sequence.
usize utf8_cut(const char* text, usize length, usize capacity) noexcept
{
    if (length <= capacity) {
        return length;
    }
    usize cut = capacity;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return cut;
}

// "[prefix] message" into out (kMaxText + 1 bytes), null-terminated; a longer
// text is cut and ends with the cut mark. Returns the length.
usize format_text(char* out, fmt::string_view format, fmt::format_args args) noexcept
{
    usize length = 0;
    if (const FiberContext* context = current_fiber_context(); context != nullptr && context->log.prefix != nullptr) {
        const char* prefix = context->log.prefix;
        const usize prefix_length = utf8_cut(prefix, std::strlen(prefix), kMaxPrefix);
        out[length++] = '[';
        std::memcpy(out + length, prefix, prefix_length);
        length += prefix_length;
        out[length++] = ']';
        out[length++] = ' ';
    }
    const auto result = fmt::vformat_to_n(out + length, kMaxText - length, format, args);
    usize total = length + result.size;
    if (total > kMaxText) {
        total = utf8_cut(out, kMaxText, kMaxText - kCutMarkLength);
        std::memcpy(out + total, kCutMark, kCutMarkLength);
        total += kCutMarkLength;
    }
    out[total] = '\0';
    return total;
}

const char* current_thread_name() noexcept
{
    return t_thread_name[0] != '\0' ? t_thread_name : "-";
}

// "[    12.345678] [warning] [render] [worker 3] text\n"
usize format_line(char (&line)[kLineCapacity], const LogRecord& record) noexcept
{
    const auto result = fmt::format_to_n(line, kLineCapacity - 1, "[{:>6}.{:06}] [{}] [{}] [{}] {}\n",
                                         record.time_ns / 1'000'000'000u, (record.time_ns / 1'000u) % 1'000'000u,
                                         log_level_name(record.level), record.category, record.thread_name,
                                         fmt::string_view(record.text, record.text_length));
    usize length = result.size;
    if (length > kLineCapacity - 1) {
        length = kLineCapacity - 1;
        line[length - 1] = '\n';
    }
    line[length] = '\0';
    return length;
}

// --- Sinks (g_sink_mutex held) -----------------------------------------------------------

const char* console_color(LogLevel level) noexcept
{
    switch (level) {
    case LogLevel::fatal:
    case LogLevel::error: return "\x1b[31m";
    case LogLevel::warning: return "\x1b[33m";
    case LogLevel::debug:
    case LogLevel::trace: return "\x1b[2m";
    case LogLevel::info: break;
    }
    return nullptr;
}

void console_write(const LogRecord& record, const char* line, usize length) noexcept
{
    const char* color = g_console_colors.load(std::memory_order_relaxed) ? console_color(record.level) : nullptr;
    if (color == nullptr || length == 0) {
        std::fwrite(line, 1, length, stderr);
        return;
    }
    // One write per line: color, the line without its '\n', reset, '\n'.
    char colored[kLineCapacity + 16];
    const auto result = fmt::format_to_n(colored, sizeof(colored), "{}{}\x1b[0m\n", color,
                                         fmt::string_view(line, length - 1));
    const usize size = ge::min(result.size, sizeof(colored));
    std::fwrite(colored, 1, size, stderr);
}

void emit(const LogRecord& record, const char* line, usize length) noexcept
{
    t_in_sink = true;
    if (g_console_enabled.load(std::memory_order_relaxed)) {
        console_write(record, line, length);
    }
    for (usize i = 0; i < g_sink_count; ++i) {
        g_sinks[i].write(g_sinks[i].user, record, line, length);
    }
    t_in_sink = false;
}

void emit_record(const LogRecord& record) noexcept
{
    char line[kLineCapacity];
    const usize length = format_line(line, record);
    emit(record, line, length);
}

void flush_sinks() noexcept
{
    t_in_sink = true;
    std::fflush(stderr);
    for (usize i = 0; i < g_sink_count; ++i) {
        if (g_sinks[i].flush != nullptr) {
            g_sinks[i].flush(g_sinks[i].user);
        }
    }
    t_in_sink = false;
}

// A message that cannot go through the sinks (logged inside a sink).
void write_stderr(const LogRecord& record) noexcept
{
    char line[kLineCapacity];
    const usize length = format_line(line, record);
    std::fwrite(line, 1, length, stderr);
}

// --- Producer -------------------------------------------------------------------------

EntryHeader* header_at(LogRing& ring, usize offset) noexcept
{
    return std::launder(reinterpret_cast<EntryHeader*>(ring.data + offset));
}

// Waits until the ring has needed bytes free past write. False if the writer
// stopped meanwhile.
bool wait_for_space(LogRing& ring, u64 write, u64 needed) noexcept
{
    g_waiters.fetch_add(1, std::memory_order_seq_cst);
    bool space = true;
    for (;;) {
        const u32 seen = g_progress.load(std::memory_order_acquire);
        ring.cached_read_pos = ring.read_pos.load(std::memory_order_seq_cst);
        if (kRingCapacity - (write - ring.cached_read_pos) >= needed) {
            break;
        }
        if (!g_writer_running.load(std::memory_order_acquire)) {
            space = false;
            break;
        }
        wake_writer();
        wait_for(g_progress, seen, kWaitStepNs);
    }
    g_waiters.fetch_sub(1, std::memory_order_relaxed);
    return space;
}

struct Reservation {
    u64 write;     // write_pos before this entry
    u64 position;  // where the entry starts, after any padding
};

// Room for the largest entry at the write position, never across the end.
bool reserve(LogRing& ring, Reservation& reservation) noexcept
{
    const u64 write = ring.write_pos.load(std::memory_order_relaxed);
    const usize offset = write % kRingCapacity;
    const usize tail = kRingCapacity - offset;
    const usize padding = tail < kMaxEntry ? tail : 0;
    const u64 needed = padding + kMaxEntry;
    if (kRingCapacity - (write - ring.cached_read_pos) < needed) {
        ring.cached_read_pos = ring.read_pos.load(std::memory_order_acquire);
        if (kRingCapacity - (write - ring.cached_read_pos) < needed && !wait_for_space(ring, write, needed)) {
            return false;
        }
    }
    if (padding != 0 && tail >= sizeof(EntryHeader)) {
        ::new (ring.data + offset) EntryHeader{0, nullptr, nullptr, static_cast<u32>(tail), kPadding};
    }
    reservation = {write, write + padding};
    return true;
}

void write_to_ring(LogRing& ring, const Reservation& reservation, const LogCategory& category,
                   const detail::LogSite& site, fmt::string_view format, fmt::format_args args) noexcept
{
    const usize offset = reservation.position % kRingCapacity;
    char* text = reinterpret_cast<char*>(ring.data + offset + sizeof(EntryHeader));
    const usize length = format_text(text, format, args);
    const u32 size = static_cast<u32>(align_up(sizeof(EntryHeader) + length + 1, usize{8}));
    const u64 stamp = publish_stamp(current_fiber_context());
    ::new (ring.data + offset) EntryHeader{stamp, &category, &site, size, static_cast<u32>(length)};
    const u64 end = reservation.position + size;
    ring.write_pos.store(end, std::memory_order_release);

    // Wake the writer when the ring passes half full; otherwise it comes by
    // itself within kWriterIdleNs. One wake per crossing, not per message.
    constexpr u64 kHalf = kRingCapacity / 2;
    if (reservation.write - ring.cached_read_pos < kHalf && end - ring.cached_read_pos >= kHalf) {
        wake_writer();
    }
}

void write_direct(const LogCategory& category, const detail::LogSite& site, fmt::string_view format,
                  fmt::format_args args) noexcept
{
    const u64 time = now_ns();
    char text[kMaxText + 1];
    const usize length = format_text(text, format, args);
    const LogRecord record{time,      since_start(time),     site.level, category.name(), site.file,
                           site.line, current_thread_name(), text,       length};
    if (t_in_sink) {
        write_stderr(record);
        return;
    }
    const std::scoped_lock lock(g_sink_mutex);
    emit_record(record);
}

// --- Consumer -------------------------------------------------------------------------

struct Cursor {
    LogRing* ring;
    u64 read;
    u64 write;
    u64 published;  // the read_pos last stored
};

// Moves past padding and an end of the ring too small for a header.
void skip_padding(Cursor& cursor) noexcept
{
    while (cursor.read < cursor.write) {
        const usize offset = cursor.read % kRingCapacity;
        const usize tail = kRingCapacity - offset;
        if (tail < sizeof(EntryHeader)) {
            cursor.read += tail;
            continue;
        }
        const EntryHeader* header = header_at(*cursor.ring, offset);
        if (header->text_length != kPadding) {
            return;
        }
        cursor.read += header->size;
    }
}

void publish(Cursor& cursor) noexcept
{
    if (cursor.read != cursor.published) {
        cursor.ring->read_pos.store(cursor.read, std::memory_order_seq_cst);
        cursor.published = cursor.read;
    }
}

void emit_entry(const Cursor& cursor, const EntryHeader& header) noexcept
{
    const char* name = cursor.ring->thread_name[0] != '\0' ? cursor.ring->thread_name : "-";
    const LogRecord record{header.stamp,
                           since_start(header.stamp),
                           header.site->level,
                           header.category->name(),
                           header.site->file,
                           header.site->line,
                           name,
                           reinterpret_cast<const char*>(&header + 1),
                           header.text_length};
    emit_record(record);
}

// Writes the cursors' entries stamped below limit to the sinks, merged by stamp
// (equal stamps in cursor order), and frees their space as it goes. Returns how
// many it wrote.
usize drain(Cursor* cursors, usize count, u64 limit) noexcept
{
    usize written = 0;
    const std::scoped_lock lock(g_sink_mutex);
    t_draining = true;
    for (;;) {
        Cursor* best = nullptr;
        const EntryHeader* best_header = nullptr;
        for (usize i = 0; i < count; ++i) {
            Cursor& cursor = cursors[i];
            skip_padding(cursor);
            if (cursor.read == cursor.write) {
                continue;
            }
            const EntryHeader* header = header_at(*cursor.ring, cursor.read % kRingCapacity);
            if (header->stamp < limit && (best == nullptr || header->stamp < best_header->stamp)) {
                best = &cursor;
                best_header = header;
            }
        }
        if (best == nullptr) {
            break;
        }
        emit_entry(*best, *best_header);
        best->read += best_header->size;
        publish(*best);
        if (++written % kWakeBatch == 0) {
            wake_waiters();
        }
    }
    for (usize i = 0; i < count; ++i) {
        publish(cursors[i]);
    }
    if (written != 0) {
        flush_sinks();
    }
    t_draining = false;
    return written;
}

Cursor cursor_for(LogRing& ring) noexcept
{
    const u64 read = ring.read_pos.load(std::memory_order_relaxed);
    return Cursor{&ring, read, ring.write_pos.load(std::memory_order_acquire), read};
}

void free_ring(LogRing* ring) noexcept
{
    ring->~LogRing();
    detail::heap_deallocate(ring, sizeof(LogRing), MemoryTag::log);
}

// Frees the rings of exited threads once they are empty (writer thread).
void free_retired_rings() noexcept
{
    for (std::atomic<LogRing*>& slot : g_rings) {
        LogRing* ring = slot.load(std::memory_order_acquire);
        if (ring == nullptr || !ring->retired.load(std::memory_order_acquire)
            || ring->read_pos.load(std::memory_order_relaxed) != ring->write_pos.load(std::memory_order_acquire)) {
            continue;
        }
        {
            const std::scoped_lock lock(g_registry_mutex);
            slot.store(nullptr, std::memory_order_release);
        }
        free_ring(ring);
    }
}

// One pass of the writer over every ring. Returns whether it wrote anything.
bool drain_pass() noexcept
{
    const u64 limit = writer_limit();
    Cursor cursors[kMaxRings + 1];
    usize count = 0;
    cursors[count++] = cursor_for(g_shared_ring);
    for (std::atomic<LogRing*>& slot : g_rings) {
        if (LogRing* ring = slot.load(std::memory_order_acquire); ring != nullptr) {
            cursors[count++] = cursor_for(*ring);
        }
    }
    const usize written = drain(cursors, count, limit);
    free_retired_rings();
    wake_waiters();
    return written != 0;
}

// Writes everything in a ring nobody else reads (no writer runs, registry held).
void drain_ring_now(LogRing& ring) noexcept
{
    Cursor cursor = cursor_for(ring);
    static_cast<void>(drain(&cursor, 1, ~u64{0}));
}

// --- Flush ------------------------------------------------------------------------------

struct FlushTarget {
    LogRing* ring;
    usize slot;  // kMaxRings: the shared ring
    u64 position;
};

bool targets_reached(const FlushTarget* targets, usize count) noexcept
{
    const std::scoped_lock lock(g_registry_mutex);  // a ring is freed only with it held
    for (usize i = 0; i < count; ++i) {
        const FlushTarget& target = targets[i];
        if (target.slot != kMaxRings && g_rings[target.slot].load(std::memory_order_relaxed) != target.ring) {
            continue;  // freed: it was empty
        }
        if (target.ring->read_pos.load(std::memory_order_acquire) < target.position) {
            return false;
        }
    }
    return true;
}

// Waits until the writer wrote what is in the rings now; max_steps of about a
// millisecond each, 0 for no limit. Does not flush the sinks.
void wait_for_writer(int max_steps) noexcept
{
    if (t_in_sink || t_draining) {
        return;  // called from inside a drain: the rest of that pass follows
    }
    if (t_is_writer) {
        while (drain_pass()) {
        }
        return;
    }
    if (!g_writer_running.load(std::memory_order_acquire)) {
        return;  // messages went straight to the sinks
    }
    FlushTarget targets[kMaxRings + 1];
    usize count = 0;
    targets[count++] = {&g_shared_ring, kMaxRings, g_shared_ring.write_pos.load(std::memory_order_acquire)};
    {
        const std::scoped_lock lock(g_registry_mutex);
        for (usize slot = 0; slot < kMaxRings; ++slot) {
            if (LogRing* ring = g_rings[slot].load(std::memory_order_relaxed); ring != nullptr) {
                targets[count++] = {ring, slot, ring->write_pos.load(std::memory_order_acquire)};
            }
        }
    }
    g_waiters.fetch_add(1, std::memory_order_seq_cst);
    for (int step = 0;; ++step) {
        const u32 seen = g_progress.load(std::memory_order_acquire);
        if (targets_reached(targets, count) || !g_writer_running.load(std::memory_order_acquire)
            || (max_steps > 0 && step >= max_steps)) {
            break;
        }
        wake_writer();
        wait_for(g_progress, seen, kWaitStepNs);
    }
    g_waiters.fetch_sub(1, std::memory_order_relaxed);
}

}  // namespace

const char* log_level_name(LogLevel level) noexcept
{
    switch (level) {
    case LogLevel::fatal: return "fatal";
    case LogLevel::error: return "error";
    case LogLevel::warning: return "warning";
    case LogLevel::info: return "info";
    case LogLevel::debug: return "debug";
    case LogLevel::trace: return "trace";
    }
    return "?";
}

bool add_log_sink(const LogSink& sink) noexcept
{
    GE_ASSERT(sink.write != nullptr, "a log sink needs a write function");
    const std::scoped_lock lock(g_sink_mutex);
    if (g_sink_count == kMaxSinks) {
        return false;
    }
    g_sinks[g_sink_count++] = sink;
    return true;
}

void remove_log_sink(const LogSink& sink) noexcept
{
    const std::scoped_lock lock(g_sink_mutex);
    for (usize i = 0; i < g_sink_count; ++i) {
        if (g_sinks[i].write == sink.write && g_sinks[i].user == sink.user) {
            for (usize j = i + 1; j < g_sink_count; ++j) {
                g_sinks[j - 1] = g_sinks[j];
            }
            --g_sink_count;
            return;
        }
    }
}

void set_log_console_enabled(bool enabled) noexcept
{
    g_console_enabled.store(enabled, std::memory_order_relaxed);
}

void set_log_console_colors(bool enabled) noexcept
{
    g_console_colors.store(enabled, std::memory_order_relaxed);
}

// No assert while g_registry_mutex is held: the report waits for the writer,
// which takes it.
void set_log_wait_hooks(const LogWaitHooks& hooks) noexcept
{
    bool running = false;
    {
        const std::scoped_lock lock(g_registry_mutex);
        running = g_writer_running.load(std::memory_order_relaxed);
        if (!running) {
            g_wait_hooks = hooks;
        }
    }
    GE_ASSERT(!running, "set_log_wait_hooks() while the log writer runs");
}

void run_log_writer() noexcept
{
    bool already_running = false;
    {
        const std::scoped_lock lock(g_registry_mutex);
        already_running = g_writer_running.load(std::memory_order_relaxed);
        if (!already_running) {
            // A stop already requested stays: os may stop the writer before its
            // thread gets here, and clearing the request would lose that stop (the
            // join would never return). The writer clears it when it finishes.
            g_writer_running.store(true, std::memory_order_release);
        }
    }
    if (already_running) {
        GE_ASSERT(false, "run_log_writer(): a log writer already runs");
        return;
    }
    t_is_writer = true;
    for (;;) {
        const u32 seen = g_writer_wake.load(std::memory_order_acquire);
        const bool wrote = drain_pass();
        if (g_stop_requested.load(std::memory_order_acquire)) {
            break;
        }
        if (!wrote) {
            wait_for(g_writer_wake, seen, kWriterIdleNs);
        }
    }
    // Stopping: write what is left until a pass finds nothing.
    while (drain_pass()) {
    }
    {
        // From here on, producers write straight to the sinks, and threads that
        // exit write and free their own rings. Rings retired before that are
        // still this thread's to empty and free.
        const std::scoped_lock lock(g_registry_mutex);
        g_writer_running.store(false, std::memory_order_release);
        g_stop_requested.store(false, std::memory_order_relaxed);  // this stop is done
        for (std::atomic<LogRing*>& slot : g_rings) {
            LogRing* ring = slot.load(std::memory_order_relaxed);
            if (ring != nullptr && ring->retired.load(std::memory_order_acquire)) {
                drain_ring_now(*ring);
                slot.store(nullptr, std::memory_order_relaxed);
                free_ring(ring);
            }
        }
    }
    {
        Cursor cursor = cursor_for(g_shared_ring);
        static_cast<void>(drain(&cursor, 1, ~u64{0}));
    }
    g_progress.fetch_add(1, std::memory_order_release);  // waiting producers see the writer gone
    wake_all(g_progress);
    t_is_writer = false;
}

void stop_log_writer() noexcept
{
    g_stop_requested.store(true, std::memory_order_release);
    wake_writer();
}

bool log_writer_running() noexcept
{
    return g_writer_running.load(std::memory_order_acquire);
}

void flush_log() noexcept
{
    wait_for_writer(0);
    if (t_in_sink) {
        return;
    }
    const std::scoped_lock lock(g_sink_mutex);
    flush_sinks();
}

namespace detail {

void log_message(const LogCategory& category, const LogSite& site, fmt::string_view format,
                 fmt::format_args args) noexcept
{
    if (t_in_sink || t_is_writer || !g_writer_running.load(std::memory_order_acquire)) {
        write_direct(category, site, format, args);
    } else {
        LogRing* ring = t_ring;
        std::unique_lock<std::mutex> shared_lock;
        if (ring == nullptr) {
            shared_lock = std::unique_lock<std::mutex>(g_shared_mutex);
            ring = &g_shared_ring;
        }
        Reservation reservation{};
        if (reserve(*ring, reservation)) {
            write_to_ring(*ring, reservation, category, site, format, args);
        } else {
            if (shared_lock.owns_lock()) {
                shared_lock.unlock();
            }
            write_direct(category, site, format, args);
        }
    }
    if (site.level == LogLevel::fatal) {
        flush_log();
        stop_after_fatal_log();
    }
}

void log_thread_start(const char* name) noexcept
{
    const usize name_length = utf8_cut(name, std::strlen(name), kThreadNameCapacity - 1);
    std::memcpy(t_thread_name, name, name_length);
    t_thread_name[name_length] = '\0';

    void* memory = heap_allocate(sizeof(LogRing), alignof(LogRing), MemoryTag::log);
    auto* ring = ::new (memory) LogRing;
    std::memcpy(ring->thread_name, t_thread_name, kThreadNameCapacity);
    {
        const std::scoped_lock lock(g_registry_mutex);
        for (std::atomic<LogRing*>& slot : g_rings) {
            if (slot.load(std::memory_order_relaxed) == nullptr) {
                slot.store(ring, std::memory_order_release);
                t_ring = ring;
                return;
            }
        }
    }
    free_ring(ring);  // every slot taken: this thread uses the shared ring
}

void log_thread_exit() noexcept
{
    LogRing* ring = t_ring;
    t_ring = nullptr;
    if (ring == nullptr) {
        return;
    }
    const std::scoped_lock lock(g_registry_mutex);
    if (g_writer_running.load(std::memory_order_relaxed)) {
        ring->retired.store(true, std::memory_order_release);  // the writer empties and frees it
        return;
    }
    // No writer: write what is left (logged while the writer stopped), then free.
    drain_ring_now(*ring);
    for (std::atomic<LogRing*>& slot : g_rings) {
        if (slot.load(std::memory_order_relaxed) == ring) {
            slot.store(nullptr, std::memory_order_relaxed);
            break;
        }
    }
    free_ring(ring);
}

void log_write_report(LogLevel level, const char* text, usize length) noexcept
{
    const u64 time = now_ns();
    const LogRecord record{time, since_start(time), level, "assert", "", 0, current_thread_name(), text, length};
    if (t_in_sink || t_draining) {
        std::fwrite(text, 1, length, stderr);  // this thread holds the sinks
        std::fflush(stderr);
        return;
    }
    wait_for_writer(kReportWaitSteps);
    std::unique_lock<std::mutex> lock(g_sink_mutex, std::defer_lock);
    for (int step = 0; step < kReportWaitSteps && !lock.try_lock(); ++step) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!lock.owns_lock()) {
        std::fwrite(text, 1, length, stderr);  // the writer is stuck in a sink
        std::fflush(stderr);
        return;
    }
    emit(record, text, length);
    flush_sinks();
}

}  // namespace detail
}  // namespace ge
