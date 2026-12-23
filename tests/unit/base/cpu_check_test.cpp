// D10 CPU check (engine/core/base/src/cpu_check.cpp): it ran before main() and
// set the main thread's MXCSR, FTZ/DAZ on. The failure path (a CPU without AVX2) is
// tested under Intel SDE by tests/build (test "build.cpu_check_sde_*").

#include <doctest/doctest.h>

#include <xmmintrin.h>

extern "C" int ge_cpu_check_passed();

TEST_CASE("cpu check ran before main and passed")
{
    CHECK(ge_cpu_check_passed() == 1);
}

TEST_CASE("cpu check set the main thread's MXCSR: FTZ and DAZ on, the rest the engine's")
{
    // doctest runs test cases on the main thread. The sticky exception flags (bits 0-5)
    // are whatever earlier code raised; the control bits are the engine's (D10).
    const unsigned csr = _mm_getcsr();
    CHECK((csr & 0x8000u) != 0u);      // FTZ: flush denormal results to zero
    CHECK((csr & 0x0040u) != 0u);      // DAZ: treat denormal inputs as zero
    CHECK((csr & ~0x3Fu) == 0x9FC0u);  // and the same control bits as every engine thread
}
