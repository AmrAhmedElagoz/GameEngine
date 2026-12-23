// F5.8, D11: the fiber test suite. Every fiber backend must pass it on both OSes;
// the M1 backend decision is based on it. Usage examples: fiber_example_test.cpp.

#include <doctest/doctest.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include <xmmintrin.h>

#include "ge/base/Assert.h"
#include "ge/base/Compiler.h"
#include "ge/os/Fiber.h"
#include "ge/test/DeathTest.h"

#if defined(_WIN32)
#    include <windows.h>
#else
#    include <csignal>
#    include <unistd.h>
#endif

#if defined(__has_feature)
#    if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#        define GE_TEST_SANITIZED 1
#    endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#    define GE_TEST_SANITIZED 1
#endif

using ge::u16;
using ge::u32;
using ge::u8;
using ge::usize;
using ge::os::Fiber;
using ge::os::FiberStackBounds;
using ge::os::switch_fiber;

namespace {

// A fiber that runs body once, then switches back for good. body gets the fiber
// and its caller, so it can switch in between.
struct Script {
    Fiber caller;
    Fiber fiber;
    void (*body)(Script&) = nullptr;
    void* data = nullptr;
    int step = 0;

    explicit Script(void (*run)(Script&), void* user = nullptr, usize stack_size = 64 * usize{1024})
        : body(run), data(user)
    {
        CHECK(caller.adopt_thread().has_value());
        CHECK(
            fiber.create({.entry = &main, .user_data = this, .stack_size = stack_size, .name = "script"}).has_value());
    }
    void resume() { switch_fiber(caller, fiber); }
    void yield() { switch_fiber(fiber, caller); }

    [[noreturn]] static void main(void* user_data, void*)
    {
        auto& script = *static_cast<Script*>(user_data);
        script.body(script);
        for (;;) {
            script.yield();
        }
    }
};

constexpr u32 kMxcsrModes = 0xFFC0;  // everything but the sticky exception flags

u32 mxcsr_modes()
{
    return static_cast<u32>(_mm_getcsr()) & kMxcsrModes;
}

#if GE_COMPILER_CLANG || GE_COMPILER_GCC
u16 x87_control()
{
    u16 word = 0;
    asm volatile("fnstcw %0" : "=m"(word));
    return word;
}
void set_x87_control(u16 word)
{
    asm volatile("fldcw %0" : : "m"(word));
}
#endif

}  // namespace

TEST_CASE("fiber: the backend has a name")
{
    CHECK(std::strcmp(ge::os::fiber_backend_name(), "fcontext") == 0);
}

// --- What a switch keeps ------------------------------------------------------------

