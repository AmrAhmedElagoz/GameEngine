#pragma once

// Memory debugging (F2.8; D21): the leak report, call stacks of leaked blocks, and guard
// pages. Debug and Development only: Profile and Shipping have none of this code, so a
// caller puts its calls in #if GE_MEMORY_DETAIL.
//
//   int main(int argc, char** argv)
//   {
//   #if GE_MEMORY_DETAIL
//       ge::memory_debug::begin_leak_check({.call_stacks_one_in = 1});
//   #endif
//       ge::os::initialize();
//       ...
//       ge::os::shutdown();
//   #if GE_MEMORY_DETAIL
//       ge::memory_debug::report_leaks();
//   #endif
//   }
//
//   memory leaks: 2 blocks, 128 bytes not freed
//     jobs: 2 blocks, 128 bytes
//   128 bytes in 2 blocks (jobs), allocated at:
//     #0  make_queue() at engine/core/jobs/src/Queue.cpp:41
//     #1  ...
//
// The leak report compares each tag's totals (MemoryTag.h) with those at
// begin_leak_check(), so it costs nothing while the program runs and is exact: every
// block of the engine heap is counted, whether or not its call stack was recorded.
// Call it once every other engine thread has been joined: after os::shutdown().
//
// Call stacks are off unless asked for. Each recorded block costs a stack walk (around a
// microsecond) and a place in a table of kMaxRecordedBlocks. call_stacks_one_in = N
// records about one block in N, picked by a hash of its address, so the others cost a
// few instructions and threads share nothing. To find one leaked block use 1; to find
// what leaks thousands, 64 is plenty.
//
// Guard pages, for a subsystem suspected of writing past its blocks:
//
//   ge::memory_debug::set_guard_pages(ge::MemoryTag::jobs, true);
//
// From then on every heap block of that tag gets pages of its own and ends right in front
// of a page nobody may touch: reading or writing past the end faults at the instruction
// that does it, and so does using the block after it was freed. What cannot fault is
// checked when the block is freed: the bytes just before it, and up to align - 1 bytes
// after it when its size is not a multiple of its alignment. A block takes at least
// 4 KB of memory and two system calls, so choose tags, not everything. It covers
// HeapAlloc, the C-style heap and operator new (by tag scope); blocks inside an arena or
// a pool are not blocks of the heap.
//
// Fill patterns (Debug only, always on): memory that an allocator takes back is
// overwritten with kFreedFill, so a stale read gives obvious garbage: a frame's memory
// when its buffer is used again (F2.4), a StackArena's when a scope is popped, a pool's
// blocks when they are freed. The heap's own blocks get the same from mimalloc, which
// also fills new blocks with kNewFill (not those on pages fresh from the OS, which are
// zero). ASan builds poison the memory instead, and report the access.

#include "ge/base/MemoryTag.h"
#include "ge/base/Types.h"
#include "ge/base/api.h"

#if GE_MEMORY_DETAIL

namespace ge::memory_debug {

inline constexpr unsigned char kNewFill = 0xD0;    // mimalloc's MI_DEBUG_UNINIT
inline constexpr unsigned char kFreedFill = 0xDF;  // mimalloc's MI_DEBUG_FREED

// --- Leaks ----------------------------------------------------------------------------

inline constexpr u32 kMaxRecordedBlocks = 1u << 16;  // alive at the same time
inline constexpr u32 kMaxRecordedFrames = 24;

struct LeakCheckOptions {
    // 0: no call stacks. 1: of every block. N: of about one block in N.
    u32 call_stacks_one_in = 0;
};

// Blocks alive now are not leaks: report_leaks() counts from here. Forgets the call
// stacks recorded before. Call it before other engine threads start.
GE_BASE_API void begin_leak_check(const LeakCheckOptions& options = {}) noexcept;

struct LeakReport {
    i64 blocks = 0;  // summed over the tags that have more than at begin_leak_check()
    i64 bytes = 0;
};

// Logs what was allocated since begin_leak_check() (else since the start of the program)
// and not freed: a line per tag, then the recorded call stacks, the most bytes first.
// Nothing to report is one line. It changes nothing, so it can be called again.
GE_BASE_API LeakReport report_leaks() noexcept;

// How base gets call stacks. os's functions fit as they are (ge/os/StackTrace.h):
// {.capture = &ge::os::capture_stack_trace, .format = &ge::os::format_stack_trace}.
// They stay installed after os::shutdown(), for the report. Without them a report has no
// call stacks.
struct CallStackHooks {
    // Fills frames, innermost first, leaving out its own and skip more. Runs inside the
    // heap: it must not allocate.
    u32 (*capture)(u64* frames, u32 capacity, u32 skip) noexcept = nullptr;
    // Writes one line per frame, each ending in '\n'; returns the length.
    usize (*format)(const u64* frames, u32 count, char* buffer, usize capacity) noexcept = nullptr;
};
GE_BASE_API void set_call_stack_hooks(const CallStackHooks& hooks) noexcept;

// --- Guard pages ------------------------------------------------------------------------

// Blocks of the tag allocated from now on get guard pages, or no longer do. Any thread.
// Needs the page allocator (os::initialize()) the first time; returns false without it,
// or if the OS has no address space left. Guarded blocks may outlive os::shutdown().
// At most kMaxGuardedBlocks are alive at a time (Linux limits a process's mappings): the
// ones after that are ordinary heap blocks, and a warning is logged once.
inline constexpr u32 kMaxGuardedBlocks = 16384;
GE_BASE_API bool set_guard_pages(MemoryTag tag, bool enabled) noexcept;

}  // namespace ge::memory_debug

#endif  // GE_MEMORY_DETAIL
