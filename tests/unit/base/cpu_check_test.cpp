// D10 CPU check (engine/core/base/src/cpu_check.cpp): it ran before main() and
// set the main thread's floating-point mode: MXCSR, FTZ/DAZ on, and the x87 control word. The failure path (a CPU
// without AVX2) is tested under Intel SDE by tests/build (test "build.cpu_check_sde_*").

#include <doctest/doctest.h>

#include <xmmintrin.h>

#include "ge/base/Compiler.h"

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

#if GE_COMPILER_CLANG || GE_COMPILER_GCC  // MSVC has no x64 inline assembly; there the engine leaves x87 alone
TEST_CASE("cpu check set the main thread's x87 control word: the OS default, the same as every engine thread's")
{
    // Every exception masked, round to nearest; 64-bit precision on Linux (`long double`
    // is the 80-bit type), 53-bit on Windows.
#    if defined(_WIN32)
    constexpr unsigned short kEngineX87 = 0x27Fu;
#    else
    constexpr unsigned short kEngineX87 = 0x37Fu;
#    endif
    unsigned short control = 0;
    asm volatile("fnstcw %0" : "=m"(control));
    CHECK(control == kEngineX87);
}
#endif
