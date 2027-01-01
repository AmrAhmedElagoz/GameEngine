#pragma once

// Where jobs wait until a worker runs them (F6.4).
//
//   JobSlot         one job: 64 bytes, copied into the queue and out of it
//   JobDeque        a thread's own jobs of one priority. The thread adds and takes at the
//                   bottom, the newest first, whose data is still in its CPU cache;
//                   other threads steal at the top, the oldest first. A Chase-Lev deque
//                   of a fixed size, without a lock.
//   InjectionQueue  jobs of one priority from threads that have no deque (the I/O
//                   thread), first in, first out, behind a lock; also of a fixed size.
//                   Main-thread jobs (F6.7) have one, too
//   ThreadMask      one bit per thread
//
// Every operation on JobDeque's top and bottom that another thread's decision depends on
// is seq_cst, instead of the usual fences: ThreadSanitizer understands that, and on x86
// it costs the same, one locked instruction per push and per pop.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "ge/base/Assert.h"
#include "ge/base/Bits.h"
#include "ge/base/Compiler.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Types.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Sync.h"

namespace ge::jobs::detail {

struct JobFiber;

inline constexpr u32 kPriorities = 3;

struct alignas(GE_CACHE_LINE) JobSlot {
    // First, so that it is aligned for every capture that Jobs.h allows. For a JobDecl:
    // its data pointer.
    unsigned char capture[kInlineCaptureBytes];
    // InlineInvoke; JobDecl's JobEntry if kIsDecl is set; the JobFiber if kIsResume is.
    std::uintptr_t function;
    // The Counter's address, and in its low bits, which a Counter's alignment leaves 0,
    // the JobOptions and the kinds below.
    std::uintptr_t tail;

    static constexpr std::uintptr_t kPriorityMask = 0b0011;
    static constexpr std::uintptr_t kLargeStack = 0b0100;
    static constexpr std::uintptr_t kIsDecl = 0b1000;
    static constexpr std::uintptr_t kIsResume = 0b1'0000;  // not a job: a waiting one that can go on
    static constexpr std::uintptr_t kOnMain = 0b10'0000;   // from run_on_main()
    static constexpr std::uintptr_t kLowBits = alignof(Counter) - 1;
    static_assert(alignof(Counter) >= 64 && (kPriorityMask | kLargeStack | kIsDecl | kIsResume | kOnMain) <= kLowBits);

    [[nodiscard]] static std::uintptr_t make_tail(Counter* counter, const JobOptions& options) noexcept
    {
        return reinterpret_cast<std::uintptr_t>(counter) | static_cast<std::uintptr_t>(options.priority)
            | (options.stack == JobStack::large ? kLargeStack : 0);
    }
    [[nodiscard]] static JobSlot make_decl(const JobDecl& decl, Counter* counter) noexcept
    {
        JobSlot job = {};
        std::memcpy(job.capture, static_cast<const void*>(&decl.data), sizeof(decl.data));
        job.function = reinterpret_cast<std::uintptr_t>(decl.entry);
        job.tail = make_tail(counter, decl.options) | kIsDecl;
        return job;
    }
    [[nodiscard]] static JobSlot make_resume(JobFiber& fiber, Priority priority) noexcept
    {
        JobSlot job = {};
        job.function = reinterpret_cast<std::uintptr_t>(&fiber);
        job.tail = static_cast<std::uintptr_t>(priority) | kIsResume;
        return job;
    }

    [[nodiscard]] static Counter* counter_of(std::uintptr_t tail) noexcept
    {
        return reinterpret_cast<Counter*>(tail & ~kLowBits);
    }

