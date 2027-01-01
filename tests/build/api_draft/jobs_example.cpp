// F6.1: how ge/jobs/Jobs.h is meant to be used. The API is reviewed: compiled in
// every build (ge_api_draft), not linked until F6 implements it; then it moves to
// tests/unit/jobs/ and runs.

#include <doctest/doctest.h>

#include "ge/base/Array.h"
#include "ge/base/Log.h"
#include "ge/base/Span.h"
#include "ge/base/Types.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"

GE_DECLARE_LOG_CATEGORY(game);
GE_DEFINE_LOG_CATEGORY(game, info);

namespace {

struct Particle {
    float position[3];
    float velocity[3];
};

static_assert(ge::jobs::batch_count(0, 64) == 0);
static_assert(ge::jobs::batch_count(64, 64) == 1);
static_assert(ge::jobs::batch_count(65, 64) == 2);
static_assert(ge::jobs::batch_count(0xFFFF'FFFF, 64) == 0x0400'0000);  // no overflow
static_assert(ge::jobs::batch_count(0xFFFF'FFFF, 1) == 0xFFFF'FFFF);
static_assert(ge::jobs::batch_count(1, 0xFFFF'FFFF) == 1);

// --- A frame's work: a data-parallel update and a deterministic sum ---------------------

float update_particles(ge::Span<Particle> particles, float dt)
{
    constexpr ge::u32 kBatch = 256;  // a fixed constant: the sum below depends on it (D26)
    const auto count = static_cast<ge::u32>(particles.size());

    // D26: one partial sum per batch, combined in batch order, so the total is the same
    // whichever worker ran which batch.
    ge::Array<float> partial;
    partial.resize(ge::jobs::batch_count(count, kBatch));

    ge::jobs::parallel_for(count, kBatch, [&](ge::jobs::JobRange range) {
        float speed_sum = 0.0F;
        for (ge::u32 i = range.begin; i < range.end; ++i) {
            Particle& p = particles[i];
            for (int axis = 0; axis < 3; ++axis) {
                p.position[axis] += p.velocity[axis] * dt;
            }
            speed_sum += p.velocity[1];
        }
        partial[range.batch] = speed_sum;
    });  // returns once every batch ran; this thread ran some of them

    float total = 0.0F;
    for (const float sum : partial) {
        total += sum;
    }
    return total;
}

// --- Independent jobs and a counter ------------------------------------------------------

struct Mesh {
    float bounds[6];
};

void compute_bounds(void* data)
{
    auto* mesh = static_cast<Mesh*>(data);
    mesh->bounds[0] = 0.0F;
}

void prepare_meshes(ge::Span<Mesh> meshes)
{
    // Function-and-pointer jobs, queued in one call: one counter for the group.
    ge::Array<ge::jobs::JobDecl> decls;
    for (Mesh& mesh : meshes) {
        decls.push_back({.entry = &compute_bounds, .data = &mesh, .options = {.priority = ge::jobs::Priority::high}});
    }
    ge::jobs::Counter done;  // the caller's own, on its stack: nothing allocated
    ge::jobs::run(decls, &done);

    // A lambda job: its capture (two pointers here) is copied into the queue slot.
    int log_lines = 0;
    ge::jobs::run([&log_lines, &meshes] { log_lines = static_cast<int>(meshes.size()); }, &done);

    ge::jobs::wait(done);  // in a job: the fiber parks, the worker runs other jobs
    GE_LOG(game, info, "{} meshes prepared", log_lines);
}

// --- A lock held across wait() -----------------------------------------------------------

struct Cache {
    ge::jobs::Mutex mutex;  // os::Mutex would block the worker and could deadlock it
    int entries = 0;
};

void fill_cache(Cache& cache)
{
    const ge::jobs::ScopedLock lock(cache.mutex);
    ge::jobs::Counter loaded;
    ge::jobs::run([&cache] { cache.entries = 1; }, &loaded);
    ge::jobs::wait(loaded);  // allowed with a jobs::Mutex held
}

// --- Work that is not a job: an I/O completion signals a counter ------------------------

void read_file_async(ge::jobs::Counter& done)
{
    done.add();  // before the request starts
    // ... a request with &Counter::done_callback and &done; when the read has finished, the
    // I/O thread calls it ...
    ge::jobs::Counter::done_callback(&done);
}

// --- A game's main() ---------------------------------------------------------------------

int run_game()
{
    if (!ge::os::initialize({.app_name = "sandbox", .video = false, .gamepads = false})) {
        return 1;
    }
    if (!ge::jobs::initialize()) {  // workers: one per usable CPU, minus the main thread
        ge::os::shutdown();
        return 1;
    }

    ge::Array<Particle> particles;
    particles.resize(10'000);
    ge::Array<Mesh> meshes;
    meshes.resize(64);
    Cache cache;

    for (int frame = 0; frame < 3; ++frame) {
        // Main-thread work queued by jobs (window title, SDL calls) runs here at the
        // latest, even in a frame that never waits.
        ge::jobs::run_main_jobs();

        ge::jobs::Counter frame_done;
        ge::jobs::run([&meshes] { prepare_meshes(meshes); }, &frame_done, {.priority = ge::jobs::Priority::high});
        ge::jobs::run([&cache] { fill_cache(cache); }, &frame_done);
        ge::jobs::run_on_main([&frame] { GE_LOG(game, info, "frame {}", frame); }, &frame_done);

        const float total = update_particles(particles, 1.0F / 60.0F);  // the main thread helps
        ge::jobs::wait(frame_done);  // main thread: runs jobs meanwhile, resumes on main
        static_cast<void>(total);
    }

    ge::jobs::Counter io;
    read_file_async(io);
    ge::jobs::wait(io);

    // How close the run came to the fixed sizes in JobsDesc (0 in Shipping).
    const ge::jobs::HighWaterMarks marks = ge::jobs::high_water_marks();
    GE_LOG(game, info, "small fibers: {} of {}", marks.small_fibers.peak, marks.small_fibers.capacity);

    ge::jobs::shutdown();  // every counter is at 0
    ge::os::shutdown();
    return 0;
}

}  // namespace

TEST_CASE("jobs: the API as a game uses it")
{
    CHECK(run_game() == 0);
}
