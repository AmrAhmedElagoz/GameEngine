// F5.7: ge::os::Mutex against the OS's own lock, SRWLOCK or pthread_mutex. On Linux,
// Mutex is our own lock on the futex. On Windows it is an SRWLOCK itself, because our
// lock lost there when threads compete, so the ratio shows only what the call through
// the os module costs.
//
//   short   a few instructions under the lock, and the thread locks again at once: the
//           worst case for a busy lock
//   long    the same, with about 100 ns under the lock
//   gap     a few instructions under the lock, about 500 ns of other work in between:
//           closest to real code
//
// The number is wall time per lock over all threads: the median of several runs, best and
// worst next to it. Only compare numbers from one run on one machine.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

#include "ge/base/Compiler.h"
#include "ge/base/Types.h"
#include "ge/bench/Bench.h"
#include "ge/os/Sync.h"

#if defined(_WIN32)
#    include <windows.h>
#else
#    include <pthread.h>
#endif

using ge::f64;
using ge::u32;
using ge::u64;

namespace {

#if defined(_WIN32)
constexpr const char* kNativeName = "SRWLOCK";
struct NativeLock {
    SRWLOCK handle = SRWLOCK_INIT;
    void lock() noexcept { AcquireSRWLockExclusive(&handle); }
    void unlock() noexcept { ReleaseSRWLockExclusive(&handle); }
};
#else
constexpr const char* kNativeName = "pthread_mutex";
struct NativeLock {
    pthread_mutex_t handle = PTHREAD_MUTEX_INITIALIZER;
    void lock() noexcept { pthread_mutex_lock(&handle); }
    void unlock() noexcept { pthread_mutex_unlock(&handle); }
};
#endif

// Smaller in a smoke run; set in main().
u32 g_runs = 11;
std::chrono::milliseconds g_run_time{40};

ge::bench::Session* g_session = nullptr;

// The guarded data shares the lock's line, as in real code.
template <class Lock>
struct alignas(GE_CACHE_LINE) Guarded {
    Lock lock;
    u64 value = 1;
};

// steps times about 1 ns, in a chain the compiler cannot shorten.
u64 work(u64 value, u32 steps) noexcept
{
    for (u32 i = 0; i < steps; ++i) {
        value = (value ^ (value >> 29)) * 6364136223846793005u;
    }
    return value;
}

struct Case {
    const char* name;
    u32 steps_locked;
    u32 steps_between;
};
constexpr Case kCases[] = {{"short", 1, 0}, {"long", 100, 0}, {"gap", 1, 500}};

volatile u64 g_result = 0;

template <class Lock>
f64 run_once(u32 thread_count, const Case& what)
{
    Guarded<Lock> guarded;
    std::atomic<u32> ready{0};
    std::atomic<bool> go{false};
    std::atomic<bool> stop{false};
    std::atomic<u64> total{0};
    std::atomic<u64> kept{0};  // results, so that the work is not optimized away

    std::vector<std::thread> threads;
    threads.reserve(thread_count);
    for (u32 i = 0; i < thread_count; ++i) {
        threads.emplace_back([&] {
            ready.fetch_add(1);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            u64 locks = 0;
            u64 own = 1;
            while (!stop.load(std::memory_order_relaxed)) {
                for (u32 k = 0; k < 64; ++k) {
                    guarded.lock.lock();
                    guarded.value = work(guarded.value, what.steps_locked);
                    guarded.lock.unlock();
                    own = work(own, what.steps_between);
                }
                locks += 64;
            }
            total.fetch_add(locks);
            kept.fetch_xor(own);
        });
    }
    while (ready.load() != thread_count) {
        std::this_thread::yield();
    }
    const auto start = std::chrono::steady_clock::now();
    go.store(true, std::memory_order_release);
    std::this_thread::sleep_for(g_run_time);
    stop.store(true);
    for (std::thread& thread : threads) {
        thread.join();
    }
    const std::chrono::duration<f64, std::nano> elapsed = std::chrono::steady_clock::now() - start;
    g_result = guarded.value ^ kept.load();
    return elapsed.count() / static_cast<f64>(total.load());
}

struct Summary {
    f64 median;
    f64 best;
    f64 worst;
};

Summary summarize(std::vector<f64>& runs)
{
    std::sort(runs.begin(), runs.end());
    return {runs[runs.size() / 2], runs.front(), runs.back()};
}

void compare(const Case& what, u32 thread_count)
{
    std::vector<f64> ours;
    std::vector<f64> native;
    std::vector<f64> spin;
    for (u32 i = 0; i < g_runs; ++i) {  // taking turns, so that a slow moment hits all of them
        ours.push_back(run_once<ge::os::Mutex>(thread_count, what));
        native.push_back(run_once<NativeLock>(thread_count, what));
        spin.push_back(run_once<ge::os::SpinLock>(thread_count, what));
    }
    const Summary a = summarize(ours);
    const Summary b = summarize(native);
    const Summary c = summarize(spin);
    char name[64];
    std::snprintf(name, sizeof(name), "%s x%u Mutex", what.name, thread_count);
    g_session->record(name, a.median, "ns");
    std::snprintf(name, sizeof(name), "%s x%u %s", what.name, thread_count, kNativeName);
    g_session->record(name, b.median, "ns");
    std::snprintf(name, sizeof(name), "%s x%u SpinLock", what.name, thread_count);
    g_session->record(name, c.median, "ns");
    std::printf("%-6s %7u   %7.1f (%6.1f - %6.1f)   %7.1f (%6.1f - %6.1f)   %5.2f   %7.1f\n", what.name, thread_count,
                a.median, a.best, a.worst, b.median, b.best, b.worst, a.median / b.median, c.median);
}

}  // namespace

int main(int argc, char** argv)
{
    // Not pinned: the threads would inherit the pin and share one CPU.
    ge::bench::Session session(
        argc, argv, {.name = "os_locks", .title = "Mutex against the OS's lock", .pin = ge::bench::Pin::none});
    g_session = &session;
    g_runs = session.pick(11u, 1u);
    g_run_time = session.pick(std::chrono::milliseconds{40}, std::chrono::milliseconds{1});

    const u32 cpus = std::max(1u, std::thread::hardware_concurrency());
    std::printf("ns per lock + unlock, %u logical CPUs. ratio: Mutex / %s, below 1 is better\n\n", cpus, kNativeName);
    std::printf("%-6s %7s   %-25s   %-25s   %5s   %7s\n", "case", "threads", "Mutex", kNativeName, "ratio", "SpinLock");

    std::vector<u32> counts{1, 2, 4};
    for (u32 count = 8; count <= cpus; count *= 2) {
        counts.push_back(count);
    }
    for (const Case& what : kCases) {
        for (const u32 count : counts) {
            compare(what, count);
        }
    }
    return 0;
}
