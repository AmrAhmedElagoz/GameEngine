// System info on Windows (F5.13). See ge/os/SystemInfo.h; the shared part is in
// src/system/SystemInfo.cpp.
//
// Topology from GetLogicalProcessorInformationEx: cores with their EfficiencyClass
// (higher is faster) and SMT siblings, and every L2 and L3 cache with the CPUs that
// share it. Usable CPUs from the process's groups and affinity mask. Quota: the hard
// CPU rate cap of the job object the process runs in. The OS version from
// RtlGetVersion, which compatibility shims do not change; its name from the registry.

#include "ge/os/SystemInfo.h"

#include <windows.h>

#include <cstdio>
#include <cstring>

#include "system/SystemInfoDetail.h"

namespace ge::os {
namespace {

constexpr u32 kMaxCpus = CpuTopology::kMaxCpus;
constexpr u16 kNone = CpuTopology::kNoCache;

// Calls f(cpu) for every CPU in a group affinity, numbered as in CpuSet.
template <class F>
void for_each_cpu(const GROUP_AFFINITY& affinity, F f) noexcept
{
    for (u32 bit = 0; bit < 64; ++bit) {
        const u32 cpu = u32{affinity.Group} * 64 + bit;
        if ((affinity.Mask >> bit & 1) != 0 && cpu < kMaxCpus) {
            f(cpu);
        }
    }
}

// How many group masks an entry holds: its count, but never more than fit in the
// entry's Size. Wine 6 leaves CACHE_RELATIONSHIP::GroupCount uninitialized (about
// 200 was seen), and a mask read past the entry crashed. 0 means one (Windows before
// 10 20H2 had no GroupCount for caches).
WORD mask_count(const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX& info, const void* first_mask, WORD count) noexcept
{
    const auto* const start = reinterpret_cast<const u8*>(&info);
    const auto offset = static_cast<usize>(static_cast<const u8*>(first_mask) - start);
    const usize fit = info.Size > offset ? (info.Size - offset) / sizeof(GROUP_AFFINITY) : 0;
    const usize wanted = count != 0 ? count : 1;
    return static_cast<WORD>(wanted < fit ? wanted : fit);
}

// What GetLogicalProcessorInformationEx says, by CPU number.
struct PerCpu {
    bool present[kMaxCpus];
    u16 core[kMaxCpus];
    u8 smt_index[kMaxCpus];
    u8 efficiency_class[kMaxCpus];
    u16 l2[kMaxCpus];
    u16 l3[kMaxCpus];
};

// The process's processor groups. Only needed with more than 64 logical CPUs; Wine 6
// declares the call but aborts in it, so it is guarded like the CPU set calls
// (Thread.cpp). Plain C, no objects to unwind, so the __try is legal everywhere.
BOOL process_groups(USHORT* count, USHORT* groups) noexcept
{
    __try {
        return GetProcessGroupAffinity(GetCurrentProcess(), count, groups);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return FALSE;
    }
}

// The CPUs the process may run on: the groups it has, and in its primary group only
// those of its affinity mask. With one group (64 logical CPUs or fewer, nearly every
// machine) the mask alone says it.
void mark_usable(CpuTopology& topology) noexcept
{
    DWORD_PTR process_mask = 0;
    DWORD_PTR system_mask = 0;
    const bool have_mask = GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask) != FALSE;
    USHORT groups[64] = {};
    USHORT group_count = 64;
    const bool have_groups = GetActiveProcessorGroupCount() > 1 && process_groups(&group_count, groups) != FALSE;
    const u32 primary = have_groups && group_count != 0 ? groups[0] : 0;
    for (u32 i = 0; i < topology.logical_count; ++i) {
        LogicalCpu& cpu = topology.cpus[i];
        const u32 group = cpu.cpu / 64;
        bool in_group = have_groups ? false : group == 0;
        for (USHORT g = 0; have_groups && g < group_count; ++g) {
            in_group = in_group || groups[g] == group;
        }
        const bool in_mask = !have_mask || group != primary || (process_mask >> (cpu.cpu % 64) & 1) != 0;
        cpu.usable = in_group && in_mask;
    }
}

// CPUs' worth of time the job object allows, rounded up; 0 for no hard cap. CpuRate
// and MaxRate are in 1/100 % of the whole machine.
u32 read_cpu_quota(u32 logical_count) noexcept
{
    JOBOBJECT_CPU_RATE_CONTROL_INFORMATION rate{};
    if (QueryInformationJobObject(nullptr, JobObjectCpuRateControlInformation, &rate, sizeof(rate), nullptr) == FALSE
        || (rate.ControlFlags & JOB_OBJECT_CPU_RATE_CONTROL_ENABLE) == 0) {
        return 0;
    }
    u64 hundredths = 0;
    if ((rate.ControlFlags & JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP) != 0) {
        hundredths = rate.CpuRate;
    } else if ((rate.ControlFlags & JOB_OBJECT_CPU_RATE_CONTROL_MIN_MAX_RATE) != 0) {
        hundredths = rate.MaxRate;
    }
    if (hundredths == 0 || hundredths >= 10000) {
        return 0;
    }
    return static_cast<u32>((hundredths * logical_count + 9999) / 10000);
}

// A registry string, converted from UTF-16 to UTF-8; false if it is missing.
bool read_registry_string(const wchar_t* key, const wchar_t* value, char* out, usize capacity) noexcept
{
    wchar_t wide[128] = {};
    DWORD bytes = sizeof(wide);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ, nullptr, wide, &bytes) != ERROR_SUCCESS) {
        return false;
    }
    usize used = 0;
    for (usize i = 0; i < sizeof(wide) / sizeof(wide[0]) && wide[i] != 0; ++i) {
        u32 c = wide[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < sizeof(wide) / sizeof(wide[0]) && wide[i + 1] >= 0xDC00
            && wide[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (wide[i + 1] - 0xDC00u);
            ++i;
        }
        char bytes_of[4];
        const usize count = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (count == 1) {
            bytes_of[0] = static_cast<char>(c);
        } else {
            for (usize k = count - 1; k > 0; --k) {
                bytes_of[k] = static_cast<char>(0x80 | (c & 0x3F));
                c >>= 6;
            }
            bytes_of[0] = static_cast<char>((count == 2 ? 0xC0 : count == 3 ? 0xE0 : 0xF0) | c);
        }
        if (used + count >= capacity) {
            break;
        }
        std::memcpy(out + used, bytes_of, count);
        used += count;
    }
    out[used] = '\0';
    return used != 0;
}

}  // namespace

