// F5.7: what ge/os/Thread.h promises. Usage examples: threads_example_test.cpp.

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <xmmintrin.h>

#include "ge/base/Assert.h"
#include "ge/base/Compiler.h"
#include "ge/base/FiberContext.h"
#include "ge/os/Futex.h"
#include "ge/os/Thread.h"
#include "ge/test/DeathTest.h"

#if defined(_WIN32)
#    include <windows.h>
#else
#    include <pthread.h>
#    include <sched.h>
#    include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX sigaction, not in <csignal>
#    include <sys/resource.h>
#    include <unistd.h>

#    include <cstdio>
#endif

#if defined(__has_feature)
#    if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#        define GE_TEST_SANITIZED 1
#    endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#    define GE_TEST_SANITIZED 1
#endif
#if !defined(GE_TEST_SANITIZED)
#    define GE_TEST_SANITIZED 0
#endif

using ge::u32;
using ge::u64;
using ge::u8;
using ge::usize;
using ge::os::CpuSet;
using ge::os::Thread;
using ge::os::ThreadDesc;
using ge::os::ThreadPriority;

namespace {

// Runs body on a new Thread made from desc, and waits for it.
template <typename Body>
void run_on_thread(ThreadDesc desc, Body& body)
{
    desc.entry = [](void* data) { (*static_cast<Body*>(data))(); };
    desc.user_data = &body;
    Thread thread;
    REQUIRE(thread.create(desc).has_value());
    CHECK_FALSE(thread.is_empty());
    thread.join();
    CHECK(thread.is_empty());
}

template <typename Body>
void run_on_thread(Body& body)
{
    run_on_thread(ThreadDesc{}, body);
}

#if defined(_WIN32)
bool is_wine()
{
    return GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
}
#endif

#if !defined(_WIN32)

cpu_set_t own_cpus()
{
    cpu_set_t set;
    CPU_ZERO(&set);
    REQUIRE(sched_getaffinity(0, sizeof(set), &set) == 0);
    return set;
}

// The CPUs this test process may use, read on the test's main thread.
const cpu_set_t& process_cpus()
{
    static const cpu_set_t set = own_cpus();
    return set;
}

int first_cpu(const cpu_set_t& set)
{
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &set)) {
            return cpu;
        }
    }
    return -1;
}

bool same_cpus(const cpu_set_t& a, const cpu_set_t& b)
{
    return CPU_EQUAL(&a, &b);
}

int own_nice()
{
    return getpriority(PRIO_PROCESS, static_cast<id_t>(gettid()));
}

usize mapping_count()
{
    FILE* maps = std::fopen("/proc/self/maps", "r");
    REQUIRE(maps != nullptr);
    usize lines = 0;
    for (int c = std::fgetc(maps); c != EOF; c = std::fgetc(maps)) {
        lines += c == '\n' ? 1 : 0;
    }
    std::fclose(maps);
    return lines;
}

#endif

// Stack bytes between this frame and the lowest address the thread can use.
GE_NOINLINE usize stack_left()
{
    volatile u8 here = 0;
    const auto address = reinterpret_cast<std::uintptr_t>(&here);
#if defined(_WIN32)
    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    // The reservation's low end holds the guard page, the guarantee, and one page
    // Windows never commits.
    ULONG guarantee = 0;
    SetThreadStackGuarantee(&guarantee);
    const usize reserved_at_end = usize{guarantee} + 2 * usize{4096};
    return address - low - reserved_at_end;
#else
    pthread_attr_t attributes;
    REQUIRE(pthread_getattr_np(pthread_self(), &attributes) == 0);
    void* low = nullptr;
    usize size = 0;
    pthread_attr_getstack(&attributes, &low, &size);
    pthread_attr_destroy(&attributes);
    return address - reinterpret_cast<std::uintptr_t>(low);
#endif
}

