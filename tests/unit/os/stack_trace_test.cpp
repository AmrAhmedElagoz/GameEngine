// Stack traces (F5.14; D12, R24).

#include <doctest/doctest.h>

#include <cstring>
#include <string>
#include <vector>

#include "ge/base/Assert.h"
#include "ge/base/Compiler.h"
#include "ge/os/Fiber.h"
#include "ge/os/StackTrace.h"
#include "ge/test/DeathTest.h"

#if defined(_WIN32)
#    include <windows.h>
#else
#    include <pthread.h>
#    include <setjmp.h>  // NOLINT(modernize-deprecated-headers): POSIX sigsetjmp, not in <csetjmp>
#    include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX sigaction, not in <csignal>
#    include <ucontext.h>
#endif

#if defined(__has_feature)
#    if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#        define GE_TEST_SANITIZED 1
#    endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#    define GE_TEST_SANITIZED 1
#endif

using ge::u32;
using ge::u64;
using ge::usize;
using ge::os::capture_crash_stack_trace;
using ge::os::capture_stack_trace;
using ge::os::CrashFrame;
using ge::os::CrashStackTrace;
using ge::os::kInnermostStackFrames;
using ge::os::kMaxStackFrames;
using ge::os::kMaxStackLineLength;

namespace {

volatile u32 g_sink = 0;

constinit CrashStackTrace g_crash{};

#if defined(GE_BUILD_SHIPPING)
constexpr bool kSymbols = false;  // R24: Shipping has no symbolizer
#else
constexpr bool kSymbols = true;
#endif

#if defined(_WIN32)
constexpr const char* kTestModule = "ge_test_os.exe";
#else
constexpr const char* kTestModule = "ge_test_os";
#endif

u64 absolute(const CrashStackTrace& trace, u32 index)
{
    const CrashFrame& frame = trace.frames[index];
    return frame.module == CrashFrame::kNoModule ? frame.offset : trace.modules[frame.module].base + frame.offset;
}

u64 distance(u64 a, u64 b)
{
    return a > b ? a - b : b - a;
}

bool ends_with(const char* text, const char* suffix)
{
    const usize length = std::strlen(text);
    const usize suffix_length = std::strlen(suffix);
    return length >= suffix_length && std::strcmp(text + length - suffix_length, suffix) == 0;
}

struct Lines {
    std::vector<std::string> lines;
    bool terminated = true;

    static void add(void* user_data, const char* line, usize length)
    {
        auto& self = *static_cast<Lines*>(user_data);
        self.terminated = self.terminated && line[length] == 0;
        self.lines.emplace_back(line, length);
    }

