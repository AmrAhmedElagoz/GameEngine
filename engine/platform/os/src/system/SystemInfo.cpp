// System info, the part both OSes share (F5.13): CPUID, the features, the storage that
// is filled once, and CpuTopology's members. See ge/os/SystemInfo.h. The OS part is in
// src/linux/SystemInfo.cpp and src/windows/SystemInfo.cpp.

#include "ge/os/SystemInfo.h"

#include <atomic>
#include <cstring>

#if defined(_MSC_VER)  // MSVC and clang-cl
#    include <intrin.h>
#else
#    include <cpuid.h>
#endif

#include "ge/os/Sync.h"
#include "system/SystemInfoDetail.h"

namespace ge::os {

namespace detail {

void cpuid(u32 leaf, u32 subleaf, u32 (&out)[4]) noexcept
{
#if defined(_MSC_VER)
    int registers[4] = {};
    __cpuidex(registers, static_cast<int>(leaf), static_cast<int>(subleaf));
    for (int i = 0; i < 4; ++i) {
        out[i] = static_cast<u32>(registers[i]);
    }
#else
    __cpuid_count(leaf, subleaf, out[0], out[1], out[2], out[3]);
#endif
}

}  // namespace detail

namespace {

enum Register : u8 { kEax, kEbx, kEcx, kEdx };

// The registers the OS saves on a context switch (XCR0).
u64 enabled_state() noexcept
{
#if defined(_MSC_VER)
    return _xgetbv(0);
#else
    u32 low = 0;
    u32 high = 0;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    return u64{high} << 32 | low;
#endif
}

constexpr const char* kFeatureNames[] = {
    "aes",     "pclmulqdq", "sha",      "rdrand",   "rdseed",   "vaes",       "vpclmulqdq", "gfni",   "avx_vnni",
    "avx512f", "avx512cd",  "avx512dq", "avx512bw", "avx512vl", "avx512vnni", "waitpkg",    "mwaitx", "invariant_tsc",
};
static_assert(sizeof(kFeatureNames) / sizeof(kFeatureNames[0]) == static_cast<usize>(CpuFeature::count),
              "one name per CpuFeature, in order");

struct FeatureBit {
    CpuFeature feature;
    u32 leaf;
    u32 subleaf;
    Register reg;
    u8 bit;
};

// Intel SDM vol. 2 (CPUID) and AMD APM vol. 3, appendix E.
constexpr FeatureBit kFeatureBits[] = {
    {CpuFeature::aes, 1, 0, kEcx, 25},
    {CpuFeature::pclmulqdq, 1, 0, kEcx, 1},
    {CpuFeature::sha, 7, 0, kEbx, 29},
    {CpuFeature::rdrand, 1, 0, kEcx, 30},
    {CpuFeature::rdseed, 7, 0, kEbx, 18},
    {CpuFeature::vaes, 7, 0, kEcx, 9},
    {CpuFeature::vpclmulqdq, 7, 0, kEcx, 10},
    {CpuFeature::gfni, 7, 0, kEcx, 8},
    {CpuFeature::avx_vnni, 7, 1, kEax, 4},
    {CpuFeature::avx512f, 7, 0, kEbx, 16},
    {CpuFeature::avx512cd, 7, 0, kEbx, 28},
    {CpuFeature::avx512dq, 7, 0, kEbx, 17},
    {CpuFeature::avx512bw, 7, 0, kEbx, 30},
    {CpuFeature::avx512vl, 7, 0, kEbx, 31},
    {CpuFeature::avx512vnni, 7, 0, kEcx, 11},
    {CpuFeature::waitpkg, 7, 0, kEcx, 5},
    {CpuFeature::mwaitx, 0x80000001, 0, kEcx, 29},
    {CpuFeature::invariant_tsc, 0x80000007, 0, kEdx, 8},
};

bool is_avx512(CpuFeature feature) noexcept
{
    switch (feature) {
    case CpuFeature::avx512f:
    case CpuFeature::avx512cd:
    case CpuFeature::avx512dq:
    case CpuFeature::avx512bw:
    case CpuFeature::avx512vl:
    case CpuFeature::avx512vnni: return true;
    default: return false;
    }
}

void read_cpu_info(CpuInfo& info) noexcept
{
    u32 r[4] = {};
    detail::cpuid(0, 0, r);
    const u32 highest = r[kEax];
    std::memcpy(info.vendor_id, &r[kEbx], 4);
    std::memcpy(info.vendor_id + 4, &r[kEdx], 4);
    std::memcpy(info.vendor_id + 8, &r[kEcx], 4);
    info.vendor_id[12] = '\0';
    if (std::strcmp(info.vendor_id, "GenuineIntel") == 0) {
        info.vendor = CpuVendor::intel;
    } else if (std::strcmp(info.vendor_id, "AuthenticAMD") == 0) {
        info.vendor = CpuVendor::amd;
    }

    detail::cpuid(0x80000000, 0, r);
    const u32 highest_extended = r[kEax];

    if (highest_extended >= 0x80000004) {
        u32 brand[12] = {};
        for (u32 i = 0; i < 3; ++i) {
            u32 part[4] = {};
            detail::cpuid(0x80000002 + i, 0, part);
            std::memcpy(brand + usize{4} * i, part, sizeof(part));
        }
        char raw[49] = {};
        std::memcpy(raw, brand, 48);
        const char* start = raw;
        while (*start == ' ') {
            ++start;
        }
        std::memcpy(info.brand, start, std::strlen(start) + 1);
    }

    detail::cpuid(1, 0, r);
    const u32 base_family = r[kEax] >> 8 & 0xF;
    const u32 base_model = r[kEax] >> 4 & 0xF;
    info.stepping = r[kEax] & 0xF;
    info.family = base_family == 0xF ? base_family + (r[kEax] >> 20 & 0xFF) : base_family;
    const bool extended_model = base_family == 0xF || (base_family == 6 && info.vendor == CpuVendor::intel);
    info.model = extended_model ? base_model + ((r[kEax] >> 16 & 0xF) << 4) : base_model;
    info.cache_line_size = (r[kEbx] >> 8 & 0xFF) * 8;

    // AVX-512 needs the OS to save the opmask and upper ZMM state (XCR0 bits 5-7) as
    // well as SSE and AVX (bits 1-2).
    const bool os_saves_avx512 = (r[kEcx] >> 27 & 1) != 0 && (enabled_state() & 0xE6) == 0xE6;

    u32 leaf7_subleaves = 0;
    if (highest >= 7) {
        detail::cpuid(7, 0, r);
        leaf7_subleaves = r[kEax];
    }
    for (const FeatureBit& f : kFeatureBits) {
        const bool exists = f.leaf >= 0x80000000 ? f.leaf <= highest_extended
                                                 : f.leaf <= highest && (f.leaf != 7 || f.subleaf <= leaf7_subleaves);
        if (!exists || (is_avx512(f.feature) && !os_saves_avx512)) {
            continue;
        }
        detail::cpuid(f.leaf, f.subleaf, r);
        if ((r[f.reg] >> f.bit & 1) != 0) {
            info.features.bits |= u32{1} << static_cast<u32>(f.feature);
        }
    }
}

void read_topology_once(CpuTopology& topology) noexcept
{
    detail::read_topology(topology);
    detail::finish_topology(topology);
}

// Filled on the first call, by whichever thread makes it; every later call returns the
// same object. Constant-initialized: no static constructor, nothing at exit.
template <class T, void (*Read)(T&) noexcept>
class ReadOnce {
public:
    const T& get() noexcept
    {
        if (!m_ready.load(std::memory_order_acquire)) {
            ScopedLock lock(m_mutex);
            if (!m_ready.load(std::memory_order_relaxed)) {
                Read(m_value);
                m_ready.store(true, std::memory_order_release);
            }
        }
        return m_value;
    }

private:
    T m_value{};
    std::atomic<bool> m_ready{false};
    Mutex m_mutex;
};

constinit ReadOnce<CpuInfo, &read_cpu_info> g_cpu_info;
constinit ReadOnce<CpuTopology, &read_topology_once> g_topology;
constinit ReadOnce<OsInfo, &detail::read_os_info> g_os_info;

}  // namespace

namespace detail {

void finish_topology(CpuTopology& topology) noexcept
{
    // The raw classes, made dense: 0 for the slowest kind present.
    bool present[256] = {};
    for (u32 i = 0; i < topology.logical_count; ++i) {
        present[topology.cpus[i].performance_class] = true;
    }
    u8 dense[256] = {};
    u32 kinds = 0;
    for (u32 raw = 0; raw < 256; ++raw) {
        if (present[raw]) {
            dense[raw] = static_cast<u8>(kinds++);
        }
    }

    bool counted[CpuTopology::kMaxCpus] = {};  // per physical core
    topology.core_count = 0;
    topology.performance_count = topology.efficiency_count = topology.low_power_count = 0;
    topology.usable_count = 0;
    for (u32 i = 0; i < topology.logical_count; ++i) {
        LogicalCpu& cpu = topology.cpus[i];
        cpu.performance_class = dense[cpu.performance_class];
        if (kinds <= 1 || cpu.performance_class == kinds - 1) {
            cpu.kind = CoreKind::performance;
        } else if (kinds >= 3 && cpu.performance_class == 0) {
            cpu.kind = CoreKind::low_power;
        } else {
            cpu.kind = CoreKind::efficiency;
        }
        topology.usable_count += cpu.usable ? 1 : 0;
        if (cpu.core < CpuTopology::kMaxCpus && !counted[cpu.core]) {
            counted[cpu.core] = true;
            ++topology.core_count;
            u32& kind_count = cpu.kind == CoreKind::performance ? topology.performance_count
                : cpu.kind == CoreKind::efficiency              ? topology.efficiency_count
                                                                : topology.low_power_count;
            ++kind_count;
        }
    }
}

}  // namespace detail

const char* cpu_feature_name(CpuFeature feature) noexcept
{
    const auto index = static_cast<usize>(feature);
    return index < static_cast<usize>(CpuFeature::count) ? kFeatureNames[index] : "unknown";
}

CpuSet CpuTopology::cpus_of_kind(CoreKind kind) const noexcept
{
    CpuSet set;
    for (u32 i = 0; i < logical_count; ++i) {
        if (cpus[i].usable && cpus[i].kind == kind) {
            set.add(cpus[i].cpu);
        }
    }
    return set;
}

CpuSet CpuTopology::usable_cpus() const noexcept
{
    CpuSet set;
    for (u32 i = 0; i < logical_count; ++i) {
        if (cpus[i].usable) {
            set.add(cpus[i].cpu);
        }
    }
    return set;
}

const CpuInfo& cpu_info() noexcept
{
    return g_cpu_info.get();
}

const CpuTopology& cpu_topology() noexcept
{
    return g_topology.get();
}

const OsInfo& os_info() noexcept
{
    return g_os_info.get();
}

}  // namespace ge::os
