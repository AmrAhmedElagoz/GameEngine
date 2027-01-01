#pragma once

// The workload of Workload.h as jobs, with random delays in between (F7.3).

#include "Workload.h"
#include "ge/base/NonCopyable.h"
#include "ge/jobs/Jobs.h"
#include "ge/os/Sync.h"
#include "ge/os/Thread.h"

namespace stress {

// Ends the program's run as failed, after the message. Any thread.
void report_failure(const char* what, u64 id) noexcept;
[[nodiscard]] u32 failure_count() noexcept;

// Random delays at the start of jobs and around their waits, and always at the start of a
// frame's stages. They change which thread runs what and in which order, so a result that
// depends on that differs from seed to seed. TSan does not see such a dependence if all
// accesses are under a lock.
void set_delays(bool enabled, u64 seed) noexcept;

// Stands for os's I/O thread (F5.6): not one of the scheduler's.
struct ReadRequest {
    u64 id = 0;
    u64* out = nullptr;
    ge::jobs::Counter* counter = nullptr;
    u32 wait_ns = 0;  // not 0: how long it takes, and then a job does the rest
    ReadRequest* next = nullptr;
};

[[nodiscard]] u64 read_value(u64 id) noexcept;  // what a read gives

class ReadThread : ge::NonMovable {
public:
    [[nodiscard]] bool start() noexcept;
    void stop() noexcept;
    // request stays valid until its counter has gone down.
    void read(ReadRequest& request) noexcept;

private:
    void run() noexcept;

    ge::os::Thread m_thread;
    ge::os::Mutex m_mutex;
    ge::os::ConditionVariable m_changed;
    ReadRequest* m_first = nullptr;  // the newest
    bool m_stopping = false;
};

// How many different orders the stages of one graph started in.
struct OrderCount {
    u64 graphs = 0;
    u64 frames = 0;
    u64 orders = 0;
};

// On the main thread, while the job system runs.
void run_round(const Round& round, ReadThread& reader, RoundResult& result, OrderCount& orders) noexcept;

}  // namespace stress
