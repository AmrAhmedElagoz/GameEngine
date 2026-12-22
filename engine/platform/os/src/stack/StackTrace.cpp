// Stack capture, the crash capture and printing, the same on both OSes (F5.14). See
// ge/os/StackTrace.h. Names come from exceptions/StackTraceSymbols.cpp.

#include "ge/os/StackTrace.h"

#include <cstring>

#include "ge/base/Compiler.h"
#include "ge/os/Sync.h"
#include "stack/StackTraceDetail.h"

namespace ge::os {
namespace {

struct Fill {
    u64* frames;
    u32 capacity;
    u32 count;

    static bool visit(void* user_data, u64 address)
    {
        auto& self = *static_cast<Fill*>(user_data);
        self.frames[self.count++] = address;
        return self.count < self.capacity;
    }
};

// Until the module pass, a crash frame's offset holds the plain address.
u64& crash_address(CrashFrame& frame)
{
    return frame.offset;
}

struct Buffer {
    char* text;
    usize capacity;
    usize length;
    bool full;

    static void add_line(void* user_data, const char* line, usize length)
    {
        auto& self = *static_cast<Buffer*>(user_data);
        if (self.full || self.length + length + 1 >= self.capacity) {
            self.full = true;  // whole lines only
            return;
        }
        std::memcpy(self.text + self.length, line, length);
        self.text[self.length + length] = '\n';
        self.length += length + 1;
        self.text[self.length] = 0;
    }
};

void write_to_stderr(void*, const char* line, usize length)
{
    detail::write_stderr(line, length);
    detail::write_stderr("\n", 1);
}

constinit Mutex g_print_lock;      // traces of two threads do not interleave
thread_local bool t_printing = false;

}  // namespace

GE_NOINLINE u32 capture_stack_trace(u64* frames, u32 capacity, u32 skip) noexcept
{
    if (capacity == 0) {
        return 0;
    }
    Fill fill{frames, capacity, 0};
    detail::walk_stack(nullptr, skip + 1, &Fill::visit, &fill);  // + 1: this function
    return fill.count;
}

usize format_stack_trace(const u64* frames, u32 count, char* buffer, usize capacity) noexcept
{
    if (capacity == 0) {
        return 0;
    }
    buffer[0] = 0;
    Buffer out{buffer, capacity, 0, false};
    write_stack_trace(frames, count, &Buffer::add_line, &out);
    return out.length;
}

GE_NOINLINE void print_stack_trace() noexcept
{
    if (t_printing) {
        return;
    }
    t_printing = true;

    u64 frames[kMaxStackFrames];
    using Walk = detail::BothEnds<u64, &detail::plain_address>;
    Walk walk{frames};
    detail::walk_stack(nullptr, 1, &Walk::visit, &walk);  // 1: this function
    u32 skipped = 0;
    const u32 count = walk.finish(skipped);

    ScopedLock lock(g_print_lock);
    const u32 innermost = count < kInnermostStackFrames ? count : kInnermostStackFrames;
    write_stack_trace(frames, innermost, &write_to_stderr, nullptr);
    if (skipped > 0) {
        char line[64];
        const char prefix[] = "... ";
        const char suffix[] = " frames skipped ...";
        char digits[10];
        usize digit_count = 0;
        for (u32 n = skipped; n > 0; n /= 10) {
            digits[digit_count++] = static_cast<char>('0' + n % 10);
        }
        usize length = 0;
        std::memcpy(line, prefix, sizeof(prefix) - 1);
        length += sizeof(prefix) - 1;
        while (digit_count > 0) {
            line[length++] = digits[--digit_count];
        }
        std::memcpy(line + length, suffix, sizeof(suffix));
        length += sizeof(suffix) - 1;
        write_to_stderr(nullptr, line, length);
    }
    if (count > innermost) {
        write_stack_trace(frames + innermost, count - innermost, &write_to_stderr, nullptr, innermost + skipped);
    }
    t_printing = false;
}

void capture_crash_stack_trace(CrashStackTrace& out, const void* context) noexcept
{
    using Walk = detail::BothEnds<CrashFrame, &crash_address>;
    Walk walk{out.frames};
    detail::walk_stack(context, context != nullptr ? 0 : 1, &Walk::visit, &walk);  // 1: this function
    out.frame_count = walk.finish(out.skipped_frames);
    out.module_count = 0;

    // Look each module up once: the ranges of the modules found so far.
    detail::ModuleRange ranges[CrashStackTrace::kMaxModules];
    for (u32 i = 0; i < out.frame_count; ++i) {
        CrashFrame& frame = out.frames[i];
        const u64 address = frame.offset;
        frame.module = CrashFrame::kNoModule;
        u32 module = 0;
        while (module < out.module_count && (address < ranges[module].start || address >= ranges[module].end)) {
            ++module;
        }
        if (module == out.module_count) {
            detail::ModuleRange range{};
            if (!detail::find_module_range(address, range)) {
                continue;
            }
            // Another part of a module seen before, or a new module.
            module = 0;
            while (module < out.module_count && ranges[module].base != range.base) {
                ++module;
            }
            if (module == out.module_count) {
                if (module == CrashStackTrace::kMaxModules || !detail::describe_module(address, out.modules[module])) {
                    continue;
                }
                ++out.module_count;
            }
            ranges[module] = range;
        }
        frame.module = module;
        frame.offset = address - ranges[module].base;
    }
}

}  // namespace ge::os
