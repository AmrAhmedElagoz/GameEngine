// Names for stack frames, through cpptrace (F5.14; D4, D12). See ge/os/StackTrace.h.
//
// The only file that calls cpptrace. cpptrace throws, so this file is compiled with
// exceptions on (EXCEPTION_SOURCES), and write_stack_trace() catches everything:
// nothing may escape into code built without exceptions.

#include <cpptrace/cpptrace.hpp>

#include <cstring>
#include <string_view>

#include "ge/os/StackTrace.h"
#include "stack/StackTraceDetail.h"

namespace ge::os {
namespace {

// One line, cut at kMaxStackLineLength with "..." at the end.
class Line {
public:
    void add(std::string_view text)
    {
        for (const char c : text) {
            if (m_length == kMaxStackLineLength) {
                std::memcpy(m_text + kMaxStackLineLength - 3, "...", 3);
                m_cut = true;
                return;
            }
            m_text[m_length++] = c;
        }
    }

    void add_decimal(u64 value)
    {
        char digits[20];
        usize count = 0;
        do {
            digits[count++] = static_cast<char>('0' + value % 10);
            value /= 10;
        } while (value > 0);
        while (count > 0 && !m_cut) {
            add(std::string_view(&digits[--count], 1));
        }
    }

    void add_hex(u64 value)
    {
        char digits[16];
        usize count = 0;
        do {
            digits[count++] = "0123456789abcdef"[value & 0xF];
            value >>= 4;
        } while (value > 0);
        add("0x");
        while (count > 0 && !m_cut) {
            add(std::string_view(&digits[--count], 1));
        }
    }

    void send(StackLineWriter writer, void* user_data)
    {
        m_text[m_length] = 0;
        writer(user_data, m_text, m_length);
    }

private:
    char m_text[kMaxStackLineLength + 1];
    usize m_length = 0;
    bool m_cut = false;
};

bool is_separator(char c)
{
    return c == '/' || c == '\\';
}

// The source tree's root as this file was compiled, so that paths from it print
// relative to the root: engine/... instead of /home/.../engine/....
std::string_view source_root()
{
    constexpr std::string_view kThisFile = "engine/platform/os/exceptions/StackTraceSymbols.cpp";
    const std::string_view file = __FILE__;
    if (file.size() < kThisFile.size()) {
        return {};
    }
    const std::string_view tail = file.substr(file.size() - kThisFile.size());
    for (usize i = 0; i < tail.size(); ++i) {
        if (tail[i] != kThisFile[i] && !(is_separator(tail[i]) && is_separator(kThisFile[i]))) {
            return {};
        }
    }
    return file.substr(0, file.size() - kThisFile.size());
}

std::string_view relative_to_root(std::string_view path)
{
    const std::string_view root = source_root();
    if (root.empty() || path.size() <= root.size()) {
        return path;
    }
    for (usize i = 0; i < root.size(); ++i) {
        if (path[i] != root[i] && !(is_separator(path[i]) && is_separator(root[i]))) {
            return path;
        }
    }
    return path.substr(root.size());
}

std::string_view file_name(std::string_view path)
{
    usize start = path.size();
    while (start > 0 && !is_separator(path[start - 1])) {
        --start;
    }
    return path.substr(start);
}

// The name, or empty if there is none. Windows' demangler (UnDecorateSymbolName)
// turns a missing name into " ?? ", which Wine does not do.
std::string_view symbol_name(const std::string& symbol)
{
    std::string_view name = symbol;
    while (!name.empty() && name.front() == ' ') {
        name.remove_prefix(1);
    }
    while (!name.empty() && name.back() == ' ') {
        name.remove_suffix(1);
    }
    return name == "??" ? std::string_view{} : name;
}

// "game+0x1a2b3c", from os's own module lookup: Shipping has no symbols (R24).
void add_module_and_offset(Line& line, u64 address)
{
    detail::ModuleRange range{};
    CrashModule module{};
    if (detail::find_module_range(address, range) && detail::describe_module(address, module)) {
        line.add(file_name(module.path));
        line.add("+");
        line.add_hex(address - range.base);
    } else {
        line.add_hex(address);
    }
}

}  // namespace

void write_stack_trace(const u64* frames, u32 count, StackLineWriter writer, void* user_data,
                       u32 first_number) noexcept
{
    if (count == 0 || writer == nullptr) {
        return;
    }
    try {
        cpptrace::raw_trace raw;
        raw.frames.reserve(count);
        for (u32 i = 0; i < count; ++i) {
            raw.frames.push_back(static_cast<cpptrace::frame_ptr>(frames[i] - 1));  // inside the call
        }
        const cpptrace::stacktrace trace = raw.resolve();

        // cpptrace gives a frame's inlined calls first, then the frame itself.
        u32 number = first_number;
        for (const cpptrace::stacktrace_frame& frame : trace.frames) {
            Line line;
            line.add("#");
            line.add_decimal(number);
            line.add("  ");
            if (frame.is_inline) {
                line.add("(inlined) ");
            }
            const std::string_view name = symbol_name(frame.symbol);
            if (!name.empty()) {
                line.add(name);
                if (!frame.filename.empty()) {
                    line.add(" at ");
                    line.add(relative_to_root(frame.filename));
                    if (frame.line.has_value()) {
                        line.add(":");
                        line.add_decimal(frame.line.value());
                    }
                }
            } else {
                // Not cpptrace's raw_address: with no symbol back end (Shipping) it is 0.
                const u32 index = number - first_number;
                add_module_and_offset(line, index < count ? frames[index] : 0);
            }
            line.send(writer, user_data);
            if (!frame.is_inline) {
                ++number;
            }
        }
    } catch (...) {
        constexpr char kFailed[] = "(stack trace unavailable)";
        writer(user_data, kFailed, sizeof(kFailed) - 1);
    }
}

}  // namespace ge::os
