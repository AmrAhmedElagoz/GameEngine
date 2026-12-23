// System info on Linux (F5.13). See ge/os/SystemInfo.h; the shared part is in
// src/system/SystemInfo.cpp.
//
// Topology from sysfs: /sys/devices/system/cpu/cpuN/topology (core, package) and
// cache/indexK (levels, sizes, which CPUs share them). Kinds of core: Intel lists
// them in /sys/devices/cpu_core/cpus and cpu_atom/cpus; without those, a hybrid CPU is
// asked with CPUID on each CPU (Intel leaf 0x1A, AMD leaf 0x80000026). Quota: the
// cgroup's cpu.max (v2) or CFS quota (v1). Everything is read with plain read(2) into
// stack buffers: nothing allocates.

#include "ge/os/SystemInfo.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sched.h>
#include <sys/utsname.h>
#include <unistd.h>

#include "system/SystemInfoDetail.h"
#include "thread/ThreadDetail.h"

namespace ge::os {
namespace {

constexpr u32 kMaxCpus = CpuTopology::kMaxCpus;
constexpr u16 kNone = CpuTopology::kNoCache;

// Reads a small file into buffer, terminated; false if it cannot be read.
bool read_sys_text(const char* path, char* buffer, usize capacity) noexcept
{
    const int file = open(path, O_RDONLY | O_CLOEXEC);
    if (file < 0) {
        return false;
    }
    usize used = 0;
    while (used + 1 < capacity) {
        const ssize_t got = read(file, buffer + used, capacity - 1 - used);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            break;
        }
        used += static_cast<usize>(got);
    }
    close(file);
    buffer[used] = '\0';
    return used != 0;
}

bool read_sys_number(const char* path, long long& value) noexcept
{
    char text[64];
    if (!read_sys_text(path, text, sizeof(text))) {
        return false;
    }
    char* end = nullptr;
    value = std::strtoll(text, &end, 10);
    return end != text;
}

// A list such as "0-3,8,10-11" into a CpuSet; CPUs past CpuSet::kMaxCpus are dropped.
bool parse_cpu_list(const char* text, CpuSet& set) noexcept
{
    const char* cursor = text;
    bool any = false;
    while (*cursor >= '0' && *cursor <= '9') {
        char* end = nullptr;
        const unsigned long first = std::strtoul(cursor, &end, 10);
        unsigned long last = first;
        if (*end == '-') {
            last = std::strtoul(end + 1, &end, 10);
        }
        for (unsigned long cpu = first; cpu <= last && cpu < kMaxCpus; ++cpu) {
            set.add(static_cast<u32>(cpu));
            any = true;
        }
        cursor = *end == ',' ? end + 1 : end;
    }
    return any;
}

bool read_sys_cpu_list(const char* path, CpuSet& set) noexcept
{
    char text[4096];
    return read_sys_text(path, text, sizeof(text)) && parse_cpu_list(text, set);
}

// "48K", "2048K", "24M" in bytes.
u32 parse_cache_size(const char* text) noexcept
{
    char* end = nullptr;
    const unsigned long long number = std::strtoull(text, &end, 10);
    const unsigned long long scale = *end == 'K' ? 1024ULL : *end == 'M' ? 1024ULL * 1024 : 1;
    const unsigned long long bytes = number * scale;
    return bytes < 0xFFFFFFFFULL ? static_cast<u32>(bytes) : 0xFFFFFFFFU;
}

// --- Cache groups ----------------------------------------------------------------------

// A cache instance is named after the lowest CPU that shares it.
struct CacheTable {
    u16 group_of_first_cpu[kMaxCpus];

