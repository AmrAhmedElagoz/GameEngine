// F6.8: every job has its own memory tag, log prefix and message order, which stay with it
// when it waits and goes on on another thread, and gets everything else of the context from
// the thread it is on.

#include <doctest/doctest.h>

#include <atomic>
#include <cstring>
#include <new>

#include "Scheduler.h"
#include "ge/base/Allocator.h"
#include "ge/base/FiberContext.h"
#include "ge/base/Log.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Profile.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Thread.h"
#include "ge/test/DeathTest.h"

GE_DECLARE_LOG_CATEGORY(context_test);
GE_DEFINE_LOG_CATEGORY(context_test, info);

using ge::FiberContext;
using ge::LogPrefixScope;
using ge::MemoryTag;
using ge::MemoryTagScope;
using ge::u32;
using ge::u64;
using ge::usize;
using ge::jobs::Counter;
using ge::jobs::JobsDesc;
using ge::jobs::JobStack;
using ge::jobs::detail::current_worker;
using ge::jobs::detail::g_scheduler;

namespace {

struct ContextTestJobs {
    explicit ContextTestJobs(const JobsDesc& desc)
    {
        REQUIRE(
            ge::os::initialize({.app_name = "jobs test", .start_profiler = false, .video = false, .gamepads = false}));
        REQUIRE(ge::jobs::initialize(desc));
    }
    ~ContextTestJobs()
    {
        ge::jobs::shutdown();
        ge::os::shutdown();
    }
};

// Not wait(): the main thread runs no job meanwhile.
template <class Condition>
void context_test_until(const Condition& condition)
{
    while (!condition()) {
        ge::os::this_thread::yield();
    }
}

// A job that keeps the thread it is on until told otherwise.
struct ContextTestGate {
    std::atomic<u32> thread{0};
    std::atomic<bool> open{false};
    Counter counter;

    void start()
    {
        ge::jobs::run(
            [this] {
                thread = current_worker()->index;
                context_test_until([this] { return open.load(); });
            },
            &counter);
        context_test_until([this] { return thread != 0; });
    }
    void finish()
    {
        open = true;
        context_test_until([this] { return counter.value() == 0; });
    }
};

// Has the job that waits for event go on on the other one of two workers. from: the one
// that it was on.
void context_test_resume_elsewhere(Counter& event, u32 from, const Counter& job)
{
    ContextTestGate gates[2];
    gates[0].start();
    gates[1].start();
    ContextTestGate& here = gates[0].thread == from ? gates[0] : gates[1];
    ContextTestGate& there = gates[0].thread == from ? gates[1] : gates[0];
    event.done();
    there.finish();
    context_test_until([&] { return job.value() == 0; });
    here.finish();
}

[[nodiscard]] bool context_test_parked(Counter& counter)
{
    using ge::jobs::detail::CounterAccess;
    const u32 state = CounterAccess::state(counter).load(std::memory_order_acquire);
    return (state & CounterAccess::kHasWaiters) != 0 && (state & CounterAccess::kLocked) == 0;
}

[[nodiscard]] MemoryTag context_test_tag()
{
    return static_cast<MemoryTag>(ge::current_memory_tag());
}

[[nodiscard]] const char* context_test_prefix()
{
    return ge::current_fiber_context()->log.prefix;
}

[[nodiscard]] bool context_test_clean()
{
    return context_test_tag() == MemoryTag::unknown && context_test_prefix() == nullptr;
}

// What a fiber has of the thread it runs on.
[[nodiscard]] bool context_test_of_this_thread()
{
    const FiberContext& context = *ge::current_fiber_context();
    const ge::jobs::detail::Worker& worker = *current_worker();
    const FiberContext& own = *worker.thread_context;
    return &context != &own && context.memory_counters == own.memory_counters && context.memory_counters != nullptr
        && context.frame_arena == own.frame_arena && context.frame_arena != nullptr && own.job_worker == &worker;
}

// Without the pointer going somewhere, the compiler may leave the allocation out.
void* volatile g_context_test_escape = nullptr;

[[nodiscard]] void* context_test_allocate()
{
    void* const memory = ::operator new(8);
    g_context_test_escape = memory;
    return memory;
}

struct ContextTestMessages {
    std::atomic<u32> count{0};
    char text[64][48] = {};
    u64 stamps[64] = {};

