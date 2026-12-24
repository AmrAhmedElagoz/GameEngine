#pragma once

// System info (F5.13): the CPU, its topology, memory and the OS.
//
// For the job system (F6.2: how many workers, which cores, who steals from whom),
// for the startup log (F5.1), and for code that has a faster path on newer CPUs.
//
//   const ge::os::CpuTopology& topology = ge::os::cpu_topology();
//   const u32 workers = topology.parallelism() - 1;  // the main thread takes part too
//   const ge::os::CpuSet fast = topology.cpus_of_kind(ge::os::CoreKind::performance);
//
//   if (ge::os::cpu_info().features.has(ge::os::CpuFeature::avx512bw)) { ... }
//
// cpu_info(), cpu_topology() and os_info() read the system once, on their first call
// (os::initialize() makes that call, F5.1), and return the same object afterwards;
// any thread may call them. memory_status() asks the OS on every call.
//
// Nothing here allocates. The structs are plain data that live as long as the
// program, so pointers into them may be kept.
//
// CPUs are numbered as in CpuSet (Thread.h): the kernel's CPU number on Linux,
// processor group * 64 + number within the group on Windows.

#include "ge/base/Types.h"
#include "ge/os/Thread.h"  // CpuSet
#include "ge/os/api.h"

namespace ge::os {

// --- The CPU -------------------------------------------------------------------------

enum class CpuVendor : u8 {
    unknown,
    intel,
    amd,
};

// Features beyond the x86-64-v3 baseline every engine build requires (D10): the
// ones a faster path may test for. Baseline features are not listed: without them
// the program stops before main (base's CPU check). A feature that needs the OS to
// save extra registers (the AVX-512 group) is reported only if the OS does.
enum class CpuFeature : u8 {
    aes,        // AES-NI
    pclmulqdq,  // carry-less multiply (CRC, GHASH)
    sha,        // SHA-1 and SHA-256 instructions
    rdrand,
    rdseed,
    vaes,        // AES on 256-bit vectors
    vpclmulqdq,  // carry-less multiply on 256-bit vectors
    gfni,        // Galois field instructions
    avx_vnni,    // dot products on 256-bit vectors (Alder Lake and later)
    avx512f,
    avx512cd,  // conflict detection: part of x86-64-v4, which a compiler may emit
    avx512dq,
    avx512bw,
    avx512vl,
    avx512vnni,
    waitpkg,        // umwait and tpause: idle spinning without burning the core (Intel)
    mwaitx,         // monitorx and mwaitx: AMD's counterpart to waitpkg
    invariant_tsc,  // the TSC ticks at a constant rate in every power state
    count,
};

struct CpuFeatures {
    u32 bits = 0;  // bit n: CpuFeature n

    [[nodiscard]] constexpr bool has(CpuFeature feature) const noexcept
    {
        return (bits >> static_cast<u32>(feature) & 1) != 0;
    }
};
static_assert(static_cast<u32>(CpuFeature::count) <= 32, "CpuFeatures::bits holds one bit per feature");

// For logs: "avx512bw", "waitpkg", ...
[[nodiscard]] GE_OS_API const char* cpu_feature_name(CpuFeature feature) noexcept;

struct CpuInfo {
    CpuVendor vendor = CpuVendor::unknown;
    char vendor_id[13] = {};  // CPUID's own string: "GenuineIntel", "AuthenticAMD"
    char brand[49] = {};      // "12th Gen Intel(R) Core(TM) i7-12650H", leading spaces removed
    u32 family = 0;           // display family and model, as the vendors' manuals compute them
    u32 model = 0;
    u32 stepping = 0;
    u32 cache_line_size = 0;  // bytes, from CPUID; GE_CACHE_LINE assumes 64
    CpuFeatures features;
};

// --- Topology ------------------------------------------------------------------------

// On a hybrid CPU, the fastest kind of core is `performance`. On a CPU with three
// kinds (Meteor Lake), the slowest is `low_power`: it has no L3 and is too slow for a
// frame job, so the job system's workers never run on it. Any other kind is
// `efficiency`. On a CPU with one kind, every core is `performance`.
enum class CoreKind : u8 {
    performance,
    efficiency,
    low_power,
};

struct LogicalCpu {
    u16 cpu = 0;   // its number, as in CpuSet
    u16 core = 0;  // index into the physical cores, 0 to core_count - 1
    u16 l2 = 0;    // index into CpuTopology::l2: logical CPUs with the same value share an L2
    u16 l3 = 0;    // index into CpuTopology::l3; kNoCache if it has none
    CoreKind kind = CoreKind::performance;

