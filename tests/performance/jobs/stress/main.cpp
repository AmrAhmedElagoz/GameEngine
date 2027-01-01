// F7.3, G6: the job system's stress test. More than a million jobs: trees of jobs that wait
// for each other, layers that wait for whole layers, loops with sums that depend on their
// order, locks held across wait(), reads on an I/O thread, main-thread jobs and frames of a
// TaskGraph, all at the same time, with random delays, and with 1 worker up to twice as many
// as the CPU has threads. Workload.h says what is computed, StressJobs.cpp how.
//
// Three checks:
//   - Each part has the result that plain code without jobs computes.
//   - The checksum of a run with the standard options is kChecksum, on every OS, compiler,
//     configuration and CPU (D26). So two machines need not be compared with each other.
//   - After the last jobs::shutdown(), no memory tag holds more than after the first.
// Exit code 0 if all hold. ASan and TSan builds find the rest.
//
//   ge_stress_jobs                        the standard run, as ctest does it
//   ge_stress_jobs --seconds 600          new seeds again and again, for that long
//   ge_stress_jobs --seed 7 --first 12 --rounds 1 --delay-seed 7
//                                         one round of a longer run, from its message

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "Scheduler.h"
#include "StressJobs.h"
#include "Workload.h"
#include "ge/base/Allocator.h"
#include "ge/base/Assert.h"
#include "ge/base/Compiler.h"
#include "ge/base/Hash.h"
#include "ge/base/Log.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/StackAlloc.h"
#include "ge/base/Utility.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/SystemInfo.h"
#include "ge/os/Thread.h"

#if GE_ASAN
// With this check ASan keeps a second stack for every fiber, and never frees it if the
// fiber's function does not return, as those of the job system. This program makes 27,000
// fibers: 10 GB. The unit tests run with the check.
// NOLINTNEXTLINE(bugprone-reserved-identifier): ASan looks for this name.
extern "C" const char* __asan_default_options()
{
    return "detect_stack_use_after_return=0";
}
#endif

namespace stress {
namespace {

using Clock = std::chrono::steady_clock;

// Of seed 1 and 64 rounds. It changes only when Workload.cpp does, and then it is the number
// that the program prints, provided every part had its expected result.
constexpr u64 kChecksum = 0xe3eebcf7ce31e594;

constexpr u32 kRounds = 64;
constexpr u32 kRoundsPerStart = 8;  // the job system starts anew after so many

struct Options {
    u64 seed = 1;
    u64 delay_seed = 1;
    u32 first = 0;
    u32 rounds = kRounds;
    u32 workers = 0;  // 0: from the round (pick_setup())
    u32 seconds = 0;
    bool delays = true;