namespace {

struct LocalsInput {
    volatile std::uint64_t i[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    volatile double f[12] = {1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, 9.5, 10.5, 11.5, 12.5};
    std::uint64_t result = 0;
};

// Keeps enough values live across step() to use every callee-saved register: rbx,
// rbp, r12-r15, and on Windows rdi, rsi and xmm6-15.
template <class Step>
std::uint64_t mix_locals(const LocalsInput& in, Step&& step)
{
    std::uint64_t i[8];
    double f[12];
    for (int k = 0; k < 8; ++k) {
        i[k] = in.i[k];
    }
    for (int k = 0; k < 12; ++k) {
        f[k] = in.f[k];
    }
    for (int round = 0; round < 100; ++round) {
        step();
        for (int k = 0; k < 8; ++k) {
            i[k] = i[k] * 3 + static_cast<std::uint64_t>(k);
        }
        for (int k = 0; k < 12; ++k) {
            f[k] = f[k] * 0.5 + k;
        }
    }
    std::uint64_t hash = 0;
    for (const std::uint64_t value : i) {
        hash = hash * 31 + value;
    }
    for (const double value : f) {
        std::uint64_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        hash = hash * 31 + bits;
    }
    return hash;
}

}  // namespace

TEST_CASE("fiber: integer and floating-point locals survive switches")
{
    LocalsInput outer;
    LocalsInput inner;
    for (int k = 0; k < 8; ++k) {
        inner.i[k] = 100 + static_cast<std::uint64_t>(k);
        inner.f[k] = 1000.25 + k;
    }
    Script script(
        [](Script& s) {
            auto& in = *static_cast<LocalsInput*>(s.data);
            in.result = mix_locals(in, [&s] { s.yield(); });
        },
        &inner);
    script.resume();  // from here both loops take turns, each holding live values
    outer.result = mix_locals(outer, [&script] { script.resume(); });

    CHECK(outer.result == mix_locals(outer, [] {}));
    CHECK(inner.result == mix_locals(inner, [] {}));
}

// fcontext is built with BOOST_USE_TSX: a switch does not carry the floating-point
// mode, so a fiber runs with its thread's (Fiber.h).
TEST_CASE("fiber: a fiber runs with the floating-point mode of the thread that resumes it")
{
    const unsigned saved = _mm_getcsr();
#if GE_COMPILER_CLANG || GE_COMPILER_GCC
    const u16 saved_x87 = x87_control();
#endif
    struct Seen {
        u32 mxcsr = 0;
        u16 x87 = 0;
    } seen;
    Script script(
        [](Script& s) {
            auto& out = *static_cast<Seen*>(s.data);
            out.mxcsr = mxcsr_modes();
#if GE_COMPILER_CLANG || GE_COMPILER_GCC
            out.x87 = x87_control();
#endif
        },
        &seen);

    // Set after create(): what counts is the thread's mode when the fiber runs.
    _mm_setcsr(0x1F80 | 0x6000);  // FTZ/DAZ off, round toward zero
#if GE_COMPILER_CLANG || GE_COMPILER_GCC
    set_x87_control(static_cast<u16>(saved_x87 | 0x0C00));  // round toward zero
#endif
    script.resume();
#if GE_COMPILER_CLANG || GE_COMPILER_GCC
    set_x87_control(saved_x87);
    CHECK((seen.x87 & 0x0C00) == 0x0C00);
#endif
    _mm_setcsr(saved);
    CHECK(seen.mxcsr == (0x1F80 | 0x6000));
}

TEST_CASE("fiber: the sticky exception flags belong to the thread, not the fiber")
{
    constexpr u32 kInexact = 0x20;
    const unsigned saved = _mm_getcsr();
    _mm_setcsr(saved & ~0x3Fu);
    Script script([](Script& s) {
        _mm_setcsr(_mm_getcsr() | kInexact);  // what any rounded result leaves behind
        s.yield();
    });
    script.resume();
    const bool flag_seen = (_mm_getcsr() & kInexact) != 0;  // no assert: only the modes are checked
    script.resume();
    _mm_setcsr(saved);
    CHECK(flag_seen);
}

// --- The stack ------------------------------------------------------------------------

namespace {

// Uses a frame of Bytes and stores its lowest address.
template <usize Bytes>
GE_NOINLINE void touch_frame(std::uintptr_t& lowest)
{
    volatile u8 frame[Bytes];
    for (usize i = 0; i < Bytes; i += 512) {
        frame[i] = static_cast<u8>(i);
    }
    lowest = reinterpret_cast<std::uintptr_t>(&frame[0]);
}

struct StackUse {
    std::uintptr_t lowest = 0;
    std::uintptr_t local = 0;
    bool aligned = false;
};

}  // namespace

TEST_CASE("fiber: code runs on the fiber's own stack and can use all of it")
{
    StackUse use;
    Script script(
        [](Script& s) {
            auto& out = *static_cast<StackUse*>(s.data);
            alignas(16) volatile u8 local[16] = {};
            out.local = reinterpret_cast<std::uintptr_t>(&local[0]);
            out.aligned = out.local % 16 == 0;
            // One frame of 56 KB in a 64 KB stack: on Windows the compiler's stack
            // probes (__chkstk) read the limits the switch put in the TIB.
            touch_frame<56 * 1024>(out.lowest);
        },
        &use);
    const FiberStackBounds bounds = script.fiber.stack_bounds();
    const auto low = reinterpret_cast<std::uintptr_t>(bounds.low);
    const auto high = reinterpret_cast<std::uintptr_t>(bounds.high);
    CHECK(high - low >= 64 * 1024);
    CHECK(low % 4096 == 0);

    script.resume();
    CHECK(use.aligned);
#if !GE_TEST_SANITIZED  // ASan may keep locals in a fake stack elsewhere
    CHECK(use.local >= low);
    CHECK(use.local < high);
    CHECK(use.lowest >= low);
    CHECK(use.lowest < use.local);
#endif
    CHECK(script.caller.stack_bounds().low == nullptr);  // an adopted thread
}

TEST_CASE("fiber: stack sizes are rounded up to whole pages")
{
    Fiber fiber;
    REQUIRE(fiber.create({.entry = [](void*, void*) {}, .stack_size = 20001}).has_value());
    const FiberStackBounds bounds = fiber.stack_bounds();
    const auto size = static_cast<usize>(static_cast<const u8*>(bounds.high) - static_cast<const u8*>(bounds.low));
    CHECK(size >= 20001);
    CHECK(size % 4096 == 0);
}

// --- Lifetime -------------------------------------------------------------------------

TEST_CASE("fiber: fibers and adopted threads can be created again after destroy()")
{
    // More rounds than stacks fit in memory if destroy() leaked them (64 GB).
    int runs = 0;
    for (int i = 0; i < 1000; ++i) {
        Script script([](Script& s) { ++*static_cast<int*>(s.data); }, &runs, 1024 * usize{1024});
        script.resume();
    }
    CHECK(runs == 1000);

    Fiber fiber;
    fiber.destroy();  // empty: does nothing
    CHECK(fiber.is_empty());
    CHECK(fiber.stack_bounds().low == nullptr);
    CHECK(fiber.stack_bounds().high == nullptr);
}

// --- Migration between threads ----------------------------------------------------------

namespace {

// Jobs that wait all the time and change workers every time: a worker never takes a
// job it ran last, so the test does not depend on timing or on the number of cores.
// A worker hands a job back only after the job's switch has finished: the rule in
// Fiber.h.
struct MovingJob {
    Fiber fiber;
    Fiber* worker = nullptr;
    std::atomic<bool> available{true};
    bool finished = false;
    int rounds = 0;
    double value = 0;
    int moves = 0;
};

constexpr int kRounds = 500;

[[noreturn]] void moving_job_main(void* user_data, void*)
{
    auto& job = *static_cast<MovingJob*>(user_data);
    double value = 1.0;  // stays in registers and on the stack across the moves
    const Fiber* last = job.worker;
    for (int i = 0; i < kRounds; ++i) {
        value = value * 0.75 + i;
        ++job.rounds;
        switch_fiber(job.fiber, *job.worker, &job);
        job.moves += job.worker != last ? 1 : 0;
        last = job.worker;
    }
    job.value = value;
    job.finished = true;
    for (;;) {
        switch_fiber(job.fiber, *job.worker, &job);
    }
}

}  // namespace

TEST_CASE("fiber: many fibers move between threads without losing state")
{
    constexpr int kJobs = 16;
    constexpr int kWorkers = 4;
    std::vector<MovingJob> jobs(kJobs);
    for (MovingJob& job : jobs) {
        REQUIRE(job.fiber.create({.entry = &moving_job_main, .user_data = &job, .name = "moving job"}).has_value());
    }

    std::atomic<int> unfinished{kJobs};
    std::vector<std::thread> workers;
    workers.reserve(kWorkers);
    for (int w = 0; w < kWorkers; ++w) {
        workers.emplace_back([&] {
            Fiber self;
            const bool adopted = self.adopt_thread().has_value();
            while (adopted && unfinished.load(std::memory_order_relaxed) > 0) {
                bool idle = true;
                for (MovingJob& job : jobs) {
                    if (!job.available.exchange(false, std::memory_order_acquire)) {
                        continue;
                    }
                    if (job.worker == &self) {  // ran here last: leave it to another worker
                        job.available.store(true, std::memory_order_release);
                        continue;
                    }
                    idle = false;
                    job.worker = &self;
                    auto& stopped = *static_cast<MovingJob*>(switch_fiber(self, job.fiber));
                    if (stopped.finished) {
                        unfinished.fetch_sub(1, std::memory_order_relaxed);
                    } else {
                        stopped.available.store(true, std::memory_order_release);
                    }
                }
                if (idle) {
                    std::this_thread::yield();
                }
            }
        });
    }
    for (std::thread& worker : workers) {
        worker.join();
    }

    double expected = 1.0;
    for (int i = 0; i < kRounds; ++i) {
        expected = expected * 0.75 + i;
    }
    for (const MovingJob& job : jobs) {
        CHECK(job.rounds == kRounds);
        CHECK(job.value == expected);
        CHECK(job.moves == kRounds);  // every wait ended on another thread
    }
}

// --- Misuse -----------------------------------------------------------------------------

TEST_CASE("fiber: an entry function that returns is a fatal error in every configuration")
{
    const auto run = [] {
        Fiber self;
        Fiber fiber;
        if (self.adopt_thread().has_value() && fiber.create({.entry = [](void*, void*) {}}).has_value()) {
            switch_fiber(self, fiber);
        }
    };
    GE_EXPECT_DEATH(run(), "a fiber's entry function returned");
}

#if GE_ENABLE_ASSERTS

namespace {

void empty_body(Script&)
{
}

void switch_to_self()
{
    Script script(&empty_body);
    switch_fiber(script.caller, script.caller);
}

void switch_to_empty()
{
    Script script(&empty_body);
    Fiber empty;
    switch_fiber(script.caller, empty);
}

void switch_from_suspended()
{
    Script script(&empty_body);
    switch_fiber(script.fiber, script.caller);
}

// The thread's fiber is suspended (the script's fiber runs); another thread resumes it.
void resume_adopted_elsewhere()
{
    Script script([](Script& s) {
        std::thread([&s] {
            Fiber other;
            if (other.adopt_thread().has_value()) {
                switch_fiber(other, s.caller);
            }
        }).join();
    });
    script.resume();
}

// A fiber changes the rounding mode and switches away without putting it back: the
// thread comes back from switch_fiber() with other control bits.
void change_rounding_and_switch()
{
    Script script([](Script& s) {
        _mm_setcsr(_mm_getcsr() ^ 0x2000);  // round down instead of to nearest
        s.yield();
    });
    script.resume();
}

#    if GE_COMPILER_CLANG || GE_COMPILER_GCC
void change_x87_and_switch()
{
    Script script([](Script& s) {
        set_x87_control(static_cast<u16>(x87_control() ^ 0x0C00));  // round toward zero
        s.yield();
    });
    script.resume();
}
#    endif

void destroy_running()
{
    Script script([](Script& s) { s.fiber.destroy(); });
    script.resume();
}

void destroy_adopted_elsewhere()
{
    Script script(&empty_body);
    std::thread([&script] { script.caller.destroy(); }).join();
}

void create_twice()
{
    Script script(&empty_body);
    (void)script.fiber.create({.entry = [](void*, void*) {}}).has_value();
}

}  // namespace

TEST_CASE("fiber: misuse of switch_fiber() is caught in Debug and Development")
{
    GE_EXPECT_DEATH(switch_to_self(), "to is running, or its last switch has not finished");
    GE_EXPECT_DEATH(switch_to_empty(), "to is empty");
    GE_EXPECT_DEATH(switch_from_suspended(), "from is not the running fiber");
    GE_EXPECT_DEATH(resume_adopted_elsewhere(), "resumed on another thread");
    GE_EXPECT_DEATH(change_rounding_and_switch(), "floating-point control bits");
#    if GE_COMPILER_CLANG || GE_COMPILER_GCC
    GE_EXPECT_DEATH(change_x87_and_switch(), "floating-point control bits");
#    endif
}

TEST_CASE("fiber: misuse of create() and destroy() is caught in Debug and Development")
{
    GE_EXPECT_DEATH(destroy_running(), "a running fiber was destroyed");
    GE_EXPECT_DEATH(destroy_adopted_elsewhere(), "destroyed on another thread");
    GE_EXPECT_DEATH(create_twice(), "a fiber that is in use");
}

#endif  // GE_ENABLE_ASSERTS

// --- Stack overflow (D11): the guard catches it and a handler can report it ----------------
// Not with sanitizers, which install their own handlers.

#if !GE_TEST_SANITIZED

namespace {

const Fiber* g_overflowing = nullptr;

#    if defined(_WIN32)

// How much stack an overflow handler may count on, and the guarantee that provides it.
constexpr usize kHandlerStack = 16 * usize{1024};
constexpr ULONG kGuarantee = 32 * 1024;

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
    static const char overflow[] = "handler: fiber stack overflow\n";
    static const char violation[] = "handler: access violation, not a stack overflow\n";
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    const bool overflowed = code == EXCEPTION_STACK_OVERFLOW;
    if (!overflowed && code != EXCEPTION_ACCESS_VIOLATION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), overflowed ? overflow : violation,
              static_cast<DWORD>(overflowed ? sizeof(overflow) - 1 : sizeof(violation) - 1), &written, nullptr);
    if (overflowed && g_use_handler_stack) {
        use_handler_stack();  // too little stack left: this faults, and the exit code is wrong
    }
    TerminateProcess(GetCurrentProcess(), overflowed ? static_cast<UINT>(ge::kAssertExitCode) : 1u);
    return EXCEPTION_CONTINUE_SEARCH;
}