// Touches the stack down to bytes below this frame, a page at a time.
GE_NOINLINE u32 use_stack(usize bytes)
{
    constexpr usize kFrame = 4096;
    volatile u8 frame[kFrame];
    frame[0] = 1;
    frame[kFrame - 1] = 1;
    return bytes > kFrame ? use_stack(bytes - kFrame) + frame[0] : frame[kFrame - 1];
}

}  // namespace

// --- CpuSet ----------------------------------------------------------------------------

TEST_CASE("CpuSet: add, contains, count, is_empty")
{
    static_assert(CpuSet{}.count() == 0 && CpuSet{}.is_empty());
    constexpr CpuSet kSome = [] {
        CpuSet set;
        for (const u32 cpu : {0u, 1u, 63u, 64u, 200u, CpuSet::kMaxCpus - 1}) {
            set.add(cpu);
        }
        set.add(64);  // twice: still one CPU
        return set;
    }();
    static_assert(kSome.count() == 6);
    CHECK(kSome.count() == 6);
    CHECK(!kSome.is_empty());
    CHECK(kSome.contains(63));
    CHECK(kSome.contains(64));
    CHECK(!kSome.contains(2));
    CHECK(!kSome.contains(CpuSet::kMaxCpus));  // out of range: not in any set

    CpuSet all;
    for (u32 cpu = 0; cpu < CpuSet::kMaxCpus; ++cpu) {
        all.add(cpu);
    }
    CHECK(all.count() == CpuSet::kMaxCpus);
}

// --- Starting and joining ------------------------------------------------------------

TEST_CASE("thread: runs the entry once with its user data; join() empties the object")
{
    std::atomic<u32> runs{0};
    Thread thread;
    CHECK(thread.is_empty());
    REQUIRE(thread
                .create({.entry = [](void* data) { static_cast<std::atomic<u32>*>(data)->fetch_add(1); },
                         .user_data = &runs})
                .has_value());
    CHECK_FALSE(thread.is_empty());
    thread.join();
    CHECK(thread.is_empty());
    CHECK(runs.load() == 1);
    thread.join();  // empty: does nothing
    CHECK(thread.is_empty());
}

TEST_CASE("thread: writes before create() reach the entry; the entry's writes are visible after join()")
{
    struct Shared {
        u32 before = 0;
        u32 seen = 0;
        u32 after = 0;
    } shared;
    for (u32 i = 1; i <= 100; ++i) {
        shared.before = i;  // plain writes: create() and join() must order them
        Thread thread;
        REQUIRE(thread
                    .create({.entry =
                                 [](void* data) {
                                     auto& s = *static_cast<Shared*>(data);
                                     s.seen = s.before;
                                     s.after = s.before * 2;
                                 },
                             .user_data = &shared})
                    .has_value());
        thread.join();
        CHECK(shared.seen == i);
        CHECK(shared.after == i * 2);
    }
}

TEST_CASE("thread: an object can be used again after join()")
{
    u32 runs = 0;
    Thread thread;
    for (u32 i = 0; i < 3; ++i) {
        REQUIRE(
            thread.create({.entry = [](void* data) { ++*static_cast<u32*>(data); }, .user_data = &runs}).has_value());
        thread.join();
    }
    CHECK(runs == 3);
}

TEST_CASE("thread: many threads at once, and many one after another")
{
    constexpr u32 kAtOnce = 32;
    std::atomic<u32> runs{0};
    const auto count = [](void* data) { static_cast<std::atomic<u32>*>(data)->fetch_add(1); };
    Thread threads[kAtOnce];
    for (Thread& thread : threads) {
        REQUIRE(thread.create({.entry = count, .user_data = &runs, .stack_size = 64 * usize{1024}}).has_value());
    }
    for (Thread& thread : threads) {
        thread.join();
    }
    for (u32 i = 0; i < 200; ++i) {
        Thread thread;
        REQUIRE(thread.create({.entry = count, .user_data = &runs, .stack_size = 64 * usize{1024}}).has_value());
        thread.join();
    }
    CHECK(runs.load() == kAtOnce + 200);
}

