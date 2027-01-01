#pragma once

// What the job stress test computes (F7.3, G6), without the job system: every number here
// follows from a seed. StressJobs.cpp computes the same with jobs, in any order and on any
// thread, and has to come to the same results as expected_*() here, which are plain loops
// and recursion.
//
// The rules of D26 hold: partial results are combined in the order of their index, random
// streams belong to an index and never to a thread, and floating point is only what every CPU
// and compiler rounds alike (+ and *). The sums depend on their order on purpose, and on
// the floating-point mode that os::initialize() sets: with denormals they come out different.

#include "ge/base/Array.h"
#include "ge/base/Hash.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Span.h"
#include "ge/base/Types.h"
#include "ge/jobs/Jobs.h"

namespace stress {

using ge::f32;
using ge::u32;
using ge::u64;
using ge::u8;
using ge::usize;

// PCG32 as D26 wants it: one stream per index, whose start depends on the index, too. Until
// base has ge::Random (F4.5).
class Random {
public:
    Random(u64 seed, u64 index) noexcept : m_state(ge::hash_combine(seed, index)), m_increment((index << 1) | 1) {}

    [[nodiscard]] u32 next() noexcept
    {
        const u64 old = m_state;
        m_state = old * 6364136223846793005ULL + m_increment;
        const u32 mixed = static_cast<u32>(((old >> 18) ^ old) >> 27);
        const u32 turn = static_cast<u32>(old >> 59);
        return (mixed >> turn) | (mixed << ((32 - turn) & 31));
    }
    // 0 to limit - 1.
    [[nodiscard]] u32 below(u32 limit) noexcept { return static_cast<u32>((u64{next()} * limit) >> 32); }
    [[nodiscard]] bool one_in(u32 count) noexcept { return below(count) == 0; }
    // [0, 1).
    [[nodiscard]] f32 next_float() noexcept { return static_cast<f32>(next() >> 8) * 0x1p-24F; }

private:
    u64 m_state;
    u64 m_increment;
};

// --- Trees ----------------------------------------------------------------------------------

// How a task has its children run.
enum class Launch : u8 {
    lambdas,           // run() for each
    decls,             // one run() for all
    run_and_wait,      // run_and_wait()
    two_counters,      // half of them on a counter each
    loop,              // batches of a parallel_for(), so no jobs of their own
    lock,              // adds to a sum under a jobs::Mutex first
    lock_across_wait,  // the same, and waits for jobs with the lock held
    read,              // also waits for an I/O thread
    main_thread,       // the first child is a main-thread job
};

// A task and everything below it: size tasks in all.
struct Task {
    u64 id = 0;
    u32 size = 0;
};

inline constexpr u32 kMaxChildren = 8;
inline constexpr u32 kJobsUnderLock = 4;  // those of Launch::lock_across_wait

struct TaskPlan {
    Task children[kMaxChildren];
    u32 child_count = 0;
    Launch launch = Launch::lambdas;
    // Of this task itself, when it runs as a job.
    ge::jobs::Priority priority = ge::jobs::Priority::normal;
    bool large_stack = false;
    // What it keeps across its wait.
    bool has_heap_block = false;
    bool has_scopes = false;
    u32 work = 0;
};

struct TaskResult {
    u64 hash = 0;
    u64 locked_sum = 0;  // of the ids of all tasks that add to a sum under a lock
    f32 sum = 0.0F;
    u32 jobs = 0;   // how many jobs it took, without this one
    u32 waits = 0;  // how many of its tasks wait for others
    u32 tasks = 0;  // 0: has not run
};

[[nodiscard]] TaskPlan plan_task(const Task& task) noexcept;
// The task's own part, before its children.
[[nodiscard]] TaskResult own_result(const Task& task, const TaskPlan& plan) noexcept;
void add_children(TaskResult& result, const TaskPlan& plan, ge::Span<const TaskResult> children) noexcept;
[[nodiscard]] TaskResult expected_task(const Task& task) noexcept;

// --- Layers ---------------------------------------------------------------------------------

// layers * width jobs. Each waits until the whole layer before its own has ended, and reads
// three values of it. So width jobs wait for the same counter.
struct Layers {
    u64 id = 0;
    u32 layers = 0;
    u32 width = 0;
    bool last_first = false;  // queue the last layer first, so that nearly all jobs wait
};

inline constexpr u32 kMaxLayers = 12;
inline constexpr u32 kMaxWidth = 16;

// before: the layer before, empty for the first one.
[[nodiscard]] u64 layer_value(const Layers& layers, u32 layer, u32 column, ge::Span<const u64> before) noexcept;
[[nodiscard]] u64 layers_result(ge::Span<const u64> last_layer) noexcept;
[[nodiscard]] u64 expected_layers(const Layers& layers) noexcept;

// --- Reductions -----------------------------------------------------------------------------

// The sum of count numbers of very different size, in batches.
struct Reduction {
    u64 id = 0;
    u32 count = 0;
    u32 batch_size = 1;
    bool nested = false;  // some batches have a loop of their own
};

struct Partial {
    u64 hash = 0;
    f32 sum = 0.0F;
    u32 runs = 0;  // how often the batch has run
};

[[nodiscard]] Partial reduce_items(const Reduction& reduction, ge::jobs::JobRange range) noexcept;
[[nodiscard]] u64 combine_partials(ge::Span<const Partial> partials) noexcept;

// loop: called like jobs::parallel_for(count, batch_size, fn).
template <class Loop>
[[nodiscard]] u64 reduce(const Reduction& reduction, const Loop& loop) noexcept
{
    ge::Array<Partial, ge::HeapAlloc<ge::MemoryTag::containers>> partials;
    partials.resize(ge::jobs::batch_count(reduction.count, reduction.batch_size));
    loop(reduction.count, reduction.batch_size, [&](ge::jobs::JobRange range) {
        Partial partial = reduce_items(reduction, range);
        if (reduction.nested && range.batch % 8 == 0) {
            const Reduction inner{.id = ge::hash_combine(reduction.id, range.batch), .count = 64, .batch_size = 16};
            partial.hash = ge::hash_combine(partial.hash, reduce(inner, loop));
        }
        Partial& out = partials[range.batch];
        out.hash += partial.hash;
        out.sum += partial.sum;
        out.runs += 1;
    });
    return combine_partials(partials);
}

[[nodiscard]] u64 expected_reduction(const Reduction& reduction) noexcept;

// --- Frames ---------------------------------------------------------------------------------

inline constexpr u32 kMaxGraphStages = 24;
inline constexpr u32 kMaxAfter = 4;
inline constexpr u32 kStageTreeSize = 32;

enum class StageWork : u8 { none, loop, tree };

struct StagePlan {
    u32 after[kMaxAfter] = {};
    u32 after_count = 0;
    bool on_main = false;
    bool large_stack = false;
    StageWork work = StageWork::none;
};

// A frame's stages, and how many frames to run.
struct GraphPlan {
    u64 id = 0;
    u32 stage_count = 0;
    u32 frames = 0;
    StagePlan stages[kMaxGraphStages];
};

[[nodiscard]] GraphPlan plan_graph(u64 id, u32 frames) noexcept;
// What a stage has jobs compute in one frame.
[[nodiscard]] Reduction stage_reduction(const GraphPlan& graph, u32 stage, u32 frame) noexcept;
[[nodiscard]] Task stage_task(const GraphPlan& graph, u32 stage, u32 frame) noexcept;
// own: this stage's value of the frame before. work: of the reduction or the task, or 0.
[[nodiscard]] u64 stage_value(const GraphPlan& graph, u32 stage, u64 own, ge::Span<const u64> after, u64 work) noexcept;
[[nodiscard]] u64 graph_result(ge::Span<const u64> values) noexcept;
[[nodiscard]] u64 expected_graph(const GraphPlan& graph) noexcept;

// --- A round: all of the above at the same time ----------------------------------------------

// Each chain runs its trees one after the other, the chains run at the same time.
inline constexpr u32 kChains = 5;
inline constexpr u32 kTreesPerChain = 4;
inline constexpr u32 kTrees = kChains * kTreesPerChain;
inline constexpr u32 kBackgroundChain = kChains - 1;  // low priority, beside the frames
inline constexpr u32 kTreeSize = 1024;
inline constexpr u32 kLayerGroups = 2;
inline constexpr u32 kReductions = 4;  // the first one on the main thread
inline constexpr u32 kGraphFrames = 4;
inline constexpr u32 kGraphRuns = 3;  // of the same graph, each with other delays

struct Round {
    Task trees[kTrees];
    Layers layers[kLayerGroups];
    Reduction reductions[kReductions];
    GraphPlan graph;
};

struct RoundResult {
    TaskResult trees[kTrees];
    u64 layers[kLayerGroups] = {};
    u64 reductions[kReductions] = {};
    u64 graphs[kGraphRuns] = {};  // all the same
};

[[nodiscard]] Round plan_round(u64 seed, u32 round) noexcept;
[[nodiscard]] RoundResult expected_round(const Round& round) noexcept;
[[nodiscard]] u64 round_checksum(const RoundResult& result) noexcept;
// How many jobs could wait at the same time if everything went as badly as it can. Jobs of
// different priorities come close: a job waits long for a child of low priority, while
// others start.
[[nodiscard]] u32 most_waiting_jobs(const Round& round, const RoundResult& result) noexcept;
// Without those of stages and loops, which queue as many as there are threads.
[[nodiscard]] u64 round_jobs(const Round& round, const RoundResult& result) noexcept;

}  // namespace stress
