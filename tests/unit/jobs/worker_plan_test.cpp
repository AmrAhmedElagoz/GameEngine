// F6.2: how many workers, and on which CPUs, for CPUs this machine does not have
// (engine/core/jobs/src/WorkerPlan.h).

#include <doctest/doctest.h>

#include <memory>

#include "WorkerPlan.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/SystemInfo.h"
#include "ge/os/Thread.h"

using ge::u16;
using ge::u32;
using ge::u8;
using ge::jobs::JobsDesc;
using ge::jobs::detail::plan_workers;
using ge::jobs::detail::WorkerPlan;
using ge::os::CoreKind;
using ge::os::CpuSet;
using ge::os::CpuTopology;
using ge::os::LogicalCpu;

namespace {

// Adds cores of one kind, the SMT siblings next to each other, as Linux numbers Intel's.
void add_cores(CpuTopology& topology, CoreKind kind, u32 cores, u32 threads_per_core)
{
    for (u32 core = 0; core < cores; ++core) {
        for (u32 thread = 0; thread < threads_per_core; ++thread) {
            LogicalCpu& cpu = topology.cpus[topology.logical_count];
            cpu.cpu = static_cast<u16>(topology.logical_count++);
            cpu.core = static_cast<u16>(topology.core_count);
            cpu.kind = kind;
            cpu.smt_index = static_cast<u8>(thread);
            cpu.usable = true;
            ++topology.usable_count;
        }
        ++topology.core_count;
        ++(kind == CoreKind::performance      ? topology.performance_count
               : kind == CoreKind::efficiency ? topology.efficiency_count
                                              : topology.low_power_count);
    }
}

CpuSet cpu_range(u32 first, u32 count)
{
    CpuSet set;
    for (u32 cpu = first; cpu < first + count; ++cpu) {
        set.add(cpu);
    }
    return set;
}

bool same_cpus(const CpuSet& a, const CpuSet& b)
{
    for (u32 cpu = 0; cpu < CpuSet::kMaxCpus; ++cpu) {
        if (a.contains(cpu) != b.contains(cpu)) {
            return false;
        }
    }
    return true;
}

struct PlanTest {
    // On the heap: the topology is 28 KB.
    std::unique_ptr<CpuTopology> topology = std::make_unique<CpuTopology>();
    WorkerPlan plan;

    void make(const JobsDesc& desc = {}) { plan_workers(*topology, desc, plan); }
};

}  // namespace

TEST_CASE("worker plan: one kind of core: a worker per logical CPU but one, anywhere, cores before SMT siblings")
{
    PlanTest t;
    add_cores(*t.topology, CoreKind::performance, 4, 2);  // CPUs 0 to 7
    t.make();
    CHECK(t.plan.worker_count == 7);
    CHECK_FALSE(t.plan.split_by_kind);
    const u32 order[] = {0, 2, 4, 6, 1, 3, 5, 7};  // 0: the main thread's
    for (u32 i = 0; i < 8; ++i) {
        CHECK(t.plan.cpus[i]->cpu == order[i]);
    }
    for (u32 worker = 1; worker <= 7; ++worker) {
        CHECK(t.plan.affinity_of(worker).is_empty());
        CHECK_FALSE(t.plan.takes_background_first(worker));
    }
}

TEST_CASE("worker plan: a hybrid CPU: each worker on its kind of core, performance cores first")
{
    PlanTest t;
    add_cores(*t.topology, CoreKind::performance, 6, 2);  // CPUs 0 to 11
    add_cores(*t.topology, CoreKind::efficiency, 4, 1);   // CPUs 12 to 15
    t.make();
    CHECK(t.plan.worker_count == 15);
    REQUIRE(t.plan.split_by_kind);
    // Workers 1 to 5: a performance core each (the sixth is the main thread's). 6 to 9:
    // the efficiency cores. 10 to 15: the SMT siblings.
    for (u32 worker = 1; worker <= 15; ++worker) {
        CAPTURE(worker);
        const bool efficiency = worker >= 6 && worker <= 9;
        CHECK(t.plan.takes_background_first(worker) == efficiency);
        CHECK(same_cpus(t.plan.affinity_of(worker), efficiency ? cpu_range(12, 4) : cpu_range(0, 12)));
        CHECK(t.plan.cpu_of(worker).smt_index == (worker >= 10 ? 1 : 0));
    }

    SUBCASE("without the preference, every worker runs anywhere")
    {
        t.make({.prefer_performance_cores = false});
        CHECK(t.plan.worker_count == 15);
        CHECK_FALSE(t.plan.split_by_kind);
        CHECK(t.plan.affinity_of(1).is_empty());
        CHECK_FALSE(t.plan.takes_background_first(6));
    }
    SUBCASE("a few workers get performance cores only, so there is nothing to split")
    {
        t.make({.workers = 4});
        CHECK(t.plan.worker_count == 4);
        CHECK_FALSE(t.plan.split_by_kind);
        CHECK(t.plan.affinity_of(4).is_empty());
    }
    SUBCASE("as long as the SMT siblings are to spare, the OS places the workers")
    {
        t.make({.workers = 9});  // with the main thread one per core
        CHECK_FALSE(t.plan.split_by_kind);
        CHECK(t.plan.affinity_of(1).is_empty());
        CHECK_FALSE(t.plan.takes_background_first(6));
        t.make({.workers = 10});
        CHECK(t.plan.split_by_kind);
        CHECK(t.plan.takes_background_first(6));
    }
    SUBCASE("pinned workers know their kind of core, however few they are")
    {
        t.make({.workers = 9, .pin_workers = true});
        CHECK(t.plan.takes_background_first(6));
        CHECK(same_cpus(t.plan.affinity_of(6), cpu_range(12, 1)));
    }
}

