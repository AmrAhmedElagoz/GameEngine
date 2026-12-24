// Threads on Windows (F5.7). See ge/os/Thread.h; the shared part is in
// src/thread/Thread.cpp.
//
// CreateThread with the stack size as a reservation, so untouched pages cost no
// memory. The thread starts suspended; the name, priority and CPU sets are set before
// it runs. On the new thread, before base's start hook: SetThreadStackGuarantee. The
// main thread gets its name and guarantee from os::initialize() (main_thread_os_start).

#include "ge/os/Thread.h"

#include <windows.h>

#include "ge/os/VirtualMemory.h"
#include "thread/ThreadDetail.h"
#include "windows/WindowsTime.h"

namespace ge::os {
namespace {

static_assert(sizeof(HANDLE) <= sizeof(u64), "Thread keeps a HANDLE in a u64");

// Kept free at the end of the stack for reporting an overflow: the kernel's default
// leaves the handler a page or two, and the exception frame alone takes 2 to 4 KB.
// The same value as a fiber's (kFiberStackGuarantee).
constexpr ULONG kStackGuarantee = 32 * 1024;

// The guard pages and the guarantee come out of the reservation, so it is made this
// much larger than the usable size promised.
constexpr usize kStackOverhead = 64 * usize{1024};

// --- CPU sets ------------------------------------------------------------------------
// A CpuSet numbers CPUs group * 64 + number within the group; SetThreadSelectedCpuSets
// takes the system's CPU set IDs. The table is read once, on first use.

INIT_ONCE g_cpu_ids_once = INIT_ONCE_STATIC_INIT;
ULONG g_cpu_ids[CpuSet::kMaxCpus] = {};  // 0: no such CPU (real IDs start at 0x100)
bool g_cpu_sets_available = false;       // false: every request is refused

// Windows 10 has the CPU set calls, but Wine before 7 (and so older Proton) only
// declares them, and a call raises an exception. Plain C, no objects to unwind, so
// the __try is legal with every compiler.
BOOL query_cpu_sets(PSYSTEM_CPU_SET_INFORMATION buffer, ULONG capacity, ULONG* length) noexcept
{
    __try {
        return GetSystemCpuSetInformation(buffer, capacity, length, GetCurrentProcess(), 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *length = 0;
        return FALSE;
    }
}

BOOL CALLBACK read_cpu_ids(PINIT_ONCE, PVOID, PVOID*) noexcept
{
    ULONG length = 0;
    query_cpu_sets(nullptr, 0, &length);
    if (length == 0) {
        return TRUE;
    }
    void* const buffer = VirtualAlloc(nullptr, length, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (buffer == nullptr) {
        return TRUE;
    }
    if (query_cpu_sets(static_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer), length, &length) != FALSE) {
        const auto* entry = static_cast<const u8*>(buffer);
        const u8* const end = entry + length;
        while (entry < end) {
            const auto* info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(entry);
            if (info->Size == 0) {
                break;
            }
            if (info->Type == CpuSetInformation) {
                const u32 cpu = u32{info->CpuSet.Group} * 64 + info->CpuSet.LogicalProcessorIndex;
                if (cpu < CpuSet::kMaxCpus) {
                    g_cpu_ids[cpu] = info->CpuSet.Id;
                    g_cpu_sets_available = true;
                }
            }
            entry += info->Size;
        }
    }
    VirtualFree(buffer, 0, MEM_RELEASE);
    return TRUE;
}

// An empty set clears the thread's selection: any CPU the process may use.
Result<void> select_cpus(HANDLE thread, const CpuSet& cpus) noexcept
{
    InitOnceExecuteOnce(&g_cpu_ids_once, &read_cpu_ids, nullptr, nullptr);
    if (cpus.is_empty()) {
        if (!g_cpu_sets_available) {
            return {};  // nothing can have been selected
        }
        if (SetThreadSelectedCpuSets(thread, nullptr, 0) == FALSE) {
            const DWORD error = GetLastError();
            return unexpected(ErrorCode::unknown, static_cast<i32>(error));
        }
        return {};
    }
    ULONG ids[CpuSet::kMaxCpus];
    ULONG count = 0;
    for (u32 cpu = 0; cpu < CpuSet::kMaxCpus; ++cpu) {
        if (cpus.contains(cpu) && g_cpu_ids[cpu] != 0) {
            ids[count++] = g_cpu_ids[cpu];
        }
    }
    if (count == 0) {
        // None of these CPUs exists, or the system has no CPU sets.
        return unexpected(g_cpu_sets_available ? ErrorCode::invalid_argument : ErrorCode::unsupported);
    }
    if (SetThreadSelectedCpuSets(thread, ids, count) == FALSE) {
        const DWORD error = GetLastError();
        const ErrorCode code = error == ERROR_INVALID_PARAMETER ? ErrorCode::invalid_argument : ErrorCode::unknown;
        return unexpected(code, static_cast<i32>(error));
    }
    return {};
}

int native_priority(ThreadPriority priority) noexcept
{
    switch (priority) {
    case ThreadPriority::low: return THREAD_PRIORITY_LOWEST;
    case ThreadPriority::high: return THREAD_PRIORITY_HIGHEST;
    case ThreadPriority::normal: break;
    }
    return THREAD_PRIORITY_NORMAL;
}

// The name is ASCII (Thread.h), so widening each byte is the UTF-16 conversion.
void set_name(HANDLE thread, const char* name) noexcept
{
    wchar_t wide[Thread::kMaxNameLength + 1] = {};
    for (usize i = 0; i < Thread::kMaxNameLength && name[i] != '\0'; ++i) {
        wide[i] = static_cast<wchar_t>(static_cast<unsigned char>(name[i]));
    }
    SetThreadDescription(thread, wide);
}

ErrorCode thread_error(DWORD error) noexcept
{
    switch (error) {
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
    case ERROR_COMMITMENT_LIMIT:
    case ERROR_NO_SYSTEM_RESOURCES:
    case ERROR_MAX_THRDS_REACHED: return ErrorCode::out_of_memory;
    case ERROR_ACCESS_DENIED: return ErrorCode::permission_denied;
    case ERROR_INVALID_PARAMETER: return ErrorCode::invalid_argument;
    default: return ErrorCode::unknown;
    }
}

}  // namespace

namespace detail {

DWORD WINAPI ThreadStart::os_main(void* argument) noexcept
{
    Thread& thread = *static_cast<Thread*>(argument);
    ULONG guarantee = kStackGuarantee;
    SetThreadStackGuarantee(&guarantee);
    run(thread);
    return 0;
}

void main_thread_os_start() noexcept
{
    set_name(GetCurrentThread(), "main");
    ULONG guarantee = kStackGuarantee;
    SetThreadStackGuarantee(&guarantee);
}

void main_thread_os_exit() noexcept
{
    // SetThreadStackGuarantee cannot lower the guarantee again, and the name is harmless.
}

}  // namespace detail

Result<void> Thread::create(const ThreadDesc& desc) noexcept
{
    detail::ThreadStart::fill(*this, desc);

    const usize stack = detail::usable_thread_stack(desc.stack_size) + kStackOverhead;
    HANDLE const thread = CreateThread(nullptr, stack, &detail::ThreadStart::os_main, this,
                                       CREATE_SUSPENDED | STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (thread == nullptr) {
        const DWORD error = GetLastError();
        detail::ThreadStart::clear(*this);
        return unexpected(thread_error(error), static_cast<i32>(error));
    }

    // Requests: a refusal leaves the thread as it is.
    set_name(thread, m_name);
    SetThreadPriority(thread, native_priority(desc.priority));
    if (!desc.affinity.is_empty()) {
        (void)select_cpus(thread, desc.affinity);
    }

    m_native = reinterpret_cast<u64>(thread);
    ResumeThread(thread);
    return {};
}

void Thread::join() noexcept
{
    if (is_empty()) {
        return;
    }
    auto* const thread = reinterpret_cast<HANDLE>(m_native);
    GE_ASSERT(GetThreadId(thread) != GetCurrentThreadId(), "os::Thread::join() called by the thread itself");
    if (WaitForSingleObject(thread, INFINITE) != WAIT_OBJECT_0) {
        ge::detail::fatal_error("Fatal: os::Thread::join() failed: WaitForSingleObject refused the thread");
    }
    CloseHandle(thread);
    detail::ThreadStart::clear(*this);
}

namespace this_thread {

u32 id() noexcept
{
    return static_cast<u32>(GetCurrentThreadId());
}

void yield() noexcept
{
    SwitchToThread();
}

void sleep(u64 duration_ns) noexcept
{
    // Sleep counts from the last timer tick, so it can return up to a tick early.
    // Check the clock and sleep again for the rest.
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    u64 remaining_ns = duration_ns;
    while (remaining_ns != 0) {
        Sleep(detail::whole_milliseconds(remaining_ns));
        const u64 elapsed = detail::nanoseconds_since(start);
        remaining_ns = elapsed < duration_ns ? duration_ns - elapsed : 0;
    }
}

Result<void> set_affinity(const CpuSet& cpus) noexcept
{
    return select_cpus(GetCurrentThread(), cpus);
}

}  // namespace this_thread
}  // namespace ge::os
