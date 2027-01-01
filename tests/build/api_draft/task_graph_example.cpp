// F6.11: how ge/jobs/TaskGraph.h is meant to be used. Draft for the API review: compiled in
// every build (ge_api_draft), not linked until F6.11 is implemented; then it moves to
// tests/unit/jobs/ and runs.

#include <doctest/doctest.h>

#include "ge/base/Allocator.h"
#include "ge/base/Array.h"
#include "ge/base/StackAlloc.h"
#include "ge/base/Types.h"
#include "ge/jobs/Jobs.h"
#include "ge/jobs/TaskGraph.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Time.h"

namespace {

using ge::jobs::FrameInfo;
using ge::jobs::JobRange;
using ge::jobs::StageId;
using ge::jobs::TaskGraph;

constexpr ge::u32 kBodies = 10'000;
constexpr ge::u32 kBones = 2'000;
constexpr ge::u32 kBatch = 256;  // a fixed constant, for the sum below (D26)
constexpr ge::u64 kFrames = 5;

struct Body {
    float height;
    float speed;
};

struct Draw {
    float height;
    ge::u32 body;
};

// What rendering needs of one frame. Render prep copies it out of the game's state, so
// that in phase 2 the next frame can change that state while this one is drawn.
struct FramePacket {
    ge::u64 frame = 0;
    ge::Array<Draw, ge::FrameAlloc> draws;  // valid in this frame and the next
};

struct Game {
    // Written by the input stage, read by those after it.
    ge::u64 delta_ns = 0;
    ge::u32 steps = 0;  // the simulation sees steps, never the clock (D26)
    bool quit = false;

    // Each used by one stage at a time.
    ge::Array<Body> bodies;
    ge::Array<float> bones;
    float mean_height = 0.0F;

    FramePacket packets[ge::kFramesInFlight];  // by FrameInfo::slot
    ge::u64 drawn_frames = 0;
};

// --- The stages ---------------------------------------------------------------------------

// On the main thread: windows and SDL belong to it.
void read_input(Game& game, ge::u64 frame)
{
    // ... os::pump_events(), then the events of this frame ...
    constexpr ge::u64 kStep = ge::os::kNsPerSecond / 120;
    game.steps = static_cast<ge::u32>(game.delta_ns / kStep);
    game.quit = frame >= kFrames;
}

// A stage is a job: it may use parallel_for() and wait(), and has scratch memory.
void move_bodies(Game& game)
{
    const auto count = static_cast<ge::u32>(game.bodies.size());
    ge::Array<float, ge::ScratchAlloc> partial;
    partial.resize(ge::jobs::batch_count(count, kBatch));

    ge::jobs::parallel_for(count, kBatch, [&](JobRange range) {
        float sum = 0.0F;
        for (ge::u32 i = range.begin; i < range.end; ++i) {
            Body& body = game.bodies[i];
            for (ge::u32 step = 0; step < game.steps; ++step) {
                body.height += body.speed / 120.0F;
            }
            sum += body.height;
        }
        partial[range.batch] = sum;
    });

    float total = 0.0F;
    for (const float sum : partial) {
        total += sum;
    }
    game.mean_height = total / static_cast<float>(count);
}

// Runs beside move_bodies(): neither writes what the other uses.
void animate(Game& game)
{
    ge::jobs::parallel_for(static_cast<ge::u32>(game.bones.size()), kBatch, [&](JobRange range) {
        for (ge::u32 i = range.begin; i < range.end; ++i) {
            game.bones[i] += static_cast<float>(game.steps);
        }
    });
}

// Comes after both. The stand-in for the renderer's first stage.
void prepare_rendering(Game& game, FrameInfo frame)
{
    FramePacket& packet = game.packets[frame.slot];
    packet.frame = frame.index;
    packet.draws = {};  // the memory of two frames ago is gone by itself
    packet.draws.resize(game.bodies.size());

    ge::jobs::parallel_for(static_cast<ge::u32>(game.bodies.size()), kBatch, [&](JobRange range) {
        for (ge::u32 i = range.begin; i < range.end; ++i) {
            packet.draws[i] = {.height = game.bodies[i].height - game.mean_height, .body = i};
        }
    });
}

// --- The graph ----------------------------------------------------------------------------

// Once, at startup. game must outlive the graph's last frame.
void declare_stages(TaskGraph& graph, Game& game)
{
    const StageId input = graph.add_stage("input", {}, [&game](FrameInfo frame) { read_input(game, frame.index); },
                                          {.on_main = true});

    const StageId physics = graph.add_stage("physics", {input}, [&game](FrameInfo) { move_bodies(game); });
    const StageId animation = graph.add_stage("animation", {input}, [&game](FrameInfo) { animate(game); });

    const StageId prep = graph.add_stage("render prep", {physics, animation},
                                         [&game](FrameInfo frame) { prepare_rendering(game, frame); });

    graph.add_stage("draw", {prep}, [&game](FrameInfo frame) {
        game.drawn_frames += game.packets[frame.slot].frame == frame.index ? 1 : 0;
    });
}

// --- The frame loop -----------------------------------------------------------------------

ge::u64 run_sandbox()
{
    if (!ge::os::initialize({.app_name = "sandbox", .video = false, .gamepads = false})) {
        return 0;
    }
    if (!ge::jobs::initialize()) {
        ge::os::shutdown();
        return 0;
    }

    ge::u64 drawn_frames = 0;
    {
        Game game;
        game.bodies.resize(kBodies);
        game.bones.resize(kBones);

        TaskGraph graph;
        declare_stages(graph, game);

        const ge::u64 first = ge::current_frame();
        ge::os::FramePacer pacer{200.0};
        while (!game.quit) {
            game.delta_ns = pacer.begin_frame().delta_ns;  // sleeps until the frame is due
            graph.run_frame(ge::advance_frame());          // returns when every stage has ended
        }
        // No stage runs any more, so this thread may read everything.
        CHECK(ge::current_frame() > first);
        drawn_frames = game.drawn_frames;
    }

    ge::jobs::shutdown();
    ge::os::shutdown();
    return drawn_frames;
}

}  // namespace

TEST_CASE("jobs: a frame as a graph of stages")
{
    CHECK(run_sandbox() > 0);
}
