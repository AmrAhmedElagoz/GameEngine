// Counters, waiting and parallel_for (F6.5), and Mutex (F6.8). See ge/jobs/Jobs.h.
//
// wait() in a job, step by step:
//   1. Runs the counter's jobs that are still in this thread's own queue, inline (R33).
//   2. If others still run, switches to another fiber, which goes on with the thread's
//      loop. That fiber, not the waiting one, puts the waiting one on the counter's list:
//      before the switch has finished, nobody may resume it.
//   3. The done() that reaches 0 takes the list and queues the fibers like jobs. Whichever
//      thread finds one goes on with it.
//
// The lock in the counter's word is only ever held for a few instructions. Whoever
// releases it looks at the count: if it reached 0 meanwhile, the last done() has found
// the lock taken and left, and the waiters are the lock holder's to wake.
//
// Mutex::lock() parks in the same way, on the mutex's list. unlock() lets one waiter go on,
// which then tries again.

#include <immintrin.h>

#include "Scheduler.h"
#include "ge/base/Assert.h"
#include "ge/base/FiberContext.h"
#include "ge/base/StackAlloc.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Fiber.h"
#include "ge/os/Futex.h"
#include "ge/os/Thread.h"

namespace ge::jobs {
namespace {

using detail::CounterAccess;
using detail::current_worker;
using detail::g_scheduler;
using detail::Handover;
using detail::JobFiber;
using detail::JobSlot;
using detail::MutexAccess;
using detail::OutsideCall;
using detail::Scheduler;
using detail::Waiter;
using detail::Worker;

// Waits for the bit of a list, which is only ever held for a few instructions, unless its
// holder lost its CPU.
void spin_for_list(u32 spins) noexcept
{
    if (spins % 64 == 0) {
        os::this_thread::yield();
    }
    _mm_pause();
}

// Lets one waiter go on. It may be gone before this returns. True if it is a fiber that is
// now in a queue and needs a thread, whichever.
bool resume(Waiter& waiter) noexcept
{
    if (detail::job_events_on()) [[unlikely]] {
        detail::record_resume(waiter);
    }
    if (JobFiber* const fiber = waiter.fiber; fiber != nullptr) {
        // With the priority of the job that waited.
        const JobSlot slot = JobSlot::make_resume(*fiber, fiber->job->priority());
        if (fiber->on_main) {
            detail::push_on_main(slot);
            return false;
        }
        detail::push_copies(slot, 1);
        return true;
    }
    if (Worker* const main_thread = waiter.main_thread; main_thread != nullptr) {
        waiter.ready.store(1, std::memory_order_seq_cst);
        detail::wake_if_asleep(g_scheduler, *main_thread);
        return false;
    }
    // Once ready is set the thread may return, and its stack with the waiter on it may be
    // gone. The wake only uses the address: at worst it wakes somebody early, which every
    // futex_wait() allows for.
    const std::atomic<u32>& ready = waiter.ready;
    waiter.ready.store(1, std::memory_order_release);
    os::futex_wake(ready, 1);
    return false;
}

// Wakes workers for count fibers that were just added to the running thread's queue. If it
// looks for a job next, it takes one of them itself. Not so the main thread: it may return
// to its own code first.
void wake_for_fibers(u32 count, bool looks_next) noexcept
{
    if (looks_next && count != 0) {
        const Worker* const worker = current_worker();
        if (worker != nullptr && worker->index != 0) {
            --count;
        }
    }
    if (count != 0) {
        detail::wake(g_scheduler, count);
    }
}

// The caller holds the lock, and the count is or was at 0.
void take_and_resume(Counter& counter, bool looks_next) noexcept
{
    Waiter* waiter = CounterAccess::waiters(counter);
    CounterAccess::waiters(counter) = nullptr;
    CounterAccess::state(counter).fetch_and(CounterAccess::kCount, std::memory_order_release);
    // From here on the counter may be gone.
    u32 fibers = 0;
    while (waiter != nullptr) {
        Waiter* const next = waiter->next;
        fibers += resume(*waiter) ? 1 : 0;
        waiter = next;
    }
    wake_for_fibers(fibers, looks_next);
}

// Puts a waiter on the counter's list; it may go on before this returns. False if the
// counter is at 0: then the waiter was not added and the counter was not written.
[[nodiscard]] bool add_waiter(Counter& counter, Waiter& waiter, bool looks_next) noexcept
{
    std::atomic<u32>& state = CounterAccess::state(counter);
    u32 seen = state.load(std::memory_order_acquire);
    for (u32 spins = 1;; ++spins) {
        if ((seen & CounterAccess::kCount) == 0) {
            return false;
        }
        if ((seen & CounterAccess::kLocked) == 0) {
            if (state.compare_exchange_weak(seen, seen | CounterAccess::kLocked | CounterAccess::kHasWaiters,
                                            std::memory_order_acquire, std::memory_order_acquire)) {
                break;
            }
            continue;
        }
        spin_for_list(spins);
        seen = state.load(std::memory_order_acquire);
    }
    waiter.next = CounterAccess::waiters(counter);
    CounterAccess::waiters(counter) = &waiter;
    seen = state.load(std::memory_order_acquire);
    while ((seen & CounterAccess::kCount) != 0) {
        if (state.compare_exchange_weak(seen, seen & ~CounterAccess::kLocked, std::memory_order_release,
                                        std::memory_order_acquire)) {
            return true;
        }
    }
    take_and_resume(counter, looks_next);
    return true;
}

// How often a job looks at a taken lock before it parks.
constexpr u32 kMutexSpins = 100;

// Puts a waiter on the mutex's list; it may go on before this returns. False if the mutex
// is not locked any more: then the waiter was not added and the mutex was not written.
[[nodiscard]] bool add_waiter(Mutex& mutex, Waiter& waiter, bool first) noexcept
{
    std::atomic<u32>& state = MutexAccess::state(mutex);
    u32 seen = state.load(std::memory_order_relaxed);
    for (u32 spins = 1;; ++spins) {
        if ((seen & MutexAccess::kLocked) == 0) {
            return false;
        }
        if ((seen & MutexAccess::kListLocked) == 0) {
            if (state.compare_exchange_weak(seen, seen | MutexAccess::kListLocked | MutexAccess::kHasWaiters,
                                            std::memory_order_acquire, std::memory_order_relaxed)) {
                break;
            }
            continue;
        }
        spin_for_list(spins);
        seen = state.load(std::memory_order_relaxed);
    }
    // The owner cannot unlock now: it needs the list, too.
    Waiter* const last = MutexAccess::last(mutex);
    if (last == nullptr) {
        waiter.next = &waiter;
        MutexAccess::set_last(mutex, &waiter);
    } else {
        waiter.next = last->next;
        last->next = &waiter;
        if (!first) {
            MutexAccess::set_last(mutex, &waiter);
        }
    }
    state.store(MutexAccess::kLocked | MutexAccess::kHasWaiters, std::memory_order_release);
    return true;
}

// Puts a waiter where the handover says. Counter's and Mutex's conditions as above.
[[nodiscard]] bool add_waiter(const Handover& handover, Waiter& waiter, bool looks_next) noexcept
{
    return handover.counter != nullptr ? add_waiter(*handover.counter, waiter, looks_next)
                                       : add_waiter(*handover.mutex, waiter, handover.first);
}

// Takes the newest of this thread's own jobs if it is one of counter's that may run on
// the stack of the caller. Not if a more urgent job may be waiting: the loop runs that first.
bool take_own_job_of(Scheduler& scheduler, Worker& worker, const Counter& counter, bool on_large_stack,
                     JobSlot& job) noexcept
{
    for (const u8 priority : detail::kSearchOrder[worker.search_order]) {
        std::uintptr_t tail = 0;
        if (worker.deques[priority].newest_tail(tail)) {
            if (JobSlot::counter_of(tail) != &counter || ((tail & JobSlot::kLargeStack) != 0 && !on_large_stack)) {
                return false;
            }
            if (worker.deques[priority].pop(job)) {
                return true;
            }
        }
        if (detail::may_have_jobs(scheduler, priority, worker.index)) {
            return false;
        }
    }
    return false;
}

// Runs jobs of counter that no thread has started, on the running fiber (R33): no switch,
// and no fiber that waits. On the main thread's own stack, fiber is null.
GE_NOINLINE void run_own_jobs_of(Counter& counter, JobFiber* fiber) noexcept
{
    // Below this address, a job would find less stack than it was promised.
    if (detail::stack_position() < (fiber != nullptr ? fiber->inline_limit : current_worker()->inline_limit)) {
        return;
    }
    const bool on_large_stack = fiber != nullptr && fiber->stack == JobStack::large;
    // The main thread never leaves its own stack, so there the reference stays right too.
    const JobSlot*& running_job = fiber != nullptr ? fiber->job : current_worker()->inline_job;
    const JobSlot* const waiting_job = running_job;
    // The jobs start with a clean one, as on a fiber of their own. Their scratch memory comes
    // after the waiter's, in the same arena. The waiter's order of messages goes on: they are
    // on the same thread, one after the other.
    FiberContext& context = *current_fiber_context();
    const MemoryTagId waiting_tag = context.memory_tag;
    const char* const waiting_prefix = context.log.prefix;
    JobSlot job;
    // The job may wait itself and go on elsewhere, so the thread is looked up each time.
    while (counter.value() != 0 && take_own_job_of(g_scheduler, *current_worker(), counter, on_large_stack, job)) {
        running_job = &job;
        context.memory_tag = kMemoryTagUnknown;
        context.log.prefix = nullptr;
        current_worker()->counters.jobs.add(1);
        const detail::JobZone zone(job);
        {
            const StackScope scratch(*context.scratch_allocator);
            job.call();
        }
        detail::finish_job(job, false);
    }
    running_job = waiting_job;
    context.memory_tag = waiting_tag;
    context.log.prefix = waiting_prefix;
}

#if GE_ENABLE_ASSERTS
// For the watchdog, as long as the code waits.
class NoteScope : NonMovable {
public:
    NoteScope(Waiter& waiter, const Handover& handover, const JobSlot* job) noexcept : m_note(waiter.note)
    {
        m_note.function.store(job != nullptr ? job->function : 0, std::memory_order_relaxed);
        m_note.site.store(handover.site, std::memory_order_relaxed);
        m_note.is_mutex.store(handover.mutex != nullptr, std::memory_order_relaxed);
        m_note.object.store(handover.counter != nullptr ? static_cast<const void*>(handover.counter)
                                                        : static_cast<const void*>(handover.mutex),
                            std::memory_order_release);
    }
    ~NoteScope() { m_note.object.store(nullptr, std::memory_order_relaxed); }

private:
    detail::WaitNote& m_note;
};
#endif

// Parks the running code until the counter in handover is at 0, or its mutex was unlocked;
// the thread runs other jobs. Not inlined, like everything here that only some waits need:
// wait() and run_own_jobs_of() are in every level of a recursion of jobs, and the smaller
// their frames, the deeper it goes before it costs fibers.
GE_NOINLINE void park(Worker& worker, Handover& handover) noexcept
{
    if (detail::job_events_on()) [[unlikely]] {
        detail::record_wait(handover);
    }
#if GE_ENABLE_ASSERTS
    const NoteScope note(worker.running != nullptr ? worker.running->waiter : worker.waiter, handover,
                         worker.running != nullptr ? worker.running->job : worker.inline_job);
#endif
    if (JobFiber* const self = worker.running; self != nullptr) {
        handover.fiber = self;
        // A large fiber has the thread's loop on a small one, which waits for it.
        JobFiber& next = self->stack == JobStack::small ? g_scheduler.small_fibers.take(worker.small_fibers)
                                                        : *worker.loop_fiber;
        detail::switch_to(worker, self->fiber, next, handover);
        return;
    }
    // The main thread's own code. Only this thread resumes it, so it can go on the list
    // before the switch.
    if (!add_waiter(handover, worker.waiter, false)) {
        return;
    }
    Handover nothing;
    detail::switch_to(worker, worker.thread_fiber, g_scheduler.small_fibers.take(worker.small_fibers), nothing);
    worker.waiter.ready.store(0, std::memory_order_relaxed);
}

// The same for a thread that is not one of the scheduler's.
GE_NOINLINE void block(const Handover& handover) noexcept
{
    Waiter waiter;
    const bool waits = [&] {
        const OutsideCall outside(nullptr);  // it may have to wake the others on the list
        return add_waiter(handover, waiter, false);
    }();
    if (waits) {
        while (waiter.ready.load(std::memory_order_acquire) == 0) {
            os::futex_wait(waiter.ready, 0);
        }
    }
}

// What the threads of one parallel_for share, on the caller's stack.
struct ParallelLoop {
    detail::RangeInvoke invoke;
    const void* fn;
    u32 count;
    u32 batch_size;
    u32 batches;
    // The caller's, for all batches: whoever runs one, its memory counts for the same tag.
    MemoryTagId memory_tag;
    const char* log_prefix;

