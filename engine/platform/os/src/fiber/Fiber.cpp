// Fibers (F5.8, D11). See ge/os/Fiber.h.
//
// The switch itself is Boost.Context's fcontext assembly (third_party/
// boost_context). Around it: the stack, the starting state of a new fiber, two thread
// fields fcontext leaves out on Windows, the ASan and TSan annotations, and the misuse checks.

#include "ge/os/Fiber.h"

#include <xmmintrin.h>  // _mm_getcsr, for the Debug check of the floating-point control bits

#include "common/Sanitizers.h"
#include "fiber/FiberPlatform.h"

#if GE_OS_ASAN
#    include <sanitizer/asan_interface.h>
#    include <sanitizer/common_interface_defs.h>
#    include <sanitizer/lsan_interface.h>
#endif
#if GE_OS_TSAN
#    include <sanitizer/tsan_interface.h>
#endif

#if GE_PLATFORM_WINDOWS
#    include <intrin.h>
#endif

extern "C" {

// Boost.Context's interface (its headers are not vendored). A context is the
// suspended stack pointer; the saved registers sit on the stack above it.
struct ge_fcontext_transfer {
    void* previous;  // the context that jumped here, now suspended
    void* data;
};
ge_fcontext_transfer jump_fcontext(void* to, void* data);
void* make_fcontext(void* stack_top, std::size_t size, void (*entry)(ge_fcontext_transfer));

}  // extern "C"

namespace ge::os {
namespace {

using detail::FiberStack;

// More than the address space: the OS refuses it. Keeps the arithmetic below from
// wrapping around for absurd sizes.
constexpr usize kMaxStackSize = usize{1} << 48;

// Where make_fcontext leaves the TIB stack fields a new fiber must start with, as
// offsets from the context (the tables in third_party/boost_context/asm/). The files
// are pinned; fiber_test.cpp checks the results.
#if GE_PLATFORM_WINDOWS
constexpr usize kDeallocationStackOffset = 0xB8;
constexpr usize kStackLimitOffset = 0xC0;
constexpr usize kStackBaseOffset = 0xC8;
#endif

#if GE_ENABLE_ASSERTS
// The floating-point control bits: MXCSR without its sticky exception flags, and the
// x87 control word. fcontext is built with BOOST_USE_TSX, so a switch does not carry
// them: a fiber runs with its thread's, and every engine thread has the same (D10).
struct FloatControl {
    u32 mxcsr = 0;
    u16 x87 = 0;

    static FloatControl read() noexcept
    {
        FloatControl control;
        control.mxcsr = _mm_getcsr() & ~u32{0x3F};
#    if GE_COMPILER_CLANG || GE_COMPILER_GCC
        asm volatile("fnstcw %0" : "=m"(control.x87));
#    endif
        return control;
    }

    bool operator==(const FloatControl&) const = default;
};
#endif

#if GE_PLATFORM_WINDOWS
// Two fields of the thread's TEB that belong to the stack, as Win32's SwitchToFiber
// treats them, and that fcontext does not swap:
//   ExceptionList         Wine (Proton) dispatches exceptions through it on x64 too:
//                         without the swap, the thread's outermost handler ran
//                         before a __except on the fiber.
//   GuaranteedStackBytes  what SetThreadStackGuarantee asked for on the thread's own
//                         stack: how much the kernel keeps for the handler when the
//                         stack overflows. A fiber's stack is laid out for its own
//                         value, not for the thread's.
struct TebStackFields {
    u64 exception_list = ~u64{0};  // empty
    u32 guaranteed_stack_bytes = detail::kFiberStackGuarantee;

    // The TEB's address is read again on every call (a volatile read): a fiber may
    // have changed threads. clang-cl has no __writegsqword, hence the pointers.
    static GE_FORCEINLINE TebStackFields read() noexcept
    {
        const u64 teb = __readgsqword(0x30);
        return {*reinterpret_cast<volatile u64*>(teb), *reinterpret_cast<volatile u32*>(teb + 0x1748)};
    }
    GE_FORCEINLINE void write() const noexcept
    {
        const u64 teb = __readgsqword(0x30);
        *reinterpret_cast<volatile u64*>(teb) = exception_list;
        *reinterpret_cast<volatile u32*>(teb + 0x1748) = guaranteed_stack_bytes;
    }
};
#endif

template <class T>
void store_field(void* context, usize offset, T value) noexcept
{
    *reinterpret_cast<T*>(static_cast<u8*>(context) + offset) = value;
}

// At the top of a new fiber's stack: what it runs.
struct alignas(16) EntryRecord {
    FiberEntry entry;
    void* user_data;
};

}  // namespace

namespace detail {

struct FiberAccess {
    static EntryRecord* entry_record(const Fiber& fiber) noexcept
    {
        const u8* high = fiber.m_stack_low + fiber.m_stack_size;
        return reinterpret_cast<EntryRecord*>(const_cast<u8*>(high)) - 1;
    }

