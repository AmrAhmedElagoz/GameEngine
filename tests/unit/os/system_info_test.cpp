// F5.13: what ge/os/SystemInfo.h promises, checked against what the OS says through
// other means (sysfs and /proc on Linux, Win32 counts on Windows). Usage examples:
// system_info_example_test.cpp.

#include <doctest/doctest.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "ge/base/Bits.h"
#include "ge/os/SystemInfo.h"

#if defined(_WIN32)
#    include <windows.h>
#else
#    include <sched.h>
#    include <sys/utsname.h>
#    include <unistd.h>
#endif

using ge::u16;
using ge::u32;
using ge::u64;
using ge::usize;
using ge::os::CoreKind;
using ge::os::CpuFeature;
using ge::os::CpuSet;
using ge::os::CpuTopology;
using ge::os::LogicalCpu;

namespace {

#if defined(_WIN32)

bool is_wine()
{
    return GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
}

#else

// Under Intel SDE (tests/build): CPUID describes the emulated CPU, the kernel the host's.
bool system_info_test_emulated()
{
    return std::getenv("GE_EMULATED_CPU") != nullptr;
}

// A sysfs or procfs file, whole; empty if it cannot be read.
std::vector<char> read_text(const char* path)
{
    std::vector<char> text;
    FILE* file = std::fopen(path, "r");
    if (file == nullptr) {
        return text;
    }
    char chunk[4096];
    for (usize got = 0; (got = std::fread(chunk, 1, sizeof(chunk), file)) != 0;) {
        text.insert(text.end(), chunk, chunk + got);
    }
    std::fclose(file);
    text.push_back('\0');
    return text;
}

CpuSet read_cpu_list(const char* path)
{
    CpuSet set;
    const std::vector<char> text = read_text(path);
    for (const char* cursor = text.data(); !text.empty() && *cursor >= '0' && *cursor <= '9';) {
        char* end = nullptr;
        const unsigned long first = std::strtoul(cursor, &end, 10);
        unsigned long last = first;
        if (*end == '-') {
            last = std::strtoul(end + 1, &end, 10);
        }
        for (unsigned long cpu = first; cpu <= last && cpu < CpuSet::kMaxCpus; ++cpu) {
            set.add(static_cast<u32>(cpu));
        }
        cursor = *end == ',' ? end + 1 : end;
    }
    return set;
}

// Whether the kernel's "flags" line for the first CPU has this word.
bool kernel_flag(const char* name)
{
    const std::vector<char> text = read_text("/proc/cpuinfo");
    const char* flags = text.empty() ? nullptr : std::strstr(text.data(), "\nflags");
    if (flags == nullptr) {
        return false;
    }
    const char* end = std::strchr(flags + 1, '\n');
    const usize length = std::strlen(name);
    for (const char* at = flags; (at = std::strstr(at + 1, name)) != nullptr && (end == nullptr || at < end);) {
        if (at[-1] == ' ' && (at[length] == ' ' || at[length] == '\n')) {
            return true;
        }
    }
    return false;
}

#endif

bool same(const CpuSet& a, const CpuSet& b)
{
    return std::memcmp(a.bits, b.bits, sizeof(a.bits)) == 0;
}

}  // namespace

// --- The CPU -------------------------------------------------------------------------

TEST_CASE("cpu_info: vendor, brand, family and cache line")
{
    const ge::os::CpuInfo& cpu = ge::os::cpu_info();
    CAPTURE(cpu.vendor_id);
    CAPTURE(cpu.brand);
    CHECK(std::strlen(cpu.vendor_id) == 12);
    if (std::strcmp(cpu.vendor_id, "GenuineIntel") == 0) {
        CHECK(cpu.vendor == ge::os::CpuVendor::intel);
    } else if (std::strcmp(cpu.vendor_id, "AuthenticAMD") == 0) {
        CHECK(cpu.vendor == ge::os::CpuVendor::amd);
    } else {
        CHECK(cpu.vendor == ge::os::CpuVendor::unknown);
    }
    CHECK(cpu.brand[0] != '\0');
    CHECK(cpu.brand[0] != ' ');
    CHECK(cpu.family >= 6);  // every x86-64-v3 CPU
    CHECK(cpu.cache_line_size == 64);
    CHECK(GE_CACHE_LINE == cpu.cache_line_size);
}

