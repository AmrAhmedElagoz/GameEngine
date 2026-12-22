// F5.8: how ge/os/Fiber.h is meant to be used: the smallest use, and the shape of
// the job scheduler. The rest of the fiber tests are in fiber_test.cpp.

#include <doctest/doctest.h>

#include <atomic>
#include <thread>

#include "ge/base/FiberContext.h"
#include "ge/os/Fiber.h"

using ge::FiberContext;
using ge::os::Fiber;
using ge::os::switch_fiber;

namespace {

// --- The smallest use: switch in, switch back, twice ---------------------------

struct Counter {
    Fiber* fiber = nullptr;
    Fiber* caller = nullptr;
    int sum = 0;
};

// Adds every number it is sent, and sends the sum back.
[[noreturn]] void counter_main(void* user_data, void* message)
{
    auto& counter = *static_cast<Counter*>(user_data);
    for (;;) {
        counter.sum += *static_cast<int*>(message);
        message = switch_fiber(*counter.fiber, *counter.caller, &counter.sum);
    }
}

// --- The shape of the job scheduler (F6) ----------------------------------------
// A job waits on worker A and continues on worker B. The Fiber and the per-fiber
// context sit together, as in the scheduler's fiber pool.

struct JobFiber {
    Fiber fiber;
    FiberContext context;
    Fiber* worker = nullptr;          // the worker running this job now
    std::atomic<bool> parked{false};  // stands in for the scheduler's wait list

    FiberContext* seen_before_wait = nullptr;
    FiberContext* seen_after_wait = nullptr;
    FiberContext* seen_out_of_line = nullptr;
    // Which worker ran the job. Not std::this_thread::get_id(): glibc declares
    // pthread_self() const, so Shipping reuses the ID read before the wait.
    Fiber* worker_before_wait = nullptr;
    Fiber* worker_after_wait = nullptr;
};

// What jobs::wait() does. The job must not put itself on the wait list: until the
// switch has finished, another worker could resume it. It hands itself to the
// worker, which publishes it (run_job below).
void wait_in_job(JobFiber& job)
{
    switch_fiber(job.fiber, *job.worker, &job);
    // Possibly another thread from here on. job.worker was updated by the resume.
}

[[noreturn]] void job_main(void* user_data, void*)
{
    auto& job = *static_cast<JobFiber*>(user_data);
    job.seen_before_wait = ge::current_fiber_context();
    job.worker_before_wait = job.worker;
    wait_in_job(job);
    job.seen_after_wait = ge::current_fiber_context();
    // The out-of-line accessor must agree. The call also works around a link
    // failure in base (os/KT.md, Open questions): in Profile and Shipping with GCC or
    // clang-cl, a program that uses only the inline accessors does not link. Once
    // that is fixed, this line is no longer needed for linking.
    job.seen_out_of_line = ge_fiber_context_get();
    job.worker_after_wait = job.worker;
    for (;;) {
        switch_fiber(job.fiber, *job.worker);  // finished: nothing to park
    }
}

// A worker runs a job until it waits or finishes.
void run_job(Fiber& worker, FiberContext& worker_context, JobFiber& job)
{
    job.worker = &worker;
    ge::set_current_fiber_context(&job.context);  // the scheduler's work, not the switch's
    void* message = switch_fiber(worker, job.fiber);
    ge::set_current_fiber_context(&worker_context);

    // The job's switch has finished, so now it may be published.
    if (message != nullptr) {
        static_cast<JobFiber*>(message)->parked.store(true, std::memory_order_release);
    }
}

}  // namespace

TEST_CASE("fiber: switching passes messages both ways and keeps the fiber's state")
{
    Fiber self;
    REQUIRE(self.adopt_thread().has_value());

    Fiber fiber;
    Counter counter{&fiber, &self};
    REQUIRE(fiber.create({.entry = &counter_main, .user_data = &counter, .name = "counter"}).has_value());
    CHECK_FALSE(fiber.is_empty());

    int two = 2;
    int three = 3;
    CHECK(*static_cast<int*>(switch_fiber(self, fiber, &two)) == 2);
    CHECK(*static_cast<int*>(switch_fiber(self, fiber, &three)) == 5);

    fiber.destroy();  // suspended inside its loop: allowed, nothing is unwound
    CHECK(fiber.is_empty());
    self.destroy();  // the thread goes on as a normal thread
}

TEST_CASE("fiber: a job waits on one worker and continues on another")
{
    JobFiber job;
    REQUIRE(job.fiber.create({.entry = &job_main, .user_data = &job, .name = "job"}).has_value());

    // Both workers run at once, so B can take the job the moment A publishes it.
    Fiber worker_a;
    Fiber worker_b;
    std::thread a([&] {
        FiberContext context;
        CHECK(worker_a.adopt_thread().has_value());
        run_job(worker_a, context, job);
        CHECK(ge::current_fiber_context() == &context);
        ge::set_current_fiber_context(nullptr);
        worker_a.destroy();  // on its own thread, before it ends
    });
    std::thread b([&] {
        FiberContext context;
        CHECK(worker_b.adopt_thread().has_value());
        while (!job.parked.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        run_job(worker_b, context, job);
        CHECK(ge::current_fiber_context() == &context);
        ge::set_current_fiber_context(nullptr);
        worker_b.destroy();
    });
    a.join();
    b.join();

    CHECK(job.worker_before_wait == &worker_a);
    CHECK(job.worker_after_wait == &worker_b);
    CHECK(job.seen_before_wait == &job.context);
    CHECK(job.seen_after_wait == &job.context);  // the context moved with the fiber
    CHECK(job.seen_out_of_line == &job.context);
}

TEST_CASE("fiber: a stack that cannot be allocated is an error, not a crash")
{
    Fiber fiber;
    const ge::Result<void> result =
        fiber.create({.entry = &counter_main, .stack_size = ge::usize{1} << 60});
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == ge::ErrorCode::out_of_memory);
    CHECK(fiber.is_empty());
}
