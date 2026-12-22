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

}  // namespace

void futex_wait(const std::atomic<u32>& value, u32 expected) noexcept
{
    WaitOnAddress(wait_address(value), &expected, sizeof(expected), INFINITE);
}

bool futex_wait_for(const std::atomic<u32>& value, u32 expected, u64 timeout_ns) noexcept
{
    constexpr u64 kMillisecond = 1'000'000;
    constexpr u64 kLongest = INFINITE - 1;  // 49 days
    const u64 wanted = timeout_ns / kMillisecond + (timeout_ns % kMillisecond != 0 ? 1 : 0);
    const u64 limit = wanted < kLongest ? wanted : kLongest;
    if (WaitOnAddress(wait_address(value), &expected, sizeof(expected), static_cast<DWORD>(limit))) {
        return true;
    }
    // A wait that was cut to 49 days is an early return, not a timeout.
    return GetLastError() != ERROR_TIMEOUT || limit < wanted;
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
