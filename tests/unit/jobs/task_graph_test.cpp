// F6.11: the frame task graph. Every stage runs once per frame, after those it comes after;
// main-thread stages run on the main thread's own stack, in order, and before the queued
// main-thread jobs; run_frame() returns when all have ended.

#include <doctest/doctest.h>

#include <atomic>
#include <memory>

#include "Scheduler.h"
#include "ge/base/Allocator.h"
#include "ge/base/Array.h"
#include "ge/base/FiberContext.h"
#include "ge/base/Log.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/StackAlloc.h"
#include "ge/jobs/Jobs.h"
#include "ge/jobs/TaskGraph.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Thread.h"
#include "ge/test/DeathTest.h"

using ge::u32;
using ge::u64;
using ge::usize;
using ge::jobs::Counter;
using ge::jobs::FrameInfo;
using ge::jobs::JobRange;
using ge::jobs::JobsDesc;
using ge::jobs::JobStack;
using ge::jobs::StageId;
using ge::jobs::TaskGraph;
using ge::jobs::detail::current_worker;
using ge::jobs::detail::g_scheduler;

namespace {

struct GraphTestJobs {
    explicit GraphTestJobs(const JobsDesc& desc)
    {
        REQUIRE(
            ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
        REQUIRE(ge::jobs::initialize(desc));
    }
    ~GraphTestJobs()
    {
        ge::jobs::shutdown();
        ge::os::shutdown();
    }
};

// Not wait(): the thread runs no job meanwhile. False after ten seconds.
template <class Condition>
[[nodiscard]] bool graph_test_until(const Condition& condition)
{
    for (u32 i = 0; i < 100'000; ++i) {
        if (condition()) {
            return true;
        }
        ge::os::this_thread::sleep(100'000);
    }
    return false;
}

// Threads without jobs sleep at once, so that a test can wait for it. Before GraphTestJobs.
struct GraphTestNoSpin {
    GraphTestNoSpin() { g_scheduler.spin_ns = 0; }
    ~GraphTestNoSpin() { g_scheduler.spin_ns = before; }
    u64 before = g_scheduler.spin_ns;
};

// Keeps the only worker busy until let_go(), so that the main thread has to run everything.
struct GraphTestHeldWorker {
    GraphTestHeldWorker()
    {
        ge::jobs::run(
            [this] {
                held = true;
                static_cast<void>(graph_test_until([this] { return free.load(); }));
            },
            &counter);
        REQUIRE(graph_test_until([this] { return held.load(); }));
    }
    ~GraphTestHeldWorker()
    {
        let_go();
        ge::jobs::wait(counter);
    }
    void let_go() noexcept { free = true; }

    Counter counter;
    std::atomic<bool> held{false};
    std::atomic<bool> free{false};
};

// Counts up; says at which point of the frame something happened.
struct GraphTestOrder {
    std::atomic<u32> next{1};
    [[nodiscard]] u32 take() noexcept { return next.fetch_add(1); }
};

[[nodiscard]] bool graph_test_on_own_stack()
{
    const ge::jobs::detail::Worker* const worker = current_worker();
    return worker == &g_scheduler.workers[0] && worker->running == nullptr;
}

// --- Random graphs ------------------------------------------------------------------------

// The same numbers on every platform (xorshift32).
struct GraphTestRandom {
    u32 state = 11;
    u32 operator()() noexcept
    {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    }
};

struct GraphTestStage {
    u64 done = 0;  // the last frame it ran in; not atomic, so TSan checks the order, too
    u32 after[6] = {};
    u32 after_count = 0;
    bool on_main = false;
    u32 kind = 0;
    u32 value = 0;
};

struct GraphTestFrame {
    TaskGraph graph;
    GraphTestStage stages[ge::jobs::kMaxStages];
    u32 count = 0;
    u32 last_main = 0;  // of the main thread only
    std::atomic<u32> ran{0};
    std::atomic<u32> wrong{0};
};

void graph_test_run_stage(GraphTestFrame& test, u32 index, FrameInfo frame)
{
    GraphTestStage& stage = test.stages[index];
    bool right = stage.done < frame.index && frame.slot == frame.index % ge::kFramesInFlight;
    u32 value = index;
    for (u32 i = 0; i < stage.after_count; ++i) {
        const GraphTestStage& before = test.stages[stage.after[i]];
        right = right && before.done == frame.index;
        value = value * 31 + before.value;
    }
    if (stage.on_main) {
        right = right && graph_test_on_own_stack() && index >= test.last_main;
        test.last_main = index;
    }
    if (stage.kind == 1) {
        std::atomic<u32> sum{0};
        ge::jobs::parallel_for(64, 4, [&sum](JobRange range) { sum += range.end - range.begin; });
        right = right && sum == 64;
    } else if (stage.kind == 2) {
        Counter counter;
        u32 written = 0;
        ge::jobs::run([&written] { written = 7; }, &counter);
        ge::jobs::wait(counter);
        right = right && written == 7;
    }
    right = right && (!stage.on_main || graph_test_on_own_stack());
    stage.value = value;
    stage.done = frame.index;
    test.wrong += right ? 0 : 1;
    ++test.ran;
}

[[nodiscard]] std::unique_ptr<GraphTestFrame> graph_test_random(GraphTestRandom& random)
{
    auto test = std::make_unique<GraphTestFrame>();
    test->count = 1 + random() % ge::jobs::kMaxStages;
    const u32 density = random() % 7;
    const u32 one_main_in = 2 + random() % 12;
    for (u32 i = 0; i < test->count; ++i) {
        GraphTestStage& stage = test->stages[i];
        stage.on_main = random() % one_main_in == 0;
        stage.kind = random() % 4;
        if (i != 0) {
            for (u32 k = 0; k < density; ++k) {
                stage.after[stage.after_count++] = random() % i;  // some are named twice
            }
        }
        const auto fn = [frame = test.get(), i](FrameInfo info) { graph_test_run_stage(*frame, i, info); };
        const ge::jobs::StageOptions options{.on_main = stage.on_main,
                                             .stack = random() % 9 == 0 ? JobStack::large : JobStack::small};
        if (stage.after_count == 0) {
            test->graph.add_stage("random", {}, fn, options);
            continue;
        }
        StageId after[6];
        for (u32 k = 0; k < 6; ++k) {
            after[k] = static_cast<StageId>(stage.after[k < stage.after_count ? k : 0]);
        }
        test->graph.add_stage("random", {after[0], after[1], after[2], after[3], after[4], after[5]}, fn, options);
    }
    return test;
}

}  // namespace

TEST_CASE("task graph: every stage runs once per frame, after those it comes after")
{
    const GraphTestJobs jobs({.workers = 3});
    TaskGraph graph;
    GraphTestOrder order;
    u32 at[4] = {};
    u32 runs[4] = {};
    FrameInfo seen[4];
    struct Shared {
        GraphTestOrder& order;
        u32 (&at)[4];
        u32 (&runs)[4];
        FrameInfo (&seen)[4];
        void stage(u32 i, FrameInfo frame)
        {
            at[i] = order.take();
            ++runs[i];
            seen[i] = frame;
        }
    } shared{order, at, runs, seen};

    const StageId first = graph.add_stage("first", {}, [&shared](FrameInfo frame) { shared.stage(0, frame); });
    const StageId left = graph.add_stage("left", {first}, [&shared](FrameInfo frame) { shared.stage(1, frame); });
    const StageId right = graph.add_stage("right", {first}, [&shared](FrameInfo frame) { shared.stage(2, frame); });
    graph.add_stage("last", {left, right}, [&shared](FrameInfo frame) { shared.stage(3, frame); });
    CHECK(static_cast<u32>(right) == 2);

    for (u32 frame = 1; frame <= 200; ++frame) {
        const u64 index = ge::advance_frame();
        graph.run_frame(index);
        for (u32 i = 0; i < 4; ++i) {
            REQUIRE(runs[i] == frame);
            REQUIRE(seen[i].index == index);
            REQUIRE(seen[i].slot == index % ge::kFramesInFlight);
        }
        REQUIRE(at[0] < at[1]);
        REQUIRE(at[0] < at[2]);
        REQUIRE(at[3] > at[1]);
        REQUIRE(at[3] > at[2]);
    }
}

TEST_CASE("task graph: a graph without stages is a frame, too")
{
    const GraphTestJobs jobs({.workers = 1});
    TaskGraph graph;
    bool job_ran = false;
    ge::jobs::run_on_main([&job_ran] { job_ran = true; });
    graph.run_frame(ge::advance_frame());
    CHECK(job_ran);
    graph.run_frame(ge::advance_frame());
}

TEST_CASE("task graph: stages without an order between them run at the same time")
{
    const GraphTestNoSpin no_spin;
    const GraphTestJobs jobs({.workers = 2});
    std::atomic<u32> inside{0};
    std::atomic<u32> met{0};
    // Each only ends when all of them are running.
    const auto meet = [&inside, &met](u32 count) {
        ++inside;
        met += graph_test_until([&inside, count] { return inside == count; }) ? 1 : 0;
    };
    TaskGraph at_start;  // the main thread is in its own stage, the workers have the others
    at_start.add_stage("a", {}, [&meet](FrameInfo) { meet(3); });
    at_start.add_stage("b", {}, [&meet](FrameInfo) { meet(3); });
    at_start.add_stage("c", {}, [&meet](FrameInfo) { meet(3); }, {.on_main = true});
    TaskGraph later;  // the thread that ends the first stage takes one, and wakes another
    const StageId first = later.add_stage("first", {}, [](FrameInfo) {});
    later.add_stage("a", {first}, [&meet](FrameInfo) { meet(3); });
    later.add_stage("b", {first}, [&meet](FrameInfo) { meet(3); });
    later.add_stage("c", {first}, [&meet](FrameInfo) { meet(3); });
    for (u32 frame = 0; frame < 20; ++frame) {
        for (TaskGraph* const graph : {&at_start, &later}) {
            inside = 0;
            met = 0;
            // Nobody finds the stages by chance: each of them has to wake somebody.
            REQUIRE(graph_test_until([] { return g_scheduler.sleeping.test(1) && g_scheduler.sleeping.test(2); }));
            graph->run_frame(ge::advance_frame());
            REQUIRE(met == 3);
        }
    }
}

TEST_CASE("task graph: main-thread stages run on the thread's own stack, in the order of add_stage()")
{
    const GraphTestJobs jobs({.workers = 2});
    TaskGraph graph;
    GraphTestOrder order;
    u32 at[3] = {};
    u32 elsewhere = 0;
    const auto main_stage = [&](u32 i) {
        elsewhere += graph_test_on_own_stack() ? 0 : 1;
        // Comes back to this stack also after it waited.
        Counter counter;
        ge::jobs::run([] { ge::os::this_thread::sleep(100'000); }, &counter);
        ge::jobs::wait(counter);
        elsewhere += graph_test_on_own_stack() ? 0 : 1;
        at[i] = order.take();
    };
    const StageId slow = graph.add_stage("slow", {}, [](FrameInfo) { ge::os::this_thread::sleep(1'000'000); });
    graph.add_stage("0", {slow}, [&main_stage](FrameInfo) { main_stage(0); }, {.on_main = true});
    graph.add_stage("1", {}, [&main_stage](FrameInfo) { main_stage(1); }, {.on_main = true});  // ready first
    graph.add_stage("2", {slow}, [&main_stage](FrameInfo) { main_stage(2); }, {.on_main = true});
    for (u32 frame = 0; frame < 10; ++frame) {
        graph.run_frame(ge::advance_frame());
        REQUIRE(elsewhere == 0);
        REQUIRE(at[0] < at[1]);
        REQUIRE(at[1] < at[2]);
    }
}

TEST_CASE("task graph: input runs before the queued main-thread jobs, and these run in every frame")
{
    const GraphTestJobs jobs({.workers = 1});
    GraphTestOrder order;
    u32 input = 0;
    u32 hotkeys = 0;
    std::atomic<u32> job{0};
    u32 late = 0;

    SUBCASE("a later main-thread stage has to wait")
    {
        TaskGraph graph;
        const StageId first = graph.add_stage("input", {}, [&](FrameInfo) { input = order.take(); }, {.on_main = true});
        graph.add_stage("hotkeys", {first}, [&](FrameInfo) { hotkeys = order.take(); }, {.on_main = true});
        // Ends only when the job has run, so the main thread has to run it while it waits.
        const StageId update = graph.add_stage("update", {first},
                                               [&](FrameInfo) { CHECK(graph_test_until([&] { return job != 0; })); });
        graph.add_stage("late", {update}, [&](FrameInfo) { late = order.take(); }, {.on_main = true});
        for (u32 frame = 0; frame < 20; ++frame) {
            job = 0;
            ge::jobs::run_on_main([&] { job = order.take(); });
            graph.run_frame(ge::advance_frame());
            REQUIRE(input < hotkeys);
            REQUIRE(hotkeys < job);
            REQUIRE(job < late);
        }
    }
    SUBCASE("before the stages that the main thread runs itself")
    {
        GraphTestHeldWorker worker;
        u32 update = 0;
        TaskGraph graph;
        const StageId first = graph.add_stage("input", {}, [&](FrameInfo) { input = order.take(); }, {.on_main = true});
        graph.add_stage("update", {first}, [&](FrameInfo) { update = order.take(); });
        for (u32 frame = 0; frame < 20; ++frame) {
            job = 0;
            ge::jobs::run_on_main([&] { job = order.take(); });
            graph.run_frame(ge::advance_frame());
            REQUIRE(input < job);
            REQUIRE(job < update);
        }
    }
    SUBCASE("nobody waits: they still run in this frame")
    {
        TaskGraph graph;
        graph.add_stage("input", {},
                        [&](FrameInfo) {
                            input = order.take();
                            // From inside the frame: runs in it, too.
                            ge::jobs::run_on_main([&] { late = order.take(); });
                        },
                        {.on_main = true});
        for (u32 frame = 0; frame < 20; ++frame) {
            job = 0;
            late = 0;
            ge::jobs::run_on_main([&] { job = order.take(); });
            graph.run_frame(ge::advance_frame());
            REQUIRE(input < job);
            REQUIRE(job < late);
        }
    }
}

TEST_CASE("task graph: a stage has the stack it asked for, and high priority")
{
    const GraphTestJobs jobs({.workers = 2});
    TaskGraph graph;
    std::atomic<u32> right{0};
    for (const JobStack stack : {JobStack::small, JobStack::large}) {
        graph.add_stage(
            "stack", {},
            [&right, stack](FrameInfo) {
                // wait() may run a small one on the main thread's own stack.
                const ge::jobs::detail::JobFiber* const fiber = current_worker()->running;
                const bool large = fiber != nullptr && fiber->stack == JobStack::large;
                const ge::jobs::detail::JobSlot* const job = fiber != nullptr ? fiber->job
                                                                              : current_worker()->inline_job;
                right += large == (stack == JobStack::large) && job->priority() == ge::jobs::Priority::high ? 1 : 0;
            },
            {.stack = stack});
    }
    graph.run_frame(ge::advance_frame());
    CHECK(right == 2);
}

TEST_CASE("task graph: a stage starts without tag and prefix, and its scratch memory is free at its end")
{
    const GraphTestJobs jobs({.workers = 1});
    TaskGraph graph;
    std::atomic<u32> clean{0};
    const auto body = [&clean](FrameInfo) {
        const ge::FiberContext& context = *ge::current_fiber_context();
        const bool starts_clean = context.memory_tag == ge::kMemoryTagUnknown && context.log.prefix == nullptr;
        const ge::MemoryTagScope tag(ge::MemoryTag::jobs);
        const ge::LogPrefixScope prefix("stage");
        static_cast<void>(ge::scratch_arena().allocate(1000, 16));
        clean += starts_clean ? 1 : 0;
    };
    graph.add_stage("main", {}, body, {.on_main = true});
    graph.add_stage("job", {}, body);

    const ge::MemoryTagScope tag(ge::MemoryTag::core);
    const ge::LogPrefixScope prefix("caller");
    const ge::StackScope scratch(ge::scratch_arena());
    const usize used = ge::scratch_arena().used_bytes();
    graph.run_frame(ge::advance_frame());
    CHECK(clean == 2);
    CHECK(ge::scratch_arena().used_bytes() == used);
    // The caller has its own back.
    const ge::FiberContext& context = *ge::current_fiber_context();
    CHECK(context.memory_tag == static_cast<ge::MemoryTagId>(ge::MemoryTag::core));
    REQUIRE(context.log.prefix != nullptr);
    CHECK(context.log.prefix[0] == 'c');
}

TEST_CASE("task graph: a stage named twice counts once")
{
    const GraphTestJobs jobs({.workers = 1});
    TaskGraph graph;
    u32 runs = 0;
    const StageId first = graph.add_stage("first", {}, [](FrameInfo) {});
    graph.add_stage("second", {first, first, first}, [&runs](FrameInfo) { ++runs; });
    graph.add_stage("main", {first, first}, [&runs](FrameInfo) { static_cast<void>(runs); }, {.on_main = true});
    graph.run_frame(ge::advance_frame());
    graph.run_frame(ge::advance_frame());
    CHECK(runs == 2);
}

TEST_CASE("task graph: as many stages as fit, in one chain and all at once")
{
    const GraphTestJobs jobs({.workers = 3});
    TaskGraph chain;
    TaskGraph wide;
    u32 in_chain = 0;  // not atomic: the order is what protects it
    u32 out_of_order = 0;
    std::atomic<u32> in_wide{0};
    StageId last{};
    for (u32 i = 0; i < ge::jobs::kMaxStages; ++i) {
        const auto link = [&in_chain, &out_of_order, i](FrameInfo) { out_of_order += in_chain++ == i ? 0 : 1; };
        last = i == 0 ? chain.add_stage("link", {}, link) : chain.add_stage("link", {last}, link);
        wide.add_stage("wide", {}, [&in_wide](FrameInfo) { ++in_wide; });
    }
    for (u32 frame = 0; frame < 50; ++frame) {
        // Two graphs in one loop share the frame's index.
        const u64 index = ge::advance_frame();
        in_chain = 0;
        in_wide = 0;
        chain.run_frame(index);
        REQUIRE(in_chain == ge::jobs::kMaxStages);
        REQUIRE(out_of_order == 0);
        wide.run_frame(index);
        REQUIRE(in_wide == ge::jobs::kMaxStages);
    }
}

TEST_CASE("task graph: frame memory of this frame and the one before is valid in every stage")
{
    const GraphTestJobs jobs({.workers = 3});
    using Values = ge::Array<u64, ge::FrameAlloc>;
    struct Packets {
        Values by_slot[ge::kFramesInFlight];
        u32 wrong = 0;
    } packets;
    TaskGraph graph;
    const StageId write = graph.add_stage("write", {}, [&packets](FrameInfo frame) {
        Values& values = packets.by_slot[frame.slot];
        values = {};
        for (u32 i = 0; i < 1000; ++i) {
            values.push_back(frame.index);
        }
    });
    graph.add_stage("read", {write}, [&packets](FrameInfo frame) {
        for (u32 back = 0; back < ge::kFramesInFlight; ++back) {
            for (const u64 value : packets.by_slot[(frame.index - back) % ge::kFramesInFlight]) {
                packets.wrong += value == frame.index - back ? 0 : 1;
            }
        }
    });
    for (u32 frame = 0; frame < 30; ++frame) {
        graph.run_frame(ge::advance_frame());
    }
    CHECK(packets.wrong == 0);
}

// The main thread may run a job stage while it waits for one of its own. When that job ends,
// the thread goes back to its own stage, so somebody else has to be woken for the next job.
TEST_CASE("task graph: a job that the main thread ends does not leave the next one lying")
{
    const GraphTestNoSpin no_spin;
    const GraphTestJobs jobs({.workers = 1});
    for (u32 round = 0; round < 20; ++round) {
        TaskGraph graph;
        GraphTestHeldWorker worker;
        std::atomic<bool> second_ran{false};
        bool first_on_main = false;
        bool seen = false;
        const StageId first = graph.add_stage("first", {}, [&](FrameInfo) {
            first_on_main = current_worker()->index == 0;
            worker.let_go();
            static_cast<void>(graph_test_until([] { return g_scheduler.sleeping.test(1); }));
        });
        graph.add_stage("second", {first}, [&](FrameInfo) { second_ran = true; });
        graph.add_stage("main", {first}, [&](FrameInfo) { seen = graph_test_until([&] { return second_ran.load(); }); },
                        {.on_main = true});
        graph.run_frame(ge::advance_frame());
        REQUIRE(first_on_main);
        REQUIRE(seen);
    }
}

TEST_CASE("task graph: random graphs give the same result with any number of threads")
{
    constexpr u32 kGraphs = 25;
    u32 expected[kGraphs] = {};
    for (const u32 workers : {1U, 2U, 5U}) {
        const GraphTestJobs jobs({.workers = workers});
        GraphTestRandom random;  // the same graphs every time
        for (u32& value : expected) {
            const std::unique_ptr<GraphTestFrame> test = graph_test_random(random);
            for (u32 frame = 0; frame < 10; ++frame) {
                test->ran = 0;
                test->last_main = 0;
                test->graph.run_frame(ge::advance_frame());
                REQUIRE(test->ran == test->count);
                REQUIRE(test->wrong == 0);
            }
            u32 result = 0;
            for (u32 i = 0; i < test->count; ++i) {
                result = result * 31 + test->stages[i].value;
            }
            if (workers == 1) {
                value = result;
            }
            REQUIRE(value == result);
        }
    }
}

namespace {

void graph_test_too_many()
{
    TaskGraph graph;
    for (u32 i = 0; i <= ge::jobs::kMaxStages; ++i) {
        graph.add_stage("one too many", {}, [](FrameInfo) {});
    }
}

#if GE_ENABLE_ASSERTS

void graph_test_initialize()
{
    static_cast<void>(
        ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
    static_cast<void>(ge::jobs::initialize({.workers = 1}));
}

void graph_test_uninitialized()
{
    TaskGraph graph;
    graph.run_frame(1);
}

void graph_test_in_a_job()
{
    graph_test_initialize();
    TaskGraph graph;
    Counter counter;
    ge::jobs::run([&graph] { graph.run_frame(1); }, &counter);
    ge::jobs::wait(counter);
}

void graph_test_in_a_stage()
{
    graph_test_initialize();
    TaskGraph inner;
    TaskGraph outer;
    outer.add_stage("outer", {}, [&inner](FrameInfo frame) { inner.run_frame(frame.index); }, {.on_main = true});
    outer.run_frame(1);
}

void graph_test_same_index()
{
    graph_test_initialize();
    TaskGraph graph;
    graph.run_frame(3);
    graph.run_frame(3);
}

void graph_test_late_stage()
{
    graph_test_initialize();
    TaskGraph graph;
    graph.run_frame(1);
    graph.add_stage("late", {}, [](FrameInfo) {});
}

void graph_test_unknown_stage()
{
    TaskGraph graph;
    graph.add_stage("lost", {StageId{0}}, [](FrameInfo) {});
}

void graph_test_open_scope()
{
    graph_test_initialize();
    TaskGraph graph;
    graph.add_stage("open", {}, [](FrameInfo) { ge::current_fiber_context()->log.prefix = "left open"; },
                    {.on_main = true});
    graph.run_frame(1);
}

#endif

}  // namespace

TEST_CASE("task graph: too many stages is fatal in every configuration")
{
    GE_EXPECT_DEATH(graph_test_too_many(), "a TaskGraph holds 64 stages, and \"one too many\" is one more");
}

#if GE_ENABLE_ASSERTS
TEST_CASE("task graph: misuse asserts")
{
    GE_EXPECT_DEATH(graph_test_uninitialized(), "run_frame() before jobs::initialize()");
    GE_EXPECT_DEATH(graph_test_in_a_job(), "is for the main thread's own code");
    GE_EXPECT_DEATH(graph_test_in_a_stage(), "run_frame() inside a stage");
    GE_EXPECT_DEATH(graph_test_same_index(), "run_frame(3) after frame 3");
    GE_EXPECT_DEATH(graph_test_late_stage(), "add_stage(\"late\") after the first run_frame()");
    GE_EXPECT_DEATH(graph_test_unknown_stage(), "the stage \"lost\" comes after one that this graph does not have");
    GE_EXPECT_DEATH(graph_test_open_scope(), "the stage \"open\" ended with a MemoryTagScope or LogPrefixScope open");
}
#endif