    Counter helpers;
    // 64 bits: every thread takes one number too many.
    alignas(GE_FALSE_SHARING_SIZE) std::atomic<u64> next_batch{0};

    // Each batch gives back the scratch memory it used, so that a thread that runs many needs
    // no more than for one.
    void run_batches() noexcept
    {
        const FiberContext* const context = current_fiber_context();
        StackArena* const scratch = context != nullptr ? context->scratch_allocator : nullptr;
        for (;;) {
            const u64 taken = next_batch.fetch_add(1, std::memory_order_relaxed);
            if (taken >= batches) {
                return;
            }
            const auto batch = static_cast<u32>(taken);
            const u32 begin = batch * batch_size;
            const u32 left = count - begin;
            const StackMarker before = scratch != nullptr ? scratch->push() : StackMarker{};
            invoke(fn, {.begin = begin, .end = begin + (batch_size < left ? batch_size : left), .batch = batch});
            if (scratch != nullptr) {
                scratch->pop(before);
            }
        }
    }

    static void help(void* data) noexcept
    {
        ParallelLoop& loop = *static_cast<ParallelLoop*>(data);
        FiberContext& context = *current_fiber_context();
        context.memory_tag = loop.memory_tag;
        context.log.prefix = loop.log_prefix;
        loop.run_batches();
        context.memory_tag = kMemoryTagUnknown;
        context.log.prefix = nullptr;
    }
};

}  // namespace

// --- Switching ----------------------------------------------------------------------------

void detail::finish_switch(void* message) noexcept
{
    // It is on the stack of the fiber that switched, which may go on elsewhere as soon as it
    // is on a list: nothing here reads it after that.
    const Handover& handover = *static_cast<const Handover*>(message);
    if (handover.fiber == nullptr) {
        return;
    }
    JobFiber& fiber = *handover.fiber;
    if (handover.counter != nullptr || handover.mutex != nullptr) {
        // Only a thread's loop is switched to like this, so it looks for a job next.
        if (!add_waiter(handover, fiber.waiter, true)) {
            wake_for_fibers(resume(fiber.waiter) ? 1 : 0, true);
        }
        return;
    }
    Worker& worker = *current_worker();
    if (fiber.stack == JobStack::small) {
        g_scheduler.small_fibers.put(worker.small_fibers, fiber);
    } else {
        g_scheduler.large_fibers.put(worker.large_fibers, fiber);
    }
}

void detail::switch_to(Worker& worker, os::Fiber& from, JobFiber& to, Handover& handover) noexcept
{
    worker.running = &to;
    if (to.stack == JobStack::small) {
        worker.loop_fiber = &to;
    }
    enter_context(worker, to);
    finish_switch(os::switch_fiber(from, to.fiber, &handover));
}

// --- Counter ------------------------------------------------------------------------------

GE_NOINLINE void detail::wake_waiters(Counter& counter, bool looks_next) noexcept
{
    std::atomic<u32>& state = CounterAccess::state(counter);
    u32 seen = state.load(std::memory_order_acquire);
    do {
        // Only if the counter was used again meanwhile: another done() that came first, or a
        // new waiter, sees to them.
        if ((seen & CounterAccess::kLocked) != 0 || (seen & CounterAccess::kHasWaiters) == 0) {
            return;
        }
    } while (!state.compare_exchange_weak(seen, seen | CounterAccess::kLocked, std::memory_order_acquire,
                                          std::memory_order_acquire));
    take_and_resume(counter, looks_next);
}

Counter::~Counter()
{
    GE_ASSERT(value() == 0, "a jobs::Counter was destroyed while {} of its jobs had not finished", value());
    GE_ASSERT(m_state.load(std::memory_order_relaxed) == 0,
              "a jobs::Counter was destroyed while somebody waited for it");
}

void Counter::add(u32 count) noexcept
{
    // The queue the job goes through orders the rest.
    [[maybe_unused]] const u32 before = m_state.fetch_add(count, std::memory_order_relaxed);
    GE_ASSERT(count <= kCountMask - (before & kCountMask), "a jobs::Counter counts at most {}", kCountMask);
}

void Counter::done(u32 count) noexcept
{
    const OutsideCall outside(current_worker());
    detail::finish(*this, count, false);
}

// --- Waiting ------------------------------------------------------------------------------

// site: for the watchdog, where the code that waits called from.
GE_FORCEINLINE static void wait_from(Counter& counter, [[maybe_unused]] u64 site) noexcept
{
    Worker* const worker = current_worker();
#if GE_ENABLE_ASSERTS
    if (worker != nullptr) {
        const JobSlot* const job = worker->running != nullptr ? worker->running->job : worker->inline_job;
        GE_ASSERT(job == nullptr || job->counter() != &counter,
                  "a job waits for the counter that counts itself: it would never go on");
    }
#endif
    if (counter.value() == 0) {
        return;
    }
    if (worker == nullptr) {
        block({.counter = &counter});
        return;
    }
    run_own_jobs_of(counter, worker->running);
    if (counter.value() != 0) {
        Handover handover{.counter = &counter};
#if GE_ENABLE_ASSERTS
        handover.site = site;
#endif
        park(*current_worker(), handover);
    }
}

void wait(Counter& counter) noexcept
{
    wait_from(counter, detail::return_address());
}

// --- Mutex --------------------------------------------------------------------------------

GE_NOINLINE void Mutex::lock_slow() noexcept
{
#if GE_ENABLE_ASSERTS
    const FiberContext* const self = current_fiber_context();
    GE_ASSERT(self == nullptr || m_owner.load(std::memory_order_relaxed) != self,
              "a job locks a jobs::Mutex that it holds already, or that a job holds which waits for it: it would "
              "never go on");
#endif
    for (bool waited = false;; waited = true) {
        for (u32 i = 0; i < kMutexSpins; ++i) {
            u32 seen = m_state.load(std::memory_order_relaxed);
            if ((seen & kLocked) == 0
                && m_state.compare_exchange_weak(seen, seen | kLocked, std::memory_order_acquire,
                                                 std::memory_order_relaxed)) {
                return;
            }
            _mm_pause();
        }
        // One that has waited before, and found the lock taken again, is next.
        Handover handover{.mutex = this, .first = waited};
#if GE_ENABLE_ASSERTS
        handover.site = detail::return_address();
#endif
        if (Worker* const worker = current_worker(); worker != nullptr) {
            park(*worker, handover);
        } else {
            block(handover);
        }
    }
}

// The caller still has the lock.
GE_NOINLINE void Mutex::unlock_slow() noexcept
{
    const OutsideCall outside(current_worker());
    u32 seen = m_state.load(std::memory_order_relaxed);
    for (u32 spins = 1;; ++spins) {
        if ((seen & MutexAccess::kListLocked) == 0) {
            if (m_state.compare_exchange_weak(seen, seen | MutexAccess::kListLocked, std::memory_order_acquire,
                                              std::memory_order_relaxed)) {
                break;
            }
            continue;
        }
        spin_for_list(spins);
        seen = m_state.load(std::memory_order_relaxed);
    }
    Waiter* const last = MutexAccess::last(*this);
    Waiter* const first = last->next;
    u32 left = MutexAccess::kHasWaiters;
    if (first == last) {
        MutexAccess::set_last(*this, nullptr);
        left = 0;
    } else {
        last->next = first->next;
    }
    // With both bits taken, nobody else has changed the word. From here on the mutex may be
    // gone, and another one may have the lock.
    m_state.store(left, std::memory_order_release);
    wake_for_fibers(resume(*first) ? 1 : 0, false);
}

// --- Loops --------------------------------------------------------------------------------

void run_and_wait(Span<const JobDecl> jobs) noexcept
{
    Counter counter;
    run(jobs, &counter);
    wait_from(counter, detail::return_address());
}

void detail::parallel_for(u32 count, u32 batch_size, RangeInvoke invoke, const void* fn, Priority priority) noexcept
{
    GE_ASSERT(is_initialized(), "jobs::parallel_for() before jobs::initialize()");
    const FiberContext* const context = current_fiber_context();
    ParallelLoop loop{.invoke = invoke,
                      .fn = fn,
                      .count = count,
                      .batch_size = batch_size,
                      .batches = batch_count(count, batch_size),
                      .memory_tag = context != nullptr ? context->memory_tag : kMemoryTagUnknown,
                      .log_prefix = context != nullptr ? context->log.prefix : nullptr,
                      .helpers = {}};
    if (loop.batches > 1) {
        const u32 others = loop.batches - 1;
        const u32 helpers = others < g_scheduler.worker_count ? others : g_scheduler.worker_count;
        loop.helpers.add(helpers);
        if (job_events_on()) [[unlikely]] {
            record_queued(helpers, &loop.helpers);
        }
        const OutsideCall outside(current_worker());
        push_copies(JobSlot::make_decl({.entry = &ParallelLoop::help, .data = &loop, .options = {.priority = priority}},
                                       &loop.helpers),
                    helpers);
        wake(g_scheduler, helpers);
    }
    loop.run_batches();
    // Helpers that no thread has started end at once here, on this thread.
    wait_from(loop.helpers, return_address());
}

}  // namespace ge::jobs