TEST_CASE("cpu_info: the features are what the OS reports")
{
    const ge::os::CpuFeatures features = ge::os::cpu_info().features;
#if defined(_WIN32)
    if (is_wine()) {
        MESSAGE("Wine's IsProcessorFeaturePresent is not checked; real Windows only");
        return;
    }
    CHECK(features.has(CpuFeature::avx512f) == (IsProcessorFeaturePresent(PF_AVX512F_INSTRUCTIONS_AVAILABLE) != FALSE));
    CHECK(features.has(CpuFeature::rdrand) == (IsProcessorFeaturePresent(PF_RDRAND_INSTRUCTION_AVAILABLE) != FALSE));
#else
    if (system_info_test_emulated()) {
        MESSAGE("under an emulated CPU the kernel's flags are the host's; compared in the native run only");
        return;
    }
    // The kernel's names. Equal where the kernel reports exactly what CPUID says;
    // where it may hide a feature it does not trust or use, only "if it has it, so do we".
    struct Pair {
        CpuFeature feature;
        const char* kernel_name;
        bool kernel_may_hide;
    };
    constexpr Pair kPairs[] = {
        {CpuFeature::aes, "aes", false},
        {CpuFeature::pclmulqdq, "pclmulqdq", false},
        {CpuFeature::sha, "sha_ni", false},
        {CpuFeature::rdrand, "rdrand", true},
        {CpuFeature::rdseed, "rdseed", true},
        {CpuFeature::vaes, "vaes", false},
        {CpuFeature::vpclmulqdq, "vpclmulqdq", false},
        {CpuFeature::gfni, "gfni", false},
        {CpuFeature::avx_vnni, "avx_vnni", true},
        {CpuFeature::avx512f, "avx512f", false},
        {CpuFeature::avx512cd, "avx512cd", false},
        {CpuFeature::avx512dq, "avx512dq", false},
        {CpuFeature::avx512bw, "avx512bw", false},
        {CpuFeature::avx512vl, "avx512vl", false},
        {CpuFeature::avx512vnni, "avx512_vnni", false},
        {CpuFeature::waitpkg, "waitpkg", true},
        {CpuFeature::mwaitx, "mwaitx", true},
        {CpuFeature::invariant_tsc, "nonstop_tsc", true},
    };
    static_assert(sizeof(kPairs) / sizeof(kPairs[0]) == static_cast<usize>(CpuFeature::count));
    for (const Pair& pair : kPairs) {
        const doctest::String flag = pair.kernel_name;  // doctest prints a const char* as "1"
        CAPTURE(flag);
        const bool kernel = kernel_flag(pair.kernel_name);
        if (pair.kernel_may_hide) {
            CHECK((!kernel || features.has(pair.feature)));
        } else {
            CHECK(features.has(pair.feature) == kernel);
        }
    }
#endif
}

TEST_CASE("cpu_feature_name: one distinct name per feature")
{
    for (u32 i = 0; i < static_cast<u32>(CpuFeature::count); ++i) {
        const char* name = ge::os::cpu_feature_name(static_cast<CpuFeature>(i));
        REQUIRE(name != nullptr);
        CHECK(std::strcmp(name, "unknown") != 0);
        for (u32 j = 0; j < i; ++j) {
            CHECK(std::strcmp(name, ge::os::cpu_feature_name(static_cast<CpuFeature>(j))) != 0);
        }
    }
    CHECK(std::strcmp(ge::os::cpu_feature_name(CpuFeature::count), "unknown") == 0);
}

// --- Topology ------------------------------------------------------------------------