    // Every switch arrives here, on the stack of self, which is running now. Only
    // from this point on is the fiber that switched to self really suspended.
    // fake_stack is what ASan gave self when it was suspended (null the first time).
    static GE_FORCEINLINE void* finish_switch(Fiber& self, void* previous_context,
                                              [[maybe_unused]] void* fake_stack) noexcept
    {
        Fiber& previous = *self.m_resumed_by;
#if GE_OS_ASAN
        const void* previous_low = nullptr;
        usize previous_size = 0;
        __sanitizer_finish_switch_fiber(fake_stack, &previous_low, &previous_size);
        if (previous.m_kind == Fiber::Kind::adopted_thread) {
            // The first switch away tells us where the thread's own stack is; ASan
            // wants to know when something switches back.
            previous.m_tool_state[0] = const_cast<void*>(previous_low);
            previous.m_tool_state[1] = reinterpret_cast<void*>(previous_size);
        }
#endif
        previous.m_context = previous_context;
#if GE_ENABLE_ASSERTS
        previous.m_state = Fiber::State::suspended;
#endif
        return self.m_message;
    }

    static GE_FORCEINLINE void* switch_to(Fiber& from, Fiber& to, void* message) noexcept
    {
#if GE_ENABLE_ASSERTS
        GE_ASSERT(from.m_kind != Fiber::Kind::empty && from.m_state == Fiber::State::running,
                  "switch_fiber: from is not the running fiber");
        GE_ASSERT(to.m_kind != Fiber::Kind::empty, "switch_fiber: to is empty");
        GE_ASSERT(to.m_state == Fiber::State::suspended,
                  "switch_fiber: to is running, or its last switch has not finished");
        GE_ASSERT(to.m_kind != Fiber::Kind::adopted_thread || to.m_thread_id == current_thread_token(),
                  "switch_fiber: an adopted thread's fiber was resumed on another thread");
        to.m_state = Fiber::State::running;
#endif
        to.m_message = message;
        to.m_resumed_by = &from;

        void* fake_stack = nullptr;
#if GE_OS_ASAN
        const bool to_thread = to.m_kind == Fiber::Kind::adopted_thread;
        __sanitizer_start_switch_fiber(&fake_stack, to_thread ? to.m_tool_state[0] : to.m_stack_low,
                                       to_thread ? reinterpret_cast<usize>(to.m_tool_state[1]) : to.m_stack_size);
#endif
#if GE_OS_TSAN
        // Flags 0: what the thread did before the switch happens before what it does
        // after it. Switches between threads get no order from this, so a missing
        // release/acquire in the scheduler is still reported.
        __tsan_switch_to_fiber(to.m_tool_state[0], 0);
#endif
#if GE_PLATFORM_WINDOWS
        const TebStackFields teb_fields = TebStackFields::read();
#endif
#if GE_ENABLE_ASSERTS
        const FloatControl control = FloatControl::read();
#endif
        const ge_fcontext_transfer transfer = jump_fcontext(to.m_context, &to);
        // Something switched back to from, possibly on another thread.
#if GE_PLATFORM_WINDOWS
        teb_fields.write();
#endif
        void* const received = finish_switch(from, transfer.previous, fake_stack);
#if GE_ENABLE_ASSERTS
        GE_ASSERT(FloatControl::read() == control,
                  "switch_fiber: the floating-point control bits (MXCSR modes or the x87 control word) changed while "
                  "this fiber was suspended: code on another fiber changed them and switched away, or the fiber was "
                  "resumed on a thread with other bits (every engine thread has the same, D10)");
#endif
        return received;
    }

