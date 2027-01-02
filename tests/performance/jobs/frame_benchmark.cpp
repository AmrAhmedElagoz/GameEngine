// R35, plan 4 (frame rates): the same frame at 30, 60, 120, 144 and 240 FPS and without a limit.
//
// A frame as a game has it, as a TaskGraph: input on the main thread, then physics, animation and
// AI side by side, then render prep, each of those with parallel_for(). The work is fixed
// arithmetic, so a frame that takes longer at one rate than at another shows the OS, the CPU and
// the job system, not the game. The heavier frame has three times the parallel work.
//
//   median, 99 %   the time of run_frame(): half of the frames, and 99 of 100, took no longer
//   over           frames whose work took longer than the time between two frames
//   arithmetic     10'000 steps of the arithmetic, the average over a frame's batches, at the
//                  median. It waits for nothing and touches no memory, so it shows the clock: the
//                  OS lowers it when the cores are idle between frames. On a hybrid CPU also which
//                  cores ran the batches
//   CPU            of the whole machine, all threads, with the pacer's spinning
//
// No budget yet: first numbers from both OSes. They depend on the governor or the power mode, which
// is therefore in the title, and on the number of CPUs: with few, the heavier frame does not fit
// into the time of the high rates, and then those show the same as no limit.
//
// Two rounds, the second in the opposite order, because a run without a limit heats the CPU for
// the one after it. Before it counts, each rate runs for a while, for the clock to settle.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <immintrin.h>

#include "ge/base/Allocator.h"
#include "ge/base/Log.h"
#include "ge/base/Types.h"
#include "ge/bench/Bench.h"
#include "ge/jobs/Jobs.h"
#include "ge/jobs/TaskGraph.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/SystemInfo.h"
#include "ge/os/Thread.h"

#include "CpuTime.h"

#if defined(__linux__)
#    include <dirent.h>
#endif

using ge::f64;
using ge::u32;
using ge::u64;
using ge::usize;
using ge::bench::cpu_time;
using ge::bench::CpuTime;
using ge::jobs::FrameInfo;
using ge::jobs::JobRange;
using ge::jobs::StageId;
using ge::jobs::TaskGraph;

namespace {

u64 now_ns() noexcept
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

// --- The power mode ----------------------------------------------------------------------------

#if defined(_WIN32)

// What Windows makes of the power plan, the slider in the settings and battery saver together.
// Looked up at run time, because it needs Windows 10 1809, and Wine does not have it.
std::string power_mode()
{
    static std::atomic<int> s_mode{-1};
    using Callback = void(WINAPI*)(int mode, void* context);
    using Register = HRESULT(WINAPI*)(ULONG version, Callback callback, void* context, void** handle);
    const HMODULE library = LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto address = library != nullptr ? GetProcAddress(library, "PowerRegisterForEffectivePowerModeNotifications")
                                            : nullptr;
    if (address != nullptr) {
        // Calls back at once with the mode of now, maybe on another thread.
        void* handle = nullptr;
        const auto add = reinterpret_cast<Register>(reinterpret_cast<void*>(address));
        if (SUCCEEDED(add(1, [](int mode, void*) { s_mode.store(mode); }, nullptr, &handle))) {
            for (u32 i = 0; i < 100 && s_mode.load() < 0; ++i) {
                ge::os::this_thread::sleep(10'000'000);
            }
        }
    }
    constexpr const char* kNames[] = {"battery saver", "better battery", "balanced", "high performance",
                                      "best performance"};
    const int mode = s_mode.load();
    std::string text = std::string("power mode ")
        + (mode >= 0 && mode < static_cast<int>(std::size(kNames)) ? kNames[mode] : "unknown");
    SYSTEM_POWER_STATUS status = {};
    if (GetSystemPowerStatus(&status) != 0 && status.ACLineStatus <= 1) {
        text += status.ACLineStatus == 1 ? ", mains" : ", battery";
    }
    return text;
}

#else

// The first line of a file in /sys; "" if there is none.
std::string read_line(const std::string& path)
{
    std::FILE* file = std::fopen(path.c_str(), "r");
    if (file == nullptr) {
        return "";
    }
    char line[128] = {};
    const bool read = std::fgets(line, sizeof(line), file) != nullptr;
    std::fclose(file);
    std::string text = read ? line : "";
    while (!text.empty() && text.back() == '\n') {
        text.pop_back();
    }
    return text;
}

std::string power_mode()
{
    const std::string cpufreq = "/sys/devices/system/cpu/cpu0/cpufreq/";
    const std::string governor = read_line(cpufreq + "scaling_governor");
    std::string text = "governor " + (governor.empty() ? "unknown" : governor);
    if (const std::string preference = read_line(cpufreq + "energy_performance_preference"); !preference.empty()) {
        text += ", " + preference;
    }
    bool has_mains = false;
    bool on_mains = false;
    if (DIR* supplies = opendir("/sys/class/power_supply"); supplies != nullptr) {
        while (const dirent* entry = readdir(supplies)) {
            const std::string supply = std::string("/sys/class/power_supply/") + entry->d_name;
            if (read_line(supply + "/type") == "Mains") {
                has_mains = true;
                on_mains |= read_line(supply + "/online") == "1";
            }
        }
        closedir(supplies);
    }
    if (has_mains) {
        text += on_mains ? ", mains" : ", battery";
    }
    return text;
}

#endif

// --- The pacer ---------------------------------------------------------------------------------
// As os::FramePacer will do it (F5.9, ge/os/Time.h), which then replaces this one: sleeps, spins
// for the last part, and frames are due at fixed times.

class Pacer {
public:
    explicit Pacer(u64 interval_ns) noexcept : m_interval_ns(interval_ns), m_due_ns(now_ns())
    {
#if defined(_WIN32)
        // os::this_thread::sleep() ends with a timer tick, up to 15.6 ms late.
        constexpr DWORD kHighResolution = 0x00000002;  // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, Windows 10 1803
        m_timer = CreateWaitableTimerExW(nullptr, nullptr, kHighResolution, TIMER_ALL_ACCESS);
#endif
    }
    ~Pacer()
    {
#if defined(_WIN32)
        if (m_timer != nullptr) {
            CloseHandle(m_timer);
        }
#endif
    }
    Pacer(const Pacer&) = delete;
    Pacer& operator=(const Pacer&) = delete;

