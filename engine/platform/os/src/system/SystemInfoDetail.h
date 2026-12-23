#pragma once

// What the system info code of both OSes shares (F5.13). See ge/os/SystemInfo.h.

#include "ge/os/SystemInfo.h"

namespace ge::os::detail {

// CPUID: out is EAX, EBX, ECX, EDX.
void cpuid(u32 leaf, u32 subleaf, u32 (&out)[4]) noexcept;

// The OS part (src/linux/SystemInfo.cpp, src/windows/SystemInfo.cpp). read_topology()
// fills the logical CPUs in order with cpu, core, l2, l3, smt_index, usable and a raw
// performance_class (any values, higher is faster; 0 everywhere if all cores are
// alike), the cache groups, cpu_quota and detailed; finish_topology() does the rest.
void read_topology(CpuTopology& topology) noexcept;
void read_os_info(OsInfo& info) noexcept;

// Shared (src/system/SystemInfo.cpp): makes the raw classes dense from 0, gives each
// logical CPU its kind and counts cores, kinds and usable CPUs.
void finish_topology(CpuTopology& topology) noexcept;

}  // namespace ge::os::detail
