// F5.1: os::initialize() and os::shutdown(). How they are meant to be used is in
// bootstrap_example_test.cpp.

#include <doctest/doctest.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <new>
#include <sstream>
#include <string>
#include <string_view>

#include "ge/base/Allocator.h"
#include "ge/base/Compiler.h"
#include "ge/base/FiberContext.h"
#include "ge/base/Log.h"
#include "ge/base/LogWriter.h"
#include "ge/base/MemoryDebug.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/PageAllocator.h"
#include "ge/base/Profile.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/Futex.h"
#include "ge/os/Thread.h"
#include "ge/os/VirtualMemory.h"
#include "ge/test/DeathTest.h"

#if defined(_WIN32)
#    include <process.h>
#else
#    include <unistd.h>
#endif

using ge::ErrorCode;
using ge::u8;
using ge::usize;
using ge::os::OsDesc;

namespace {

GE_DEFINE_LOG_CATEGORY(bootstrap_test, info);

// Headless, as a test runs os: no display, no gamepads, no viewer.
constexpr OsDesc kHeadless{.app_name = "bootstrap test", .start_profiler = false, .video = false, .gamepads = false};

void bootstrap_test_set_env(const char* name, const char* value)
{
#if defined(_WIN32)
    _putenv_s(name, value != nullptr ? value : "");
#else
    if (value != nullptr) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

bool bootstrap_test_env_set(const char* name)
{
#if defined(_WIN32)
    char* value = nullptr;
    std::size_t length = 0;
    const bool set = _dupenv_s(&value, &length, name) == 0 && value != nullptr;
    std::free(value);
    return set;
#else
    return std::getenv(name) != nullptr;
#endif
}

// A file name of this process's own, so two test runs at once do not share it.
std::filesystem::path bootstrap_test_log_path(const char* name)
{
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = getpid();
#endif
    return std::filesystem::temp_directory_path() / (std::string(name) + "_" + std::to_string(pid) + ".log");
}

std::string bootstrap_test_read(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

usize count_of(const std::string& text, const char* part)
{
    usize count = 0;
    for (usize at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) {
        ++count;
    }
    return count;
}

}  // namespace

TEST_CASE("bootstrap: headless start and stop, twice; base's hooks are in only in between")
{
    REQUIRE(!ge::os::is_initialized());
    REQUIRE(ge::current_fiber_context() == nullptr);

    for (int round = 0; round < 2; ++round) {
        REQUIRE(ge::os::initialize(kHeadless));
        CHECK(ge::os::is_initialized());
        CHECK(ge::current_fiber_context() != nullptr);  // the main thread's start hook ran
        CHECK(ge::page_allocator_installed());
        CHECK(ge::page_reserve_granularity() == ge::os::kReserveGranularity);
        CHECK(ge::log_writer_running());

        // base's page allocator now reaches the OS.
        const ge::Result<void*> pages = ge::page_reserve(ge::os::kReserveGranularity);
        REQUIRE(pages);
        CHECK(ge::page_commit(*pages, ge::kPageSize));
        static_cast<u8*>(*pages)[0] = 1;
        CHECK(ge::page_protect(*pages, ge::kPageSize, ge::PageAccess::read));
        ge::page_release(*pages, ge::os::kReserveGranularity);

        ge::os::shutdown();
        CHECK(!ge::os::is_initialized());
        CHECK(ge::current_fiber_context() == nullptr);  // and its exit hook
        CHECK(!ge::page_allocator_installed());
        CHECK(!ge::log_writer_running());
    }

    ge::os::shutdown();  // not initialized: does nothing
    CHECK(!ge::os::is_initialized());
}

TEST_CASE("bootstrap: the log file gets the startup lines and every message, appended across runs")
{
    const std::filesystem::path path = bootstrap_test_log_path("ge_bootstrap_test");
    std::filesystem::remove(path);
    const std::string utf8(reinterpret_cast<const char*>(path.u8string().c_str()));

    for (int round = 0; round < 2; ++round) {
        OsDesc desc = kHeadless;
        desc.log_file = utf8.c_str();
        REQUIRE(ge::os::initialize(desc));
        GE_LOG(bootstrap_test, info, "marker {}", 42);
        GE_LOG(bootstrap_test, warning, "second marker, round {}", round);
        ge::os::shutdown();
    }

    const std::string text = bootstrap_test_read(path);
    CHECK(count_of(text, "marker 42") == 2);
    CHECK(text.find("second marker, round 1") != std::string::npos);
    CHECK(count_of(text, "OS: ") == 2);
    CHECK(text.find("CPU: ") != std::string::npos);
    CHECK(text.find("CPU features: ") != std::string::npos);
    CHECK(text.find("Memory: ") != std::string::npos);
    CHECK(text.find("Large pages: ") != std::string::npos);
    CHECK(text.find("Video: off; gamepads: off") != std::string::npos);
    CHECK(text.find("[warning] [bootstrap_test]") != std::string::npos);
    CHECK(text.find("\x1b[") == std::string::npos);  // no colors in the file

    // In order: the startup lines come before the test's message.
    CHECK(text.find("OS: ") < text.find("marker 42"));
    std::filesystem::remove(path);
}

TEST_CASE("bootstrap: a log file that cannot be opened fails with io_error and leaves os stopped")
{
    const std::filesystem::path missing = bootstrap_test_log_path("ge_no_such_folder") / "file.log";
    const std::string utf8(reinterpret_cast<const char*>(missing.u8string().c_str()));
    OsDesc desc = kHeadless;
    desc.log_file = utf8.c_str();

    const ge::Result<void> started = ge::os::initialize(desc);
    REQUIRE(!started);
    CHECK(started.error().code == ErrorCode::io_error);
    CHECK(started.error().os_code != 0);
    CHECK(!ge::os::is_initialized());
    CHECK(ge::current_fiber_context() == nullptr);
    CHECK(!ge::page_allocator_installed());
    CHECK(!ge::log_writer_running());

    // Nothing is left over: it starts normally afterwards.
    REQUIRE(ge::os::initialize(kHeadless));
    ge::os::shutdown();
}

TEST_CASE("bootstrap: SDL's offscreen video; SDL allocates through the engine heap under the platform tag")
{
    const std::filesystem::path path = bootstrap_test_log_path("ge_bootstrap_sdl_test");
    std::filesystem::remove(path);
    const std::string utf8(reinterpret_cast<const char*>(path.u8string().c_str()));

    // SDL takes its hints from the environment: a video driver that needs no display.
    bootstrap_test_set_env("SDL_VIDEO_DRIVER", "offscreen");
    const ge::i64 blocks_before = ge::memory_tag_stats(ge::MemoryTag::platform).blocks;

    OsDesc desc = kHeadless;
    desc.video = true;
    desc.log_file = utf8.c_str();
    const ge::Result<void> started = ge::os::initialize(desc);
    REQUIRE(started);
    CHECK(ge::memory_tag_stats(ge::MemoryTag::platform).blocks > blocks_before);
    ge::os::shutdown();
    bootstrap_test_set_env("SDL_VIDEO_DRIVER", nullptr);

    const std::string text = bootstrap_test_read(path);
    CHECK(text.find("Video: offscreen; gamepads: off") != std::string::npos);
    std::filesystem::remove(path);
}

TEST_CASE("bootstrap: a video driver SDL cannot start fails with unsupported, logged, and undone")
{
    const std::filesystem::path path = bootstrap_test_log_path("ge_bootstrap_nosdl_test");
    std::filesystem::remove(path);
    const std::string utf8(reinterpret_cast<const char*>(path.u8string().c_str()));

    bootstrap_test_set_env("SDL_VIDEO_DRIVER", "no_such_driver");
    OsDesc desc = kHeadless;
    desc.video = true;
    desc.log_file = utf8.c_str();
    const ge::Result<void> started = ge::os::initialize(desc);
    bootstrap_test_set_env("SDL_VIDEO_DRIVER", nullptr);

    REQUIRE(!started);
    CHECK(started.error().code == ErrorCode::unsupported);
    CHECK(!ge::os::is_initialized());
    CHECK(ge::current_fiber_context() == nullptr);
    CHECK(!ge::page_allocator_installed());
    CHECK(!ge::log_writer_running());

    // The reason reached the log file, which is closed again (it can be removed).
    const std::string text = bootstrap_test_read(path);
    CHECK(text.find("SDL could not start (video)") != std::string::npos);
    CHECK(std::filesystem::remove(path));

    REQUIRE(ge::os::initialize(kHeadless));
    ge::os::shutdown();
}

TEST_CASE("bootstrap: Tracy runs while os does if asked, stops with it, and starts only once per process")
{
    if (bootstrap_test_env_set("GE_SKIP_PROFILER_START")) {
        return;  // under Intel SDE (tests/build): see profile_test.cpp
    }
    bootstrap_test_set_env("TRACY_NO_SYS_TRACE", "1");  // no kernel tracing from a test

    OsDesc desc = kHeadless;
    desc.start_profiler = true;
    REQUIRE(ge::os::initialize(desc));
    const bool ran = ge::profiler_running();
#if !defined(GE_ENABLE_PROFILING)
    CHECK(!ran);
#endif
    ge::os::shutdown();
    CHECK(!ge::profiler_running());

    // Once it has run and stopped, it stays off; os starts anyway.
    REQUIRE(ge::os::initialize(desc));
    if (ran) {
        CHECK(!ge::profiler_running());
    }
    ge::os::shutdown();
}

#if GE_MEMORY_DETAIL

namespace {

using BootstrapLeakHeap = ge::HeapAlloc<ge::MemoryTag::jobs>;

// Set once a log line names bootstrap_leak_marker().
void bootstrap_find_leak_marker(void* user, const ge::LogRecord& record, const char*, usize) noexcept
{
    if (std::string_view(record.text, record.text_length).find("bootstrap_leak_marker") != std::string_view::npos) {
        *static_cast<bool*>(user) = true;
    }
}

}  // namespace

// Not in the unnamed namespace and never inlined, so the stack names it.
GE_NOINLINE void* bootstrap_leak_marker()
{
    void* volatile block = BootstrapLeakHeap{}.allocate(64, 16);
    return block;
}

TEST_CASE("bootstrap: initialize() gives the leak report its call stacks, and shutdown() leaves them in")
{
    ge::memory_debug::set_call_stack_hooks({});  // whatever an earlier test installed
    ge::memory_debug::begin_leak_check({.call_stacks_one_in = 1});
    REQUIRE(ge::os::initialize(kHeadless));
    void* const block = bootstrap_leak_marker();
    ge::os::shutdown();

    bool named = false;
    const ge::LogSink sink{.write = &bootstrap_find_leak_marker, .user = &named};
    REQUIRE(ge::add_log_sink(sink));
    const ge::memory_debug::LeakReport report = ge::memory_debug::report_leaks();
    ge::remove_log_sink(sink);
    CHECK(report.blocks == 1);
    CHECK(named);

    BootstrapLeakHeap{}.deallocate(block, 64);
    ge::memory_debug::begin_leak_check();  // stops recording call stacks
}

#endif  // GE_MEMORY_DETAIL

#if GE_ENABLE_ASSERTS

namespace {

GE_NOINLINE void bootstrap_assert_marker(int value)
{
    REQUIRE(ge::os::initialize(kHeadless));
    GE_ASSERT(value == 2, "value was {}", value);
}

void bootstrap_initialize_twice()
{
    REQUIRE(ge::os::initialize(kHeadless));
    static_cast<void>(ge::os::initialize(kHeadless));
}

void bootstrap_shutdown_with_a_thread()
{
    REQUIRE(ge::os::initialize(kHeadless));
    static std::atomic<ge::u32> stop{0};
    // Never destroyed: the child process ends in the assert with the thread running, and
    // ~Thread on an unjoined thread is fatal (on Windows a DLL's exit runs it, even on _exit).
    alignas(ge::os::Thread) static unsigned char storage[sizeof(ge::os::Thread)];
    auto* const thread = new (storage) ge::os::Thread;
    REQUIRE(thread->create({.entry = [](void*) { ge::os::futex_wait(stop, 0); }, .name = "still running"}));
    ge::os::shutdown();
}

}  // namespace

TEST_CASE("bootstrap: misuse and asserts after initialize()")
{
    // base's assert hook now prints the call stack, with symbols (asserts exist only in
    // Debug and Development, which have them).
    GE_EXPECT_DEATH(bootstrap_assert_marker(1), "bootstrap_assert_marker");
    GE_EXPECT_DEATH(bootstrap_initialize_twice(), "called twice");
    GE_EXPECT_DEATH(bootstrap_shutdown_with_a_thread(), "1 engine thread(s) not joined");
}

#endif
