// F2.8: memory debugging (ge/base/MemoryDebug.h), Debug and Development. The leak report
// (what counts as a leak, per tag, grouped call stacks, sampling, many threads), guard
// pages (the exact faulting address of an overrun and of a use after the free, the checks
// at the free, every way into the heap), and Debug's fill of memory an allocator takes
// back. Call stacks here come from a stub; the ones os captures are tested in
// tests/unit/os/memory_debug_stack_test.cpp.
//
// The totals are process-wide, so nothing here may allocate between begin_leak_check()
// and report_leaks() but the blocks under test: the log is read into a fixed buffer.

#include <doctest/doctest.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>

#include "ge/base/Allocator.h"
#include "ge/base/MemoryDebug.h"
#include "ge/base/MemoryTag.h"

#if GE_MEMORY_DETAIL

#    include "ge/base/Array.h"
#    include "ge/base/Bits.h"
#    include "ge/base/Log.h"
#    include "ge/base/PageAllocator.h"
#    include "ge/base/PoolAlloc.h"
#    include "ge/base/SharedPool.h"
#    include "ge/base/StackAlloc.h"
#    include "ge/base/ThreadHooks.h"
#    include "ge/test/DeathTest.h"
#    include "test_pages.h"

#    if defined(_WIN32)
#        ifndef WIN32_LEAN_AND_MEAN
#            define WIN32_LEAN_AND_MEAN
#        endif
#        ifndef NOMINMAX
#            define NOMINMAX
#        endif
#        include <windows.h>
#    else
#        include <csignal>
#        include <unistd.h>
#    endif

using ge::MemoryTag;
using ge::u32;
using ge::u64;
using ge::usize;
using ge::test::TestPages;

namespace md = ge::memory_debug;

namespace {

// --- The log, into a buffer that never allocates --------------------------------------

struct LogText {
    char text[64 * 1024] = {};
    usize length = 0;

