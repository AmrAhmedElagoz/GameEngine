// F6.12: what the job system tells about itself: the tracks of its fibers and its jobs' events
// in the profiler, statistics, high-water marks, and the watchdog.
//
// No Tracy here, and no network: a stand-in takes the place of a connected viewer and checks
// what Tracy's viewer does, which ends the recording if a thread leaves a fiber that it never
// entered, or if a zone ends on another track than it began on.

#include <doctest/doctest.h>

#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "Scheduler.h"
#include "ge/base/FiberContext.h"
#include "ge/base/Log.h"
#include "ge/base/Profile.h"
#include "ge/jobs/Jobs.h"
#include "ge/jobs/TaskGraph.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Thread.h"

using ge::u32;
using ge::u64;
using ge::usize;
using ge::jobs::Counter;
using ge::jobs::JobsDesc;
using ge::jobs::JobStack;
using ge::jobs::WorkerStats;
using ge::jobs::detail::current_worker;
using ge::jobs::detail::g_scheduler;

namespace {

struct InstrumentTestJobs {
    explicit InstrumentTestJobs(const JobsDesc& desc)
    {
        REQUIRE(
            ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
        REQUIRE(ge::jobs::initialize(desc));
    }
    ~InstrumentTestJobs()
    {
        ge::jobs::shutdown();
        ge::os::shutdown();
    }
};

// Not wait(): the main thread runs no job meanwhile.
template <class Condition>
void instrument_test_until(const Condition& condition)
{
    while (!condition()) {
        ge::os::this_thread::yield();
    }
}

[[nodiscard, maybe_unused]] bool instrument_test_parked(Counter& counter)
{
    using ge::jobs::detail::CounterAccess;
    const u32 state = CounterAccess::state(counter).load(std::memory_order_acquire);
    return (state & CounterAccess::kHasWaiters) != 0 && (state & CounterAccess::kLocked) == 0;
}

// A job that keeps the thread it is on until told otherwise.
struct InstrumentTestGate {
    std::atomic<u32> thread{0};
    std::atomic<bool> open{false};
    Counter counter;

    void start()
    {
        ge::jobs::run(
            [this] {
                thread = current_worker()->index;
                instrument_test_until([this] { return open.load(); });
            },
            &counter);
        instrument_test_until([this] { return thread != 0; });
    }
    void finish()
    {
        open = true;
        instrument_test_until([this] { return counter.value() == 0; });
    }
};

// Runs fn on a thread that is not one of the scheduler's.
template <class Fn>
class InstrumentTestThread {
public:
    explicit InstrumentTestThread(const Fn& fn) : m_fn(fn)
    {
        REQUIRE(m_thread.create({.entry = [](void* data) { static_cast<InstrumentTestThread*>(data)->m_fn(); },
                                 .user_data = this,
                                 .name = "elsewhere"}));
    }
    ~InstrumentTestThread() { m_thread.join(); }
    InstrumentTestThread(const InstrumentTestThread&) = delete;
    InstrumentTestThread& operator=(const InstrumentTestThread&) = delete;

private:
    Fn m_fn;
    ge::os::Thread m_thread;
};

#if GE_ENABLE_PROFILING

using ge::detail::ProfilerEvent;

// Between its construction and its end, the profiler's markers work, and go here. Needs the job
// system. No thread may start or end meanwhile, because that would call Tracy, which does not
// run.
class InstrumentTestViewer {
public:
    struct Event {
        ProfilerEvent event;
        std::string track;  // a fiber's name, or the thread's id
        std::string name;
        u64 zone;
    };

