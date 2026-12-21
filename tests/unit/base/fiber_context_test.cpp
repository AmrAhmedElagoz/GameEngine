// F1.6: the per-fiber context pointer and its accessors. The thread migration
// test is fiber_migration_test.cpp; "a tag lookup contains no call" is the
// build test build.fiber_context_no_call, on ge_test_tag_lookup below.

#include <doctest/doctest.h>

#include <thread>

#include "ge/base/FiberContext.h"

using ge::FiberContext;
using ge::MemoryTagId;

namespace {

FiberContext make_context(MemoryTagId tag, const char* prefix)
{
    FiberContext context;
    context.memory_tag = tag;
    context.log.prefix = prefix;
    return context;
}

// Leaves the test thread's pointer null, as the next test expects.
struct ResetContext {
    ~ResetContext() { ge::set_current_fiber_context(nullptr); }
};

// The scheduler's switch, out of sight of the caller.
GE_NOINLINE void switch_context_inline(FiberContext* next)
{
    ge::set_current_fiber_context(next);
}

GE_NOINLINE void switch_context_out_of_line(FiberContext* next)
{
    ge_fiber_context_set(next);
}

}  // namespace

// Probe for build.fiber_context_call_opaque: a read through the out-of-line
// accessor must stay a call, even with ThinLTO.
extern "C" GE_USED GE_NOINLINE FiberContext* ge_test_out_of_line_read() noexcept
{
    return ge_fiber_context_get();
}

// Probe for build.fiber_context_no_call: a tag lookup through the accessor.
extern "C" GE_USED GE_NOINLINE MemoryTagId ge_test_tag_lookup() noexcept
{
    return ge::current_memory_tag();
}

TEST_CASE("a thread starts without a context: tag Unknown")
{
    FiberContext* inline_seen = reinterpret_cast<FiberContext*>(1);
    FiberContext* out_of_line_seen = reinterpret_cast<FiberContext*>(1);
    MemoryTagId tag = 99;
    std::thread thread([&] {
        inline_seen = ge::current_fiber_context();
        out_of_line_seen = ge_fiber_context_get();
        tag = ge_test_tag_lookup();
    });
    thread.join();
    CHECK(inline_seen == nullptr);
    CHECK(out_of_line_seen == nullptr);
    CHECK(tag == ge::kMemoryTagUnknown);
}

TEST_CASE("swapping the pointer like the scheduler shows each context's tag scope and log context")
{
    ResetContext reset;
    FiberContext render = make_context(7, "render");
    FiberContext audio = make_context(9, "audio");

    for (auto* write : {&switch_context_inline, &switch_context_out_of_line}) {
        write(&render);
        CHECK(ge::current_fiber_context() == &render);
        CHECK(ge::current_memory_tag() == 7);
        CHECK(ge::current_fiber_context()->log.prefix == render.log.prefix);

        write(&audio);
        CHECK(ge::current_fiber_context() == &audio);
        CHECK(ge::current_memory_tag() == 9);
        CHECK(ge::current_fiber_context()->log.prefix == audio.log.prefix);

        write(&render);
        CHECK(ge::current_memory_tag() == 7);

        write(nullptr);
        CHECK(ge::current_fiber_context() == nullptr);
        CHECK(ge::current_memory_tag() == ge::kMemoryTagUnknown);
    }
}

TEST_CASE("the inline and out-of-line accessors use the same slot")
{
    ResetContext reset;
    FiberContext a;
    FiberContext b;
    ge::set_current_fiber_context(&a);
    CHECK(ge_fiber_context_get() == &a);
    ge_fiber_context_set(&b);
    CHECK(ge::current_fiber_context() == &b);
}

TEST_CASE("the accessor is read again after a call that changes the pointer")
{
    // In a ThinLTO Shipping build the optimizer sees everything except what the
    // accessors hide; the second read must not reuse the first.
    ResetContext reset;
    FiberContext a = make_context(1, "a");
    FiberContext b = make_context(2, "b");

    ge::set_current_fiber_context(&a);
    FiberContext* const before = ge::current_fiber_context();
    switch_context_inline(&b);
    FiberContext* const after = ge::current_fiber_context();
    CHECK(before == &a);
    CHECK(after == &b);

    ge_fiber_context_set(&a);
    FiberContext* const before_call = ge_test_out_of_line_read();
    switch_context_out_of_line(&b);
    FiberContext* const after_call = ge_fiber_context_get();
    CHECK(before_call == &a);
    CHECK(after_call == &b);
}

TEST_CASE("each thread has its own pointer")
{
    ResetContext reset;
    FiberContext main_context = make_context(3, "main");
    FiberContext worker_context = make_context(4, "worker");
    ge::set_current_fiber_context(&main_context);
    MemoryTagId worker_tag = 0;
    std::thread worker([&] {
        ge::set_current_fiber_context(&worker_context);
        worker_tag = ge::current_memory_tag();
    });
    worker.join();
    CHECK(worker_tag == 4);
    CHECK(ge::current_fiber_context() == &main_context);
}
