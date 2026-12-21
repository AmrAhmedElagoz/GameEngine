// Fiber stacks on Windows (F5.8, D11). See fiber/FiberPlatform.h.

#include "fiber/FiberPlatform.h"

#include <windows.h>

#include "ge/base/Assert.h"

namespace ge::os::detail {
namespace {

// Laid out like a thread stack, so the kernel reports an overflow as
// STATUS_STACK_OVERFLOW with room left for the handler:
//
//   region         reserved: the kernel commits pages here for the handler
//   + 11 pages     PAGE_GUARD: touching it means the usable part is used up
//   + 12 pages     low: committed, usable
//
// The reserve holds kFiberStackGuarantee, plus the bottom page, which the kernel never
// commits, and two spare pages. It costs nothing: VirtualAlloc hands out address space in
// 64 KB steps, so a 64 KB stack takes 128 KB either way, and reserved pages use no memory.
//
// The usable part is committed at once, so running fibers take no guard-page
// faults to grow their stacks.
constexpr usize kReservedSize = kFiberStackGuarantee + 3 * kPageSize;
constexpr usize kBelowStack = kReservedSize + kPageSize;

Unexpected<Error> last_error() noexcept
{
    return unexpected(ErrorCode::out_of_memory, static_cast<i32>(GetLastError()));
}

}  // namespace

Result<FiberStack> allocate_fiber_stack(usize size) noexcept
{
    const usize usable = (size + kPageSize - 1) & ~(kPageSize - 1);
    u8* const region =
        static_cast<u8*>(VirtualAlloc(nullptr, kBelowStack + usable, MEM_RESERVE, PAGE_READWRITE));
    if (region == nullptr) {
        return last_error();
    }
    if (VirtualAlloc(region + kBelowStack, usable, MEM_COMMIT, PAGE_READWRITE) == nullptr
        || VirtualAlloc(region + kReservedSize, kPageSize, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD) == nullptr) {
        const Unexpected<Error> error = last_error();
        VirtualFree(region, 0, MEM_RELEASE);
        return error;
    }
    return FiberStack{region + kBelowStack, usable, region};
}

void free_fiber_stack(const u8* low, usize) noexcept
{
    const BOOL freed = VirtualFree(const_cast<u8*>(low) - kBelowStack, 0, MEM_RELEASE);
    GE_VERIFY(freed != FALSE, "VirtualFree of a fiber stack failed");
}

u32 current_thread_token() noexcept
{
    return GetCurrentThreadId();
}

}  // namespace ge::os::detail