    InstrumentTestViewer()
    {
        wait_for_workers();
        s_viewer = this;
        m_probe.on_event = &on_event;
        ge::detail::g_profiler_probe = &m_probe;
        ge::detail::g_profiler_state |= ge::detail::kProfilerRunning;
    }
    ~InstrumentTestViewer()
    {
        wait_for_workers();
        ge::detail::g_profiler_state &= static_cast<ge::u8>(~ge::detail::kProfilerRunning);
        ge::detail::g_profiler_probe = nullptr;
        s_viewer = nullptr;
    }
    InstrumentTestViewer(const InstrumentTestViewer&) = delete;
    InstrumentTestViewer& operator=(const InstrumentTestViewer&) = delete;

    // As a viewer that has just started: it knows nothing.
    void connect()
    {
        const std::scoped_lock lock(m_mutex);
        m_fiber_of.clear();
        m_zones_on.clear();
        m_probe.connection = ++s_connections;
    }
    void disconnect()
    {
        wait_for_workers();
        m_probe.connection = 0;
    }

    [[nodiscard]] u32 errors()
    {
        const std::scoped_lock lock(m_mutex);
        return m_errors;
    }
    [[nodiscard]] std::vector<Event> events()
    {
        const std::scoped_lock lock(m_mutex);
        return m_events;
    }
    // The events with this name.
    [[nodiscard]] std::vector<Event> events(ProfilerEvent event, const std::string& name)
    {
        std::vector<Event> found;
        for (const Event& each : events()) {
            if (each.event == event && each.name == name) {
                found.push_back(each);
            }
        }
        return found;
    }

private:
    // Until each has had nothing to do. So they have all started, and have left the jobs whose
    // counters are at 0: a job's zone ends after that.
    static void wait_for_workers()
    {
        u64 missing = (u64{2} << ge::jobs::worker_count()) - 2;
        instrument_test_until([&missing] {
            missing &= ~(g_scheduler.spinning.words[0].load() | g_scheduler.sleeping.words[0].load());
            return missing == 0;
        });
    }

    static void on_event(ProfilerEvent event, const char* name, u64 zone) noexcept
    {
        InstrumentTestViewer& self = *s_viewer;
        const std::scoped_lock lock(self.m_mutex);
        self.take(event, name != nullptr ? name : "", zone);
    }

    void error(const std::string& what)
    {
        ++m_errors;
        MESSAGE(what);
    }

    void take(ProfilerEvent event, const std::string& name, u64 zone)
    {
        const u32 thread = ge::os::this_thread::id();
        std::string& fiber = m_fiber_of[thread];
        const u64 connection = s_connections;
        switch (event) {
        case ProfilerEvent::fiber_enter:
            for (const auto& [other, running] : m_fiber_of) {
                if (other != thread && running == name) {
                    error(name + " is on two threads");
                }
            }
            fiber = name;
            break;
        case ProfilerEvent::fiber_leave:
            if (fiber.empty()) {
                error("a thread leaves a fiber that it did not enter");
            }
            fiber.clear();
            break;
        case ProfilerEvent::zone_begin:
            m_zones_on[track(thread)].push_back(zone);
            m_connection_of[zone] = connection;
            break;
        case ProfilerEvent::zone_end: {
            if (m_connection_of[zone] != connection) {
                break;  // Tracy drops it
            }
            std::vector<u64>& open = m_zones_on[track(thread)];
            if (open.empty() || open.back() != zone) {
                error("a zone ends on " + track(thread) + ", where it did not begin last");
            } else {
                open.pop_back();
            }
            break;
        }
        default: break;
        }
        m_events.push_back({event, track(thread), name, zone});
    }

    [[nodiscard]] std::string track(u32 thread)
    {
        const std::string& fiber = m_fiber_of[thread];
        return fiber.empty() ? std::to_string(thread) : fiber;
    }

    static inline InstrumentTestViewer* s_viewer = nullptr;
    // Over all tests: no two connections have the same number.
    static inline u64 s_connections = 0;

