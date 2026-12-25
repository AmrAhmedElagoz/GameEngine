// D11, F2.3: HeapAlloc is inlined into its callers with mimalloc's fast path
// (ge/base/Allocator.h). A fiber that allocates, moves to another thread and
// allocates again in the same function must use the new thread's mimalloc heap.
// Each thread sets a different default heap (mi_theap_set_default), so mi_heap_of()
// tells which thread's thread-local the inlined allocation read.
//
// What makes this hold is the engine's mimalloc patch (third_party/patches/mimalloc):
// its thread-local reads are opaque, like base's per-fiber accessor (F1.6). In
// today's static builds the compiler happens to re-read them after the switch even
// without the patch, so the test guards against a build change that would let a
// stale read through; build.binary_policy checks that the patch is in use. Runs in
// every configuration, so also with ThinLTO (Profile, Shipping).
//
// Only where the test links mimalloc itself (static builds with GE_ALLOCATOR=mimalloc)
// and has test fibers; not in sanitizer builds (system allocator, and a bare switch has
// no ASan/TSan annotations).

#include <doctest/doctest.h>

#if GE_TEST_HEAP_MIMALLOC && !GE_TEST_SANITIZED && (defined(_WIN32) || GE_TEST_HAS_FCONTEXT)

#    include <mimalloc.h>

#    include <thread>

#    include "ge/base/Allocator.h"
#    include "ge/base/Types.h"

#    if defined(_WIN32)
#        include <windows.h>
#    else
#        include "test_fcontext.h"
#    endif

namespace {

struct HeapMigration {
    void* before = nullptr;  // allocated on thread A
    void* after = nullptr;   // allocated on thread B, in the same function, after the switch
};

// The fiber body: allocate, suspend (resumed on the other thread), allocate.
template <class Suspend>
void heap_migration_body(HeapMigration& m, Suspend&& suspend)
{
    ge::HeapAlloc<ge::MemoryTag::jobs> heap;
    m.before = heap.allocate(64, 16);
    suspend();
    m.after = heap.allocate(64, 16);
}

// Runs the body on a fiber started on thread A and resumed on thread B. Each thread
// makes its own heap its default for as long as it runs the fiber.
template <class RunOnA, class RunOnB>
void heap_migration_threads(mi_heap_t* heap_a, mi_heap_t* heap_b, RunOnA&& run_on_a, RunOnB&& run_on_b)
{
    std::thread a([&] {
        mi_theap_set_default(mi_heap_get_theap(heap_a));
        run_on_a();
        mi_theap_set_default(nullptr);
    });
    a.join();
    std::thread b([&] {
        mi_theap_set_default(mi_heap_get_theap(heap_b));
        run_on_b();
        mi_theap_set_default(nullptr);
    });
    b.join();
}

#    if defined(_WIN32)

struct HeapMigrationFiber {
    HeapMigration* migration = nullptr;
    void* caller = nullptr;  // the fiber to switch back to; set before each switch in
};

void WINAPI heap_migration_entry(void* parameter)
{
    auto* fiber = static_cast<HeapMigrationFiber*>(parameter);
    heap_migration_body(*fiber->migration, [&] { SwitchToFiber(fiber->caller); });
    SwitchToFiber(fiber->caller);  // never resumed again
}

void run_heap_migration(mi_heap_t* heap_a, mi_heap_t* heap_b, HeapMigration& m)
{
    HeapMigrationFiber state{&m, nullptr};
    void* fiber = nullptr;
    heap_migration_threads(
        heap_a, heap_b,
        [&] {
            state.caller = ConvertThreadToFiber(nullptr);
            fiber = CreateFiber(64 * ge::usize{1024}, &heap_migration_entry, &state);
            SwitchToFiber(fiber);
            ConvertFiberToThread();
        },
        [&] {
            state.caller = ConvertThreadToFiber(nullptr);
            SwitchToFiber(fiber);
            ConvertFiberToThread();
            DeleteFiber(fiber);
        });
}

#    else  // fcontext

void heap_migration_entry(transfer_t t)
{
    auto* m = static_cast<HeapMigration*>(t.data);
    heap_migration_body(*m, [&] { t = jump_fcontext(t.fctx, nullptr); });
    jump_fcontext(t.fctx, nullptr);  // never resumed again
}

void run_heap_migration(mi_heap_t* heap_a, mi_heap_t* heap_b, HeapMigration& m)
{
    alignas(64) static unsigned char stack[64 * 1024];
    fcontext_t fiber = nullptr;
    heap_migration_threads(
        heap_a, heap_b,
        [&] {
            fiber = make_fcontext(stack + sizeof(stack), sizeof(stack), &heap_migration_entry);
            fiber = jump_fcontext(fiber, &m).fctx;
        },
        [&] { jump_fcontext(fiber, nullptr); });
}

#    endif

}  // namespace

TEST_CASE("an inlined HeapAlloc in a fiber that moved to another thread allocates from that thread's heap")
{
    mi_heap_t* heap_a = mi_heap_new();
    mi_heap_t* heap_b = mi_heap_new();
    REQUIRE(heap_a != nullptr);
    REQUIRE(heap_b != nullptr);
    HeapMigration m;

    run_heap_migration(heap_a, heap_b, m);

    REQUIRE(m.before != nullptr);
    REQUIRE(m.after != nullptr);
    CHECK(mi_heap_of(m.before) == heap_a);
    CHECK(mi_heap_of(m.after) == heap_b);  // a stale thread-local read gives heap_a
    ge::HeapAlloc<ge::MemoryTag::jobs> heap;
    heap.deallocate(m.before, 64);  // through HeapAlloc, so the jobs tag's totals balance
    heap.deallocate(m.after, 64);
    mi_heap_delete(heap_a);  // its blocks are freed already; deleting moves nothing
    mi_heap_delete(heap_b);
}

#else

TEST_CASE("heap migration: not run in this build" * doctest::skip())
{
}

#endif
