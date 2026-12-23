// F5.1: how ge/os/Bootstrap.h is meant to be used. Only compiled while the header is
// under review; moves to tests/unit/os/ and runs as a test once it is implemented.

#include <doctest/doctest.h>

#include "ge/base/Log.h"
#include "ge/os/Bootstrap.h"
#include "ge/os/SystemInfo.h"

namespace {

// --- A game's main() ------------------------------------------------------------------
// Video is wanted, but a machine without a display (a CI runner, a headless box) should
// still be able to run the game's own checks: try again without it.

int run_game()
{
    ge::os::OsDesc desc{.app_name = "sandbox", .log_file = "sandbox.log"};
    ge::Result<void> started = ge::os::initialize(desc);
    if (!started && started.error().code == ge::ErrorCode::unsupported) {
        desc.video = false;  // initialize() undid everything, so it can simply run again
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

int run_server()
{
    const ge::Result<void> started = ge::os::initialize(
        {.app_name = "server", .start_profiler = false, .video = false, .gamepads = false, .log_file = "server.log"});
    if (!started) {
        return 1;
    }
    // A container's CPU quota (F5.13) caps the workers.
    const ge::u32 workers = ge::os::cpu_topology().parallelism() - 1;
    (void)workers;
    ge::os::shutdown();
    return 0;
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

    CHECK(run_game() >= 0);
    CHECK(run_server() >= 0);
}