    // Ranks the kinds of core, 0 for the slowest. Windows' EfficiencyClass, or its
    // equivalent on Linux. Separates more than two kinds (Meteor Lake's low-power
    // efficiency cores are below its efficiency cores); 0 everywhere on other CPUs.
    u8 performance_class = 0;

    u8 smt_index = 0;     // 0 for the first logical CPU of its core, 1 for its SMT sibling
    bool usable = false;  // the process may run on it (CPU affinity, cgroups, processor groups)
};

struct CacheGroup {
    u32 size = 0;       // bytes
    u16 cpu_count = 0;  // logical CPUs that share it
};

struct CpuTopology {
    static constexpr u32 kMaxCpus = CpuSet::kMaxCpus;
    static constexpr u16 kNoCache = 0xFFFF;

    u32 logical_count = 0;      // online logical CPUs, usable or not
    u32 usable_count = 0;       // those the process may run on (affinity, cgroup cpusets, processor groups)
    u32 core_count = 0;         // physical cores
    u32 performance_count = 0;  // physical cores of each kind
    u32 efficiency_count = 0;
    u32 low_power_count = 0;
    u32 l2_count = 0;
    u32 l3_count = 0;

    // A limit on CPU time rather than on CPUs: how many CPUs' worth the process may
    // use, rounded up; 0 if there is none. Linux: the cgroup's quota (cgroup v2
    // `cpu.max`, v1 `cpu.cfs_quota_us` / `cpu.cfs_period_us`), the smallest along the
    // cgroup's ancestors. Windows: a job object's hard CPU rate cap. A container started
    // with `--cpus=2` on a 16-core host has usable_count 16 and cpu_quota 2: 15 workers
    // would take turns on 2 CPUs' worth of time. Read once, like the rest.
    u32 cpu_quota = 0;

    // False if the OS did not describe the topology (an old kernel, a container
    // without sysfs): then every logical CPU is its own core of kind performance,
    // and no caches are listed. The counts above stay right.
    bool detailed = false;

    LogicalCpu cpus[kMaxCpus] = {};  // the first logical_count, ordered by cpu
    CacheGroup l2[kMaxCpus] = {};    // the first l2_count
    CacheGroup l3[kMaxCpus] = {};    // the first l3_count

    [[nodiscard]] bool is_hybrid() const noexcept { return efficiency_count != 0 || low_power_count != 0; }

    // How many threads can run at the same time: usable_count, or cpu_quota if that is
    // smaller. Caps the worker count; low-power cores are counted here, so a job system
    // that leaves them out sizes its workers from cpus_of_kind() and caps the total
    // with this.
    [[nodiscard]] u32 parallelism() const noexcept
    {
        return cpu_quota != 0 && cpu_quota < usable_count ? cpu_quota : usable_count;
    }

    // The usable logical CPUs of one kind, ready for ThreadDesc::affinity. Kinds never
    // mix: performance and efficiency never include low-power cores. count() on the
    // result sizes a group of workers.
    [[nodiscard]] GE_OS_API CpuSet cpus_of_kind(CoreKind kind) const noexcept;

    // All usable logical CPUs.
    [[nodiscard]] GE_OS_API CpuSet usable_cpus() const noexcept;
};

[[nodiscard]] GE_OS_API const CpuInfo& cpu_info() noexcept;
[[nodiscard]] GE_OS_API const CpuTopology& cpu_topology() noexcept;

// --- Memory --------------------------------------------------------------------------

struct MemoryStatus {
    u64 total = 0;      // bytes of physical memory
    u64 available = 0;  // bytes that can be used without swapping (Linux MemAvailable)
};

// Asks the OS each time: a system call, and on Linux a read of /proc/meminfo. Not
// for every frame.
[[nodiscard]] GE_OS_API MemoryStatus memory_status() noexcept;

// --- The OS --------------------------------------------------------------------------

struct OsInfo {
    // "Windows 11 Pro", "Ubuntu 24.04.1 LTS". Windows: the edition from the registry,
    // with the number from the build (Windows 11 still reports 10.0). Linux:
    // PRETTY_NAME from /etc/os-release, else "Linux".
    char name[64] = {};

    // Windows: 10, 0 and the build (22631), from RtlGetVersion, which no compatibility
    // shim changes. Linux: the kernel's release (6, 8, 0).
    u32 major = 0;
    u32 minor = 0;
    u32 build = 0;

    // The Wine (or Proton) version when the Windows build runs under it, else empty.
    // Bug reports from Linux players often come from here.
    char wine_version[32] = {};
};

[[nodiscard]] GE_OS_API const OsInfo& os_info() noexcept;

}  // namespace ge::os
