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
using detail::JobDeque;
using detail::JobFiber;
using detail::JobSlot;
using detail::kPriorities;
using detail::Scheduler;
using detail::ThreadMask;
using detail::Worker;

// The order in which a worker looks for jobs, by Worker::takes_background_first.
constexpr u8 kSearchOrder[2][kPriorities] = {
    {static_cast<u8>(Priority::high), static_cast<u8>(Priority::normal), static_cast<u8>(Priority::low)},
    {static_cast<u8>(Priority::normal), static_cast<u8>(Priority::low), static_cast<u8>(Priority::high)},
};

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

// Wakes up to count sleeping workers, the lowest-numbered first: they have the best CPUs
// (WorkerPlan.h), and the same few stay awake.
void wake(Scheduler& scheduler, u32 count) noexcept
{
    for (u32 word = 0; word < scheduler.mask_words; ++word) {
        u64 asleep = scheduler.sleeping.words[word].load(std::memory_order_seq_cst);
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
        wake(scheduler, added);  // for a worker that fell asleep while the bit was clear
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
    for (const u8 priority : kSearchOrder[worker.takes_background_first ? 1 : 0]) {
        if (scheduler.injected[priority].pop(job) || worker.deques[priority].pop(job)
            || steal(scheduler, worker, priority, job)) {
            return true;
        }
    }
    return false;
}

void call_and_finish(const JobSlot& job)
{
    job.call();
    if (Counter* const counter = job.counter(); counter != nullptr) {
        counter->done();
    }
}

void run_job(Scheduler& scheduler, Worker& worker, JobFiber& self, JobSlot& job) noexcept
{
    if (!job.needs_large_stack()) [[likely]] {
        call_and_finish(job);
        return;
    }
    JobFiber& large = scheduler.large_fibers.take(worker.large_fibers);
    void* const finished = os::switch_fiber(self.fiber, large.fiber, &job);
    scheduler.large_fibers.put(worker.large_fibers, *static_cast<JobFiber*>(finished));
}

// True if a worker that is about to sleep has to look again.
bool may_have_jobs(const Scheduler& scheduler) noexcept
{
    for (u32 priority = 0; priority < kPriorities; ++priority) {
        if (!scheduler.injected[priority].empty()) {
            return true;
        }
        for (u32 word = 0; word < scheduler.mask_words; ++word) {
            if (scheduler.has_jobs[priority].words[word].load(std::memory_order_seq_cst) != 0) {
                return true;
            }
        }
    }
    return false;
}

// Sleeps until there may be jobs. False if there are none and shutdown() has begun.
bool sleep(Scheduler& scheduler, Worker& worker) noexcept
{
    // Its own deques are empty, since find_job() found nothing, and only this thread adds
    // to them.
    for (ThreadMask& has_jobs : scheduler.has_jobs) {
        has_jobs.clear(worker.index);
    }
    // Read before sleeping and stopping are: every wake changes the word after it changed
    // one of them, so the futex does not sleep through it.
    const u32 seen = worker.wake_word.load(std::memory_order_acquire);
    scheduler.sleeping.set(worker.index);
    // Before the last look at the queues, not after it: whatever was queued before
    // shutdown() is then visible to that look, and no job is left behind.
    const bool stopping = scheduler.stopping.load(std::memory_order_seq_cst);
    const bool look_again = may_have_jobs(scheduler);
    if (!look_again && !stopping) {
        os::futex_wait(worker.wake_word, seen);
    }
    scheduler.sleeping.clear(worker.index);
    return look_again || !stopping;
}

}  // namespace

void detail::run_worker(Worker& worker, JobFiber& self) noexcept
{
    Scheduler& scheduler = g_scheduler;
    worker.loop_fiber = &self;
    JobSlot job;
    do {
        while (find_job(scheduler, worker, job)) {
            run_job(scheduler, worker, self, job);
        }
    } while (sleep(scheduler, worker));
}

void detail::large_fiber_main(void* user_data, void* message)
{
    JobFiber& self = *static_cast<JobFiber*>(user_data);
    for (;;) {
        // A copy: once the job can wait (F6.5), the loop goes on and reuses its own.
        const JobSlot job = *static_cast<const JobSlot*>(message);
        call_and_finish(job);
        message = os::switch_fiber(self.fiber, current_worker()->loop_fiber->fiber, &self);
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
            JobSlot job = {};
            std::memcpy(job.capture, static_cast<const void*>(&decl.data), sizeof(decl.data));
            job.function = reinterpret_cast<std::uintptr_t>(decl.entry);
            job.tail = JobSlot::make_tail(counter, decl.options) | JobSlot::kIsDecl;
            return job;
        });
        first = end;
    }
    wake(scheduler, count);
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

Counter::~Counter()
{
    GE_ASSERT(value() == 0, "a jobs::Counter was destroyed while {} of its jobs had not finished", value());
}

void Counter::add(u32 count) noexcept
{
    // The queue the job goes through orders the rest.
    m_value.fetch_add(count, std::memory_order_relaxed);
}

void Counter::done(u32 count) noexcept
{
    // The waiter may destroy the counter as soon as this has brought it to 0.
    [[maybe_unused]] const u32 before = m_value.fetch_sub(count, std::memory_order_acq_rel);
    GE_ASSERT(before >= count, "Counter::done() called more often than add()");
}

}  // namespace ge::jobs
