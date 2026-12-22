// F5.7: how ge/os/Thread.h, Futex.h and Sync.h are meant to be used. Only compiled
// for now, because Thread is not implemented yet; moves to tests/unit/os/ and runs as a
// test once it is.

#include <doctest/doctest.h>

#include <atomic>

#include "ge/os/Futex.h"
#include "ge/os/Sync.h"
#include "ge/os/Thread.h"

using ge::u32;
using ge::os::ConditionVariable;
using ge::os::Mutex;
using ge::os::ScopedLock;
using ge::os::Thread;
using ge::os::ThreadPriority;

namespace {

constinit Mutex g_mutex;
constinit ge::os::RWLock g_table_lock;
constinit ge::os::Semaphore g_slots{4};

// --- A thread that waits for work under a mutex: the log writer's shape ----------

struct Writer {
    Mutex mutex;
    ConditionVariable changed;
    u32 pending = 0;    // guarded by mutex
    bool stop = false;  // guarded by mutex
    u32 written = 0;    // the writer's own; read after join()
};

void writer_main(void* user_data)
{
    auto& writer = *static_cast<Writer*>(user_data);
    for (;;) {
        u32 taken = 0;
        {
            ScopedLock lock(writer.mutex);
            while (writer.pending == 0 && !writer.stop) {
                writer.changed.wait(writer.mutex);
            }
            if (writer.pending == 0) {
                return;  // told to stop, and nothing is left
            }
            taken = writer.pending;
            writer.pending = 0;
        }
        writer.written += taken;  // the slow part, without the lock
    }
}

// --- Idle workers that sleep on a futex: the job system's shape (F6.6) -------------
// Two things matter: a worker must not miss work, and submitting must not pay for a
// system call while every worker is busy.
//
// Simplified: `sleeping` drops only once a woken worker actually runs. Until then,
// every submit() of a burst sees sleepers and pays for another wake. A scheduler should
// let submit() itself lower the count by the number of workers it wakes.

struct Workers {
    std::atomic<u32> queued{0};  // stands in for the job queues
    std::atomic<u32> done{0};
    std::atomic<bool> stop{false};

    // On a line of their own: submit() reads them for every batch.
    alignas(GE_CACHE_LINE) std::atomic<u32> wake_signal{0};  // changes when sleepers should look again
    std::atomic<u32> sleeping{0};
};

bool take_job(Workers& workers)
{
    u32 queued = workers.queued.load(std::memory_order_seq_cst);
    while (queued != 0) {
        if (workers.queued.compare_exchange_weak(queued, queued - 1, std::memory_order_seq_cst)) {
            return true;
        }
    }
    return false;
}

void submit(Workers& workers, u32 count)
{
    workers.queued.fetch_add(count, std::memory_order_seq_cst);
    if (workers.sleeping.load(std::memory_order_seq_cst) != 0) {
        workers.wake_signal.fetch_add(1, std::memory_order_seq_cst);
        ge::os::futex_wake(workers.wake_signal, count);  // no more workers than there are jobs
    }
}

void stop(Workers& workers)
{
    workers.stop.store(true, std::memory_order_seq_cst);
    workers.wake_signal.fetch_add(1, std::memory_order_seq_cst);
    ge::os::futex_wake_all(workers.wake_signal);
}

// The order is what makes it safe. The worker says it is going to sleep, and only then
// looks at the queue one last time; submit() queues first, and only then looks for
// sleepers. So at least one of them sees the other. wake_signal is read before that
// last look: if a submit comes in between, the value has changed and the wait returns.
void sleep_until_work(Workers& workers)
{
    workers.sleeping.fetch_add(1, std::memory_order_seq_cst);
    const u32 signal = workers.wake_signal.load(std::memory_order_seq_cst);
    if (workers.queued.load(std::memory_order_seq_cst) == 0 && !workers.stop.load(std::memory_order_seq_cst)) {
        ge::os::futex_wait(workers.wake_signal, signal);  // may return early: the caller looks again
    }
    workers.sleeping.fetch_sub(1, std::memory_order_seq_cst);
}

void worker_main(void* user_data)
{
    auto& workers = *static_cast<Workers*>(user_data);
    for (;;) {
        if (take_job(workers)) {
            workers.done.fetch_add(1, std::memory_order_relaxed);
        } else if (workers.stop.load(std::memory_order_seq_cst)) {
            return;
        } else {
            sleep_until_work(workers);  // the real worker spins for a moment first
        }
    }
}

}  // namespace

TEST_CASE("Thread example: a writer thread waits on a condition variable")
{
    Writer writer;
    Thread thread;
    REQUIRE(thread.create(
        {.entry = &writer_main, .user_data = &writer, .name = "log writer", .priority = ThreadPriority::low}));

    for (u32 i = 0; i < 1000; ++i) {
        {
            ScopedLock lock(writer.mutex);
            ++writer.pending;
        }
        writer.changed.notify_one();
    }
    {
        ScopedLock lock(writer.mutex);
        writer.stop = true;
    }
    writer.changed.notify_one();
    thread.join();

    CHECK(thread.is_empty());
    CHECK(writer.written == 1000);
}

TEST_CASE("Sync example: locks as globals, and a thread pinned to one CPU")
{
    ge::os::CpuSet cpus;
    cpus.add(0);
    CHECK(cpus.contains(0));
    CHECK(!cpus.contains(1));

    Thread thread;
    REQUIRE(thread.create({.entry =
                               [](void*) {
                                   g_slots.acquire();
                                   ge::os::ScopedSharedLock reading(g_table_lock);
                                   ScopedLock lock(g_mutex);
                               },
                           .name = "pinned",
                           .affinity = cpus}));
    thread.join();

    CHECK(g_slots.try_acquire_for(1'000'000));
    g_slots.release(2);
}

TEST_CASE("Futex example: idle workers sleep until jobs are submitted")
{
    constexpr u32 kBatches = 1000;
    constexpr u32 kBatchSize = 3;

    Workers workers;
    Thread threads[4];
    for (Thread& thread : threads) {
        REQUIRE(thread.create({.entry = &worker_main, .user_data = &workers, .name = "worker"}));
    }
    for (u32 i = 0; i < kBatches; ++i) {
        submit(workers, kBatchSize);
    }
    stop(workers);
    for (Thread& thread : threads) {
        thread.join();
    }

    CHECK(workers.done.load() == kBatches * kBatchSize);
}
