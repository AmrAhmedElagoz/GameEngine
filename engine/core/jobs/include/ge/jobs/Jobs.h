#pragma once

// The job system (F6). The frame's stages are in ge/jobs/TaskGraph.h. An example that uses
// the whole API: tests/unit/jobs/jobs_example_test.cpp.
//
// A job is a function and a pointer (or a small lambda) that some worker thread runs
// on a fiber. A Counter tracks a group of jobs; wait() parks the calling job's fiber
// until the counter is at 0, and the worker runs other jobs meanwhile.
//
//   ge::jobs::Counter done;
//   ge::jobs::run([&mesh] { build_bounds(mesh); }, &done);        // capture <= 48 bytes
//   ge::jobs::parallel_for(count, 64, [&](ge::jobs::JobRange r) { // 64 items per batch
//       for (ge::u32 i = r.begin; i < r.end; ++i) { skin(i); }
//   });                                                          // returns when all ran
//   ge::jobs::wait(done);
//
// Startup order (plan, section 5): os::initialize() -> jobs::initialize() -> the app;
// jobs::shutdown() before os::shutdown().
//
// Rules
//   - A job can resume on another thread after every wait(). Never keep a thread_local
//     value or address, errno, or a held os::Mutex across wait(); use jobs::Mutex
//     (below). The full list is in jobs/KT.md, Gotchas. Code on the main thread is the
//     exception: it stays on the main thread (initialize() makes it a fiber that only
//     the main thread resumes).
//   - Every job has its own memory tag and log prefix, and starts with none, not with those
//     of the code that queued it. A MemoryTagScope or LogPrefixScope may stay open across
//     wait(): it goes with the job. Only the batches of parallel_for() have the caller's.
//   - Memory that a job needs only itself comes from its scratch arena, at under 1 ns per
//     block and without a lock: ge::ScratchAlloc for containers, ge::scratch_arena() for the
//     rest (ge/base/StackAlloc.h). It stays valid across wait(), and all of it is free when
//     the job ends, or the batch of a parallel_for(). So a result for another job never goes
//     there: write it into memory of the code that waits, or into frame memory
//     (ge::FrameAlloc), which is also better for more than 1 MiB.
//   - Nothing here allocates after initialize() or fails: jobs and fibers come from fixed
//     pools sized by JobsDesc, and a parked fiber is its own wait-list entry. Running out
//     of either is a fatal error with a message saying which, never a hang and never a
//     heap fallback. high_water_marks() shows how close a run came.
//   - A job's result must not depend on which worker ran it or when (D26): parallel
//     reductions write per-batch partial results and combine them in batch order
//     (JobRange::batch), never in completion order. The batch size decides which items
//     are combined first, so in deterministic code it is a fixed constant, never derived
//     from timing or from the number of workers.
//   - Jobs that touch SDL or windows run on the main thread (run_on_main), with
//     JobStack::large if they call window functions.

#include <atomic>
#include <cstring>
#include <type_traits>

#include "ge/base/Assert.h"
#include "ge/base/Compiler.h"
#include "ge/base/FiberContext.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Result.h"
#include "ge/base/Span.h"
#include "ge/base/Types.h"
#include "ge/jobs/api.h"

namespace ge::jobs {

// --- Setup --------------------------------------------------------------------------------

// The most workers JobsDesc may ask for, as many as os::CpuSet has CPUs.
inline constexpr u32 kMaxWorkers = 1024;
// The most fibers, and the smallest stack, that JobsDesc may ask for.
inline constexpr u32 kMaxFibers = 32768;
inline constexpr usize kMinFiberStack = 16 * usize{1024};
inline constexpr u32 kMaxQueueCapacity = 65536;

struct JobsDesc {
    // Worker threads besides the main thread, which takes part (F6.2). 0: one per usable
    // logical CPU minus one, and at least 1; not counting low-power cores
    // (os::CoreKind), and no more than a container's CPU quota allows. At most
    // kMaxWorkers. A cvar overrides it once F3.11 exists.
    u32 workers = 0;