    ge::detail::ProfilerProbe m_probe;
    std::mutex m_mutex;
    u32 m_errors = 0;
    std::map<u32, std::string> m_fiber_of;
    std::map<std::string, std::vector<u64>> m_zones_on;
    std::map<u64, u64> m_connection_of;
    std::vector<Event> m_events;
};

struct InstrumentTestJobEvents {
    InstrumentTestJobEvents() { ge::jobs::set_profiler_job_events(true); }
    ~InstrumentTestJobEvents() { ge::jobs::set_profiler_job_events(false); }
};

// The number that a job event's text has after prefix.
[[nodiscard, maybe_unused]] u64 instrument_test_number(const std::string& text, const char* prefix)
{
    REQUIRE(text.starts_with(prefix));
    return std::stoull(text.substr(std::strlen(prefix)));
}

#endif

}  // namespace

// --- The profiler ------------------------------------------------------------------------------

#if GE_ENABLE_PROFILING

TEST_CASE("profiler: a zone that is open while its job waits ends on the same track, on another thread")
{
    const InstrumentTestJobs jobs({.workers = 2});
    for (const JobStack stack : {JobStack::small, JobStack::large}) {
        for (const bool late : {false, true}) {  // the viewer connects when the job already runs
            CAPTURE(late);
            InstrumentTestViewer viewer;
            if (!late) {
                viewer.connect();
            }
            Counter event;
            event.add();
            Counter done;
            std::atomic<u32> before{0};
            std::atomic<u32> after{0};
            std::atomic<bool> connected{false};
            ge::jobs::run(
                [&] {
                    before = current_worker()->index;
                    instrument_test_until([&] { return connected.load(); });
                    GE_PROFILE_SCOPE_N("across");
                    ge::jobs::wait(event);
                    after = current_worker()->index;
                    GE_PROFILE_SCOPE_N("behind");
                },
                &done, {.stack = stack});
            instrument_test_until([&] { return before != 0; });
            if (late) {
                viewer.connect();
            }
            connected = true;
            instrument_test_until([&] { return instrument_test_parked(event); });

            // It goes on on the other worker.
            InstrumentTestGate gates[2];
            gates[0].start();
            gates[1].start();
            InstrumentTestGate& here = gates[0].thread == before ? gates[0] : gates[1];
            InstrumentTestGate& there = gates[0].thread == before ? gates[1] : gates[0];
            event.done();
            there.finish();
            instrument_test_until([&] { return done.value() == 0; });
            here.finish();

            CHECK(after != 0);
            CHECK(after != before);
            CHECK(viewer.errors() == 0);
            const auto across = viewer.events(ProfilerEvent::zone_begin, "across");
            const auto behind = viewer.events(ProfilerEvent::zone_begin, "behind");
            REQUIRE(across.size() == 1);
            REQUIRE(behind.size() == 1);
            CHECK(across[0].track == behind[0].track);
            CHECK(across[0].track.starts_with(stack == JobStack::small ? "fiber " : "large fiber "));
            viewer.disconnect();
        }
    }
}

TEST_CASE("profiler: a viewer that connects while the main thread waits, and another one after it")
{
    const InstrumentTestJobs jobs({.workers = 2});
    InstrumentTestViewer viewer;
    for (u32 round = 0; round < 4; ++round) {
        if (round % 2 == 0) {  // before the wait: the main thread enters a fiber that this one knows
            viewer.connect();
        }
        GE_PROFILE_SCOPE_N("main before");
        Counter done;
        ge::jobs::run(
            [&] {
                instrument_test_until([] {  // it is idle
                    return ((g_scheduler.spinning.words[0] | g_scheduler.sleeping.words[0]) & 1) != 0;
                });
                viewer.connect();
            },
            &done);
        // Not before a worker has it: the main thread would run it itself, and then it is never
        // on a fiber of its loop.
        instrument_test_until([] { return g_scheduler.workers[0].deques[1].size() == 0; });
        ge::jobs::wait(done);
        GE_PROFILE_SCOPE_N("main after");
        CHECK(viewer.errors() == 0);
    }
    const std::string self = std::to_string(ge::os::this_thread::id());
    for (const auto& event : viewer.events(ProfilerEvent::zone_begin, "main after")) {
        CHECK(event.track == self);
    }
    CHECK(viewer.events(ProfilerEvent::zone_begin, "main after").size() == 4);
}

TEST_CASE("profiler: viewers come and go while jobs of all kinds wait and move")
{
    // Of every kind as many as can wait at once: 24 large ones, all for the mutex.
    const InstrumentTestJobs jobs({.workers = 6, .small_fibers = 128, .large_fibers = 24});
    const InstrumentTestJobEvents job_events;
    InstrumentTestViewer viewer;
    u32 recorded = 0;
    for (u32 round = 0; round < 60; ++round) {
        std::atomic<u32> progress{0};
        Counter all;
        ge::jobs::Mutex mutex;
        const auto work = [&progress, &mutex] {
            GE_PROFILE_SCOPE_N("outer");
            ++progress;
            Counter inner;
            for (u32 i = 0; i < 3; ++i) {
                ge::jobs::run(
                    [&mutex] {
                        GE_PROFILE_SCOPE_N("inner");
                        const ge::jobs::ScopedLock lock(mutex);
                        GE_PROFILE_SCOPE_N("locked");
                        ge::os::this_thread::yield();
                    },
                    &inner, {.stack = i == 1 ? JobStack::large : JobStack::small});
            }
            ge::jobs::wait(inner);
            GE_PROFILE_SCOPE_N("after");
            ge::jobs::parallel_for(8, 1, [](ge::jobs::JobRange) { GE_PROFILE_SCOPE_N("batch"); });
        };
        for (u32 i = 0; i < 24; ++i) {
            if (i % 8 == 7) {
                ge::jobs::run_on_main(work, &all);
            } else {
                ge::jobs::run(work, &all);
            }
        }
        // At another moment in every round. They go only when nothing runs: a real one tells
        // the client which events were for it, and this one cannot.
        instrument_test_until([&] { return progress >= round % 16; });
        viewer.connect();
        ge::jobs::wait(all);
        CHECK(viewer.errors() == 0);
        recorded += static_cast<u32>(viewer.events().size());
        viewer.disconnect();
    }
    CHECK(recorded > 0);

    // No two jobs have the same number.
    std::map<u64, u32> numbers;
    for (const auto& event : viewer.events()) {
        if (event.event == ProfilerEvent::zone_value) {
            ++numbers[event.zone];
        }
    }
    CHECK(numbers.size() > 100);
    for (const auto& [number, count] : numbers) {
        CHECK(count == 1);
    }
}

TEST_CASE("profiler: no viewer, no event; and no job events unless they are on")
{
    const InstrumentTestJobs jobs({.workers = 2});
    InstrumentTestViewer viewer;
    const auto work = [] {
        Counter done;
        ge::jobs::run([] { GE_PROFILE_SCOPE_N("mine"); }, &done);
        ge::jobs::wait(done);
    };
    CHECK_FALSE(ge::profiler_connected());
    work();
    CHECK(viewer.events().empty());

    viewer.connect();
    CHECK(ge::profiler_connected());
    CHECK_FALSE(ge::jobs::profiler_job_events());
    work();
    CHECK(viewer.events(ProfilerEvent::zone_begin, "mine").size() == 1);
    CHECK(viewer.events(ProfilerEvent::zone_begin, "job").empty());
    for (const auto& event : viewer.events()) {
        CHECK(event.event != ProfilerEvent::message);
    }
}

TEST_CASE("profiler: job events name the job that waits, and say which one lets it go on")
{
    const InstrumentTestJobs jobs({.workers = 2});
    const InstrumentTestJobEvents job_events;
    InstrumentTestViewer viewer;
    viewer.connect();

    InstrumentTestGate gate;  // holds the other worker, which could steal the inner job
    gate.start();
    Counter event;
    event.add();
    Counter done;
    ge::jobs::run(
        [&] {
            GE_PROFILE_SCOPE_N("waiting job");
            // It runs this one itself while it waits for it. Then it has its own number again.
            Counter inner;
            ge::jobs::run([] {}, &inner);
            ge::jobs::wait(inner);
            ge::jobs::wait(event);
        },
        &done);
    instrument_test_until([&] { return instrument_test_parked(event); });
    gate.finish();
    ge::jobs::run(
        [&] {
            GE_PROFILE_SCOPE_N("finishing job");
            event.done();  // not the last: that is its own end
        },
        &event);
    instrument_test_until([&] { return done.value() == 0; });
    viewer.disconnect();
    CHECK(viewer.errors() == 0);

    // A job's number comes right after its zone begins, and before anything in it.
    const auto events = viewer.events();
    const auto number_of = [&](const char* zone) {
        const std::string track = viewer.events(ProfilerEvent::zone_begin, zone).at(0).track;
        u64 number = 0;
        for (const auto& each : events) {
            if (each.track == track && each.event == ProfilerEvent::zone_value) {
                number = each.zone;
            }
            if (each.event == ProfilerEvent::zone_begin && each.name == zone) {
                break;
            }
        }
        return number;
    };
    const u64 waiting = number_of("waiting job");
    const u64 finishing = number_of("finishing job");
    CHECK(waiting != 0);
    CHECK(finishing != 0);
    CHECK(waiting != finishing);

    char counter[64];
    std::snprintf(counter, sizeof(counter), "waits for counter 0x%llx",
                  static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(&event)));
    const auto waits = viewer.events(ProfilerEvent::message, counter);
    REQUIRE(waits.size() == 1);
    CHECK(waits[0].track == viewer.events(ProfilerEvent::zone_begin, "waiting job").at(0).track);
    u32 edges = 0;
    u32 queued = 0;
    u64 zone = 0;  // the finishing job's: everything that it lets go on is in it
    for (const auto& each : events) {
        const bool on_finishing = each.track == viewer.events(ProfilerEvent::zone_begin, "finishing job").at(0).track;
        if (on_finishing && each.event == ProfilerEvent::zone_begin && each.name == "job") {
            zone = each.zone;
        } else if (each.event == ProfilerEvent::zone_end && each.zone == zone) {
            zone = 0;
        }
        if (each.event == ProfilerEvent::message && each.name.starts_with("lets job ")) {
            ++edges;
            CHECK(instrument_test_number(each.name, "lets job ") == waiting);
            CHECK(on_finishing);
            CHECK(zone != 0);
        }
        queued += each.event == ProfilerEvent::message && each.name.starts_with("queues 1 for counter ") ? 1 : 0;
    }
    CHECK(edges == 1);
    CHECK(queued == 4);
    CHECK(viewer.events(ProfilerEvent::zone_begin, "job").size() == 4);
}