void install_overflow_handler()
{
    // Wine 6 ignores the stack guarantee and always leaves the handler a page or two.
    g_use_handler_stack = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") == nullptr;
    AddVectoredExceptionHandler(1, &report_overflow);
}

#    else

void report_overflow(int, siginfo_t* info, void*)
{
    const auto address = reinterpret_cast<std::uintptr_t>(info->si_addr);
    const auto low = reinterpret_cast<std::uintptr_t>(g_overflowing->stack_bounds().low);
    if (address < low && low - address <= 64 * std::uintptr_t{1024}) {
        static const char text[] = "handler: fiber stack overflow\n";
        (void)!write(STDERR_FILENO, text, sizeof(text) - 1);
        _exit(ge::kAssertExitCode);
    }
    _exit(1);
}

void install_overflow_handler()
{
    // The thread start hook will give every engine thread such a stack (F5.7).
    static u8 signal_stack[64 * 1024];
    stack_t stack{};
    stack.ss_sp = signal_stack;
    stack.ss_size = sizeof(signal_stack);
    sigaltstack(&stack, nullptr);
    struct sigaction action{};
    action.sa_sigaction = &report_overflow;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &action, nullptr);
    sigaction(SIGBUS, &action, nullptr);
}

#    endif

GE_NOINLINE int recurse(volatile int* depth)
{
    volatile u8 frame[256];
    frame[0] = static_cast<u8>(*depth);
    *depth = *depth + 1;
    return *depth < 1'000'000 ? recurse(depth) + frame[0] : frame[0];
}