    [[nodiscard]] Counter* counter() const noexcept { return counter_of(tail); }
    [[nodiscard]] bool needs_large_stack() const noexcept { return (tail & kLargeStack) != 0; }
    [[nodiscard]] Priority priority() const noexcept { return static_cast<Priority>(tail & kPriorityMask); }
    [[nodiscard]] bool is_on_main() const noexcept { return (tail & kOnMain) != 0; }
    // A job for the loop's own stack that any thread may run: the usual kind.
    [[nodiscard]] bool is_plain() const noexcept { return (tail & (kLargeStack | kIsResume | kOnMain)) == 0; }
    // The fiber to go on with, or null if this is a job.
    [[nodiscard]] JobFiber* resumes() const noexcept
    {
        return (tail & kIsResume) != 0 ? reinterpret_cast<JobFiber*>(function) : nullptr;
    }

    void call() const
    {
        if ((tail & kIsDecl) != 0) {
            void* data = nullptr;
            std::memcpy(static_cast<void*>(&data), capture, sizeof(data));
            reinterpret_cast<JobEntry>(function)(data);
        } else {
            reinterpret_cast<InlineInvoke>(function)(capture);
        }
    }
};
static_assert(sizeof(JobSlot) == 64);

class JobDeque : NonMovable {
public:
    static constexpr u32 kWords = sizeof(JobSlot) / sizeof(u64);

    enum class Steal : u8 {
        taken,
        empty,
        lost,  // another thread took the same job; try again
    };

    constexpr JobDeque() noexcept = default;

    // words: capacity * kWords of them, uninitialized; capacity is a power of two.
    void init(u64* words, u32 capacity) noexcept
    {
        GE_ASSERT(has_single_bit(capacity));
        m_words = words;
        m_mask = capacity - 1;
    }

    // --- The owner ------------------------------------------------------------------------

    // Adds count jobs, made by make_slot(i). False if they do not fit; then none is added.
    // Afterwards the owner can check whether others know about its jobs: they do not miss
    // each other (seq_cst).
    template <class MakeSlot>
    [[nodiscard]] bool push(u32 count, const MakeSlot& make_slot) noexcept
    {
        const i64 bottom = m_bottom.load(std::memory_order_relaxed);
#if !defined(GE_BUILD_SHIPPING)
        m_top_seen = m_top.load(std::memory_order_acquire);  // for the exact peak
#endif
        const i64 capacity = i64{m_mask} + 1;
        if (bottom + count - m_top_seen > capacity) {
            m_top_seen = m_top.load(std::memory_order_acquire);
            if (bottom + count - m_top_seen > capacity) {
                return false;
            }
        }
        for (u32 i = 0; i < count; ++i) {
            write(bottom + i, make_slot(i));
        }
        m_bottom.store(bottom + count, std::memory_order_seq_cst);
#if !defined(GE_BUILD_SHIPPING)
        if (const auto length = static_cast<u32>(bottom + count - m_top_seen);
            length > m_peak.load(std::memory_order_relaxed)) {
            m_peak.store(length, std::memory_order_relaxed);
        }
#endif
        return true;
    }

    // The newest job.
    [[nodiscard]] bool pop(JobSlot& job) noexcept
    {
        const i64 bottom = m_bottom.load(std::memory_order_relaxed) - 1;
        // Only the owner adds jobs, so an old value of top cannot hide one.
        if (m_top.load(std::memory_order_relaxed) > bottom) {
            return false;
        }
        m_bottom.store(bottom, std::memory_order_seq_cst);
        i64 top = m_top.load(std::memory_order_seq_cst);
        if (top < bottom) {  // more than one left: no thief can reach this one
            read(bottom, job);
            return true;
        }
        // The last one: whoever moves top gets it.
        bool won = false;
        if (top == bottom) {
            read(bottom, job);
            won = m_top.compare_exchange_strong(top, top + 1, std::memory_order_seq_cst);
        }
        m_bottom.store(bottom + 1, std::memory_order_release);
        return won;
    }