TEST_CASE("profiler: every stage of a task graph has a zone with its name")
{
    const InstrumentTestJobs jobs({.workers = 2});
    const InstrumentTestJobEvents job_events;
    InstrumentTestViewer viewer;
    viewer.connect();

    ge::jobs::TaskGraph graph;
    const auto input = graph.add_stage("input", {}, [](ge::jobs::FrameInfo) {}, {.on_main = true});
    const auto update = graph.add_stage("update", {input}, [](ge::jobs::FrameInfo) { GE_PROFILE_SCOPE_N("in it"); });
    graph.add_stage("render", {update}, [](ge::jobs::FrameInfo) {}, {.on_main = true});
    for (u64 frame = 1; frame <= 3; ++frame) {
        graph.run_frame(frame);
    }
    CHECK(viewer.errors() == 0);
    for (const char* const name : {"input", "update", "render", "in it"}) {
        CHECK(viewer.events(ProfilerEvent::zone_begin, name).size() == 3);
    }
    CHECK(viewer.events(ProfilerEvent::message, "lets stage \"update\" start").size() == 3);
    // None if the main thread itself comes last.
    CHECK(viewer.events(ProfilerEvent::message, "lets stage \"render\" start").size() <= 3);
}

#endif

// --- Statistics ---------------------------------------------------------------------------

