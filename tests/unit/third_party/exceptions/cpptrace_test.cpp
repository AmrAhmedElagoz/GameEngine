// cpptrace smoke test (D12). Compiled with exceptions on (EXCEPTION_SOURCES), the
// way os's noexcept wrapper around cpptrace is (D4): engine code never includes
// cpptrace directly.

#include <doctest/doctest.h>

#include <cpptrace/cpptrace.hpp>

#include <string>

namespace {

volatile int g_sink = 0;

#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
cpptrace::stacktrace ge_test_cpptrace_marker()
{
    cpptrace::stacktrace trace = cpptrace::generate_trace();
    // Work after the call stops the optimizer from turning it into a tail call,
    // which would remove this function's frame from the trace at -O2.
    g_sink = static_cast<int>(trace.frames.size());
    return trace;
}

}  // namespace

TEST_CASE("cpptrace: captures and symbolizes the current stack")
{
    const cpptrace::stacktrace trace = ge_test_cpptrace_marker();
    REQUIRE(!trace.frames.empty());
    bool found = false;
    for (const auto& frame : trace.frames) {
        found |= frame.symbol.find("ge_test_cpptrace_marker") != std::string::npos;
    }
#if defined(GE_BUILD_SHIPPING)
    // R24: Shipping has no symbol back end (no libdwarf, no DbgHelp symbols).
    CHECK(!found);
#elif defined(__linux__) && (defined(GE_BUILD_DEBUG) || defined(GE_BUILD_DEVELOPMENT))
    // Debug info is split into .dwo files in these configurations; libdwarf reads
    // them. Profile splits it into a .debug file after linking (D21), which F5.14
    // covers together with the symbolization path.
    CHECK(found);
#else
    MESSAGE("marker frame symbolized: " << found);
#endif
}

TEST_CASE("cpptrace: object frames carry module and offset in every configuration")
{
    // What the crash handler records (D12, D23): module path and offset, which a
    // later process symbolizes. Shipping must keep this without a symbolizer.
    const cpptrace::object_trace trace = cpptrace::generate_object_trace();
    REQUIRE(!trace.frames.empty());
    const cpptrace::object_frame& top = trace.frames.front();
    CHECK(!top.object_path.empty());
    CHECK(top.object_address != 0);
}