    // Where a new fiber starts; make_fcontext points here.
    static void first_entry(ge_fcontext_transfer transfer)
    {
#if GE_PLATFORM_WINDOWS
        TebStackFields{}.write();
#endif
        Fiber& self = *static_cast<Fiber*>(transfer.data);
        const EntryRecord record = *entry_record(self);
        void* message = finish_switch(self, transfer.previous, nullptr);
        record.entry(record.user_data, message);
        ge::detail::fatal_error("GE: a fiber's entry function returned; it must switch away for good instead\n");
    }
};

}  // namespace detail

Fiber::~Fiber()
{
    destroy();
}

Result<void> Fiber::create(const FiberDesc& desc) noexcept
{
    GE_ASSERT(is_empty(), "Fiber::create on a fiber that is in use");
    GE_ASSERT(desc.entry != nullptr, "FiberDesc::entry is required");

    const usize requested = desc.stack_size < kMaxStackSize ? desc.stack_size : kMaxStackSize;
    const Result<FiberStack> stack = detail::allocate_fiber_stack(requested * detail::kSanitizerStackScale);
    if (!stack) {
        return unexpected(stack.error());
    }
    m_stack_low = stack->low;
    m_stack_size = stack->size;

    EntryRecord* record = detail::FiberAccess::entry_record(*this);
    *record = {desc.entry, desc.user_data};
    m_context = make_fcontext(record, stack->size - sizeof(EntryRecord), &detail::FiberAccess::first_entry);

#if GE_PLATFORM_WINDOWS
    // The TIB stack fields while the fiber runs. make_fcontext sets the deallocation
    // stack to the bottom of the usable part; the kernel needs the bottom of the
    // whole region to recognize an overflow (src/windows/FiberPlatform.cpp).
    store_field<const void*>(m_context, kStackBaseOffset, stack->low + stack->size);
    store_field<const void*>(m_context, kStackLimitOffset, stack->low);
    store_field<const void*>(m_context, kDeallocationStackOffset, stack->region);
#endif

#if GE_OS_ASAN
    // LeakSanitizer does not know this stack: a block referenced only from a
    // suspended fiber would be reported as leaked.
    __lsan_register_root_region(m_stack_low, m_stack_size);
#endif
#if GE_OS_TSAN
    m_tool_state[0] = __tsan_create_fiber(0);
    __tsan_set_fiber_name(m_tool_state[0], desc.name);
#endif
    m_kind = Kind::created;
    m_state = State::suspended;
    return {};
}

Result<void> Fiber::adopt_thread() noexcept
{
    GE_ASSERT(is_empty(), "Fiber::adopt_thread on a fiber that is in use");
#if GE_OS_TSAN
    m_tool_state[0] = __tsan_get_current_fiber();
#endif
    m_thread_id = detail::current_thread_token();
    m_kind = Kind::adopted_thread;
    m_state = State::running;
    return {};
}

void Fiber::destroy() noexcept
{
    if (m_kind == Kind::empty) {
        return;
    }
    if (m_kind == Kind::created) {
        GE_ASSERT(m_state == State::suspended,
                  "a running fiber was destroyed (or one whose last switch has not finished)");
#if GE_OS_ASAN
        // Frames left on the stack have poisoned redzones; the next user of these
        // addresses must not inherit them.
        __asan_unpoison_memory_region(m_stack_low, m_stack_size);
        __lsan_unregister_root_region(m_stack_low, m_stack_size);
#endif
#if GE_OS_TSAN
        __tsan_destroy_fiber(m_tool_state[0]);
#endif
        detail::free_fiber_stack(m_stack_low, m_stack_size);
    } else {
        GE_ASSERT(m_thread_id == detail::current_thread_token(),
                  "an adopted thread's fiber was destroyed on another thread");
        GE_ASSERT(m_state == State::running, "an adopted thread's fiber was destroyed while suspended");
    }
    m_context = nullptr;
    m_message = nullptr;
    m_resumed_by = nullptr;
    m_stack_low = nullptr;
    m_stack_size = 0;
    m_tool_state[0] = m_tool_state[1] = nullptr;
    m_thread_id = 0;
    m_kind = Kind::empty;
    m_state = State::suspended;
}

void* switch_fiber(Fiber& from, Fiber& to, void* message) noexcept
{
    return detail::FiberAccess::switch_to(from, to, message);
}

const char* fiber_backend_name() noexcept
{
    return GE_FIBER_BACKEND_NAME;  // engine/platform/os/CMakeLists.txt
}

}  // namespace ge::os