void overflow_a_fiber()
{
    install_overflow_handler();
    Script script([](Script& s) {
        volatile int depth = 0;
        s.step = recurse(&depth);
    });
    g_overflowing = &script.fiber;
    script.resume();
}

}  // namespace

TEST_CASE("fiber: a stack overflow hits the guard and a handler can report it")
{
    GE_EXPECT_DEATH(overflow_a_fiber(), "handler: fiber stack overflow");
}

#    if defined(_WIN32)

namespace {

void overflow_a_win32_fiber()
{
    install_overflow_handler();
    ConvertThreadToFiber(nullptr);
    void* fiber = CreateFiber(
        64 * SIZE_T{1024},
        [](void*) {
            // A Win32 fiber starts without a guarantee; ours start with one.
            ULONG guarantee = kGuarantee;
            if (SetThreadStackGuarantee(&guarantee) == FALSE) {
                std::fputs("SetThreadStackGuarantee failed\n", stderr);
            }
            volatile int depth = 0;
            (void)recurse(&depth);
        },
        nullptr);
    SwitchToFiber(fiber);
}

}  // namespace

// The reference for the test above. If this one fails too, the handler or the test is
// wrong; if only the one above fails, our stack layout or switch is.
TEST_CASE("fiber: reference: the same overflow on a Win32 fiber is reported the same way")
{
    GE_EXPECT_DEATH(overflow_a_win32_fiber(), "handler: fiber stack overflow");
}