    // Fiber pool (F6.3): how many jobs of each stack size can wait at once. One more is
    // a fatal error. The fibers that the threads themselves run on come on top, so these
    // numbers mean the same on every CPU. At most kMaxFibers each.
    //
    // Stack sizes are what a normal build needs, at least kMinFiberStack, and large_stack
    // is not below small_stack; sanitizer builds enlarge them (os::FiberDesc). Each job
    // picks small or large (JobOptions::stack), and has all of it, also when wait() runs it
    // on top of the job that waits.
    u32 small_fibers = 128;
    usize small_stack = 64 * usize{1024};
    u32 large_fibers = 16;
    usize large_stack = 512 * usize{1024};

    // Job slots: each worker's deque, the shared injection queue and the main thread's
    // queue hold this many jobs of each priority. Queued jobs beyond it are a fatal error.
    // A waiting job that can go on takes a slot, too, until a thread picks it up.
    // 1 to kMaxQueueCapacity, rounded up to a power of two. A slot takes 64 bytes, and
    // memory only once it is used.
    u32 queue_capacity = 4096;

    // Hybrid CPUs (F5.13): each worker stays on performance or on efficiency cores.
    // High-priority jobs prefer performance cores, efficiency cores take normal and low
    // priority first (F6.2, F6.4). No effect on a CPU with one kind of core, or if workers
    // is so low that each thread can have a core without an SMT sibling (F6.6).
    bool prefer_performance_cores = true;
    // One logical CPU per worker. Off by default: when other programs run, a pinned
    // worker waits for its CPU while others are idle. The main thread is never pinned,
    // because threads that libraries start from it would inherit its CPU on Linux; the
    // workers leave one performance core's CPU to it.
    bool pin_workers = false;
};

// On the main thread, after os::initialize(). Starts the workers, creates the fiber
// pool and makes the calling code a fiber that only the main thread resumes. Fails
// with out_of_memory or the OS's code when threads or stacks can't be created, or
// invalid_argument (a JobsDesc value out of its range), after undoing what it did; with busy
// if jobs of an earlier run still wait (shutdown()).
GE_JOBS_API Result<void> initialize(const JobsDesc& desc = {}) noexcept;

// On the main thread, outside any job. Runs every job that is queued, main-thread jobs too,
// and whatever these queue; nothing is cancelled. Waits for the jobs that wait for something
// outside, such as a file, and for other threads that are inside a call of this header (the
// I/O thread may still be in the done() that let the main thread go on). Then it joins the
// workers, logs the high-water marks and frees the stacks; asserts that MemoryTag::jobs holds
// no more bytes than before initialize().
//
// The workers leave once no job is queued: jobs that go on later run on the main thread, one
// after the other. So wait for larger work before shutdown().
//
// If no job has run for 10 s and some still wait, they will not go on: a fatal error in Debug
// and Development, after a log of which jobs wait and where. Otherwise it logs an error and
// returns without freeing anything, so that a late done() does no harm.
GE_JOBS_API void shutdown() noexcept;

[[nodiscard]] GE_JOBS_API bool is_initialized() noexcept;
[[nodiscard]] GE_JOBS_API u32 worker_count() noexcept;  // without the main thread

// --- Jobs ---------------------------------------------------------------------------------

enum class Priority : u8 {
    high,    // this frame's work; checked first on every pop and steal
    normal,  // the default
    low,     // streaming and background work
};

enum class JobStack : u8 {
    small,  // JobsDesc::small_stack (64 KiB)
    large,  // JobsDesc::large_stack (512 KiB), for deep recursion or big locals
};

struct JobOptions {
    Priority priority = Priority::normal;
    JobStack stack = JobStack::small;
};

using JobEntry = void (*)(void* data);

// A job as a function and a pointer. data must stay valid until the job has run
// (wait on its counter first).
struct JobDecl {
    JobEntry entry = nullptr;  // required
    void* data = nullptr;
    JobOptions options;
};

namespace detail {
struct CounterAccess;
struct MutexAccess;
struct Waiter;
}  // namespace detail

// Tracks a group of jobs: run() adds one per job before any of them can start, and
// each job takes one away when it returns. Owned by the caller (a local, a member):
// no pool and no allocation per batch. It must outlive its jobs and its waiters;
// Debug and Development assert in the destructor that it is at 0 with no waiter. It
// counts to 2^30 - 1.
// Aligned to 128 bytes because every worker that finishes a job writes it (jobs/KT.md,
// Gotchas).
class alignas(GE_FALSE_SHARING_SIZE) Counter : NonMovable {
public:
    constexpr Counter() noexcept = default;
    GE_JOBS_API ~Counter();