TEST_CASE("statistics: every job counts once, whoever runs it, and not when it goes on")
{
    const InstrumentTestJobs jobs({.workers = 3});
    constexpr u32 kGroups = 50;
    for (u32 round = 0; round < 20; ++round) {
        Counter all;
        for (u32 i = 0; i < kGroups; ++i) {
            const auto group = [] {
                Counter inner;
                ge::jobs::run([] {}, &inner);
                ge::jobs::run([] {}, &inner, {.stack = JobStack::large});
                ge::jobs::run_on_main([] {}, &inner);
                ge::jobs::wait(inner);
            };
            ge::jobs::run(group, &all);
        }
        ge::jobs::wait(all);
    }
    WorkerStats sum;
    for (u32 i = 0; i <= ge::jobs::worker_count(); ++i) {
        const WorkerStats stats = ge::jobs::worker_stats(i);
        sum.jobs += stats.jobs;
    }
#if !defined(GE_BUILD_SHIPPING)
    CHECK(sum.jobs == 20 * kGroups * 4);
#else
    CHECK(sum.jobs == 0);
#endif
}

#if !defined(GE_BUILD_SHIPPING)

TEST_CASE("statistics: a steal, a sleep, and the time without a job")
{
    const InstrumentTestJobs jobs({.workers = 1});
    instrument_test_until([] { return ge::jobs::worker_stats(1).sleeps > 0; });
    ge::os::this_thread::sleep(20'000'000);
    u64 idle_ns = ge::jobs::worker_stats(1).idle_ns;  // it still sleeps
    CHECK(idle_ns >= 19'900'000);
    CHECK(idle_ns < (ge::jobs::detail::now_ns() - g_scheduler.started.ns) * 101 / 100);
    bool went_back = false;
    for (u32 i = 0; i < 2000; ++i) {
        if (i % 20 == 0) {
            ge::jobs::run([] {});
        }
        const u64 now = ge::jobs::worker_stats(1).idle_ns;
        went_back = went_back || now < idle_ns;
        idle_ns = now;
    }
    CHECK_FALSE(went_back);

    InstrumentTestGate gate;  // queued by the main thread, so the worker has to steal it
    gate.start();
    const WorkerStats busy = ge::jobs::worker_stats(1);
    CHECK(busy.jobs == 101);
    CHECK(busy.steals == 101);
    ge::os::this_thread::sleep(20'000'000);
    CHECK(ge::jobs::worker_stats(1).idle_ns == busy.idle_ns);
    gate.finish();
    ge::os::this_thread::sleep(20'000'000);  // added to the rest before the job
    CHECK(ge::jobs::worker_stats(1).idle_ns >= busy.idle_ns + 15'000'000);

    const WorkerStats main = ge::jobs::worker_stats(0);  // it has not waited yet
    CHECK(main.jobs == 0);
    CHECK(main.idle_ns == 0);
}