    // JobSlot::tail of the job that pop() would take, without taking it. False if there is
    // none. Another thread can still take it first.
    [[nodiscard]] bool newest_tail(std::uintptr_t& tail) const noexcept
    {
        const i64 bottom = m_bottom.load(std::memory_order_relaxed) - 1;
        if (m_top.load(std::memory_order_relaxed) > bottom) {
            return false;
        }
        static_assert(offsetof(JobSlot, tail) == (kWords - 1) * sizeof(u64));
        u64* const slot = m_words + (static_cast<usize>(bottom) & m_mask) * kWords;
        tail = std::atomic_ref<u64>(slot[kWords - 1]).load(std::memory_order_relaxed);
        return true;
    }

    // --- Any thread -----------------------------------------------------------------------

    // The oldest job.
    [[nodiscard]] Steal steal(JobSlot& job) noexcept
    {
        i64 top = m_top.load(std::memory_order_seq_cst);
        if (top >= m_bottom.load(std::memory_order_seq_cst)) {
            return Steal::empty;
        }
        // The owner may already be writing a new job over a slot that others have emptied
        // meanwhile. Then top has moved, and the mixed copy is dropped.
        read(top, job);
        return m_top.compare_exchange_strong(top, top + 1, std::memory_order_seq_cst) ? Steal::taken : Steal::lost;
    }

    // A snapshot.
    [[nodiscard]] u32 size() const noexcept
    {
        const i64 top = m_top.load(std::memory_order_seq_cst);
        const i64 bottom = m_bottom.load(std::memory_order_seq_cst);
        return bottom > top ? static_cast<u32>(bottom - top) : 0;
    }

    // The most jobs at once (R34). Always 0 in Shipping.
    [[nodiscard]] u32 peak() const noexcept { return m_peak.load(std::memory_order_relaxed); }

private:
    // Word by word and atomic, because steal() may read a slot while the owner writes it.
    // Relaxed 8-byte copies are plain moves on x86.
    void write(i64 index, const JobSlot& job) noexcept
    {
        u64* const slot = m_words + (static_cast<usize>(index) & m_mask) * kWords;
        const auto* const bytes = reinterpret_cast<const unsigned char*>(&job);
        for (u32 i = 0; i < kWords; ++i) {
            u64 word;
            std::memcpy(&word, bytes + i * sizeof(u64), sizeof(u64));
            std::atomic_ref<u64>(slot[i]).store(word, std::memory_order_relaxed);
        }
    }
    void read(i64 index, JobSlot& job) const noexcept
    {
        u64* const slot = m_words + (static_cast<usize>(index) & m_mask) * kWords;
        auto* const bytes = reinterpret_cast<unsigned char*>(&job);
        for (u32 i = 0; i < kWords; ++i) {
            const u64 word = std::atomic_ref<u64>(slot[i]).load(std::memory_order_relaxed);
            std::memcpy(bytes + i * sizeof(u64), &word, sizeof(u64));
        }
    }

    // The owner writes the first group, and thieves the second.
    alignas(GE_FALSE_SHARING_SIZE) std::atomic<i64> m_bottom{0};  // where the next job goes
    i64 m_top_seen = 0;                                           // the owner's last look at m_top
    u64* m_words = nullptr;
    u32 m_mask = 0;
    std::atomic<u32> m_peak{0};

    alignas(GE_FALSE_SHARING_SIZE) std::atomic<i64> m_top{0};  // the oldest job
};

class alignas(GE_FALSE_SHARING_SIZE) InjectionQueue : NonMovable {
public:
    constexpr InjectionQueue() noexcept = default;

    // jobs: capacity of them, uninitialized; capacity is a power of two.
    void init(JobSlot* jobs, u32 capacity) noexcept
    {
        GE_ASSERT(has_single_bit(capacity));
        m_jobs = jobs;
        m_mask = capacity - 1;
        // The queue is part of a global: the last run may have ended anywhere in it.
        m_size.store(0, std::memory_order_relaxed);
        m_first = 0;
        m_peak = 0;
    }

