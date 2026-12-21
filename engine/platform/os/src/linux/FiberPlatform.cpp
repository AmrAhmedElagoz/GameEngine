// Fiber stacks on Linux (F5.8, D11). See fiber/FiberPlatform.h.

#include "fiber/FiberPlatform.h"

#include <cerrno>
#include <sys/mman.h>

#include "ge/base/Assert.h"

namespace ge::os::detail {
namespace {

// No-access memory below the stack. Address space only, so it can be larger than
// one page: Linux code does not probe the stack page by page, and a function with
// a big local array could step over a single page into the next fiber's stack.
constexpr usize kGuardSize = 16 * kPageSize;

}  // namespace

Result<FiberStack> allocate_fiber_stack(usize size) noexcept
{
    const usize usable = (size + kPageSize - 1) & ~(kPageSize - 1);
    void* region = mmap(nullptr, kGuardSize + usable, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK | MAP_NORESERVE, -1, 0);
    if (region == MAP_FAILED) {
        return unexpected(ErrorCode::out_of_memory, errno);
    }
    if (mprotect(region, kGuardSize, PROT_NONE) != 0) {  // too many mappings
        const int code = errno;
        munmap(region, kGuardSize + usable);
        return unexpected(ErrorCode::out_of_memory, code);
    }
    u8* const base = static_cast<u8*>(region);
    return FiberStack{base + kGuardSize, usable, base};
}

void free_fiber_stack(const u8* low, usize size) noexcept
{
    const int result = munmap(const_cast<u8*>(low) - kGuardSize, kGuardSize + size);
    GE_VERIFY(result == 0, "munmap of a fiber stack failed");
}

u32 current_thread_token() noexcept
{
    // The thread's TCB address, read in one asm volatile statement so it is never
    // reused across a switch. Cheaper than the gettid system call.
    usize thread_pointer;
    asm volatile("movq %%fs:0, %0" : "=r"(thread_pointer));
    return static_cast<u32>(thread_pointer >> 6);
}

}  // namespace ge::os::detail
