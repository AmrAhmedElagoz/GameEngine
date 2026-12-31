// F2.6: the pool allocators against the heap, for 64-byte blocks.
//
//   pair     allocate a block and free it, again and again: the same block every time.
//            Plan 2.1's budget for Pool: 5 ns
//   batch    allocate 512 blocks, then free them in a scattered order; per block. What a
//            pool does in real code: the free list ends up in a random order
//   xN       SharedPool, HeapAlloc, and a Pool behind a SpinLock, on N threads at once,
//            each doing pairs with about 100 ns of other work in between; wall time per
//            pair over all threads, so with no waiting it falls as N grows. "busy" is
//            the same without the other work: the worst case. "move" is "gap" with
//            blocks that change threads: each new block goes into a random place of a
//            shared table, and the block that was there is freed
//
// heap is HeapAlloc, with its tag counting (F2.2). A pool counts only its chunks. Each
// block's first word is written, as a real user would. Use Profile or Shipping.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

#include "ge/base/Allocator.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/PoolAlloc.h"
#include "ge/base/Profile.h"
#include "ge/base/SharedPool.h"
#include "ge/base/ThreadHooks.h"
#include "ge/bench/Bench.h"
#include "ge/os/Sync.h"

using ge::f64;
using ge::u32;
using ge::u64;
using ge::usize;