    static void write(void* user, const ge::LogRecord& record, const char*, usize) noexcept
    {
        auto& self = *static_cast<LogText*>(user);
        if (self.length + record.text_length + 2 <= sizeof(self.text)) {
            std::memcpy(self.text + self.length, record.text, record.text_length);
            self.length += record.text_length;
            self.text[self.length++] = '\n';
            self.text[self.length] = '\0';
        }
    }
    [[nodiscard]] bool has(const char* part) const { return std::strstr(text, part) != nullptr; }
    [[nodiscard]] const char* at(const char* part) const { return std::strstr(text, part); }
};
LogText g_debug_log;

md::LeakReport report_to_text()
{
    g_debug_log.length = 0;
    g_debug_log.text[0] = '\0';
    const ge::LogSink sink{.write = &LogText::write, .user = &g_debug_log};
    ge::set_log_console_enabled(false);
    CHECK(ge::add_log_sink(sink));
    const md::LeakReport report = md::report_leaks();
    ge::remove_log_sink(sink);
    ge::set_log_console_enabled(true);
    return report;
}

// --- Call stacks from a stub: one frame, the "place" the test sets -----------------------

thread_local u64 t_stub_place = 0;
std::atomic<u32> g_stub_captures{0};

u32 stub_capture(u64* frames, u32 capacity, u32) noexcept
{
    g_stub_captures.fetch_add(1, std::memory_order_relaxed);
    if (t_stub_place == 0 || capacity < 2) {
        return 0;
    }
    frames[0] = t_stub_place;
    frames[1] = 7;
    return 2;
}

usize stub_format(const u64* frames, u32 count, char* buffer, usize capacity) noexcept
{
    usize length = 0;
    for (u32 i = 0; i < count && length + 16 < capacity; ++i) {
        const char line[] = {'#', static_cast<char>('0' + i), ' ', 'p', static_cast<char>('0' + frames[i]), '\n'};
        std::memcpy(buffer + length, line, sizeof(line));
        length += sizeof(line);
    }
    buffer[length] = '\0';
    return length;
}

// A leak check with the stub, off again at the end so the other tests run without it.
struct StubStacks {
    explicit StubStacks(u32 one_in)
    {
        g_stub_captures = 0;
        t_stub_place = 1;
        md::set_call_stack_hooks({.capture = &stub_capture, .format = &stub_format});
        md::begin_leak_check({.call_stacks_one_in = one_in});
    }
    ~StubStacks()
    {
        md::begin_leak_check();
        md::set_call_stack_hooks({});
    }
    StubStacks(const StubStacks&) = delete;
    StubStacks& operator=(const StubStacks&) = delete;
};

template <MemoryTag Tag>
void* debug_alloc(usize size, usize align = 16)
{
    return ge::HeapAlloc<Tag>{}.allocate(size, align);
}
template <MemoryTag Tag>
void debug_free(void* ptr, usize size)
{
    ge::HeapAlloc<Tag>{}.deallocate(ptr, size);
}

// --- Faults ------------------------------------------------------------------------------
// In a death-test child: an access fault at exactly this address ends the process like a
// failed assert, so GE_EXPECT_DEATH can check for it. Any other fault crashes.

std::atomic<const void*> g_fault_expected{nullptr};

[[maybe_unused]] void fault_seen(const void* address)
{
    if (address == g_fault_expected.load()) {
        ge::detail::fatal_error("fault at the expected address");
    }
}

#    if defined(_WIN32)
LONG CALLBACK on_fault(EXCEPTION_POINTERS* info)
{
    if (info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        fault_seen(reinterpret_cast<const void*>(info->ExceptionRecord->ExceptionInformation[1]));
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
void expect_fault_at(const void* address)
{
    g_fault_expected = address;
    AddVectoredExceptionHandler(1, &on_fault);
}
#    else
void on_fault(int signal, siginfo_t* info, void*)
{
    fault_seen(info->si_addr);
    std::signal(signal, SIG_DFL);
}
void expect_fault_at(const void* address)
{
    g_fault_expected = address;
    struct sigaction action = {};
    action.sa_sigaction = &on_fault;
    action.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &action, nullptr);
}
#    endif

// Tags the other tests in this binary do not allocate under while these run.
constexpr MemoryTag kTag = MemoryTag::strings;
constexpr MemoryTag kOther = MemoryTag::jobs;

struct Guarded {
    TestPages pages;
    Guarded() { CHECK(md::set_guard_pages(kTag, true)); }
    ~Guarded() { md::set_guard_pages(kTag, false); }
    Guarded(const Guarded&) = delete;
    Guarded& operator=(const Guarded&) = delete;
};

bool ends_at_guard(const void* ptr, usize size)
{
    return ge::is_aligned(static_cast<const char*>(ptr) + size, ge::kPageSize);
}

}  // namespace

// --- Leaks ------------------------------------------------------------------------------

TEST_CASE("leak report: nothing left is one line; what was alive at the start is no leak")
{
    void* old = debug_alloc<kTag>(100);
    md::begin_leak_check();
    void* block = debug_alloc<kTag>(64);
    debug_free<kTag>(block, 64);
    const md::LeakReport report = report_to_text();
    CHECK(report.blocks == 0);
    CHECK(report.bytes == 0);
    CHECK(std::strcmp(g_debug_log.text, "no memory leaks\n") == 0);
    debug_free<kTag>(old, 100);
    CHECK(report_to_text().blocks == 0);  // one block less than at the start
    md::begin_leak_check();
}

TEST_CASE("leak report: names each tag with its blocks and bytes, and says how to see where")
{
    md::begin_leak_check();
    void* a = debug_alloc<kTag>(100);
    void* b = debug_alloc<kTag>(28);
    void* c = debug_alloc<kOther>(4096);
    for (int round = 0; round < 2; ++round) {  // reporting changes nothing
        const md::LeakReport report = report_to_text();
        CHECK(report.blocks == 3);
        CHECK(report.bytes == 100 + 28 + 4096);
        CHECK(g_debug_log.has("memory leaks: 3 blocks, 4224 bytes not freed\n"));
        CHECK(g_debug_log.has("  strings: 2 blocks, 128 bytes\n"));
        CHECK(g_debug_log.has("  jobs: 1 block, 4096 bytes\n"));
        CHECK_FALSE(g_debug_log.has("containers"));
        CHECK(g_debug_log.has("call_stacks_one_in = 1"));
    }
    debug_free<kTag>(a, 100);
    debug_free<kTag>(b, 28);
    debug_free<kOther>(c, 4096);
    CHECK(report_to_text().blocks == 0);
}

TEST_CASE("leak report: a block from before the check that grew is no leak")
{
    void* old = debug_alloc<kTag>(20);
    md::begin_leak_check();
    void* larger = debug_alloc<kTag>(2000);
    debug_free<kTag>(old, 20);
    CHECK(report_to_text().blocks == 0);
    debug_free<kTag>(larger, 2000);
    md::begin_leak_check();
}

TEST_CASE("leak report: call stacks, one entry per place in the code, the most bytes first")
{
    const StubStacks stacks(1);
    void* small[3];
    t_stub_place = 2;
    for (void*& block : small) {
        block = debug_alloc<kTag>(10);
    }
    t_stub_place = 3;
    void* large = debug_alloc<kTag>(500);
    void* freed = debug_alloc<kTag>(900);
    void* other_tag = debug_alloc<kOther>(40);  // the same place, another tag: its own entry
    debug_free<kTag>(freed, 900);
    t_stub_place = 0;
    void* no_stack = debug_alloc<kOther>(5);

    const md::LeakReport report = report_to_text();
    CHECK(report.blocks == 6);
    const char* const first = g_debug_log.at("500 bytes in 1 block (strings), allocated at:\n  #0 p3\n  #1 p7\n");
    const char* const second = g_debug_log.at("40 bytes in 1 block (jobs), allocated at:\n  #0 p3\n");
    const char* const third = g_debug_log.at("30 bytes in 3 blocks (strings), allocated at:\n  #0 p2\n");
    const char* const last = g_debug_log.at("5 bytes in 1 block (jobs), allocated before call stacks");
    CHECK(first != nullptr);
    CHECK(second > first);
    CHECK(third > second);
    CHECK(last > third);
    CHECK_FALSE(g_debug_log.has("900 bytes"));
    CHECK_FALSE(g_debug_log.has("one block in"));

    for (void* block : small) {
        debug_free<kTag>(block, 10);
    }
    debug_free<kTag>(large, 500);
    debug_free<kOther>(other_tag, 40);
    debug_free<kOther>(no_stack, 5);
}

TEST_CASE("leak report: a block that grew in place is reported with its new size")
{
    const StubStacks stacks(1);
    ge::HeapAlloc<kTag> heap;
    void* block = heap.allocate(17, 16);
    usize size = 17;
    if (heap.try_grow_in_place(block, 17, 24)) {  // not with the system heap
        size = 24;
    }
    report_to_text();
    CHECK(g_debug_log.has(size == 24 ? "24 bytes in 1 block (strings), allocated at:" : "17 bytes in 1 block"));
    heap.deallocate(block, size);
}

TEST_CASE("leak report: the C-style heap is recorded, and a realloc moves the record")
{
    const StubStacks stacks(1);
    void* block = ge::heap_malloc(100, kTag);
    t_stub_place = 4;
    block = ge::heap_realloc(block, 5000, kTag);
    CHECK(report_to_text().blocks == 1);
    CHECK(g_debug_log.has("#0 p4"));
    CHECK_FALSE(g_debug_log.has("#0 p1"));
    ge::heap_free(block, kTag);
    CHECK(report_to_text().blocks == 0);
}

#    if GE_REPLACE_NEW_DELETE
TEST_CASE("leak report: operator new is recorded under its scope's tag")
{
    std::thread thread([] {
        ge::on_thread_start("leak");
        {
            const StubStacks stacks(1);
            void* block = nullptr;
            {
                GE_MEMORY_TAG_SCOPE(kOther);
                block = ::operator new(48);
            }
            CHECK(report_to_text().blocks == 1);
            CHECK(g_debug_log.has("48 bytes in 1 block (jobs), allocated at:\n  #0 p1"));
            ::operator delete(block);
            CHECK(report_to_text().blocks == 0);
        }
        ge::on_thread_exit();
    });
    thread.join();
}
#    endif

TEST_CASE("leak report: one block in 8 is recorded, and freeing all leaves none")
{
    constexpr u32 kBlocks = 8192;
    static void* blocks[kBlocks];
    const StubStacks stacks(8);
    for (void*& block : blocks) {
        block = debug_alloc<kTag>(32);
    }
    const u32 recorded = g_stub_captures;
    CHECK(recorded > kBlocks / 8 * 7 / 10);
    CHECK(recorded < kBlocks / 8 * 13 / 10);
    CHECK(report_to_text().blocks == kBlocks);  // the totals count every block
    CHECK(g_debug_log.has("call stacks of about one block in 8:"));
    for (void* block : blocks) {
        debug_free<kTag>(block, 32);
    }
    void* leak = debug_alloc<kOther>(16);
    report_to_text();
    CHECK_FALSE(g_debug_log.has("(strings)"));
    debug_free<kOther>(leak, 16);
}

TEST_CASE("leak report: threads record and free each other's blocks, and none stays behind")
{
    constexpr u32 kThreads = 4;
    constexpr u32 kBlocks = 2000;
    static void* blocks[kThreads][kBlocks];
    const StubStacks stacks(1);
    for (int round = 0; round < 4; ++round) {
        std::thread threads[kThreads];
        for (u32 t = 0; t < kThreads; ++t) {
            threads[t] = std::thread([t] {
                t_stub_place = t + 1;
                for (void*& block : blocks[t]) {
                    block = debug_alloc<kTag>(24);
                    debug_free<kTag>(debug_alloc<kTag>(24), 24);
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        for (u32 t = 0; t < kThreads; ++t) {
            threads[t] = std::thread([t] {
                for (void* block : blocks[(t + 1) % kThreads]) {
                    debug_free<kTag>(block, 24);
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
    }
    void* leak = debug_alloc<kOther>(16);
    report_to_text();
    CHECK(g_debug_log.has("16 bytes in 1 block (jobs), allocated at:"));
    CHECK_FALSE(g_debug_log.has("(strings)"));
    debug_free<kOther>(leak, 16);
}

TEST_CASE("leak report: more blocks than the table holds are counted, and the report says so")
{
    constexpr u32 kBlocks = md::kMaxRecordedBlocks + 4096;
    static void* blocks[kBlocks];
    const StubStacks stacks(1);
    for (void*& block : blocks) {
        block = debug_alloc<kTag>(16);
    }
    CHECK(report_to_text().blocks == kBlocks);
    CHECK(g_debug_log.has("blocks had no room for their call stack"));
    CHECK(g_stub_captures > md::kMaxRecordedBlocks / 10 * 9);  // two buckets to choose from fill well
    for (void* block : blocks) {
        debug_free<kTag>(block, 16);
    }
    void* leak = debug_alloc<kOther>(16);
    CHECK(report_to_text().blocks == 1);
    CHECK_FALSE(g_debug_log.has("(strings)"));  // each was found again, in either bucket
    debug_free<kOther>(leak, 16);
}

// --- Guard pages ----------------------------------------------------------------------------

TEST_CASE("guard pages: a block is aligned, usable, ends at a guard page, and is counted as usual")
{
    const Guarded guarded;
    constexpr usize kAligns[] = {1, 4, 16, 64, 4096, 65536};
    constexpr usize kSizes[] = {1, 20, 4096, 5000, 300'000};
    for (const usize align : kAligns) {
        for (const usize size : kSizes) {
            const ge::MemoryTagStats before = ge::memory_tag_stats(kTag);
            auto* block = static_cast<unsigned char*>(debug_alloc<kTag>(size, align));
            CHECK(ge::is_aligned(block, align));
            CHECK(ge::align_up(reinterpret_cast<std::uintptr_t>(block) + size, align) % ge::kPageSize == 0);
            CHECK(block[0] == md::kNewFill);
            CHECK(block[size - 1] == md::kNewFill);
            std::memset(block, 0x11, size);
            CHECK(ge::memory_tag_stats(kTag).bytes - before.bytes == static_cast<ge::i64>(size));
            debug_free<kTag>(block, size);
            CHECK(ge::memory_tag_stats(kTag).blocks == before.blocks);
        }
    }
}

TEST_CASE("guard pages: other tags, and the tag once it is off, use the ordinary heap")
{
    Guarded guarded;
    const int before = guarded.pages.calls().total();
    debug_free<kOther>(debug_alloc<kOther>(4096), 4096);
    CHECK(guarded.pages.calls().total() == before);
    void* block = debug_alloc<kTag>(4096);
    CHECK(guarded.pages.calls().total() == before + 1);
    md::set_guard_pages(kTag, false);
    debug_free<kTag>(debug_alloc<kTag>(4096), 4096);
    CHECK(guarded.pages.calls().total() == before + 1);
    debug_free<kTag>(block, 4096);  // still found
    CHECK(guarded.pages.calls().total() == before + 2);
}

TEST_CASE("guard pages: containers grow by moving, and a block may outlive the page allocator")
{
    ge::Array<int, ge::HeapAlloc<kTag>> values;
    {
        const Guarded guarded;
        for (int i = 0; i < 3000; ++i) {
            values.push_back(i);
        }
        CHECK_FALSE(ge::HeapAlloc<kTag>{}.try_grow_in_place(values.data(), 4, 8));
    }
    bool same = true;
    for (int i = 0; i < 3000; ++i) {
        same = same && values[static_cast<usize>(i)] == i;
    }
    CHECK(same);
}  // freed without an installed page allocator

TEST_CASE("guard pages: the C-style heap")
{
    Guarded guarded;
    auto* zeros = static_cast<unsigned char*>(ge::heap_calloc(10, 16, kTag));
    CHECK(ends_at_guard(zeros, 160));
    bool zero = true;
    for (usize i = 0; i < 160; ++i) {
        zero = zero && zeros[i] == 0;
    }
    CHECK(zero);
    std::memset(zeros, 0x22, 160);
    auto* grown = static_cast<unsigned char*>(ge::heap_realloc(zeros, 1600, kTag));
    CHECK(ends_at_guard(grown, 1600));
    CHECK(grown[159] == 0x22);
    CHECK(grown[160] == md::kNewFill);
    auto* cut = static_cast<unsigned char*>(ge::heap_realloc(grown, 32, kTag));
    CHECK(ends_at_guard(cut, 32));
    CHECK(cut[31] == 0x22);
    md::set_guard_pages(kTag, false);
    auto* ordinary = static_cast<unsigned char*>(ge::heap_realloc(cut, 64, kTag));  // out of the guard pages
    CHECK(ordinary[31] == 0x22);
    ge::heap_free(ordinary, kTag);
    const ge::test::TestPageCalls& calls = guarded.pages.calls();
    CHECK(calls.commit == calls.decommit);
}

TEST_CASE("guard pages: a freed block's place is not reused soon")
{
    const Guarded guarded;
    void* first = debug_alloc<kTag>(64);
    debug_free<kTag>(first, 64);
    bool reused = false;
    for (int i = 0; i < 1000; ++i) {
        void* block = debug_alloc<kTag>(64);
        reused = reused || block == first;
        debug_free<kTag>(block, 64);
    }
    CHECK_FALSE(reused);
    for (int i = 0; i < 1000 && !reused; ++i) {
        void* block = debug_alloc<kTag>(64);
        reused = block == first;
        debug_free<kTag>(block, 64);
    }
    CHECK(reused);  // but it is, in the end
}

TEST_CASE("guard pages: past the limit, or without memory, a block is an ordinary one")
{
    Guarded guarded;
    guarded.pages.calls().commit_limit = 0;
    void* no_memory = debug_alloc<kTag>(64);
    std::memset(no_memory, 1, 64);
    guarded.pages.calls().commit_limit = ~usize{0};
    const int decommits = guarded.pages.calls().decommit;
    debug_free<kTag>(no_memory, 64);
    CHECK(guarded.pages.calls().decommit == decommits);

    static void* blocks[md::kMaxGuardedBlocks + 1];
    const int commits = guarded.pages.calls().commit;
    for (void*& block : blocks) {
        block = debug_alloc<kTag>(8);
    }
    CHECK(guarded.pages.calls().commit - commits == static_cast<int>(md::kMaxGuardedBlocks));
    for (void* block : blocks) {
        debug_free<kTag>(block, 8);
    }
    CHECK(guarded.pages.calls().decommit - decommits == static_cast<int>(md::kMaxGuardedBlocks));
}

TEST_CASE("guard pages: threads allocate and free at the same time")
{
    const Guarded guarded;
    std::atomic<bool> intact{true};
    std::thread threads[4];
    for (u32 t = 0; t < 4; ++t) {
        threads[t] = std::thread([t, &intact] {
            for (u32 i = 0; i < 1000; ++i) {
                const usize size = 16 + (i % 7) * 1000;
                auto* block = static_cast<unsigned char*>(debug_alloc<kTag>(size));
                std::memset(block, static_cast<int>(t), size);
                if (block[0] != t || block[size - 1] != t) {
                    intact = false;
                }
                debug_free<kTag>(block, size);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    CHECK(intact);
}

TEST_CASE("guard pages: an overrun faults at the first byte past the block")
{
    const Guarded guarded;
    GE_EXPECT_DEATH(
        {
            auto* values = static_cast<volatile int*>(debug_alloc<kTag>(5 * sizeof(int), alignof(int)));
            values[4] = 1;
            expect_fault_at(const_cast<const int*>(values + 5));
            values[5] = 1;
        },
        "fault at the expected address");
    GE_EXPECT_DEATH(
        {
            auto* bytes = static_cast<volatile char*>(debug_alloc<kTag>(5000, 1));
            expect_fault_at(const_cast<const char*>(bytes + 5000));
            static_cast<void>(bytes[5000]);  // a read, too
        },
        "fault at the expected address");
}

TEST_CASE("guard pages: a use after the free faults")
{
    const Guarded guarded;
    GE_EXPECT_DEATH(
        {
            void* block = debug_alloc<kTag>(64);
            auto* volatile stale = static_cast<volatile char*>(block);
            debug_free<kTag>(block, 64);
            expect_fault_at(const_cast<const char*>(stale));
            stale[0] = 1;
        },
        "fault at the expected address");
}

#    if GE_REPLACE_NEW_DELETE
TEST_CASE("guard pages: operator new gets them from its tag scope")
{
    const Guarded guarded;
    GE_EXPECT_DEATH(
        {
            ge::on_thread_start("guard");
            GE_MEMORY_TAG_SCOPE(kTag);
            void* block = ::operator new(32);
            auto* volatile bytes = static_cast<volatile char*>(block);
            bytes[31] = 1;
            ::operator delete(block);
            block = ::operator new(32);
            bytes = static_cast<volatile char*>(block);
            expect_fault_at(const_cast<const char*>(bytes + 32));
            bytes[32] = 1;
        },
        "fault at the expected address");
}
#    endif

TEST_CASE("guard pages: what cannot fault is found when the block is freed")
{
    const Guarded guarded;
    GE_EXPECT_DEATH(
        {
            void* block = debug_alloc<kTag>(20, 16);  // 12 bytes to the guard page
            auto* volatile bytes = static_cast<volatile char*>(block);
            bytes[22] = 1;
            debug_free<kTag>(block, 20);
        },
        "byte 22 of the block of 20 bytes");
    GE_EXPECT_DEATH(
        {
            void* block = debug_alloc<kTag>(64);
            auto* volatile bytes = static_cast<volatile char*>(block);
            bytes[-1] = 1;
            debug_free<kTag>(block, 64);
        },
        "the bytes just before the block");
    GE_EXPECT_DEATH(debug_free<kTag>(debug_alloc<kTag>(64), 63), "freeing 63 bytes at");
}

TEST_CASE("guard pages: refused without a page allocator")
{
    GE_EXPECT_DEATH(
        if (!md::set_guard_pages(kTag, true)) { ge::detail::fatal_error("no guard pages"); }, "no guard pages");
}

#    if GE_REPLACE_NEW_DELETE  // mimalloc
TEST_CASE("HeapAlloc: freeing a block with more bytes than it has is asserted")
{
    GE_EXPECT_DEATH(debug_free<kTag>(debug_alloc<kTag>(64), 4096), "HeapAlloc: freeing 4096 bytes");
}
#    endif

// --- Fill patterns ------------------------------------------------------------------------------

#    if GE_MEMORY_FILL
namespace {

bool filled(const volatile unsigned char* ptr, usize from, usize to, unsigned char value)
{
    bool same = true;
    for (usize i = from; i < to; ++i) {
        same = same && ptr[i] == value;
    }
    return same;
}

}  // namespace

TEST_CASE("Debug: a frame's memory is overwritten when its buffer is used again, not before")
{
    const TestPages pages;
    std::thread thread([] {
        ge::on_thread_start("fill");
        ge::FrameAlloc frame;
        auto* block = static_cast<unsigned char*>(frame.allocate(200'000, 16));
        std::memset(block, 0x11, 200'000);
        for (u32 i = 1; i < ge::kFramesInFlight; ++i) {
            ge::advance_frame();
            static_cast<void>(frame.allocate(16, 16));
            CHECK(filled(block, 0, 200'000, 0x11));  // the frames in flight may still read it
        }
        ge::advance_frame();
        CHECK(frame.allocate(16, 16) == block);
        CHECK(filled(block, 0, 200'000, md::kFreedFill));
        ge::on_thread_exit();
    });
    thread.join();
}

TEST_CASE("Debug: popping a stack scope, freeing its newest block and reset() overwrite the memory")
{
    const TestPages pages;
    ge::StackArena arena(kTag);
    auto* keep = static_cast<unsigned char*>(arena.allocate(64, 16));
    std::memset(keep, 0x11, 64);
    unsigned char* block = nullptr;
    {
        const ge::StackScope scope(arena);
        block = static_cast<unsigned char*>(arena.allocate(100, 16));
        std::memset(block, 0x22, 100);
    }
    CHECK(filled(block, 0, 100, md::kFreedFill));
    CHECK(filled(keep, 0, 64, 0x11));
    std::memset(keep, 0x33, 64);
    arena.deallocate(keep, 64);
    CHECK(filled(keep, 0, 64, md::kFreedFill));
    CHECK(arena.allocate(64, 16) == keep);
    std::memset(keep, 0x44, 64);
    arena.reset();
    CHECK(filled(keep, 0, 64, md::kFreedFill));
}

TEST_CASE("Debug: a pool's freed blocks are overwritten, but for the pool's own words")
{
    ge::Pool pool(kTag, 64);
    auto* block = static_cast<unsigned char*>(pool.allocate());
    auto* next = static_cast<unsigned char*>(pool.allocate());
    std::memset(block, 0x11, 64);
    std::memset(next, 0x22, 64);
    pool.deallocate(block);
    CHECK(filled(block, 16, 64, md::kFreedFill));
    CHECK(filled(next, 0, 64, 0x22));
    pool.reset();
    CHECK(filled(next, 0, 64, md::kFreedFill));

    ge::SharedPool shared(kTag, 48, 4);
    auto* shared_block = static_cast<unsigned char*>(shared.allocate());
    std::memset(shared_block, 0x33, 48);
    shared.deallocate(shared_block);
    CHECK(filled(shared_block, 0, 48, md::kFreedFill));
}

#        if GE_REPLACE_NEW_DELETE  // mimalloc
TEST_CASE("Debug: mimalloc fills a heap block that is used again")
{
    // Its own debug mode, which the engine relies on (kNewFill): an upgrade must keep it.
    void* block = debug_alloc<kTag>(64);
    std::memset(block, 0x11, 64);
    debug_free<kTag>(block, 64);
    static void* blocks[8192];
    bool again = false;
    for (void*& b : blocks) {
        b = debug_alloc<kTag>(64);
        if (b == block) {
            again = true;
            CHECK(filled(static_cast<unsigned char*>(b), 0, 64, md::kNewFill));
        }
    }
    for (void* b : blocks) {
        debug_free<kTag>(b, 64);
    }
    CHECK(again);
}
#        endif
#    endif  // GE_MEMORY_FILL

#endif  // GE_MEMORY_DETAIL
