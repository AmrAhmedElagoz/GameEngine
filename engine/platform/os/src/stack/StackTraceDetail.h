#pragma once

// What the stack trace files share (F5.14). See ge/os/StackTrace.h.
//
//   src/linux/StackWalk.cpp, src/windows/StackWalk.cpp   walking, modules (signal-safe)
//   src/stack/StackTrace.cpp                             capture, crash capture, printing
//   exceptions/StackTraceSymbols.cpp                     names, through cpptrace (D4)

#include <algorithm>

#include "ge/base/Types.h"
#include "ge/os/StackTrace.h"

namespace ge::os::detail {

// Return false to stop the walk.
using FrameVisitor = bool (*)(void* user_data, u64 address);

// Calls visit for each frame of the calling thread, innermost first, starting at the
// caller of walk_stack() after skip more frames, or with a crash context at the
// instruction that faulted (skip is then ignored). Stops at the end of the stack, at
// a frame it cannot unwind, or when the stack pointer does not move outward. Takes no
// lock and allocates nothing.
void walk_stack(const void* context, u32 skip, FrameVisitor visit, void* user_data) noexcept;

// Where a module was loaded: base is what offsets are counted from, and [start, end)
// is the part of it that holds the address asked about (its code, for a frame), which
// need not be the whole module.
struct ModuleRange {
    u64 base;
    u64 start;
    u64 end;
};

// The module that contains address. False if none does. The second also reads its
// build ID and path. Both take no lock and allocate nothing.
bool find_module_range(u64 address, ModuleRange& range) noexcept;
bool describe_module(u64 address, CrashModule& module) noexcept;

// Writes text to stderr, in one call if it can. Signal-safe.
void write_stderr(const char* text, usize length) noexcept;

// Keeps the innermost and the outermost frames of a walk of any depth, in a fixed
// array: the first kInnermostStackFrames go in order, the rest into a ring of the
// last kMaxStackFrames - kInnermostStackFrames, which finish() puts in order.
// Address(slot) returns a reference to the address stored in a slot.
template <class Slot, u64& (*Address)(Slot&)>
struct BothEnds {
    static constexpr u32 kRing = kMaxStackFrames - kInnermostStackFrames;

    Slot* frames;
    u64 seen = 0;

    static bool visit(void* user_data, u64 address)
    {
        auto& self = *static_cast<BothEnds*>(user_data);
        const u64 index = self.seen < kMaxStackFrames ? self.seen
                                                      : kInnermostStackFrames + (self.seen - kInnermostStackFrames) % kRing;
        Address(self.frames[index]) = address;
        ++self.seen;
        return true;
    }

    // Returns the frame count and sets skipped to the frames left out.
    u32 finish(u32& skipped)
    {
        if (seen <= kMaxStackFrames) {
            skipped = 0;
            return static_cast<u32>(seen);
        }
        // The oldest slot of the ring is the one the next frame would have taken.
        const u64 oldest = (seen - kInnermostStackFrames) % kRing;
        Slot* ring = frames + kInnermostStackFrames;
        std::rotate(ring, ring + oldest, ring + kRing);
        const u64 left_out = seen - kMaxStackFrames;
        skipped = left_out < ~u32{0} ? static_cast<u32>(left_out) : ~u32{0};
        return kMaxStackFrames;
    }
};

inline u64& plain_address(u64& slot)
{
    return slot;
}

}  // namespace ge::os::detail