    [[nodiscard]] bool contains(const char* text) const
    {
        for (const std::string& line : lines) {
            if (line.find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
};

Lines lines_of(const u64* frames, u32 count, u32 first_number = 0)
{
    Lines lines;
    ge::os::write_stack_trace(frames, count, &Lines::add, &lines, first_number);
    return lines;
}

// --- Markers: functions whose frames the tests look for ---------------------------

GE_NOINLINE u32 stack_trace_marker(u64* frames, u32 capacity, u32 skip = 0)
{
    const u32 count = capture_stack_trace(frames, capacity, skip);
    g_sink = g_sink + count;  // work after the call: no tail call
    return count;
}

GE_NOINLINE void capture_twice(u64* plain, u64* skipped)
{
    stack_trace_marker(plain, 4);
    stack_trace_marker(skipped, 4, 1);
    g_sink = g_sink + 1;
}

// A function name longer than a line: template arguments repeat.
template <int N>
struct AQuiteLongTemplateNameThatRepeatsInsideEachLevelOfNesting {};

template <class T>
GE_NOINLINE u32 long_name_marker(u64* frames, u32 capacity)
{
    const u32 count = capture_stack_trace(frames, capacity);
    g_sink = g_sink + count;
    return count;
}

using LongName = AQuiteLongTemplateNameThatRepeatsInsideEachLevelOfNesting<1>;
template <class T>
using Nest = AQuiteLongTemplateNameThatRepeatsInsideEachLevelOfNesting<sizeof(T)>* (*)(T, T, T, T);
using VeryLongName = Nest<Nest<Nest<LongName>>>;

// Recurses depth times, then calls at_bottom. Not a tail call, and the depth is read at
// run time.
GE_NOINLINE u32 recurse(u32 depth, void (*at_bottom)())
{
    if (depth == 0 || depth > 100000) {
        at_bottom();
        return 1;
    }
    const u32 below = recurse(depth - 1, at_bottom);
    g_sink = g_sink + below;
    return below + 1;
}

#if defined(_WIN32) || !GE_TEST_SANITIZED
volatile u32 g_limit = 0;  // read at run time, so that no compiler sees an endless recursion

// Recurses until something stops it: the stack overflow tests.
GE_NOINLINE u32 recurse_forever(u32 depth)
{
    volatile char pad[256];
    pad[0] = static_cast<char>(depth);
    if (g_limit != 0 && depth > g_limit) {
        return 0;
    }
    return recurse_forever(depth + 1) + static_cast<u32>(pad[0]);
}
#endif

void capture_crash_here()
{
    capture_crash_stack_trace(g_crash, nullptr);
}

[[noreturn]] void fatal_in_deep_stack()
{
    ge::set_assert_hooks({.print_stack = &ge::os::print_stack_trace});
    recurse(300, [] { ge::detail::fatal_error("deep stack"); });
    ge::detail::fatal_error("unreachable");
}

[[noreturn]] GE_NOINLINE void fatal_marker()
{
    ge::set_assert_hooks({.print_stack = &ge::os::print_stack_trace});
    ge::detail::fatal_error("stop here");
}

#if GE_ENABLE_ASSERTS
GE_NOINLINE void assert_marker(int value)
{
    ge::set_assert_hooks({.print_stack = &ge::os::print_stack_trace});
    GE_ASSERT(value == 2, "value was {}", value);
}
#endif

}  // namespace

// --- Capture and names -----------------------------------------------------------

TEST_CASE("capture_stack_trace starts at its caller and names it")
{
    u64 frames[kMaxStackFrames];
    const u32 count = stack_trace_marker(frames, kMaxStackFrames);
    REQUIRE(count >= 2);

    const Lines lines = lines_of(frames, 1);
    REQUIRE(!lines.lines.empty());
    INFO("first line: " << lines.lines[0]);
    CHECK(lines.lines[0].rfind("#0  ", 0) == 0);
    if (kSymbols) {
        CHECK(lines.lines[0].find("stack_trace_marker") != std::string::npos);
    } else {
        CHECK(lines.lines[0].find(kTestModule) != std::string::npos);
        CHECK(lines.lines[0].find("+0x") != std::string::npos);
    }
}

TEST_CASE("capture_stack_trace: skip and capacity")
{
    u64 plain[4] = {};
    u64 skipped[4] = {};
    capture_twice(plain, skipped);
    // plain: marker, capture_twice, this test. skipped starts one frame further out, at
    // capture_twice, so both then return into this test at the same place.
    CHECK(skipped[1] == plain[2]);
    CHECK(skipped[1] != 0);

    u64 one[1] = {};
    CHECK(stack_trace_marker(one, 1) == 1);
    CHECK(stack_trace_marker(one, 0) == 0);
}

TEST_CASE("write_stack_trace: one line per frame, numbered, never longer than the limit")
{
    u64 frames[kMaxStackFrames];
    const u32 count = stack_trace_marker(frames, kMaxStackFrames);
    const Lines lines = lines_of(frames, count, 7);
    REQUIRE(lines.lines.size() >= count);  // inlined calls add lines
    CHECK(lines.terminated);
    CHECK(lines.lines[0].rfind("#7  ", 0) == 0);
    for (const std::string& line : lines.lines) {
        CHECK(line.size() <= kMaxStackLineLength);
        CHECK(line.find('\n') == std::string::npos);
    }

    u64 deep[4];
    const u32 deep_count = long_name_marker<VeryLongName>(deep, 4);
    const Lines long_lines = lines_of(deep, deep_count);
    REQUIRE(!long_lines.lines.empty());
    CHECK(long_lines.lines[0].size() <= kMaxStackLineLength);
#if defined(__linux__) && !defined(GE_BUILD_SHIPPING)
    // The demangled name is several KB: the line is cut, and says so.
    CHECK(long_lines.lines[0].size() == kMaxStackLineLength);
    CHECK(long_lines.lines[0].compare(kMaxStackLineLength - 3, 3, "...") == 0);
#endif
}

TEST_CASE("format_stack_trace: whole lines, always null-terminated")
{
    u64 frames[kMaxStackFrames];
    const u32 count = stack_trace_marker(frames, kMaxStackFrames);

    std::vector<char> big(64 * usize{1024});
    const usize length = ge::os::format_stack_trace(frames, count, big.data(), big.size());
    CHECK(length == std::strlen(big.data()));
    CHECK(length > 0);
    CHECK(big[length - 1] == '\n');
    usize newlines = 0;
    for (usize i = 0; i < length; ++i) {
        newlines += big[i] == '\n' ? 1u : 0u;
    }
    CHECK(newlines == lines_of(frames, count).lines.size());

    char small[12];
    const usize small_length = ge::os::format_stack_trace(frames, count, small, sizeof(small));
    CHECK(small_length < sizeof(small));
    CHECK(small_length == std::strlen(small));
    CHECK((small_length == 0 || small[small_length - 1] == '\n'));

    char none[1] = {'x'};
    CHECK(ge::os::format_stack_trace(frames, count, none, 0) == 0);
    CHECK(ge::os::format_stack_trace(frames, count, none, 1) == 0);
    CHECK(none[0] == 0);
}

TEST_CASE("print_stack_trace: what a fatal error prints")
{
    // Shipping prints module and offset only (R24); the other configurations print names.
    GE_EXPECT_DEATH(fatal_marker(), kSymbols ? "fatal_marker" : kTestModule);
    GE_EXPECT_DEATH(fatal_in_deep_stack(), " frames skipped ...");
#if GE_ENABLE_ASSERTS
    GE_EXPECT_DEATH(assert_marker(1), "assert_marker");
#endif
}

// --- Crash capture ---------------------------------------------------------------

TEST_CASE("capture_crash_stack_trace without a context starts at its caller")
{
    capture_crash_stack_trace(g_crash, nullptr);
    u64 reference[3];  // marker, this test case, its caller
    REQUIRE(stack_trace_marker(reference, 3) == 3);

    REQUIRE(g_crash.frame_count >= 2);
    CHECK(g_crash.skipped_frames == 0);
    CHECK(g_crash.module_count >= 1);
    for (u32 i = 0; i < g_crash.frame_count; ++i) {
        const u32 module = g_crash.frames[i].module;
        CHECK((module == CrashFrame::kNoModule || module < g_crash.module_count));
    }
    REQUIRE(g_crash.frames[0].module != CrashFrame::kNoModule);
    const ge::os::CrashModule& module = g_crash.modules[g_crash.frames[0].module];
    INFO("module " << module.path);
    CHECK(ends_with(module.path, kTestModule));
    CHECK(module.build_id_size == 20);
    // Frame 0 is in this test case, a few instructions before the marker's call, and
    // frame 1 is where this test case returns to.
    CHECK(distance(absolute(g_crash, 0), reference[1]) < 256);
    CHECK(absolute(g_crash, 1) == reference[2]);
}

TEST_CASE("capture_crash_stack_trace keeps both ends of a deep stack")
{
    u64 full[kMaxStackFrames];
    const u32 full_count = stack_trace_marker(full, kMaxStackFrames);
    REQUIRE(full_count >= 3);
    REQUIRE(full_count < 60);  // this test's own stack fits in the outermost frames

    recurse(400, &capture_crash_here);
    REQUIRE(g_crash.frame_count == kMaxStackFrames);
    CHECK(g_crash.skipped_frames >= 400 - kMaxStackFrames);

    // The outermost frames, in order, are the ones above this test case: full holds
    // the marker, this test case, then those.
    const u32 above = full_count - 2;
    REQUIRE(above <= kMaxStackFrames - kInnermostStackFrames);
    for (u32 i = 0; i < above; ++i) {
        CHECK(absolute(g_crash, kMaxStackFrames - above + i) == full[2 + i]);
    }
}

#if !defined(_WIN32)

namespace {

sigjmp_buf g_jump;
u64 g_fault_address = 0;

void on_segv(int, siginfo_t*, void* context)
{
    g_fault_address = static_cast<u64>(static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RIP]);
    capture_crash_stack_trace(g_crash, context);
    siglongjmp(g_jump, 1);
}

// Runs body with on_segv installed on an alternate signal stack. False if it could not
// install them. No doctest checks here: the overflow test calls it on its own thread.
template <class Body>
bool with_segv_handler(Body body)
{
    static constexpr usize kSignalStack = 64 * usize{1024};
    std::vector<char> signal_stack(kSignalStack);
    stack_t stack{};
    stack.ss_sp = signal_stack.data();
    stack.ss_size = kSignalStack;
    stack_t old_stack{};
    if (sigaltstack(&stack, &old_stack) != 0) {
        return false;
    }
    struct sigaction action{};
    action.sa_sigaction = &on_segv;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    struct sigaction old_action{};
    if (sigaction(SIGSEGV, &action, &old_action) != 0) {
        sigaltstack(&old_stack, nullptr);
        return false;
    }
    if (sigsetjmp(g_jump, 1) == 0) {
        body();
    }
    sigaction(SIGSEGV, &old_action, nullptr);
    sigaltstack(&old_stack, nullptr);
    return true;
}

GE_NOINLINE void write_through_null()
{
    volatile int* volatile pointer = nullptr;
    *pointer = 1;
    g_sink = g_sink + 1;
}

}  // namespace

TEST_CASE("capture_crash_stack_trace starts at the instruction that faulted")
{
    g_fault_address = 0;
    REQUIRE(with_segv_handler([] { write_through_null(); }));
    REQUIRE(g_fault_address != 0);
    REQUIRE(g_crash.frame_count >= 2);
    CHECK(absolute(g_crash, 0) == g_fault_address);
    CHECK(g_crash.frames[0].module != CrashFrame::kNoModule);
}

#    if !GE_TEST_SANITIZED
TEST_CASE("capture_crash_stack_trace walks an overflowed stack from the signal stack")
{
    struct Run {
        static void* thread(void*)
        {
            const bool installed = with_segv_handler([] { g_sink = recurse_forever(0); });
            return installed ? nullptr : &g_fault_address;
        }
    };
    g_limit = 0;
    g_fault_address = 0;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 256 * usize{1024});
    pthread_t thread;
    REQUIRE(pthread_create(&thread, &attributes, &Run::thread, nullptr) == 0);
    void* failed = nullptr;
    pthread_join(thread, &failed);
    CHECK(failed == nullptr);
    pthread_attr_destroy(&attributes);