TEST_CASE("worker plan: a hybrid CPU without SMT: each worker on its kind of core, though there is one per core")
{
    PlanTest t;
    add_cores(*t.topology, CoreKind::performance, 8, 1);  // 0 to 7
    add_cores(*t.topology, CoreKind::efficiency, 16, 1);  // 8 to 23
    t.make();
    CHECK(t.plan.worker_count == 23);
    REQUIRE(t.plan.split_by_kind);
    CHECK(same_cpus(t.plan.affinity_of(7), cpu_range(0, 8)));
    CHECK(same_cpus(t.plan.affinity_of(8), cpu_range(8, 16)));
}

TEST_CASE("worker plan: low-power cores get no worker, unless the process has nothing else")
{
    PlanTest t;
    SUBCASE("three kinds of core (Meteor Lake)")
    {
        add_cores(*t.topology, CoreKind::performance, 2, 2);  // 0 to 3
        add_cores(*t.topology, CoreKind::efficiency, 4, 1);   // 4 to 7
        add_cores(*t.topology, CoreKind::low_power, 2, 1);    // 8 and 9
        t.make();
        CHECK(t.plan.worker_count == 7);
        CHECK(same_cpus(t.plan.affinity_of(1), cpu_range(0, 4)));
        CHECK(same_cpus(t.plan.affinity_of(2), cpu_range(4, 4)));
        t.make({.prefer_performance_cores = false});
        CHECK(same_cpus(t.plan.affinity_of(1), cpu_range(0, 8)));  // not empty, which means every CPU
        t.make({.workers = 9});
        for (u32 worker = 1; worker <= 9; ++worker) {
            CHECK(t.plan.cpu_of(worker).kind != CoreKind::low_power);
        }
    }
    SUBCASE("confined to low-power cores")
    {
        add_cores(*t.topology, CoreKind::low_power, 2, 1);
        t.make();
        CHECK(t.plan.worker_count == 1);
        CHECK(t.plan.affinity_of(1).is_empty());
    }
}

TEST_CASE("worker plan: the CPUs the process may use, a container's quota, and always one worker")
{
    PlanTest t;
    add_cores(*t.topology, CoreKind::performance, 8, 1);
    SUBCASE("a CPU quota")
    {
        t.topology->cpu_quota = 3;
        t.make();
        CHECK(t.plan.worker_count == 2);
        CHECK(t.plan.affinity_of(1).is_empty());  // the quota limits time, not CPUs
        t.topology->cpu_quota = 1;
        t.make();
        CHECK(t.plan.worker_count == 1);
    }
    SUBCASE("some CPUs not usable")
    {
        t.topology->cpus[0].usable = false;
        t.topology->cpus[5].usable = false;
        t.topology->usable_count = 6;
        t.make();
        CHECK(t.plan.worker_count == 5);
        CHECK(t.plan.cpus[0]->cpu == 1);
        for (u32 worker = 1; worker <= 5; ++worker) {
            CHECK(t.plan.cpu_of(worker).usable);
        }
    }
    SUBCASE("one CPU")
    {
        for (u32 i = 1; i < 8; ++i) {
            t.topology->cpus[i].usable = false;
        }
        t.topology->usable_count = 1;
        t.make();
        CHECK(t.plan.worker_count == 1);
        CHECK(t.plan.cpu_of(1).cpu == 0);
    }
}

TEST_CASE(
    "worker plan: hybrid with one performance core: the workers are all alike, so none puts background work first")
{
    PlanTest t;
    add_cores(*t.topology, CoreKind::performance, 1, 1);  // the main thread's
    add_cores(*t.topology, CoreKind::efficiency, 4, 1);
    t.make();
    CHECK(t.plan.worker_count == 4);
    CHECK_FALSE(t.plan.split_by_kind);
    CHECK_FALSE(t.plan.takes_background_first(1));
}

TEST_CASE("worker plan: pinned workers have a CPU each and leave the main thread's alone; more workers than CPUs share")
{
    PlanTest t;
    add_cores(*t.topology, CoreKind::performance, 2, 2);  // 0 to 3
    add_cores(*t.topology, CoreKind::efficiency, 2, 1);   // 4 and 5
    t.make({.pin_workers = true});
    REQUIRE(t.plan.worker_count == 5);
    const u32 order[] = {2, 4, 5, 1, 3};
    for (u32 worker = 1; worker <= 5; ++worker) {
        CHECK(same_cpus(t.plan.affinity_of(worker), cpu_range(order[worker - 1], 1)));
    }
    CHECK(t.plan.takes_background_first(2));

    t.make({.workers = 7, .pin_workers = true});
    CHECK(t.plan.worker_count == 7);
    CHECK(same_cpus(t.plan.affinity_of(6), cpu_range(0, 1)));
    CHECK(same_cpus(t.plan.affinity_of(7), cpu_range(2, 1)));
}