    // Until the next frame is due.
    void wait() noexcept
    {
        if (m_interval_ns == 0) {
            return;
        }
        m_due_ns += m_interval_ns;
        const u64 now = now_ns();
        if (now >= m_due_ns + m_interval_ns) {
            m_due_ns = now;  // late by more than a frame: starts again from now
            return;
        }
        if (now + kSpinNs < m_due_ns) {
            sleep(m_due_ns - kSpinNs - now);
        }
        while (now_ns() < m_due_ns) {
            _mm_pause();
        }
    }

private:
    void sleep(u64 duration_ns) const noexcept
    {
#if defined(_WIN32)
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>(duration_ns / 100);
        if (m_timer != nullptr && SetWaitableTimer(m_timer, &due, 0, nullptr, nullptr, FALSE) != 0) {
            WaitForSingleObject(m_timer, INFINITE);
        }
#else
        ge::os::this_thread::sleep(duration_ns);
#endif
    }

    // How late the OS may wake a thread: on Windows up to half a millisecond, plus the wake.
#if defined(_WIN32)
    static constexpr u64 kSpinNs = 1'000'000;
    HANDLE m_timer = nullptr;
#else
    static constexpr u64 kSpinNs = 300'000;
#endif
    u64 m_interval_ns;
    u64 m_due_ns;
};

// --- The frame ---------------------------------------------------------------------------------

enum StageIndex : u32 {
    kInput,
    kPhysics,
    kAnimation,
    kAi,
    kRenderPrep,
    kStageCount,
};
constexpr u32 kHeavier = 3;
constexpr u32 kMaxBatches = 256 * kHeavier;
constexpr u32 kStepsPerBatch = 10'000;

struct Load {
    const char* name;
    u32 batches[kStageCount];
};
constexpr Load kLoads[] = {
    {"light", {6, 256, 128, 128, 128}},
    {"heavier", {6, 256 * kHeavier, 128 * kHeavier, 128 * kHeavier, 128 * kHeavier}},
};

struct Batch {
    u64 result = 0;
    u64 ns = 0;
};

class Game {
public:
    Game(const Load& load, u32 steps) noexcept : m_load(load), m_steps(steps)
    {
        // Once: the graph only refers to the game.
        const StageId input = m_graph.add_stage("input", {},
                                                [this](FrameInfo) {
                                                    for (u32 i = 0; i < m_load.batches[kInput]; ++i) {
                                                        run_batch(kInput, i);
                                                    }
                                                },
                                                {.on_main = true});
        const auto add = [this](const char* name, StageIndex stage, std::initializer_list<StageId> after) {
            return m_graph.add_stage(name, after, [this, stage](FrameInfo) {
                ge::jobs::parallel_for(m_load.batches[stage], 1,
                                       [this, stage](JobRange range) { run_batch(stage, range.batch); });
            });
        };
        const StageId physics = add("physics", kPhysics, {input});
        const StageId animation = add("animation", kAnimation, {input});
        const StageId ai = add("ai", kAi, {input});
        add("render prep", kRenderPrep, {physics, animation, ai});

        for (u32 stage = 0; stage < kStageCount; ++stage) {
            for (u32 i = 0; i < m_load.batches[stage]; ++i) {
                m_expected += arithmetic(stage, i);
                ++m_batch_count;
            }
        }
    }

