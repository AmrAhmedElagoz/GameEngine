// Queuing, finding and running jobs (F6.4), threads without jobs (F6.6), and main-thread
// jobs (F6.7). See ge/jobs/Jobs.h.
//
// Nothing here may lose a job or a wake. The rule is the same everywhere: a thread first
// writes its own side and then reads the other's, both seq_cst, so of two threads that
// do this at the same time at least one sees the other.
//
//   run():         adds the job, then looks at has_jobs, at spinning and at sleeping
//   going to spin: sets its bit in spinning, then looks at has_jobs and the injection
//                  queues
//   going to sleep: clears its bit in spinning; if somebody else did, there is a job for
//                  it. Then sets its bit in sleeping, and looks at the same again
//   a thief:       clears a bit in has_jobs, then looks at the deque once more
//   leaving:       reads stopping, then looks at the queues; shutdown() sets it after the
//                  last job was queued
//   the main thread, waiting: sets its bit in sleeping, then looks at Waiter::ready, which
//                  the last done() sets before it looks at sleeping. While it spins, it
//                  watches ready itself
//   run_on_main(): adds the job, then looks at the main thread's bits in spinning and
//                  sleeping; the main thread looks at main_jobs after it has set them
//
// For n new jobs, run() claims n idle threads, each by clearing its bit, so no two jobs
// count on the same one. A claimed thread looks at all queues before it is idle again.

#include <fmt/base.h>
#include <immintrin.h>

#include "Scheduler.h"
#include "ge/base/Assert.h"
#include "ge/base/Bits.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Fiber.h"
#include "ge/os/Futex.h"
#include "ge/os/Thread.h"

