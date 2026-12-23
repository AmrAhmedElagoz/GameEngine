// F5.13: how ge/os/SystemInfo.h is meant to be used. What it promises is tested in
// system_info_test.cpp.

#include <doctest/doctest.h>

#include <cstdio>

#include "ge/os/SystemInfo.h"
#include "ge/os/Thread.h"

using ge::u16;
using ge::u32;
using ge::u64;
using ge::usize;
using ge::os::CoreKind;
using ge::os::CpuFeature;
using ge::os::CpuSet;
using ge::os::CpuTopology;

namespace {

// --- The startup log (F5.1) ------------------------------------------------------------
// One line each; the real code logs through base (F1.4).

void log_system(char* line, usize capacity)
{
    const ge::os::CpuInfo& cpu = ge::os::cpu_info();
    const CpuTopology& topology = ge::os::cpu_topology();
    const ge::os::OsInfo& os = ge::os::os_info();
    const ge::os::MemoryStatus memory = ge::os::memory_status();

    std::snprintf(line, capacity, "OS: %s (%u.%u.%u)%s%s", os.name, os.major, os.minor, os.build,
                  os.wine_version[0] != '\0' ? ", Wine " : "", os.wine_version);
    std::snprintf(line, capacity,
                  "CPU: %s, %u cores (%u performance, %u efficiency, %u low-power), %u of %u logical CPUs usable",
                  cpu.brand, topology.core_count, topology.performance_count, topology.efficiency_count,
                  topology.low_power_count, topology.usable_count, topology.logical_count);
    if (topology.cpu_quota != 0) {
        std::snprintf(line, capacity, "CPU quota: %u CPUs' worth of time", topology.cpu_quota);
    }
    std::snprintf(line, capacity, "Memory: %llu MB, %llu MB available",
                  static_cast<unsigned long long>(memory.total >> 20),
                  static_cast<unsigned long long>(memory.available >> 20));

    // Features: names straight from the enum, so the log never drifts from it.
    usize used = 0;
    for (u32 i = 0; i < static_cast<u32>(CpuFeature::count); ++i) {
        const auto feature = static_cast<CpuFeature>(i);
        if (cpu.features.has(feature) && used < capacity) {
            const int written = std::snprintf(line + used, capacity - used, " %s", ge::os::cpu_feature_name(feature));
            used += written > 0 ? static_cast<usize>(written) : 0;
        }
    }
}

// --- Workers: how many, and where (F6.2) ------------------------------------------------

struct WorkerPlan {
    u32 count = 0;
    CpuSet frame_cpus;       // high-priority frame jobs prefer these
    CpuSet background_cpus;  // normal and low priority go here first
};

WorkerPlan plan_workers()
{
    const CpuTopology& topology = ge::os::cpu_topology();
    WorkerPlan plan;
    if (topology.is_hybrid()) {
        // Low-power cores (Meteor Lake) are in neither set: workers never use them.
        plan.frame_cpus = topology.cpus_of_kind(CoreKind::performance);
        plan.background_cpus = topology.cpus_of_kind(CoreKind::efficiency);
    } else {
        plan.frame_cpus = topology.usable_cpus();
        plan.background_cpus = plan.frame_cpus;
    }
    // One worker per CPU the two sets hold (once on a CPU with one kind), capped by
    // parallelism(): in a container with a CPU quota (a dedicated server, phase 5), more
    // workers than the quota only take turns. The main thread takes part.
    u32 cpus = plan.frame_cpus.count();
    if (topology.is_hybrid()) {
        cpus += plan.background_cpus.count();
    }
    const u32 parallel = topology.parallelism();
    const u32 capped = cpus < parallel ? cpus : parallel;
    plan.count = capped > 1 ? capped - 1 : 1;
    return plan;
}

// --- Stealing: try the cores that share a cache first (F6.4) --------------------------
// Fills victims with the usable logical CPUs other than self: same L2 first, then same
// L3, then the rest. Returns how many.

u32 steal_order(const CpuTopology& topology, u32 self_index, u16* victims)
{
    const ge::os::LogicalCpu& self = topology.cpus[self_index];
    u32 count = 0;
    for (int pass = 0; pass < 3; ++pass) {
        for (u32 i = 0; i < topology.logical_count; ++i) {
            const ge::os::LogicalCpu& other = topology.cpus[i];
            if (i == self_index || !other.usable) {
                continue;
            }
            const bool same_l2 = other.l2 == self.l2;
            const bool same_l3 = other.l3 == self.l3 && self.l3 != CpuTopology::kNoCache;
            const int nearness = same_l2 ? 0 : same_l3 ? 1 : 2;
            if (nearness == pass) {
                victims[count++] = other.cpu;
            }
        }
    }
    return count;
}

// --- A faster path where the CPU has it ------------------------------------------------

u32 checksum_baseline(const unsigned char* data, usize size)
{
    u32 sum = 0;
    for (usize i = 0; i < size; ++i) {
        sum = sum * 31 + data[i];
    }
    return sum;
}

u32 checksum_avx512(const unsigned char* data, usize size)
{
    return checksum_baseline(data, size);  // stands in for a version compiled for AVX-512
}

using ChecksumFn = u32 (*)(const unsigned char*, usize);

// Chosen once at startup, not per call.
ChecksumFn pick_checksum()
{
    const ge::os::CpuFeatures& features = ge::os::cpu_info().features;
    return features.has(CpuFeature::avx512bw) && features.has(CpuFeature::avx512vl) ? &checksum_avx512
                                                                                    : &checksum_baseline;
}

// --- A budget from the machine's memory ------------------------------------------------

u64 streaming_budget()
{
    constexpr u64 kMost = u64{2} << 30;
    const u64 quarter = ge::os::memory_status().total / 4;
    return quarter < kMost ? quarter : kMost;
}

}  // namespace

TEST_CASE("SystemInfo example: log, plan workers, pick a path, size a budget")
{
    char line[512];
    log_system(line, sizeof(line));

    const WorkerPlan plan = plan_workers();
    CHECK(plan.count >= 1);
    CHECK(!plan.frame_cpus.is_empty());

    u16 victims[CpuTopology::kMaxCpus];
    const u32 count = steal_order(ge::os::cpu_topology(), 0, victims);
    CHECK(count + 1 <= ge::os::cpu_topology().logical_count);

    const unsigned char data[] = {1, 2, 3};
    CHECK(pick_checksum()(data, sizeof(data)) == checksum_baseline(data, sizeof(data)));

    CHECK(streaming_budget() > 0);
}