    ContextTestMessages()
    {
        m_sink.write = [](void* user, const ge::LogRecord& record, const char*, usize) noexcept {
            auto& self = *static_cast<ContextTestMessages*>(user);
            if (std::strcmp(record.category, "context_test") == 0 && self.count < 64) {
                const usize most = sizeof(self.text[0]) - 1;
                std::memcpy(self.text[self.count], record.text, record.text_length < most ? record.text_length : most);
                self.stamps[self.count] = record.sequence;
                ++self.count;
            }
        };
        m_sink.user = this;
        REQUIRE(ge::add_log_sink(m_sink));
    }
    ~ContextTestMessages() { ge::remove_log_sink(m_sink); }
    void clear()
    {
        std::memset(text, 0, sizeof(text));
        count = 0;
    }
    ContextTestMessages(const ContextTestMessages&) = delete;
    ContextTestMessages& operator=(const ContextTestMessages&) = delete;

private:
    ge::LogSink m_sink;
};

}  // namespace

TEST_CASE("context: a job takes its tag, prefix and message order to another thread, and finds that thread's rest")
{
    const ContextTestJobs jobs({.workers = 2});
    ContextTestMessages messages;
    for (const JobStack stack : {JobStack::small, JobStack::large}) {
        CAPTURE(static_cast<u32>(stack));
        messages.clear();
        Counter event;
        event.add();
        Counter all;
        std::atomic<u32> from{0};
        u32 to = 0;
        bool before = false;
        bool same_context = false;
        bool kept = false;
        bool of_new_thread = false;
        bool frame_memory = false;
        bool closed = false;
        ge::i64 counted = 0;
        const auto body = [&] {
            before = context_test_clean() && context_test_of_this_thread();
            const FiberContext* const context = ge::current_fiber_context();
            {
                GE_PROFILE_SCOPE;  // the profiler is off here. With it: instrument_test.cpp
                const MemoryTagScope outer(MemoryTag::strings);
                const LogPrefixScope prefix("job");
                const MemoryTagScope inner(MemoryTag::containers);
                const ge::i64 blocks = ge::memory_tag_stats(MemoryTag::containers).blocks;
                void* const first = context_test_allocate();
                auto* const frame_block = static_cast<u64*>(ge::detail::frame_allocate(64, 16));
                *frame_block = 7;
                GE_LOG(context_test, info, "before");
                from = current_worker()->index;
                ge::jobs::wait(event);
                to = current_worker()->index;
                GE_LOG(context_test, info, "after");
                same_context = ge::current_fiber_context() == context;
                kept = context_test_tag() == MemoryTag::containers && std::strcmp(context_test_prefix(), "job") == 0;
                of_new_thread = context_test_of_this_thread();
                void* const second = context_test_allocate();
                counted = ge::memory_tag_stats(MemoryTag::containers).blocks - blocks;
                ::operator delete(first);
                ::operator delete(second);
                // Not the newest block of this thread's arena (D7).
                auto* const next = static_cast<u64*>(ge::detail::frame_allocate(64, 16));
                *next = 8;
                const auto& arena = *current_worker()->frame_arena;
                frame_memory = arena.last == reinterpret_cast<char*>(next) && *frame_block == 7;
            }
            closed = context_test_clean();
        };
        ge::jobs::run([&body] { body(); }, &all, {.stack = stack});
        context_test_until([&] { return context_test_parked(event); });
        context_test_resume_elsewhere(event, from, all);
        CHECK(from != to);
        CHECK(before);
        CHECK(same_context);
        CHECK(kept);
        CHECK(of_new_thread);
#if GE_MEMORY_DETAIL && GE_REPLACE_NEW_DELETE
        CHECK(counted == 2);
#endif
#if !GE_ASAN
        CHECK(frame_memory);
#endif
        CHECK(closed);
        ge::flush_log();
        REQUIRE(messages.count == 2);
        CHECK(std::strcmp(messages.text[0], "[job] before") == 0);
        CHECK(std::strcmp(messages.text[1], "[job] after") == 0);
        CHECK(messages.stamps[0] < messages.stamps[1]);
    }
}

