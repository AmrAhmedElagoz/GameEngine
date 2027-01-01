#pragma once

// The frame task graph (F6.11): the stages of a frame and their order.
//
// The API is reviewed: jobs/KT.md has the questions and answers. The example, a small game
// loop: tests/build/api_draft/task_graph_example.cpp. It is compiled in every build, but not
// linked until os has its frame pacer (F5.9).
//
// Stages are declared once, at startup, and run every frame, each as one job. A stage
// starts when all stages it comes after have ended. Those without an order between them run
// at the same time.
//
//   ge::jobs::TaskGraph graph;
//   const auto input = graph.add_stage("input", {}, [&game](ge::jobs::FrameInfo) { read_input(game); },
//                                      {.on_main = true});
//   const auto update = graph.add_stage("update", {input}, [&game](ge::jobs::FrameInfo) { update(game); });
//   graph.add_stage("render prep", {update}, [&game](ge::jobs::FrameInfo frame) { extract(game, frame.slot); });
//
//   while (!game.quit) {
//       graph.run_frame(ge::advance_frame());  // returns when every stage has ended
//   }
//
// It orders a few large steps, not every job: inside a stage, use parallel_for(), run() and
// wait(), which it may do like any job. A stage that only ever follows one other, and
// leaves nothing to run beside it, is better a function call in that one.
//
// Not the render graph of the renderer, which orders GPU passes and their memory.
//
// Rules
//   - The graph knows the order, not the data. Two stages without an order between them
//     must not write what the other reads or writes, and the order in which they run differs
//     from frame to frame, so no result may depend on it (D26). A lock does not help: two
//     stages that add to one float under a lock have no data race, TSan reports nothing, and
//     the sum still depends on which came first.
//   - FrameInfo::index counts frames since the program started, and how many simulation steps
//     a frame has depends on the clock. Code that must give the same result everywhere (D26)
//     counts its own steps, and never seeds or hashes with the index.
//   - A stage never runs twice at the same time, so data that only it uses needs no lock.
//   - Phase 2 starts a frame's game stages while the render stages of the frame before still
//     run. For that to need no change in the stages: use FrameInfo::index, never
//     ge::current_frame(), and keep one copy per FrameInfo::slot of what rendering reads.
//   - Nothing here allocates, and no stage needs a fiber to wait for others: the last one
//     that it comes after queues it.

#include <atomic>
#include <initializer_list>
#include <type_traits>

#include "ge/base/Compiler.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Types.h"
#include "ge/jobs/Jobs.h"
#include "ge/jobs/api.h"

namespace ge::jobs {

// The most stages one graph may have. One more is a fatal error.
inline constexpr u32 kMaxStages = 64;

// A stage of the graph whose add_stage() returned it.
enum class StageId : u8 {};

// Which frame a stage runs for.
struct FrameInfo {
    u64 index = 0;  // what run_frame() was given
    u32 slot = 0;   // index % kFramesInFlight: for data with a copy per frame in flight
};

struct StageOptions {
    // On the main thread, for SDL and windows. It runs on the thread's own stack and not on
    // a fiber's 64 KiB, because an OS message can run code of input methods and overlays.
    //
    // These stages run one after the other, in the order of their add_stage() calls, each as
    // soon as the stages it comes after have ended. In between, the main thread runs
    // other jobs, so one in the middle of a frame can start late by as long as such a job
    // takes. Best is to have them first in the frame.
    //
    // In all else they are like jobs: they may wait, they start with no memory tag and no log
    // prefix, and their scratch memory is free when they end.
    bool on_main = false;

    // As in JobOptions; no effect with on_main. The priority is always Priority::high.
    JobStack stack = JobStack::small;
};

class TaskGraph : NonMovable {
public:
    // Needs no job system yet, and may outlive it.
    constexpr TaskGraph() noexcept = default;
    // Asserts that no frame is running.
    GE_JOBS_API ~TaskGraph();

    // Adds a stage that starts when all those in after have ended; {} for the frame's
    // beginning. A stage can only come after stages that were added before it, so there are no
    // cycles, and nothing to check or build later. Name all of the direct ones; what comes
    // before them is implied. One that is named twice counts once.
    //
    // fn takes a FrameInfo. It is copied into the graph, so the rules for a job's lambda hold:
    // at most kInlineCaptureBytes, trivially copyable, and what it refers to must outlive the
    // graph's last frame. name is for the profiler and for messages: a string literal.
    //
    // On one thread, before the first run_frame() (asserted). For a different set of stages,
    // make another graph.
    template <class Fn>
        requires std::is_invocable_v<const Fn&, FrameInfo>
    StageId add_stage(const char* name, std::initializer_list<StageId> after, const Fn& fn,
                      const StageOptions& options = {}) noexcept;

    // Runs every stage once and returns when all have ended. On the main thread, outside any
    // job, between initialize() and shutdown().
    //
    // It calls run_main_jobs(), so the frame loop need not. But first come the main-thread
    // stages that can start at once, such as input: a queued job delays neither them nor what
    // comes after them, and runs while the workers are already busy with the frame.
    //
    // Pass ge::advance_frame() (ge/base/Allocator.h). In all stages, the frame memory of this
    // frame and of the one before is valid. A second graph in the same loop gets the same
    // index, not a second advance_frame(), which would free that memory too early. Each
    // graph's index is above 0 and goes up with every frame (asserted).
    //
    // Not from inside a stage, for the same reason.
    GE_JOBS_API void run_frame(u64 index) noexcept;

private:
    using StageInvoke = void (*)(const void* capture, FrameInfo frame);

    // A stage that ends subtracts 1 from pending of each stage in next, and queues those that
    // reach 0. Aligned because several workers write pending at the same time.
    struct alignas(GE_FALSE_SHARING_SIZE) Stage {
        alignas(16) unsigned char capture[kInlineCaptureBytes] = {};
        StageInvoke invoke = nullptr;
        TaskGraph* graph = nullptr;
        const char* name = nullptr;
        u64 next = 0;                 // the stages that come after this one
        std::atomic<u32> pending{0};  // stages it still waits for, this frame
        u32 after_count = 0;
        JobStack stack = JobStack::small;
    };
    static_assert(sizeof(Stage) == GE_FALSE_SHARING_SIZE);

    GE_JOBS_API StageId add(const char* name, std::initializer_list<StageId> after, StageInvoke invoke,
                            const detail::InlineCapture& capture, const StageOptions& options) noexcept;

    template <class Fn>
    static void invoke_stage(const void* capture, FrameInfo frame)
    {
        (*static_cast<const Fn*>(capture))(frame);
    }

    static void run_stage_job(void* data);
    void queue_stage(Stage& stage) noexcept;
    void end_stage(const Stage& stage, bool looks_next) noexcept;
    void run_main_stage(const Stage& stage) noexcept;

    Stage m_stages[kMaxStages];
    Counter m_running;      // the stages of this frame that are jobs
    Counter m_main_ready;   // what the main thread waits for before its next stage
    u64 m_main_stages = 0;  // a bit per stage
    u64 m_first_jobs = 0;   // the jobs that come after no other stage
    FrameInfo m_frame;      // index 0: no frame yet
    u32 m_count = 0;
    bool m_in_frame = false;
};

template <class Fn>
    requires std::is_invocable_v<const Fn&, FrameInfo>
StageId TaskGraph::add_stage(const char* name, std::initializer_list<StageId> after, const Fn& fn,
                             const StageOptions& options) noexcept
{
    detail::check_inline_capture<Fn>();
    return add(name, after, &TaskGraph::invoke_stage<Fn>, detail::InlineCapture(fn), options);
}

}  // namespace ge::jobs