    [[nodiscard]] bool is_standard() const noexcept { return seed == 1 && first == 0 && rounds == kRounds; }
};

[[nodiscard]] bool parse(int argc, char** argv, Options& options)
{
    for (int i = 1; i < argc; ++i) {
        const char* const name = argv[i];
        if (std::strcmp(name, "--no-delays") == 0) {
            options.delays = false;
            continue;
        }
        if (i + 1 == argc) {
            return false;
        }
        char* end = nullptr;
        const u64 value = std::strtoull(argv[++i], &end, 10);
        if (end == argv[i] || *end != '\0') {
            return false;
        }
        if (std::strcmp(name, "--seed") == 0) {
            options.seed = value;
        } else if (std::strcmp(name, "--delay-seed") == 0) {
            options.delay_seed = value;
        } else if (std::strcmp(name, "--first") == 0) {
            options.first = static_cast<u32>(value);
        } else if (std::strcmp(name, "--rounds") == 0) {
            options.rounds = static_cast<u32>(value);
        } else if (std::strcmp(name, "--workers") == 0) {
            options.workers = static_cast<u32>(value);
        } else if (std::strcmp(name, "--seconds") == 0) {
            options.seconds = static_cast<u32>(value);
        } else {
            return false;
        }
    }
    return true;
}

// --- How the job system starts ----------------------------------------------------------------

// Enough for the worst order that jobs can run in (most_waiting_jobs()), so that the
// test never depends on luck.
constexpr u32 kSmallFibers = 3072;
constexpr u32 kLargeFibers = 256;

struct Setup {
    ge::jobs::JobsDesc desc;
    bool sleeps_at_once = false;  // idle threads do not look for jobs first, so most jobs wake one
};

// By the round it starts with, so that a round that is run again on its own has the same one.
[[nodiscard]] Setup pick_setup(u32 first_round, const Options& options) noexcept
{
    Setup setup;
    setup.desc.small_fibers = kSmallFibers;
    setup.desc.large_fibers = kLargeFibers;
    const u32 cpus = ge::os::cpu_topology().usable_cpus().count();
    switch (first_round / kRoundsPerStart % 8) {
    case 1:
        setup.desc.workers = 1;
        setup.sleeps_at_once = true;
        break;
    case 2: setup.desc.workers = 2; break;
    case 3: setup.sleeps_at_once = true; break;
    case 4: setup.desc.workers = 3; break;
    case 5: setup.desc.workers = ge::min(2 * cpus, 64U); break;  // the OS stops threads anywhere
    case 6: setup.desc.pin_workers = true; break;
    case 7:
        setup.desc.workers = 4;
        setup.sleeps_at_once = true;
        break;
    default: break;
    }
    if (options.workers != 0) {
        setup.desc.workers = options.workers;
    }
    return setup;
}

// --- Memory -----------------------------------------------------------------------------------

struct Memory {
    ge::MemoryTagStats tags[ge::kMemoryTagCount];
};

[[nodiscard]] Memory read_memory() noexcept
{
    Memory memory;
    for (usize i = 0; i < ge::kMemoryTagCount; ++i) {
        memory.tags[i] = ge::memory_tag_stats(static_cast<ge::MemoryTag>(i));
    }
    return memory;
}

// The main thread keeps the memory of its own arenas once it has used it: for a job that
// wait() runs on the thread's own stack, and for frame memory. Whether that happens in the
// first start or later depends on the order of the jobs, so it is made to happen here.
void fill_arenas_of_this_thread() noexcept
{
    const ge::StackScope scope(ge::scratch_arena());
    static_cast<void>(ge::scratch_arena().allocate(1, 1));
    for (u32 i = 0; i < ge::kFramesInFlight; ++i) {
        ge::advance_frame();
        static_cast<void>(ge::FrameAlloc{}.allocate(1, 1));
    }
}

// The log's writer frees the buffers of threads that have ended, soon but not at once.
void let_writer_finish() noexcept
{
    ge::flush_log();
    ge::os::this_thread::sleep(10'000'000);
}

[[nodiscard]] bool has_grown(const ge::MemoryTagStats& before, const ge::MemoryTagStats& now) noexcept
{
    return now.bytes > before.bytes || now.blocks > before.blocks;
}

// Without a job system running, so that no memory of it or of its threads is counted.
[[nodiscard]] bool check_memory(const Memory& before) noexcept
{
    bool ok = true;
    for (usize i = 0; i < ge::kMemoryTagCount; ++i) {
        const auto tag = static_cast<ge::MemoryTag>(i);
        const ge::MemoryTagStats& old = before.tags[i];
        ge::MemoryTagStats now = ge::memory_tag_stats(tag);
        for (u32 tries = 0; tries < 500 && has_grown(old, now); ++tries) {
            let_writer_finish();
            now = ge::memory_tag_stats(tag);
        }
        if (has_grown(old, now)) {
            std::printf("FAILED: memory tag %s grew from %lld bytes in %lld blocks to %lld in %lld\n",
                        ge::memory_tag_name(tag), static_cast<long long>(old.bytes), static_cast<long long>(old.blocks),
                        static_cast<long long>(now.bytes), static_cast<long long>(now.blocks));
            ok = false;
        }
    }
    return ok;
}

// --- The run ----------------------------------------------------------------------------------

struct Totals {
    u64 checksum = 0;
    u64 jobs = 0;
    u32 most_waiting = 0;
    OrderCount orders;
};

void report_part(const char* part, u32 index, u32 round, const Options& options) noexcept
{
    std::printf("FAILED: %s %u of round %u has another result than without jobs; again with\n"
                "  --seed %llu --first %u --rounds 1 --delay-seed %llu\n",
                part, index, round, static_cast<unsigned long long>(options.seed), round,
                static_cast<unsigned long long>(options.delay_seed));
    std::fflush(stdout);
}

[[nodiscard]] bool is_same(const TaskResult& a, const TaskResult& b) noexcept
{
    return a.hash == b.hash && a.locked_sum == b.locked_sum && a.jobs == b.jobs && a.tasks == b.tasks;
}

[[nodiscard]] bool check_round(const RoundResult& result, const RoundResult& expected, u32 round,
                               const Options& options) noexcept
{
    bool ok = true;
    const auto check = [&](bool same, const char* part, u32 index) {
        if (!same) {
            report_part(part, index, round, options);
            ok = false;
        }
    };
    for (u32 i = 0; i < kTrees; ++i) {
        check(is_same(result.trees[i], expected.trees[i]), "tree", i);
    }
    for (u32 i = 0; i < kLayerGroups; ++i) {
        check(result.layers[i] == expected.layers[i], "layer group", i);
    }
    for (u32 i = 0; i < kReductions; ++i) {
        check(result.reductions[i] == expected.reductions[i], "reduction", i);
    }
    for (u32 i = 0; i < kGraphRuns; ++i) {
        check(result.graphs[i] == expected.graphs[i], "graph run", i);
    }
    return ok;
}

// False if anything failed.
[[nodiscard]] bool run_rounds(const Options& options, u32 first, u32 count, ReadThread& reader, Totals& totals)
{
    const auto begin = Clock::now();
    const Setup setup = pick_setup(first, options);
    ge::jobs::detail::g_scheduler.spin_ns = setup.sleeps_at_once ? 0 : ge::jobs::detail::kSpinNanoseconds;
    if (!ge::jobs::initialize(setup.desc)) {
        std::printf("FAILED: jobs::initialize()\n");
        return false;
    }
    const u32 workers = ge::jobs::worker_count();
    bool ok = true;
    for (u32 round = first; round < first + count; ++round) {
        const Round plan = plan_round(options.seed, round);
        const RoundResult expected = expected_round(plan);
        totals.most_waiting = ge::max(totals.most_waiting, most_waiting_jobs(plan, expected));
        GE_VERIFY(totals.most_waiting <= kSmallFibers, "kSmallFibers must be {} or more", totals.most_waiting);
        RoundResult result;
        run_round(plan, reader, result, totals.orders);
        ok = check_round(result, expected, round, options) && ok;
        totals.checksum = ge::hash_combine(totals.checksum, round_checksum(result));
        totals.jobs += round_jobs(plan, expected);
    }
    const ge::jobs::HighWaterMarks marks = ge::jobs::high_water_marks();
    ge::jobs::shutdown();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin).count();
    std::printf("rounds %u to %u: %u workers%s%s, %u small and %u large fibers, %lld ms\n", first, first + count - 1,
                workers, setup.sleeps_at_once ? " that sleep at once" : "", setup.desc.pin_workers ? ", pinned" : "",
                marks.small_fibers.peak, marks.large_fibers.peak, static_cast<long long>(ms));
    std::fflush(stdout);
    return ok;
}

[[nodiscard]] bool run(Options options)
{
    ReadThread reader;
    if (!reader.start()) {
        std::printf("FAILED: the thread for reads did not start\n");
        return false;
    }
    fill_arenas_of_this_thread();
    bool ok = true;
    bool is_first_start = true;
    u64 all_jobs = 0;
    Memory memory;
    const auto begin = Clock::now();
    const auto until = begin + std::chrono::seconds(options.seconds);
    do {
        set_delays(options.delays, options.delay_seed);
        Totals totals;
        for (u32 done = 0; done < options.rounds; done += kRoundsPerStart) {
            const u32 count = ge::min(kRoundsPerStart, options.rounds - done);
            ok = run_rounds(options, options.first + done, count, reader, totals) && ok;
            if (is_first_start) {
                let_writer_finish();
                memory = read_memory();  // what the first start leaves for good is not a leak
                is_first_start = false;
            }
        }
        std::printf("seed %llu, delays %llu: checksum 0x%016llx, %llu jobs; %llu frames of %llu graphs in %llu orders, "
                    "most waiting %u\n",
                    static_cast<unsigned long long>(options.seed), static_cast<unsigned long long>(options.delay_seed),
                    static_cast<unsigned long long>(totals.checksum), static_cast<unsigned long long>(totals.jobs),
                    static_cast<unsigned long long>(totals.orders.frames),
                    static_cast<unsigned long long>(totals.orders.graphs),
                    static_cast<unsigned long long>(totals.orders.orders), totals.most_waiting);
        if (options.is_standard() && totals.checksum != kChecksum) {
            std::printf("FAILED: the checksum is not 0x%016llx. %s\n", static_cast<unsigned long long>(kChecksum),
                        ok ? "Jobs and plain code agree, so this build or CPU computes something else than the others."
                           : "See above.");
            ok = false;
        }
        std::fflush(stdout);
        all_jobs += totals.jobs;
        ++options.seed;
        ++options.delay_seed;
    } while (ok && failure_count() == 0 && Clock::now() < until);
    reader.stop();
    ok = check_memory(memory) && ok && failure_count() == 0;
    std::printf("%s: %llu jobs in %.1f s\n", ok ? "passed" : "FAILED", static_cast<unsigned long long>(all_jobs),
                std::chrono::duration<double>(Clock::now() - begin).count());
    return ok;
}

}  // namespace
}  // namespace stress

int main(int argc, char** argv)
{
    stress::Options options;
    if (!stress::parse(argc, argv, options) || options.rounds == 0) {
        std::printf("usage: ge_stress_jobs [--seconds N] [--seed N] [--delay-seed N] [--no-delays]\n"
                    "                      [--first ROUND] [--rounds N] [--workers N]\n");
        return 2;
    }
    if (!ge::os::initialize({.app_name = "jobs stress", .start_profiler = false, .video = false, .gamepads = false})) {
        return 1;
    }
    const bool ok = stress::run(options);
    ge::os::shutdown();
    return ok ? 0 : 1;
}
