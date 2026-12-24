// The Linux parts of os::initialize() and os::shutdown() (F5.1). See
// src/bootstrap/BootstrapDetail.h.

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

#include "bootstrap/BootstrapDetail.h"

namespace ge::os::detail {

namespace {

// "TracerPid:\t1234" in /proc/self/status: a debugger (or strace) is attached when the
// number is not 0. An assert's cold path, so a file read is fine.
bool tracer_attached() noexcept
{
    const int fd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    char buffer[4096];
    usize total = 0;
    while (total < sizeof(buffer) - 1) {
        const ssize_t got = read(fd, buffer + total, sizeof(buffer) - 1 - total);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            break;
        }
        total += static_cast<usize>(got);
    }
    close(fd);
    buffer[total] = '\0';

    const char* field = std::strstr(buffer, "TracerPid:");
    if (field == nullptr) {
        return false;
    }
    field += sizeof("TracerPid:") - 1;
    while (*field == ' ' || *field == '\t') {
        ++field;
    }
    return *field >= '1' && *field <= '9';
}

}  // namespace

bool enable_console_colors() noexcept
{
    if (isatty(STDERR_FILENO) == 0) {
        return false;
    }
    const char* const no_color = std::getenv("NO_COLOR");
    if (no_color != nullptr && no_color[0] != '\0') {
        return false;
    }
    const char* const term = std::getenv("TERM");
    return term != nullptr && term[0] != '\0' && std::strcmp(term, "dumb") != 0;
}

void restore_console() noexcept
{
}

void break_if_debugger_attached() noexcept
{
    if (!tracer_attached()) {
        return;
    }
#if defined(__clang__)
    __builtin_debugtrap();  // stops in this frame, and the debugger can continue
#else
    std::raise(SIGTRAP);  // GCC has no debugtrap builtin
#endif
}

bool debugger_log_sink(LogSink& out) noexcept
{
    out = {};
    return false;  // the console (stderr) is the debugger's output on Linux
}

Result<void> open_log_file(const char* path, LogFile& out) noexcept
{
    constexpr mode_t kMode = 0644;
    const int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, kMode);
    if (fd < 0) {
        return unexpected(ErrorCode::io_error, errno);
    }
    out.handle = static_cast<u64>(fd) + 1;
    return {};
}

void write_log_file(const LogFile& file, const char* text, usize length) noexcept
{
    if (file.handle == 0) {
        return;
    }
    const int fd = static_cast<int>(file.handle - 1);
    while (length != 0) {
        const ssize_t written = write(fd, text, length);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            return;  // disk full or similar: nowhere left to report it
        }
        text += written;
        length -= static_cast<usize>(written);
    }
}

void close_log_file(LogFile& file) noexcept
{
    if (file.handle != 0) {
        close(static_cast<int>(file.handle - 1));
        file.handle = 0;
    }
}

void prepare_profiler() noexcept
{
}

}  // namespace ge::os::detail
