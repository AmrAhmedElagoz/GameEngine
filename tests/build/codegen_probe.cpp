// F0.2 codegen policy probe, compiled with the engine's directory-scope flags.
//
// Run by build.codegen_probe (every build): with -fno-math-errno, std::sqrt of a
// negative number must leave errno alone. The control calls the C library's sqrt
// through a pointer, which must set EDOM, so the check cannot pass because errno
// is never set at all. Skipped by the MSVC compatibility build, which has no
// -fno-math-errno, and by GCC without optimization (Debug), which calls the
// library's sqrt even with the flag. With -ffp-contract=off (no FMA contraction,
// D10), ge_probe_fma(a, b, c) = a * b + c rounds the product: for a = 1 + 2^-27,
// b = 1 - 2^-27, c = -1 the product 1 - 2^-54 rounds to 1, so the result is 0,
// while a fused multiply-add gives -2^-54. The control computes std::fma on the
// same values and must get -2^-54, so the values do tell the two apart. Every
// compiler, MSVC included (/fp:precise does not contract). With -fmacro-prefix-map
// (U10), __FILE__ is this file's path from the source tree's root; clang-cl writes
// it with backslashes. Skipped by the MSVC build, which has no such flag.
//
// Disassembled by build.binary_policy (Linux, check_binary_policy.py):
// ge_probe_sqrt must be a sqrtsd that never reaches the library's sqrt (not
// checked in GCC Debug, as above); ge_probe_non_leaf must set up %rbp (R11, both
// compilers); ge_probe_leaf must too with Clang, which keeps leaf frame pointers
// (GCC builds no frame in a leaf that needs no stack); ge_probe_fma must contain a
// multiply and an add and no fused multiply-add (vfmadd and the like, D10).
//
// The probes are extern "C" (plain symbol names), never inlined, kept by the
// linker, and called through volatile pointers, so LTO cannot specialize them.

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <string_view>

#include "ge/base/Compiler.h"

namespace {
volatile int g_probe_value = 3;
int* volatile g_probe_escape = nullptr;

// Same path, with either separator.
bool same_path(std::string_view a, std::string_view b)
{
    const auto same = [](char x, char y) { return x == y || (x == '\\' && y == '/'); };
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), same);
}
}  // namespace

extern "C" {

GE_NOINLINE GE_USED double ge_probe_sqrt(double x)
{
    return std::sqrt(x);
}

GE_NOINLINE GE_USED double ge_probe_fma(double a, double b, double c)
{
    return (a * b) + c;
}

GE_NOINLINE GE_USED int ge_probe_leaf(int a, int b)
{
    return (a * b) + g_probe_value;
}

GE_NOINLINE GE_USED void ge_probe_sink(int* p)
{
    g_probe_escape = p;
}

GE_NOINLINE GE_USED int ge_probe_non_leaf(int a)
{
    int local = a;
    ge_probe_sink(&local);
    return local + g_probe_value;
}

}  // extern "C"

int main()
{
    double (*volatile probe_sqrt)(double) = &ge_probe_sqrt;
    double (*volatile probe_fma)(double, double, double) = &ge_probe_fma;
    int (*volatile probe_leaf)(int, int) = &ge_probe_leaf;
    int (*volatile probe_non_leaf)(int) = &ge_probe_non_leaf;
    volatile double negative = -1.0;
    int failures = 0;

    // Keep the other probes referenced from code the linker sees.
    if (probe_leaf(2, 3) != 9 || probe_non_leaf(4) != 7) {
        std::printf("FAIL the leaf and non-leaf probes return wrong values\n");
        ++failures;
    }

    // Control: the C library's sqrt sets errno for a negative argument.
    double (*volatile library_sqrt)(double) = &::sqrt;  // the double overload
    errno = 0;
    static_cast<void>(library_sqrt(negative));
    if (errno != EDOM) {
        std::printf("FAIL control: the C library's sqrt(-1) left errno at %d, expected EDOM\n", errno);
        ++failures;
    }

#if GE_COMPILER_MSVC
    std::printf("skip -fno-math-errno: the MSVC compatibility build has no such switch\n");
    static_cast<void>(probe_sqrt);
#elif GE_COMPILER_GCC && !defined(__OPTIMIZE__)
    std::printf("skip -fno-math-errno: GCC calls the library's sqrt without optimization\n");
    static_cast<void>(probe_sqrt);
#else
    errno = 0;
    static_cast<void>(probe_sqrt(negative));
    if (errno != 0) {
        std::printf("FAIL -fno-math-errno: std::sqrt(-1) set errno to %d (is the flag missing?)\n", errno);
        ++failures;
    } else {
        std::printf("ok   -fno-math-errno: std::sqrt(-1) left errno alone\n");
    }
#endif

    // FMA contraction. 0x1p-27 is 2^-27: the product of a and b is 1 - 2^-54, a tie
    // between 1 - 2^-53 and 1 that rounds to even, to 1.
    volatile double a = 1.0 + 0x1p-27;
    volatile double b = 1.0 - 0x1p-27;
    volatile double c = -1.0;
    const double fused = std::fma(a, b, c);
    if (fused != -0x1p-54) {
        std::printf("FAIL control: std::fma gave %a, expected -0x1p-54\n", fused);
        ++failures;
    }
    const double separate = probe_fma(a, b, c);
    if (separate != 0.0) {
        std::printf("FAIL -ffp-contract=off: a * b + c gave %a, expected 0 (was it fused?)\n", separate);
        ++failures;
    } else {
        std::printf("ok   -ffp-contract=off: a * b + c rounds the product (0, fused would be -0x1p-54)\n");
    }

#if GE_COMPILER_MSVC
    std::printf("skip -fmacro-prefix-map: the MSVC compatibility build has no such switch\n");
    static_cast<void>(&same_path);
#else
    if (!same_path(__FILE__, "tests/build/codegen_probe.cpp")) {
        std::printf("FAIL -fmacro-prefix-map: __FILE__ is %s, expected tests/build/codegen_probe.cpp\n", __FILE__);
        ++failures;
    } else {
        std::printf("ok   -fmacro-prefix-map: __FILE__ is relative to the source tree (%s)\n", __FILE__);
    }
#endif
    return failures == 0 ? 0 : 1;
}