#endif

TEST_CASE("high-water marks: the most in use at once, in each queue and pool")
{
    const InstrumentTestJobs jobs({.workers = 1, .small_fibers = 40, .large_fibers = 10, .queue_capacity = 100});
    Counter all;
    {
        InstrumentTestGate gate;
        gate.start();
        for (u32 i = 0; i < 5; ++i) {
            ge::jobs::run([] {}, &all);
        }
        for (u32 i = 0; i < 2; ++i) {
            ge::jobs::run_on_main([] {}, &all);
        }
        {
            const InstrumentTestThread elsewhere([&all] {
                for (u32 i = 0; i < 3; ++i) {
                    ge::jobs::run([] {}, &all);
                }
            });
        }
        gate.finish();
    }
    ge::jobs::wait(all);

    Counter event;
    event.add();
    Counter waiting;
    std::atomic<u32> started{0};
    for (u32 i = 0; i < 38; ++i) {
        ge::jobs::run(
            [&] {
                ++started;
                ge::jobs::wait(event);
            },
            &waiting, {.stack = i < 30 ? JobStack::small : JobStack::large});
    }
    instrument_test_until([&] { return started == 38; });
    event.done();
    ge::jobs::wait(waiting);

    const ge::jobs::HighWaterMarks marks = ge::jobs::high_water_marks();
    CHECK(marks.worker_queue.capacity == 128);
    CHECK(marks.injection_queue.capacity == 128);
    CHECK(marks.main_queue.capacity == 128);
    CHECK(marks.small_fibers.capacity == 40);
    CHECK(marks.large_fibers.capacity == 10);
#if !defined(GE_BUILD_SHIPPING)
    CHECK(marks.worker_queue.peak >= 5);
    CHECK(marks.worker_queue.peak <= 38);
    CHECK(marks.injection_queue.peak == 3);
    CHECK(marks.main_queue.peak == 2);
    // The two threads have up to 10 small and 2 large ones of their own beside these.
    CHECK(marks.small_fibers.peak >= 20);
    CHECK(marks.small_fibers.peak <= 30);
    CHECK(marks.large_fibers.peak >= 6);
    CHECK(marks.large_fibers.peak <= 8);
#else
    CHECK(marks.worker_queue.peak == 0);
    CHECK(marks.injection_queue.peak == 0);
    CHECK(marks.main_queue.peak == 0);
    CHECK(marks.small_fibers.peak == 0);
    CHECK(marks.large_fibers.peak == 0);
#endif
}

