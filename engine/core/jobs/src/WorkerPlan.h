#pragma once

// How many workers to start, and where each one runs (F6.2). A pure function of the CPU
// topology and JobsDesc, so tests/unit/jobs/worker_plan_test.cpp can check CPUs the
// build machine does not have.
//
// The order of the workers matters: of the idle ones, the scheduler takes the
// lowest-numbered (F6.6), so the best CPUs come first: one logical CPU of each performance core, then
// of each efficiency core, then the SMT siblings. The main thread takes part in running
// jobs, so the first CPU of that order is left to it.
//
// Where a worker may run (its affinity):
//   - by default anywhere; on a hybrid CPU, on every core of its own kind. Measured
//     against leaving it to the OS (i7-12650H): the same throughput, and a short burst
//     of jobs has a shorter tail (jobs/KT.md, 2026-12-31). Not if the threads fit on the
//     cores without the SMT siblings: confined to one kind, Linux puts two of them on one
//     performance core while another is free, and loops take up to half longer
//     (jobs/KT.md, 2027-01-01).
//   - pinned (JobsDesc::pin_workers): on its own logical CPU only.
//   - never on a low-power core (os::CoreKind), which is too slow for a frame's jobs,
//     unless the process may use nothing else.

#include "ge/base/NonCopyable.h"
#include "ge/base/Types.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/SystemInfo.h"
#include "ge/os/Thread.h"

namespace ge::jobs::detail {

struct WorkerPlan : NonCopyable {
    // The CPUs workers use, best first. cpus[0] is the main thread's; worker i (from 1)
    // gets cpus[i % cpu_count].
    const os::LogicalCpu* cpus[os::CpuTopology::kMaxCpus] = {};
    u32 cpu_count = 0;

    u32 worker_count = 0;  // without the main thread; at least 1

    // The workers run on both performance and efficiency cores, and JobsDesc asks to
    // tell them apart: those on efficiency cores take normal and low priority first.
    bool split_by_kind = false;

    bool pinned = false;

    os::CpuSet performance_cpus;  // split_by_kind: the affinity of each kind
    os::CpuSet efficiency_cpus;
    os::CpuSet any_cpus;  // otherwise; empty if that is every CPU the process may use

    // worker: 1 to worker_count.
    [[nodiscard]] const os::LogicalCpu& cpu_of(u32 worker) const noexcept { return *cpus[worker % cpu_count]; }

    [[nodiscard]] bool takes_background_first(u32 worker) const noexcept
    {
        return split_by_kind && cpu_of(worker).kind == os::CoreKind::efficiency;
    }

    [[nodiscard]] os::CpuSet affinity_of(u32 worker) const noexcept
    {
        if (pinned) {
            os::CpuSet own;
            own.add(cpu_of(worker).cpu);
            return own;
        }
        if (!split_by_kind) {
            return any_cpus;
        }
        return takes_background_first(worker) ? efficiency_cpus : performance_cpus;
    }
};

// topology must have at least one usable CPU and outlive the plan.
inline void plan_workers(const os::CpuTopology& topology, const JobsDesc& desc, WorkerPlan& plan) noexcept
{
    using os::CoreKind;

    const auto collect = [&](auto&& wanted) {
        for (u32 i = 0; i < topology.logical_count; ++i) {
            const os::LogicalCpu& cpu = topology.cpus[i];
            if (cpu.usable && wanted(cpu)) {
                plan.cpus[plan.cpu_count++] = &cpu;
            }
        }
    };
    plan.cpu_count = 0;
    collect([](const os::LogicalCpu& cpu) { return cpu.kind == CoreKind::performance && cpu.smt_index == 0; });
    collect([](const os::LogicalCpu& cpu) { return cpu.kind == CoreKind::efficiency && cpu.smt_index == 0; });
    collect([](const os::LogicalCpu& cpu) { return cpu.kind != CoreKind::low_power && cpu.smt_index != 0; });
    if (plan.cpu_count == 0) {
        collect([](const os::LogicalCpu&) { return true; });  // confined to low-power cores
    }
    GE_ASSERT(plan.cpu_count != 0, "the CPU topology has no usable CPU");

    // One thread per CPU, the main thread included, but no more than may run at the same
    // time (a container's CPU quota). Always one worker: a job nobody waits for would
    // otherwise never run.
    const u32 parallel = topology.parallelism() < plan.cpu_count ? topology.parallelism() : plan.cpu_count;
    plan.worker_count = desc.workers != 0 ? desc.workers : parallel > 1 ? parallel - 1 : 1;

    plan.pinned = desc.pin_workers;
    plan.split_by_kind = false;
    if (desc.prefer_performance_cores) {
        u32 cores = 0;
        for (u32 i = 0; i < plan.cpu_count; ++i) {
            cores += plan.cpus[i]->smt_index == 0 ? 1 : 0;
        }
        const bool siblings_to_spare = plan.cpu_count > cores && plan.worker_count + 1 <= cores;
        bool performance = false;
        bool efficiency = false;
        for (u32 worker = 1; worker <= plan.worker_count; ++worker) {
            const CoreKind kind = plan.cpu_of(worker).kind;
            performance |= kind == CoreKind::performance;
            efficiency |= kind == CoreKind::efficiency;
        }
        plan.split_by_kind = performance && efficiency && (plan.pinned || !siblings_to_spare);
    }

    plan.performance_cpus = topology.cpus_of_kind(CoreKind::performance);
    plan.efficiency_cpus = topology.cpus_of_kind(CoreKind::efficiency);
    plan.any_cpus = {};
    if (plan.cpu_count != topology.usable_count) {
        for (u32 i = 0; i < plan.cpu_count; ++i) {
            plan.any_cpus.add(plan.cpus[i]->cpu);
        }
    }
}

}  // namespace ge::jobs::detail