namespace ge::jobs {
namespace {

using detail::current_worker;
using detail::g_scheduler;
using detail::Handover;
using detail::JobDeque;
using detail::JobFiber;
using detail::JobSlot;
using detail::kPriorities;
using detail::Scheduler;
using detail::ThreadMask;
using detail::Worker;

[[noreturn]] GE_COLD GE_NOINLINE void queue_full(const Worker* worker, Priority priority) noexcept
{
    const char* const names[kPriorities] = {"high", "normal", "low"};
    char text[320];
    const auto written = fmt::format_to_n(
        text, sizeof(text) - 1,
        "Fatal: the job system's {} is full: it holds {} jobs of {} priority. Raise JobsDesc::queue_capacity, or "
        "queue fewer jobs at once (a parallel_for queues one per worker, however many batches it has).",
        worker != nullptr ? "queue of this thread" : "injection queue", g_scheduler.queue_capacity,
        names[static_cast<u32>(priority)]);
    *written.out = '\0';
    ge::detail::fatal_error(text);
}

[[noreturn]] GE_COLD GE_NOINLINE void main_queue_full() noexcept
{
    char text[320];
    const auto written = fmt::format_to_n(
        text, sizeof(text) - 1,
        "Fatal: the job system's queue of main-thread jobs is full: it holds {} jobs. Call jobs::run_main_jobs() every "
        "frame, or raise JobsDesc::queue_capacity.",
        g_scheduler.queue_capacity);
    *written.out = '\0';
    ge::detail::fatal_error(text);
}

// Queues count jobs of one priority, made by make_slot(i), without waking anybody.
template <class MakeSlot>
void push(Scheduler& scheduler, Worker* worker, Priority priority, u32 count, const MakeSlot& make_slot) noexcept
{
    const auto p = static_cast<u32>(priority);
    GE_ASSERT(p < kPriorities, "JobOptions::priority has no valid value");
    if (worker != nullptr) {
        if (!worker->deques[p].push(count, make_slot)) [[unlikely]] {
            queue_full(worker, priority);
        }
        if (!scheduler.has_jobs[p].test(worker->index)) {
            scheduler.has_jobs[p].set(worker->index);
        }
    } else if (!scheduler.injected[p].push(count, make_slot)) [[unlikely]] {
        queue_full(nullptr, priority);
    }
}

// Takes the oldest job of another thread's deque, whose bit in has_jobs is set.
bool steal_from(Scheduler& scheduler, Worker& thief, u32 victim, u32 priority, JobSlot& job) noexcept
{
    JobDeque& deque = scheduler.workers[victim].deques[priority];
    ThreadMask& has_jobs = scheduler.has_jobs[priority];
    for (;;) {
        switch (deque.steal(job)) {
        case JobDeque::Steal::taken: thief.counters.steals.add(1); return true;
        case JobDeque::Steal::lost: _mm_pause(); continue;
        case JobDeque::Steal::empty: break;
        }
        if (!has_jobs.clear(victim)) {
            return false;
        }
        // The owner may have added jobs just before, and seen the bit still set.
        const u32 added = deque.size();
        if (added == 0) {
            return false;
        }
        has_jobs.set(victim);
        detail::wake(scheduler, added);  // for a worker that fell asleep while the bit was clear
    }
}

// Starts at the thread after this one, so that thieves spread over the victims.
bool steal(Scheduler& scheduler, Worker& worker, u32 priority, JobSlot& job) noexcept
{
    const ThreadMask& has_jobs = scheduler.has_jobs[priority];
    const u32 first_word = worker.index / 64;
    const u64 self = ThreadMask::bit(worker.index);
    const u64 below_self = self - 1;
    for (u32 i = 0; i <= scheduler.mask_words; ++i) {
        const u32 word = (first_word + i) % scheduler.mask_words;
        u64 victims = has_jobs.words[word].load(std::memory_order_seq_cst);
        if (i == 0) {
            victims &= ~(below_self | self);
        } else if (i == scheduler.mask_words) {  // the first word again: its other half
            victims &= below_self;
        }
        for (; victims != 0; victims &= victims - 1) {
            if (steal_from(scheduler, worker, word * 64 + static_cast<u32>(countr_zero(victims)), priority, job)) {
                return true;
            }
        }
    }
    return false;
}

// One priority after the other, so a job of this thread never runs before a more urgent
// one of another thread. The injection queue comes first: it is rarely used, and a thread
// with many jobs of its own must not keep the I/O thread's waiting.
bool find_job(Scheduler& scheduler, Worker& worker, JobSlot& job) noexcept
{
    if (worker.index == 0 && scheduler.main_jobs.pop(job)) {
        return true;
    }
    const u8* const order = detail::kSearchOrder[worker.search_order];
    for (u32 i = 0; i < worker.search_count; ++i) {
        const u8 priority = order[i];
        if (scheduler.injected[priority].pop(job) || worker.deques[priority].pop(job)
            || steal(scheduler, worker, priority, job)) {
            return true;
        }
    }
    return false;
}

// Everything but a plain job: goes on with a fiber, or runs a job on a large stack, or a
// main-thread job. self is the loop's fiber.
GE_NOINLINE void run_special(Scheduler& scheduler, Worker& worker, JobFiber& self, const JobSlot& job) noexcept
{
    worker.counters.jobs.add(job.resumes() == nullptr ? 1 : 0);
    if (job.is_on_main() && !job.needs_large_stack()) {
        self.on_main = true;
        detail::call_and_finish(self, job);
        self.on_main = false;
        return;
    }
    Handover handover;
    JobFiber* to = job.resumes();
    if (to == nullptr) {
        handover.job = &job;
        to = &scheduler.large_fibers.take(worker.large_fibers);
    } else if (to->stack == JobStack::small) {
        // It brings a loop of its own, so this one is free.
        handover.fiber = &self;
        scheduler.small_fibers.make_room(worker.small_fibers);
    }
    detail::switch_to(worker, self.fiber, *to, handover);
}

// True if another thread may have a job for this one.
bool may_find_job(const Scheduler& scheduler, const Worker& worker) noexcept
{
    if (worker.index == 0 && !scheduler.main_jobs.empty()) {
        return true;
    }
    const u8* const order = detail::kSearchOrder[worker.search_order];
    for (u32 i = 0; i < worker.search_count; ++i) {
        if (detail::may_have_jobs(scheduler, order[i], worker.index)) {
            return true;
        }
    }
    return false;
}

// Spins until there may be jobs, or the main thread's own code can go on. False if neither
// happened in time, or shutdown() has begun.
bool spin(Scheduler& scheduler, Worker& worker) noexcept
{
    scheduler.spinning.set(worker.index);
    if (may_find_job(scheduler, worker)) {
        scheduler.spinning.clear(worker.index);
        return true;
    }
    const std::atomic<u64>& word = scheduler.spinning.words[worker.index / 64];
    const u64 self = ThreadMask::bit(worker.index);
    const u64 end = detail::now_ns() + scheduler.spin_ns;
    do {
        for (u32 i = 0; i < 128; ++i) {  // about 5 us
            if ((word.load(std::memory_order_acquire) & self) == 0) {
                return true;
            }
            if (worker.waiter.ready.load(std::memory_order_acquire) != 0) {
                // If somebody has claimed the main thread at this very moment, no worker was
                // idle, and the next one that is looks at the queues.
                scheduler.spinning.clear(worker.index);
                return true;
            }
            _mm_pause();
        }
        // If another program needs this CPU, now is the time to lose it, and not in the
        // middle of the next job.
        os::this_thread::yield();
    } while (detail::now_ns() < end && !scheduler.stopping.load(std::memory_order_relaxed));
    return !scheduler.spinning.clear(worker.index);
}

// Sleeps until there may be jobs. False if there are none and shutdown() has begun.
bool sleep(Scheduler& scheduler, Worker& worker) noexcept
{
    // Read before sleeping and stopping are: every wake changes the word after it changed
    // one of them, so the futex does not sleep through it.
    const u32 seen = worker.wake_word.load(std::memory_order_acquire);
    scheduler.sleeping.set(worker.index);
    // Before the last look at the queues, not after it: whatever was queued before
    // shutdown() is then visible to that look, and no job is left behind.
    const bool stopping = scheduler.stopping.load(std::memory_order_seq_cst);
    const bool look_again = worker.waiter.ready.load(std::memory_order_seq_cst) != 0 || may_find_job(scheduler, worker);
    if (!look_again && !stopping) {
        worker.counters.sleeps.add(1);
#if GE_ENABLE_ASSERTS
        if (worker.index == 1) {
            while (!os::futex_wait_for(worker.wake_word, seen, scheduler.watchdog.interval_ns)) {
                detail::look_for_deadlock(scheduler);
            }
        } else
#endif
        {
            os::futex_wait(worker.wake_word, seen);
        }
    }
    scheduler.sleeping.clear(worker.index);
    return look_again || !stopping;
}

// Waits until there may be jobs. False if there are none and shutdown() has begun.
bool idle(Scheduler& scheduler, Worker& worker) noexcept
{
    worker.counters.idle.begin();
    // Its own deques are empty, since find_job() found nothing, and only this thread adds
    // to them.
    const u8* const order = detail::kSearchOrder[worker.search_order];
    for (u32 i = 0; i < worker.search_count; ++i) {
        scheduler.has_jobs[order[i]].clear(worker.index);
    }
    const bool go_on = (scheduler.spin_ns != 0 && spin(scheduler, worker)) || sleep(scheduler, worker);
    worker.counters.idle.end();
    return go_on;
}

// The thread's loop, on the fiber self: runs jobs, and waits while there are none. On a
// worker, returns after shutdown() set stopping, once no queue has a job left; on the main
// thread, once its own code can go on, which in run_main_jobs() is after main_jobs_left jobs.
void run_worker(JobFiber& self) noexcept
{
    Scheduler& scheduler = g_scheduler;
    JobSlot job;
    self.job = &job;
    for (;;) {
        // Again after every job: it may have waited, and gone on on another thread.
        Worker& worker = *current_worker();
        if (worker.waiter.ready.load(std::memory_order_acquire) != 0) {
            if (worker.main_jobs_left == 0 || !scheduler.main_jobs.pop(job)) {
                return;
            }
            --worker.main_jobs_left;
            run_special(scheduler, worker, self, job);
        } else if (find_job(scheduler, worker, job)) {
            if (job.is_plain()) [[likely]] {
                worker.counters.jobs.add(1);
                detail::call_and_finish(self, job);
            } else {
                run_special(scheduler, worker, self, job);
            }
        } else if (!idle(scheduler, worker)) {
            return;
        }
    }
}

// Has the main thread look for jobs if it waits and has none.
void wake_main_thread(Scheduler& scheduler) noexcept
{
    if (!scheduler.spinning.clear(0)) {
        detail::wake_if_asleep(scheduler, scheduler.workers[0]);
    }
}

}  // namespace

bool detail::may_have_jobs(const Scheduler& scheduler, u32 priority, u32 except) noexcept
{
    if (!scheduler.injected[priority].empty()) {
        return true;
    }
    for (u32 word = 0; word < scheduler.mask_words; ++word) {
        const u64 ignored = word == except / 64 ? ThreadMask::bit(except) : 0;
        if ((scheduler.has_jobs[priority].words[word].load(std::memory_order_seq_cst) & ~ignored) != 0) {
            return true;
        }
    }
    return false;
}

void detail::wake_if_asleep(Scheduler& scheduler, Worker& worker) noexcept
{
    check_scheduler_stays();
    if (scheduler.sleeping.clear(worker.index)) {  // else it is awake, or somebody else wakes it
        worker.wake_word.fetch_add(1, std::memory_order_release);
        os::futex_wake(worker.wake_word, 1);
    }
}

// Of each kind the lowest-numbered first: they have the best CPUs (WorkerPlan.h), and the
// same few stay awake. The main thread last: busy with a job, it is late for its own code.
void detail::wake(Scheduler& scheduler, u32 count) noexcept
{
    check_scheduler_stays();
    const auto but_main = [](u32 word) { return word == 0 ? ThreadMask::bit(0) : 0; };
    for (u32 word = 0; word < scheduler.mask_words; ++word) {
        count -= static_cast<u32>(popcount(scheduler.spinning.claim(word, count, but_main(word))));
        if (count == 0) {
            return;
        }
    }
    for (u32 word = 0; word < scheduler.mask_words; ++word) {
        u64 claimed = scheduler.sleeping.claim(word, count, but_main(word));
        count -= static_cast<u32>(popcount(claimed));
        for (; claimed != 0; claimed &= claimed - 1) {
            Worker& worker = scheduler.workers[word * 64 + static_cast<u32>(countr_zero(claimed))];
            worker.wake_word.fetch_add(1, std::memory_order_release);
            os::futex_wake(worker.wake_word, 1);
        }
        if (count == 0) {
            return;
        }
    }
    wake_main_thread(scheduler);
}

void detail::push_on_main(const JobSlot& job) noexcept
{
    Scheduler& scheduler = g_scheduler;
    if (!scheduler.main_jobs.push(1, [&](u32) { return job; })) [[unlikely]] {
        main_queue_full();
    }
    wake_main_thread(scheduler);
}

void detail::push_copies(const JobSlot& job, u32 count) noexcept
{
    push(g_scheduler, current_worker(), job.priority(), count, [&](u32) { return job; });
}

// The loop is on the job fibers, not on the thread's own stack, so a job that never waits
// needs no switch. A fiber goes back to the pool when the loop ends or when the thread goes
// on with another one, and whoever takes it next continues where it was.
void detail::small_fiber_main(void* user_data, void* message)
{
    JobFiber& self = *static_cast<JobFiber*>(user_data);
    for (;;) {
        finish_switch(message);
        run_worker(self);
        Worker& worker = *current_worker();
        worker.running = nullptr;
        worker.loop_fiber = nullptr;
        Handover handover{.fiber = &self};
        GE_PROFILE_FIBER_SWITCH(*worker.thread_context);
        set_current_fiber_context(worker.thread_context);
        message = os::switch_fiber(self.fiber, worker.thread_fiber, &handover);
    }
}

void detail::large_fiber_main(void* user_data, void* message)
{
    JobFiber& self = *static_cast<JobFiber*>(user_data);
    for (;;) {
        // A copy: when the job waits, the loop goes on and reuses its own.
        const JobSlot job = *static_cast<const Handover*>(message)->job;
        self.job = &job;
        self.on_main = job.is_on_main();
        call_and_finish(self, job);
        self.on_main = false;
        Worker& worker = *current_worker();
        worker.running = worker.loop_fiber;
        Handover handover{.fiber = &self};
        enter_context(worker, *worker.loop_fiber);
        message = os::switch_fiber(self.fiber, worker.loop_fiber->fiber, &handover);
    }
}

void run(Span<const JobDecl> jobs, Counter* counter) noexcept
{
    GE_ASSERT(is_initialized(), "jobs::run() before jobs::initialize()");
    Scheduler& scheduler = g_scheduler;
    const auto count = static_cast<u32>(jobs.size());
    if (count == 0) {
        return;
    }
    if (counter != nullptr) {
        counter->add(count);
    }
    if (detail::job_events_on()) [[unlikely]] {
        detail::record_queued(count, counter);
    }
    Worker* const worker = current_worker();
    const detail::OutsideCall outside(worker);
    // Neighbors of the same priority are added together.
    for (u32 first = 0; first < count;) {
        const Priority priority = jobs[first].options.priority;
        u32 end = first + 1;
        while (end < count && jobs[end].options.priority == priority) {
            ++end;
        }
        push(scheduler, worker, priority, end - first, [&](u32 i) {
            const JobDecl& decl = jobs[first + i];
            GE_ASSERT(decl.entry != nullptr, "JobDecl::entry is required");
            return JobSlot::make_decl(decl, counter);
        });
        first = end;
    }
    detail::wake(scheduler, count);
}

void run(const JobDecl& job, Counter* counter) noexcept
{
    run(Span<const JobDecl>(&job, 1), counter);
}

void detail::run_inline(InlineInvoke invoke, const InlineCapture& capture, const JobOptions& options, Counter* counter,
                        bool on_main) noexcept
{
    GE_ASSERT(is_initialized(), "jobs::run() before jobs::initialize()");
    if (counter != nullptr) {
        counter->add();
    }
    if (job_events_on()) [[unlikely]] {
        record_queued(1, counter);
    }
    Worker* const worker = current_worker();
    const OutsideCall outside(worker);
    const auto make_slot = [&](u32) {
        JobSlot job;
        std::memcpy(job.capture, capture.bytes, sizeof(job.capture));
        job.function = reinterpret_cast<std::uintptr_t>(invoke);
        job.tail = JobSlot::make_tail(counter, options);
        return job;
    };
    if (on_main) {
        JobSlot job = make_slot(0);
        job.tail |= JobSlot::kOnMain;
        push_on_main(job);
        return;
    }
    push(g_scheduler, worker, options.priority, 1, make_slot);
    wake(g_scheduler, 1);
}

// --- Main-thread jobs ---------------------------------------------------------------------

void run_on_main(const JobDecl& job, Counter* counter) noexcept
{
    GE_ASSERT(is_initialized(), "jobs::run_on_main() before jobs::initialize()");
    GE_ASSERT(job.entry != nullptr, "JobDecl::entry is required");
    if (counter != nullptr) {
        counter->add();
    }
    if (detail::job_events_on()) [[unlikely]] {
        detail::record_queued(1, counter);
    }
    const detail::OutsideCall outside(current_worker());
    JobSlot slot = JobSlot::make_decl(job, counter);
    slot.tail |= JobSlot::kOnMain;
    detail::push_on_main(slot);
}

void detail::run_loop_on_main() noexcept
{
    Scheduler& scheduler = g_scheduler;
    Worker& main_thread = scheduler.workers[0];
    Handover nothing;
    switch_to(main_thread, main_thread.thread_fiber, scheduler.small_fibers.take(main_thread.small_fibers), nothing);
}

bool detail::main_may_find_job(const Scheduler& scheduler) noexcept
{
    return may_find_job(scheduler, scheduler.workers[0]);
}

// As sleep(), but the workers have ended: only a thread that is not the scheduler's can let a
// job go on.
bool detail::wait_for_last_job(Scheduler& scheduler) noexcept
{
    Worker& main_thread = scheduler.workers[0];
    for (u32 i = 0; i < kShutdownWaits; ++i) {
        const u32 seen = main_thread.wake_word.load(std::memory_order_acquire);
        scheduler.sleeping.set(0);
        const bool found = may_find_job(scheduler, main_thread)
            || os::futex_wait_for(main_thread.wake_word, seen, scheduler.shutdown_wait_ns);
        scheduler.sleeping.clear(0);
        if (found) {
            return true;
        }
    }
    return may_find_job(scheduler, main_thread);
}

// On a job fiber, not on the main thread's own stack: a job that waits then parks, and does
// not hold up the caller.
void run_main_jobs() noexcept
{
    GE_ASSERT(is_initialized(), "jobs::run_main_jobs() before jobs::initialize()");
    Worker& main_thread = g_scheduler.workers[0];
    GE_ASSERT(current_worker() == &main_thread && main_thread.running == nullptr && main_thread.inline_job == nullptr,
              "jobs::run_main_jobs() is for the main thread's own code, not for jobs or other threads");
    // Those queued so far: one that queues itself again must not keep the frame here.
    const u32 count = g_scheduler.main_jobs.size();
    if (count == 0) {
        return;
    }
    main_thread.main_jobs_left = count;
    main_thread.waiter.ready.store(1, std::memory_order_relaxed);  // the loop takes no others
    detail::run_loop_on_main();
    main_thread.waiter.ready.store(0, std::memory_order_relaxed);
    main_thread.main_jobs_left = 0;
}

}  // namespace ge::jobs
