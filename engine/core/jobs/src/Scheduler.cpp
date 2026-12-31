// Starting and stopping the job system (F6.2, F6.3). See ge/jobs/Jobs.h.

#include "Scheduler.h"

#include <fmt/base.h>
#include <new>

#include "WorkerPlan.h"
#include "ge/base/Allocator.h"
#include "ge/base/Assert.h"
#include "ge/base/Log.h"
#include "ge/base/MemoryTag.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Futex.h"
#include "ge/os/SystemInfo.h"

GE_DECLARE_LOG_CATEGORY(jobs);
GE_DEFINE_LOG_CATEGORY(jobs, info);

namespace ge::jobs {
namespace {

using detail::JobFiber;
using detail::Scheduler;
using detail::Worker;
using detail::WorkerPlan;
using WorkerHeap = HeapAlloc<MemoryTag::jobs>;

constinit Scheduler g_scheduler;

// Free small fibers that each thread keeps for itself. Measured (jobs/KT.md, 2026-12-31):
// when every thread takes and frees fibers all the time, 4 cost a tenth of none; with a
// microsecond of work in between, 8 are no faster than 4.
constexpr u32 kCachedSmallFibers = 4;
static_assert(kMaxFibers + (kMaxWorkers + 1) * (1 + kCachedSmallFibers) <= detail::FiberPool::kMaxFibers);

Worker* allocate_workers(u32 count) noexcept
{
    auto* const workers = static_cast<Worker*>(WorkerHeap{}.allocate(count * sizeof(Worker), alignof(Worker)));
    for (u32 i = 0; i < count; ++i) {
        ::new (static_cast<void*>(workers + i)) Worker;
        workers[i].index = i;
    }
    return workers;
}

void free_workers(Worker* workers, u32 count) noexcept
{
    for (u32 i = 0; i < count; ++i) {
        workers[i].~Worker();
    }
    WorkerHeap{}.deallocate(workers, count * sizeof(Worker));
}

// A worker's loop, until shutdown().
void run_worker(Worker& worker) noexcept
{
    for (;;) {
        // Read before stopping: shutdown() sets that first, so a wake between the two
        // reads changes the word and the futex does not sleep.
        const u32 seen = worker.wake_word.load(std::memory_order_acquire);
        if (g_scheduler.stopping.load(std::memory_order_acquire)) {
            return;
        }
        os::futex_wait(worker.wake_word, seen);
    }
}

// What every fiber of the pools runs. The loop is on the job fibers, not on the thread's
// own stack, so a job that never waits needs no switch (F6.4). A fiber goes back to the
// pool when its thread ends, and the next thread that takes it continues here.
void job_fiber_main(void* user_data, void* message)
{
    JobFiber& self = *static_cast<JobFiber*>(user_data);
    for (;;) {
        Worker& worker = *static_cast<Worker*>(message);
        run_worker(worker);
        message = os::switch_fiber(self.fiber, worker.thread_fiber, &self);
    }
}

void worker_main(void* user_data)
{
    Worker& worker = *static_cast<Worker*>(user_data);
    if (!worker.thread_fiber.adopt_thread()) {
        ge::detail::fatal_error("Fatal: a job worker's thread could not become a fiber");
    }
    JobFiber& first = g_scheduler.small_fibers.take(worker.small_fibers);
    void* const last = os::switch_fiber(worker.thread_fiber, first.fiber, &worker);
    g_scheduler.small_fibers.put(worker.small_fibers, *static_cast<JobFiber*>(last));
    worker.thread_fiber.destroy();
}

Result<void> create_fibers(Scheduler& scheduler, const JobsDesc& desc) noexcept
{
    const u32 threads = scheduler.worker_count + 1;
    const Result<void> small = scheduler.small_fibers.create({
        .entry = &job_fiber_main,
        .stack = JobStack::small,
        .stack_size = desc.small_stack,
        .waiting = desc.small_fibers,
        .threads = threads,
        .cached_per_thread = kCachedSmallFibers,
    });
    if (!small) {
        return small;
    }
    return scheduler.large_fibers.create({
        .entry = &job_fiber_main,
        .stack = JobStack::large,
        .stack_size = desc.large_stack,
        .waiting = desc.large_fibers,
        .threads = threads,
        .cached_per_thread = 0,  // jobs with large stacks are few and long; a spare is 512 KiB
    });
}

// "worker 3", and "worker 12 E" on an efficiency core of a hybrid CPU.
Result<void> start_worker(Worker& worker, const WorkerPlan& plan) noexcept
{
    worker.takes_background_first = plan.takes_background_first(worker.index);
    char name[os::Thread::kMaxNameLength + 1];
    const auto written = fmt::format_to_n(name, sizeof(name) - 1, "worker {}{}", worker.index,
                                          worker.takes_background_first ? " E" : "");
    *written.out = '\0';
    return worker.thread.create(
        {.entry = &worker_main, .user_data = &worker, .name = name, .affinity = plan.affinity_of(worker.index)});
}

// Undoes initialize(), also when only some of the threads have started.
void stop_workers(Scheduler& scheduler) noexcept
{
    scheduler.stopping.store(true, std::memory_order_release);
    for (u32 i = 1; i <= scheduler.worker_count; ++i) {
        Worker& worker = scheduler.workers[i];
        if (!worker.thread.is_empty()) {
            worker.wake_word.fetch_add(1, std::memory_order_release);
            os::futex_wake_all(worker.wake_word);
        }
    }
    for (u32 i = 1; i <= scheduler.worker_count; ++i) {
        scheduler.workers[i].thread.join();
    }
    for (u32 i = 0; i <= scheduler.worker_count; ++i) {
        scheduler.small_fibers.flush(scheduler.workers[i].small_fibers);
        scheduler.large_fibers.flush(scheduler.workers[i].large_fibers);
    }
    scheduler.small_fibers.destroy();
    scheduler.large_fibers.destroy();
    scheduler.workers[0].thread_fiber.destroy();
    free_workers(scheduler.workers, scheduler.worker_count + 1);
    scheduler.workers = nullptr;
    scheduler.worker_count = 0;
    scheduler.stopping.store(false, std::memory_order_relaxed);
}

// False, after logging why, if a value is out of its range.
bool is_valid(const JobsDesc& desc) noexcept
{
    if (desc.workers > kMaxWorkers) {
        GE_LOG(jobs, error, "JobsDesc::workers is {}; the most is {}", desc.workers, kMaxWorkers);
        return false;
    }
    if (desc.small_fibers > kMaxFibers || desc.large_fibers > kMaxFibers) {
        GE_LOG(jobs, error, "JobsDesc::small_fibers is {} and large_fibers {}; the most is {} each", desc.small_fibers,
               desc.large_fibers, kMaxFibers);
        return false;
    }
    if (desc.small_stack < kMinFiberStack || desc.large_stack < desc.small_stack) {
        GE_LOG(jobs, error,
               "JobsDesc::small_stack is {} and large_stack {}; the least is {}, and large not below small",
               desc.small_stack, desc.large_stack, kMinFiberStack);
        return false;
    }
    return true;
}

void log_workers(const WorkerPlan& plan) noexcept
{
    const char* const pinned = plan.pinned ? ", each pinned to its CPU" : "";
    if (plan.split_by_kind) {
        u32 background = 0;
        for (u32 worker = 1; worker <= plan.worker_count; ++worker) {
            background += plan.takes_background_first(worker) ? 1 : 0;
        }
        GE_LOG(jobs, info, "{} workers and the main thread; {} workers on performance cores, {} on efficiency cores{}",
               plan.worker_count, plan.worker_count - background, background, pinned);
    } else {
        GE_LOG(jobs, info, "{} workers and the main thread{}", plan.worker_count, pinned);
    }
}

}  // namespace

Result<void> initialize(const JobsDesc& desc) noexcept
{
    Scheduler& scheduler = g_scheduler;
    GE_ASSERT(!is_initialized(), "jobs::initialize() called twice: call jobs::shutdown() first");
    GE_ASSERT(os::is_initialized(), "jobs::initialize() before os::initialize()");
    if (is_initialized()) {
        return {};
    }
    if (!is_valid(desc)) {
        return unexpected(ErrorCode::invalid_argument);
    }

    WorkerPlan plan;
    detail::plan_workers(os::cpu_topology(), desc, plan);
    scheduler.workers = allocate_workers(plan.worker_count + 1);
    scheduler.worker_count = plan.worker_count;
    scheduler.main_thread_id = os::this_thread::id();

    Result<void> started = scheduler.workers[0].thread_fiber.adopt_thread();
    if (started) {
        started = create_fibers(scheduler, desc);
    }
    for (u32 i = 1; started && i <= plan.worker_count; ++i) {
        started = start_worker(scheduler.workers[i], plan);
    }
    if (!started) {
        GE_LOG(jobs, error, "cannot start {} job workers and their fibers (OS error {})", plan.worker_count,
               started.error().os_code);
        stop_workers(scheduler);
        return started;
    }
    scheduler.initialized.store(true, std::memory_order_release);
    log_workers(plan);
    return {};
}

void shutdown() noexcept
{
    if (!is_initialized()) {
        return;
    }
    GE_ASSERT(os::this_thread::id() == g_scheduler.main_thread_id,
              "jobs::shutdown() must run on the thread that called jobs::initialize()");
    g_scheduler.initialized.store(false, std::memory_order_release);
    stop_workers(g_scheduler);
}

bool is_initialized() noexcept
{
    return g_scheduler.initialized.load(std::memory_order_acquire);
}

u32 worker_count() noexcept
{
    return is_initialized() ? g_scheduler.worker_count : 0;
}

}  // namespace ge::jobs
