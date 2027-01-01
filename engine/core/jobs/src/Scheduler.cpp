// Starting and stopping the job system (F6.2 to F6.12). See ge/jobs/Jobs.h.

#include "Scheduler.h"

#include <fmt/base.h>
#include <new>

#include "WorkerPlan.h"
#include "ge/base/Allocator.h"
#include "ge/base/Assert.h"
#include "ge/base/Bits.h"
#include "ge/base/FiberContext.h"
#include "ge/base/Log.h"
#include "ge/base/MemoryTag.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Futex.h"
#include "ge/os/SystemInfo.h"

GE_DECLARE_LOG_CATEGORY(jobs);
GE_DEFINE_LOG_CATEGORY(jobs, info);

namespace ge::jobs {

constinit detail::Scheduler detail::g_scheduler;

namespace {

using detail::g_scheduler;
using detail::JobDeque;
using detail::JobFiber;
using detail::JobSlot;
using detail::kPriorities;
using detail::Scheduler;
using detail::Worker;
using detail::WorkerPlan;
using WorkerHeap = HeapAlloc<MemoryTag::jobs>;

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

// One block for the deques of all threads, the injection queues and the main-thread jobs.
usize slots_bytes(u32 threads, u32 capacity) noexcept
{
    return (usize{threads + 1} * kPriorities + 1) * capacity * sizeof(JobSlot);
}

void create_queues(Scheduler& scheduler, u32 capacity) noexcept
{
    const u32 threads = scheduler.worker_count + 1;
    void* const memory = WorkerHeap{}.allocate(slots_bytes(threads, capacity), GE_CACHE_LINE);
    scheduler.slots = static_cast<u64*>(memory);
    scheduler.queue_capacity = capacity;
    scheduler.mask_words = (threads + 63) / 64;
    u64* next = scheduler.slots;
    for (u32 i = 0; i < threads; ++i) {
        for (JobDeque& deque : scheduler.workers[i].deques) {
            deque.init(next, capacity);
            next += usize{capacity} * JobDeque::kWords;
        }
    }
    for (detail::InjectionQueue& queue : scheduler.injected) {
        queue.init(reinterpret_cast<JobSlot*>(next), capacity);
        next += usize{capacity} * JobDeque::kWords;
    }
    scheduler.main_jobs.init(reinterpret_cast<JobSlot*>(next), capacity);
}

void free_queues(Scheduler& scheduler) noexcept
{
    WorkerHeap{}.deallocate(scheduler.slots, slots_bytes(scheduler.worker_count + 1, scheduler.queue_capacity));
    scheduler.slots = nullptr;
}

// On the worker's own thread, before it runs fibers.
void adopt_context(Worker& worker) noexcept
{
    FiberContext& context = *current_fiber_context();
    context.job_worker = &worker;
    worker.thread_context = &context;
    worker.memory_counters = context.memory_counters;
    worker.frame_arena = context.frame_arena;
}

void worker_main(void* user_data)
{
    Worker& worker = *static_cast<Worker*>(user_data);
    if (!worker.thread_fiber.adopt_thread()) {
        ge::detail::fatal_error("Fatal: a job worker's thread could not become a fiber");
    }
    adopt_context(worker);
    detail::Handover nothing;
    detail::switch_to(worker, worker.thread_fiber, g_scheduler.small_fibers.take(worker.small_fibers), nothing);
    worker.thread_fiber.destroy();
}

Result<void> create_fibers(Scheduler& scheduler, const JobsDesc& desc) noexcept
{
    const u32 threads = scheduler.worker_count + 1;
    const Result<void> small = scheduler.small_fibers.create({
        .entry = &detail::small_fiber_main,
        .stack = JobStack::small,
        .stack_size = desc.small_stack,
        .waiting = desc.small_fibers,
        .threads = threads,
        .cached_per_thread = detail::kCachedSmallFibers,
    });
    if (!small) {
        return small;
    }
    const Result<void> large = scheduler.large_fibers.create({
        .entry = &detail::large_fiber_main,
        .stack = JobStack::large,
        .stack_size = desc.large_stack,
        .waiting = desc.large_fibers,
        .threads = threads,
        .cached_per_thread = 0,  // jobs with large stacks are few and long; a spare is 512 KiB
    });
    if (!large) {
        return large;
    }
#if GE_ENABLE_PROFILING
    for (const detail::FiberPool* const pool : {&scheduler.small_fibers, &scheduler.large_fibers}) {
        for (u32 i = 0; i < pool->fiber_count(); ++i) {
            JobFiber& fiber = pool->fiber(i);
            fiber.context.profiler_name = detail::fiber_track_name(fiber.stack, i);
        }
    }
#endif
    return {};
}

// "worker 3", and "worker 12 E" on an efficiency core of a hybrid CPU.
Result<void> start_worker(Worker& worker, const WorkerPlan& plan) noexcept
{
    worker.takes_background_first = plan.takes_background_first(worker.index);
    worker.search_order = worker.takes_background_first ? 1 : 0;
    char name[os::Thread::kMaxNameLength + 1];
    const auto written = fmt::format_to_n(name, sizeof(name) - 1, "worker {}{}", worker.index,
                                          worker.takes_background_first ? " E" : "");
    *written.out = '\0';
    return worker.thread.create(
        {.entry = &worker_main, .user_data = &worker, .name = name, .affinity = plan.affinity_of(worker.index)});
}

// Also when only some of the threads have started.
void stop_workers(Scheduler& scheduler) noexcept
{
    scheduler.stopping.store(true, std::memory_order_seq_cst);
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
}

// Returns once no thread that is not the scheduler's is inside a call (OutsideCall).
void wait_for_outside_calls(const Scheduler& scheduler) noexcept
{
    while (scheduler.outside_calls.load(std::memory_order_acquire) != 0) {
        os::this_thread::yield();
    }
}

// Undoes the rest of initialize(), once the workers have ended.
void free_scheduler(Scheduler& scheduler) noexcept
{
    for (u32 i = 0; i <= scheduler.worker_count; ++i) {
        scheduler.small_fibers.flush(scheduler.workers[i].small_fibers);
        scheduler.large_fibers.flush(scheduler.workers[i].large_fibers);
    }
    scheduler.small_fibers.destroy();
    scheduler.large_fibers.destroy();
    scheduler.workers[0].thread_fiber.destroy();
    current_fiber_context()->job_worker = nullptr;
    free_queues(scheduler);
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
    if (desc.queue_capacity == 0 || desc.queue_capacity > kMaxQueueCapacity) {
        GE_LOG(jobs, error, "JobsDesc::queue_capacity is {}; it must be 1 to {}", desc.queue_capacity,
               kMaxQueueCapacity);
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
    scheduler.started = detail::read_clocks();
    scheduler.ns_per_tick.store(0.0, std::memory_order_relaxed);
#if GE_ENABLE_ASSERTS
    scheduler.watchdog.looks = 0;
    scheduler.watchdog.warnings.store(0, std::memory_order_relaxed);
#endif
    Worker& main_thread = scheduler.workers[0];
    main_thread.search_count = kPriorities - 1;  // not low
    main_thread.waiter.main_thread = &main_thread;
    // The OS gives this stack at least 1 MiB, so an inline job finds more than enough.
    main_thread.inline_limit = static_cast<const char*>(detail::stack_position()) - 128 * usize{1024};
    create_queues(scheduler, bit_ceil(desc.queue_capacity));
    adopt_context(main_thread);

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
        free_scheduler(scheduler);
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
    // One may be about to queue a job that its done() let go on: before the workers leave.
    wait_for_outside_calls(g_scheduler);
    stop_workers(g_scheduler);
    // The main-thread jobs that are left, also those that the workers' last jobs queued, and
    // whatever these queue or let go on. Nobody else is there to run it, so this takes low
    // priority, too. The loop returns once it finds nothing, because stopping is set.
    g_scheduler.workers[0].search_count = detail::kPriorities;
    detail::run_loop_on_main();
    // And one may have let the last of these jobs run, and still be waking threads for it.
    wait_for_outside_calls(g_scheduler);
    detail::log_statistics(g_scheduler);
    free_scheduler(g_scheduler);
    g_scheduler.initialized.store(false, std::memory_order_release);  // the last jobs may still call run()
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