    CacheTable() noexcept
    {
        for (u16& group : group_of_first_cpu) {
            group = kNone;
        }
    }
};

void read_caches(CpuTopology& topology, LogicalCpu& cpu, CacheTable& l2, CacheTable& l3) noexcept
{
    cpu.l2 = kNone;
    cpu.l3 = kNone;
    char path[128];
    char text[256];
    for (int index = 0; index < 16; ++index) {
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/cache/index%d/level", cpu.cpu, index);
        long long level = 0;
        if (!read_sys_number(path, level)) {
            break;
        }
        if (level != 2 && level != 3) {
            continue;
        }
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/cache/index%d/type", cpu.cpu, index);
        if (!read_sys_text(path, text, sizeof(text)) || std::strncmp(text, "Instruction", 11) == 0) {
            continue;
        }
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/cache/index%d/shared_cpu_list", cpu.cpu,
                      index);
        CpuSet shared;
        if (!read_sys_cpu_list(path, shared)) {
            continue;
        }
        u32 first = 0;
        while (first < kMaxCpus && !shared.contains(first)) {
            ++first;
        }
        CacheTable& table = level == 2 ? l2 : l3;
        CacheGroup* groups = level == 2 ? topology.l2 : topology.l3;
        u32& group_count = level == 2 ? topology.l2_count : topology.l3_count;
        u16& group = table.group_of_first_cpu[first < kMaxCpus ? first : 0];
        if (group == kNone) {
            group = static_cast<u16>(group_count++);
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/cache/index%d/size", cpu.cpu, index);
            groups[group].size = read_sys_text(path, text, sizeof(text)) ? parse_cache_size(text) : 0;
            groups[group].cpu_count = 0;
        }
        ++groups[group].cpu_count;
        (level == 2 ? cpu.l2 : cpu.l3) = group;
    }
}

// --- Kinds of core -----------------------------------------------------------------------

// Runs cpuid on each usable logical CPU, by moving the calling thread there, and
// stores raw(cpu) as its raw class. Puts the thread's own affinity back.
template <class Raw>
void classify_with_cpuid(CpuTopology& topology, Raw raw) noexcept
{
    cpu_set_t own;
    if (sched_getaffinity(0, sizeof(own), &own) != 0) {
        return;
    }
    for (u32 i = 0; i < topology.logical_count; ++i) {
        LogicalCpu& cpu = topology.cpus[i];
        cpu_set_t one;
        CPU_ZERO(&one);
        CPU_SET(cpu.cpu, &one);
        if (cpu.usable && sched_setaffinity(0, sizeof(one), &one) == 0) {
            cpu.performance_class = raw();
        }
    }
    sched_setaffinity(0, sizeof(own), &own);
}

// Higher is faster. Intel: core > atom, and an atom without L3 (Meteor Lake's
// low-power cores) below the others.
void classify_cores(CpuTopology& topology) noexcept
{
    CpuSet big;
    CpuSet little;
    const bool listed = read_sys_cpu_list("/sys/devices/cpu_core/cpus", big)
        && read_sys_cpu_list("/sys/devices/cpu_atom/cpus", little);
    if (listed) {
        for (u32 i = 0; i < topology.logical_count; ++i) {
            LogicalCpu& cpu = topology.cpus[i];
            cpu.performance_class = big.contains(cpu.cpu) ? 2 : cpu.l3 != kNone ? 1 : 0;
        }
        return;
    }

    const CpuInfo& info = cpu_info();
    u32 r[4] = {};
    detail::cpuid(0, 0, r);
    const u32 highest = r[0];
    detail::cpuid(0x80000000, 0, r);
    const u32 highest_extended = r[0];
    if (info.vendor == CpuVendor::intel && highest >= 0x1A) {
        detail::cpuid(7, 0, r);
        if ((r[3] >> 15 & 1) == 0) {
            return;  // not a hybrid CPU
        }
        // Leaf 0x1A EAX[31:24]: 0x40 core, 0x20 atom.
        classify_with_cpuid(topology, [] {
            u32 out[4] = {};
            detail::cpuid(0x1A, 0, out);
            return static_cast<u8>((out[0] >> 24) == 0x40 ? 2 : 1);
        });
        for (u32 i = 0; i < topology.logical_count; ++i) {
            LogicalCpu& cpu = topology.cpus[i];
            if (cpu.performance_class == 1 && cpu.l3 == kNone) {
                cpu.performance_class = 0;
            }
        }
    } else if (info.vendor == CpuVendor::amd && highest_extended >= 0x80000026) {
        // Leaf 0x80000026 EBX[31:28], the core type: 0 performance, 1 efficiency.
        classify_with_cpuid(topology, [] {
            u32 out[4] = {};
            detail::cpuid(0x80000026, 0, out);
            return static_cast<u8>((out[1] >> 28) == 0 ? 1 : 0);
        });
    }
}