// --- Watchdog -----------------------------------------------------------------------------

#if GE_ENABLE_ASSERTS

namespace {

constexpr u64 kInstrumentTestLook = 1'000'000;
// Long enough for the watchdog to warn several times over.
constexpr u64 kInstrumentTestLong = 60'000'000;

// Looks every millisecond instead of every second.
struct InstrumentTestWatchdog {
    explicit InstrumentTestWatchdog(u64 interval_ns) : normal(g_scheduler.watchdog.interval_ns)
    {
        g_scheduler.watchdog.interval_ns = interval_ns;
    }
    ~InstrumentTestWatchdog() { g_scheduler.watchdog.interval_ns = normal; }
    u64 normal;
};

// The warnings of the category jobs.
class InstrumentTestLog {
public:
    InstrumentTestLog()
    {
        m_sink.write = [](void* user, const ge::LogRecord& record, const char* line, usize length) noexcept {
            if (record.level == ge::LogLevel::warning) {
                auto& self = *static_cast<InstrumentTestLog*>(user);
                const std::scoped_lock lock(self.m_mutex);
                self.m_text.append(line, length);
            }
        };
        m_sink.user = this;
        REQUIRE(ge::add_log_sink(m_sink));
    }
    ~InstrumentTestLog() { ge::remove_log_sink(m_sink); }
    InstrumentTestLog(const InstrumentTestLog&) = delete;
    InstrumentTestLog& operator=(const InstrumentTestLog&) = delete;

    [[nodiscard]] std::string text()
    {
        ge::flush_log();
        const std::scoped_lock lock(m_mutex);
        return m_text;
    }

private:
    ge::LogSink m_sink;
    std::mutex m_mutex;
    std::string m_text;
};

[[nodiscard]] u32 instrument_test_warnings()
{
    return g_scheduler.watchdog.warnings.load(std::memory_order_acquire);
}

GE_NOINLINE void instrument_test_stuck_job(Counter& never)
{
    ge::jobs::wait(never);
    GE_COMPILER_BARRIER();  // not a tail call: the watchdog names this function
}

}  // namespace