TEST_CASE("cpu_topology: the counts are the OS's")
{
    const CpuTopology& topology = ge::os::cpu_topology();
#if defined(_WIN32)
    CHECK(topology.logical_count == GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    if (GetActiveProcessorGroupCount() == 1) {
        DWORD_PTR process = 0;
        DWORD_PTR system = 0;
        REQUIRE(GetProcessAffinityMask(GetCurrentProcess(), &process, &system) != FALSE);
        CHECK(topology.usable_count == static_cast<u32>(ge::popcount(static_cast<u64>(process))));
    }
#else
    CHECK(topology.logical_count == static_cast<u32>(sysconf(_SC_NPROCESSORS_ONLN)));
    cpu_set_t own;
    REQUIRE(sched_getaffinity(0, sizeof(own), &own) == 0);  // the test thread was never narrowed
    CHECK(topology.usable_count == static_cast<u32>(CPU_COUNT(&own)));
#endif
    CHECK(topology.core_count >= 1);
    CHECK(topology.core_count <= topology.logical_count);
    CHECK(topology.performance_count + topology.efficiency_count + topology.low_power_count == topology.core_count);
    CHECK(topology.is_hybrid() == (topology.performance_count != topology.core_count));
    CHECK(topology.parallelism() >= 1);
    CHECK(topology.parallelism() <= topology.usable_count);
    MESSAGE(topology.logical_count << " logical CPUs, " << topology.core_count << " cores ("
                                   << topology.performance_count << " performance, " << topology.efficiency_count
                                   << " efficiency, " << topology.low_power_count << " low-power), "
                                   << topology.l2_count << " L2, " << topology.l3_count << " L3, quota "
                                   << topology.cpu_quota << ", detailed " << topology.detailed);
}

#if !defined(_WIN32)
TEST_CASE("cpu_topology: a container's CPU quota (cgroup v2, at the namespace's root)")
{
    // In a container with its own cgroup namespace the process is at "/", and the
    // container's limit is /sys/fs/cgroup/cpu.max ("200000 100000" for --cpus=2).
    const std::vector<char> cgroup = read_text("/proc/self/cgroup");
    const std::vector<char> limit = read_text("/sys/fs/cgroup/cpu.max");
    if (cgroup.empty() || std::strcmp(cgroup.data(), "0::/\n") != 0 || limit.empty()) {
        MESSAGE("not at a cgroup v2 namespace's root: nothing to compare with");
        return;
    }
    u32 expected = 0;
    if (std::strncmp(limit.data(), "max", 3) != 0) {
        char* end = nullptr;
        const long long quota = std::strtoll(limit.data(), &end, 10);
        const long long period = std::strtoll(end, nullptr, 10);
        expected = static_cast<u32>((quota + period - 1) / period);
    }
    CHECK(ge::os::cpu_topology().cpu_quota == expected);
}
#endif

TEST_CASE("cpu_topology: logical CPUs, cores and SMT siblings are consistent")
{
    const CpuTopology& topology = ge::os::cpu_topology();
    REQUIRE(topology.logical_count >= 1);
    REQUIRE(topology.logical_count <= CpuTopology::kMaxCpus);
    std::vector<u32> threads(topology.core_count, 0);
    for (u32 i = 0; i < topology.logical_count; ++i) {
        const LogicalCpu& cpu = topology.cpus[i];
        CAPTURE(cpu.cpu);
        if (i > 0) {
            CHECK(cpu.cpu > topology.cpus[i - 1].cpu);  // ordered, no duplicates
        }
        REQUIRE(cpu.core < topology.core_count);
        CHECK(cpu.smt_index == threads[cpu.core]);  // 0, 1, ... in CPU order
        ++threads[cpu.core];
        CHECK((cpu.l2 < topology.l2_count || cpu.l2 == CpuTopology::kNoCache));
        CHECK((cpu.l3 < topology.l3_count || cpu.l3 == CpuTopology::kNoCache));
        if (topology.detailed) {
            CHECK(cpu.l2 != CpuTopology::kNoCache);
        }
    }
    for (u32 core = 0; core < topology.core_count; ++core) {
        CHECK(threads[core] >= 1);  // every core has a logical CPU
    }

    // Each cache group counts exactly the logical CPUs that point to it.
    for (const bool is_l2 : {true, false}) {
        const u32 count = is_l2 ? topology.l2_count : topology.l3_count;
        for (u32 group = 0; group < count; ++group) {
            u32 pointing = 0;
            for (u32 i = 0; i < topology.logical_count; ++i) {
                pointing += (is_l2 ? topology.cpus[i].l2 : topology.cpus[i].l3) == group ? 1 : 0;
            }
            const ge::os::CacheGroup& cache = is_l2 ? topology.l2[group] : topology.l3[group];
            CHECK(cache.cpu_count == pointing);
            CHECK(cache.size > 0);
        }
    }

#if !defined(_WIN32)
    // Linux: the CPUs with the same core are each other's thread siblings.
    if (topology.detailed) {
        for (u32 i = 0; i < topology.logical_count; ++i) {
            const LogicalCpu& cpu = topology.cpus[i];
            char path[128];
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/topology/thread_siblings_list",
                          static_cast<unsigned>(cpu.cpu));
            CpuSet same_core;
            for (u32 j = 0; j < topology.logical_count; ++j) {
                if (topology.cpus[j].core == cpu.core) {
                    same_core.add(topology.cpus[j].cpu);
                }
            }
            CAPTURE(cpu.cpu);
            CHECK(same(read_cpu_list(path), same_core));
        }
    }
#endif
}