    // Work that is not a job (an I/O completion, F6.10): add() before it starts,
    // done() when it ends, on any engine thread. The done() that reaches 0 wakes the
    // waiters; it never runs a job itself. It may take a lock and make system calls for
    // that, so a thread that must never be late, like audio's, does not call it.
    //
    // done() releases and wait() acquires: after wait(), the waiter sees everything
    // the counted work wrote before its done(). A job's own done() comes after the job
    // returned.
    GE_JOBS_API void add(u32 count = 1) noexcept;
    GE_JOBS_API void done(u32 count = 1) noexcept;

    // done() as a completion callback: a function and a pointer, here to the counter. That
    // is how os reports a finished read, because it cannot know about counters (F5.6):
    //   reads.add();                           // before the request starts
    //   file.read({..., .on_done = &Counter::done_callback, .user_data = &reads});
    //   ...
    //   jobs::wait(reads);                     // sees the bytes
    static void done_callback(void* counter) noexcept { static_cast<Counter*>(counter)->done(); }

    // A snapshot; it may change right after.
    [[nodiscard]] u32 value() const noexcept { return m_state.load(std::memory_order_acquire) & kCountMask; }

private:
    friend struct detail::CounterAccess;

    static constexpr u32 kCountMask = (1U << 30) - 1;

