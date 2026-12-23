#pragma once

// Time helpers shared by the Windows waits (futex, this_thread::sleep). F5.9 brings
// the engine's clock; these stay private to os.

#include <windows.h>

#include "ge/base/Types.h"

namespace ge::os::detail {

// Rounded up, so a wait never asks for less than it was given. Longer than 49 days is
// cut to 49 days; the caller then waits again.
inline DWORD whole_milliseconds(u64 ns) noexcept
{
    constexpr u64 kMillisecond = 1'000'000;
    constexpr u64 kLongest = INFINITE - 1;
    const u64 ms = ns / kMillisecond + (ns % kMillisecond != 0 ? 1 : 0);
    return static_cast<DWORD>(ms < kLongest ? ms : kLongest);
}

// Split into seconds and the rest, so it cannot overflow for any time a process lives.
inline u64 nanoseconds_since(const LARGE_INTEGER& start) noexcept
{
    LARGE_INTEGER now;
    LARGE_INTEGER frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    const u64 ticks = static_cast<u64>(now.QuadPart - start.QuadPart);
    const u64 per_second = static_cast<u64>(frequency.QuadPart);
    return ticks / per_second * 1'000'000'000 + ticks % per_second * 1'000'000'000 / per_second;
}

}  // namespace ge::os::detail
