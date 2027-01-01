#include "Workload.h"

#include "ge/base/Utility.h"

namespace stress {

using ge::hash_combine;
using ge::Span;
using ge::jobs::JobRange;
using ge::jobs::Priority;

namespace {

[[nodiscard]] u64 add_to_hash(u64 hash, f32 value) noexcept
{
    return hash_combine(hash, ge::bit_cast<u32>(value));
}

[[nodiscard]] Launch pick_launch(Random& random) noexcept
{
    const u32 roll = random.below(256);
    if (roll < 90) {
        return Launch::lambdas;
    }
    if (roll < 150) {
        return Launch::decls;
    }
    if (roll < 180) {
        return Launch::run_and_wait;
    }
    if (roll < 210) {
        return Launch::two_counters;
    }
    if (roll < 226) {
        return Launch::loop;
    }
    if (roll < 238) {
        return Launch::lock;
    }
    if (roll < 246) {
        return Launch::lock_across_wait;
    }
    return roll < 253 ? Launch::read : Launch::main_thread;
}

[[nodiscard]] Priority pick_priority(Random& random) noexcept
{
    const u32 roll = random.below(4);
    if (roll == 0) {
        return Priority::high;
    }
    return roll == 1 ? Priority::low : Priority::normal;
}

// Runs the batches one after the other.
struct PlainLoop {
    template <class Fn>
    void operator()(u32 count, u32 batch_size, const Fn& fn) const
    {
        for (u32 batch = 0; batch < ge::jobs::batch_count(count, batch_size); ++batch) {
            const u32 begin = batch * batch_size;
            fn(JobRange{.begin = begin, .end = ge::min(begin + batch_size, count), .batch = batch});
        }
    }
};

}  // namespace

// --- Trees ----------------------------------------------------------------------------------

TaskPlan plan_task(const Task& task) noexcept
{
    Random random(task.id, 1);
    TaskPlan plan;
    plan.priority = pick_priority(random);
    plan.large_stack = random.one_in(64);
    plan.work = random.below(16);
    u32 left = task.size - 1;
    if (left == 0) {
        return plan;
    }
    plan.launch = pick_launch(random);
    plan.has_heap_block = random.one_in(16);
    plan.has_scopes = random.one_in(16);
    plan.child_count = ge::min(1 + random.below(kMaxChildren), left);
    for (u32 i = 0; i < plan.child_count; ++i) {
        const u32 after = plan.child_count - 1 - i;  // at least one task for each of these
        u32 size = left - after;
        if (after != 0) {
            size = 1 + random.below(ge::min(size, 2 * left / (after + 1)));
        }
        plan.children[i] = {.id = hash_combine(task.id, i), .size = size};
        left -= size;
    }
    return plan;
}

TaskResult own_result(const Task& task, const TaskPlan& plan) noexcept
{
    Random random(task.id, 2);
    TaskResult result{
        .hash = task.id, .sum = random.next_float(), .waits = plan.child_count != 0 ? 1U : 0U, .tasks = 1};
    for (u32 i = 0; i < plan.work; ++i) {
        const f32 factor = random.next_float();
        result.sum = result.sum * factor + 1.0F;
        // A denormal, which the engine's floating-point mode makes 0 (D10). On a thread or a
        // fiber with another mode it is not, and the sum is off.
        const f32 smallest_normal = result.sum * 0x1p-126F;
        const f32 tiny = smallest_normal * 0x1p-8F;
        result.sum += tiny * 0x1p+120F;
    }
    if (plan.launch == Launch::lock || plan.launch == Launch::lock_across_wait) {
        result.locked_sum = task.id;
    }
    return result;
}

void add_children(TaskResult& result, const TaskPlan& plan, Span<const TaskResult> children) noexcept
{
    for (const TaskResult& child : children) {
        result.hash = hash_combine(result.hash, child.hash);
        result.sum = result.sum * 0.5F + child.sum;
        result.locked_sum += child.locked_sum;
        result.jobs += child.jobs + (plan.launch == Launch::loop ? 0 : 1);
        result.waits += child.waits;
        result.tasks += child.tasks;
    }
    if (plan.launch == Launch::lock_across_wait) {
        result.jobs += kJobsUnderLock;
    }
    result.hash = add_to_hash(result.hash, result.sum);
}

TaskResult expected_task(const Task& task) noexcept
{
    const TaskPlan plan = plan_task(task);
    TaskResult result = own_result(task, plan);
    TaskResult children[kMaxChildren];
    for (u32 i = 0; i < plan.child_count; ++i) {
        children[i] = expected_task(plan.children[i]);
    }
    add_children(result, plan, Span<const TaskResult>(children, plan.child_count));
    return result;
}

// --- Layers ---------------------------------------------------------------------------------

u64 layer_value(const Layers& layers, u32 layer, u32 column, Span<const u64> before) noexcept
{
    Random random(layers.id, u64{layer} * kMaxWidth + column);
    u64 value = random.next();
    if (!before.empty()) {
        for (u32 i = 0; i < 3; ++i) {
            value = hash_combine(value, before[random.below(layers.width)]);
        }
    }
    return value;
}

u64 layers_result(Span<const u64> last_layer) noexcept
{
    u64 hash = 0;
    for (const u64 value : last_layer) {
        hash = hash_combine(hash, value);
    }
    return hash;
}

u64 expected_layers(const Layers& layers) noexcept
{
    u64 values[2][kMaxWidth] = {};
    for (u32 layer = 0; layer < layers.layers; ++layer) {
        const Span<const u64> before(values[(layer + 1) % 2], layer == 0 ? 0 : layers.width);
        for (u32 column = 0; column < layers.width; ++column) {
            values[layer % 2][column] = layer_value(layers, layer, column, before);
        }
    }
    return layers_result(Span<const u64>(values[(layers.layers + 1) % 2], layers.width));
}

// --- Reductions -----------------------------------------------------------------------------

Partial reduce_items(const Reduction& reduction, JobRange range) noexcept
{
    Partial partial;
    for (u32 i = range.begin; i < range.end; ++i) {
        Random random(reduction.id, i);
        const f32 scale = static_cast<f32>(1U << random.below(24));
        const f32 value = random.next_float();
        partial.sum += value * scale;
        partial.hash += ge::hash(ge::bit_cast<u32>(partial.sum));
    }
    return partial;
}

u64 combine_partials(Span<const Partial> partials) noexcept
{
    u64 hash = 0;
    f32 sum = 0.0F;
    for (const Partial& partial : partials) {
        sum += partial.sum;
        hash = add_to_hash(hash_combine(hash_combine(hash, partial.hash), partial.runs), sum);
    }
    return hash;
}

u64 expected_reduction(const Reduction& reduction) noexcept
{
    return reduce(reduction, PlainLoop{});
}

// --- Frames ---------------------------------------------------------------------------------

GraphPlan plan_graph(u64 id, u32 frames) noexcept
{
    Random random(id, 0);
    GraphPlan graph;
    graph.id = id;
    graph.stage_count = 4 + random.below(kMaxGraphStages - 3);
    graph.frames = frames;
    for (u32 i = 0; i < graph.stage_count; ++i) {
        StagePlan& stage = graph.stages[i];
        stage.after_count = i == 0 ? 0 : random.below(kMaxAfter + 1);
        for (u32 j = 0; j < stage.after_count; ++j) {
            stage.after[j] = random.below(i);  // may name one twice
        }
        stage.on_main = random.one_in(4);
        stage.large_stack = random.one_in(8);
        const u32 work = random.below(8);
        stage.work = work == 0 ? StageWork::tree : (work < 3 ? StageWork::loop : StageWork::none);
    }
    return graph;
}

Reduction stage_reduction(const GraphPlan& graph, u32 stage, u32 frame) noexcept
{
    return {.id = hash_combine(graph.id, u64{frame} * kMaxGraphStages + stage), .count = 300, .batch_size = 32};
}

Task stage_task(const GraphPlan& graph, u32 stage, u32 frame) noexcept
{
    return {.id = hash_combine(graph.id, u64{frame} * kMaxGraphStages + stage), .size = kStageTreeSize};
}

u64 stage_value(const GraphPlan& graph, u32 stage, u64 own, Span<const u64> after, u64 work) noexcept
{
    u64 value = hash_combine(hash_combine(graph.id, stage), own);
    for (const u64 other : after) {
        value = hash_combine(value, other);
    }
    return hash_combine(value, work);
}

u64 graph_result(Span<const u64> values) noexcept
{
    u64 hash = 0;
    for (const u64 value : values) {
        hash = hash_combine(hash, value);
    }
    return hash;
}

u64 expected_graph(const GraphPlan& graph) noexcept
{
    u64 values[kMaxGraphStages] = {};
    for (u32 frame = 0; frame < graph.frames; ++frame) {
        for (u32 i = 0; i < graph.stage_count; ++i) {
            const StagePlan& stage = graph.stages[i];
            u64 after[kMaxAfter] = {};
            for (u32 j = 0; j < stage.after_count; ++j) {
                after[j] = values[stage.after[j]];
            }
            u64 work = 0;
            if (stage.work == StageWork::loop) {
                work = expected_reduction(stage_reduction(graph, i, frame));
            } else if (stage.work == StageWork::tree) {
                work = expected_task(stage_task(graph, i, frame)).hash;
            }
            values[i] = stage_value(graph, i, values[i], Span<const u64>(after, stage.after_count), work);
        }
    }
    return graph_result(Span<const u64>(values, graph.stage_count));
}

// --- A round --------------------------------------------------------------------------------

Round plan_round(u64 seed, u32 round) noexcept
{
    Random random(seed, round);
    const u64 id = hash_combine(seed, round);
    u32 next_id = 0;
    Round plan;
    for (Task& tree : plan.trees) {
        tree = {.id = hash_combine(id, next_id++), .size = kTreeSize};
    }
    for (Layers& layers : plan.layers) {
        layers.id = hash_combine(id, next_id++);
        layers.layers = 3 + random.below(kMaxLayers - 2);
        layers.width = 4 + random.below(kMaxWidth - 3);
        layers.last_first = random.one_in(2);
    }
    for (Reduction& reduction : plan.reductions) {
        reduction.id = hash_combine(id, next_id++);
        reduction.count = 1000 + random.below(4000);
        reduction.batch_size = 1 + random.below(random.one_in(2) ? 16 : 512);
        reduction.nested = random.one_in(2);
    }
    plan.graph = plan_graph(hash_combine(id, next_id), kGraphFrames);
    return plan;
}

RoundResult expected_round(const Round& round) noexcept
{
    RoundResult result;
    for (u32 i = 0; i < kTrees; ++i) {
        result.trees[i] = expected_task(round.trees[i]);
    }
    for (u32 i = 0; i < kLayerGroups; ++i) {
        result.layers[i] = expected_layers(round.layers[i]);
    }
    for (u32 i = 0; i < kReductions; ++i) {
        result.reductions[i] = expected_reduction(round.reductions[i]);
    }
    const u64 graph = expected_graph(round.graph);
    for (u64& run : result.graphs) {
        run = graph;
    }
    return result;
}

u64 round_checksum(const RoundResult& result) noexcept
{
    u64 hash = 0;
    for (const TaskResult& tree : result.trees) {
        hash = hash_combine(hash, tree.hash);
    }
    for (const u64 layers : result.layers) {
        hash = hash_combine(hash, layers);
    }
    for (const u64 reduction : result.reductions) {
        hash = hash_combine(hash, reduction);
    }
    for (const u64 graph : result.graphs) {
        hash = hash_combine(hash, graph);
    }
    return hash;
}

u32 most_waiting_jobs(const Round& round, const RoundResult& result) noexcept
{
    // The chains themselves, the other jobs of run_round(), and the loops in them.
    u32 waiting = kChains + kLayerGroups + 2 * kReductions;
    for (u32 chain = 0; chain < kChains; ++chain) {
        u32 most = 0;
        for (u32 i = 0; i < kTreesPerChain; ++i) {
            most = ge::max(most, result.trees[chain * kTreesPerChain + i].waits);
        }
        waiting += most;
    }
    for (const Layers& layers : round.layers) {
        waiting += (layers.layers - 1) * layers.width;
    }
    for (u32 i = 0; i < round.graph.stage_count; ++i) {
        waiting += round.graph.stages[i].work == StageWork::tree ? kStageTreeSize : 1;
    }
    return waiting;
}

u64 round_jobs(const Round& round, const RoundResult& result) noexcept
{
    u64 jobs = kChains + kTrees;
    for (const TaskResult& tree : result.trees) {
        jobs += tree.jobs;
    }
    for (const Layers& layers : round.layers) {
        jobs += 1 + u64{layers.layers} * layers.width;
    }
    return jobs + kReductions - 1;
}

}  // namespace stress
