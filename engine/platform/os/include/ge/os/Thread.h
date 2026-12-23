#pragma once

// Threads (F5.7).
//
// For the few threads the engine owns: job workers, the I/O thread, the log
// writer. Other code should use jobs (F6) instead of creating threads.
//
//   ge::os::Thread writer;
//   ge::Result<void> started = writer.create({.entry = &writer_main, .user_data = &log, .name = "log writer"});
//   if (!started) { ... }
//   ...                    // tell writer_main to finish
//   writer.join();
//
// Every thread created here is set up before its entry runs, and only these
// threads are (threads made by SDL or other libraries are not):
//   - its name, for debuggers, Tracy and logs
//   - FTZ/DAZ on (D10)
//   - a default per-fiber context, so memory tags and logging work (F1.6)
//   - its log ring and memory-tag counters
//   - stack kept free for reporting a stack overflow: an alternate signal stack on
//     Linux, SetThreadStackGuarantee on Windows
// os::initialize() (F5.1) does the same for the main thread, and os::shutdown() adds its
// memory-tag counters to the totals, as the end of any other thread does.
//
// Rules
//   - The entry returns on the stack it started on. A thread that runs fibers
//     switches back to its adopted Fiber and destroys that before it returns.
//   - In a job, the thread can change across jobs::wait(). Ask this_thread again
//     afterwards; never keep an earlier answer.

#include "ge/base/Assert.h"
#include "ge/base/Bits.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Result.h"
#include "ge/base/Types.h"
#include "ge/os/api.h"

namespace ge::os {

// The function a thread runs. The thread ends when it returns.
using ThreadEntry = void (*)(void* user_data);

// Fixed when the thread is created, because Linux does not let an ordinary user
// raise a thread's priority, not even back to normal.
enum class ThreadPriority : u8 {
    low,  // background work: gives way to everything else
    normal,
    high,  // short, urgent work. Linux usually refuses it: the thread runs as normal
};

// A set of logical CPUs, numbered as in the CPU topology (F5.13): the kernel's CPU
// number on Linux, processor group * 64 + number within the group on Windows.
struct CpuSet {
    static constexpr u32 kMaxCpus = 1024;

    u64 bits[kMaxCpus / 64] = {};

    constexpr void add(u32 cpu) noexcept
    {
        GE_ASSERT(cpu < kMaxCpus, "CPU {} out of range", cpu);
        bits[cpu / 64] |= u64{1} << (cpu % 64);
    }

    [[nodiscard]] constexpr bool contains(u32 cpu) const noexcept
    {
        return cpu < kMaxCpus && (bits[cpu / 64] >> (cpu % 64) & 1) != 0;
    }

    // How many CPUs the set holds.
    [[nodiscard]] constexpr u32 count() const noexcept
    {
        u32 total = 0;
        for (const u64 word : bits) {
            total += static_cast<u32>(popcount(word));
        }
        return total;
    }

    [[nodiscard]] constexpr bool is_empty() const noexcept
    {
        for (const u64 word : bits) {
            if (word != 0) {
                return false;
            }
        }
        return true;
    }
};

namespace detail {
struct ThreadStart;  // os's code that runs on the new thread
}

struct ThreadDesc {
    ThreadEntry entry = nullptr;  // required
    void* user_data = nullptr;

    // ASCII; copied, and cut after 31 characters. Linux debuggers and tools show
    // only the first 15, so put what tells threads apart at the front.
    const char* name = "thread";

    // Usable stack bytes, rounded up to whole pages. Reserved, not committed: pages
    // cost memory only once they are used. Write the size a normal build needs;
    // create() enlarges it in sanitizer builds, as Fiber::create() does.
    usize stack_size = 1024 * usize{1024};

    // Priority and affinity are requests: if the OS refuses one, the thread starts
    // without it.
    ThreadPriority priority = ThreadPriority::normal;

    // The CPUs to run on; empty means any CPU the process may use. Linux enforces the
    // set. Windows treats it as a strong preference (CPU sets), so the thread can
    // still run when those CPUs are taken.
    CpuSet affinity = {};
};

// Owns one thread. Cannot be moved: the running thread reads its entry and name from
// this object, so starting one allocates nothing in the engine.
class Thread : NonMovable {
public:
    static constexpr usize kMaxNameLength = 31;

    constexpr Thread() noexcept = default;  // empty: no thread

    // The thread must have been joined. If not, this is a fatal error in every
    // configuration, because the thread still uses this object. It does not join by
    // itself: a thread nobody told to stop would hang the program without a message.
    GE_OS_API ~Thread();

    // Starts the thread; the object must be empty. Does not wait until the entry
    // runs. Everything written before the call is visible to the entry. Fails with
    // the OS's code, usually out_of_memory.
    GE_OS_API Result<void> create(const ThreadDesc& desc) noexcept;

    // Waits until the entry has returned, then the object is empty again; does
    // nothing if already empty. Everything the thread wrote is visible afterwards.
    // One caller at a time, and never the thread itself (asserted).
    GE_OS_API void join() noexcept;

    [[nodiscard]] bool is_empty() const noexcept { return m_native == 0; }

private:
    friend struct detail::ThreadStart;

    u64 m_native = 0;  // pthread_t or HANDLE
    ThreadEntry m_entry = nullptr;
    void* m_user_data = nullptr;
    ThreadPriority m_priority = ThreadPriority::normal;
    char m_name[kMaxNameLength + 1] = {};
};

namespace this_thread {

// The OS's ID for the calling thread, as debuggers and profilers show it.
[[nodiscard]] GE_OS_API u32 id() noexcept;

// Lets another ready thread run on this CPU. Returns at once if there is none, so a
// loop around it keeps the CPU busy: to wait for something, use a futex.
GE_OS_API void yield() noexcept;

// Sleeps at least this long, often up to a timer tick longer (16 ms on Windows).
// Not for frame pacing: precise sleep comes with F5.9.
GE_OS_API void sleep(u64 duration_ns) noexcept;

// Changes the CPUs the calling thread runs on (see ThreadDesc::affinity), and reports
// a refusal. For the main thread, which has no ThreadDesc.
GE_OS_API Result<void> set_affinity(const CpuSet& cpus) noexcept;

}  // namespace this_thread
}  // namespace ge::os
