// D10 CPU check.
//
// The engine and its dependencies are compiled for x86-64-v3 (AVX2, FMA, BMI1/2,
// F16C, LZCNT, MOVBE). On an older CPU the first such instruction would crash
// with no explanation, so this file checks the CPU first and reports what is
// missing. It must therefore:
//   - be compiled for baseline x86-64 and without LTO, on every compiler: it is a
//     BASELINE_SOURCES file of ge_base (engine/core/base/CMakeLists.txt), so no AVX
//     instruction can appear here, not even through inlining;
//   - run before every other initializer: init_priority 101 on Linux (the first
//     priority available to programs), #pragma init_seg(compiler) on Windows;
//   - stay linked: ge_base forces this object into every binary with
//     --undefined / /INCLUDE of ge_cpu_check_passed.
// On success it also sets the main thread's floating-point mode: MXCSR, FTZ/DAZ on,
// and the x87 control word (D10). Engine threads take the same from here.
//
// This is the one file in base allowed to use OS macros and OS calls (R18): it
// runs before `os` exists. Only the failure path touches Windows APIs.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include <xmmintrin.h>  // _mm_getcsr / _mm_setcsr: SSE, part of the x86-64 baseline

#include "ge/base/api.h"  // GE_BASE_API (generated, D13)

#if defined(_MSC_VER)
#    include <intrin.h>
#else
#    include <cpuid.h>
#endif

#if defined(_WIN32)
#    include <windows.h>
#else
#    include <unistd.h>
#endif

namespace {

// Fixed exit code, so tests and launchers can tell "unsupported CPU" apart.
constexpr int kUnsupportedCpuExitCode = 71;

enum Reg : int { kEax = 0, kEbx = 1, kEcx = 2, kEdx = 3 };

struct Feature {
    const char* name;
    std::uint32_t leaf;
    std::uint32_t subleaf;
    Reg reg;
    int bit;
};

// x86-64-v2 (also required by v3).
constexpr Feature kV2Features[] = {
    {"SSE3", 1, 0, kEcx, 0},
    {"SSSE3", 1, 0, kEcx, 9},
    {"CMPXCHG16B", 1, 0, kEcx, 13},
    {"SSE4.1", 1, 0, kEcx, 19},
    {"SSE4.2", 1, 0, kEcx, 20},
    {"POPCNT", 1, 0, kEcx, 23},
    {"LAHF-SAHF", 0x80000001u, 0, kEcx, 0},
};

#if defined(GE_CPU_BASELINE_V3)
// x86-64-v3 additions, checked only in a v3 build (a v2 build would warn that
// they are unused). OSXSAVE is checked here too: AVX state is usable only if
// the OS saves it, which XGETBV confirms below.
constexpr Feature kV3Features[] = {
    {"AVX", 1, 0, kEcx, 28},
    {"AVX2", 7, 0, kEbx, 5},
    {"BMI1", 7, 0, kEbx, 3},
    {"BMI2", 7, 0, kEbx, 8},
    {"F16C", 1, 0, kEcx, 29},
    {"FMA", 1, 0, kEcx, 12},
    {"LZCNT", 0x80000001u, 0, kEcx, 5},
    {"MOVBE", 1, 0, kEcx, 22},
    {"OSXSAVE", 1, 0, kEcx, 27},
};
#endif

void cpuid(std::uint32_t leaf, std::uint32_t subleaf, std::uint32_t out[4])
{
#if defined(_MSC_VER)
    int regs[4];
    __cpuidex(regs, static_cast<int>(leaf), static_cast<int>(subleaf));
    std::memcpy(out, regs, sizeof(regs));
#else
    __cpuid_count(leaf, subleaf, out[0], out[1], out[2], out[3]);
#endif
}

#if defined(GE_CPU_BASELINE_V3)
std::uint64_t read_xcr0()
{
#    if defined(_MSC_VER) && !defined(__clang__)
    return _xgetbv(0);
#    else
    std::uint32_t lo = 0;
    std::uint32_t hi = 0;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return (static_cast<std::uint64_t>(hi) << 32) | lo;
#    endif
}
#endif  // GE_CPU_BASELINE_V3

// Message buffer, filled without snprintf (D24: no locale-dependent functions).
struct Message {
    char text[512];
    std::size_t length = 0;

