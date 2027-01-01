// The slow paths of the fiber pool (F6.3). See FiberPool.h.

#include "FiberPool.h"

#include <fmt/base.h>
#include <new>

#include "ge/base/Allocator.h"
#include "ge/base/MemoryTag.h"

namespace ge::jobs::detail {
namespace {

using FiberHeap = HeapAlloc<MemoryTag::jobs>;

const char* pool_name(JobStack stack) noexcept
{
    return stack == JobStack::small ? "small" : "large";
}

}  // namespace

Result<void> FiberPool::create(const FiberPoolDesc& desc) noexcept
{
    GE_ASSERT(m_fibers == nullptr, "FiberPool::create on a pool that is in use");
    const u64 count = u64{desc.waiting} + u64{desc.threads} * (u64{1} + desc.cached_per_thread);
    if (count > kMaxFibers) {
        return unexpected(ErrorCode::invalid_argument);
    }
    m_fiber_count = static_cast<u32>(count);
    m_cached_per_thread = desc.cached_per_thread;
    m_waiting = desc.waiting;
    m_stack_size = desc.stack_size;
    m_fibers = static_cast<JobFiber*>(FiberHeap{}.allocate(count * sizeof(JobFiber), alignof(JobFiber)));
    for (u32 i = 0; i < m_fiber_count; ++i) {
        JobFiber& fiber = *::new (static_cast<void*>(m_fibers + i)) JobFiber;
        fiber.stack = desc.stack;
        fiber.next_free.store(i + 1 < m_fiber_count ? i + 1 : FiberCache::kEmpty, std::memory_order_relaxed);
    }
    // The threads that take fibers start later, which makes all of this visible to them.
    m_free.store(count * kOneFree, std::memory_order_relaxed);
    m_fewest_free.store(m_fiber_count, std::memory_order_relaxed);

    for (u32 i = 0; i < m_fiber_count; ++i) {
        JobFiber& fiber = m_fibers[i];
        const usize stack_size = desc.stack_size + kInlineStack;
        const Result<void> created = fiber.fiber.create({
            .entry = desc.entry,
            .user_data = &fiber,
            .stack_size = stack_size,
            .name = desc.stack == JobStack::small ? "job fiber" : "large job fiber",
        });
        if (!created) {
            destroy();
            return created;
        }
        // Sanitizer builds have several times the stack, and use as much more of it.
        const os::FiberStackBounds bounds = fiber.fiber.stack_bounds();
        const auto* const high = static_cast<const char*>(bounds.high);
        const auto enlarged = static_cast<usize>(high - static_cast<const char*>(bounds.low)) / stack_size;
        fiber.inline_limit = high - kInlineStack * enlarged;
        fiber.waiter.fiber = &fiber;
    }
    return {};
}

void FiberPool::destroy() noexcept
{
    if (m_fibers == nullptr) {
        return;
    }
    GE_ASSERT(free_of(m_free.load(std::memory_order_acquire)) == m_fiber_count,
              "the job system's fibers were freed while a job still ran or waited");
    for (u32 i = 0; i < m_fiber_count; ++i) {
        m_fibers[i].~JobFiber();
    }
    FiberHeap{}.deallocate(m_fibers, m_fiber_count * sizeof(JobFiber));
    m_fibers = nullptr;
    m_fiber_count = 0;
    m_free.store(FiberCache::kEmpty, std::memory_order_relaxed);
}

u32 FiberPool::take_shared() noexcept
{
    u64 head = m_free.load(std::memory_order_acquire);
    for (;;) {
        const u32 index = first_of(head);
        if (index == FiberCache::kEmpty) {
            out_of_fibers();
        }
        // Stale if another thread took the fiber meanwhile; then the tag differs and the
        // exchange fails. A stale value may be kInUse: only its low bits go into rest.
        const u32 next = m_fibers[index].next_free.load(std::memory_order_relaxed);
        const u64 rest = ((head + kOneTag - kOneFree) & ~u64{0xffff}) | (next & 0xffff);
        if (m_free.compare_exchange_weak(head, rest, std::memory_order_acquire, std::memory_order_acquire)) {
#if !defined(GE_BUILD_SHIPPING)
            const u32 free = free_of(rest);
            u32 fewest = m_fewest_free.load(std::memory_order_relaxed);
            while (free < fewest && !m_fewest_free.compare_exchange_weak(fewest, free, std::memory_order_relaxed)) {
            }
#endif
            return index;
        }
    }
}

void FiberPool::spill(FiberCache& cache, u32 keep) noexcept
{
    // The cache is a list from the newest to the oldest: cut it after keep fibers.
    u32 first = cache.first;
    std::atomic<u32>* link = nullptr;
    for (u32 i = 0; i < keep; ++i) {
        link = &m_fibers[first].next_free;
        first = link->load(std::memory_order_relaxed);
    }
    if (link != nullptr) {
        link->store(FiberCache::kEmpty, std::memory_order_relaxed);
    } else {
        cache.first = FiberCache::kEmpty;
    }
    const u32 moved = cache.count - keep;
    cache.count = keep;

    u32 last = first;
    for (u32 i = 1; i < moved; ++i) {
        last = m_fibers[last].next_free.load(std::memory_order_relaxed);
    }
    u64 head = m_free.load(std::memory_order_relaxed);
    u64 longer = 0;
    do {
        m_fibers[last].next_free.store(first_of(head), std::memory_order_relaxed);
        longer = ((head + moved * kOneFree) & ~u64{0xffff}) | first;
    } while (!m_free.compare_exchange_weak(head, longer, std::memory_order_release, std::memory_order_relaxed));
}

HighWaterMark FiberPool::high_water_mark() const noexcept
{
    const u32 fewest = m_fewest_free.load(std::memory_order_relaxed);
    return {.peak = fewest < m_waiting ? m_waiting - fewest : 0, .capacity = m_waiting};
}

void FiberPool::out_of_fibers() const noexcept
{
    const char* const name = pool_name(m_fibers[0].stack);
    char text[256];
    const auto written = fmt::format_to_n(
        text, sizeof(text) - 1,
        "Fatal: the job system is out of {} fibers ({} KiB stacks): more than {} jobs that use one are waiting "
        "at the same time. Raise JobsDesc::{}_fibers, or let fewer jobs wait.",
        name, m_stack_size / 1024, m_waiting, name);
    *written.out = '\0';
    ge::detail::fatal_error(text);
}

}  // namespace ge::jobs::detail
