// F5.1: how ge/os/Bootstrap.h is meant to be used. What it promises is tested in
// bootstrap_test.cpp.

#include <doctest/doctest.h>

#include <cstdlib>
#include <filesystem>
#include <string>

#include "ge/base/Log.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/SystemInfo.h"

namespace {

// --- A game's main() ------------------------------------------------------------------
// Video is wanted, but a machine without a display (a CI runner, a headless box) should
// still be able to run the game's own checks: try again without it.

int run_game(const char* log_file)
{
    ge::os::OsDesc desc{.app_name = "sandbox", .log_file = log_file};
    ge::Result<void> started = ge::os::initialize(desc);
    if (!started && started.error().code == ge::ErrorCode::unsupported) {
        desc.video = false;  // initialize() undid everything, so it can simply run again
        desc.gamepads = false;
        started = ge::os::initialize(desc);
    }
    if (!started) {
        return 1;  // the reason is already on stderr
    }
    // ... jobs (F6) with ge::os::cpu_topology(), windows (F5.2), the frame loop ...
    ge::os::shutdown();
    return 0;
}

// --- A dedicated server (phase 5): no display, no gamepads, no viewer --------------------

int run_server(const char* log_file)
{
    const ge::Result<void> started = ge::os::initialize(
        {.app_name = "server", .start_profiler = false, .video = false, .gamepads = false, .log_file = log_file});
    if (!started) {
        return 1;
    }
    // A container's CPU quota (F5.13) caps the workers.
    const ge::u32 workers = ge::os::cpu_topology().parallelism() - 1;
    (void)workers;
    ge::os::shutdown();
    return 0;
}

// Test plumbing, not part of the example: the log files go to the temp folder, and the
// game is not run under Intel SDE (tests/build), where Tracy and SDL's threads are
// more than the emulator handles.
bool bootstrap_example_emulated()
{
#if defined(_WIN32)
    char* value = nullptr;
    std::size_t length = 0;
    const bool set = _dupenv_s(&value, &length, "GE_SKIP_PROFILER_START") == 0 && value != nullptr;
    std::free(value);
    return set;
#else
    return std::getenv("GE_SKIP_PROFILER_START") != nullptr;
#endif
}

std::string bootstrap_example_log(const char* name)
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() / name;
    return {reinterpret_cast<const char*>(path.u8string().c_str())};
}

}  // namespace

// --- A test that needs the platform layer: headless, started and stopped around it ------

TEST_CASE("Bootstrap example: a test starts os headless and stops it again")
{
    REQUIRE(ge::os::initialize({.app_name = "test", .start_profiler = false, .video = false, .gamepads = false}));
    CHECK(ge::os::is_initialized());
    // Asserts now print a call stack; the log goes through the writer thread.
    ge::os::shutdown();
    CHECK(!ge::os::is_initialized());

    // Once more: initialize() may run again after shutdown().
    REQUIRE(ge::os::initialize({.start_profiler = false, .video = false, .gamepads = false}));
    ge::os::shutdown();
}

TEST_CASE("Bootstrap example: a dedicated server, and a game that falls back to no display")
{
    const std::string server_log = bootstrap_example_log("ge_bootstrap_example_server.log");
    CHECK(run_server(server_log.c_str()) == 0);
    std::filesystem::remove(server_log);

    if (!bootstrap_example_emulated()) {
#if defined(_WIN32)
        _putenv_s("TRACY_NO_SYS_TRACE", "1");  // no kernel tracing from a test
#else
        setenv("TRACY_NO_SYS_TRACE", "1", 1);
#endif
        const std::string game_log = bootstrap_example_log("ge_bootstrap_example_game.log");
        CHECK(run_game(game_log.c_str()) == 0);
        std::filesystem::remove(game_log);
    }
}
