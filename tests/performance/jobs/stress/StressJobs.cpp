#include "StressJobs.h"

#include <atomic>
#include <chrono>
#include <cstdio>

#include <immintrin.h>

#include "ge/base/Allocator.h"
#include "ge/base/Array.h"
#include "ge/base/FiberContext.h"
#include "ge/base/Log.h"
#include "ge/base/StackAlloc.h"
#include "ge/jobs/TaskGraph.h"

namespace stress {

using ge::hash_combine;
using ge::Span;
using ge::jobs::Counter;
using ge::jobs::FrameInfo;
using ge::jobs::JobDecl;
using ge::jobs::JobOptions;
using ge::jobs::JobRange;
using ge::jobs::JobStack;
using ge::jobs::Priority;
using ge::jobs::StageId;
using ge::jobs::TaskGraph;

namespace {

template <class T>
using Scratch = ge::Array<T, ge::ScratchAlloc>;

// --- Delays ---------------------------------------------------------------------------------

// Written while no job runs.
bool g_delays = true;
u64 g_delay_seed = 0;

void spin_for(u32 ns) noexcept
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::nanoseconds(ns);
    while (std::chrono::steady_clock::now() < until) {
        _mm_pause();
    }
}

void spin(u32 pauses) noexcept
{
    for (u32 i = 0; i < pauses; ++i) {
        _mm_pause();
    }
}

// Gives the CPU to other threads for that long, well below a millisecond.
void pause_for(u32 ns) noexcept
{
#if defined(_WIN32)
    // A sleep lasts until the next timer tick there, up to 16 ms, and the run would take 20 times
    // as long.
    const auto until = std::chrono::steady_clock::now() + std::chrono::nanoseconds(ns);
    while (std::chrono::steady_clock::now() < until) {
        ge::os::this_thread::yield();
    }
#else
    ge::os::this_thread::sleep(ns);
#endif
}

// Rare, because a round has thousands of jobs: most of them go on at once. place: which of a
// job's delays this is.
void delay(u64 id, u32 place) noexcept
{
    if (!g_delays) {
        return;
    }
    Random random(hash_combine(g_delay_seed, id), place);
    const u32 roll = random.below(8192);
    if (roll == 0) {
        pause_for(20'000);
    } else if (roll < 32) {
        ge::os::this_thread::yield();
    } else if (roll < 256) {
        spin(random.below(64));
    }
}

void delay_stage(u64 id) noexcept
{
    if (!g_delays) {
        return;
    }
    Random random(hash_combine(g_delay_seed, id), 0);
    const u32 roll = random.below(8);
    if (roll == 0) {
        pause_for(20'000 + 1000 * random.below(50));
    } else if (roll == 1) {
        ge::os::this_thread::yield();
    } else if (roll < 6) {
        spin(random.below(1024));
    }
}

// --- Trees ----------------------------------------------------------------------------------

// A sum that is right only if one job at a time adds to it.
struct LockedSum {
    ge::jobs::Mutex mutex;
    u64 sum = 0;
};

struct Shared {
    ReadThread* reader = nullptr;
    u32 main_thread = 0;  // its ID
    LockedSum sums[4];
};

void check_main_thread(const Shared& shared, u64 id) noexcept
{
    if (ge::os::this_thread::id() != shared.main_thread) {
        report_failure("work for the main thread ran on another one", id);
    }
}

struct TaskJob {
    Task task;
    Shared* shared = nullptr;
    TaskResult* out = nullptr;
};

void run_task(const TaskJob& job) noexcept;

void task_entry(void* data)
{
    run_task(*static_cast<const TaskJob*>(data));
}

[[nodiscard]] JobOptions task_options(const Task& task) noexcept
{
    const TaskPlan plan = plan_task(task);
    return {.priority = plan.priority, .stack = plan.large_stack ? JobStack::large : JobStack::small};
}

void add_under_lock(const Task& task, LockedSum& locked, bool waits) noexcept
{
    const ge::jobs::ScopedLock lock(locked.mutex);
    const u64 before = locked.sum;
    if (waits) {
        u32 values[kJobsUnderLock] = {};
        Counter done;
        for (u32 i = 0; i < kJobsUnderLock; ++i) {
            ge::jobs::run(
                [&task, &values, i] {
                    delay(task.id, 8 + i);
                    values[i] += i + 1;
                },
                &done);
        }
        ge::jobs::wait(done);
        for (u32 i = 0; i < kJobsUnderLock; ++i) {
            if (values[i] != i + 1) {
                report_failure("a job under a lock did not run once", task.id);
            }
        }
    } else {
        delay(task.id, 3);
    }
    locked.sum = before + task.id;
}

// Returns when all of them have ended.
void run_children(const Task& task, const TaskPlan& plan, Shared& shared, Span<TaskJob> jobs) noexcept
{
    const auto count = static_cast<u32>(jobs.size());
    switch (plan.launch) {
    case Launch::decls:
    case Launch::run_and_wait: {
        Scratch<JobDecl> decls;
        for (TaskJob& job : jobs) {
            decls.push_back({.entry = &task_entry, .data = &job, .options = task_options(job.task)});
        }
        if (plan.launch == Launch::run_and_wait) {
            ge::jobs::run_and_wait(decls);
            return;
        }
        Counter done;
        ge::jobs::run(decls, &done);
        delay(task.id, 1);
        ge::jobs::wait(done);
        return;
    }
    case Launch::two_counters: {
        Counter done[2];
        for (u32 i = 0; i < count; ++i) {
            ge::jobs::run([&job = jobs[i]] { run_task(job); }, &done[i % 2], task_options(jobs[i].task));
        }
        delay(task.id, 1);
        ge::jobs::wait(done[0]);
        delay(task.id, 2);
        ge::jobs::wait(done[1]);
        return;
    }
    case Launch::loop:
        ge::jobs::parallel_for(count, 2, [jobs](JobRange range) {
            for (u32 i = range.begin; i < range.end; ++i) {
                run_task(jobs[i]);
            }
        });
        return;
    case Launch::read: {
        u64 value = 0;
        Counter done;
        done.add();
        ReadRequest request{.id = task.id, .out = &value, .counter = &done};
        shared.reader->read(request);
        for (const TaskJob& job : jobs) {
            ge::jobs::run([&job] { run_task(job); }, &done, task_options(job.task));
        }
        ge::jobs::wait(done);
        if (value != read_value(task.id)) {
            report_failure("a job went on before its read had ended", task.id);
        }
        return;
    }
    default: {
        Counter done;
        for (u32 i = 0; i < count; ++i) {
            const TaskJob& job = jobs[i];
            if (i == 0 && plan.launch == Launch::main_thread) {
                ge::jobs::run_on_main(
                    [&job] {
                        check_main_thread(*job.shared, job.task.id);
                        run_task(job);
                        check_main_thread(*job.shared, job.task.id);  // it has most likely waited
                    },
                    &done);
            } else {
                ge::jobs::run([&job] { run_task(job); }, &done, task_options(job.task));
            }
        }
        delay(task.id, 1);
        ge::jobs::wait(done);
        return;
    }
    }
}

// As run_children(), with things on the job's stack and in its context that have to be
// the same when it goes on, on whatever thread that is.
void run_children_with_scopes(const Task& task, const TaskPlan& plan, Shared& shared, Span<TaskJob> jobs) noexcept
{
    const char prefix[] = "stress";
    const ge::MemoryTagScope tag(ge::MemoryTag::strings);
    const ge::LogPrefixScope log(prefix);
    run_children(task, plan, shared, jobs);
    const ge::FiberContext& context = *ge::current_fiber_context();
    if (context.memory_tag != static_cast<ge::MemoryTagId>(ge::MemoryTag::strings) || context.log.prefix != prefix) {
        report_failure("a job lost its memory tag or log prefix in wait()", task.id);
    }
}

void run_task(const TaskJob& job) noexcept
{
    const Task& task = job.task;
    delay(task.id, 0);
    const TaskPlan plan = plan_task(task);
    TaskResult result = own_result(task, plan);
    if (plan.launch == Launch::lock || plan.launch == Launch::lock_across_wait) {
        add_under_lock(task, job.shared->sums[task.id % GE_ARRAY_COUNT(job.shared->sums)],
                       plan.launch == Launch::lock_across_wait);
    }
    if (plan.child_count != 0) {
        // In this job's scratch memory: the children write into it.
        Scratch<TaskResult> results;
        results.resize(plan.child_count);
        Scratch<TaskJob> jobs;
        for (u32 i = 0; i < plan.child_count; ++i) {
            jobs.push_back({.task = plan.children[i], .shared = job.shared, .out = &results[i]});
        }
        // Often freed by another thread than the one that made it.
        ge::Array<u64, ge::HeapAlloc<ge::MemoryTag::containers>> block;
        if (plan.has_heap_block) {
            block.resize(1 + task.id % 100, task.id);
        }
        if (plan.has_scopes) {
            run_children_with_scopes(task, plan, *job.shared, jobs);
        } else {
            run_children(task, plan, *job.shared, jobs);
        }
        for (const u64 value : block) {
            if (value != task.id) {
                report_failure("a job's heap block changed while it waited", task.id);
                break;
            }
        }
        add_children(result, plan, results);
    } else {
        add_children(result, plan, {});
    }
    // Added and not assigned, so that a job that runs twice shows.
    TaskResult& out = *job.out;
    out.hash += result.hash;
    out.locked_sum += result.locked_sum;
    out.sum += result.sum;
    out.jobs += result.jobs;
    out.tasks += result.tasks;
}

void run_chain(const TaskJob* first, Priority priority) noexcept
{
    for (u32 i = 0; i < kTreesPerChain; ++i) {
        Counter done;
        ge::jobs::run([&job = first[i]] { run_task(job); }, &done, {.priority = priority});
        ge::jobs::wait(done);
    }
}

// --- Layers ---------------------------------------------------------------------------------

struct LayerJobs {
    const Layers* layers = nullptr;
    Counter done[kMaxLayers];
    u64 values[kMaxLayers][kMaxWidth] = {};
};

void run_layer_job(LayerJobs& jobs, u32 layer, u32 column) noexcept
{
    const Layers& layers = *jobs.layers;
    const u64 id = hash_combine(layers.id, u64{layer} * kMaxWidth + column);
    delay(id, 0);
    Span<const u64> before;
    if (layer != 0) {
        ge::jobs::wait(jobs.done[layer - 1]);
        before = Span<const u64>(jobs.values[layer - 1], layers.width);
    }
    jobs.values[layer][column] += layer_value(layers, layer, column, before);
    delay(id, 1);
    jobs.done[layer].done();
}

[[nodiscard]] u64 run_layers(const Layers& layers) noexcept
{
    LayerJobs jobs;
    jobs.layers = &layers;
    for (u32 layer = 0; layer < layers.layers; ++layer) {
        jobs.done[layer].add(layers.width);
    }
    // The jobs still use done[] when the last layer is at 0, so this one counts them, too.
    Counter all;
    for (u32 i = 0; i < layers.layers; ++i) {
        const u32 layer = layers.last_first ? layers.layers - 1 - i : i;
        for (u32 column = 0; column < layers.width; ++column) {
            ge::jobs::run([&jobs, layer, column] { run_layer_job(jobs, layer, column); }, &all,
                          {.priority = static_cast<Priority>(column % 3)});
        }
    }
    ge::jobs::wait(all);
    return layers_result(Span<const u64>(jobs.values[layers.layers - 1], layers.width));
}

// --- Reductions -----------------------------------------------------------------------------

struct JobLoop {
    template <class Fn>
    void operator()(u32 count, u32 batch_size, const Fn& fn) const
    {
        ge::jobs::parallel_for(count, batch_size, [&fn](JobRange range) {
            delay(u64{range.begin} << 32 | range.end, 0);
            fn(range);
        });
    }
};

[[nodiscard]] u64 run_reduction(const Reduction& reduction) noexcept
{
    return reduce(reduction, JobLoop{});
}

// --- Frames ---------------------------------------------------------------------------------

struct StageData {
    u64 value = 0;
    u64 frame = 0;              // the last one it ran in, counted from 1
    const u64* mine = nullptr;  // the value again, in that frame's memory
};

struct GraphRun {
    const GraphPlan* plan = nullptr;
    Shared* shared = nullptr;
    u32 variant = 0;
    u64 frame = 0;  // counted from 1; FrameInfo::index goes on from run to run
    std::atomic<u32> started{0};
    u8 order[kMaxGraphStages] = {};
    StageData stages[kMaxGraphStages];
};

void run_stage(GraphRun& run, u32 index) noexcept
{
    const GraphPlan& graph = *run.plan;
    const StagePlan& stage = graph.stages[index];
    const u32 frame = static_cast<u32>(run.frame) - 1;
    const u64 id = hash_combine(graph.id, u64{frame} * kMaxGraphStages + index);
    delay_stage(hash_combine(id, run.variant));
    run.order[run.started.fetch_add(1, std::memory_order_relaxed)] = static_cast<u8>(index);

    StageData& data = run.stages[index];
    if (data.frame != run.frame - 1 || (data.mine != nullptr && *data.mine != data.value)) {
        report_failure("a stage did not run once per frame, or lost its frame memory", id);
    }
    if (stage.on_main) {
        check_main_thread(*run.shared, id);
    }
    u64 after[kMaxAfter] = {};
    for (u32 i = 0; i < stage.after_count; ++i) {
        const StageData& other = run.stages[stage.after[i]];
        if (other.frame != run.frame) {
            report_failure("a stage started before one it comes after had ended", id);
            return;
        }
        after[i] = *other.mine;
    }
    u64 work = 0;
    if (stage.work == StageWork::loop) {
        work = run_reduction(stage_reduction(graph, index, frame));
    } else if (stage.work == StageWork::tree) {
        TaskResult result;
        const TaskJob job{.task = stage_task(graph, index, frame), .shared = run.shared, .out = &result};
        Counter done;
        ge::jobs::run([&job] { run_task(job); }, &done);
        ge::jobs::wait(done);
        work = result.hash;
    }
    data.value = stage_value(graph, index, data.value, Span<const u64>(after, stage.after_count), work);
    auto* const mine = static_cast<u64*>(ge::FrameAlloc{}.allocate(sizeof(u64), alignof(u64)));
    *mine = data.value;
    data.mine = mine;
    data.frame = run.frame;
}

void add_stage(TaskGraph& graph, GraphRun& run, u32 index, StageId (&ids)[kMaxGraphStages])
{
    const StagePlan& stage = run.plan->stages[index];
    const auto fn = [&run, index](FrameInfo) { run_stage(run, index); };
    const ge::jobs::StageOptions options{.on_main = stage.on_main,
                                         .stack = stage.large_stack ? JobStack::large : JobStack::small};
    StageId after[kMaxAfter] = {};
    for (u32 i = 0; i < stage.after_count; ++i) {
        after[i] = ids[stage.after[i]];
    }
    switch (stage.after_count) {
    case 0: ids[index] = graph.add_stage("stress", {}, fn, options); break;
    case 1: ids[index] = graph.add_stage("stress", {after[0]}, fn, options); break;
    case 2: ids[index] = graph.add_stage("stress", {after[0], after[1]}, fn, options); break;
    case 3: ids[index] = graph.add_stage("stress", {after[0], after[1], after[2]}, fn, options); break;
    default: ids[index] = graph.add_stage("stress", {after[0], after[1], after[2], after[3]}, fn, options); break;
    }
}

// variant: other delays, which must not change the result.
[[nodiscard]] u64 run_graph(const GraphPlan& plan, u32 variant, Shared& shared, OrderCount& orders) noexcept
{
    TaskGraph graph;
    GraphRun run;
    run.plan = &plan;
    run.variant = variant;
    run.shared = &shared;
    StageId ids[kMaxGraphStages] = {};
    for (u32 i = 0; i < plan.stage_count; ++i) {
        add_stage(graph, run, i, ids);
    }
    u64 seen[kGraphFrames] = {};
    for (u32 frame = 0; frame < plan.frames; ++frame) {
        run.started.store(0, std::memory_order_relaxed);
        ++run.frame;
        graph.run_frame(ge::advance_frame());
        const u64 order = ge::hash(run.order, plan.stage_count);
        bool is_new = true;
        for (u32 i = 0; i < frame; ++i) {
            is_new = is_new && seen[i] != order;
        }
        seen[frame] = order;
        orders.orders += is_new ? 1 : 0;
    }
    orders.graphs += 1;
    orders.frames += plan.frames;
    u64 values[kMaxGraphStages] = {};
    for (u32 i = 0; i < plan.stage_count; ++i) {
        values[i] = run.stages[i].value;
    }
    return graph_result(Span<const u64>(values, plan.stage_count));
}

// --- One job at a time ------------------------------------------------------------------------

// Everything else here keeps the threads busy, and then it does not show if one of them goes to
// sleep although a job has just come: another one takes it. Here a single job comes from the
// I/O thread, while all threads of the scheduler have nothing to do and are about to sleep.
// If the last one of them misses it, the program hangs.
void run_handoffs(u64 id, ReadThread& reader) noexcept
{
    constexpr u32 kHandoffs = 128;
    for (u32 i = 0; i < kHandoffs; ++i) {
        const u64 read_id = hash_combine(id, i);
        Random random(hash_combine(g_delay_seed, read_id), 5);
        // Threads sleep at once or after 200 us (pick_setup() in main.cpp).
        const u32 about_to_sleep = random.one_in(8) ? 198'000 : 0;
        u64 value = 0;
        Counter done;
        done.add();
        ReadRequest request{
            .id = read_id, .out = &value, .counter = &done, .wait_ns = about_to_sleep + 1 + random.below(4000)};
        reader.read(request);
        if (i % 2 == 0) {
            // The main thread runs no jobs, so if there is one worker, only that one can.
            while (done.value() != 0) {
                ge::os::this_thread::yield();
            }
        } else {
            ge::jobs::wait(done);
        }
        if (value != read_value(read_id)) {
            report_failure("the main thread went on before its read had ended", read_id);
        }
    }
}

std::atomic<u32> g_failures{0};

}  // namespace

// --------------------------------------------------------------------------------------------

void report_failure(const char* what, u64 id) noexcept
{
    if (g_failures.fetch_add(1, std::memory_order_relaxed) < 20) {
        std::printf("FAILED: %s (id 0x%016llx)\n", what, static_cast<unsigned long long>(id));
        std::fflush(stdout);
    }
}

u32 failure_count() noexcept
{
    return g_failures.load(std::memory_order_relaxed);
}

void set_delays(bool enabled, u64 seed) noexcept
{
    g_delays = enabled;
    g_delay_seed = seed;
}

// --- The I/O thread ---------------------------------------------------------------------------

u64 read_value(u64 id) noexcept
{
    return hash_combine(id, 0x7EAD);
}

bool ReadThread::start() noexcept
{
    return m_thread
        .create(
            {.entry = [](void* self) { static_cast<ReadThread*>(self)->run(); }, .user_data = this, .name = "reads"})
        .has_value();
}

void ReadThread::stop() noexcept
{
    {
        const ge::os::ScopedLock lock(m_mutex);
        m_stopping = true;
    }
    m_changed.notify_one();
    m_thread.join();
}

void ReadThread::read(ReadRequest& request) noexcept
{
    {
        const ge::os::ScopedLock lock(m_mutex);
        request.next = m_first;
        m_first = &request;
    }
    m_changed.notify_one();
}

void ReadThread::run() noexcept
{
    for (;;) {
        ReadRequest* request = nullptr;
        {
            const ge::os::ScopedLock lock(m_mutex);
            while (m_first == nullptr && !m_stopping) {
                m_changed.wait(m_mutex);
            }
            request = m_first;
            m_first = nullptr;
        }
        if (request == nullptr) {
            return;
        }
        while (request != nullptr) {
            // All of it before done(): the request is gone then.
            ReadRequest* const next = request->next;
            const u64 id = request->id;
            u64* const out = request->out;
            Counter& counter = *request->counter;
            const bool alone = request->wait_ns != 0;  // run_handoffs()
            if (alone) {
                spin_for(request->wait_ns);
            } else {
                delay(id, 4);
            }
            if (alone || id % 4 == 0) {
                // The callback leaves the rest to a job, and here even waits for one.
                Counter unpacked;
                ge::jobs::run([out, id] { *out += read_value(id); }, id % 8 == 0 ? &unpacked : &counter);
                ge::jobs::wait(unpacked);
            } else {
                *out += read_value(id);
            }
            Counter::done_callback(&counter);
            request = next;
        }
    }
}

// --- A round ----------------------------------------------------------------------------------

void run_round(const Round& round, ReadThread& reader, RoundResult& result, OrderCount& orders) noexcept
{
    Shared shared;
    shared.reader = &reader;
    shared.main_thread = ge::os::this_thread::id();
    TaskJob trees[kTrees];
    for (u32 i = 0; i < kTrees; ++i) {
        trees[i] = {.task = round.trees[i], .shared = &shared, .out = &result.trees[i]};
    }
    Counter background;
    Counter all;
    for (u32 chain = 0; chain < kChains; ++chain) {
        const bool in_background = chain == kBackgroundChain;
        const Priority priority = in_background ? Priority::low : Priority::normal;
        ge::jobs::run([first = &trees[usize{chain} * kTreesPerChain], priority] { run_chain(first, priority); },
                      in_background ? &background : &all, {.priority = priority});
    }
    for (u32 i = 0; i < kLayerGroups; ++i) {
        ge::jobs::run([&layers = round.layers[i], &out = result.layers[i]] { out += run_layers(layers); }, &all);
    }
    for (u32 i = 1; i < kReductions; ++i) {
        ge::jobs::run(
            [&reduction = round.reductions[i], &out = result.reductions[i]] { out += run_reduction(reduction); }, &all,
            {.priority = Priority::high});
    }
    result.reductions[0] = run_reduction(round.reductions[0]);
    for (u32 i = 0; i < kGraphRuns; ++i) {
        result.graphs[i] = run_graph(round.graph, i, shared, orders);
    }
    ge::jobs::wait(all);
    ge::jobs::wait(background);
    run_handoffs(round.trees[0].id, reader);

    u64 locked_sum = 0;
    for (const LockedSum& locked : shared.sums) {
        locked_sum += locked.sum;
    }
    u64 expected = 0;
    for (const TaskResult& tree : result.trees) {
        expected += tree.locked_sum;
    }
    // Trees of stages add to these sums, too.
    for (u32 frame = 0; frame < round.graph.frames; ++frame) {
        for (u32 i = 0; i < round.graph.stage_count; ++i) {
            if (round.graph.stages[i].work == StageWork::tree) {
                expected += kGraphRuns * expected_task(stage_task(round.graph, i, frame)).locked_sum;
            }
        }
    }
    if (locked_sum != expected) {
        report_failure("two jobs were under the same lock at once", round.trees[0].id);
    }
}

}  // namespace stress
