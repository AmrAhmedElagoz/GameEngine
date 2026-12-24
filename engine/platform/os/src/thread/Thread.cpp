// Threads, the part both OSes share (F5.7). See ge/os/Thread.h. The OS part is in
// src/linux/Thread.cpp and src/windows/Thread.cpp.

#include "ge/os/Thread.h"

#include <atomic>
#include <cstring>

#include "common/Sanitizers.h"
#include "ge/base/ThreadHooks.h"
#include "ge/os/VirtualMemory.h"
#include "thread/ThreadDetail.h"

namespace ge::os {

namespace detail {

namespace {

// More than the address space: the OS refuses it. Keeps the arithmetic below from
// wrapping around for absurd sizes.
constexpr usize kMaxStackSize = usize{1} << 40;

// Created and not yet joined. Thread creation is rare, so one shared counter costs nothing.
constinit std::atomic<u32> g_live_threads{0};

}  // namespace

void ThreadStart::fill(Thread& thread, const ThreadDesc& desc) noexcept
{
    GE_ASSERT(thread.is_empty(), "os::Thread::create() on a Thread that is in use: join() it first");
    GE_ASSERT(desc.entry != nullptr, "ThreadDesc::entry is required");
    GE_ASSERT(desc.name != nullptr, "ThreadDesc::name must not be null");

    thread.m_entry = desc.entry;
    thread.m_user_data = desc.user_data;
    thread.m_priority = desc.priority;
    const usize length = std::strlen(desc.name);
    const usize kept = length < Thread::kMaxNameLength ? length : Thread::kMaxNameLength;
    std::memcpy(thread.m_name, desc.name, kept);
    thread.m_name[kept] = '\0';
    g_live_threads.fetch_add(1, std::memory_order_relaxed);
}

void ThreadStart::clear(Thread& thread) noexcept
{
    thread.m_native = 0;
    thread.m_entry = nullptr;
    thread.m_user_data = nullptr;
    thread.m_priority = ThreadPriority::normal;
    thread.m_name[0] = '\0';
    // Release: os::shutdown() reads the count with acquire, after the join.
    g_live_threads.fetch_sub(1, std::memory_order_release);
}

void ThreadStart::run(Thread& thread) noexcept
{
    on_thread_start(thread.m_name);
    thread.m_entry(thread.m_user_data);
    on_thread_exit();
}

u32 live_thread_count() noexcept
{
    return g_live_threads.load(std::memory_order_acquire);
}

usize usable_thread_stack(usize requested) noexcept
{
    const usize clamped = requested < kMaxStackSize ? requested : kMaxStackSize;
    const usize scaled = clamped * kSanitizerStackScale;
    return (scaled + kPageSize - 1) & ~(kPageSize - 1);
}

}  // namespace detail

Thread::~Thread()
{
    if (!is_empty()) {
        ge::detail::fatal_error(
            "Fatal: an os::Thread was destroyed without join(); its thread may still be running and uses the object");
    }
}

}  // namespace ge::os
