// The benchmark harness: command line, conditions, results and JSON (F0.8). See
// ge/bench/Bench.h.

#include "ge/bench/Bench.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "ge/base/Profile.h"
#include "ge/os/SystemInfo.h"
#include "ge/os/Thread.h"

#if defined(__linux__)
#    include <sys/prctl.h>
#endif

// Callgrind's client requests: a few no-op instructions natively, recognized under
// valgrind. The header comes with valgrind; without it --instructions is refused.
#if __has_include(<valgrind/callgrind.h>)
#    include <valgrind/callgrind.h>
#    define GE_BENCH_CALLGRIND 1
#else
#    define GE_BENCH_CALLGRIND 0
#endif

namespace ge::bench {
namespace {

struct Record {
    std::string name;
    f64 value = 0;
    std::string unit;
    f64 budget = 0;
    Better better = Better::lower;
    f64 error_percent = -1;        // nanobench's median absolute percent error; -1: none
    f64 instructions_per_op = -1;  // from the CPU's counters (nanobench); -1: not read
};

struct State {
    Mode mode = Mode::timing;
    std::string name;
    std::string title;
    std::string json_path;
    int cpu = -1;  // the CPU to pin to; -1: none
    bool main_pinned = false;
    bool thp_off = false;
    std::vector<Record> records;
};

State& state()
{
    static State s;
    return s;
}

const char* config_name()
{
#if defined(GE_BUILD_DEBUG)
    return "Debug";
#elif defined(GE_BUILD_DEVELOPMENT)
    return "Development";
#elif defined(GE_BUILD_PROFILE)
    return "Profile";
#elif defined(GE_BUILD_SHIPPING)
    return "Shipping";
#else
    return "unknown";
#endif
}

std::string compiler_name()
{
    char text[64];
#if defined(__clang__)
    std::snprintf(text, sizeof(text), "clang %d.%d.%d", __clang_major__, __clang_minor__, __clang_patchlevel__);
#elif defined(__GNUC__)
    std::snprintf(text, sizeof(text), "gcc %d.%d.%d", __GNUC__, __GNUC_MINOR__, __GNUC_PATCHLEVEL__);
#elif defined(_MSC_VER)
    std::snprintf(text, sizeof(text), "msvc %d", _MSC_FULL_VER);
#else
    std::snprintf(text, sizeof(text), "unknown");
#endif
    return text;
}

const char* kind_name(os::CoreKind kind)
{
    switch (kind) {
    case os::CoreKind::performance: return "performance";
    case os::CoreKind::efficiency: return "efficiency";
    case os::CoreKind::low_power: return "low_power";
    }
    return "unknown";
}

const os::LogicalCpu* find_cpu(u32 cpu)
{
    const os::CpuTopology& topology = os::cpu_topology();
    for (u32 i = 0; i < topology.logical_count; ++i) {
        if (topology.cpus[i].cpu == cpu) {
            return &topology.cpus[i];
        }
    }
    return nullptr;
}

// The first thread of a usable performance core, avoiding CPU 0's core: on Linux
// CPU 0 takes more interrupts and timer work than the others. Falls back to any
// usable performance CPU, then to CPU 0.
int default_cpu()
{
    const os::CpuTopology& topology = os::cpu_topology();
    const os::LogicalCpu* zero = find_cpu(0);
    const os::LogicalCpu* fallback = nullptr;
    for (u32 i = 0; i < topology.logical_count; ++i) {
        const os::LogicalCpu& cpu = topology.cpus[i];
        if (!cpu.usable || cpu.kind != os::CoreKind::performance) {
            continue;
        }
        if (cpu.smt_index == 0 && (zero == nullptr || cpu.core != zero->core)) {
            return cpu.cpu;
        }
        if (fallback == nullptr) {
            fallback = &cpu;
        }
    }
    return fallback != nullptr ? fallback->cpu : 0;
}

// The system's THP mode, the bracketed word of /sys/kernel/mm/transparent_hugepage/enabled.
std::string thp_mode()
{
#if defined(__linux__)
    std::FILE* file = std::fopen("/sys/kernel/mm/transparent_hugepage/enabled", "r");
    if (file == nullptr) {
        return "unknown";
    }
    char line[128] = {};
    const bool read = std::fgets(line, sizeof(line), file) != nullptr;
    std::fclose(file);
    const char* open = read ? std::strchr(line, '[') : nullptr;
    const char* close = open != nullptr ? std::strchr(open, ']') : nullptr;
    return close != nullptr ? std::string(open + 1, close) : "unknown";
#else
    return "none";  // Windows has no transparent large pages
#endif
}

[[noreturn]] void usage(const char* program, int code)
{
    std::fprintf(code == 0 ? stdout : stderr,
                 "usage: %s [--smoke | --instructions] [--json FILE] [--cpu N | --no-pin]\n"
                 "  --smoke         run each case a few times, to check that it works\n"
                 "  --instructions  count instructions under valgrind's callgrind (scripts/bench.py runs this)\n"
                 "  --json FILE     write the environment and the results as JSON\n"
                 "  --cpu N         pin to CPU N (default: a performance core)\n"
                 "  --no-pin        don't pin\n",
                 program);
    std::exit(code);
}

std::FILE* open_for_writing(const char* path)
{
#if defined(_WIN32)
    std::FILE* file = nullptr;
    return fopen_s(&file, path, "wb") == 0 ? file : nullptr;  // MSVC's CRT deprecates fopen
#else
    return std::fopen(path, "wb");
#endif
}

void append_json_string(std::string& out, const std::string& text)
{
    out += '"';
    for (const char c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char escaped[8];
            std::snprintf(escaped, sizeof(escaped), "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
            out += escaped;
        } else {
            out += c;
        }
    }
    out += '"';
}

void append_json_number(std::string& out, f64 value, bool present = true)
{
    if (!present) {
        out += "null";
        return;
    }
    char text[64];
    std::snprintf(text, sizeof(text), "%.9g", value);
    out += text;
}

}  // namespace

bool pin_this_thread() noexcept
{
    const int cpu = state().cpu;
    if (cpu < 0) {
        return false;
    }
    os::CpuSet set;
    set.add(static_cast<u32>(cpu));
    return os::this_thread::set_affinity(set).has_value();
}

namespace detail {

void count_begin() noexcept
{
#if GE_BENCH_CALLGRIND
    CALLGRIND_TOGGLE_COLLECT;
#endif
}

void count_end(const char* name, u64 ops) noexcept
{
#if GE_BENCH_CALLGRIND
    CALLGRIND_TOGGLE_COLLECT;
    // bench.py reads the label back from each dump: "ge-bench|<case>|<operations>".
    char label[256];
    std::snprintf(label, sizeof(label), "ge-bench|%s|%llu", name, static_cast<unsigned long long>(ops));
    CALLGRIND_DUMP_STATS_AT(label);
#else
    static_cast<void>(name);
    static_cast<void>(ops);
#endif
}

}  // namespace detail

Session::Session(int argc, char** argv, const Options& options) noexcept
{
    State& s = state();
    s.name = options.name;
    s.title = options.title;
    bool pin = options.pin == Pin::performance_core;
    int cpu = -1;
    bool no_pin = false;
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "--smoke") == 0) {
            s.mode = Mode::smoke;
        } else if (std::strcmp(arg, "--instructions") == 0) {
            s.mode = Mode::instructions;
        } else if (std::strcmp(arg, "--json") == 0 && i + 1 < argc) {
            s.json_path = argv[++i];
        } else if (std::strcmp(arg, "--cpu") == 0 && i + 1 < argc) {
            cpu = static_cast<int>(std::strtol(argv[++i], nullptr, 10));
        } else if (std::strcmp(arg, "--no-pin") == 0) {
            no_pin = true;
        } else if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
            usage(argv[0], 0);
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", arg);
            usage(argv[0], 2);
        }
    }
    if (s.mode == Mode::instructions && GE_BENCH_CALLGRIND == 0) {
        std::fprintf(stderr, "--instructions: this build has no callgrind client requests (valgrind's headers)\n");
        std::exit(2);
    }
    m_mode = s.mode;

    s.cpu = no_pin ? -1 : cpu >= 0 ? cpu : default_cpu();
    if (pin) {
        s.main_pinned = pin_this_thread();
    }
