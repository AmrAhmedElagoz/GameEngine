// The Windows parts of os::initialize() and os::shutdown() (F5.1). See
// src/bootstrap/BootstrapDetail.h.

#include <windows.h>
#include <cstdlib>
#include <intrin.h>

#include "bootstrap/BootstrapDetail.h"
#include "ge/base/Allocator.h"
#include "ge/os/SystemInfo.h"

namespace ge::os::detail {

namespace {

// The console mode to put back in restore_console(), if enable_console_colors()
// changed it.
DWORD g_saved_console_mode = 0;
bool g_console_mode_changed = false;

bool no_color_requested() noexcept
{
    char value[2] = {};
    const DWORD length = GetEnvironmentVariableA("NO_COLOR", value, sizeof(value));
    return length != 0;  // set and not empty (a longer value does not fit, but is not empty)
}

// The longest line base gives a sink: 1 KiB of text plus the prefix, with room to spare.
// A longer one is cut here, which only the debugger's window sees.
constexpr usize kMaxDebuggerLine = 1536;

void write_to_debugger(void*, const LogRecord&, const char* line, usize length) noexcept
{
    if (IsDebuggerPresent() == FALSE) {
        return;  // OutputDebugString without a debugger still costs an exception
    }
    wchar_t wide[kMaxDebuggerLine + 1];
    const int bytes = static_cast<int>(length < kMaxDebuggerLine ? length : kMaxDebuggerLine);
    const int count = MultiByteToWideChar(CP_UTF8, 0, line, bytes, wide, static_cast<int>(kMaxDebuggerLine));
    wide[count > 0 ? count : 0] = L'\0';
    OutputDebugStringW(wide);
}

}  // namespace

bool enable_console_colors() noexcept
{
    if (no_color_requested()) {
        return false;
    }
    HANDLE const error = GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode = 0;
    if (error == nullptr || error == INVALID_HANDLE_VALUE || GetConsoleMode(error, &mode) == FALSE) {
        return false;  // redirected to a file or a pipe, or no console at all
    }
    if ((mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0) {
        return true;
    }
    if (SetConsoleMode(error, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) == FALSE) {
        return false;  // a console without escape sequences (before Windows 10)
    }
    g_saved_console_mode = mode;
    g_console_mode_changed = true;
    return true;
}

void restore_console() noexcept
{
    if (!g_console_mode_changed) {
        return;
    }
    HANDLE const error = GetStdHandle(STD_ERROR_HANDLE);
    if (error != nullptr && error != INVALID_HANDLE_VALUE) {
        SetConsoleMode(error, g_saved_console_mode);
    }
    g_console_mode_changed = false;
}

void break_if_debugger_attached() noexcept
{
    if (IsDebuggerPresent() != FALSE) {
        __debugbreak();
    }
}

bool debugger_log_sink(LogSink& out) noexcept
{
    out = {.write = &write_to_debugger};
    return true;
}

Result<void> open_log_file(const char* path, LogFile& out) noexcept
{
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, nullptr, 0);
    if (count <= 0) {
        return unexpected(ErrorCode::invalid_argument, static_cast<i32>(GetLastError()));
    }
    const usize bytes = static_cast<usize>(count) * sizeof(wchar_t);
    auto* const wide = static_cast<wchar_t*>(heap_malloc(bytes, MemoryTag::platform));
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, count);

    // FILE_APPEND_DATA without FILE_WRITE_DATA: every write goes to the end of the file,
    // even when another program appends to it too.
    HANDLE const file = CreateFileW(wide, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    const DWORD error = GetLastError();
    heap_free(wide, MemoryTag::platform);
    if (file == INVALID_HANDLE_VALUE) {
        return unexpected(ErrorCode::io_error, static_cast<i32>(error));
    }
    out.handle = reinterpret_cast<u64>(file);
    return {};
}

void write_log_file(const LogFile& file, const char* text, usize length) noexcept
{
    if (file.handle == 0) {
        return;
    }
    auto* const handle = reinterpret_cast<HANDLE>(file.handle);
    while (length != 0) {
        constexpr usize kMaxChunk = 1u << 30;
        const auto chunk = static_cast<DWORD>(length < kMaxChunk ? length : kMaxChunk);
        DWORD written = 0;
        if (WriteFile(handle, text, chunk, &written, nullptr) == FALSE || written == 0) {
            return;  // disk full or similar: nowhere left to report it
        }
        text += written;
        length -= written;
    }
}

void close_log_file(LogFile& file) noexcept
{
    if (file.handle != 0) {
        CloseHandle(reinterpret_cast<HANDLE>(file.handle));
        file.handle = 0;
    }
}

void prepare_profiler() noexcept
{
    if (os_info().wine_version[0] == '\0') {
        return;
    }
    char value[2] = {};
    if (GetEnvironmentVariableA("TRACY_NO_SYS_TRACE", value, sizeof(value)) != 0) {
        return;  // the user's own choice
    }
    _putenv_s("TRACY_NO_SYS_TRACE", "1");  // the C library's copy and the process's
}

}  // namespace ge::os::detail