    void append(const char* s)
    {
        const std::size_t n = std::strlen(s);
        const std::size_t room = sizeof(text) - 1 - length;
        const std::size_t take = n < room ? n : room;
        std::memcpy(text + length, s, take);
        length += take;
        text[length] = '\0';
    }
};

void report(const Message& message)
{
#if defined(_WIN32)
    OutputDebugStringA(message.text);
    // A console or a pipe (CI) gets the text. A GUI program has no stderr, so it
    // gets a message box instead; never both, or a CI job would hang on the box.
    const HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if (err != nullptr && err != INVALID_HANDLE_VALUE && GetFileType(err) != FILE_TYPE_UNKNOWN) {
        DWORD written = 0;
        WriteFile(err, message.text, static_cast<DWORD>(message.length), &written, nullptr);
        return;
    }
#    if !defined(GE_CPU_CHECK_IN_DLL)
    // Loaded only here, so ge_base does not import user32.dll. Not in the shared
    // build: there this runs inside DllMain, where LoadLibraryA can deadlock
    // under the loader lock (R18).
    if (HMODULE user32 = LoadLibraryA("user32.dll")) {
        using MessageBoxFn = int(WINAPI*)(HWND, LPCSTR, LPCSTR, UINT);
        auto box = reinterpret_cast<MessageBoxFn>(GetProcAddress(user32, "MessageBoxA"));
        if (box != nullptr) {
            box(nullptr, message.text, "Unsupported CPU", MB_OK | MB_ICONERROR);
        }
    }
#    endif
#else
    const ssize_t ignored = write(STDERR_FILENO, message.text, message.length);
    static_cast<void>(ignored);
#endif
}

volatile int g_passed = 0;

// D10: the engine's floating-point mode, the same on every engine thread. Fibers do not
// carry it (fcontext with BOOST_USE_TSX, D11), so a fiber runs with the mode of
// whichever thread resumes it. Both values are set, never OR-ed in: a Linux thread
// inherits its creator's, a Windows thread starts from the OS default.
//   MXCSR 0x9FC0: flush to zero and denormals are zero on, every exception masked,
//     round to nearest, no sticky flags.
//   x87 control word: each OS's default, every exception masked, round to nearest.
//     Precision is 64-bit on Linux (0x37F; `long double` is the 80-bit type) and
//     53-bit on Windows (0x27F; `long double` is `double`). Engine code does not use
//     x87, but the switch_fiber() check (os) compares it. MSVC has no x64 inline
//     assembly and leaves it alone; its code never uses x87.
constexpr unsigned kEngineMxcsr = 0x9FC0u;
#if defined(_WIN32)
constexpr unsigned short kEngineX87ControlWord = 0x27Fu;
#else
constexpr unsigned short kEngineX87ControlWord = 0x37Fu;
#endif

void apply_float_mode()
{
    _mm_setcsr(kEngineMxcsr);
#if defined(__GNUC__) || defined(__clang__)
    const unsigned short x87 = kEngineX87ControlWord;
    asm volatile("fldcw %0" : : "m"(x87));
#endif
}

void run_cpu_check()
{
    std::uint32_t r[4];
    cpuid(0, 0, r);
    const std::uint32_t max_leaf = r[kEax];
    cpuid(0x80000000u, 0, r);
    const std::uint32_t max_ext_leaf = r[kEax];

    Message missing;
    int missing_count = 0;
    auto check = [&](const Feature& f) {
        const std::uint32_t max = f.leaf >= 0x80000000u ? max_ext_leaf : max_leaf;
        bool present = false;
        if (f.leaf <= max) {
            std::uint32_t out[4];
            cpuid(f.leaf, f.subleaf, out);
            present = ((out[f.reg] >> f.bit) & 1u) != 0;
        }
        if (!present) {
            missing.append(" ");
            missing.append(f.name);
            ++missing_count;
        }
        return present;
    };

    for (const Feature& f : kV2Features) {
        check(f);
    }
#if defined(GE_CPU_BASELINE_V3)
    bool osxsave = true;
    for (const Feature& f : kV3Features) {
        const bool present = check(f);
        if (std::strcmp(f.name, "OSXSAVE") == 0) {
            osxsave = present;
        }
    }
    // XCR0 bits 1 (SSE state) and 2 (AVX state): the OS saves YMM registers.
    if (osxsave && (read_xcr0() & 0x6u) != 0x6u) {
        missing.append(" OS-support-for-AVX-state");
        ++missing_count;
    }
    const char* baseline = "x86-64-v3 (AVX2, FMA, BMI1, BMI2, F16C, LZCNT, MOVBE)";
#else
    const char* baseline = "x86-64-v2 (SSE4.2, POPCNT, CMPXCHG16B)";
#endif

    if (missing_count != 0) {
        Message message;
        message.append("This program needs a CPU that supports ");
        message.append(baseline);
        message.append(".\nThis CPU is missing:");
        message.append(missing.text);
        message.append("\n");
        report(message);
        std::_Exit(kUnsupportedCpuExitCode);
    }

    // D10: the main thread's floating-point mode. Engine threads set the same when
    // they start (thread start hook); fibers run with their thread's (D11).
    apply_float_mode();
    g_passed = 1;
}

#if defined(_WIN32)
#    pragma warning(disable : 4074)  // "initializers put in compiler reserved initialization area": intended
#    pragma init_seg(compiler)
struct CpuCheckRunner {
    CpuCheckRunner() { run_cpu_check(); }
};
CpuCheckRunner g_cpu_check_runner;
#else
__attribute__((constructor(101))) void cpu_check_constructor()
{
    run_cpu_check();
}
#endif

}  // namespace

// Referenced by ge_base's link options so the linker always keeps this object.
// Tests call it to confirm the check ran before main(). Exported: in the shared
// build the executable's --undefined / /INCLUDE must resolve against ge_base's
// .so/.dll, which also keeps that library loaded.
extern "C" GE_BASE_API int ge_cpu_check_passed()
{
    return g_passed;
}

// Sets the calling thread's floating-point mode (MXCSR, FTZ/DAZ on, and the x87
// control word). The thread start hook calls it on every engine thread. Needed again
// by executables of the Windows shared build: there this check runs in ge_base.dll's
// initializers, and the loader then restores the main thread's initial register
// state (MXCSR and x87 included) before the executable starts, undoing
// apply_float_mode().
// See exe_init/float_mode.cpp.
extern "C" GE_BASE_API void ge_cpu_check_apply_float_mode()
{
    apply_float_mode();
}
