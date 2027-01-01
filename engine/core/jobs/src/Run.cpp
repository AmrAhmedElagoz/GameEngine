// Queuing, finding and running jobs (F6.4). See ge/jobs/Jobs.h.
//
// Nothing here may lose a job or a wake. The rule is the same everywhere: a thread first
// writes its own side and then reads the other's, both seq_cst, so of two threads that
// do this at the same time at least one sees the other.
//
//   run():         adds the job, then looks at has_jobs and at sleeping
//   going to sleep: sets its bit in sleeping, then looks at has_jobs and the injection
//                  queues
//   a thief:       clears a bit in has_jobs, then looks at the deque once more
//   leaving:       reads stopping, then looks at the queues; shutdown() sets it after the
//                  last job was queued
//   the main thread, waiting: sets its bit in sleeping, then looks at Waiter::ready, which
//                  the last done() sets before it looks at sleeping

#include <fmt/base.h>
#include <immintrin.h>

#include "Scheduler.h"
#include "ge/base/Assert.h"
#include "ge/base/Bits.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Fiber.h"
#include "ge/os/Futex.h"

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
bool steal_from(Scheduler& scheduler, u32 victim, u32 priority, JobSlot& job) noexcept
{
    JobDeque& deque = scheduler.workers[victim].deques[priority];
    ThreadMask& has_jobs = scheduler.has_jobs[priority];
    for (;;) {
        switch (deque.steal(job)) {
        case JobDeque::Steal::taken: return true;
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
bool steal(Scheduler& scheduler, const Worker& worker, u32 priority, JobSlot& job) noexcept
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
            if (steal_from(scheduler, word * 64 + static_cast<u32>(countr_zero(victims)), priority, job)) {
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

// Goes on with a fiber, or runs a job on a large stack. self is the loop's fiber.
GE_NOINLINE void switch_for(Scheduler& scheduler, Worker& worker, JobFiber& self, const JobSlot& job) noexcept
{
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

// Sleeps until there may be jobs. False if there are none and shutdown() has begun.
bool sleep(Scheduler& scheduler, Worker& worker) noexcept
{
    const u8* const order = detail::kSearchOrder[worker.search_order];
    // Its own deques are empty, since find_job() found nothing, and only this thread adds
    // to them.
    for (u32 i = 0; i < worker.search_count; ++i) {
        scheduler.has_jobs[order[i]].clear(worker.index);
    }
    // Read before sleeping and stopping are: every wake changes the word after it changed
    // one of them, so the futex does not sleep through it.
    const u32 seen = worker.wake_word.load(std::memory_order_acquire);
    scheduler.sleeping.set(worker.index);
    // Before the last look at the queues, not after it: whatever was queued before
    // shutdown() is then visible to that look, and no job is left behind.
    const bool stopping = scheduler.stopping.load(std::memory_order_seq_cst);
    bool look_again = worker.waiter.ready.load(std::memory_order_seq_cst) != 0;
    for (u32 i = 0; i < worker.search_count && !look_again; ++i) {
        look_again = detail::may_have_jobs(scheduler, order[i], worker.index);
    }
    if (!look_again && !stopping) {
        os::futex_wait(worker.wake_word, seen);
    }
    scheduler.sleeping.clear(worker.index);
    return look_again || !stopping;
}

// The thread's loop, on the fiber self: runs jobs, and sleeps while there are none. On a
// worker, returns after shutdown() set stopping, once no queue has a job left; on the main
// thread, once its own code can go on.
void run_worker(JobFiber& self) noexcept
{
    Scheduler& scheduler = g_scheduler;
    JobSlot job;
    self.job = &job;
    for (;;) {
        // Again after every job: it may have waited, and gone on on another thread.
        Worker& worker = *current_worker();
        if (worker.waiter.ready.load(std::memory_order_acquire) != 0) {
            return;
        }
        if (find_job(scheduler, worker, job)) {
            if (job.is_plain()) [[likely]] {
                detail::call_and_finish(job, true);
            } else {
                switch_for(scheduler, worker, self, job);
            }
        } else if (!sleep(scheduler, worker)) {
            return;
        }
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
    if (scheduler.sleeping.clear(worker.index)) {  // else it is awake, or somebody else wakes it
        worker.wake_word.fetch_add(1, std::memory_order_release);
        os::futex_wake(worker.wake_word, 1);
    }
}

// The lowest-numbered first: they have the best CPUs (WorkerPlan.h), and the same few stay
// awake. The main thread last: busy with a job, it is late for its own code.
void detail::wake(Scheduler& scheduler, u32 count) noexcept
{
    for (u32 word = 0; word < scheduler.mask_words; ++word) {
        u64 asleep = scheduler.sleeping.words[word].load(std::memory_order_seq_cst);
        if (word == 0) {
            asleep &= ~u64{1};
        }
        while (asleep != 0) {
            const u32 index = word * 64 + static_cast<u32>(countr_zero(asleep));
            asleep &= asleep - 1;
            if (!scheduler.sleeping.clear(index)) {
                continue;  // somebody else wakes this one
            }
            Worker& worker = scheduler.workers[index];
            worker.wake_word.fetch_add(1, std::memory_order_release);
            os::futex_wake(worker.wake_word, 1);
            if (--count == 0) {
                return;
            }
        }
    }
    wake_if_asleep(scheduler, scheduler.workers[0]);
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
        call_and_finish(job, true);
        Worker& worker = *current_worker();
        worker.running = worker.loop_fiber;
        Handover handover{.fiber = &self};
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
    Worker* const worker = current_worker();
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
    if (on_main) {
        ge::detail::fatal_error("Fatal: jobs::run_on_main() is not implemented yet (F6.7)");
    }
    if (counter != nullptr) {
        counter->add();
    }
    push(g_scheduler, current_worker(), options.priority, 1, [&](u32) {
        JobSlot job;
        std::memcpy(job.capture, capture.bytes, sizeof(job.capture));
        job.function = reinterpret_cast<std::uintptr_t>(invoke);
        job.tail = JobSlot::make_tail(counter, options);
        return job;
    });
    wake(g_scheduler, 1);
}

}  // namespace ge::jobs