namespace detail {

void read_topology(CpuTopology& topology) noexcept
{
    static PerCpu per_cpu;  // about 9 KB; under the read-once lock (system/SystemInfo.cpp)
    per_cpu = {};
    for (u32 cpu = 0; cpu < kMaxCpus; ++cpu) {
        per_cpu.l2[cpu] = kNone;
        per_cpu.l3[cpu] = kNone;
    }

    DWORD length = 0;
    GetLogicalProcessorInformationEx(RelationAll, nullptr, &length);
    void* const buffer = length != 0 ? VirtualAlloc(nullptr, length, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)
                                     : nullptr;
    const bool listed = buffer != nullptr
        && GetLogicalProcessorInformationEx(RelationAll, static_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer),
                                            &length)
            != FALSE;

    u32 core_count = 0;
    if (listed) {
        const auto* entry = static_cast<const u8*>(buffer);
        const u8* const end = entry + length;
        while (entry < end) {
            const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(entry);
            if (info->Size == 0) {
                break;
            }
            if (info->Relationship == RelationProcessorCore) {
                const u16 core = static_cast<u16>(core_count++);
                u8 thread = 0;
                const WORD masks = mask_count(*info, info->Processor.GroupMask, info->Processor.GroupCount);
                for (WORD g = 0; g < masks; ++g) {
                    for_each_cpu(info->Processor.GroupMask[g], [&](u32 cpu) {
                        per_cpu.present[cpu] = true;
                        per_cpu.core[cpu] = core;
                        per_cpu.smt_index[cpu] = thread++;
                        per_cpu.efficiency_class[cpu] = info->Processor.EfficiencyClass;
                    });
                }
            } else if (info->Relationship == RelationCache && (info->Cache.Level == 2 || info->Cache.Level == 3)
                       && (info->Cache.Type == CacheUnified || info->Cache.Type == CacheData)) {
                const bool is_l2 = info->Cache.Level == 2;
                CacheGroup* groups = is_l2 ? topology.l2 : topology.l3;
                u32& group_count = is_l2 ? topology.l2_count : topology.l3_count;
                if (group_count < kMaxCpus) {
                    const u16 group = static_cast<u16>(group_count++);
                    groups[group].size = info->Cache.CacheSize;
                    groups[group].cpu_count = 0;
                    const WORD masks = mask_count(*info, info->Cache.GroupMasks, info->Cache.GroupCount);
                    for (WORD g = 0; g < masks; ++g) {
                        for_each_cpu(info->Cache.GroupMasks[g], [&](u32 cpu) {
                            (is_l2 ? per_cpu.l2 : per_cpu.l3)[cpu] = group;
                            ++groups[group].cpu_count;
                        });
                    }
                }
            }
            entry += info->Size;
        }
    }
    if (buffer != nullptr) {
        VirtualFree(buffer, 0, MEM_RELEASE);
    }

