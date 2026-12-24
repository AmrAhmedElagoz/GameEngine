#pragma once

// What the Thread code of both OSes shares (F5.7). See ge/os/Thread.h.

#include "ge/os/Thread.h"

#if defined(_WIN32)
#    include <windows.h>
#else
#    include <sched.h>
#endif

namespace ge::os::detail {

// Thread's friend: everything that reads or writes a Thread's fields outside its
// member functions.
struct ThreadStart {
    // Thread.cpp. Checks the object and the description, copies the name, entry,
    // user data and priority. create() calls it first.
    static void fill(Thread& thread, const ThreadDesc& desc) noexcept;

    // Thread.cpp. Empty again: after join(), or when starting failed.
    static void clear(Thread& thread) noexcept;

    // Thread.cpp. On the new thread, after the OS part of its setup: base's start
    // hook, the entry, base's exit hook.
    static void run(Thread& thread) noexcept;

    static const char* name(const Thread& thread) noexcept { return thread.m_name; }
    static ThreadPriority priority(const Thread& thread) noexcept { return thread.m_priority; }
    static u64& native(Thread& thread) noexcept { return thread.m_native; }

    // The OS's start routine (src/linux/Thread.cpp or src/windows/Thread.cpp).
#if defined(_WIN32)
    static DWORD WINAPI os_main(void* argument) noexcept;
#else
    static void* os_main(void* argument) noexcept;
#endif
};

// The usable stack a thread gets for desc.stack_size: enlarged for sanitizers (D11),
// rounded up to whole pages. The OS needs its own room on top (TLS, guard pages).
usize usable_thread_stack(usize requested) noexcept;

// Thread.cpp. Threads created and not yet joined (counted from fill() to clear()), for
// os::shutdown()'s check that every other engine thread has been joined (F5.1).
u32 live_thread_count() noexcept;

// The OS part of what ThreadStart::os_main does, for the one engine thread os does not
// create: the main thread, from os::initialize() and os::shutdown() (F5.1). Linux: the
// alternate signal stack (not the name: the main thread's name is the process's, which
// ps, top and killall show). Windows: the name debuggers show and the stack guarantee
// (which cannot be lowered again, so main_thread_os_exit leaves it).
void main_thread_os_start() noexcept;
void main_thread_os_exit() noexcept;

#if !defined(_WIN32)
// The CPUs the process may run on, read once on first use (src/linux/Thread.cpp); null
// if the kernel would not say. An empty ThreadDesc::affinity means these, and they are
// cpu_topology()'s usable CPUs.
const cpu_set_t* process_cpus() noexcept;
#endif

}  // namespace ge::os::detail
