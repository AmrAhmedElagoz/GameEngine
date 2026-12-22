// Futex on Linux (F5.7). See ge/os/Futex.h.

#include "ge/os/Futex.h"

#include <cerrno>
#include <climits>
#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace ge::os {
namespace {

// Private: only threads of this process wait on the value, which spares the kernel
// from looking up the memory page behind it.
long futex_call(const std::atomic<u32>& value, int operation, u32 argument, const timespec* timeout) noexcept
{
    return syscall(SYS_futex, &value, operation | FUTEX_PRIVATE_FLAG, argument, timeout, nullptr, 0);
}

}  // namespace

void futex_wait(const std::atomic<u32>& value, u32 expected) noexcept
{
    futex_call(value, FUTEX_WAIT, expected, nullptr);  // woken, changed or interrupted: the caller looks again
}

bool futex_wait_for(const std::atomic<u32>& value, u32 expected, u64 timeout_ns) noexcept
{
    constexpr u64 kSecond = 1'000'000'000;
    const timespec timeout{static_cast<time_t>(timeout_ns / kSecond), static_cast<long>(timeout_ns % kSecond)};
    return futex_call(value, FUTEX_WAIT, expected, &timeout) == 0 || errno != ETIMEDOUT;
}

void futex_wake(const std::atomic<u32>& value, u32 count) noexcept
{
    // The kernel reads the count as an int and always wakes at least one thread, so
    // 0 and anything above INT_MAX (negative to the kernel) would each wake one.
    if (count == 0) {
        return;
    }
    futex_call(value, FUTEX_WAKE, count < INT_MAX ? count : INT_MAX, nullptr);
}

void futex_wake_all(const std::atomic<u32>& value) noexcept
{
    futex_call(value, FUTEX_WAKE, INT_MAX, nullptr);
}

}  // namespace ge::os
