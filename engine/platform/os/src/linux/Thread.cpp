// Threads on Linux (F5.7). See ge/os/Thread.h; the shared part is in
// src/thread/Thread.cpp.
//
// The thread's stack is glibc's (pthread_attr_setstacksize): reserved by mmap, so
// untouched pages cost no memory. On the new thread, before base's start hook: the
// name, the priority and an alternate signal stack. Affinity is set by
// pthread_create itself, before the thread runs. The main thread gets the signal
// stack from os::initialize() (main_thread_os_start).

#include "ge/os/Thread.h"

#include <cerrno>
#include <cstring>
#include <ctime>
#include <pthread.h>
#include <sched.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX sigaltstack, not in <csignal>
#include <sys/resource.h>
#include <type_traits>
#include <unistd.h>

#include "ge/os/VirtualMemory.h"
#include "thread/ThreadDetail.h"

namespace ge::os {

namespace detail {

// --- The CPUs "any CPU the process may use" means ----------------------------------
// A new thread inherits the affinity of the thread that creates it, so an empty
// ThreadDesc::affinity must be set explicitly, to the set the process started with
// (taskset, cgroups). Read once, on first use: os::initialize() (F5.1) asks early,
// before any thread narrows its own set. Also the "usable" CPUs of cpu_topology().

namespace {

pthread_once_t g_process_cpus_once = PTHREAD_ONCE_INIT;
cpu_set_t g_process_cpus;
bool g_process_cpus_known = false;

void read_process_cpus() noexcept
{
    CPU_ZERO(&g_process_cpus);
    g_process_cpus_known = sched_getaffinity(0, sizeof(g_process_cpus), &g_process_cpus) == 0;
}

}  // namespace

const cpu_set_t* process_cpus() noexcept
{
    pthread_once(&g_process_cpus_once, &read_process_cpus);
    return g_process_cpus_known ? &g_process_cpus : nullptr;
}

}  // namespace detail

namespace {

using detail::process_cpus;

static_assert(std::is_same_v<pthread_t, u64>, "pthread_create writes the handle straight into Thread::m_native");
static_assert(sizeof(cpu_set_t) == sizeof(CpuSet::bits), "CpuSet and cpu_set_t hold the same CPUs");

// The same guard as a fiber stack's: a frame larger than one page can jump a single
// guard page. Address space only.
constexpr usize kGuardSize = 16 * kPageSize;

// glibc puts the thread's static TLS and its own thread data at the top of the stack
// it allocates, so the stack is made this much larger than the usable size promised.
constexpr usize kStackOverhead = 64 * usize{1024};

// The kernel's signal frame grows with the CPU's vector registers (AVX-512), so the
// alternate signal stack is the kernel's own minimum when that is larger than 16 KB,
// plus 5 KB for the crash handler's walk.
constexpr usize kMinSignalStack = 16 * usize{1024};
constexpr usize kSignalStackExtra = 5 * usize{1024};

// A nice value 5 steps away from the creating thread's: about 3x less (or more) CPU
// time when threads compete.
constexpr int kNiceStep = 5;

ErrorCode thread_error(int error) noexcept
{
    switch (error) {
    case EAGAIN:
    case ENOMEM: return ErrorCode::out_of_memory;
    case EPERM: return ErrorCode::permission_denied;
    case EINVAL: return ErrorCode::invalid_argument;
    default: return ErrorCode::unknown;
    }
}

cpu_set_t to_cpu_set(const CpuSet& cpus) noexcept
{
    cpu_set_t set;
    std::memcpy(&set, cpus.bits, sizeof(set));
    return set;
}

// --- On the new thread ---------------------------------------------------------------

void set_name(const char* name) noexcept
{
    // The kernel keeps 15 characters and the terminator.
    constexpr usize kKernelNameLength = 15;
    char shortened[kKernelNameLength + 1] = {};
    std::memcpy(shortened, name, strnlen(name, kKernelNameLength));
    pthread_setname_np(pthread_self(), shortened);
}

// Relative to the nice value inherited from the creating thread. Linux refuses to
// raise priority for an ordinary user (RLIMIT_NICE): then the thread keeps it.
void set_priority(ThreadPriority priority) noexcept
{
    if (priority == ThreadPriority::normal) {
        return;
    }
    const auto tid = static_cast<id_t>(gettid());
    errno = 0;
    const int current = getpriority(PRIO_PROCESS, tid);
    if (current == -1 && errno != 0) {
        return;
    }
    const int wanted = priority == ThreadPriority::low ? current + kNiceStep : current - kNiceStep;
    setpriority(PRIO_PROCESS, tid, wanted);  // clamped to [-20, 19] by the kernel
}

usize signal_stack_size() noexcept
{
    usize size = kMinSignalStack;
#if defined(_SC_SIGSTKSZ)
    const long kernel_minimum = sysconf(_SC_SIGSTKSZ);
    if (kernel_minimum > 0 && static_cast<usize>(kernel_minimum) > size) {
        size = static_cast<usize>(kernel_minimum);
    }
#endif
    size += kSignalStackExtra;
    return (size + kPageSize - 1) & ~(kPageSize - 1);
}

// The alternate signal stack, with an inaccessible page below it. Whatever was
// installed before (ASan's own, in ASan builds) is put back afterwards, so whoever
// installed it frees it.
struct SignalStack {
    void* region = nullptr;
    usize region_size = 0;
    stack_t previous{};
};

SignalStack install_signal_stack() noexcept
{
    SignalStack result;
    const usize size = signal_stack_size();
    const Result<void*> region = reserve(kPageSize + size);
    if (!region.has_value()) {
        return result;  // the thread runs without one: an overflow then goes unreported
    }
    u8* const low = static_cast<u8*>(*region) + kPageSize;
    stack_t stack{};
    stack.ss_sp = low;
    stack.ss_size = size;
    if (!commit(low, size).has_value() || sigaltstack(&stack, &result.previous) != 0) {
        release(*region, kPageSize + size);
        return result;
    }
    result.region = *region;
    result.region_size = kPageSize + size;
    return result;
}

void remove_signal_stack(const SignalStack& stack) noexcept
{
    if (stack.region == nullptr) {
        return;
    }
    stack_t previous = stack.previous;
    previous.ss_flags &= SS_DISABLE;  // SS_ONSTACK is a report, not a request
    sigaltstack(&previous, nullptr);
    release(stack.region, stack.region_size);
}

}  // namespace

namespace detail {

void* ThreadStart::os_main(void* argument) noexcept
{
    Thread& thread = *static_cast<Thread*>(argument);
    set_name(name(thread));
    set_priority(priority(thread));
    const SignalStack signal_stack = install_signal_stack();
    run(thread);
    remove_signal_stack(signal_stack);
    return nullptr;
}

namespace {

// The main thread's alternate signal stack, from os::initialize() to os::shutdown().
SignalStack g_main_signal_stack;

}  // namespace

void main_thread_os_start() noexcept
{
    g_main_signal_stack = install_signal_stack();
}

void main_thread_os_exit() noexcept
{
    remove_signal_stack(g_main_signal_stack);
    g_main_signal_stack = SignalStack{};
}

}  // namespace detail

Result<void> Thread::create(const ThreadDesc& desc) noexcept
{
    detail::ThreadStart::fill(*this, desc);

    pthread_attr_t attributes;
    if (const int error = pthread_attr_init(&attributes); error != 0) {
        detail::ThreadStart::clear(*this);
        return unexpected(thread_error(error), error);
    }
    pthread_attr_setguardsize(&attributes, kGuardSize);
    int error = pthread_attr_setstacksize(&attributes, detail::usable_thread_stack(desc.stack_size) + kStackOverhead);

    // The requested CPUs, else the process's. If the kernel refuses the request (none
    // of them allowed), the thread starts on the process's CPUs instead.
    const cpu_set_t* const any_cpu = process_cpus();
    const cpu_set_t requested = to_cpu_set(desc.affinity);
    const cpu_set_t* const first_choice = desc.affinity.is_empty() ? any_cpu : &requested;
    // pthread_create stores the handle into m_native before the new thread runs (glibc
    // does it before clone), so a thread that calls join() on its own Thread is always
    // caught, even when it runs before pthread_create returns.
    pthread_t* const handle = &m_native;
    if (error == 0) {
        if (first_choice != nullptr) {
            pthread_attr_setaffinity_np(&attributes, sizeof(cpu_set_t), first_choice);
        }
        error = pthread_create(handle, &attributes, &detail::ThreadStart::os_main, this);
        if (error == EINVAL && first_choice == &requested) {
            if (any_cpu != nullptr) {
                pthread_attr_setaffinity_np(&attributes, sizeof(cpu_set_t), any_cpu);
            }
            error = pthread_create(handle, &attributes, &detail::ThreadStart::os_main, this);
        }
    }
    pthread_attr_destroy(&attributes);

    if (error != 0) {
        detail::ThreadStart::clear(*this);  // m_native too: unspecified after a failure
        return unexpected(thread_error(error), error);
    }
    return {};
}

void Thread::join() noexcept
{
    if (is_empty()) {
        return;
    }
    const auto handle = static_cast<pthread_t>(m_native);
    GE_ASSERT(pthread_equal(handle, pthread_self()) == 0, "os::Thread::join() called by the thread itself");
    if (pthread_join(handle, nullptr) != 0) {
        ge::detail::fatal_error("Fatal: os::Thread::join() failed: pthread_join refused the thread");
    }
    detail::ThreadStart::clear(*this);
}

namespace this_thread {

u32 id() noexcept
{
    return static_cast<u32>(gettid());
}

void yield() noexcept
{
    sched_yield();
}

void sleep(u64 duration_ns) noexcept
{
    // Against an absolute deadline, so a signal that interrupts the sleep does not make
    // it longer when it starts again.
    constexpr u64 kNsPerSecond = 1'000'000'000;
    timespec deadline{};
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    const u64 ns = static_cast<u64>(deadline.tv_nsec) + duration_ns % kNsPerSecond;
    deadline.tv_sec += static_cast<time_t>(duration_ns / kNsPerSecond + ns / kNsPerSecond);
    deadline.tv_nsec = static_cast<long>(ns % kNsPerSecond);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, nullptr) == EINTR) {
    }
}

Result<void> set_affinity(const CpuSet& cpus) noexcept
{
    const cpu_set_t* const any_cpu = process_cpus();
    const cpu_set_t requested = to_cpu_set(cpus);
    const cpu_set_t* const set = cpus.is_empty() ? any_cpu : &requested;
    if (set == nullptr) {
        return unexpected(ErrorCode::unsupported);
    }
    if (const int error = pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), set); error != 0) {
        return unexpected(thread_error(error), error);
    }
    return {};
}

}  // namespace this_thread
}  // namespace ge::os