    void run_frame() noexcept { m_graph.run_frame(ge::advance_frame()); }

    // Outside the measured time: what the batches of the last frame took on average, and whether
    // each of them ran once.
    f64 end_frame(bool& wrong) noexcept
    {
        u64 sum = 0;
        u64 ns = 0;
        for (u32 stage = 0; stage < kStageCount; ++stage) {
            for (u32 i = 0; i < m_load.batches[stage]; ++i) {
                sum += m_batches[stage][i].result;
                ns += m_batches[stage][i].ns;
                m_batches[stage][i] = {};
            }
        }
        wrong |= sum != m_expected;
        return static_cast<f64>(ns) / m_batch_count;
    }

private:
    // Integer steps that each need the one before, as in scaling_benchmark.cpp: an SMT sibling
    // hardly slows them down.
    [[nodiscard]] u64 arithmetic(u32 stage, u32 batch) const noexcept
    {
        u64 value = stage * kMaxBatches + batch + 1;
        for (u32 step = 0; step < m_steps; ++step) {
            value = (value ^ (value >> 29)) * 6364136223846793005U;
        }
        return value;
    }
    void run_batch(u32 stage, u32 batch) noexcept
    {
        const u64 start = now_ns();
        const u64 result = arithmetic(stage, batch);
        m_batches[stage][batch] = {.result = result, .ns = now_ns() - start};
    }