TEST_CASE("watchdog: when nobody can go on, it says once who waits, and where")
{
    const InstrumentTestWatchdog watchdog(kInstrumentTestLook);
    InstrumentTestLog log;
    const InstrumentTestJobs jobs({.workers = 3});
    {
        Counter event;
        event.add();
        Counter some;
        std::atomic<u32> started{0};
        for (u32 i = 0; i < 20; ++i) {
            ge::jobs::run(
                [&] {
                    ++started;
                    ge::jobs::wait(event);
                },
                &some);
        }
        instrument_test_until([&] { return started == 20; });
        event.done();
        ge::jobs::wait(some);
    }
    for (u32 round = 1; round <= 2; ++round) {  // again after the first time
        Counter never;
        never.add();
        Counter job;
        ge::jobs::run([&never] { instrument_test_stuck_job(never); }, &job);
        // On a worker: the main thread could run it inside its own wait().
        instrument_test_until([&never] { return instrument_test_parked(never); });
        const InstrumentTestThread rescuer([&] {
            instrument_test_until([&] { return instrument_test_warnings() == round; });
            ge::os::this_thread::sleep(kInstrumentTestLong);
            CHECK(instrument_test_warnings() == round);
            never.done();
        });
        ge::jobs::wait(job);
    }
    const std::string text = log.text();
    CHECK(text.find("no job runs, and the main thread has waited") != std::string::npos);
    CHECK(text.find("the main thread waits for counter 0x") != std::string::npos);
    // Only who waits now, and not the jobs that waited earlier.
    usize fibers = 0;
    for (usize at = text.find("  fiber "); at != std::string::npos; at = text.find("  fiber ", at + 1)) {
        ++fibers;
    }
    CHECK(fibers == 2);
    CHECK_MESSAGE(text.find("instrument_test_stuck_job") != std::string::npos, text);
}

TEST_CASE("watchdog: a long job, or a main thread that is busy itself, is no deadlock")
{
    const InstrumentTestWatchdog watchdog(kInstrumentTestLook);
    const InstrumentTestJobs jobs({.workers = 2});
    SUBCASE("a long job")
    {
        // Worker 1 is the one that looks, so the job has to be on worker 2.
        InstrumentTestGate gates[2];
        gates[0].start();
        gates[1].start();
        InstrumentTestGate& first = gates[0].thread == 1 ? gates[0] : gates[1];
        InstrumentTestGate& second = gates[0].thread == 1 ? gates[1] : gates[0];
        first.finish();
        const InstrumentTestThread timer([&] {
            ge::os::this_thread::sleep(kInstrumentTestLong);
            second.open = true;
        });
        ge::jobs::wait(second.counter);
    }
    SUBCASE("the main thread's own code")
    {
        Counter event;
        event.add();
        Counter job;
        ge::jobs::run([&event] { ge::jobs::wait(event); }, &job);
        instrument_test_until([&] { return instrument_test_parked(event); });
        ge::os::this_thread::sleep(kInstrumentTestLong);  // as in a dragged window's loop
        event.done();
        ge::jobs::wait(job);
    }
    SUBCASE("short waits for something outside, one after the other")
    {
        u64 longest = 0;
        u64 began = ge::jobs::detail::now_ns();
        for (const u64 end = began + kInstrumentTestLong; began < end;) {
            Counter event;
            event.add();
            const InstrumentTestThread device([&event] {
                ge::os::this_thread::sleep(kInstrumentTestLook / 2);
                event.done();
            });
            ge::jobs::wait(event);
            const u64 now = ge::jobs::detail::now_ns();
            longest = now - began > longest ? now - began : longest;
            began = now;
        }
        if (longest >= kInstrumentTestLook * ge::jobs::detail::kWatchdogLooks) {
            return;  // not short: another program had the CPU, and the watchdog may be right
        }
    }
    CHECK(instrument_test_warnings() == 0);
}

#endif