namespace {

constexpr usize kSize = 64;
constexpr u32 kBatch = 512;
constexpr u32 kTable = 256;  // "move": places for blocks; fewer than SharedPool's blocks
constexpr ge::MemoryTag kTag = ge::MemoryTag::core;

// Smaller in a quick run; set in main().
u32 g_runs = 7;
std::chrono::milliseconds g_run_time{40};

ge::bench::Session* g_session = nullptr;
volatile u64 g_result = 0;

// The three allocators under one interface.
struct Heap {
    static constexpr const char* kName = "heap";
    ge::HeapAlloc<kTag> heap;
    void* allocate() noexcept { return heap.allocate(kSize, 16); }
    void deallocate(void* ptr) noexcept { heap.deallocate(ptr, kSize); }
};

struct Single {
    static constexpr const char* kName = "pool";
    ge::Pool pool{kTag, kSize};
    void* allocate() noexcept { return pool.allocate(); }
    void deallocate(void* ptr) noexcept { pool.deallocate(ptr); }
};

struct Shared {
    static constexpr const char* kName = "shared";
    ge::SharedPool pool{kTag, kSize, 1024};
    void* allocate() noexcept { return pool.allocate(); }
    void deallocate(void* ptr) noexcept { pool.deallocate(ptr); }
};

struct Locked {
    static constexpr const char* kName = "locked";
    ge::os::SpinLock lock;
    ge::Pool pool{kTag, kSize};
    void* allocate() noexcept
    {
        lock.lock();
        void* block = pool.allocate();
        lock.unlock();
        return block;
    }
    void deallocate(void* ptr) noexcept
    {
        lock.lock();
        pool.deallocate(ptr);
        lock.unlock();
    }
};

void touch(void* block, u64 value) noexcept
{
    *static_cast<volatile u64*>(block) = value;
}

// steps times about 1 ns, in a chain the compiler cannot shorten.
u64 work(u64 value, u32 steps) noexcept
{
    for (u32 i = 0; i < steps; ++i) {
        value = (value ^ (value >> 29)) * 6364136223846793005u;
    }
    return value;
}

template <class Alloc>
void single_thread(f64 pair_budget)
{
    static Alloc alloc;
    static void* blocks[kBatch];
    char name[32];
    std::snprintf(name, sizeof(name), "%s pair", Alloc::kName);
    g_session->time(
        name, kBatch,
        [] {
            for (u32 i = 0; i < kBatch; ++i) {
                void* block = alloc.allocate();
                touch(block, i);
                alloc.deallocate(block);
            }
        },
        pair_budget);
    std::snprintf(name, sizeof(name), "%s batch", Alloc::kName);
    g_session->time(name, kBatch, [] {
        for (u32 i = 0; i < kBatch; ++i) {
            blocks[i] = alloc.allocate();
            touch(blocks[i], i);
        }
        for (u32 i = 0; i < kBatch; ++i) {
            alloc.deallocate(blocks[(i * 167) % kBatch]);
        }
    });
}

template <class Alloc>
f64 run_threads(u32 thread_count, u32 steps_between, bool move)
{
    Alloc alloc;
    std::vector<std::atomic<void*>> table(kTable);
    std::atomic<u32> ready{0};
    std::atomic<bool> go{false};
    std::atomic<bool> stop{false};
    std::atomic<u64> total{0};
    std::atomic<u64> kept{0};
    std::vector<std::thread> threads;
    threads.reserve(thread_count);
    for (u32 i = 0; i < thread_count; ++i) {
        threads.emplace_back([&, i] {
            ge::on_thread_start("pool bench");
            ready.fetch_add(1);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            u64 pairs = 0;
            u64 own = work(i + 1, 8);  // another sequence in every thread
            while (!stop.load(std::memory_order_relaxed)) {
                for (u32 k = 0; k < 64; ++k) {
                    void* block = alloc.allocate();
                    touch(block, own);
                    if (move) {
                        block = table[(own >> 40) % kTable].exchange(block, std::memory_order_acq_rel);
                    }
                    if (block != nullptr) {
                        alloc.deallocate(block);
                    }
                    own = work(own, steps_between);
                }
                pairs += 64;
            }
            total.fetch_add(pairs);
            kept.fetch_xor(own);
            ge::on_thread_exit();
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
    g_result = kept.load();
    for (std::atomic<void*>& place : table) {
        if (void* block = place.load()) {
            alloc.deallocate(block);
        }
    }
    return elapsed.count() / static_cast<f64>(total.load());
}

f64 median(std::vector<f64>& runs)
{
    std::sort(runs.begin(), runs.end());
    return runs[runs.size() / 2];
}

void many_threads(const char* what, u32 thread_count, u32 steps_between, bool move)
{
    std::vector<f64> shared;
    std::vector<f64> locked;
    std::vector<f64> heap;
    for (u32 i = 0; i < g_runs; ++i) {  // taking turns, so that a slow moment hits all of them
        shared.push_back(run_threads<Shared>(thread_count, steps_between, move));
        locked.push_back(run_threads<Locked>(thread_count, steps_between, move));
        heap.push_back(run_threads<Heap>(thread_count, steps_between, move));
    }
    const f64 results[] = {median(shared), median(locked), median(heap)};
    const char* names[] = {Shared::kName, Locked::kName, Heap::kName};
    for (int i = 0; i < 3; ++i) {
        char name[48];
        std::snprintf(name, sizeof(name), "%s x%u %s", what, thread_count, names[i]);
        g_session->record(name, results[i], "ns");
    }
    std::printf("%-5s %7u   %8.1f   %8.1f   %8.1f\n", what, thread_count, results[0], results[1], results[2]);
}

}  // namespace

int main(int argc, char** argv)
{
    // Not pinned yet: the threads would inherit the pin and share one CPU.
    ge::bench::Session session(argc, argv,
                               {.name = "base_pool", .title = "the pool allocators", .pin = ge::bench::Pin::none});
    g_session = &session;
    g_runs = session.pick(7u, 1u);
    g_run_time = session.pick(std::chrono::milliseconds{40}, std::chrono::milliseconds{1});

    // As in heap_benchmark.cpp: keeps the heap's check for memory events (always off).
    ge::set_profiler_memory_events(argc > 1000);

    if (session.mode() != ge::bench::Mode::instructions) {  // only one thread's are counted
        std::printf("ns per allocate + free, wall time over all threads\n%-5s %7s   %8s   %8s   %8s\n", "case",
                    "threads", "shared", "locked", "heap");
        const u32 cpus = std::max(1u, std::thread::hardware_concurrency());
        std::vector<u32> counts{1, 2, 4};
        for (u32 count = 8; count <= cpus; count *= 2) {
            counts.push_back(count);
        }
        for (const u32 count : counts) {
            many_threads("gap", count, 100, false);
        }
        for (const u32 count : counts) {
            many_threads("move", count, 100, true);
        }
        for (const u32 count : counts) {
            many_threads("busy", count, 0, false);
        }
    }

    static_cast<void>(ge::bench::pin_this_thread());
    ge::on_thread_start("main");
    single_thread<Single>(5);
    single_thread<Shared>(0);
    single_thread<Heap>(0);
    ge::on_thread_exit();
    return 0;
}