// --- CPU quota -----------------------------------------------------------------------------

// CPUs' worth of time a cgroup directory allows, rounded up; 0 for no limit.
// Room for a cgroup directory, and for one of its files' names after it.
constexpr usize kDirectoryCapacity = 512;

u32 cgroup_quota(const char* directory, bool v2) noexcept
{
    char path[kDirectoryCapacity + 32];
    long long quota = 0;
    long long period = 0;
    if (v2) {
        char text[64];
        std::snprintf(path, sizeof(path), "%s/cpu.max", directory);
        if (!read_sys_text(path, text, sizeof(text)) || std::strncmp(text, "max", 3) == 0) {
            return 0;
        }
        char* end = nullptr;
        quota = std::strtoll(text, &end, 10);
        period = std::strtoll(end, nullptr, 10);
    } else {
        std::snprintf(path, sizeof(path), "%s/cpu.cfs_quota_us", directory);
        if (!read_sys_number(path, quota)) {
            return 0;
        }
        std::snprintf(path, sizeof(path), "%s/cpu.cfs_period_us", directory);
        if (!read_sys_number(path, period)) {
            return 0;
        }
    }
    if (quota <= 0 || period <= 0) {
        return 0;  // -1 (v1): no limit
    }
    return static_cast<u32>((quota + period - 1) / period);
}

// The smallest quota from the cgroup up to the root of the hierarchy this process
// sees. In a container with its own cgroup namespace that root is the container's
// cgroup, so it is checked too.
u32 smallest_quota(const char* root, const char* cgroup, bool v2) noexcept
{
    char directory[kDirectoryCapacity];
    std::snprintf(directory, sizeof(directory), "%s%s", root, std::strcmp(cgroup, "/") == 0 ? "" : cgroup);
    const usize root_length = std::strlen(root);
    u32 smallest = 0;
    for (;;) {
        const u32 quota = cgroup_quota(directory, v2);
        if (quota != 0 && (smallest == 0 || quota < smallest)) {
            smallest = quota;
        }
        char* slash = std::strrchr(directory, '/');
        if (std::strlen(directory) <= root_length || slash == nullptr || slash < directory + root_length) {
            return smallest;
        }
        *slash = '\0';
    }
}

u32 read_cpu_quota() noexcept
{
    char text[4096];
    if (!read_sys_text("/proc/self/cgroup", text, sizeof(text))) {
        return 0;
    }
    // One line per hierarchy: "0::/path" (v2), "4:cpu,cpuacct:/path" (v1).
    for (char* line = text; *line != '\0';) {
        char* end_of_line = std::strchr(line, '\n');
        if (end_of_line != nullptr) {
            *end_of_line = '\0';
        }
        char* first_colon = std::strchr(line, ':');
        char* second_colon = first_colon != nullptr ? std::strchr(first_colon + 1, ':') : nullptr;
        if (second_colon != nullptr) {
            *first_colon = '\0';  // line is now the hierarchy's number
            *second_colon = '\0';
            const char* controllers = first_colon + 1;
            const char* cgroup = second_colon + 1;
            if (std::strcmp(line, "0") == 0 && *controllers == '\0') {
                return smallest_quota("/sys/fs/cgroup", cgroup, true);
            }
            // v1: the line whose controller list has "cpu" as one of its names.
            for (const char* name = controllers; name != nullptr && *name != '\0';) {
                const char* comma = std::strchr(name, ',');
                const usize length = comma != nullptr ? static_cast<usize>(comma - name) : std::strlen(name);
                if (length == 3 && std::strncmp(name, "cpu", 3) == 0) {
                    const u32 quota = smallest_quota("/sys/fs/cgroup/cpu,cpuacct", cgroup, false);
                    return quota != 0 ? quota : smallest_quota("/sys/fs/cgroup/cpu", cgroup, false);
                }
                name = comma != nullptr ? comma + 1 : nullptr;
            }
        }
        if (end_of_line == nullptr) {
            break;
        }
        line = end_of_line + 1;
    }
    return 0;
}

}  // namespace