#if !defined(_WIN32)
TEST_CASE("thread: a finished thread leaves no mapping behind (stack, signal stack)")
{
    if (std::getenv("GE_EMULATED_CPU") != nullptr) {
        // Intel SDE (tests/build) maps memory of its own as threads come and go: +12
        // after 10 threads, +41 after 1000, where the native count stays at +0.
        MESSAGE("not under an emulated CPU: the emulator's own mappings grow; checked in the native run");
        return;
    }
    const auto nothing = [](void*) {};
    {  // glibc keeps a cache of stacks: fill it first
        Thread thread;
        REQUIRE(thread.create({.entry = nothing}).has_value());
        thread.join();
    }
    const usize before = mapping_count();
    for (u32 i = 0; i < 100; ++i) {
        Thread thread;
        REQUIRE(thread.create({.entry = nothing}).has_value());
        thread.join();
    }
    CHECK(mapping_count() <= before + 2);
}
#endif

// --- What every thread gets before its entry -----------------------------------------

TEST_CASE("thread: base's start hook ran: the thread has a fiber context and FTZ/DAZ on")
{
    struct Seen {
        bool has_context = false;
        unsigned mxcsr = 0;
    } seen;
    auto body = [&] {
        seen.has_context = ge::current_fiber_context() != nullptr;
        seen.mxcsr = _mm_getcsr();
    };
    run_on_thread(body);
    CHECK(seen.has_context);
    CHECK((seen.mxcsr & 0x8040u) == 0x8040u);
}

TEST_CASE("thread: the name debuggers show, cut after 31 characters")
{
    const char* const long_name = "a thread name of exactly forty characters";
    char seen[64] = {};
    auto body = [&] {
#if defined(_WIN32)
        wchar_t* description = nullptr;
        if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &description)) && description != nullptr) {
            for (usize i = 0; i + 1 < sizeof(seen) && description[i] != 0; ++i) {
                seen[i] = static_cast<char>(description[i]);
            }
            LocalFree(description);
        }
#else
        pthread_getname_np(pthread_self(), seen, sizeof(seen));
#endif
    };
    run_on_thread({.name = long_name}, body);
#if defined(_WIN32)
    if (is_wine() && seen[0] == '\0') {
        MESSAGE("Wine does not keep thread descriptions; checked on real Windows only");
        return;
    }
    CHECK(std::strlen(seen) == Thread::kMaxNameLength);
    CHECK(std::strncmp(seen, long_name, Thread::kMaxNameLength) == 0);
#else
    CHECK(std::strlen(seen) == 15);  // the kernel keeps 15 characters
    CHECK(std::strncmp(seen, long_name, 15) == 0);
#endif
}