    // Any thread. Adds count jobs, made by make_slot(i). False if they do not fit; then
    // none is added.
    template <class MakeSlot>
    [[nodiscard]] bool push(u32 count, const MakeSlot& make_slot) noexcept
    {
        const os::ScopedLock lock(m_mutex);
        u32 size = m_size.load(std::memory_order_relaxed);
        if (count > m_mask + 1 - size) {
            return false;
        }
        for (u32 i = 0; i < count; ++i) {
            m_jobs[(m_first + size + i) & m_mask] = make_slot(i);
        }
        size += count;
        m_size.store(size, std::memory_order_seq_cst);
#if !defined(GE_BUILD_SHIPPING)
        m_peak = size > m_peak ? size : m_peak;
#endif
        return true;
    }

    // Any thread. The oldest job.
    [[nodiscard]] bool pop(JobSlot& job) noexcept
    {
        if (empty()) {  // the usual case: no lock
            return false;
        }
        const os::ScopedLock lock(m_mutex);
        const u32 size = m_size.load(std::memory_order_relaxed);
        if (size == 0) {
            return false;
        }
        job = m_jobs[m_first];
        m_first = (m_first + 1) & m_mask;
        m_size.store(size - 1, std::memory_order_seq_cst);
        return true;
    }

    // Snapshots.
    [[nodiscard]] u32 size() const noexcept { return m_size.load(std::memory_order_seq_cst); }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }

    // The most jobs at once (R34). Always 0 in Shipping.
    [[nodiscard]] u32 peak() noexcept
    {
        const os::ScopedLock lock(m_mutex);
        return m_peak;
    }

private:
    std::atomic<u32> m_size{0};  // written under the lock, read without it
    os::Mutex m_mutex;           // guards the rest
    JobSlot* m_jobs = nullptr;
    u32 m_mask = 0;
    u32 m_first = 0;
    u32 m_peak = 0;
};

// One bit per thread, the main thread's first.
struct alignas(GE_FALSE_SHARING_SIZE) ThreadMask : NonMovable {
    static constexpr u32 kWords = (kMaxWorkers + 1 + 63) / 64;

    std::atomic<u64> words[kWords] = {};

    [[nodiscard]] static constexpr u64 bit(u32 thread) noexcept { return u64{1} << (thread % 64); }

    [[nodiscard]] bool test(u32 thread) const noexcept
    {
        return (words[thread / 64].load(std::memory_order_seq_cst) & bit(thread)) != 0;
    }
    [[nodiscard]] bool is_empty() const noexcept
    {
        for (const std::atomic<u64>& word : words) {
            if (word.load(std::memory_order_seq_cst) != 0) {
                return false;
            }
        }
        return true;
    }
    void set(u32 thread) noexcept { words[thread / 64].fetch_or(bit(thread), std::memory_order_seq_cst); }
    // True if this call cleared it.
    bool clear(u32 thread) noexcept
    {
        return test(thread)
            && (words[thread / 64].fetch_and(~bit(thread), std::memory_order_seq_cst) & bit(thread)) != 0;
    }
    // Clears up to count of one word's bits, the lowest first, but none of except. Returns
    // those that this call cleared: each bit goes to one caller.
    u64 claim(u32 word, u32 count, u64 except) noexcept
    {
        u64 claimed = 0;
        u64 left = words[word].load(std::memory_order_seq_cst) & ~except;
        while (left != 0 && count != 0) {
            u64 others = left;
            for (u32 i = 0; i < count && others != 0; ++i) {
                others &= others - 1;
            }
            const u64 wanted = left & ~others;
            const u64 before = words[word].fetch_and(~wanted, std::memory_order_seq_cst);
            claimed |= before & wanted;
            count -= static_cast<u32>(popcount(before & wanted));
            left = before & ~wanted & ~except;
        }
        return claimed;
    }
};

}  // namespace ge::jobs::detail