    std::atomic<u32> m_state{0};  // the count, and two bits about the waiters (src/Waiter.h)
    detail::Waiter* m_waiters = nullptr;
};

// Queues jobs; returns at once. counter (optional) goes up by jobs.size() before any
// job can start. Any engine thread or job may call it, after initialize().
GE_JOBS_API void run(Span<const JobDecl> jobs, Counter* counter = nullptr) noexcept;
GE_JOBS_API void run(const JobDecl& job, Counter* counter = nullptr) noexcept;

// A lambda as a job. Its capture is copied into the job's queue slot: at most
// kInlineCaptureBytes, trivially copyable (no Array or other owner by value; capture
// by reference or pointer and keep the data alive until the counter is at 0). No
// destructor runs.
//
// 48 bytes fill the 64-byte slot: the capture (first, so that 16-byte alignment holds),
// the function and the counter pointer, whose low bits hold the JobOptions (a Counter's
// alignment leaves them 0).
inline constexpr usize kInlineCaptureBytes = 48;

template <class Fn>
    requires std::is_invocable_v<const Fn&>
void run(const Fn& fn, Counter* counter = nullptr, const JobOptions& options = {}) noexcept;

// Until counter is at 0. First runs the counter's jobs that this thread queued last and
// nobody has started, on the caller's own stack: that is cheaper than a switch, and a
// recursion of jobs that wait needs few fibers. If others still run, then in a job, and on
// the main thread, the fiber parks and the thread runs other jobs. The main thread's code
// and main-thread jobs always resume on the main thread; other jobs on any thread, with
// their priority. The main thread takes no low-priority jobs meanwhile, except the
// counter's own: a long one would hold up the frame. On any other engine thread (the I/O
// thread) the thread sleeps on a futex.
//
// A job must not wait for the counter that counts itself. To wait for part of a group, give
// that part its own Counter: with only 0 to wait for, exactly one done() is the last, and no
// other touches the counter after its own decrement, so the waiter may destroy it
// (jobs/KT.md, 2026-12-31).
GE_JOBS_API void wait(Counter& counter) noexcept;

// Runs jobs and waits for them; the calling thread runs some of them itself, unless it
// is not one of the scheduler's.
GE_JOBS_API void run_and_wait(Span<const JobDecl> jobs) noexcept;

// --- Data-parallel loops ------------------------------------------------------------------

// One batch of a parallel_for: items [begin, end) and the batch's index, for
// per-batch partial results (D26).
struct JobRange {
    u32 begin = 0;
    u32 end = 0;
    u32 batch = 0;
};

// The number of batches parallel_for makes. batch_size must not be 0. Correct for every
// count: rounding up with count + batch_size - 1 would overflow near 2^32.
[[nodiscard]] constexpr u32 batch_count(u32 count, u32 batch_size) noexcept
{
    GE_ASSERT(batch_size != 0);
    return count / batch_size + (count % batch_size != 0 ? 1 : 0);
}

// Calls fn once per batch of batch_size items, on several workers at once, and
// returns when every batch has run. The calling thread takes batches too. fn may
// capture anything by reference: it is never copied. Each call gets its own range,
// so fn must be safe to call concurrently.
//
// A loop queues at most one job per worker, not one per batch: each takes the next batch
// until none is left. So the number of batches is not limited by JobsDesc::queue_capacity.
template <class Fn>
    requires std::is_invocable_v<const Fn&, JobRange>
void parallel_for(u32 count, u32 batch_size, const Fn& fn, Priority priority = Priority::high) noexcept;

// --- Main-thread jobs (F6.7) --------------------------------------------------------------

// Queues a job that runs on the main thread, never migrating: SDL, windows, the
// render device. It runs when the main thread waits, or at the next run_main_jobs(), before
// all other jobs, in the order in which they were queued; JobOptions::priority has no effect.
//
// It may wait like any job, and then goes on on the main thread, at one of the same two
// points. Others can start meanwhile. Keep them short: each one holds up the frame.
//
// A call that changes a window (its title, its size) can run the window procedure at once, and
// with it code of input methods and overlays, for which JobStack::small is too little. Such
// calls belong in a main-thread stage of the frame (TaskGraph.h), which has the thread's own
// stack, or in a JobDecl with JobStack::large.
//
// Nothing runs them while the main thread's own code is busy or blocked, so that code must
// not wait for one in any other way than with jobs::wait().
GE_JOBS_API void run_on_main(const JobDecl& job, Counter* counter = nullptr) noexcept;

template <class Fn>
    requires std::is_invocable_v<const Fn&>
void run_on_main(const Fn& fn, Counter* counter = nullptr) noexcept;

// On the main thread, outside any job: runs the main-thread jobs queued so far, and goes on
// with those that waited and no longer have to. The frame loop calls it once per frame, so
// they run even in a frame that never waits. It does not wait for a job that waits; to be
// sure that one has ended, give it a Counter and wait for that.
GE_JOBS_API void run_main_jobs() noexcept;

// --- Fiber-safe lock (F6.8) ---------------------------------------------------------------

// A lock that may be held across wait(): a job that finds it taken spins briefly,
// then parks its fiber instead of blocking the worker. Not recursive; the job that
// locks unlocks, possibly on another thread. For data that only threads outside the job
// system share, use os::Mutex; code there may lock this one, too, and then waits as in
// wait().
//
// Not fair: whoever comes first after an unlock() gets the lock, not who waited longest. A
// waiter would hold it while it is still in a queue, and everybody else would wait for that.
// Each job that parks here keeps its fiber, as in wait() (JobsDesc::small_fibers).
//
// A job must not wait for a job that needs a lock it holds. If that one runs inline in
// wait(), Debug and Development assert it; else both wait for ever.
class Mutex : NonMovable {
public:
    constexpr Mutex() noexcept = default;
    ~Mutex()
    {
        GE_ASSERT(m_state.load(std::memory_order_relaxed) == 0, "a jobs::Mutex was destroyed while it was locked");
    }

