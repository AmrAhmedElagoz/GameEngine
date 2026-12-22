// Futex on Windows: WaitOnAddress (F5.7). See ge/os/Futex.h.

#include "ge/os/Futex.h"

#include <windows.h>

namespace ge::os {
namespace {

// The API takes non-const pointers but only reads through them.
void* wait_address(const std::atomic<u32>& value) noexcept
{
    return const_cast<std::atomic<u32>*>(&value);
}

// Rounded up, so a wait never asks for less than it was given. Longer than 49 days is
// cut to 49 days; the caller then waits again.
DWORD whole_milliseconds(u64 ns) noexcept
{
    constexpr u64 kMillisecond = 1'000'000;
    constexpr u64 kLongest = INFINITE - 1;
    const u64 ms = ns / kMillisecond + (ns % kMillisecond != 0 ? 1 : 0);
    return static_cast<DWORD>(ms < kLongest ? ms : kLongest);
}

// Split into seconds and the rest, so it cannot overflow for any time a process lives.
u64 nanoseconds_since(const LARGE_INTEGER& start) noexcept
{
    LARGE_INTEGER now;
    LARGE_INTEGER frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    const u64 ticks = static_cast<u64>(now.QuadPart - start.QuadPart);
    const u64 per_second = static_cast<u64>(frequency.QuadPart);
    return ticks / per_second * 1'000'000'000 + ticks % per_second * 1'000'000'000 / per_second;
}

}  // namespace

void futex_wait(const std::atomic<u32>& value, u32 expected) noexcept
{
    WaitOnAddress(wait_address(value), &expected, sizeof(expected), INFINITE);
}

bool futex_wait_for(const std::atomic<u32>& value, u32 expected, u64 timeout_ns) noexcept
{
    // Windows counts a timeout from the last timer tick, not from the call, so it can
    // report one up to a tick early. Check the clock and wait again for the rest.
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    u64 remaining_ns = timeout_ns;
    for (;;) {
        const DWORD ms = whole_milliseconds(remaining_ns);
        if (WaitOnAddress(wait_address(value), &expected, sizeof(expected), ms)) {
            return true;
        }
        if (GetLastError() != ERROR_TIMEOUT) {
            return true;
        }
        const u64 elapsed = nanoseconds_since(start);
        if (elapsed >= timeout_ns) {
            return false;
        }
        remaining_ns = timeout_ns - elapsed;
    }
}

void futex_wake(const std::atomic<u32>& value, u32 count) noexcept
{
    // Windows wakes one or all. One call per thread, up to a point: a caller with more
    // work than that wants everybody, and waking too many is allowed.
    constexpr u32 kMostSingleWakes = 64;
    if (count > kMostSingleWakes) {
        WakeByAddressAll(wait_address(value));
        return;
    }
    for (u32 i = 0; i < count; ++i) {
        WakeByAddressSingle(wait_address(value));
    }
}

void futex_wake_all(const std::atomic<u32>& value) noexcept
{
    WakeByAddressAll(wait_address(value));
}

}  // namespace ge::os