TEST_CASE("context: the thread that a waiting job leaves has nothing of it")
{
    const ContextTestJobs jobs({.workers = 1});
    Counter event;
    event.add();
    Counter all;
    bool kept[2] = {};
    for (u32 i = 0; i < 2; ++i) {
        ge::jobs::run(
            [&, i] {
                const MemoryTagScope tag(i == 0 ? MemoryTag::strings : MemoryTag::containers);
                const LogPrefixScope prefix(i == 0 ? "first" : "second");
                ge::jobs::wait(event);
                kept[i] = context_test_tag() == (i == 0 ? MemoryTag::strings : MemoryTag::containers)
                    && std::strcmp(context_test_prefix(), i == 0 ? "first" : "second") == 0;
            },
            &all);
    }
    u32 clean = 0;
    for (const JobStack stack : {JobStack::small, JobStack::large}) {
        ge::jobs::run([&clean] { clean += context_test_clean() && context_test_of_this_thread() ? 1 : 0; }, &all,
                      {.stack = stack});
    }
    context_test_until([&] { return all.value() == 2; });
    CHECK(clean == 2);
    event.done();
    context_test_until([&] { return all.value() == 0; });
    CHECK(kept[0]);
    CHECK(kept[1]);
}

TEST_CASE("context: a job that runs inline in wait() starts clean, and the waiter gets its own back")
{
    const ContextTestJobs jobs({.workers = 1});
    Counter event;
    event.add();
    Counter all;
    u32 inline_jobs = 0;
    u32 clean = 0;
    bool kept = false;
    bool moved_on = false;
    ge::jobs::run(
        [&] {
            const MemoryTagScope tag(MemoryTag::strings);
            const LogPrefixScope prefix("waiter");
            const FiberContext* const context = ge::current_fiber_context();
            Counter mine;
            for (u32 i = 0; i < 3; ++i) {
                ge::jobs::run(
                    [&, context, i] {
                        inline_jobs += ge::current_fiber_context() == context ? 1 : 0;
                        clean += context_test_clean() ? 1 : 0;
                        const MemoryTagScope own(MemoryTag::containers);
                        const LogPrefixScope own_prefix("inline");
                        if (i == 1) {
                            ge::jobs::wait(event);  // parks the waiter with it
                            moved_on = context_test_tag() == MemoryTag::containers;
                        }
                    },
                    &mine);
            }
            ge::jobs::wait(mine);
            kept = context_test_tag() == MemoryTag::strings && std::strcmp(context_test_prefix(), "waiter") == 0;
        },
        &all);
    context_test_until([&] { return context_test_parked(event); });
    event.done();
    context_test_until([&] { return all.value() == 0; });
    CHECK(inline_jobs >= 2);  // the third may have run while the waiter was parked
    CHECK(clean == 3);
    CHECK(moved_on);
    CHECK(kept);
}

