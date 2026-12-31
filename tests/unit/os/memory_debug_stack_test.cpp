// F2.8: the leak report (ge/base/MemoryDebug.h) with the call stack hooks that
// os::initialize() installs, used as main() uses it: begin_leak_check() first, the report
// after os::shutdown().

#include <doctest/doctest.h>

#include <cstring>

#include "ge/base/Allocator.h"
#include "ge/base/Array.h"
#include "ge/base/Compiler.h"
#include "ge/base/Log.h"
#include "ge/base/MemoryDebug.h"
#include "ge/os/Bootstrap.h"

#if GE_MEMORY_DETAIL

namespace {

namespace md = ge::memory_debug;
using LeakHeap = ge::HeapAlloc<ge::MemoryTag::jobs>;

struct LeakLog {
    char text[64 * 1024] = {};
    ge::usize length = 0;

    static void write(void* user, const ge::LogRecord& record, const char*, ge::usize) noexcept
    {
        auto& self = *static_cast<LeakLog*>(user);
        if (self.length + record.text_length + 2 <= sizeof(self.text)) {
            std::memcpy(self.text + self.length, record.text, record.text_length);
            self.length += record.text_length;
            self.text[self.length++] = '\n';
            self.text[self.length] = '\0';
        }
    }
};
LeakLog g_leak_log;

// Not a std::string: the next report would count it.
bool leak_log_has(const char* part)
{
    return std::strstr(g_leak_log.text, part) != nullptr;
}

md::LeakReport leak_report_text()
{
    g_leak_log.length = 0;
    const ge::LogSink sink{.write = &LeakLog::write, .user = &g_leak_log};
    CHECK(ge::add_log_sink(sink));
    const md::LeakReport report = md::report_leaks();
    ge::remove_log_sink(sink);
    return report;
}

}  // namespace

// Not in the unnamed namespace and never inlined, so the stack names it.
GE_NOINLINE void* ge_test_deliberate_leak(ge::usize size)
{
    void* volatile block = LeakHeap{}.allocate(size, 16);
    return block;
}

TEST_CASE("leak report after os::shutdown(): a clean run has no leaks, a deliberate one is named with its call stack")
{
    void* leaks[2] = {};
    for (int round = 0; round < 2; ++round) {
        md::begin_leak_check({.call_stacks_one_in = 1});
        REQUIRE(
            ge::os::initialize({.app_name = "leak test", .start_profiler = false, .video = false, .gamepads = false}));
        {
            ge::Array<int, LeakHeap> values;
            for (int i = 0; i < 1000; ++i) {
                values.push_back(i);
            }
            if (round == 1) {
                for (void*& leak : leaks) {
                    leak = ge_test_deliberate_leak(512);
                }
            }
        }
        ge::os::shutdown();
        const md::LeakReport report = leak_report_text();
        INFO(g_leak_log.text);
        if (round == 0) {
            CHECK(report.blocks == 0);
            continue;
        }
        CHECK(report.blocks == 2);
        CHECK(report.bytes == 1024);
        CHECK(leak_log_has("  jobs: 2 blocks, 1024 bytes\n"));
        // One entry or two: the compiler may unroll the loop above into two calls.
        CHECK(leak_log_has(" (jobs), allocated at:\n  #0"));
        CHECK(leak_log_has("ge_test_deliberate_leak"));
        CHECK_FALSE(leak_log_has("record_block"));
#    if !GE_COMPILER_MSVC || !defined(GE_BUILD_DEBUG)
        // The heap's own frames are left out: the first frame is the caller's. MSVC's /Od
        // ignores __forceinline, so there one more function is on the stack.
        CHECK_FALSE(leak_log_has("heap_allocate"));
#    endif
        // Looking up the names allocated, but that is not the program's.
        CHECK(leak_report_text().blocks == 2);
        CHECK_FALSE(leak_log_has("(unknown)"));
    }
    for (void* leak : leaks) {
        LeakHeap{}.deallocate(leak, 512);
    }
    md::begin_leak_check();
}

#endif  // GE_MEMORY_DETAIL
