// F2.2: what memory-tag counting costs on the heap path; F2.3: operator new; F2.4: the
// frame allocator; F2.5: the stack allocator.
//
//   raw       mi_malloc(64) + mi_free: the backend alone (static builds with
//             mimalloc only; the shared build hides mimalloc inside ge_base)
//   slot      HeapAlloc<jobs> allocate(64) + deallocate on an engine thread: the
//             counting every engine thread pays (a load and a store per counter)
//   bucket    the same on a thread without a context: atomic adds into the
//             shared bucket
//   new       ::operator new(64) + ::operator delete on an engine thread: Debug and
//             Development store a tag-and-size header, Profile and Shipping count
//             by mimalloc's usable size (F2.3)
//   frame     FrameAlloc allocate(64) on an engine thread, a new frame every 512
//             blocks (32 KB): the inline path, plus the slow path
//             once per frame. Plan 2.1's budget: 2 ns
//   stack     StackArena allocate(64) inside a StackScope, 512 blocks per scope (32 KB,
//             no more memory needed): the inline path, plus a push and a pop per 512.
//             Plan 2.1's budget (linear allocation, inline path): 2 ns
//
// F2.3's budget (general allocate + free of 64 B, at most 10 % slower than raw
// mimalloc) is checked against "raw". Tracy memory events stay off. Each number
// is the median of several runs, best and worst next to it. Use Profile or
// Shipping. In Profile, ThinLTO does not inline heap_allocate into this loop
// (Shipping does), so the two configurations differ by a call.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "bench_pages.h"
#include "ge/base/Allocator.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Profile.h"
#include "ge/base/StackAlloc.h"
#include "ge/base/ThreadHooks.h"
#include "ge/bench/Bench.h"

#if GE_BENCH_RAW_MIMALLOC
#    include <mimalloc.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;

// Smaller in a quick run (smoke, instruction counts); set in main().
int g_runs = 7;
int g_calls = 20'000'000;
constexpr ge::usize kSize = 64;

ge::bench::Session* g_session = nullptr;

// Every block's address is stored here, so no allocation can be removed.
void* volatile g_sink = nullptr;

double ns_since(Clock::time_point start)
{
    return std::chrono::duration<double, std::nano>(Clock::now() - start).count() / g_calls;
}

#if GE_BENCH_RAW_MIMALLOC
double raw_loop()
{
    const Clock::time_point start = Clock::now();
    for (int i = 0; i < g_calls; ++i) {
        void* block = mi_malloc(kSize);
        g_sink = block;
        mi_free(block);
    }
    return ns_since(start);
}
#endif

double heap_loop()
{
    ge::HeapAlloc<ge::MemoryTag::jobs> heap;
    const Clock::time_point start = Clock::now();
    for (int i = 0; i < g_calls; ++i) {
        void* block = heap.allocate(kSize, 16);
        g_sink = block;
        heap.deallocate(block, kSize);
    }
    return ns_since(start);
}

double new_loop()
{
    const Clock::time_point start = Clock::now();
    for (int i = 0; i < g_calls; ++i) {
        void* block = ::operator new(kSize);
        g_sink = block;
        ::operator delete(block);
    }
    return ns_since(start);
}

double frame_loop()
{
    constexpr int kPerFrame = 512;
    ge::FrameAlloc frame;
    const Clock::time_point start = Clock::now();
    for (int i = 0; i < g_calls; i += kPerFrame) {
        static_cast<void>(ge::advance_frame());
        for (int j = 0; j < kPerFrame; ++j) {
            g_sink = frame.allocate(kSize, 16);
        }
    }
    return ns_since(start);
}

double stack_loop()
{
    constexpr int kPerScope = 512;
    static ge::StackArena arena(ge::MemoryTag::core);
    const Clock::time_point start = Clock::now();
    for (int i = 0; i < g_calls; i += kPerScope) {
        const ge::StackScope scope(arena);
        for (int j = 0; j < kPerScope; ++j) {
            g_sink = arena.allocate(kSize, 16);
        }
    }
    return ns_since(start);
}

// budget: plan 2.1's limit in ns (0: none); against raw, F2.3's 10 % is recorded as
// the ratio.
template <class Loop>
double measure(const char* name, Loop loop, double raw, double budget = 0)
{
    std::vector<double> runs;
    runs.reserve(g_runs);
    for (int run = 0; run < g_runs; ++run) {
        const ge::bench::Counted counted = g_session->count(name, static_cast<ge::u64>(g_calls));
        runs.push_back(loop());
    }
    std::sort(runs.begin(), runs.end());
    const double median = runs[runs.size() / 2];
    g_session->record(name, median, "ns", budget);
    if (raw > 0) {
        char ratio_name[32];
        std::snprintf(ratio_name, sizeof(ratio_name), "%s/raw", name);
        g_session->record(ratio_name, median / raw, "ratio", std::strcmp(name, "slot") == 0 ? 1.10 : 0);
    }
    std::printf("%-7s %6.2f ns  (best %.2f, worst %.2f)", name, median, runs.front(), runs.back());
    if (raw > 0) {
        std::printf("  %+.1f %% against raw", (median / raw - 1.0) * 100.0);
    }
    std::printf("\n");
    return median;
}

}  // namespace

int main(int argc, char** argv)
{
    ge::bench::Session session(argc, argv, {.name = "base_heap", .title = "the heap, frame and stack allocators"});
    g_session = &session;
    g_runs = session.pick(7, 1);
    g_calls = session.pick(20'000'000, 10'240);  // a multiple of 512, for frame and stack

    // A program that never switches memory events on lets ThinLTO prove they stay
    // off and drop the check from the heap; a real program keeps it. A value the
    // compiler cannot know keeps it here too (always false; nothing in Shipping).
    ge::set_profiler_memory_events(argc > 1000);

    double raw = 0;
    ge::bench::install_os_pages();  // F2.7: for frame and stack; stays installed, the arena is static
    ge::on_thread_start("main");
#if GE_BENCH_RAW_MIMALLOC
    raw = measure("raw", raw_loop, 0);
#else
    std::printf("raw     (not in this build)\n");
#endif
    measure("slot", heap_loop, raw);
    measure("new", new_loop, raw);
    measure("frame", frame_loop, 0, 2);
    measure("stack", stack_loop, 0, 2);
    ge::on_thread_exit();

    std::thread foreign([raw] { measure("bucket", heap_loop, raw); });  // null context
    foreign.join();
    return 0;
}
