// The frame task graph (F6.11). See ge/jobs/TaskGraph.h.
//
// A frame, step by step:
//   1. run_frame() sets pending of every stage to the number of stages it comes after, and
//      queues the jobs that come after none.
//   2. Whoever ends a stage subtracts 1 from pending of each stage in next. At 0, a job goes
//      into this thread's queue; for a main-thread stage, m_main_ready goes to 0.
//   3. The main thread goes through its own stages in the order in which they were added.
//      Each can only come after earlier ones, so this never waits for a stage that waits for
//      a later one of the main thread.
//   4. The frame has ended when m_running is at 0. A stage queues those after it before it
//      counts as done itself, so the count cannot reach 0 earlier; and the main thread, which
//      queues some, too, only waits for it after its own last stage.

#include "ge/jobs/TaskGraph.h"

#include <cstring>
#include <fmt/base.h>

#include "Scheduler.h"
#include "ge/base/Allocator.h"
#include "ge/base/Assert.h"
#include "ge/base/Bits.h"
#include "ge/base/FiberContext.h"
#include "ge/base/Profile.h"
#include "ge/base/StackAlloc.h"
#include "ge/jobs/Jobs.h"

namespace ge::jobs {
namespace {

using detail::current_worker;
using detail::g_scheduler;
using detail::JobSlot;
using detail::Worker;

[[noreturn]] GE_COLD GE_NOINLINE void too_many_stages(const char* name) noexcept
{
    char text[256];
    const auto written = fmt::format_to_n(
        text, sizeof(text) - 1,
        "Fatal: a TaskGraph holds {} stages, and \"{}\" is one more. Join stages that "
        "only ever follow each other, or use jobs inside a stage.",
        kMaxStages, name);
    *written.out = '\0';
    ge::detail::fatal_error(text);
}

}  // namespace

TaskGraph::~TaskGraph()
{
    GE_ASSERT(!m_in_frame, "a TaskGraph was destroyed while a frame was running");
}

StageId TaskGraph::add(const char* name, std::initializer_list<StageId> after, StageInvoke invoke,
                       const detail::InlineCapture& capture, const StageOptions& options) noexcept
{
    GE_ASSERT(!m_in_frame && m_frame.index == 0, "TaskGraph::add_stage(\"{}\") after the first run_frame()", name);
    if (m_count == kMaxStages) [[unlikely]] {
        too_many_stages(name);
    }
    const u32 index = m_count++;
    const u64 self = u64{1} << index;
    Stage& stage = m_stages[index];
    std::memcpy(stage.capture, capture.bytes, sizeof(stage.capture));
    stage.graph = this;
    stage.invoke = invoke;
    stage.name = name;
    stage.stack = options.stack;
    for (const StageId id : after) {
        const auto before = static_cast<u32>(id);
        GE_ASSERT(before < index, "the stage \"{}\" comes after one that this graph does not have", name);
        if ((m_stages[before].next & self) == 0) {  // else it was named twice
            m_stages[before].next |= self;
            ++stage.after_count;
        }
    }
    if (options.on_main) {
        m_main_stages |= self;
    } else if (stage.after_count == 0) {
        m_first_jobs |= self;
    }
    return static_cast<StageId>(index);
}

void TaskGraph::run_stage_job(void* data)
{
    Stage& stage = *static_cast<Stage*>(data);
    {
        GE_PROFILE_SCOPE_DYNAMIC(stage.name);
        stage.invoke(stage.capture, stage.graph->m_frame);
    }
    stage.graph->end_stage(stage, true);
}

// In the queue of this thread, which is the scheduler's. Wakes nobody.
void TaskGraph::queue_stage(Stage& stage) noexcept
{
    const JobDecl job{.entry = &TaskGraph::run_stage_job,
                      .data = &stage,
                      .options = {.priority = Priority::high, .stack = stage.stack}};
    m_running.add();
    detail::push_copies(JobSlot::make_decl(job, &m_running), 1);
}

// looks_next: the thread looks for a job as soon as this returns, so it takes one of the new
// ones itself: the next stage starts on the same core, without a wake. Not so the main
// thread, which may go back to its own code first.
void TaskGraph::end_stage(const Stage& stage, bool looks_next) noexcept
{
    // Acquire and release: the last one hands on what all the others wrote.
    const auto is_last = [this](u64 left) {
        Stage& next = m_stages[countr_zero(left)];
        if (next.pending.fetch_sub(1, std::memory_order_acq_rel) != 1) {
            return false;
        }
        if (detail::job_events_on()) [[unlikely]] {
            detail::record_stage_ready(next.name);
        }
        return true;
    };
    // The main thread's first: it must not pick up one of the jobs when its own stage can go
    // on. Only the one it waits for can be ready, since it is missing at all the others.
    for (u64 left = stage.next & m_main_stages; left != 0; left &= left - 1) {
        if (is_last(left)) {
            m_main_ready.done();
        }
    }
    u32 queued = 0;
    for (u64 left = stage.next & ~m_main_stages; left != 0; left &= left - 1) {
        if (is_last(left)) {
            queue_stage(m_stages[countr_zero(left)]);
            ++queued;
        }
    }
    if (queued != 0 && looks_next && current_worker()->index != 0) {
        --queued;
    }
    if (queued != 0) {
        detail::wake(g_scheduler, queued);
    }
}

// On the main thread's own stack, but otherwise like a job: with no tag and no prefix, and
// with scratch memory that is free at the end.
void TaskGraph::run_main_stage(const Stage& stage) noexcept
{
    FiberContext& context = *current_fiber_context();
    const MemoryTagId caller_tag = context.memory_tag;
    const char* const caller_prefix = context.log.prefix;
    context.memory_tag = kMemoryTagUnknown;
    context.log.prefix = nullptr;
    {
        GE_PROFILE_SCOPE_DYNAMIC(stage.name);
        const StackScope scratch(*context.scratch_allocator);
        stage.invoke(stage.capture, m_frame);
    }
    GE_ASSERT(detail::is_clean(context), "the stage \"{}\" ended with a MemoryTagScope or LogPrefixScope open",
              stage.name);
    context.memory_tag = caller_tag;
    context.log.prefix = caller_prefix;
}

void TaskGraph::run_frame(u64 index) noexcept
{
    GE_ASSERT(is_initialized(), "TaskGraph::run_frame() before jobs::initialize()");
    Worker& main_thread = g_scheduler.workers[0];
    GE_ASSERT(current_worker() == &main_thread && main_thread.running == nullptr && main_thread.inline_job == nullptr,
              "TaskGraph::run_frame() is for the main thread's own code, not for jobs or other threads");
    GE_ASSERT(!main_thread.in_frame, "TaskGraph::run_frame() inside a stage");
    GE_ASSERT(index > m_frame.index, "TaskGraph::run_frame({}) after frame {}: pass ge::advance_frame()", index,
              m_frame.index);
    main_thread.in_frame = true;
    m_in_frame = true;
    m_frame = {.index = index, .slot = static_cast<u32>(index % kFramesInFlight)};
    for (u32 i = 0; i < m_count; ++i) {
        // A main-thread stage has one more to wait for: the main thread, which may come last.
        const u32 main_too = static_cast<u32>(m_main_stages >> i) & 1;
        m_stages[i].pending.store(m_stages[i].after_count + main_too, std::memory_order_relaxed);
    }

    for (u64 left = m_first_jobs; left != 0; left &= left - 1) {
        queue_stage(m_stages[countr_zero(left)]);
    }
    if (m_first_jobs != 0) {
        detail::wake(g_scheduler, static_cast<u32>(popcount(m_first_jobs)));
    }

    for (u64 left = m_main_stages; left != 0; left &= left - 1) {
        Stage& stage = m_stages[countr_zero(left)];
        m_main_ready.add();  // before the others can know that only the main thread is missing
        if (stage.pending.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            m_main_ready.done();
        } else {
            wait(m_main_ready);  // the queued main-thread jobs run meanwhile
        }
        run_main_stage(stage);
        end_stage(stage, false);
    }
    // Those that are left, also if the main thread never had to wait. Before wait(), which would
    // run stages from its own queue first.
    run_main_jobs();
    wait(m_running);
    m_in_frame = false;
    main_thread.in_frame = false;
}

}  // namespace ge::jobs