TEST_CASE("context: the main thread keeps its own, and its jobs start clean")
{
    const ContextTestJobs jobs({.workers = 1});
    const FiberContext* const own = ge::current_fiber_context();
    const MemoryTagScope tag(MemoryTag::strings);
    const LogPrefixScope prefix("main");
    const auto intact = [&] {
        return ge::current_fiber_context() == own && context_test_tag() == MemoryTag::strings
            && std::strcmp(context_test_prefix(), "main") == 0;
    };
    ContextTestGate gate;  // so that this thread runs them all
    gate.start();
    u32 clean = 0;
    const auto job = [&clean] { clean += context_test_clean() && current_worker()->index == 0 ? 1 : 0; };
    Counter all;
    ge::jobs::run(job, &all);  // inline, on this thread's own stack and context
    ge::jobs::wait(all);
    CHECK(clean == 1);
    CHECK(intact());
    Counter other;
    ge::jobs::run(job, &other);
    ge::jobs::run(job, &all, {.stack = JobStack::large});
    ge::jobs::run_on_main(job, &all);
    ge::jobs::wait(all);  // on fibers
    CHECK(intact());
    ge::jobs::run_on_main(job, &other);
    ge::jobs::run_main_jobs();
    CHECK(intact());
    ge::jobs::wait(other);
    CHECK(clean == 5);
    CHECK(intact());
    gate.finish();
}

TEST_CASE("context: every batch of parallel_for has the caller's tag and prefix, on every thread")
{
    const ContextTestJobs jobs({.workers = 3});
    std::atomic<u32> wrong{0};
    const auto check = [&wrong] {
        const char* const text = context_test_prefix();
        const bool right = context_test_tag() == MemoryTag::containers && text != nullptr
            && std::strcmp(text, "loop") == 0;
        wrong += right ? 0 : 1;
    };
    const auto loop = [&] {
        const MemoryTagScope tag(MemoryTag::containers);
        const LogPrefixScope prefix("loop");
        for (u32 round = 0; round < 50; ++round) {
            // Each of the two waits for the other, so they are on different threads.
            std::atomic<u32> inside{0};
            ge::jobs::parallel_for(2, 1, [&](ge::jobs::JobRange) {
                check();
                ++inside;
                context_test_until([&] { return inside == 2; });
            });
            ge::jobs::parallel_for(16, 1, [&](ge::jobs::JobRange) { check(); });
            // And none of it stays behind.
            Counter others;
            for (u32 i = 0; i < 4; ++i) {
                ge::jobs::run([&wrong] { wrong += context_test_clean() ? 0 : 1; }, &others);
            }
            ge::jobs::wait(others);
        }
    };
    loop();
    Counter all;
    ge::jobs::run([&loop] { loop(); }, &all);
    ge::jobs::wait(all);
    CHECK(wrong == 0);
}

TEST_CASE("context: fibers take no counter slots of their own")
{
    // There are 512 for the whole program. A job's allocations count in its thread's.
    FiberContext before;
    REQUIRE(ge::attach_memory_counters(before));
    const ContextTestJobs jobs({.workers = 2, .small_fibers = 1000});
    FiberContext probe;
    CHECK(ge::attach_memory_counters(probe));
    CHECK(probe.memory_counters != nullptr);
    ge::detach_memory_counters(probe);
    ge::detach_memory_counters(before);
}

#if GE_ENABLE_ASSERTS
namespace {

void context_test_scope_left_open(bool tag)
{
    const ContextTestJobs jobs({.workers = 1});
    Counter counter;
    ge::jobs::run(
        [tag] {
            alignas(MemoryTagScope) static unsigned char tag_scope[sizeof(MemoryTagScope)];
            alignas(LogPrefixScope) static unsigned char prefix_scope[sizeof(LogPrefixScope)];
            if (tag) {
                ::new (static_cast<void*>(tag_scope)) MemoryTagScope(MemoryTag::strings);
            } else {
                ::new (static_cast<void*>(prefix_scope)) LogPrefixScope("job");
            }
        },
        &counter);
    context_test_until([&] { return counter.value() == 0; });
}

}  // namespace

TEST_CASE("context: a job that ends with a scope open is asserted")
{
    GE_EXPECT_DEATH(context_test_scope_left_open(true), "ended with a MemoryTagScope or LogPrefixScope open");
    GE_EXPECT_DEATH(context_test_scope_left_open(false), "ended with a MemoryTagScope or LogPrefixScope open");
}
#endif  // GE_ENABLE_ASSERTS
