// Death-test runner and GE_ENSURE recorder (D4, D5). See ge/test/DeathTest.h.
// Test code: OS calls are allowed here.

#include "ge/test/DeathTest.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(_WIN32)
#    include <windows.h>
#    include <crtdbg.h>
#    include <stdlib.h>
#else
#    include <spawn.h>
#    include <sys/wait.h>
#    include <unistd.h>
extern char** environ;
#endif

namespace ge::test {
namespace {

constexpr const char* kDeathEnv = "GE_DEATH_TEST";
constexpr const char* kSkipEnv = "GE_SKIP_DEATH_TESTS";

std::string g_current_test;
std::string g_death_id;  // this process's GE_DEATH_TEST, if any
bool g_is_child = false;

std::string read_env(const char* name)
{
#if defined(_WIN32)
    char buffer[1024];
    const DWORD size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size > 0 && size < sizeof(buffer) ? std::string(buffer, size) : std::string();
#else
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
#endif
}

void write_env(const char* name, const char* value)
{
#if defined(_WIN32)
    SetEnvironmentVariableA(name, value);
#else
    if (value != nullptr) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

// doctest filters: ',' separates filters, '*' and '?' are wildcards. Each
// special character becomes '?', which matches it.
std::string test_filter(const std::string& name)
{
    std::string filter = name;
    for (char& c : filter) {
        if (c == ',' || c == '*' || c == '?' || c == '\\' || c == '"') {
            c = '?';
        }
    }
    return "--test-case=" + filter;
}

#if defined(_WIN32)

DeathOutcome spawn_self(const std::string& filter)
{
    DeathOutcome outcome;
    char exe[MAX_PATH];
    const DWORD length = GetModuleFileNameA(nullptr, exe, MAX_PATH);
    if (length == 0 || length == MAX_PATH) {
        return outcome;
    }
    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE read_end = nullptr;
    HANDLE write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &inherit, 0)) {
        return outcome;
    }
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);

    std::string command = std::string("\"") + exe + "\" \"" + filter
        + "\" --no-intro=true --no-version=true --no-colors=true --no-breaks=true";
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = write_end;
    startup.hStdError = write_end;
    PROCESS_INFORMATION process{};
    const BOOL created = CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup,
                                        &process);
    CloseHandle(write_end);
    if (!created) {
        CloseHandle(read_end);
        return outcome;
    }
    outcome.started = true;
    char buffer[4096];
    DWORD got = 0;
    while (ReadFile(read_end, buffer, sizeof(buffer), &got, nullptr) && got > 0) {
        outcome.output.append(buffer, got);
    }
    CloseHandle(read_end);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    outcome.exit_code = static_cast<int>(code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return outcome;
}

#else

DeathOutcome spawn_self(const std::string& filter)
{
    DeathOutcome outcome;
    char exe[4096];
    const ssize_t length = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (length <= 0) {
        return outcome;
    }
    exe[length] = '\0';
    int pipe_ends[2];
    if (pipe(pipe_ends) != 0) {
        return outcome;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pipe_ends[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipe_ends[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipe_ends[0]);
    posix_spawn_file_actions_addclose(&actions, pipe_ends[1]);

    std::string filter_arg = filter;
    char intro[] = "--no-intro=true";
    char version[] = "--no-version=true";
    char colors[] = "--no-colors=true";
    char breaks[] = "--no-breaks=true";
    char* argv[] = {exe, filter_arg.data(), intro, version, colors, breaks, nullptr};
    pid_t child = 0;
    const int spawned = posix_spawn(&child, exe, &actions, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(pipe_ends[1]);
    if (spawned != 0) {
        close(pipe_ends[0]);
        return outcome;
    }
    outcome.started = true;
    char buffer[4096];
    ssize_t got = 0;
    while ((got = read(pipe_ends[0], buffer, sizeof(buffer))) > 0) {
        outcome.output.append(buffer, static_cast<std::size_t>(got));
    }
    close(pipe_ends[0]);
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
    }
    outcome.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
    return outcome;
}

#endif

// EnsureRecorder state (one recorder at a time; tests are single-threaded here).
int g_ensure_count = 0;
std::string g_ensure_message;
std::string g_ensure_expression;
int g_ensure_line = 0;

void record_ensure(const EnsureReport& report)
{
    ++g_ensure_count;
    g_ensure_message = report.message != nullptr ? report.message : "";
    g_ensure_expression = report.expression;
    g_ensure_line = report.line;
}

}  // namespace

bool death_tests_skipped()
{
    static const bool skipped = [] {
        const bool set = !read_env(kSkipEnv).empty();
        if (set) {
            std::printf("death tests skipped (GE_SKIP_DEATH_TESTS is set)\n");
        }
        return set;
    }();
    return skipped;
}

bool in_death_test_child()
{
    return g_is_child;
}

bool is_death_test_for(const char* statement_id)
{
    return g_is_child && g_death_id == statement_id;
}

void death_statement_returned(const char* statement_id)
{
    std::fprintf(stderr, "GE_EXPECT_DEATH: the statement at %s returned instead of stopping the program\n",
                 statement_id);
    std::fflush(stderr);
    std::_Exit(1);
}

DeathOutcome run_death_test(const char* statement_id)
{
    write_env(kDeathEnv, statement_id);
    DeathOutcome outcome = spawn_self(test_filter(g_current_test));
    write_env(kDeathEnv, nullptr);
    return outcome;
}

EnsureRecorder::EnsureRecorder() : m_previous(set_ensure_handler(&record_ensure))
{
    g_ensure_count = 0;
    g_ensure_message.clear();
    g_ensure_expression.clear();
    g_ensure_line = 0;
}

EnsureRecorder::~EnsureRecorder()
{
    set_ensure_handler(m_previous);
}

int EnsureRecorder::count() const
{
    return g_ensure_count;
}
const std::string& EnsureRecorder::last_message() const
{
    return g_ensure_message;
}
const std::string& EnsureRecorder::last_expression() const
{
    return g_ensure_expression;
}
int EnsureRecorder::last_line() const
{
    return g_ensure_line;
}

namespace detail {

void set_current_test_name(const char* name)
{
    g_current_test = name;
}

void initialize_test_process()
{
#if defined(_WIN32)
    // D5: no dialog may wait for a click on CI: crash and critical-error boxes,
    // C runtime assert and error reports (to stderr instead), abort()'s message.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    g_death_id = read_env(kDeathEnv);
    g_is_child = !g_death_id.empty();
    if (g_is_child) {
        set_assert_death_test_mode(true);
    }
}

}  // namespace detail
}  // namespace ge::test