    void lock() noexcept
    {
        u32 unlocked = 0;
        if (!m_state.compare_exchange_strong(unlocked, kLocked, std::memory_order_acquire, std::memory_order_relaxed))
            [[unlikely]] {
            lock_slow();
        }
        set_owner();
    }

    [[nodiscard]] bool try_lock() noexcept
    {
        u32 seen = m_state.load(std::memory_order_relaxed);
        while ((seen & kLocked) == 0) {
            if (m_state.compare_exchange_weak(seen, seen | kLocked, std::memory_order_acquire,
                                              std::memory_order_relaxed)) {
                set_owner();
                return true;
            }
        }
        return false;
    }

    void unlock() noexcept
    {
        clear_owner();
        u32 locked = kLocked;
        if (!m_state.compare_exchange_strong(locked, 0, std::memory_order_release, std::memory_order_relaxed))
            [[unlikely]] {
            unlock_slow();
        }
    }

private:
    friend struct detail::MutexAccess;

    static constexpr u32 kLocked = 1;

    GE_JOBS_API void lock_slow() noexcept;
    GE_JOBS_API void unlock_slow() noexcept;

#if GE_ENABLE_ASSERTS
    // Who holds the lock: every fiber and every engine thread has its own context.
    void set_owner() noexcept { m_owner.store(current_fiber_context(), std::memory_order_relaxed); }
    void clear_owner() noexcept
    {
        GE_ASSERT((m_state.load(std::memory_order_relaxed) & kLocked) != 0, "jobs::Mutex::unlock() without a lock()");
        GE_ASSERT(m_owner.load(std::memory_order_relaxed) == current_fiber_context(),
                  "a jobs::Mutex was unlocked by another job than the one that locked it");
        m_owner.store(nullptr, std::memory_order_relaxed);
    }
#else
    void set_owner() noexcept {}
    void clear_owner() noexcept {}
#endif

    std::atomic<u32> m_state{0};  // MutexAccess in src/Waiter.h
    void* m_waiters = nullptr;
#if GE_ENABLE_ASSERTS
    std::atomic<const FiberContext*> m_owner{nullptr};
#endif
};

class ScopedLock : NonMovable {
public:
    explicit ScopedLock(Mutex& mutex) noexcept : m_mutex(mutex) { m_mutex.lock(); }
    ~ScopedLock() { m_mutex.unlock(); }

private:
    Mutex& m_mutex;
};

// --- High-water marks (F6.12) -------------------------------------------------------------

// The most job slots in use at once since initialize(), beside the capacity from
// JobsDesc. For fibers, the smallest JobsDesc::small_fibers or large_fibers that would
// have been enough: 0 if the threads' own ones were. Running out is fatal, so set JobsDesc
// from these, with room to spare.
struct HighWaterMark {
    u32 peak = 0;
    u32 capacity = 0;
};

struct HighWaterMarks {
    HighWaterMark worker_queue;  // the fullest deque of any one worker
    HighWaterMark injection_queue;
    HighWaterMark main_queue;  // run_on_main
    HighWaterMark small_fibers;
    HighWaterMark large_fibers;
};

// On any engine thread, between initialize() and shutdown(). While jobs run, a peak may
// be slightly behind. Debug, Development and Profile record; Shipping does not, and
// there every peak is 0.
[[nodiscard]] GE_JOBS_API HighWaterMarks high_water_marks() noexcept;

// --- Statistics and profiling (F6.12) -----------------------------------------------------

// What one thread has done since initialize(). For one frame, take the difference between two
// calls.
struct WorkerStats {
    u64 jobs = 0;     // that it ran, or started: a job that waits may go on on another thread
    u64 steals = 0;   // jobs, or waiting ones that could go on, taken from another thread's queue
    u64 sleeps = 0;   // how often it had nothing to do for so long that it slept
    u64 idle_ns = 0;  // without a job: looking for one, or asleep
};

// worker: 0 is the main thread, whose own code counts neither as a job nor as idle; 1 to
// worker_count() are the workers. When, where and with what results as high_water_marks().
// shutdown() logs the sums, and at level debug every thread's. Which thread runs what differs
// from run to run, so nothing but diagnostics may depend on it (D26).
[[nodiscard]] GE_JOBS_API WorkerStats worker_stats(u32 worker) noexcept;

// Tracy always shows the fibers, the zones inside jobs, and the stages of a TaskGraph. With job
// events on, also every job as a zone with a number, and as messages who queues jobs, who waits
// for which counter, and which job lets which one go on. Going back along these from the end of
// a slow frame gives its critical path.
//
// Off by default: while a viewer is connected, they cost about 3 us per job, because all threads
// share one lock in Tracy, so short jobs look longer than they are. Without a viewer, below
// 0.1 us. Any thread, at any time; not in Shipping.
GE_JOBS_API void set_profiler_job_events(bool enabled) noexcept;
[[nodiscard]] GE_JOBS_API bool profiler_job_events() noexcept;

// --- Implementation of the templates -------------------------------------------------------

namespace detail {

using InlineInvoke = void (*)(const void* capture);

// A capture in a buffer of the queue slot's size, so that copying it into the slot is a
// few moves and not a memcpy of a size only known at run time.
struct alignas(16) InlineCapture {
    unsigned char bytes[kInlineCaptureBytes];