TEST_CASE("thread: the stack holds at least the size asked for")
{
    for (const usize size : {64 * usize{1024}, usize{100'000}, 256 * usize{1024}, usize{0}}) {
        CAPTURE(size);
        const usize asked = size != 0 ? size : ThreadDesc{}.stack_size;  // 0: the default
        usize left = 0;
        auto body = [&] {
            left = stack_left();
            use_stack(asked - 8 * usize{1024});  // the entry's own frames take a little
        };
        ThreadDesc desc;
        if (size != 0) {
            desc.stack_size = size;
        }
        run_on_thread(desc, body);
        CHECK(left >= asked);
    }
}

#if !defined(_WIN32)
TEST_CASE("thread: an alternate signal stack is installed, of the size agreed for crash reports")
{
    stack_t seen{};
    seen.ss_flags = SS_DISABLE;
    auto body = [&] { sigaltstack(nullptr, &seen); };
    run_on_thread(body);
    CHECK((seen.ss_flags & SS_DISABLE) == 0);
    usize wanted = 16 * usize{1024};
#    if defined(_SC_SIGSTKSZ)
    const long kernel_minimum = sysconf(_SC_SIGSTKSZ);
    if (kernel_minimum > 0 && static_cast<usize>(kernel_minimum) > wanted) {
        wanted = static_cast<usize>(kernel_minimum);
    }
#    endif
    CHECK(seen.ss_size >= wanted + 5 * usize{1024});
}
#else
TEST_CASE("thread: 32 KB of stack is kept for an overflow handler (SetThreadStackGuarantee)")
{
    ULONG guarantee = 0;
    auto body = [&] { SetThreadStackGuarantee(&guarantee); };  // asking with 0 only reads it
    run_on_thread(body);
    if (is_wine() && guarantee == 0) {
        MESSAGE("Wine 6 ignores the stack guarantee; checked on real Windows only");
        return;
    }
    CHECK(guarantee >= 32 * 1024);
}
#endif

// --- Priority ------------------------------------------------------------------------

TEST_CASE("thread: priority")
{
#if defined(_WIN32)
    int seen = THREAD_PRIORITY_ERROR_RETURN;
    auto body = [&] { seen = GetThreadPriority(GetCurrentThread()); };
    run_on_thread({.priority = ThreadPriority::low}, body);
    CHECK(seen == THREAD_PRIORITY_LOWEST);
    run_on_thread({.priority = ThreadPriority::normal}, body);
    CHECK(seen == THREAD_PRIORITY_NORMAL);
    run_on_thread({.priority = ThreadPriority::high}, body);
    CHECK(seen == THREAD_PRIORITY_HIGHEST);
#else
    const int creator = own_nice();
    int seen = 0;
    auto body = [&] { seen = own_nice(); };
    run_on_thread({.priority = ThreadPriority::low}, body);
    CHECK(seen == (creator + 5 < 19 ? creator + 5 : 19));
    run_on_thread({.priority = ThreadPriority::normal}, body);
    CHECK(seen == creator);
    run_on_thread({.priority = ThreadPriority::high}, body);
    CHECK(seen <= creator);  // usually refused: an ordinary user cannot raise priority
#endif
}

// --- Affinity ------------------------------------------------------------------------

#if !defined(_WIN32)

TEST_CASE("thread: affinity is the CPUs asked for")
{
    const int cpu = first_cpu(process_cpus());
    REQUIRE(cpu >= 0);
    CpuSet cpus;
    cpus.add(static_cast<u32>(cpu));
    cpu_set_t seen;
    auto body = [&] { seen = own_cpus(); };
    run_on_thread({.affinity = cpus}, body);
    CHECK(CPU_COUNT(&seen) == 1);
    CHECK(CPU_ISSET(cpu, &seen));
}

TEST_CASE("thread: an empty affinity is the process's CPUs, even when the creator is pinned")
{
    const cpu_set_t& all = process_cpus();
    const int cpu = first_cpu(all);
    REQUIRE(cpu >= 0);
    CpuSet one;
    one.add(static_cast<u32>(cpu));

    cpu_set_t seen;
    CPU_ZERO(&seen);
    auto child = [&] { seen = own_cpus(); };
    auto pinned_creator = [&] { run_on_thread(child); };  // created with an empty affinity
    run_on_thread({.affinity = one}, pinned_creator);
    CHECK(same_cpus(seen, all));
}

TEST_CASE("thread: an affinity the OS refuses still starts the thread, on the process's CPUs")
{
    CpuSet missing;
    missing.add(CpuSet::kMaxCpus - 1);  // no machine this runs on has 1024 CPUs
    bool ran = false;
    cpu_set_t seen;
    auto body = [&] {
        ran = true;
        seen = own_cpus();
    };
    run_on_thread({.affinity = missing}, body);
    CHECK(ran);
    CHECK(same_cpus(seen, process_cpus()));
}

TEST_CASE("this_thread::set_affinity changes the calling thread's CPUs and reports a refusal")
{
    const int cpu = first_cpu(process_cpus());
    REQUIRE(cpu >= 0);
    CpuSet one;
    one.add(static_cast<u32>(cpu));
    CpuSet missing;
    missing.add(CpuSet::kMaxCpus - 1);

    struct Seen {
        bool one_ok = false;
        cpu_set_t one_cpus;
        bool any_ok = false;
        cpu_set_t any_cpus;
        ge::Result<void> refused = {};
        cpu_set_t after_refusal;
    } seen;
    auto body = [&] {
        seen.one_ok = ge::os::this_thread::set_affinity(one).has_value();
        seen.one_cpus = own_cpus();
        seen.refused = ge::os::this_thread::set_affinity(missing);
        seen.after_refusal = own_cpus();
        seen.any_ok = ge::os::this_thread::set_affinity(CpuSet{}).has_value();
        seen.any_cpus = own_cpus();
    };
    run_on_thread(body);
    CHECK(seen.one_ok);
    CHECK(CPU_COUNT(&seen.one_cpus) == 1);
    CHECK(CPU_ISSET(cpu, &seen.one_cpus));
    REQUIRE_FALSE(seen.refused.has_value());
    CHECK(seen.refused.error().code == ge::ErrorCode::invalid_argument);
    CHECK(same_cpus(seen.after_refusal, seen.one_cpus));  // a refusal changes nothing
    CHECK(seen.any_ok);
    CHECK(same_cpus(seen.any_cpus, process_cpus()));
}

#else

namespace {

// The CPU set IDs the calling thread selected; 0 entries when it selected none.
ULONG selected_cpu_sets(ULONG* ids, ULONG capacity)
{
    ULONG count = 0;
    if (GetThreadSelectedCpuSets(GetCurrentThread(), ids, capacity, &count) == FALSE) {
        return ~0ul;
    }
    return count;
}

}  // namespace

TEST_CASE("thread: affinity selects the CPU sets asked for")
{
    CpuSet cpus;
    cpus.add(0);
    if (is_wine()) {
        // Wine 6 has no CPU sets: the request is refused and the thread still runs.
        bool ran = false;
        auto body = [&] { ran = true; };
        run_on_thread({.affinity = cpus}, body);
        CHECK(ran);
        MESSAGE("Wine 6 has no CPU sets; the selection is checked on real Windows only");
        return;
    }
    ULONG ids[4] = {};
    ULONG count = ~0ul;
    auto body = [&] { count = selected_cpu_sets(ids, 4); };
    run_on_thread({.affinity = cpus}, body);
    CHECK(count == 1);
    run_on_thread(body);  // empty: no selection, any CPU
    CHECK(count == 0);
}

TEST_CASE("this_thread::set_affinity selects CPU sets and reports a refusal")
{
    CpuSet one;
    one.add(0);
    CpuSet missing;
    missing.add(CpuSet::kMaxCpus - 1);
    const bool wine = is_wine();
    struct Seen {
        ge::Result<void> one = {};
        ULONG one_count = ~0ul;
        ge::Result<void> refused = {};
        bool any_ok = false;
        ULONG any_count = ~0ul;
    } seen;
    auto body = [&] {
        ULONG ids[4] = {};
        seen.one = ge::os::this_thread::set_affinity(one);
        seen.refused = ge::os::this_thread::set_affinity(missing);
        seen.any_ok = ge::os::this_thread::set_affinity(CpuSet{}).has_value();
        if (!wine) {
            seen.one_count = selected_cpu_sets(ids, 4);  // after clearing: none
            seen.any_count = seen.one_count;
            (void)ge::os::this_thread::set_affinity(one);
            seen.one_count = selected_cpu_sets(ids, 4);
        }
    };
    run_on_thread(body);
    REQUIRE_FALSE(seen.refused.has_value());
    CHECK(seen.any_ok);
    if (wine) {
        // Wine 6 has no CPU sets: every request is refused as unsupported.
        REQUIRE_FALSE(seen.one.has_value());
        CHECK(seen.one.error().code == ge::ErrorCode::unsupported);
        CHECK(seen.refused.error().code == ge::ErrorCode::unsupported);
        MESSAGE("Wine 6 has no CPU sets; the selection is checked on real Windows only");
        return;
    }
    CHECK(seen.refused.error().code == ge::ErrorCode::invalid_argument);
    CHECK(seen.one.has_value());
    CHECK(seen.one_count == 1);
    CHECK(seen.any_count == 0);
}

#endif

// --- this_thread ---------------------------------------------------------------------

TEST_CASE("this_thread::id is the OS's ID and differs between threads")
{
    // Both threads stay alive until both have looked, so the OS cannot reuse an ID.
    struct Shared {
        std::atomic<u32> arrived{0};
        std::atomic<u32> release{0};
        u32 ids[2] = {};
        u32 os_ids[2] = {};
    } shared;
    struct Slot {
        Shared* shared;
        u32 index;
    } slots[2] = {{&shared, 0}, {&shared, 1}};
    const auto entry = [](void* data) {
        const Slot& slot = *static_cast<Slot*>(data);
        Shared& s = *slot.shared;
        s.ids[slot.index] = ge::os::this_thread::id();
#if defined(_WIN32)
        s.os_ids[slot.index] = static_cast<u32>(GetCurrentThreadId());
#else
        s.os_ids[slot.index] = static_cast<u32>(gettid());
#endif
        s.arrived.fetch_add(1);
        while (s.release.load() == 0) {
            ge::os::futex_wait(s.release, 0);
        }
    };
    Thread threads[2];
    for (u32 i = 0; i < 2; ++i) {
        REQUIRE(threads[i].create({.entry = entry, .user_data = &slots[i]}).has_value());
    }
    while (shared.arrived.load() != 2) {
        ge::os::this_thread::yield();
    }
    shared.release.store(1);
    ge::os::futex_wake_all(shared.release);
    for (Thread& thread : threads) {
        thread.join();
    }
    CHECK(shared.ids[0] != 0);
    CHECK(shared.ids[0] == shared.os_ids[0]);
    CHECK(shared.ids[1] == shared.os_ids[1]);
    CHECK(shared.ids[0] != shared.ids[1]);
    CHECK(ge::os::this_thread::id() != shared.ids[0]);
}

TEST_CASE("this_thread::sleep sleeps at least as long as asked")
{
    using Clock = std::chrono::steady_clock;
    for (const u64 ms : {u64{1}, u64{20}}) {
        CAPTURE(ms);
        const Clock::time_point start = Clock::now();
        ge::os::this_thread::sleep(ms * 1'000'000);
        CHECK(Clock::now() - start >= std::chrono::milliseconds(ms));
    }
    const Clock::time_point start = Clock::now();
    ge::os::this_thread::sleep(0);
    CHECK(Clock::now() - start < std::chrono::milliseconds(50));
}

// --- Misuse --------------------------------------------------------------------------

namespace {

std::atomic<u32> g_never{0};

void wait_forever(void*)
{
    for (;;) {
        ge::os::futex_wait(g_never, 0);
    }
}

void destroy_without_join()
{
    Thread thread;
    if (!thread.create({.entry = &wait_forever}).has_value()) {
        std::fputs("create failed\n", stderr);
        return;
    }
}  // ~Thread: fatal

}  // namespace

TEST_CASE("thread: destroying a Thread that was not joined is a fatal error")
{
    GE_EXPECT_DEATH(destroy_without_join(), "destroyed without join()");
}

#if GE_ENABLE_ASSERTS

namespace {

void create_twice()
{
    Thread thread;
    if (!thread.create({.entry = &wait_forever}).has_value()) {
        return;
    }
    (void)thread.create({.entry = &wait_forever});
}

void create_without_entry()
{
    Thread thread;
    (void)thread.create({});
}

// The thread often runs before create() returns (always under TSan), so this also
// checks that the handle is stored before the thread starts.
void join_itself()
{
    struct Self {
        Thread thread;
        std::atomic<u32> returned{0};
    };
    static Self self;  // static: never destroyed, the child process ends first
    (void)self.thread.create({.entry =
                                  [](void* data) {
                                      auto& s = *static_cast<Self*>(data);
                                      s.thread.join();  // must assert
                                      s.returned.store(1);
                                      ge::os::futex_wake_all(s.returned);
                                  },
                              .user_data = &self});
    // If the assert does not fire, fail at once instead of hanging the test.
    constexpr u64 kTenSeconds = 10'000'000'000;
    ge::os::futex_wait_for(self.returned, 0, kTenSeconds);
    std::fputs(self.returned.load() != 0 ? "join() on its own thread returned\n" : "no assert within 10 s\n", stderr);
}

}  // namespace

TEST_CASE("thread: misuse is asserted")
{
    GE_EXPECT_DEATH(create_twice(), "on a Thread that is in use");
    GE_EXPECT_DEATH(create_without_entry(), "ThreadDesc::entry is required");
    GE_EXPECT_DEATH(join_itself(), "called by the thread itself");
}

#endif  // GE_ENABLE_ASSERTS

// --- Stack overflow: reported, not a silent death -----------------------------------
// Not with sanitizers, which install their own handlers.

#if !GE_TEST_SANITIZED

namespace {

GE_NOINLINE int recurse(volatile int* depth)
{
    volatile u8 frame[256];
    frame[0] = static_cast<u8>(*depth);
    *depth = *depth + 1;
    return *depth < 100'000'000 ? recurse(depth) + frame[0] : frame[0];
}

void overflowing_entry(void*)
{
    volatile int depth = 0;
    recurse(&depth);
}

#    if defined(_WIN32)

// The 32 KB guarantee must leave an overflow handler this much stack.
constexpr usize kHandlerStack = 16 * usize{1024};
bool g_use_handler_stack = false;

GE_NOINLINE void use_handler_stack()
{
    volatile u8 frame[kHandlerStack];
    for (usize i = 0; i < kHandlerStack; i += 512) {
        frame[i] = 1;
    }
}

LONG CALLBACK report_overflow(EXCEPTION_POINTERS* info)
{
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_STACK_OVERFLOW) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    static const char text[] = "handler: thread stack overflow\n";
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, static_cast<DWORD>(sizeof(text) - 1), &written, nullptr);
    if (g_use_handler_stack) {
        use_handler_stack();  // without the guarantee this faults, and the exit code is wrong
    }
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(ge::kAssertExitCode));
    return EXCEPTION_CONTINUE_SEARCH;
}