TEST_CASE("cpu_topology: kinds of core, and the sets the job system takes")
{
    const CpuTopology& topology = ge::os::cpu_topology();
    const CpuSet performance = topology.cpus_of_kind(CoreKind::performance);
    const CpuSet efficiency = topology.cpus_of_kind(CoreKind::efficiency);
    const CpuSet low_power = topology.cpus_of_kind(CoreKind::low_power);
    const CpuSet usable = topology.usable_cpus();
    CHECK(usable.count() == topology.usable_count);
    CHECK(performance.count() + efficiency.count() + low_power.count() == topology.usable_count);
    for (u32 cpu = 0; cpu < CpuSet::kMaxCpus; ++cpu) {
        const int in = (performance.contains(cpu) ? 1 : 0) + (efficiency.contains(cpu) ? 1 : 0)
            + (low_power.contains(cpu) ? 1 : 0);
        CHECK(in == (usable.contains(cpu) ? 1 : 0));  // every usable CPU in exactly one set
    }
    if (!topology.is_hybrid()) {
        CHECK(same(performance, usable));
    }
    // A logical CPU's kind is its core's.
    for (u32 i = 0; i < topology.logical_count; ++i) {
        for (u32 j = 0; j < i; ++j) {
            if (topology.cpus[i].core == topology.cpus[j].core) {
                CHECK(topology.cpus[i].kind == topology.cpus[j].kind);
            }
        }
    }
#if !defined(_WIN32)
    // Intel's hybrid CPUs list their performance cores; ours are those that are usable.
    const CpuSet listed = read_cpu_list("/sys/devices/cpu_core/cpus");
    if (!listed.is_empty() && topology.detailed) {
        CpuSet expected;
        for (u32 cpu = 0; cpu < CpuSet::kMaxCpus; ++cpu) {
            if (listed.contains(cpu) && usable.contains(cpu)) {
                expected.add(cpu);
            }
        }
        CHECK(same(performance, expected));
    }
#endif
}

TEST_CASE("cpu_topology: one object, whichever thread asks")
{
    const CpuTopology* const mine = &ge::os::cpu_topology();
    const ge::os::CpuInfo* const my_info = &ge::os::cpu_info();
    const ge::os::OsInfo* const my_os = &ge::os::os_info();
    std::atomic<u32> different{0};
    std::vector<std::thread> threads;
    threads.reserve(8);
    for (u32 i = 0; i < 8; ++i) {
        threads.emplace_back([&] {
            const bool same_objects = &ge::os::cpu_topology() == mine && &ge::os::cpu_info() == my_info
                && &ge::os::os_info() == my_os;
            different.fetch_add(same_objects ? 0 : 1);
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    CHECK(different.load() == 0);
}

// --- Memory and the OS ---------------------------------------------------------------

TEST_CASE("memory_status: total and available")
{
    const ge::os::MemoryStatus memory = ge::os::memory_status();
    CHECK(memory.total >= u64{256} << 20);
    CHECK(memory.available > 0);
    CHECK(memory.available <= memory.total);
#if !defined(_WIN32)
    const u64 pages = static_cast<u64>(sysconf(_SC_PHYS_PAGES)) * static_cast<u64>(sysconf(_SC_PAGESIZE));
    CHECK(memory.total == pages);  // both are the kernel's totalram
#endif
}

TEST_CASE("os_info: name and version")
{
    const ge::os::OsInfo& os = ge::os::os_info();
    CAPTURE(os.name);
    CHECK(os.name[0] != '\0');
    CHECK(os.major != 0);
#if defined(_WIN32)
    CHECK((os.wine_version[0] != '\0') == is_wine());
    if (!is_wine()) {
        CHECK(os.major == 10);  // Windows 10 and 11, and Windows Server 2016 to 2025
        CHECK(std::strncmp(os.name, "Windows", 7) == 0);
        // Client editions: the registry says "Windows 10" on Windows 11 too, and os_info()
        // puts the right number in from the build. Server editions ("Windows Server 2022
        // Datacenter", CI's runners) keep their own name.
        if (std::strncmp(os.name, "Windows 1", 9) == 0) {
            CHECK((os.name[9] == '1') == (os.build >= 22000));
        }
    }
#else
    CHECK(os.wine_version[0] == '\0');
    utsname names{};
    REQUIRE(uname(&names) == 0);
    char expected[32];
    std::snprintf(expected, sizeof(expected), "%u.%u.%u", os.major, os.minor, os.build);
    CHECK(std::strncmp(names.release, expected, std::strlen(expected)) == 0);
#endif
    char line[160];
    std::snprintf(line, sizeof(line), "%s %u.%u.%u%s%s", os.name, os.major, os.minor, os.build,
                  os.wine_version[0] != '\0' ? ", Wine " : "", os.wine_version);
    MESSAGE(line);
}