    if (listed && core_count != 0) {
        for (u32 cpu = 0; cpu < kMaxCpus; ++cpu) {
            if (!per_cpu.present[cpu]) {
                continue;
            }
            LogicalCpu& out = topology.cpus[topology.logical_count++];
            out.cpu = static_cast<u16>(cpu);
            out.core = per_cpu.core[cpu];
            out.smt_index = per_cpu.smt_index[cpu];
            out.performance_class = per_cpu.efficiency_class[cpu];
            out.l2 = per_cpu.l2[cpu];
            out.l3 = per_cpu.l3[cpu];
        }
        topology.detailed = topology.l2_count != 0;
    } else {
        // Nothing described: one core per active logical CPU.
        topology.l2_count = topology.l3_count = 0;
        const WORD group_count = GetActiveProcessorGroupCount();
        for (WORD group = 0; group < group_count; ++group) {
            const DWORD count = GetActiveProcessorCount(group);
            for (DWORD bit = 0; bit < count && bit < 64; ++bit) {
                const u32 cpu = u32{group} * 64 + bit;
                if (cpu < kMaxCpus) {
                    LogicalCpu& out = topology.cpus[topology.logical_count];
                    out.cpu = static_cast<u16>(cpu);
                    out.core = static_cast<u16>(topology.logical_count);
                    out.l2 = out.l3 = kNone;
                    ++topology.logical_count;
                }
            }
        }
        topology.detailed = false;
    }
    mark_usable(topology);
    topology.cpu_quota = read_cpu_quota(topology.logical_count);
}

void read_os_info(OsInfo& info) noexcept
{
    HMODULE const ntdll = GetModuleHandleW(L"ntdll.dll");
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    const auto rtl_get_version = ntdll != nullptr
        ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"))
        : nullptr;
    RTL_OSVERSIONINFOW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    if (rtl_get_version != nullptr && rtl_get_version(&version) == 0) {
        info.major = version.dwMajorVersion;
        info.minor = version.dwMinorVersion;
        info.build = version.dwBuildNumber;
    }

    // ProductName says "Windows 10 ..." on Windows 11 too; the build tells them apart.
    if (!read_registry_string(L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"ProductName", info.name,
                              sizeof(info.name))) {
        std::snprintf(info.name, sizeof(info.name), "Windows");
    }
    if (info.major == 10 && info.build >= 22000 && std::strncmp(info.name, "Windows 10", 10) == 0) {
        info.name[9] = '1';
    }

    using WineGetVersionFn = const char*(CDECL*)();
    const auto wine_get_version = ntdll != nullptr
        ? reinterpret_cast<WineGetVersionFn>(GetProcAddress(ntdll, "wine_get_version"))
        : nullptr;
    if (wine_get_version != nullptr) {
        const char* wine = wine_get_version();
        std::snprintf(info.wine_version, sizeof(info.wine_version), "%s", wine != nullptr ? wine : "?");
    }
}

}  // namespace detail

MemoryStatus memory_status() noexcept
{
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) == FALSE) {
        return {};
    }
    return {status.ullTotalPhys, status.ullAvailPhys};
}

}  // namespace ge::os
