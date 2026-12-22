#pragma once

// Call stacks (F5.14; D4, D12, D23).
//
//   ge::os::print_stack_trace();             // what a failed assert prints
//
//   u64 frames[16];
//   const u32 count = ge::os::capture_stack_trace(frames, 16);        // cheap: no names
//   ge::os::write_stack_trace(frames, count, &log_line, &log);        // names, one line at a time
//
// Two ways in:
//   - capture_stack_trace(), write_stack_trace(), print_stack_trace(): for asserts,
//     logs and diagnostics. Names, files and lines in Debug, Development and Profile.
//     Shipping has no symbolizer (R24): its lines show module and offset only.
//   - capture_crash_stack_trace(): for the crash handler (F5.12). Safe in a signal
//     handler and in a Windows exception filter. It records the module, the offset
//     in the module and the module's build ID of every frame, and never looks up a
//     name: the trace is symbolized after a restart, against the matching binary.
//
// Frames are code addresses, innermost first. Frame 0 of a crash is the instruction
// that faulted; every other frame is a return address, which points just after the
// call: a symbolizer looks up the line of the address minus 1.
//
// A stack walk stops at the start of the thread or fiber, at code it cannot unwind
// (generated code, a corrupted stack), or when the stack pointer stops moving
// outward, so a corrupted stack cannot make it loop. print_stack_trace() and the crash
// capture walk the whole stack and keep its innermost and outermost frames: in a
// runaway recursion, both the recursion and what started it.

#include "ge/base/Types.h"
#include "ge/os/api.h"

namespace ge::os {

inline constexpr u32 kMaxStackFrames = 128;
// A trace that keeps both ends: frames [0, kInnermostStackFrames) are the innermost,
// the rest the outermost, with any frames in between left out.
inline constexpr u32 kInnermostStackFrames = 96;
// Longer lines are cut: template names can run to several KB.
inline constexpr usize kMaxStackLineLength = 512;

// --- Diagnostics -------------------------------------------------------------------

// Fills frames with the calling thread's innermost frames and returns how many it
// wrote. frames[0] is in the caller of capture_stack_trace(), unless skip drops that
// many more frames first. A walk, no name lookup and no allocation: well under a
// microsecond for a short stack, so fine for an error path or a debug-only allocation
// tracker, not for every call.
[[nodiscard]] GE_OS_API u32 capture_stack_trace(u64* frames, u32 capacity, u32 skip = 0) noexcept;

// Receives one line, without a line break: line[length] is 0, and length is at most
// kMaxStackLineLength.
using StackLineWriter = void (*)(void* user_data, const char* line, usize length);

// Looks up the frames and hands writer one line per frame, numbered from
// first_number. A call that was inlined gets a line of its own, with its caller's
// number.
//
//   #0  ge::os::detail::FiberAccess::first_entry(ge_fcontext_transfer) at engine/platform/os/src/fiber/Fiber.cpp:214
//   #1  game+0x1a2b3c                                      (Shipping, or no symbols)
//
// Slow and not for a crash handler: it allocates, the first call loads the debug
// information (can take a second for a large program), and calls wait for each
// other, because DbgHelp is single-threaded. It keeps only one line on the stack.
GE_OS_API void write_stack_trace(const u64* frames, u32 count, StackLineWriter writer, void* user_data,
                                 u32 first_number = 0) noexcept;

// write_stack_trace() into a buffer, one line per frame, each ending in '\n': as many
// whole lines as fit, always null-terminated. Returns the length written. For leak
// reports and tests; a full trace needs about 20 KB.
GE_OS_API usize format_stack_trace(const u64* frames, u32 count, char* buffer, usize capacity) noexcept;

// Writes the calling thread's stack, from its caller on, to stderr and, once it
// exists, to the log (F1.4), one line at a time: the innermost 96 frames, a line
// "... N frames skipped ..." if the stack is deeper than 128, and the outermost 32.
// This is base's AssertHooks::print_stack, which os::initialize() installs (F5.1).
// Traces from two threads do not interleave. A call made while the same thread is
// already in here (out of memory while looking up names, say) prints nothing,
// instead of recursing.
GE_OS_API void print_stack_trace() noexcept;

// --- Crash handler -------------------------------------------------------------------

struct CrashModule {
    static constexpr u32 kMaxBuildIdSize = 20;
    static constexpr u32 kMaxPathSize = 512;

    u64 base;  // where it was loaded in the crashed process
    // Linux: the GNU build ID (-Wl,--build-id=sha1, 20 bytes). Windows: the PDB's
    // GUID (16 bytes) and age (4 bytes, little-endian), as symbol servers key them.
    // Size 0 if the module has none.
    u8 build_id[kMaxBuildIdSize];
    u8 build_id_size;
    char path[kMaxPathSize];  // UTF-8, null-terminated; cut off if longer
};

struct CrashFrame {
    static constexpr u32 kNoModule = ~u32{0};

    u64 offset;  // in the module; the plain address if module is kNoModule
    u32 module;  // index into CrashStackTrace::modules, or kNoModule
};

// About 20 KB: keep it in static storage, never on a signal stack.
struct CrashStackTrace {
    static constexpr u32 kMaxModules = 32;  // only modules that appear in the trace

    u32 frame_count;
    u32 module_count;
    // Frames left out between frames[kInnermostStackFrames - 1] and
    // frames[kInnermostStackFrames]; 0 if the whole stack fits.
    u32 skipped_frames;
    CrashFrame frames[kMaxStackFrames];
    CrashModule modules[kMaxModules];
};

// Fills out with the stack of the crashing thread. context is what the handler got:
// the ucontext_t* of a signal handler (Linux) or the EXCEPTION_POINTERS* of an
// exception filter (Windows); the trace then starts at the instruction that faulted.
// With null it starts at the caller.
//
// Takes no lock and allocates nothing, so it works on an alternate signal stack and
// after a stack overflow. On Linux it needs about 5 KB of stack, the kernel's signal
// frame included, which is larger on CPUs with AVX-512: the thread start hook sizes
// the alternate signal stack from sysconf(_SC_SIGSTKSZ). On Windows it runs in the
// stack Windows keeps for the handler (32 KB in fibers, and the thread start hook asks
// for the same, Thread.h). On Linux this relies on libgcc's unwinder finding unwind
// tables through _dl_find_object (GCC 12 and glibc 2.35, both D2's minimum;
// build.binary_policy checks that the unwinder uses it); code that registers its own
// unwind tables at run time (a JIT) would bring a lock back.
GE_OS_API void capture_crash_stack_trace(CrashStackTrace& out, const void* context) noexcept;

}  // namespace ge::os