#if defined(__linux__)
    s.thp_off = prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0) == 0;
#endif
    set_profiler_memory_events(false);

    const os::CpuInfo& cpu_info = os::cpu_info();
    const os::OsInfo& os_info = os::os_info();
    std::printf("%s: %s\n", s.name.c_str(), s.title.c_str());
    std::printf("  %s, %s, %s %u.%u, %s\n", config_name(), compiler_name().c_str(), os_info.name, os_info.major,
                os_info.minor, cpu_info.brand);
    if (s.main_pinned) {
        const os::LogicalCpu* chosen = find_cpu(static_cast<u32>(s.cpu));
        std::printf("  pinned to CPU %d (%s core%s)", s.cpu, chosen != nullptr ? kind_name(chosen->kind) : "unknown",
                    os::cpu_topology().is_hybrid() ? ", hybrid CPU" : "");
    } else if (pin && s.cpu >= 0) {
        std::printf("  NOT pinned (asked for CPU %d)", s.cpu);
    } else if (pin) {
        std::printf("  not pinned (--no-pin)");
    } else {
        std::printf("  threads pinned by the program");
    }
    std::printf("; large pages %s; Tracy memory events off\n", s.thp_off ? "off" : thp_mode().c_str());
    if (s.mode == Mode::instructions) {
        std::printf("  counting instructions: the timings below mean nothing\n");
    } else if (s.mode == Mode::smoke) {
        std::printf("  smoke run: the timings below mean nothing\n");
    }
    std::fflush(stdout);
}