#    endif

#endif

// --- Windows: what the OS sees of a fiber's stack --------------------------------------------

#if defined(_WIN32)

namespace {

struct TibFields {
    std::uintptr_t base = 0;
    std::uintptr_t limit = 0;
    ULONG guarantee = 1;
    bool exception_handled = false;
};

// The calling thread's SetThreadStackGuarantee value; asking for 0 only reads it.
ULONG stack_guarantee()
{
    ULONG bytes = 0;
    return SetThreadStackGuarantee(&bytes) != FALSE ? bytes : ~0ul;
}

const NT_TIB& tib()
{
    return *reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
}

GE_NOINLINE bool raise_and_handle()
{
    __try {
        RaiseException(0xE0000001, 0, 0, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
    return false;
}

}  // namespace

TEST_CASE("fiber: Windows sees the fiber's stack, and structured exceptions work on it")
{
    const auto thread_base = reinterpret_cast<std::uintptr_t>(tib().StackBase);
    ULONG wanted = 64 * 1024;  // the thread's own; differs from the fiber's
    CHECK(SetThreadStackGuarantee(&wanted) != FALSE);
    TibFields fields;
    Script script(
        [](Script& s) {
            auto& out = *static_cast<TibFields*>(s.data);
            out.base = reinterpret_cast<std::uintptr_t>(tib().StackBase);
            out.limit = reinterpret_cast<std::uintptr_t>(tib().StackLimit);
            out.guarantee = stack_guarantee();
            out.exception_handled = raise_and_handle();
        },
        &fields);
    const FiberStackBounds bounds = script.fiber.stack_bounds();
    script.resume();
    CHECK(fields.base == reinterpret_cast<std::uintptr_t>(bounds.high));
    CHECK(fields.limit == reinterpret_cast<std::uintptr_t>(bounds.low));
    CHECK(fields.guarantee == 32 * 1024);  // the fiber's own: its stack is laid out for it
    CHECK(stack_guarantee() == 64 * 1024);
    CHECK(fields.exception_handled);
    CHECK(reinterpret_cast<std::uintptr_t>(tib().StackBase) == thread_base);
}

#endif