    template <class Fn>
    explicit InlineCapture(const Fn& fn) noexcept
    {
        std::memcpy(bytes, &fn, sizeof(Fn));
    }
};

// Queues a job (on the main thread's queue if on_main) that calls invoke with a copy of
// capture.
GE_JOBS_API void run_inline(InlineInvoke invoke, const InlineCapture& capture, const JobOptions& options,
                            Counter* counter, bool on_main) noexcept;

using RangeInvoke = void (*)(const void* fn, JobRange range);
GE_JOBS_API void parallel_for(u32 count, u32 batch_size, RangeInvoke invoke, const void* fn,
                              Priority priority) noexcept;

template <class Fn>
void invoke_inline(const void* capture)
{
    (*static_cast<const Fn*>(capture))();
}

template <class Fn>
void invoke_range(const void* fn, JobRange range)
{
    (*static_cast<const Fn*>(fn))(range);
}

template <class Fn>
constexpr void check_inline_capture() noexcept
{
    static_assert(sizeof(Fn) <= kInlineCaptureBytes,
                  "a job's capture is at most 48 bytes: capture a pointer to the data instead");
    static_assert(alignof(Fn) <= 16, "a job's capture must not need more than 16-byte alignment");
    static_assert(std::is_trivially_copyable_v<Fn> && std::is_trivially_destructible_v<Fn>,
                  "a job's capture is copied as bytes and never destroyed: capture references or pointers, "
                  "not owners such as Array");
}

}  // namespace detail

template <class Fn>
    requires std::is_invocable_v<const Fn&>
void run(const Fn& fn, Counter* counter, const JobOptions& options) noexcept
{
    detail::check_inline_capture<Fn>();
    detail::run_inline(&detail::invoke_inline<Fn>, detail::InlineCapture(fn), options, counter, false);
}

template <class Fn>
    requires std::is_invocable_v<const Fn&>
void run_on_main(const Fn& fn, Counter* counter) noexcept
{
    detail::check_inline_capture<Fn>();
    detail::run_inline(&detail::invoke_inline<Fn>, detail::InlineCapture(fn), JobOptions{}, counter, true);
}

template <class Fn>
    requires std::is_invocable_v<const Fn&, JobRange>
void parallel_for(u32 count, u32 batch_size, const Fn& fn, Priority priority) noexcept
{
    detail::parallel_for(count, batch_size, &detail::invoke_range<Fn>, &fn, priority);
}

}  // namespace ge::jobs