void install_overflow_handler()
{
    g_use_handler_stack = !is_wine();  // Wine 6 ignores the guarantee
    AddVectoredExceptionHandler(1, &report_overflow);
}

#    else

// The handler runs on the alternate stack Thread installed: the test installs none.
void report_overflow(int, siginfo_t*, void*)
{
    stack_t stack{};
    sigaltstack(nullptr, &stack);
    if ((stack.ss_flags & SS_ONSTACK) != 0) {
        static const char text[] = "handler: thread stack overflow\n";
        (void)!write(STDERR_FILENO, text, sizeof(text) - 1);
        _exit(ge::kAssertExitCode);
    }
    _exit(1);
}

void install_overflow_handler()
{
    struct sigaction action{};
    action.sa_sigaction = &report_overflow;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &action, nullptr);
    sigaction(SIGBUS, &action, nullptr);
}

#    endif

void overflow_a_thread()
{
    install_overflow_handler();
    Thread thread;
    if (thread.create({.entry = &overflowing_entry, .stack_size = 256 * usize{1024}}).has_value()) {
        thread.join();
    }
    std::fputs("the overflow was not caught\n", stderr);
}

}  // namespace

TEST_CASE("thread: a stack overflow reaches a handler with room to report it")
{
    GE_EXPECT_DEATH(overflow_a_thread(), "handler: thread stack overflow");
}

#endif  // !GE_TEST_SANITIZED