Session::~Session()
{
    const State& s = state();
    if (s.json_path.empty()) {
        return;
    }
    const os::CpuInfo& cpu_info = os::cpu_info();
    const os::OsInfo& os_info = os::os_info();
    const os::LogicalCpu* chosen = s.cpu >= 0 ? find_cpu(static_cast<u32>(s.cpu)) : nullptr;
    const char* modes[] = {"timing", "smoke", "instructions"};

    std::string out = "{\n  \"benchmark\": ";
    append_json_string(out, s.name);
    out += ",\n  \"title\": ";
    append_json_string(out, s.title);
    out += ",\n  \"mode\": ";
    append_json_string(out, modes[static_cast<int>(s.mode)]);
    out += ",\n  \"environment\": {\"config\": ";
    append_json_string(out, config_name());
    out += ", \"compiler\": ";
    append_json_string(out, compiler_name());
    out += ", \"os\": ";
    char os_text[96];
    std::snprintf(os_text, sizeof(os_text), "%s %u.%u.%u", os_info.name, os_info.major, os_info.minor, os_info.build);
    append_json_string(out, os_text);
    out += ", \"cpu\": ";
    append_json_string(out, cpu_info.brand);
    out += ", \"hybrid\": ";
    out += os::cpu_topology().is_hybrid() ? "true" : "false";
    out += ", \"pinned_cpu\": ";
    append_json_number(out, s.cpu, s.main_pinned);
    out += ", \"core_kind\": ";
    if (s.main_pinned && chosen != nullptr) {
        append_json_string(out, kind_name(chosen->kind));
    } else {
        out += "null";
    }
    out += ", \"large_pages\": ";
    append_json_string(out, s.thp_off ? "off" : thp_mode());
    out += ", \"tracy_memory_events\": false},\n  \"results\": [";
    for (std::size_t i = 0; i < s.records.size(); ++i) {
        const Record& r = s.records[i];
        out += i == 0 ? "\n    {\"name\": " : ",\n    {\"name\": ";
        append_json_string(out, r.name);
        out += ", \"value\": ";
        append_json_number(out, r.value);
        out += ", \"unit\": ";
        append_json_string(out, r.unit);
        out += ", \"budget\": ";
        append_json_number(out, r.budget, r.budget > 0);
        out += ", \"better\": ";
        append_json_string(out, r.better == Better::lower ? "lower" : "higher");
        out += ", \"error_percent\": ";
        append_json_number(out, r.error_percent, r.error_percent >= 0);
        out += ", \"instructions_per_op\": ";
        append_json_number(out, r.instructions_per_op, r.instructions_per_op >= 0);
        out += "}";
    }
    out += "\n  ]\n}\n";

    std::FILE* file = open_for_writing(s.json_path.c_str());
    if (file == nullptr || std::fwrite(out.data(), 1, out.size(), file) != out.size()) {
        std::fprintf(stderr, "cannot write %s\n", s.json_path.c_str());
    }
    if (file != nullptr) {
        std::fclose(file);
    }
}

void Session::record(const char* name, f64 value, const char* unit, f64 budget, Better better) noexcept
{
    Record r;
    r.name = name;
    r.value = value;
    r.unit = unit;
    r.budget = budget;
    r.better = better;
    state().records.push_back(std::move(r));
}

void Session::configure(ankerl::nanobench::Bench& bench) noexcept
{
    bench.output(nullptr).epochs(11).minEpochTime(std::chrono::milliseconds(10)).warmup(1).performanceCounters(true);
}

f64 Session::record_timing(const char* name, u64 ops_per_call, const ankerl::nanobench::Result& result,
                           f64 budget) noexcept
{
    using Measure = ankerl::nanobench::Result::Measure;
    const auto ops = static_cast<f64>(ops_per_call);
    const f64 ns = result.median(Measure::elapsed) * 1e9 / ops;
    record(name, ns, "ns/op", budget);
    Record& r = state().records.back();
    r.error_percent = result.medianAbsolutePercentError(Measure::elapsed) * 100.0;
    if (result.has(Measure::instructions)) {
        r.instructions_per_op = result.median(Measure::instructions) / ops;
    }
    return ns;
}

u64 Session::quick_calls(u64 ops_per_call) noexcept
{
    constexpr u64 kTargetOps = 100'000;
    const u64 calls = ops_per_call == 0 ? 1 : kTargetOps / ops_per_call;
    return calls == 0 ? 1 : calls;
}

}  // namespace ge::bench