    REQUIRE(g_fault_address != 0);
    CHECK(g_crash.frame_count == kMaxStackFrames);
    CHECK(g_crash.skipped_frames > 100);
    CHECK(absolute(g_crash, 0) == g_fault_address);
}
#    endif

#else  // Windows

namespace {

u64 g_fault_address = 0;

int on_exception(EXCEPTION_POINTERS* exception)
{
    g_fault_address = exception->ContextRecord->Rip;
    capture_crash_stack_trace(g_crash, exception);
    return EXCEPTION_EXECUTE_HANDLER;
}

GE_NOINLINE void write_through_null()
{
    volatile int* volatile pointer = nullptr;
    *pointer = 1;
    g_sink = g_sink + 1;
}

void crash_in_filter()
{
    __try {
        write_through_null();
    } __except (on_exception(GetExceptionInformation())) {
    }
}

DWORD WINAPI overflow_thread(void*)
{
    ULONG guarantee = 32 * 1024;
    SetThreadStackGuarantee(&guarantee);
    __try {
        g_sink = recurse_forever(0);
    } __except (on_exception(GetExceptionInformation())) {
    }
    return 0;
}

bool under_wine()
{
    return GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
}

}  // namespace

TEST_CASE("capture_crash_stack_trace starts at the instruction that faulted")
{
    g_fault_address = 0;
    crash_in_filter();
    REQUIRE(g_fault_address != 0);
    REQUIRE(g_crash.frame_count >= 2);
    CHECK(absolute(g_crash, 0) == g_fault_address);
    CHECK(g_crash.frames[0].module != CrashFrame::kNoModule);
}

TEST_CASE("capture_crash_stack_trace walks an overflowed stack in the exception filter")
{
    if (under_wine()) {
        MESSAGE("skipped: Wine 6 ignores the stack guarantee");
        return;
    }
    g_limit = 0;
    g_fault_address = 0;
    const HANDLE thread = CreateThread(nullptr, 256 * SIZE_T{1024}, &overflow_thread, nullptr,
                                       STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    REQUIRE(thread != nullptr);
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);

    REQUIRE(g_fault_address != 0);
    CHECK(g_crash.frame_count == kMaxStackFrames);
    CHECK(g_crash.skipped_frames > 100);
    CHECK(absolute(g_crash, 0) == g_fault_address);
}

#endif

// --- Fibers (M1: unwinding through fiber stacks) ----------------------------------

namespace {

struct FiberTrace {
    ge::os::Fiber* self;
    ge::os::Fiber* back;
    u64 frames[kMaxStackFrames];
    u32 count;
};

void fiber_main(void* user_data, void*)
{
    auto& trace = *static_cast<FiberTrace*>(user_data);
    trace.count = stack_trace_marker(trace.frames, kMaxStackFrames);
    capture_crash_stack_trace(g_crash, nullptr);
    ge::os::switch_fiber(*trace.self, *trace.back);
}

}  // namespace

TEST_CASE("a walk inside a fiber ends at the fiber's entry")
{
    ge::os::Fiber thread_fiber;
    ge::os::Fiber job;
    FiberTrace trace{&job, &thread_fiber, {}, 0};
    REQUIRE(thread_fiber.adopt_thread().has_value());
    REQUIRE(job.create({.entry = &fiber_main, .user_data = &trace}).has_value());
    ge::os::switch_fiber(thread_fiber, job);
    job.destroy();
    thread_fiber.destroy();

    // fiber_main, the backend's entry, and nothing of the thread that switched.
    INFO(trace.count << " frames");
    CHECK(trace.count >= 2);
    CHECK(trace.count <= 6);
    CHECK(g_crash.skipped_frames == 0);
    CHECK(g_crash.frame_count <= 6);
    for (u32 i = 0; i < g_crash.frame_count; ++i) {
        CHECK(g_crash.frames[i].module != CrashFrame::kNoModule);  // no garbage past the entry
    }
    if (kSymbols) {
        CHECK(lines_of(trace.frames, trace.count).contains("fiber_main"));
    }
}