    const Load& m_load;
    u32 m_steps;
    u32 m_batch_count = 0;
    u64 m_expected = 0;
    TaskGraph m_graph;
    Batch m_batches[kStageCount][kMaxBatches];
};

// --- Measuring ---------------------------------------------------------------------------------

constexpr u32 kRates[] = {30, 60, 120, 144, 240, 0};  // 0: no limit

struct Samples {
    std::vector<f64> work_ms;
    std::vector<f64> arithmetic_us;
    u64 cpu_used = 0;
    u64 cpu_time = 0;
};

struct Durations {
    u64 warm_up_ns;
    u64 measure_ns;  // at least, and at least
    u32 frames;
};

// The value that this part of them does not exceed.
f64 percentile(std::vector<f64>& values, u32 percent)
{
    std::sort(values.begin(), values.end());
    return values[(values.size() * percent + 99) / 100 - 1];
}

void measure(Game& game, u32 rate, const Durations& durations, Samples& out, bool& wrong)
{
    const u64 warm_until = now_ns() + durations.warm_up_ns;
    Pacer pacer(rate != 0 ? 1'000'000'000 / rate : 0);
    CpuTime before;
    u64 begin = 0;  // 0: still warming up
    u32 frames = 0;
    for (;;) {
        pacer.wait();
        const u64 start = now_ns();
        // Begins and ends with the start of a frame, so the CPU time is that of whole frames.
        if (begin == 0 && start >= warm_until) {
            begin = start;
            before = cpu_time();
        } else if (begin != 0 && frames >= durations.frames && start - begin >= durations.measure_ns) {
            break;
        }
        game.run_frame();
        const u64 work = now_ns() - start;
        const f64 batch_ns = game.end_frame(wrong);
        if (begin != 0) {
            out.work_ms.push_back(static_cast<f64>(work) / 1e6);
            out.arithmetic_us.push_back(batch_ns / 1e3);
            ++frames;
        }
    }
    const CpuTime after = cpu_time();
    out.cpu_used += after.used - before.used;
    out.cpu_time += after.now - before.now;
}

void report(ge::bench::Session& session, const Load& load, u32 rate, Samples& samples)
{
    char rate_name[16] = "no limit";
    if (rate != 0) {
        std::snprintf(rate_name, sizeof(rate_name), "%u FPS", rate);
    }
    const auto record = [&](const char* what, f64 value, const char* unit) {
        char name[64];
        std::snprintf(name, sizeof(name), "%s, %s, %s", load.name, rate_name, what);
        session.record(name, value, unit);
    };
    const f64 median = percentile(samples.work_ms, 50);
    const f64 high = percentile(samples.work_ms, 99);
    const f64 arithmetic = percentile(samples.arithmetic_us, 50);
    std::printf("  %-8s %-9s %6zu   %7.2f ms %7.2f ms", load.name, rate_name, samples.work_ms.size(), median, high);
    record("median", median, "ms");
    record("99 %", high, "ms");
    if (rate != 0) {
        const auto over = std::count_if(samples.work_ms.begin(), samples.work_ms.end(),
                                        [rate](f64 ms) { return ms > 1000.0 / rate; });
        const f64 percent = 100.0 * static_cast<f64>(over) / static_cast<f64>(samples.work_ms.size());
        std::printf("   %6.1f %%", percent);
        record("over", percent, "% of the frames");
    } else {
        std::printf("          ");
    }
    std::printf("   %6.1f us", arithmetic);
    record("arithmetic", arithmetic, "us");
    if (samples.cpu_used != 0) {  // 0 under Wine
        const f64 cpu = 100.0 * static_cast<f64>(samples.cpu_used) / static_cast<f64>(samples.cpu_time)
            / ge::os::cpu_topology().usable_count;
        std::printf("   %5.1f %%", cpu);
        record("CPU", cpu, "% of the machine");
    }
    std::printf("\n");
}

}  // namespace

int main(int argc, char** argv)
{
    const std::string title = "the same frame at six rates (" + power_mode() + ")";
    ge::bench::Session session(argc, argv, {.name = "jobs_frame", .title = title.c_str(), .pin = ge::bench::Pin::none});
    if (!ge::os::initialize(
            {.app_name = "bench", .start_profiler = !session.quick(), .video = false, .gamepads = false})) {
        std::fputs("cannot start os\n", stderr);
        return 1;
    }
    ge::set_log_console_enabled(false);
    if (!ge::jobs::initialize()) {
        std::fputs("cannot start the job system\n", stderr);
        return 1;
    }

    const Durations durations = {.warm_up_ns = session.pick(u64{500'000'000}, u64{0}),
                                 .measure_ns = session.pick(u64{1'500'000'000}, u64{0}),
                                 .frames = session.pick(100U, 2U)};
    const u32 rounds = session.pick(2U, 1U);
    const u32 steps = session.pick(kStepsPerBatch, 100U);
    bool wrong = false;
    std::printf("  %u workers; the times are a frame's work\n", ge::jobs::worker_count());
    std::printf("  %-8s %-9s %6s   %10s %10s   %8s   %9s   %7s\n", "frame", "rate", "frames", "median", "99 %", "over",
                "arithmetic", "CPU");
    for (const Load& load : kLoads) {
        const auto game = std::make_unique<Game>(load, steps);
        Samples samples[std::size(kRates)];
        for (u32 round = 0; round < rounds; ++round) {
            for (usize i = 0; i < std::size(kRates); ++i) {
                const usize at = round % 2 == 0 ? i : std::size(kRates) - 1 - i;
                measure(*game, kRates[at], durations, samples[at], wrong);
            }
        }
        for (usize i = 0; i < std::size(kRates) && !session.quick(); ++i) {
            report(session, load, kRates[i], samples[i]);
        }
        std::fflush(stdout);
    }

    ge::jobs::shutdown();
    ge::os::shutdown();
    if (wrong) {
        std::fputs("FAILED: a batch of a frame did not run, or ran twice\n", stderr);
        return 1;
    }
    return 0;
}