namespace detail {

void read_topology(CpuTopology& topology) noexcept
{
    CpuSet online;
    if (!read_sys_cpu_list("/sys/devices/system/cpu/online", online)) {
        const long count = sysconf(_SC_NPROCESSORS_ONLN);
        for (long cpu = 0; cpu < count && cpu < static_cast<long>(kMaxCpus); ++cpu) {
            online.add(static_cast<u32>(cpu));
        }
    }
    const cpu_set_t* const process = process_cpus();

    // A physical core is a (package, core_id) pair.
    struct CoreKey {
        long long package;
        long long core;
    };
    static CoreKey keys[kMaxCpus];  // under the read-once lock (system/SystemInfo.cpp)
    u32 key_count = 0;
    u8 threads_of_core[kMaxCpus] = {};
    bool detailed = true;

    CacheTable l2;
    CacheTable l3;
    for (u32 n = 0; n < kMaxCpus; ++n) {
        if (!online.contains(n)) {
            continue;
        }
        LogicalCpu& cpu = topology.cpus[topology.logical_count++];
        cpu.cpu = static_cast<u16>(n);
        cpu.usable = process == nullptr || CPU_ISSET(n, process);

        char path[128];
        CoreKey key{0, n};
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/topology/physical_package_id", n);
        const bool has_package = read_sys_number(path, key.package);
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/topology/core_id", n);
        if (!has_package || !read_sys_number(path, key.core)) {
            detailed = false;
            key = {0, n};  // its own core
        }
        u32 core = 0;
        while (core < key_count && (keys[core].package != key.package || keys[core].core != key.core)) {
            ++core;
        }
        if (core == key_count) {
            keys[key_count++] = key;
        }
        cpu.core = static_cast<u16>(core);
        cpu.smt_index = threads_of_core[core]++;

        read_caches(topology, cpu, l2, l3);
    }
    if (topology.l2_count == 0) {
        detailed = false;
    }
    topology.detailed = detailed;
    if (detailed) {
        classify_cores(topology);
    }
    topology.cpu_quota = read_cpu_quota();
}

void read_os_info(OsInfo& info) noexcept
{
    utsname names{};
    if (uname(&names) == 0) {
        char* cursor = names.release;  // "6.8.0-149-generic"
        info.major = static_cast<u32>(std::strtoul(cursor, &cursor, 10));
        info.minor = *cursor == '.' ? static_cast<u32>(std::strtoul(cursor + 1, &cursor, 10)) : 0;
        info.build = *cursor == '.' ? static_cast<u32>(std::strtoul(cursor + 1, &cursor, 10)) : 0;
    }

    std::snprintf(info.name, sizeof(info.name), "Linux");
    char text[4096];
    if (!read_sys_text("/etc/os-release", text, sizeof(text))
        && !read_sys_text("/usr/lib/os-release", text, sizeof(text))) {
        return;
    }
    // PRETTY_NAME="Ubuntu 22.04.5 LTS", quotes optional.
    for (const char* line = text; *line != '\0';) {
        const char* end = std::strchr(line, '\n');
        const usize length = end != nullptr ? static_cast<usize>(end - line) : std::strlen(line);
        if (std::strncmp(line, "PRETTY_NAME=", 12) == 0) {
            const char* value = line + 12;
            usize value_length = length - 12;
            if (value_length >= 2 && (value[0] == '"' || value[0] == '\'') && value[value_length - 1] == value[0]) {
                ++value;
                value_length -= 2;
            }
            if (value_length >= sizeof(info.name)) {
                value_length = sizeof(info.name) - 1;
            }
            if (value_length != 0) {
                std::memcpy(info.name, value, value_length);
                info.name[value_length] = '\0';
            }
            return;
        }
        if (end == nullptr) {
            return;
        }
        line = end + 1;
    }
}

}  // namespace detail

MemoryStatus memory_status() noexcept
{
    MemoryStatus status;
    char text[4096];
    if (!read_sys_text("/proc/meminfo", text, sizeof(text))) {
        return status;
    }
    // "MemTotal:       32518780 kB"
    const auto field = [&](const char* name) -> u64 {
        const char* at = std::strstr(text, name);
        return at != nullptr ? std::strtoull(at + std::strlen(name), nullptr, 10) * 1024 : 0;
    };
    status.total = field("MemTotal:");
    status.available = field("MemAvailable:");
    return status;
}

}  // namespace ge::os
