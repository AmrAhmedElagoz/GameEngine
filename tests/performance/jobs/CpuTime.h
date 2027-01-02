#pragma once

// How much CPU time this process uses, for the job benchmarks.

#include "ge/base/Types.h"

#if defined(_WIN32)
#    include <windows.h>

#    include <intrin.h>  // __rdtsc: MSVC has it only here
#else
#    include <ctime>
#endif

namespace ge::bench {

// The CPU time that all threads of this process have used, and the time now, in the same unit.
struct CpuTime {
    u64 used = 0;
    u64 now = 0;
};

// Windows: cycles. GetProcessTimes() charges a whole timer tick (15.6 ms) to whatever runs when it
// ends. A frame that starts when a sleep ends, right after a tick, is over before the next one, so
// it read 0 %. The cycles are counted at each thread switch, at the rate of the TSC. Wine does not
// have them and always returns 0.
inline CpuTime cpu_time() noexcept
{
#if defined(_WIN32)
    ULONG64 cycles = 0;
    QueryProcessCycleTime(GetCurrentProcess(), &cycles);
    return {.used = cycles, .now = __rdtsc()};
#else
    const auto ns = [](clockid_t clock) {
        timespec time = {};
        clock_gettime(clock, &time);
        return static_cast<u64>(time.tv_sec) * 1'000'000'000 + static_cast<u64>(time.tv_nsec);
    };
    return {.used = ns(CLOCK_PROCESS_CPUTIME_ID), .now = ns(CLOCK_MONOTONIC)};
#endif
}

// How many CPUs the process kept busy between the two.
inline f64 busy_cpus(const CpuTime& before, const CpuTime& after) noexcept
{
    return static_cast<f64>(after.used - before.used) / static_cast<f64>(after.now - before.now);
}

}  // namespace ge::bench
